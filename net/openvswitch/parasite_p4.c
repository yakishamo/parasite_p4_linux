#include <linux/skbuff.h>
#include <linux/vmalloc.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/shmem_fs.h>
#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/wait.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/if_ether.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/math64.h>
#include <linux/string.h>
#include <asm/unaligned.h>
#include <net/dst.h>

#include "parasite_p4.h"
#include "batch_latency.h"

#include "datapath.h"
#include "vport.h"
#include "flow.h"

#define PARASITE_P4_SHM_PATH "/dev/shm/ivshmem_p4"
#define PARASITE_P4_SHM_SIZE (2UL * 1024 * 1024)
#define PARASITE_P4_PACKET_SIZE 2048
#define PARASITE_P4_BATCH_MAX 32

#define PARASITE_P4_QUEUE_MAX 1024

struct parasite_p4_pending {
	struct list_head list;

	u64 enqueue_ns;

	struct sk_buff *skb;
	enum parasite_p4_mode mode;
	struct sw_flow_key key;

	struct net *net;
	struct net_device *dev;
	int dp_ifindex;
	u16 port_no;
	u64 port_generation;
};

static LIST_HEAD(pending_queue);
static DEFINE_SPINLOCK(pending_lock);
static unsigned int pending_qlen;
static bool pending_stopping;

DEFINE_BATCH_LATENCY_STATS(ovs_queue, "Parasite-P4 OVS queue", PARASITE_P4_BATCH_MAX);

enum parasite_p4_shm_status {
	none,
	to_svsm,
	processing,
	to_ovs,
	to_proxy,
};

struct parasite_p4_packet {
	u32 len;
	u32 mode;
	u8 data[PARASITE_P4_PACKET_SIZE];
};

struct parasite_p4_shm {
	u32 status; // enum parasite_p4_shm_status
	u32 packet_count;
	u64 results[PARASITE_P4_BATCH_MAX];
	struct parasite_p4_packet packets[PARASITE_P4_BATCH_MAX];
};

static_assert(sizeof(struct parasite_p4_packet) == 2056);
static_assert(offsetof(struct parasite_p4_shm, packets) == 264);
static_assert(sizeof(struct parasite_p4_shm) == 66056);

static struct file *shm_file;
static struct page **shm_pages;
static unsigned int shm_num_pages;
static struct parasite_p4_shm *shm;

static DECLARE_WAIT_QUEUE_HEAD(packet_waitq);
static struct task_struct *packet_thread;

static void parasite_p4_pending_free(struct parasite_p4_pending *req)
{
	if (!req) {
		return;
	}

	if (req->skb) {
		kfree_skb(req->skb);
	}

	if (req->dev) {
		dev_put(req->dev);
	}

	if (req->net) {
		put_net(req->net);
	}

	kfree(req);
}

static int parasite_p4_enqueue(struct sk_buff *skb,
			       const struct sw_flow_key *key,
			       struct vport *vport, enum parasite_p4_mode mode)
{
	struct parasite_p4_pending *req;
	struct vport *local;
	unsigned long flags;
	int ret = 0;

	local = ovs_vport_rcu(vport->dp, OVSP_LOCAL);
	if (!local || !local->dev || !skb->dev) {
		return -ENODEV;
	}

	if (skb_dst_is_noref(skb)) {
		if (!skb_dst_force(skb)) {
			return -ENODEV;
		}
	}

	req = kzalloc(sizeof(*req), GFP_ATOMIC);
	if (!req) {
		return -ENOMEM;
	}

	INIT_LIST_HEAD(&req->list);

	req->mode = mode;
	if (key) {
		req->key = *key;
	}
	req->dp_ifindex = local->dev->ifindex;
	req->port_no = vport->port_no;
	req->port_generation = vport->parasite_generation;

	req->net = get_net(ovs_dp_get_net(vport->dp));

	req->dev = skb->dev;
	dev_hold(req->dev);

	spin_lock_irqsave(&pending_lock, flags);

	if (pending_stopping) {
		ret = -ESHUTDOWN;
	} else if (pending_qlen >= PARASITE_P4_QUEUE_MAX) {
		// pr_warn_ratelimited("Parasite-P4: The queue has reached its maximum capacity.");
		ret = -ENOBUFS;
	} else {
		req->skb = skb;
		req->enqueue_ns = ktime_get_ns();
		list_add_tail(&req->list, &pending_queue);
		pending_qlen++;
	}

	spin_unlock_irqrestore(&pending_lock, flags);

	if (ret) {
		parasite_p4_pending_free(req);
		return ret;
	}

	wake_up(&packet_waitq);
	return 0;
}

static unsigned int parasite_p4_dequeue_batch(struct parasite_p4_pending **reqs,
					      unsigned int max_count, u64 *dequeue_ns)
{
	unsigned long flags;
	unsigned int count = 0;
	struct parasite_p4_pending *req;

	spin_lock_irqsave(&pending_lock, flags);

	*dequeue_ns = ktime_get_ns();

	while (count < max_count && !list_empty(&pending_queue)) {
		req = list_first_entry(&pending_queue,
				       struct parasite_p4_pending, list);
		list_del_init(&req->list);
		pending_qlen--;

		reqs[count++] = req;
	}
	spin_unlock_irqrestore(&pending_lock, flags);

	return count;
}

static struct parasite_p4_pending *parasite_p4_dequeue(void)
{
	struct parasite_p4_pending *req = NULL;
	unsigned long flags;

	spin_lock_irqsave(&pending_lock, flags);

	if (!list_empty(&pending_queue)) {
		req = list_first_entry(&pending_queue,
				       struct parasite_p4_pending, list);
		list_del_init(&req->list);
		pending_qlen--;
	}

	spin_unlock_irqrestore(&pending_lock, flags);

	return req;
}

static int parasite_p4_write_packet(struct parasite_p4_pending *req, int index)
{
	int ret = 0;
	struct sk_buff *skb = req->skb;
	struct parasite_p4_packet *packet;

	if (!shm) {
		return -ENODEV;
	}

	if (index < 0 || index >= PARASITE_P4_BATCH_MAX) {
		return -EINVAL;
	}

	if (skb->len < ETH_HLEN || skb->len > PARASITE_P4_PACKET_SIZE) {
		// pr_warn_ratelimited("Parasite-P4: The Packet size exceeds 2048B.");
		return -EMSGSIZE;
	}

	packet = &shm->packets[index];
	ret = skb_copy_bits(skb, 0, packet->data, skb->len);
	if (ret) {
		return ret;
	}
	packet->len = skb->len;
	packet->mode = req->mode;

	return 0;
}

static int ovs_parasite_resume(struct parasite_p4_pending *req)
{
	struct datapath *dp;
	struct vport *vport;
	struct sk_buff *skb = req->skb;
	int ret = 0;

	if (!skb) {
		return -EINVAL;
	}

	local_bh_disable();
	rcu_read_lock();

	/* 1. Find the datapath */
	dp = get_dp_rcu(req->net, req->dp_ifindex);
	if (!dp) {
		ret = -ENODEV;
		goto out;
	}

	/* 2. Find the input vport */
	vport = ovs_vport_rcu(dp, req->port_no);
	if (!vport) {
		ret = -ENODEV;
		goto out;
	}

	/* 3. Verify vport identity */
	if (vport->parasite_generation != req->port_generation) {
		ret = -ENODEV;
		goto out;
	}

	/* 4. Replace the stale vport pointer */
	OVS_CB(skb)->input_vport = vport;

	/* 5. Resume OVS packet processing */
	req->skb = NULL;
	ovs_dp_process_packet(skb, &req->key);

out:
	rcu_read_unlock();
	local_bh_enable();

	return ret;
}

enum parasite_p4_decision {
	PARASITE_P4_ALLOW = 0,
	PARASITE_P4_DENY = 1,
};

#define PARASITE_P4_TIMEOUT_MS 1000
/*
 * One worker, one outstanding request.
 * 
 * Once the channel becomes unsynchronized,
 * do not reuse it until both peers are reset.
 */
static bool parasite_p4_channel_failed;
static bool parasite_p4_request_pending;

static int parasite_p4_recover_channel(void)
{
	u32 status;
	if (!parasite_p4_request_pending) {
		return 0;
	}

	status = smp_load_acquire(&shm->status);

	switch (status) {
	case to_ovs:
		smp_store_release(&shm->status, none);
		parasite_p4_request_pending = false;
		pr_info("Parasite-P4: channel recovered\n");
		return 0;
	case to_svsm:
	case processing:
	case to_proxy:
		return -EAGAIN;
	default:
		WRITE_ONCE(parasite_p4_channel_failed, true);
		return -EPROTO;
	}
}

static int parasite_p4_process_batch(struct parasite_p4_pending **reqs,
				     unsigned int count, u64 *results)
{
	unsigned long deadline;
	u32 status;
	int ret;
	unsigned int shmem_index = 0;
	unsigned int index_map[PARASITE_P4_BATCH_MAX];

	if (!shm) {
		return -ENODEV;
	}

	if (READ_ONCE(parasite_p4_channel_failed)) {
		return -EIO;
	}

	if (kthread_should_stop()) {
		return -ESHUTDOWN;
	}

	/*
	 * Recover a previously timed-out request.
	 */
	ret = parasite_p4_recover_channel();
	if (ret)
		return ret;

	/* 
	 * The shared memory slot must be idle.
	 */
	status = smp_load_acquire(&shm->status);
	if (status != none) {
		return -EBUSY;
	}
	if (!count || count > PARASITE_P4_BATCH_MAX) {
		return -EINVAL;
	}

	/*
	 * Copy the packet int shared memory.
	 */
	// start_ns = ktime_get_ns();
	for (int i = 0; i < count; i++) {
		results[i] = PARASITE_P4_DENY;
		ret = parasite_p4_write_packet(reqs[i], shmem_index);
		if (ret == 0) {
			shm->results[shmem_index] = PARASITE_P4_DENY;
			index_map[shmem_index] = i;
			shmem_index++;
		} else if (ret != -EMSGSIZE && ret != -EFAULT) {
			return ret;
		}
	}

	if (!shmem_index) {
		return 0;
	}
	shm->packet_count = shmem_index;
	parasite_p4_request_pending = true;

	/*
	 * Make packet data visible before publishing
	 * the request to SVSM.
	 */
	smp_store_release(&shm->status, to_svsm);

	deadline = jiffies + msecs_to_jiffies(PARASITE_P4_TIMEOUT_MS);

	/*
	 * Wait for SVSM to finish processing.
	 */
	for (;;) {
		if (kthread_should_stop()) {
			return -ESHUTDOWN;
		}
		status = smp_load_acquire(&shm->status);
		if (status == to_ovs) {
			for (int i = 0; i < shmem_index; i++) {
				results[index_map[i]] =
					READ_ONCE(shm->results[i]);
			}
			smp_store_release(&shm->status, none);
			parasite_p4_request_pending = false;

			return 0;
		}

		/*
		 * Only these intermediate status
		 * are valid while waiting.
		 */
		if (status != to_svsm && status != processing &&
		    status != to_proxy) {
			WRITE_ONCE(parasite_p4_channel_failed, true);
			return -EPROTO;
		}

		/*
		 * SVSM may have stopped responding.
		 * Do not reuse this shared-memory slot.
		 */
		if (time_after_eq(jiffies, deadline)) {
			pr_err("Parasite-P4: timeout: status=%u, current_status=%u\n",
			       status, smp_load_acquire(&shm->status));
			return -ETIMEDOUT;
		}

		/*
		 * Avoid busy-waiting.
		 */
		usleep_range(1, 5);
	}
}

static int parasite_p4_thread(void *data)
{
	struct parasite_p4_pending *reqs[PARASITE_P4_BATCH_MAX];
	u64 results[PARASITE_P4_BATCH_MAX];
	unsigned int count;
	unsigned int i;
	int ret;
	u64 dequeue_ns;

	while (!kthread_should_stop()) {
		wait_event_interruptible(packet_waitq,
					 kthread_should_stop() ||
						 READ_ONCE(pending_qlen) != 0);
		if (kthread_should_stop()) {
			break;
		}

		count = parasite_p4_dequeue_batch(reqs, PARASITE_P4_BATCH_MAX, &dequeue_ns);
		if (!count) {
			continue;
		}

		for(i = 0; i < count; i++) {
			batch_latency_record(&ovs_queue, count, dequeue_ns - reqs[i]->enqueue_ns);
		}

		ret = parasite_p4_process_batch(reqs, count, results);

		if (ret) {
			if (ret != -ESHUTDOWN && ret != -EAGAIN &&
			    ret != -ETIMEDOUT) {
				pr_warn_ratelimited(
					"Parasite-P4: processing failed: %d\n",
					ret);
			}
		}
		for (i = 0; i < count; i++) {
			if (!ret && results[i] == PARASITE_P4_ALLOW &&
			    reqs[i]->mode == PARASITE_P4_MODE_RESUME &&
			    !kthread_should_stop()) {
				int resume_ret;
				resume_ret = ovs_parasite_resume(reqs[i]);
				if (resume_ret) {
					pr_warn_ratelimited(
						"Parasite-P4: resume failed: %d\n",
						resume_ret);
				}
			} else if (!ret && results[i] == PARASITE_P4_DENY) {
				// pr_warn_ratelimited("Parasite-P4: packet dropped\n");
			}
			parasite_p4_pending_free(reqs[i]);
		}
	}
	return 0;
}

static void parasite_p4_queue_shutdown(void)
{
	struct parasite_p4_pending *req;
	unsigned long flags;

	spin_lock_irqsave(&pending_lock, flags);
	pending_stopping = true;
	spin_unlock_irqrestore(&pending_lock, flags);

	if (!IS_ERR_OR_NULL(packet_thread)) {
		kthread_stop(packet_thread);
	}

	packet_thread = NULL;

	while ((req = parasite_p4_dequeue()) != NULL) {
		parasite_p4_pending_free(req);
	}

	batch_latency_print(&ovs_queue);
}

void parasite_p4_shm_exit(void)
{
	unsigned int i;

	// kill kernel thread and queue
	parasite_p4_queue_shutdown();

	if (shm) {
		vunmap(shm);
		shm = NULL;
	}

	if (shm_pages) {
		for (i = 0; i < shm_num_pages; i++) {
			if (shm_pages[i]) {
				put_page(shm_pages[i]);
			}
		}
		kfree(shm_pages);
		shm_pages = NULL;
	}

	shm_num_pages = 0;
	if (shm_file) {
		filp_close(shm_file, NULL);
		shm_file = NULL;
	}
}

int parasite_p4_shm_init(void)
{
	unsigned int i;
	int ret;

	packet_thread = NULL;

	batch_latency_reset(&ovs_queue);

	shm_file = filp_open(PARASITE_P4_SHM_PATH, O_RDWR, 0);
	if (IS_ERR(shm_file)) {
		ret = PTR_ERR(shm_file);
		shm_file = NULL;
		goto error;
	}

	if (!shmem_file(shm_file)) {
		ret = -EINVAL;
		goto error;
	}

	if (i_size_read(file_inode(shm_file)) != PARASITE_P4_SHM_SIZE) {
		ret = -EINVAL;
		goto error;
	}

	shm_num_pages = DIV_ROUND_UP(PARASITE_P4_SHM_SIZE, PAGE_SIZE);

	shm_pages = kcalloc(shm_num_pages, sizeof(*shm_pages), GFP_KERNEL);
	if (!shm_pages) {
		ret = -ENOMEM;
		goto error;
	}

	for (i = 0; i < shm_num_pages; i++) {
		struct page *page;
		page = shmem_read_mapping_page(shm_file->f_mapping, i);
		if (IS_ERR(page)) {
			ret = PTR_ERR(page);
			goto error;
		}
		shm_pages[i] = page;
	}

	shm = vmap(shm_pages, shm_num_pages, VM_MAP, PAGE_KERNEL);
	if (!shm) {
		ret = -ENOMEM;
		goto error;
	}

	pr_info("Parasite-P4: mapped %lu bytes at %p\n",
		(unsigned long)PARASITE_P4_SHM_SIZE, shm);

	memset(shm, 0, PARASITE_P4_SHM_SIZE);

	packet_thread = kthread_run(parasite_p4_thread, NULL, "parasite-p4");
	if (IS_ERR(packet_thread)) {
		ret = PTR_ERR(packet_thread);
		packet_thread = NULL;
		goto error;
	}

	return 0;

error:
	pr_err("Parasite-P4: initialization failed: %d\n", ret);
	parasite_p4_shm_exit();
	return ret;
}

enum parasite_p4_result parasite_p4_hook(struct sk_buff *skb,
					 struct vport *vport,
					 struct sw_flow_key *key)
{
	int err;

	err = parasite_p4_enqueue(skb, key, vport, PARASITE_P4_MODE_RESUME);

	if (err) {
		return PARASITE_P4_DROP;
	}
	return PARASITE_P4_STOLEN;
}

enum parasite_p4_result parasite_p4_tx_hook(struct sk_buff *skb,
					    struct vport *vport)
{
	int err;
	err = parasite_p4_enqueue(skb, NULL, vport, PARASITE_P4_MODE_DIRECT_RX);
	if (err) {
		return PARASITE_P4_DROP;
	}

	return PARASITE_P4_STOLEN;
}

bool parasite_p4_is_vm_port(const struct vport *vport)
{
	return vport->dev && strcmp(vport->dev->name, "tap-p4") == 0;
}
