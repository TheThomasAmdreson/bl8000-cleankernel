/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_MD1_PG_H
#define MT6877_MD1_PG_H

/* The MD transition in Image +0x642600 polls only PWR_STATUS.
 * The provider checks an owned shutdown and both bus protections.
 * Only the observation is repeated, never the transition itself.
 */
#define MD1_PG_LIMIT 24

struct md1_pg_log {
	const char *where;
	const char *first;
	const char *last;
	const char *proof;
	u32 sequence;
	unsigned int reads;
	int error;
};

/* Process context. Each sample releases the provider spinlock before
 * the delay. Only a transition read may be transient.
 * Never retry a latched provider failure, even if its errno is EAGAIN.
 */
static int md1_pg_wait(struct clk *gate, u32 owned_off, bool expected,
		       struct md1_pg_log *log)
{
	struct mt6877_md1_pg_sample sample;
	unsigned int stable = 0;
	u8 previous = 0;
	int ret;

	for (;;) {
		ret = mt6877_md1_pg_read(gate, owned_off, &sample);
		if (!log->reads++)
			log->first = sample.label;
		if (stable && (previous != sample.bits ||
			       log->sequence != sample.sequence))
			stable = 0;
		previous = sample.bits;
		log->sequence = sample.sequence;
		log->last = sample.label;
		log->proof = sample.proof;
		if (ret && !(ret == -EAGAIN && sample.retryable))
			break;
		if (!ret && sample.on == expected) {
			if (++stable == 2)
				break;
			ret = -EAGAIN;
		} else {
			stable = 0;
			if (!ret)
				ret = -EBUSY;
		}
		if (log->reads >= MD1_PG_LIMIT)
			break;
		usleep_range(500, 1000);
	}
	log->error = ret;
	return ret;
}
#endif
