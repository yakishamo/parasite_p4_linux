#ifndef PARASITE_P4_BATCH_LATENCY_H
#define PARASITE_P4_BATCH_LATENCY_H

#include <linux/types.h>
#include <linux/math64.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/timekeeping.h>

struct batch_latency_stat {
	u64 count;
	u64 total_ns;
	u64 min_ns;
	u64 max_ns;
};

struct batch_latency_stats {
	const char *name;
	unsigned int max_batch;
	struct batch_latency_stat *stats;
};

#define DEFINE_BATCH_LATENCY_STATS(_var, _name, _max)                \
	static struct batch_latency_stat _var##_storage[(_max) + 1]; \
	static struct batch_latency_stats _var = {                   \
		.name = (_name),                                     \
		.max_batch = (_max),                                 \
		.stats = _var##_storage,                             \
	}

static inline void batch_latency_reset(struct batch_latency_stats *latency)
{
	memset(latency->stats, 0,
	       sizeof(*latency->stats) * (latency->max_batch + 1));
}

static inline void batch_latency_record(struct batch_latency_stats *latency,
					unsigned int batch, u64 elapsed_ns)
{
	struct batch_latency_stat *s;

	if (!batch || batch > latency->max_batch) {
		return;
	}

	s = &latency->stats[batch];

	if (!s->count || elapsed_ns < s->min_ns) {
		s->min_ns = elapsed_ns;
	}

	if (elapsed_ns > s->max_ns) {
		s->max_ns = elapsed_ns;
	}

	s->count++;
	s->total_ns += elapsed_ns;
}

static inline void
batch_latency_print(const struct batch_latency_stats *latency)
{
	const struct batch_latency_stat *s;
	unsigned int i;

	for (i = 1; i <= latency->max_batch; i++) {
		s = &latency->stats[i];

		if (!s->count)
			continue;

		pr_info("%s: batch=%u count=%llu "
			"avg=%llu ns min=%llu ns max=%llu ns\n",
			latency->name, i, (unsigned long long)s->count,
			(unsigned long long)div64_u64(s->total_ns, s->count),
			(unsigned long long)s->min_ns,
			(unsigned long long)s->max_ns);
	}
}

#endif
