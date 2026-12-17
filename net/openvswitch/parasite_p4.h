#ifndef _PARASITE_P4_H
#define _PARASITE_P4_H

enum parasite_p4_result {
    PARASITE_P4_PASS,
    PARASITE_P4_DROP,
	PARASITE_P4_STOLEN,
};

enum parasite_p4_mode {
	PARASITE_P4_MODE_RESUME = 0,
	PARASITE_P4_MODE_DIRECT_RX = 1,
};

struct sk_buff;
struct vport;
struct sw_flow_key;

int parasite_p4_shm_init(void);
void parasite_p4_shm_exit(void);
enum parasite_p4_result parasite_p4_hook(struct sk_buff* skb, struct vport* vport, struct sw_flow_key *key);
enum parasite_p4_result parasite_p4_tx_hook(struct sk_buff* skb, struct vport* vport);
bool parasite_p4_is_vm_port(const struct vport *vport);

#endif /* _PARASITE_P4_H */
