// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 factory rule tables. Recovered from wlan_drv_gen4m.ko .rodata
 * and the relocations of g_prRegRuleTable. Reference layout from MediaTek
 * Gen4m reg_rule.c and rlm_domain.c, Motorola e98a79d085446a96344450da24282c2881fcef63.
 *
 * Keep the board table independent of cfg80211's regulatory database.
 * It can only restrict the current channel flags. No custom regulatory
 * registration, country hint, EIRP change or active scan on DFS.
 */
#include "precomp.h"

struct bl_range {
	u16 low_mhz, high_mhz, max_bw, flags;
};

struct bl_profile {
	u32 code;
	const struct bl_range *ranges;
	size_t count;
};

#define BL_PROFILE(c, name) { (c), name, ARRAY_SIZE(name) }

/* .rodata+0x74988 */
static const struct bl_range bl_default_regdom_ww[] = {
	{ 2402, 2482, 40, 0 },
	{ 2474, 2494, 20, 0 },
	{ 5140, 5360, 80, 0 },
	{ 5460, 5860, 80, 0 },
};

/* .rodata+0x74d70 */
static const struct bl_range bl_regdom_us01[] = {
	{ 2402, 2472, 40, 0 },
	{ 5170, 5250, 40, 0 },
	{ 5250, 5330, 40, NL80211_RRF_DFS },
	{ 5490, 5600, 40, NL80211_RRF_DFS },
	{ 5650, 5710, 40, NL80211_RRF_DFS },
	{ 5735, 5835, 40, 0 },
};

/* .rodata+0x74fd0 */
static const struct bl_range bl_regdom_us[] = {
	{ 2402, 2472, 40, 0 },
	{ 5170, 5250, 80, NL80211_RRF_AUTO_BW },
	{ 5250, 5330, 80, NL80211_RRF_DFS | NL80211_RRF_AUTO_BW },
	{ 5490, 5730, 160, NL80211_RRF_DFS },
	{ 5735, 5835, 80, 0 },
};

/* .rodata+0x751d0 */
static const struct bl_range bl_regdom_cn[] = {
	{ 2402, 2482, 40, 0 },
	{ 5170, 5250, 80, NL80211_RRF_AUTO_BW },
	{ 5250, 5330, 80, NL80211_RRF_DFS | NL80211_RRF_AUTO_BW },
	{ 5735, 5835, 80, 0 },
};

/* .rodata+0x75370 */
static const struct bl_range bl_regdom_cz_nl[] = {
	{ 2402, 2472, 40, 0 },
	{ 2457, 2482, 40, 0 },
	{ 5170, 5250, 80, 0 },
	{ 5250, 5330, 80, NL80211_RRF_DFS },
	{ 5490, 5710, 160, NL80211_RRF_DFS },
};

/* .rodata+0x75570 */
static const struct bl_range bl_regdom_jp[] = {
	{ 2402, 2482, 40, 0 },
	{ 2474, 2494, 20, NL80211_RRF_NO_OFDM },
	{ 4910, 4990, 40, 0 },
	{ 5030, 5090, 40, 0 },
	{ 5170, 5250, 80, NL80211_RRF_AUTO_BW },
	{ 5250, 5330, 80, NL80211_RRF_DFS | NL80211_RRF_AUTO_BW },
	{ 5490, 5710, 160, NL80211_RRF_DFS },
};

/* .rodata+0x75830 */
static const struct bl_range bl_regdom_tr[] = {
	{ 2402, 2482, 40, 0 },
	{ 5170, 5250, 80, NL80211_RRF_AUTO_BW },
	{ 5250, 5330, 80, NL80211_RRF_DFS | NL80211_RRF_AUTO_BW },
	{ 5490, 5710, 160, NL80211_RRF_DFS },
};

static const struct bl_profile bl_profiles[] = {
	BL_PROFILE(0x3030, bl_default_regdom_ww), /* +10cfcc, "00" */
	BL_PROFILE(0x3939, bl_default_regdom_ww), /* +7499c, "99" */
	BL_PROFILE(0x31305355, bl_regdom_us01), /* US01 */
	BL_PROFILE(0x00005355, bl_regdom_us), /* US */
	BL_PROFILE(0x00004e43, bl_regdom_cn), /* CN */
	BL_PROFILE(0x00004c4e, bl_regdom_cz_nl), /* NL */
	BL_PROFILE(0x00005a43, bl_regdom_cz_nl), /* CZ */
	BL_PROFILE(0x0000504a, bl_regdom_jp), /* JP */
	BL_PROFILE(0x00005254, bl_regdom_tr), /* TR */
};

static const struct bl_profile *bl_profile_lookup(u32 country)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bl_profiles); ++i)
		if (country == bl_profiles[i].code)
			return &bl_profiles[i];
	return NULL;
}

bool bl8000_reg_country_known(u32 country)
{
	return !!bl_profile_lookup(country);
}

/* .text+10d674..10d75c falls back to default_regdom_ww. The caller
 * rejects unknown fixed board regions before reaching this fallback.
 * Never merge neighboring AUTO_BW windows into a wider channel.
 */
u32 bl8000_reg_flags(u32 country, unsigned int center_mhz)
{
	const struct bl_profile *profile = bl_profile_lookup(country);
	unsigned int i;
	u32 flags = IEEE80211_CHAN_NO_160MHZ;
	bool found = false;

	if (!profile)
		profile = &bl_profiles[0];
	for (i = 0; i < profile->count; ++i) {
		const struct bl_range *r = &profile->ranges[i];

		if (center_mhz < r->low_mhz + 10 || center_mhz + 10 > r->high_mhz)
			continue;
		found = true;
		if (r->flags & NL80211_RRF_NO_OFDM)
			flags |= IEEE80211_CHAN_NO_OFDM;
		if (r->flags & NL80211_RRF_DFS)
			flags |= IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR;
		if (r->max_bw < 80)
			flags |= IEEE80211_CHAN_NO_80MHZ;
		if (r->max_bw < 40 || center_mhz < r->low_mhz + 30)
			flags |= IEEE80211_CHAN_NO_HT40MINUS;
		if (r->max_bw < 40 || center_mhz + 30 > r->high_mhz)
			flags |= IEEE80211_CHAN_NO_HT40PLUS;
	}
	return found ? flags : flags | IEEE80211_CHAN_DISABLED;
}
