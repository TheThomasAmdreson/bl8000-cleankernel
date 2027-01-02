/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CLK_MT6877_MD1_STATE_H
#define CLK_MT6877_MD1_STATE_H

/* Image +641f78..64200c, LK +1c2e0..1c320. These two complete masks
 * are also the ones used when requesting protection in the first place. */
#define MD1_INFRA_PROTECT	0x00000080U
#define MD1_BUS_PROTECT		0x01010004U

#ifdef CONFIG_MTK_ECCCI_DRIVER
struct mt6877_md1_observation {
	u32 primary, secondary, control, iso;
	u32 infra_ack, md_ack;
	u32 sequence;
	bool completed;
};

/* Only the driver owning the just-completed MD shutoff may accept an
 * off state. The secondary status can stay high (0.13.4, run.hbabgN).
 * Both factory routines wait on primary alone, then isolate both bucks
 * and assert reset. Never classify another split, or guess from a single
 * status bit. Keep the raw label even when the off is corroborated. */
static int mt6877_md1_decode(const struct mt6877_md1_observation *r,
			      u32 owned_off, struct mt6877_md1_pg_sample *s)
{
	static const char * const states[] = {
		"off", "p0s0r1", "p0s1r0", "p0s1r1",
		"p1s0r0", "p1s0r1", "p1s1r0", "on",
	};
	u32 iso = r->iso & (BIT(0) | BIT(1));

	*s = (struct mt6877_md1_pg_sample){
		.label = "invalid", .proof = "invalid", .sequence = r->sequence,
	};
	if (r->primary == U32_MAX || r->secondary == U32_MAX ||
	    r->control == U32_MAX || r->iso == U32_MAX)
		return -EIO;

	s->bits = ((r->primary & BIT(0)) << 2) |
		  ((r->secondary & BIT(0)) << 1) |
		  !!(r->control & PWR_ON);
	s->label = states[s->bits];
	if (s->bits == 7) {
		if (!(r->control & PWR_RST_B))
			s->proof = "reset";
		else if (iso)
			s->proof = "isolation";
		else {
			s->proof = "on";
			s->on = true;
			return 0;
		}
	} else if (s->bits == 0 || s->bits == 2) {
		if (!r->completed || !owned_off || r->sequence != owned_off) {
			s->proof = "owner";
			return -ESTALE;
		}
		if (r->infra_ack == U32_MAX || r->md_ack == U32_MAX)
			return -EIO;
		if (r->control & PWR_RST_B)
			s->proof = "reset";
		else if (iso != (BIT(0) | BIT(1)))
			s->proof = "isolation";
		else if ((r->infra_ack & MD1_INFRA_PROTECT) != MD1_INFRA_PROTECT)
			s->proof = "infra-ack";
		else if ((r->md_ack & MD1_BUS_PROTECT) != MD1_BUS_PROTECT)
			s->proof = "md-ack";
		else {
			s->proof = s->bits ? "isolated" : "off";
			return 0;
		}
	} else {
		s->proof = "split";
	}
	s->retryable = true;
	return -EAGAIN;
}
#endif
#endif
