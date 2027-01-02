// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 station implementation of the Gen4m subband and Single SKU protocols.
 * MediaTek rlm_domain.c, Motorola Mobility e98a79d085446a96344450da24282c2881fcef63.
 * Factory wlan_drv_gen4m.ko .text+103e30, 103f6c, 105164, 10d428, 10d8e4.
 * cfg80211 owns regulatory decisions. The driver only narrows the set.
 */
#include "precomp.h"
#include "gl_cfg80211.h"
#include "bl8000_wlan.h"
#include "bl8000_n9.h"
#include <asm/unaligned.h>

static struct mtk_regd_control domain;
static DEFINE_SPINLOCK(domain_lock);
static bool submitted;
/* Separate from domain.en, which only the real Single SKU handler sets. */
static bool n9_domain;
static u16 n9_country;

static struct ieee80211_channel *bl_channel(struct wiphy *w,
					    enum ENUM_BAND band, u8 number)
{
	struct ieee80211_supported_band *list;
	enum nl80211_band index;
	int i;

	if (!w || !number || (band != BAND_2G4 && band != BAND_5G))
		return NULL;
	index = band == BAND_2G4 ? KAL_BAND_2GHZ : KAL_BAND_5GHZ;
	list = READ_ONCE(w->bands[index]);
	if (!list || !list->channels || list->n_channels <= 0)
		return NULL;
	for (i = 0; i < list->n_channels; ++i) {
		struct ieee80211_channel *ch = &list->channels[i];
		u32 flags;

		if (ch->hw_value != number || ch->band != index)
			continue;
		flags = READ_ONCE(ch->flags) | ch->orig_flags;
		if ((flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ)) ||
		    ((flags & IEEE80211_CHAN_RADAR) &&
		     READ_ONCE(ch->dfs_state) == NL80211_DFS_UNAVAILABLE))
			return NULL;
		return ch;
	}
	return NULL;
}

u_int8_t rlmIsValidChnl(struct ADAPTER *ad, u8 number, enum ENUM_BAND band)
{
	if (!ad || !ad->prGlueInfo ||
	    (band == BAND_5G && (!ad->fgEnable5GBand || ad->fgIsHw5GBandDisabled)))
		return FALSE;
	return !!bl_channel(wlanGetWiphy(), band, number);
}

/* The notifier serializes writes under RTNL. RX and scan workers may
 * consult the table concurrently. A new table becomes usable only after
 * the complete command has been accepted by the command queue.
 */
static bool bl_flags(enum ENUM_BAND band, u8 number, u32 *out)
{
	struct ieee80211_channel *ch;
	unsigned long irq;
	unsigned int i, end;
	bool found = false;

	ch = bl_channel(wlanGetWiphy(), band, number);
	if (!ch)
		return false;
	spin_lock_irqsave(&domain_lock, irq);
	if (!submitted)
		goto done;
	i = band == BAND_5G ? domain.n_channel_active_2g : 0;
	end = i + (band == BAND_5G ? domain.n_channel_active_5g :
				      domain.n_channel_active_2g);
	for (; i < end; ++i) {
		if (domain.channels[i].u2ChNum == number) {
			*out = domain.channels[i].eFlags | READ_ONCE(ch->flags) |
			       ch->orig_flags;
			found = !(*out & IEEE80211_CHAN_DISABLED);
			break;
		}
	}
done:
	spin_unlock_irqrestore(&domain_lock, irq);
	return found;
}

u_int8_t rlmDomainIsLegalChannel(struct ADAPTER *ad, enum ENUM_BAND band,
				u8 number)
{
	u32 flags;

	return rlmIsValidChnl(ad, number, band) && bl_flags(band, number, &flags);
}

u_int8_t rlmDomainIsLegalDfsChannel(struct ADAPTER *ad, enum ENUM_BAND band,
				   u8 number)
{
	u32 flags;

	return rlmIsValidChnl(ad, number, band) && bl_flags(band, number, &flags) &&
	       (flags & IEEE80211_CHAN_RADAR);
}

u_int8_t rlmDomainIsDfsChnls(struct ADAPTER *ad, u8 number)
{
	return rlmDomainIsLegalDfsChannel(ad, BAND_5G, number);
}

bool bl8000_scan_passive(enum ENUM_BAND band, u8 number)
{
	u32 flags;

	return !bl_flags(band, number, &flags) ||
	       (flags & (IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR));
}

void rlmDomainGetChnlList(struct ADAPTER *ad, enum ENUM_BAND requested,
			 u_int8_t no_dfs, u8 capacity, u8 *count,
			 struct RF_CHANNEL_INFO *out)
{
	struct wiphy *w = wlanGetWiphy();
	unsigned int i, j;
	u8 n = 0;

	if (!count)
		return;
	*count = 0;
	if (!ad || !w || !out || !capacity)
		return;
	for (i = 0; i < 2; ++i) {
		enum ENUM_BAND band = i ? BAND_5G : BAND_2G4;
		unsigned int index = i ? KAL_BAND_5GHZ : KAL_BAND_2GHZ;
		struct ieee80211_supported_band *list = READ_ONCE(w->bands[index]);

		if ((requested != BAND_NULL && requested != band) ||
		    !list || !list->channels || list->n_channels <= 0)
			continue;
		for (j = 0; j < list->n_channels && n < capacity; ++j) {
			struct ieee80211_channel *ch = &list->channels[j];
			u32 flags = READ_ONCE(ch->flags) | ch->orig_flags;

			if (ch->hw_value > U8_MAX || !rlmIsValidChnl(ad, ch->hw_value, band))
				continue;
			/* Before the protocol is known the OS can use this only to
			 * restrict the unregistered band. It is not radio admission.
			 */
			if (bl8000_wlan_domain_bound(ad) &&
			    !bl_flags(band, ch->hw_value, &flags))
				continue;
			if (no_dfs && (flags & IEEE80211_CHAN_RADAR))
				continue;
			out[n].eBand = band;
			out[n].ucChannelNum = ch->hw_value;
			out[n].u2PriChnlFreq = ch->center_freq;
			out[n].eDFS = READ_ONCE(ch->dfs_state);
			++n;
		}
	}
	*count = n;
}

void rlmDomainGetDfsChnls(struct ADAPTER *ad, u8 capacity, u8 *count,
			  struct RF_CHANNEL_INFO *out)
{
	struct RF_CHANNEL_INFO pool[MAX_5G_BAND_CHN_NUM] = {};
	u8 n, i;

	if (!count)
		return;
	*count = 0;
	if (!out || !capacity)
		return;
	rlmDomainGetChnlList(ad, BAND_5G, FALSE, ARRAY_SIZE(pool), &n, pool);
	for (i = 0; i < n && *count < capacity; ++i)
		if (rlmDomainIsDfsChnls(ad, pool[i].ucChannelNum))
			out[(*count)++] = pool[i];
}

u8 rlmDomainGetChannelBw(enum ENUM_BAND band, u8 number)
{
	u32 flags;

	if (!bl_flags(band, number, &flags) ||
	    (flags & IEEE80211_CHAN_NO_HT40) == IEEE80211_CHAN_NO_HT40)
		return MAX_BW_20MHZ;
	if (band == BAND_2G4 || (flags & IEEE80211_CHAN_NO_80MHZ))
		return MAX_BW_40MHZ;
	return MAX_BW_80MHZ;
}

u8 rlmDomainGetCenterChannel(enum ENUM_BAND band, u8 primary,
			     enum ENUM_CHNL_EXT ext)
{
	if (ext == CHNL_EXT_SCA)
		return primary + 2;
	if (ext == CHNL_EXT_SCB)
		return primary - 2;
	return primary;
}

u_int8_t rlmDomainIsValidRfSetting(struct ADAPTER *ad, enum ENUM_BAND band,
				  u8 primary, enum ENUM_CHNL_EXT ext,
				  enum ENUM_CHANNEL_WIDTH width, u8 s1, u8 s2)
{
	struct cfg80211_chan_def chandef = {};
	struct wiphy *w = wlanGetWiphy();
	struct ieee80211_channel *ch = bl_channel(w, band, primary);
	int center, first, n, i;

	if (!ch || !rlmDomainIsLegalChannel(ad, band, primary) || s2)
		return FALSE;
	chandef.chan = ch;
	if (width == CW_20_40MHZ) {
		if (ext == CHNL_EXT_SCN) {
			center = primary;
			n = 1;
			chandef.width = NL80211_CHAN_WIDTH_20_NOHT;
		} else if (ext == CHNL_EXT_SCA || ext == CHNL_EXT_SCB) {
			center = rlmDomainGetCenterChannel(band, primary, ext);
			n = 2;
			chandef.width = NL80211_CHAN_WIDTH_40;
		} else {
			return FALSE;
		}
	} else if (width == CW_80MHZ && band == BAND_5G && primary != 165) {
		center = s1;
		n = 4;
		chandef.width = NL80211_CHAN_WIDTH_80;
	} else {
		return FALSE; /* SOC5_0 profile is HE80. */
	}
	first = center - (n - 1) * 2;
	for (i = 0; i < n; ++i) {
		int sub = first + 4 * i;

		if (sub <= 0 || sub > U8_MAX ||
		    !rlmDomainIsLegalChannel(ad, band, sub))
			return FALSE;
	}
	chandef.center_freq1 = ieee80211_channel_to_frequency(center, ch->band);
	return cfg80211_chandef_valid(&chandef) &&
	       cfg80211_chandef_usable(w, &chandef, IEEE80211_CHAN_DISABLED);
}

enum ENUM_CHNL_EXT rlmSelectSecondaryChannelType(struct ADAPTER *ad,
						  enum ENUM_BAND band, u8 primary)
{
	if (rlmDomainIsValidRfSetting(ad, band, primary, CHNL_EXT_SCA, CW_20_40MHZ, 0, 0))
		return CHNL_EXT_SCA;
	if (rlmDomainIsValidRfSetting(ad, band, primary, CHNL_EXT_SCB, CW_20_40MHZ, 0, 0))
		return CHNL_EXT_SCB;
	return CHNL_EXT_SCN;
}

u_int8_t regd_is_single_sku_en(void)
{
	return READ_ONCE(domain.en);
}

void rlmDomainResetCtrlInfo(u_int8_t force)
{
	unsigned long irq;

	spin_lock_irqsave(&domain_lock, irq);
	if (force || domain.state == REGD_STATE_UNDEFINED) {
		memset(&domain, 0, sizeof(domain));
		n9_domain = false;
		n9_country = 0;
		domain.state = REGD_STATE_INIT;
		domain.alpha2 = COUNTRY_CODE_WW;
		domain.flag = REGD_CTRL_FLAG_SUPPORT_LOCAL_REGD_DB;
		submitted = false;
	}
	spin_unlock_irqrestore(&domain_lock, irq);
}

u_int8_t rlmDomainIsCtrlStateEqualTo(enum regd_state state)
{
	return READ_ONCE(domain.state) == state;
}

enum regd_state rlmDomainGetCtrlState(void)
{
	return READ_ONCE(domain.state);
}

enum regd_state rlmDomainStateTransition(enum regd_state next,
					 struct regulatory_request *req)
{
	enum regd_state old = rlmDomainGetCtrlState();

	switch (next) {
	case REGD_STATE_SET_WW_CORE:
	case REGD_STATE_SET_COUNTRY_USER:
		if (old != REGD_STATE_SET_WW_CORE && old != REGD_STATE_INIT &&
		    old != REGD_STATE_SET_COUNTRY_USER && old != REGD_STATE_SET_COUNTRY_IE)
			return REGD_STATE_INVALID;
		break;
	case REGD_STATE_SET_COUNTRY_DRIVER:
		if (old == REGD_STATE_SET_COUNTRY_USER)
			return REGD_STATE_INVALID;
		break;
	case REGD_STATE_SET_COUNTRY_IE:
		break;
	default:
		return REGD_STATE_INVALID;
	}
	WRITE_ONCE(domain.state, next);
	return next;
}

void rlmDomainSetCountryCode(char *alpha2, u8 size)
{
	if (alpha2 && size == 2 && !domain.isEfuseCountryCodeUsed)
		WRITE_ONCE(domain.alpha2, (u8)alpha2[0] | ((u32)(u8)alpha2[1] << 8));
}

void rlmDomainSetDefaultCountryCode(void)
{
	if (!domain.isEfuseCountryCodeUsed)
		WRITE_ONCE(domain.alpha2, COUNTRY_CODE_WW);
}

u32 rlmDomainGetCountryCode(void)
{
	return READ_ONCE(domain.alpha2);
}

bool rlmDomainIsSameCountryCode(char *alpha2, u8 size)
{
	return alpha2 && size == 2 && rlmDomainGetCountryCode() ==
	       ((u8)alpha2[0] | ((u32)(u8)alpha2[1] << 8));
}

void rlmDomainSetDfsRegion(enum nl80211_dfs_regions region)
{
	WRITE_ONCE(domain.dfs_region, region);
}

enum nl80211_dfs_regions rlmDomainGetDfsRegion(void)
{
	return READ_ONCE(domain.dfs_region);
}

void rlmDomainSetDfsDbdcBand(enum ENUM_DBDC_BN band)
{
	WRITE_ONCE(domain.eDBDCBand, band);
}

enum ENUM_DBDC_BN rlmDomainGetDfsDbdcBand(void)
{
	return READ_ONCE(domain.eDBDCBand);
}

bool rlmDomainIsEfuseUsed(void)
{
	return READ_ONCE(domain.isEfuseCountryCodeUsed);
}

u_int8_t rlmDomainIsUsingLocalRegDomainDataBase(void)
{
	return !!(READ_ONCE(domain.flag) & REGD_CTRL_FLAG_SUPPORT_LOCAL_REGD_DB);
}

struct GLUE_INFO *rlmDomainGetGlueInfo(void)
{
	return READ_ONCE(domain.pGlueInfo);
}

bool bl8000_wlan_domain_bound(struct ADAPTER *ad)
{
	return ad && ad->prGlueInfo && ad->prGlueInfo == rlmDomainGetGlueInfo() &&
	       (!!regd_is_single_sku_en() != READ_ONCE(n9_domain));
}

/* +69b24..+69b6c and +1c0a4..+1c0b8: BL8000 selects by the original
 * two bytes, with no custom subbands and no table index from userspace.
 * Only called after complete validation of the pinned N9 event shape. */
int bl8000_wlan_select_n9(struct ADAPTER *ad)
{
	struct REG_INFO *reg;
	u16 hi, lo;

	if (!ad || !ad->prGlueInfo || !ad->prGlueInfo->fgNvramAvailable ||
	    wlanNvramGetState() != NVRAM_STATE_READY || rlmDomainGetGlueInfo() ||
	    regd_is_single_sku_en() || rlmDomainIsEfuseUsed() ||
	    READ_ONCE(n9_domain) || rlmDomainGetCtrlState() != REGD_STATE_INIT)
		return -ENODATA;
	reg = &ad->prGlueInfo->rRegInfo;
	hi = reg->au2CountryCode[0];
	lo = reg->au2CountryCode[1];
	if ((const void *)reg->prNvramSettings != g_aucNvram ||
	    reg->eRegChannelListMap != REG_CH_MAP_COUNTRY_CODE ||
	    reg->ucRegChannelListIndex || hi != reg->prNvramSettings->aucCountryCode[0] ||
	    lo != reg->prNvramSettings->aucCountryCode[1])
		return -EINVAL;
	if (!((hi == 0 && lo == 0) || (hi == '0' && lo == '0') ||
	      (hi == '9' && lo == '9') ||
	      (hi >= 'A' && hi <= 'Z' && lo >= 'A' && lo <= 'Z')))
		return -EINVAL;
	WRITE_ONCE(n9_country, (hi << 8) | lo);
	WRITE_ONCE(domain.pGlueInfo, ad->prGlueInfo);
	WRITE_ONCE(n9_domain, true);
	return 0;
}

uint32_t rlmDomainExtractSingleSkuInfoFromFirmware(struct ADAPTER *ad, u8 *payload)
{
	const struct SINGLE_SKU_INFO *sku = (const void *)payload;
	u32 code;

	/* Only the independently bound BL8000 profile is used. Do not
	 * also apply cfg80211's legacy driver-provided override.
	 */
	BUILD_BUG_ON(CFG_SUPPORT_SINGLE_SKU_LOCAL_DB != 0);
	if (!ad || !ad->prGlueInfo || !sku || READ_ONCE(n9_domain))
		return WLAN_STATUS_FAILURE;
	/* Factory .text+10d950..10d968 copies all four bytes of the
	 * firmware's fixed region. This discriminates US01 from US.
	 */
	if (sku->isEfuseValid) {
		code = get_unaligned_le32(payload);
		WRITE_ONCE(domain.isEfuseCountryCodeUsed, TRUE);
		if (!rlmDomainIsUsingLocalRegDomainDataBase() ||
		    !bl8000_reg_country_known(code)) {
			WRITE_ONCE(domain.en, FALSE);
			return WLAN_STATUS_NOT_SUPPORTED;
		}
		WRITE_ONCE(domain.alpha2, code);
	}
	WRITE_ONCE(domain.pGlueInfo, ad->prGlueInfo);
	WRITE_ONCE(domain.en, TRUE);
	return WLAN_STATUS_SUCCESS;
}

u8 rlmDomainGetActiveChannelCount(u8 band)
{
	if (band == KAL_BAND_2GHZ)
		return READ_ONCE(domain.n_channel_active_2g);
	if (band == KAL_BAND_5GHZ)
		return READ_ONCE(domain.n_channel_active_5g);
	return 0;
}

void rlmDomainParsingChannel(struct wiphy *w)
{
	struct GLUE_INFO *glue = rlmDomainGetGlueInfo();
	struct CMD_DOMAIN_CHANNEL channels[MAX_SUPPORTED_CH_COUNT] = {};
	unsigned long irq;
	u8 count[2] = {};
	unsigned int n = 0, i, j;

	if (!glue || !bl8000_wlan_domain_bound(glue->prAdapter) ||
	    !w || w != wlanGetWiphy() || !bl8000_sta_regd_ready(w))
		goto invalid;
	for (i = 0; i < 2; ++i) {
		enum ENUM_BAND band = i ? BAND_5G : BAND_2G4;
		unsigned int index = i ? KAL_BAND_5GHZ : KAL_BAND_2GHZ;
		struct ieee80211_supported_band *list = w->bands[index];

		if (!list || !list->channels || list->n_channels <= 0)
			continue;
		for (j = 0; j < list->n_channels; ++j) {
			struct ieee80211_channel *ch = &list->channels[j];

			/* Under RTNL. Keep every existing cfg80211 restriction.
			 * Never write orig_flags, DFS state or power limits.
			 */
			ch->flags |= bl8000_reg_flags(rlmDomainGetCountryCode(),
						      ch->center_freq);
			if (ch->hw_value > U8_MAX)
				goto invalid;
			if (READ_ONCE(n9_domain))
				ch->flags |= bl_n9_flags(READ_ONCE(n9_country), band,
							 ch->hw_value);
			if (!rlmIsValidChnl(glue->prAdapter, ch->hw_value, band))
				continue;
			if (n == ARRAY_SIZE(channels))
				goto invalid;
			channels[n].u2ChNum = ch->hw_value;
			channels[n].eFlags = ch->flags | ch->orig_flags;
			++count[i];
			++n;
		}
	}
	if (n) {
		spin_lock_irqsave(&domain_lock, irq);
		submitted = false;
		memcpy(domain.channels, channels, sizeof(channels));
		domain.n_channel_active_2g = count[0];
		domain.n_channel_active_5g = count[1];
		spin_unlock_irqrestore(&domain_lock, irq);
		return;
	}
invalid:
	spin_lock_irqsave(&domain_lock, irq);
	submitted = false;
	domain.n_channel_active_2g = 0;
	domain.n_channel_active_5g = 0;
	spin_unlock_irqrestore(&domain_lock, irq);
	bl8000_wlan_fail(BL_WLAN_STA_REGD, -ENODATA);
}

/* The optional overrides at .data+7b80 and chip_info+128/+130 are
 * empty. The separate non-SKU tables at .data+6f08 and +7690 are
 * applied in bl8000_n9.c. Never synthesize an all-maximum command.
 */
static int bl_power_profile(struct ADAPTER *ad)
{
	if (!ad || !ad->chip_info || !ad->prGlueInfo ||
	    !ad->prGlueInfo->fgNvramAvailable)
		return -ENODATA;
	if (ad->chip_info->prTxPwrLimitFile ||
	    ad->chip_info->ucTxPwrLimitBatchSize)
		return -EOPNOTSUPP;
	return 0;
}

void txPwrCtrlInit(struct ADAPTER *ad)
{
	LINK_INITIALIZE(&ad->rTxPwr_DefaultList);
	LINK_INITIALIZE(&ad->rTxPwr_DynamicList);
}

void txPwrCtrlLoadConfig(struct ADAPTER *ad)
{
	int ret = bl_power_profile(ad);

	if (ret)
		bl8000_wlan_fail(BL_WLAN_STA_REGD, ret);
}

void txPwrCtrlUninit(struct ADAPTER *ad)
{
	/* There is no dynamic override interface in this build. */
	if (!LINK_IS_EMPTY(&ad->rTxPwr_DefaultList) ||
	    !LINK_IS_EMPTY(&ad->rTxPwr_DynamicList))
		bl8000_wlan_fail(BL_WLAN_QUIESCE, -EIO);
}

int rlmDomainSendCmd(struct ADAPTER *ad)
{
	struct wiphy *w = wlanGetWiphy();
	struct CMD_SET_DOMAIN_INFO_V2 *cmd;
	struct CMD_DOMAIN_ACTIVE_CHANNEL_LIST *active;
	unsigned long irq;
	u32 size, status;
	unsigned int n;
	int ret;

	BUILD_BUG_ON(CMD_ID_SET_DOMAIN_INFO != 0x0f);
	BUILD_BUG_ON(sizeof(struct CMD_SET_DOMAIN_INFO_V2) != 12);
	BUILD_BUG_ON(sizeof(struct CMD_DOMAIN_CHANNEL) != 8);
	/* wlanLoadManufactureData runs before registration. The first
	 * actual domain update comes from the cfg80211 notifier under RTNL.
	 */
	if (!w || !bl8000_sta_regd_ready(w))
		return -EAGAIN;
	ret = bl_power_profile(ad);
	if (ret)
		goto failed;
	if (!bl8000_wlan_domain_bound(ad)) {
		ret = -ENODATA;
		goto failed;
	}
	cmd = kzalloc(sizeof(*cmd) + sizeof(domain.channels), GFP_KERNEL);
	if (!cmd) {
		ret = -ENOMEM;
		goto failed;
	}
	active = &cmd->arActiveChannels;
	spin_lock_irqsave(&domain_lock, irq);
	active->u1ActiveChNum2g = domain.n_channel_active_2g;
	active->u1ActiveChNum5g = domain.n_channel_active_5g;
	n = active->u1ActiveChNum2g + active->u1ActiveChNum5g;
	if (n && n <= ARRAY_SIZE(domain.channels))
		memcpy(active->arChannels, domain.channels, n * sizeof(domain.channels[0]));
	spin_unlock_irqrestore(&domain_lock, irq);
	if (!n || n > ARRAY_SIZE(domain.channels)) {
		kfree(cmd);
		ret = -ENODATA;
		goto failed;
	}
	if (READ_ONCE(n9_domain)) {
		ret = bl_n9_submit(ad, w, READ_ONCE(n9_country), active);
	} else {
		cmd->u4CountryCode = rlmDomainGetCountryCode();
		cmd->uc2G4Bandwidth = ad->rWifiVar.uc2G4BandwidthMode;
		cmd->uc5GBandwidth = ad->rWifiVar.uc5GBandwidthMode;
		size = sizeof(*cmd) + n * sizeof(domain.channels[0]);
		status = wlanSendSetQueryCmd(ad, CMD_ID_SET_DOMAIN_INFO, TRUE,
					     FALSE, FALSE, NULL, NULL, size,
					     (u8 *)cmd, NULL, 0);
		ret = status == WLAN_STATUS_PENDING || status == WLAN_STATUS_SUCCESS ?
			0 : -EIO;
		bl8000_wlan_note_domain(ret ? "error" : "queued", !ret,
					active->u1ActiveChNum2g, active->u1ActiveChNum5g);
	}
	kfree(cmd);
	if (ret)
		goto failed;
	spin_lock_irqsave(&domain_lock, irq);
	submitted = true;
	spin_unlock_irqrestore(&domain_lock, irq);
	return 0;
failed:
	spin_lock_irqsave(&domain_lock, irq);
	submitted = false;
	spin_unlock_irqrestore(&domain_lock, irq);
	return bl8000_wlan_fail(BL_WLAN_STA_REGD, ret);
}

void rlmDomainSendInfoToFirmware(struct ADAPTER *ad)
{
	struct wiphy *w = wlanGetWiphy();

	if (!bl8000_wlan_domain_bound(ad) || !w || !bl8000_sta_regd_ready(w)) {
		bl8000_wlan_fail(BL_WLAN_STA_REGD, -ENODATA);
		return;
	}
	mtk_reg_notify(w, NULL);
	if (!READ_ONCE(submitted))
		bl8000_wlan_fail(BL_WLAN_STA_REGD, -EIO);
}
