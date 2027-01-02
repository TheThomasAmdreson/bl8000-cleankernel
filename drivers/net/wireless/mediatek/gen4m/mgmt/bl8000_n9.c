// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 SOC5_0 subband protocol, V10 and EEA wlan_drv_gen4m.ko.
 * .text+103cb0, +104580..105164 and +1079d0..10830c.
 * The firmware request uses the original fixed-width commands. The
 * effective STA channels and powers are limited further by Linux.
 */
#include "precomp.h"
#include "bl8000_wlan.h"
#include "bl8000_n9.h"
#include "bl8000_n9_tables.h"

struct bl_n9_batch {
	struct CMD_SET_DOMAIN_INFO passive, normal;
	struct CMD_SET_COUNTRY_CHANNEL_POWER_LIMIT power[3];
};

static u16 bl_n9_code(const u8 *pair)
{
	return (u16)pair[0] << 8 | pair[1];
}

static const struct bl_n9_domain *
bl_n9_lookup(const struct bl_n9_domain *list, size_t count, u16 country)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		const char *p = list[i].countries;

		/* The last entry has an empty group in each factory table. */
		if (!*p)
			return i + 1 == count ? &list[i] : NULL;
		for (; p[0] && p[1]; p += 2)
			if (bl_n9_code((const u8 *)p) == country)
				return &list[i];
	}
	return NULL;
}

static const struct DOMAIN_SUBBAND_INFO *
bl_n9_find(const struct bl_n9_domain *domain, enum ENUM_BAND band, u8 number)
{
	unsigned int i;

	if (!domain || (band != BAND_2G4 && band != BAND_5G) || !number)
		return NULL;
	for (i = 0; i < MAX_SUBBAND_NUM; ++i) {
		const struct DOMAIN_SUBBAND_INFO *s = &domain->bands[i];
		unsigned int delta;

		if (s->ucBand != band || !s->ucChannelSpan ||
		    !s->ucNumChannels || number < s->ucFirstChannelNum)
			continue;
		delta = number - s->ucFirstChannelNum;
		if (!(delta % s->ucChannelSpan) &&
		    delta / s->ucChannelSpan < s->ucNumChannels)
			return s;
	}
	return NULL;
}

u32 bl_n9_flags(u16 country, enum ENUM_BAND band, u8 number)
{
	const struct bl_n9_domain *normal, *passive;
	const struct DOMAIN_SUBBAND_INFO *s;
	u32 flags = 0;

	normal = bl_n9_lookup(bl_n9_domains, ARRAY_SIZE(bl_n9_domains), country);
	passive = bl_n9_lookup(bl_n9_passive, ARRAY_SIZE(bl_n9_passive), country);
	s = bl_n9_find(normal, band, number);
	if (!s || !passive)
		return IEEE80211_CHAN_DISABLED;
	if (s->fgDfs)
		flags |= IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR;
	if (bl_n9_find(passive, band, number))
		flags |= IEEE80211_CHAN_NO_IR;
	return flags;
}

/* Compress only adjacent, already permitted channels. A gap must
 * never be bridged to make the list fit into the six firmware slots. */
static int bl_n9_append(struct CMD_SET_DOMAIN_INFO *cmd, u8 *used,
			const struct DOMAIN_SUBBAND_INFO *s, u8 number)
{
	struct CMD_SUBBAND_INFO *out;

	if (*used) {
		out = &cmd->rSubBand[*used - 1];
		if (out->ucRegClass == s->ucRegClass && out->ucBand == s->ucBand &&
		    out->ucChannelSpan == s->ucChannelSpan &&
		    out->ucFirstChannelNum + out->ucNumChannels * out->ucChannelSpan == number) {
			++out->ucNumChannels;
			return 0;
		}
	}
	if (*used >= ARRAY_SIZE(cmd->rSubBand))
		return -E2BIG;
	out = &cmd->rSubBand[(*used)++];
	out->ucRegClass = s->ucRegClass;
	out->ucBand = s->ucBand;
	out->ucChannelSpan = s->ucChannelSpan;
	out->ucFirstChannelNum = number;
	out->ucNumChannels = 1;
	return 0;
}

static const struct COUNTRY_POWER_LIMIT_TABLE_DEFAULT *bl_n9_limits_for(u16 country)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bl_n9_limits); ++i) {
		u16 code = bl_n9_code(bl_n9_limits[i].aucCountryCode);

		if (code == country || !code)
			return &bl_n9_limits[i];
	}
	return NULL;
}

/* 61 centre frequencies, including the intermediate ones. Signed
 * firmware values use half-dBm units. All unit masks in the two
 * factory tables are zero. No dynamic or external power overrides. */
static int bl_n9_power(struct bl_n9_batch *batch, u16 country, int ceiling)
{
	const struct COUNTRY_POWER_LIMIT_TABLE_DEFAULT *limits;
	struct CMD_SET_COUNTRY_CHANNEL_POWER_LIMIT *ac = &batch->power[0];
	struct CMD_SET_COUNTRY_CHANNEL_POWER_LIMIT *he = &batch->power[1];
	struct CMD_SET_COUNTRY_CHANNEL_POWER_LIMIT *ant = &batch->power[2];
	unsigned int group, channel, i, j, n = 0;

	BUILD_BUG_ON(sizeof(*ac) != 0x5c0 || MAX_CMD_SUPPORT_CHANNEL_NUM != 61);
	BUILD_BUG_ON(sizeof(struct CMD_CHANNEL_POWER_LIMIT) != 12);
	BUILD_BUG_ON(sizeof(struct CMD_CHANNEL_POWER_LIMIT_HE) != 21);
	BUILD_BUG_ON(ARRAY_SIZE(bl_n9_ranges) != POWER_LIMIT_SUBAND_NUM);
	BUILD_BUG_ON(PWR_LIMIT_NUM != 9 || PWR_LIMIT_HE_NUM != 18);
	BUILD_BUG_ON(PWR_LIMIT_TYPE_COMP_11AC != 0 || PWR_LIMIT_TYPE_COMP_11AX != 2);
	BUILD_BUG_ON(PWR_LIMIT_TYPE_COMP_ANT_V2 != 7);

	limits = bl_n9_limits_for(country);
	if (!limits || limits->ucPwrUnit || ceiling <= 0 || ceiling > 63)
		return -EINVAL;
	ac->u2CountryCode = he->u2CountryCode = bl_n9_code(limits->aucCountryCode);
	ac->ucVersion = he->ucVersion = ant->ucVersion = 1;
	ac->ucLimitType = PWR_LIMIT_TYPE_COMP_11AC;
	he->ucLimitType = PWR_LIMIT_TYPE_COMP_11AX;
	he->fgPwrTblKeep = TRUE;
	/* +104cdc..+104ce0: no entries when both override lists are empty. */
	ant->ucLimitType = PWR_LIMIT_TYPE_COMP_ANT_V2;
	ant->fgPwrTblKeep = TRUE;

	for (group = 0; group < ARRAY_SIZE(bl_n9_ranges); ++group) {
		const struct bl_n9_range *range = &bl_n9_ranges[group];
		int limit = min_t(int, limits->aucPwrLimitSubBand[group], ceiling);

		if (!range->step || limit <= 0)
			return -EINVAL;
		for (channel = range->first; channel <= range->last; channel += range->step) {
			struct CMD_CHANNEL_POWER_LIMIT *a;
			struct CMD_CHANNEL_POWER_LIMIT_HE *h;
			u8 *rates;

			if (n >= MAX_CMD_SUPPORT_CHANNEL_NUM)
				return -EOVERFLOW;
			a = &ac->u.rChannelPowerLimit[n];
			h = &he->u.rChPwrLimtHE[n];
			a->ucCentralCh = h->ucCentralCh = channel;
			rates = (u8 *)a + offsetof(struct CMD_CHANNEL_POWER_LIMIT, cPwrLimitCCK);
			memset(rates, limit, PWR_LIMIT_NUM);
			memset((u8 *)h + offsetof(struct CMD_CHANNEL_POWER_LIMIT_HE,
						  cPwrLimitRU26L), limit, PWR_LIMIT_HE_NUM);
			/* Only decrease a default for a per-rate exception.
			 * The HE override table contains just the terminator. */
			for (i = 0; i < ARRAY_SIZE(bl_n9_rates); ++i) {
				const struct COUNTRY_POWER_LIMIT_TABLE_CONFIGURATION *row =
					&bl_n9_rates[i];
				u16 code = bl_n9_code(row->aucCountryCode);

				if (!code)
					break;
				if (code != ac->u2CountryCode || row->ucCentralCh != channel)
					continue;
				for (j = 0; j < PWR_LIMIT_NUM; ++j) {
					if (row->aucPwrLimit[j] <= 0)
						return -EINVAL;
					rates[j] = min_t(int, limit, row->aucPwrLimit[j]);
				}
				break;
			}
			n++;
		}
	}
	if (n != MAX_CMD_SUPPORT_CHANNEL_NUM)
		return -EINVAL;
	ac->ucNum = he->ucNum = n;
	return 0;
}

/* Called with RTNL held after wiphy registration. Use the lower of
 * the board and kernel limits. Apply the lowest effective ceiling to
 * all centre entries, including ones with no separate Linux channel. */
static int bl_n9_prepare(struct bl_n9_batch *batch, struct ADAPTER *ad,
			 struct wiphy *w, u16 country,
			 const struct CMD_DOMAIN_ACTIVE_CHANNEL_LIST *active)
{
	const struct bl_n9_domain *profile;
	const struct DOMAIN_SUBBAND_INFO *s;
	unsigned int two = active->u1ActiveChNum2g;
	unsigned int count = two + active->u1ActiveChNum5g;
	u8 passive = 0, regular = 0;
	int ceiling = 63, ret;
	unsigned int i;

	BUILD_BUG_ON(BAND_2G4 != 1 || BAND_5G != 2);
	BUILD_BUG_ON(MAX_SUBBAND_NUM != 6 || sizeof(batch->normal) != 56);
	BUILD_BUG_ON(sizeof(struct CMD_SUBBAND_INFO) != 8);
	BUILD_BUG_ON(offsetof(struct CMD_SET_DOMAIN_INFO, uc2G4Bandwidth) != 52);
	if (!count || count > MAX_SUPPORTED_CH_COUNT || active->u1ActiveChNum6g ||
	    ad->rWifiVar.ucSta5gBandwidth > MAX_BW_80MHZ ||
	    ad->rWifiVar.u2CountryCode != country)
		return -EINVAL;
	profile = bl_n9_lookup(bl_n9_domains, ARRAY_SIZE(bl_n9_domains), country);
	if (!profile)
		return -ENODATA;
	batch->normal.u2CountryCode = country;
	batch->normal.uc2G4Bandwidth = ad->rWifiVar.uc2G4BandwidthMode;
	batch->normal.uc5GBandwidth = ad->rWifiVar.uc5GBandwidthMode;
	batch->passive = batch->normal;
	batch->passive.u2IsSetPassiveScan = 1;
	for (i = 0; i < count; i++) {
		const struct CMD_DOMAIN_CHANNEL *c = &active->arChannels[i];
		enum ENUM_BAND band = i < two ? BAND_2G4 : BAND_5G;
		enum nl80211_band index = i < two ? KAL_BAND_2GHZ : KAL_BAND_5GHZ;
		struct ieee80211_channel *ch;
		u32 flags;
		int max_dbm;

		if (!c->u2ChNum || c->u2ChNum > U8_MAX ||
		    (i && i != two && active->arChannels[i - 1].u2ChNum >= c->u2ChNum))
			return -EINVAL;
		s = bl_n9_find(profile, band, c->u2ChNum);
		if (!s)
			return -EACCES;
		ch = ieee80211_get_channel(w, ieee80211_channel_to_frequency(c->u2ChNum, index));
		if (!ch || ch->band != index || ch->hw_value != c->u2ChNum)
			return -EACCES;
		flags = c->eFlags | ch->flags | ch->orig_flags |
			bl_n9_flags(country, band, c->u2ChNum);
		if ((flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ)) ||
		    ((flags & IEEE80211_CHAN_RADAR) &&
		     ch->dfs_state == NL80211_DFS_UNAVAILABLE))
			return -EACCES;
		max_dbm = min(ch->max_power, ch->max_reg_power);
		if (ch->orig_mpwr)
			max_dbm = min(max_dbm, ch->orig_mpwr);
		if (max_dbm <= 0)
			return -ERANGE;
		ceiling = min(ceiling, 2 * min(max_dbm, 30));
		ret = bl_n9_append(&batch->normal, &regular, s, c->u2ChNum);
		if (ret)
			return ret;
		if (flags & (IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR)) {
			ret = bl_n9_append(&batch->passive, &passive, s, c->u2ChNum);
			if (ret)
				return ret;
		}
	}
	return bl_n9_power(batch, country, ceiling);
}

/* Construct everything before enqueue. Gen4m copies the full payload
 * before returning PENDING. This proves queue admission, not firmware
 * acceptance. WMT must unwind on failure, including a partial sequence. */
int bl_n9_submit(struct ADAPTER *ad, struct wiphy *w, u16 country,
		 const struct CMD_DOMAIN_ACTIVE_CHANNEL_LIST *active)
{
	static const enum bl8000_wlan_stage steps[] = {
		BL_WLAN_N9_PASSIVE, BL_WLAN_N9_DOMAIN, BL_WLAN_N9_AC,
		BL_WLAN_N9_HE, BL_WLAN_N9_ANT,
	};
	struct bl_n9_batch *batch;
	enum bl8000_wlan_stage step = BL_WLAN_N9_PLAN;
	unsigned int i = 0;
	int ret = -ENOMEM;
	u8 two = active->u1ActiveChNum2g;
	u8 five = active->u1ActiveChNum5g;

	BUILD_BUG_ON(CMD_ID_SET_DOMAIN_INFO != 0x0f);
	BUILD_BUG_ON(CMD_ID_SET_COUNTRY_POWER_LIMIT != 0x49);
	BUILD_BUG_ON(ARRAY_SIZE(steps) != 2 + ARRAY_SIZE(batch->power));
	batch = kzalloc(sizeof(*batch), GFP_KERNEL);
	if (!batch)
		goto fail;
	ret = bl_n9_prepare(batch, ad, w, country, active);
	if (ret)
		goto fail;

	for (i = 0; i < ARRAY_SIZE(steps); ++i) {
		u8 id = i < 2 ? CMD_ID_SET_DOMAIN_INFO : CMD_ID_SET_COUNTRY_POWER_LIMIT;
		u8 *payload = i == 0 ? (u8 *)&batch->passive :
			      i == 1 ? (u8 *)&batch->normal : (u8 *)&batch->power[i - 2];
		u32 size = i < 2 ? sizeof(batch->normal) : sizeof(batch->power[0]);

		step = steps[i];
		if (bl8000_wlan_last_error() || bl8000_wlan_cmd_error() ||
		    wlanSendSetQueryCmd(ad, id, TRUE, FALSE, FALSE, NULL, NULL,
					size, payload, NULL, 0) != WLAN_STATUS_PENDING) {
			ret = -EIO;
			goto fail;
		}
	}
	kfree(batch);
	bl8000_wlan_note_domain("queued", i, two, five);
	return 0;
fail:
	kfree(batch);
	bl8000_wlan_note_domain("error", i, two, five);
	return bl8000_wlan_fail(step, ret);
}
