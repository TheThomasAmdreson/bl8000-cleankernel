// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 SOC5_0 AXI, Linux 4.19.191. Selected Wi-Fi paths from Gen4m
 * e98a79d085446a96344450da24282c2881fcef63 and wlan_drv_gen4m.ko.
 * WMT owns power and lifetime. A client is visible only after a real
 * cold adapter start. No secondary interface or userspace control node.
 */
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/sched/task.h>
#include <linux/slab.h>

#include "precomp.h"
#include "gl_cfg80211.h"
#include "gl_rst.h"
#include "bl8000_wlan.h"
#include <connfem_api.h>
#include "mgmt/rlm_domain.h"

struct semaphore g_halt_sem;
int g_u4HaltFlag = 1;
int g_u4WlanInitFlag;
enum ENUM_NVRAM_STATE g_NvramFsm = NVRAM_STATE_INIT;
uint8_t g_aucNvram[MAX_CFG_FILE_WIFI_REC_SIZE] __aligned(8);
uint8_t g_aucNvram_OnlyPreCal[MAX_CFG_FILE_WIFI_RECAL_SIZE] __aligned(8);
struct wireless_dev *gprWdev[KAL_AIS_NUM];
struct net_device *gPrDev;
uint8_t aucDebugModule[DBG_MODULE_NUM];
uint32_t au4LogLevel[ENUM_WIFI_LOG_MODULE_NUM];
phys_addr_t gConEmiPhyBaseFinal;
unsigned long long gConEmiSizeFinal;

static struct lock_class_key sta_spin_keys[SPIN_LOCK_NUM] __maybe_unused;

/* Immutable factory tables, .data+0x32f8, +0x3760 and +0x3678.
 * Each wiphy gets a fresh copy. Kernel regulatory restrictions and
 * hardware limits are applied before any WLAN interface appears.
 */
#define BL_CH2(_channel, _freq, _flags)		\
{						\
	.band               = KAL_BAND_2GHZ,	\
	.center_freq        = (_freq),		\
	.hw_value           = (_channel),	\
	.flags              = (_flags),		\
	.max_antenna_gain   = 0,		\
	.max_power          = 30,		\
}
static const struct ieee80211_channel mtk_2ghz_channels[] = {
	BL_CH2(1, 2412, 0),
	BL_CH2(2, 2417, 0),
	BL_CH2(3, 2422, 0),
	BL_CH2(4, 2427, 0),
	BL_CH2(5, 2432, 0),
	BL_CH2(6, 2437, 0),
	BL_CH2(7, 2442, 0),
	BL_CH2(8, 2447, 0),
	BL_CH2(9, 2452, 0),
	BL_CH2(10, 2457, 0),
	BL_CH2(11, 2462, 0),
	BL_CH2(12, 2467, 0),
	BL_CH2(13, 2472, 0),
	BL_CH2(14, 2484, 0),
};

#define BL_CH5(_channel, _flags)					\
{									\
	.band               = KAL_BAND_5GHZ,				\
	.center_freq        =						\
		(((_channel >= 182) && (_channel <= 196)) ?		\
		(4000 + (5 * (_channel))) : (5000 + (5 * (_channel)))),	\
	.hw_value           = (_channel),				\
	.flags              = (_flags),					\
	.max_antenna_gain   = 0,					\
	.max_power          = 30,					\
}

static const struct ieee80211_channel mtk_5ghz_channels[] = {
	/* UNII-1 */
	BL_CH5(36, 0),
	BL_CH5(40, 0),
	BL_CH5(44, 0),
	BL_CH5(48, 0),
	/* UNII-2 */
	BL_CH5(52, IEEE80211_CHAN_RADAR),
	BL_CH5(56, IEEE80211_CHAN_RADAR),
	BL_CH5(60, IEEE80211_CHAN_RADAR),
	BL_CH5(64, IEEE80211_CHAN_RADAR),
	/* UNII-2e */
	BL_CH5(100, IEEE80211_CHAN_RADAR),
	BL_CH5(104, IEEE80211_CHAN_RADAR),
	BL_CH5(108, IEEE80211_CHAN_RADAR),
	BL_CH5(112, IEEE80211_CHAN_RADAR),
	BL_CH5(116, IEEE80211_CHAN_RADAR),
	BL_CH5(120, IEEE80211_CHAN_RADAR),
	BL_CH5(124, IEEE80211_CHAN_RADAR),
	BL_CH5(128, IEEE80211_CHAN_RADAR),
	BL_CH5(132, IEEE80211_CHAN_RADAR),
	BL_CH5(136, IEEE80211_CHAN_RADAR),
	BL_CH5(140, IEEE80211_CHAN_RADAR),
	BL_CH5(144, IEEE80211_CHAN_RADAR),
	/* UNII-3 */
	BL_CH5(149, 0),
	BL_CH5(153, 0),
	BL_CH5(157, 0),
	BL_CH5(161, 0),
	BL_CH5(165, 0)
};

#define BL_RATE(_rate, _rateid, _flags)	\
{						\
	.bitrate    = (_rate),			\
	.hw_value   = (_rateid),		\
	.flags      = (_flags),			\
}

/* for cfg80211 - rate table */
static const struct ieee80211_rate mtk_rates[] = {
	BL_RATE(10, 0x1000, 0),
	BL_RATE(20, 0x1001, 0),
	BL_RATE(55, 0x1002, 0),
	BL_RATE(110, 0x1003, 0),	/* 802.11b */
	BL_RATE(60, 0x2000, 0),
	BL_RATE(90, 0x2001, 0),
	BL_RATE(120, 0x2002, 0),
	BL_RATE(180, 0x2003, 0),
	BL_RATE(240, 0x2004, 0),
	BL_RATE(360, 0x2005, 0),
	BL_RATE(480, 0x2006, 0),
	BL_RATE(540, 0x2007, 0),	/* 802.11a/g */
};

static const struct ieee80211_sta_ht_cap sta_ht = {
	.ht_supported = true,
	.cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 | IEEE80211_HT_CAP_SM_PS |
	       IEEE80211_HT_CAP_GRN_FLD | IEEE80211_HT_CAP_SGI_20 |
	       IEEE80211_HT_CAP_SGI_40,
	.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
	.ampdu_density = IEEE80211_HT_MPDU_DENSITY_NONE,
	.mcs = {
		.rx_mask = { 0xff },
		.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
	},
};

static const struct ieee80211_sta_vht_cap sta_vht = {
	.vht_supported = true,
	/* .data+0x3da0. Restrict this profile to 80 MHz. */
	.cap = 0x18ba & ~IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK,
	.vht_mcs = {
		.rx_mcs_map = cpu_to_le16(0xfffa),
		.rx_highest = cpu_to_le16(867),
		.tx_mcs_map = cpu_to_le16(0xfffa),
		.tx_highest = cpu_to_le16(867),
	},
};

static const struct ieee80211_sband_iftype_data sta_he = {
	.types_mask = BIT(NL80211_IFTYPE_STATION),
	.he_cap = {
		.has_he = true,
		.he_cap_elem = {
			.mac_cap_info[0] = IEEE80211_HE_MAC_CAP0_HTC_HE,
			.mac_cap_info[3] = IEEE80211_HE_MAC_CAP3_OMI_CONTROL,
			.phy_cap_info[0] =
				IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G,
		},
		.he_mcs_nss_supp = {
			.rx_mcs_80 = cpu_to_le16(0xfffa),
			.tx_mcs_80 = cpu_to_le16(0xfffa),
		},
	},
};

/* Only suites with an actual STA install path. In particular the
 * generic driver returned success without installing BIP-GMAC-256.
 */
static const u32 sta_ciphers[] = {
	WLAN_CIPHER_SUITE_CCMP, WLAN_CIPHER_SUITE_AES_CMAC,
	WLAN_CIPHER_SUITE_GCMP, WLAN_CIPHER_SUITE_GCMP_256,
	/* Linux 4.19 has a single list. sta_security and add_key
	 * independently enforce the receive-only group role for TKIP.
	 */
	WLAN_CIPHER_SUITE_TKIP,
};

/* Publish only the station selectors accepted by sta_security(). */
static const u32 sta_akms[] = {
	WLAN_AKM_SUITE_8021X, WLAN_AKM_SUITE_PSK,
	WLAN_AKM_SUITE_8021X_SHA256, WLAN_AKM_SUITE_PSK_SHA256,
	WLAN_AKM_SUITE_SAE,
};

static const u32 bl_role_akm[] = { WLAN_AKM_SUITE_PSK };

static const struct wiphy_iftype_akm_suites sta_iftype_akms[] = {
	{
		.iftypes_mask = BIT(NL80211_IFTYPE_AP) | BIT(NL80211_IFTYPE_P2P_GO) |
				BIT(NL80211_IFTYPE_P2P_CLIENT),
		.akm_suites = bl_role_akm,
		.n_akm_suites = ARRAY_SIZE(bl_role_akm),
	},
	{
		.iftypes_mask = BIT(NL80211_IFTYPE_STATION),
		.akm_suites = sta_akms,
		.n_akm_suites = ARRAY_SIZE(sta_akms),
	},
};

static void sta_bands(struct bl8000_sta *sta)
{
	struct wiphy *w = sta->wdev.wiphy;
	unsigned int i;

	BUILD_BUG_ON(sizeof(sta->ch2) != sizeof(mtk_2ghz_channels));
	BUILD_BUG_ON(sizeof(sta->ch5) != sizeof(mtk_5ghz_channels));
	BUILD_BUG_ON(sizeof(sta->rates) != sizeof(mtk_rates));
	memcpy(sta->ch2, mtk_2ghz_channels, sizeof(sta->ch2));
	memcpy(sta->ch5, mtk_5ghz_channels, sizeof(sta->ch5));
	memcpy(sta->rates, mtk_rates, sizeof(sta->rates));
	sta->band[0].band = KAL_BAND_2GHZ;
	sta->band[0].channels = sta->ch2;
	sta->band[0].n_channels = ARRAY_SIZE(sta->ch2);
	sta->band[0].bitrates = sta->rates;
	sta->band[0].n_bitrates = ARRAY_SIZE(sta->rates);
	sta->band[1].band = KAL_BAND_5GHZ;
	sta->band[1].channels = sta->ch5;
	sta->band[1].n_channels = ARRAY_SIZE(sta->ch5);
	sta->band[1].bitrates = sta->rates + 4;
	sta->band[1].n_bitrates = ARRAY_SIZE(sta->rates) - 4;
	sta->band[1].vht_cap = sta_vht;
	for (i = 0; i < ARRAY_SIZE(sta->band); i++) {
		sta->band[i].ht_cap = sta_ht;
		sta->band[i].n_iftype_data = 1;
		sta->band[i].iftype_data = &sta_he;
		w->bands[sta->band[i].band] = &sta->band[i];
	}
	w->interface_modes = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_AP) |
			     BIT(NL80211_IFTYPE_P2P_GO) | BIT(NL80211_IFTYPE_P2P_CLIENT);
	w->flags |= WIPHY_FLAG_HAVE_AP_SME | WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL |
		    WIPHY_FLAG_OFFCHAN_TX;
	w->max_remain_on_channel_duration = 5000;
	w->max_ap_assoc_sta = P2P_MAXIMUM_CLIENT_COUNT;
	w->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	w->cipher_suites = sta_ciphers;
	w->n_cipher_suites = ARRAY_SIZE(sta_ciphers);
	w->iftype_akm_suites = sta_iftype_akms;
	w->num_iftype_akm_suites = ARRAY_SIZE(sta_iftype_akms);
	w->max_scan_ssids = SCN_SSID_MAX_NUM;
	w->max_scan_ie_len = 512;
	w->mgmt_stypes = bl8000_sta_stypes;
	w->flags |= WIPHY_FLAG_SUPPORTS_FW_ROAM;
	w->features |= NL80211_FEATURE_SAE;
	w->features |= NL80211_FEATURE_SCAN_RANDOM_MAC_ADDR;
	cfg80211_regd_set_wiphy(w);
}

/* Restrict the bands using calibration before wiphy_register. The
 * complete kernel channel map is submitted only after registration.
 */
void wlanUpdateChannelTable(struct GLUE_INFO *glue)
{
	struct bl8000_sta *sta;

	if (!glue || !glue->prAdapter || !glue->prDevHandler)
		return;
	sta = wiphy_priv(glue->prDevHandler->ieee80211_ptr->wiphy);
	if (!READ_ONCE(sta->wiphy_registered) &&
	    !glue->prAdapter->fgEnable5GBand)
		sta->wdev.wiphy->bands[KAL_BAND_5GHZ] = NULL;
}

void wlanDebugInit(void)
{
	memset(aucDebugModule, 0, sizeof(aucDebugModule));
	memset(au4LogLevel, 0, sizeof(au4LogLevel));
}

void wlanNvramSetState(enum ENUM_NVRAM_STATE state)
{
	WRITE_ONCE(g_NvramFsm, state);
}

enum ENUM_NVRAM_STATE wlanNvramGetState(void)
{
	return READ_ONCE(g_NvramFsm);
}

/* AXI supplies a checked, local calibration record before powering up.
 * Preserve the original GLUE_INFO to REG_INFO handoff, never register
 * a buffer writer or expose the calibration contents.
 */
static int glLoadNvram(struct GLUE_INFO *glue, struct REG_INFO *reg)
{
	struct WIFI_CFG_PARAM_STRUCT *nv = (void *)g_aucNvram;

	BUILD_BUG_ON(sizeof(g_aucNvram) != 8192);
	BUILD_BUG_ON(sizeof(g_aucNvram_OnlyPreCal) != 512);
	BUILD_BUG_ON(sizeof(*nv) > sizeof(g_aucNvram));
	if (wlanNvramGetState() != NVRAM_STATE_READY)
		return -ENODATA;
	reg->prNvramSettings = nv;
	memcpy(reg->aucMacAddr, nv->aucMacAddress, PARAM_MAC_ADDR_LEN);
	reg->au2CountryCode[0] = nv->aucCountryCode[0];
	reg->au2CountryCode[1] = nv->aucCountryCode[1];
	reg->ucSupport5GBand = nv->ucSupport5GBand;
	reg->ucEnable5GBand = nv->ucEnable5GBand;
	reg->eRegChannelListMap = 0;
	reg->ucRegChannelListIndex = 0;
	glue->fgNvramAvailable = TRUE;
	return 0;
}

struct GLUE_INFO *wlanGetGlueInfo(void)
{
	struct net_device *dev;
	struct NETDEV_PRIVATE_GLUE_INFO *p;
	struct GLUE_INFO *glue = NULL;

	rcu_read_lock();
	dev = READ_ONCE(gPrDev);
	if (dev) {
		p = netdev_priv(dev);
		glue = p->prGlueInfo;
	}
	rcu_read_unlock();
	return glue;
}

static struct bl8000_sta *sta_from_dev(struct net_device *dev)
{
	return wiphy_priv(dev->ieee80211_ptr->wiphy);
}

static void sta_multicast_work(struct work_struct *work)
{
	struct bl8000_sta *sta = container_of(to_delayed_work(work),
					      struct bl8000_sta, multicast);
	struct net_device *dev = sta->wdev.netdev;
	struct GLUE_INFO *glue = sta->glue;
	struct netdev_hw_addr *ha;
	u8 list[MAX_NUM_GROUP_ADDR][ETH_ALEN];
	u32 filter = 0, len = 0, n = 0;

	if (!wlanIsDriverReady(glue) || READ_ONCE(sta->shutting_down))
		return;
	netif_addr_lock_bh(dev);
	if (dev->flags & IFF_BROADCAST)
		filter |= PARAM_PACKET_FILTER_BROADCAST;
	if (dev->flags & IFF_MULTICAST) {
		if ((dev->flags & IFF_ALLMULTI) ||
		    netdev_mc_count(dev) > MAX_NUM_GROUP_ADDR) {
			filter |= PARAM_PACKET_FILTER_ALL_MULTICAST;
		} else {
			filter |= PARAM_PACKET_FILTER_MULTICAST;
			netdev_for_each_mc_addr(ha, dev) {
				if (n == ARRAY_SIZE(list))
					break;
				ether_addr_copy(list[n++], ha->addr);
			}
		}
	}
	netif_addr_unlock_bh(dev);
	if (kalIoctl(glue, wlanoidSetCurrentPacketFilter, &filter, sizeof(filter),
		     FALSE, FALSE, TRUE, &len) != WLAN_STATUS_SUCCESS)
		return;
	if ((filter & PARAM_PACKET_FILTER_MULTICAST) && wlanIsDriverReady(glue))
		kalIoctlByBssIdx(glue, wlanoidSetMulticastList, list, n * ETH_ALEN,
				 FALSE, FALSE, TRUE, &len, wlanGetBssIdx(dev));
}

static void wlanSetMulticastList(struct net_device *dev)
{
	struct bl8000_sta *sta = sta_from_dev(dev);

	if (wlanIsDriverReady(sta->glue) && !READ_ONCE(sta->shutting_down))
		mod_delayed_work(system_wq, &sta->multicast, 0);
}

u16 wlanSelectQueue(struct net_device *dev, struct sk_buff *skb,
		    struct net_device *sb_dev, select_queue_fallback_t fallback)
{
	return mtk_wlan_ndev_select_queue(dev, skb);
}

netdev_tx_t wlanHardStartXmit(struct sk_buff *skb, struct net_device *dev)
{
	struct bl8000_sta *sta = sta_from_dev(dev);
	struct GLUE_INFO *glue = sta->glue;

	if (!wlanIsDriverReady(glue) || READ_ONCE(sta->shutting_down) ||
	    READ_ONCE(sta->regd_failed) ||
	    test_bit(GLUE_FLAG_HALT_BIT, &glue->ulFlag) ||
	    !bl_role_frame(dev, skb, wlanGetBssIdx(dev), true)) {
		dev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (skb->protocol == htons(ETH_P_PAE))
		bl8000_join_note(BL_JOIN_EAPOL_TX, 0);
	kalResetPacket(glue, skb);
	/* kalHardStartXmit takes ownership even on its error paths. */
	kalHardStartXmit(skb, dev, glue, wlanGetBssIdx(dev));
	return NETDEV_TX_OK;
}

static int wlanOpen(struct net_device *dev)
{
	struct bl8000_sta *sta = sta_from_dev(dev);

	if (!wlanIsDriverReady(sta->glue) || READ_ONCE(sta->shutting_down) ||
	    READ_ONCE(sta->regd_failed))
		return -ENETDOWN;
	bl8000_join_note(BL_JOIN_OPEN, 0);
	netif_tx_start_all_queues(dev);
	wlanSetMulticastList(dev);
	return 0;
}

static int wlanStop(struct net_device *dev)
{
	struct bl8000_sta *sta = sta_from_dev(dev);

	bl8000_join_note(BL_JOIN_DOWN, 0);
	netif_tx_stop_all_queues(dev);
	cancel_delayed_work_sync(&sta->multicast);
	if (wlanIsDriverReady(sta->glue) && !READ_ONCE(sta->shutting_down))
		bl8000_sta_ops.abort_scan(sta->wdev.wiphy, &sta->wdev);
	bl8000_sta_end_scan(sta->glue);
	bl8000_sta_auth_clear(sta);
	return 0;
}

static const struct net_device_ops wlan_netdev_ops = {
	.ndo_open = wlanOpen,
	.ndo_stop = wlanStop,
	.ndo_set_rx_mode = wlanSetMulticastList,
	.ndo_start_xmit = wlanHardStartXmit,
	.ndo_select_queue = wlanSelectQueue,
	.ndo_validate_addr = eth_validate_addr,
};

static void sta_glue_init(struct bl8000_sta *sta)
{
	struct GLUE_INFO *glue = sta->glue;
	unsigned int i;

	INIT_DELAYED_WORK(&sta->multicast, sta_multicast_work);
	bl8000_sta_auth_init(sta);
	glue->ePowerState = ParamDeviceStateD0;
	kalSetMediaStateIndicated(glue, MEDIA_STATE_DISCONNECTED, 0);
	init_completion(&glue->rScanComp);
	init_completion(&glue->rHaltComp);
	init_completion(&glue->rPendComp);
	mutex_init(&glue->bl_oid_dispatch);
	atomic_set(&glue->bl_oid_state, 0);
	init_completion(&glue->rHifHaltComp);
	init_completion(&glue->rRxHaltComp);
	for (i = 0; i < SPIN_LOCK_NUM; i++) {
		spin_lock_init(&glue->rSpinLock[i]);
		lockdep_set_class(&glue->rSpinLock[i], &sta_spin_keys[i]);
	}
	for (i = 0; i < MUTEX_NUM; i++)
		mutex_init(&glue->arMutex[i]);
	sema_init(&glue->ioctl_sem, 1);
	init_waitqueue_head(&glue->waitq);
	init_waitqueue_head(&glue->waitq_hif);
	init_waitqueue_head(&glue->waitq_rx);
	glue->u4TxThreadPid = U32_MAX;
	glue->u4RxThreadPid = U32_MAX;
	glue->u4HifThreadPid = U32_MAX;
	QUEUE_INITIALIZE(&glue->rCmdQueue);
	QUEUE_INITIALIZE(&glue->rTxQueue);
	kalOsTimerInitialize(glue, kalTimeoutHandler);
	/* All possible IRQ consumers must exist before request_irq. */
	tasklet_init(&glue->rRxTask, halRxTasklet, (unsigned long)glue);
	tasklet_init(&glue->rTxCompleteTask, halTxCompleteTasklet,
		     (unsigned long)glue);
	INIT_DELAYED_WORK(&glue->rRxPktDeAggWork, halDeAggRxPktWorker);
	INIT_WORK(&glue->rTxMsduFreeWork, kalFreeTxMsduWorker);
}

struct wireless_dev *wlanNetCreate(void *data, void *driver_data)
{
	struct mt66xx_hif_driver_data *hif = driver_data;
	struct NETDEV_PRIVATE_GLUE_INFO *p;
	struct device *parent = NULL;
	struct bl8000_sta *sta;
	struct GLUE_INFO *glue;
	struct net_device *dev;
	struct wiphy *w;

	BUILD_BUG_ON(KAL_AIS_NUM != 1);
	BUILD_BUG_ON(offsetof(struct bl8000_sta, glue));
	BUILD_BUG_ON(offsetof(struct NETDEV_PRIVATE_GLUE_INFO, prGlueInfo));
	glGetDev(data, &parent);
	if (!parent || !hif || !hif->chip_info || gprWdev[0])
		return NULL;
	w = wiphy_new(&bl8000_sta_ops, sizeof(*sta));
	if (!w)
		return NULL;
	sta = wiphy_priv(w);
	sta->wdev.wiphy = w;
	sta->wdev.iftype = NL80211_IFTYPE_STATION;
	set_wiphy_dev(w, parent);
	glue = kvzalloc(sizeof(*glue), GFP_KERNEL);
	if (!glue)
		goto free_wiphy;
	sta->glue = glue;
	glue->prDev = parent;
	sta_glue_init(sta);
	dev = alloc_netdev_mq(sizeof(*p), "wlan%d", NET_NAME_PREDICTABLE,
			      ether_setup, CFG_MAX_TXQ_NUM);
	if (!dev)
		goto free_glue;
	glue->prAdapter = wlanAdapterCreate(glue);
	if (!glue->prAdapter)
		goto free_netdev_only;
	glue->prAdapter->chip_info = hif->chip_info;
	glue->prAdapter->fw_flavor = hif->fw_flavor;
	p = netdev_priv(dev);
	p->prGlueInfo = glue;
	p->ucBssIdx = 0;
	dev->tx_queue_len = 3000;
	dev->needed_headroom = NIC_TX_DESC_AND_PADDING_LENGTH +
			       hif->chip_info->txd_append_size;
	dev->netdev_ops = &wlan_netdev_ops;
	dev->ieee80211_ptr = &sta->wdev;
	sta->wdev.netdev = dev;
	SET_NETDEV_DEV(dev, parent);
	netif_carrier_off(dev);
	netif_tx_stop_all_queues(dev);
	glue->prDevHandler = dev;
	kalResetStats(dev);
	glSetHifInfo(glue, (unsigned long)data);
	sta_bands(sta);
	/* Publish the internal device for the Gen4m AIS code. Neither
	 * cfg80211 nor the network stack can call us yet.
	 */
	WRITE_ONCE(gprWdev[0], &sta->wdev);
	WRITE_ONCE(gPrDev, dev);
	return &sta->wdev;

free_netdev_only:
	free_netdev(dev);
free_glue:
	bl8000_oid_release(glue);
	sta->glue = NULL;
	kvfree_sensitive(glue, sizeof(*glue));
free_wiphy:
	wiphy_free(w);
	return NULL;
}

static int sta_prepare(struct GLUE_INFO *glue)
{
	struct ADAPTER *ad = glue->prAdapter;
	struct mt66xx_chip_info *chip = ad->chip_info;
	struct REG_INFO *reg = &glue->rRegInfo;
	struct GL_WPA_INFO *wpa;
	int ret;

	ad->fgIsSupportCsumOffload = FALSE;
	ad->u4CSUMFlags = CSUM_OFFLOAD_EN_ALL;
	if (chip->asicCapInit)
		chip->asicCapInit(ad);
	ad->rWifiFemCfg.u2WifiPath = WLAN_FLAG_2G4_WF0 | WLAN_FLAG_5G_WF0 |
				     WLAN_FLAG_2G4_WF1 | WLAN_FLAG_5G_WF1;
	ad->fgIsFwOwn = TRUE;
	nicpmWakeUpWiFi(ad);
	ret = glLoadNvram(glue, reg);
	if (ret)
		return ret;
	reg->u4PowerMode = CFG_INIT_POWER_SAVE_PROF;
	wpa = aisGetWpaInfo(ad, 0);
	if (!wpa)
		return -ENODEV;
	wpa->u4WpaVersion = IW_AUTH_WPA_VERSION_DISABLED;
	wpa->u4AuthAlg = IW_AUTH_ALG_OPEN_SYSTEM;
	wpa->u4CipherGroup = IW_AUTH_CIPHER_NONE;
	wpa->u4CipherPairwise = IW_AUTH_CIPHER_NONE;
	return 0;
}

static int sta_worker(struct task_struct **owned, struct task_struct **slot,
		      int (*fn)(void *), struct net_device *dev, const char *name)
{
	struct task_struct *task = kthread_create(fn, dev, "%s", name);

	if (IS_ERR(task))
		return PTR_ERR(task);
	/* The original handlers clear their slots themselves and can
	 * still access glue after signalling their halt completions.
	 */
	get_task_struct(task);
	*owned = task;
	*slot = task;
	return 0;
}

static int sta_threads(struct bl8000_sta *sta)
{
	struct GLUE_INFO *glue = sta->glue;
	struct net_device *dev = sta->wdev.netdev;
	int ret;

	/* +0x6b428. Create the whole set before waking the first one. */
	ret = sta_worker(&sta->main, &glue->main_thread, main_thread,
			 dev, "main_thread");
	if (!ret)
		ret = sta_worker(&sta->hif, &glue->hif_thread, hif_thread,
				 dev, "hif_thread");
	if (!ret)
		ret = sta_worker(&sta->rx, &glue->rx_thread, rx_thread,
				 dev, "rx_thread");
	if (ret)
		return ret;
	wake_up_process(sta->main);
	wake_up_process(sta->hif);
	wake_up_process(sta->rx);
	down(&g_halt_sem);
	WRITE_ONCE(g_u4HaltFlag, 0);
	up(&g_halt_sem);
	kalSetHalted(FALSE);
	return 0;
}

static void sta_join(struct task_struct **owned)
{
	struct task_struct *task = *owned;

	if (task) {
		kthread_stop(task);
		put_task_struct(task);
		*owned = NULL;
	}
}

static void sta_fail_pending(struct GLUE_INFO *glue)
{
	/* Process context only, with no STA lock, RTNL or OID semaphore. */
	bl8000_oid_cancel(glue);
}

/*
 * Also called from the wlanAdapterStart error path before releasing
 * DMA memory. On normal removal retain the IRQ registrations through
 * wlanPowerOffWifi. The HALT bit prevents either ISR scheduling work.
 * The second pass after halHifSwInfoUnInit drains any last callbacks
 * caused by the power-off command before NIC memory is reclaimed.
 */
void bl8000_sta_quiesce(struct GLUE_INFO *glue)
{
	struct bl8000_sta *sta;
	struct ADAPTER *ad;
	bool first;

	if (!glue || !glue->prDevHandler)
		return;
	sta = sta_from_dev(glue->prDevHandler);
	ad = glue->prAdapter;
	first = !READ_ONCE(sta->shutting_down);
	WRITE_ONCE(sta->shutting_down, true);
	WRITE_ONCE(glue->u4ReadyFlag, 0);
	WRITE_ONCE(glue->fgIsRegistered, FALSE);
	if (first) {
		kalSetHalted(TRUE);
		sta_fail_pending(glue);
		down(&g_halt_sem);
		WRITE_ONCE(g_u4HaltFlag, 1);
		up(&g_halt_sem);
		if (sta->wiphy_registered) {
			/* Drain front-end callbacks that passed the ready
			 * guard just before stop. No OID semaphore or worker
			 * lock is held while taking RTNL.
			 */
			rtnl_lock();
			if (sta->net_registered) {
				netif_device_detach(glue->prDevHandler);
				netif_tx_disable(glue->prDevHandler);
			}
			rtnl_unlock();
		}
		set_bit(GLUE_FLAG_HALT_BIT, &glue->ulFlag);
		smp_mb__after_atomic();
		if (sta->started)
			nicSerDeInit(ad);
	}
	if (sta->irq && (!sta->started || !first)) {
		glBusFreeIrq(glue->prDevHandler, glue);
		sta->irq = false;
	} else if (sta->irq) {
		if (glue->rHifInfo.u4IrqId > 0)
			synchronize_irq(glue->rHifInfo.u4IrqId);
		if (glue->rHifInfo.u4IrqId_1 > 0)
			synchronize_irq(glue->rHifInfo.u4IrqId_1);
	}
	cancel_delayed_work_sync(&sta->multicast);
	if (first) {
		wake_up_interruptible(&glue->waitq_hif);
		wake_up_interruptible(&glue->waitq_rx);
		wake_up_interruptible(&glue->waitq);
		sta_join(&sta->hif);
		sta_join(&sta->rx);
		sta_join(&sta->main);
		glue->hif_thread = NULL;
		glue->rx_thread = NULL;
		glue->main_thread = NULL;
		sta_fail_pending(glue);
		bl8000_sta_auth_clear(sta);
	}
	cancel_delayed_work_sync(&sta->auth_timeout);
	if (ad->fgTxDirectInited) {
		del_timer_sync(&ad->rTxDirectSkbTimer);
		del_timer_sync(&ad->rTxDirectHifTimer);
	}
	kalCancelTimer(glue);
	tasklet_kill(&glue->rTxCompleteTask);
	tasklet_kill(&glue->rRxTask);
	cancel_delayed_work_sync(&glue->rRxPktDeAggWork);
	cancel_work_sync(&glue->rTxMsduFreeWork);
	bl8000_sta_end_scan(glue);
	bl_direct_end(sta);
}

static int sta_register(struct bl8000_sta *sta)
{
	struct GLUE_INFO *glue = sta->glue;
	struct ADAPTER *ad = glue->prAdapter;
	struct net_device *dev = sta->wdev.netdev;
	struct wiphy *w = sta->wdev.wiphy;
	u8 address[ETH_ALEN] = {};
	u32 size = 0;
	int ret;

	if (!ad->ucHwBssIdNum || !bl8000_wlan_domain_bound(ad) ||
	    wlanNvramGetState() != NVRAM_STATE_SEND_TO_FW ||
	    bl8000_wlan_cmd_error() || bl8000_wlan_last_error())
		return bl8000_wlan_fail(BL_WLAN_STA_READY, -ENODATA);
	if (!ad->fgEnable5GBand)
		w->bands[KAL_BAND_5GHZ] = NULL;
	if (HAL_IS_TX_DIRECT(ad) && !ad->fgTxDirectInited) {
		skb_queue_head_init(&ad->rTxDirectSkbQueue);
		timer_setup(&ad->rTxDirectSkbTimer, nicTxDirectTimerCheckSkbQ, 0);
		timer_setup(&ad->rTxDirectHifTimer, nicTxDirectTimerCheckHifQ, 0);
		ad->fgTxDirectInited = TRUE;
	}
	if (ad->rWifiVar.u4MTU > 0 && ad->rWifiVar.u4MTU <= ETH_DATA_LEN)
		dev->mtu = ad->rWifiVar.u4MTU;
	wlanBindBssIdxToNetInterface(glue, 0, dev);
	ret = sta_threads(sta);
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_STA_THREADS, ret);
	cnmInitDbdcSetting(ad);
	if (kalIoctl(glue, wlanoidQueryCurrentAddr, address, sizeof(address),
		     TRUE, TRUE, TRUE, &size) != WLAN_STATUS_SUCCESS ||
	    size != ETH_ALEN || !is_valid_ether_addr(address))
		return bl8000_wlan_fail(BL_WLAN_STA_ID, -EADDRNOTAVAIL);
	ether_addr_copy(dev->dev_addr, address);
	ether_addr_copy(dev->perm_addr, address);
	ether_addr_copy(w->perm_addr, address);
	if (ad->fgIsSupportCsumOffload) {
		u32 flags = CSUM_OFFLOAD_EN_ALL;

		if (kalIoctl(glue, wlanoidSetCSUMOffload, &flags, sizeof(flags),
			     FALSE, FALSE, TRUE, &size) == WLAN_STATUS_SUCCESS)
			dev->features |= NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM |
					 NETIF_F_RXCSUM;
		else
			ad->fgIsSupportCsumOffload = FALSE;
	}
	if (kalIsResetting() || bl8000_wlan_last_error())
		return bl8000_wlan_fail(BL_WLAN_STA_READY, -EIO);
	ret = wiphy_register(w);
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_STA_WIPHY, ret);
	rtnl_lock();
	WRITE_ONCE(sta->wiphy_registered, true);
	/* This call consumes the effective cfg80211 channel flags. */
	rlmDomainSendInfoToFirmware(ad);
	if (!READ_ONCE(sta->regd_applied) || READ_ONCE(sta->regd_failed) ||
	    (!rlmDomainGetActiveChannelCount(KAL_BAND_2GHZ) &&
	     !rlmDomainGetActiveChannelCount(KAL_BAND_5GHZ)))
		ret = bl8000_wlan_fail(BL_WLAN_STA_REGD, -ENODATA);
	else if (kalIsResetting() || bl8000_wlan_last_error())
		ret = bl8000_wlan_fail(BL_WLAN_STA_READY, -EIO);
	else {
		ret = register_netdevice(dev);
		if (ret)
			bl8000_wlan_fail(BL_WLAN_STA_NETDEV, ret);
	}
	if (!ret) {
		WRITE_ONCE(sta->net_registered, true);
		WRITE_ONCE(glue->fgIsRegistered, TRUE);
		WRITE_ONCE(glue->u4ReadyFlag, 1);
	}
	rtnl_unlock();
	return ret;
}

/* A failed wlanProbe may have already destroyed the private station.
 * AXI consumes this result once, either on that edge or after invoking
 * wlanRemove, before releasing the independent WM/PG grants.
 */
static int stop_result = -ENODATA;

int bl8000_sta_stop_result(void)
{
	return READ_ONCE(stop_result);
}

void wlanNetDestroy(struct wireless_dev *wdev)
{
	struct bl8000_sta *sta = wiphy_priv(wdev->wiphy);
	struct net_device *dev = wdev->netdev;
	struct GLUE_INFO *glue = sta->glue;
	struct ADAPTER *ad = glue->prAdapter;
	struct wiphy *w = wdev->wiphy;
	u_int8_t own = FALSE;

	bl8000_sta_quiesce(glue);
	if (sta->net_registered) {
		if (kalGetMediaStateIndicated(glue, 0) == MEDIA_STATE_CONNECTED)
			cfg80211_disconnected(dev, WLAN_REASON_DEAUTH_LEAVING,
					      NULL, 0, true, GFP_KERNEL);
		unregister_netdev(dev);
		WRITE_ONCE(sta->net_registered, false);
	}
	if (sta->wiphy_registered) {
		WRITE_ONCE(sta->wiphy_registered, false);
		wiphy_unregister(w);
	}
	if (sta->started) {
		/* HAL quiesces the ring after wlanPowerOffWifi. Its
		 * coherent allocation remains owned by the AXI supplier.
		 */
		if (wlanAdapterStop(ad, FALSE) != WLAN_STATUS_SUCCESS) {
			WRITE_ONCE(stop_result, -EIO);
			bl8000_wlan_fail(BL_WLAN_QUIESCE, -EIO);
		}
		if (ad->chip_info->bus_info->lowPowerOwnSet &&
		    bl8000_wlan_owns_power()) {
			HAL_LP_OWN_SET(ad, &own);
			if (!own) {
				WRITE_ONCE(stop_result, -EIO);
				bl8000_wlan_fail(BL_WLAN_QUIESCE, -EIO);
			}
		}
		sta->started = false;
	}
	bl8000_sta_quiesce(glue);
	glBusRelease(dev);
	glClearHifInfo(glue);
	WRITE_ONCE(gPrDev, NULL);
	WRITE_ONCE(gprWdev[0], NULL);
	synchronize_net();
	rlmDomainResetCtrlInfo(TRUE);
	bl_role_release(sta);
	wlanAdapterDestroy(ad);
	glue->prAdapter = NULL;
	dev->ieee80211_ptr = NULL;
	wdev->netdev = NULL;
	free_netdev(dev);
	bl8000_oid_release(glue);
	sta->glue = NULL;
	kvfree_sensitive(glue, sizeof(*glue));
	wiphy_free(w);
}

static int32_t wlanProbe(void *data, void *driver_data)
{
	struct wireless_dev *wdev;
	struct bl8000_sta *sta;
	struct GLUE_INFO *glue;
	int ret;

	WRITE_ONCE(stop_result, 0);
	if (!READ_ONCE(g_u4WlanInitFlag) || gprWdev[0])
		return bl8000_wlan_fail(BL_WLAN_STA_PREP, -EBUSY);
	WRITE_ONCE(fgIsResetting, FALSE);
	if (!glBusInit(data))
		return bl8000_wlan_fail(BL_WLAN_STA_PREP, -ENODEV);
	wdev = wlanNetCreate(data, driver_data);
	if (!wdev) {
		glBusRelease(data);
		return bl8000_wlan_fail(BL_WLAN_STA_PREP, -ENOMEM);
	}
	sta = wiphy_priv(wdev->wiphy);
	glue = sta->glue;
	ret = glBusSetIrq(wdev->netdev, NULL, glue);
	if (ret)
		goto failed;
	sta->irq = true;
	ret = sta_prepare(glue);
	if (ret) {
		bl8000_wlan_fail(BL_WLAN_STA_PREP, ret);
		goto failed;
	}
	if (wlanAdapterStart(glue->prAdapter, &glue->rRegInfo, FALSE) !=
	    WLAN_STATUS_SUCCESS) {
		ret = bl8000_wlan_last_error();
		if (!ret)
			ret = -EIO;
		goto failed;
	}
	sta->started = true;
	ret = sta_register(sta);
	if (!ret && (kalIsResetting() || bl8000_wlan_last_error()))
		ret = bl8000_wlan_fail(BL_WLAN_STA_READY, -EIO);
	if (!ret)
		return 0;
failed:
	bl8000_wlan_fail(BL_WLAN_PROBE, ret);
	wlanNetDestroy(wdev);
	return ret;
}

static void wlanRemove(void)
{
	struct wireless_dev *wdev = READ_ONCE(gprWdev[0]);

	WRITE_ONCE(stop_result, wdev ? 0 : -ENODEV);
	if (wdev)
		wlanNetDestroy(wdev);
	/* The AXI owner clears the calibration after the last user. */
}

/* The WMT owner invokes this once, after both providers are bound.
 * Do not turn on the hardware or instantiate a phantom interface here.
 */
int mtk_wcn_wlan_gen4_init(void)
{
	struct connfem_epaelna_fem_info fem;
	phys_addr_t emi = 0;
	unsigned int size = 0;
	int ret;

	if (READ_ONCE(g_u4WlanInitFlag))
		return -EALREADY;
	conninfra_get_phy_addr(&emi, &size);
	if (!emi || size != 0x780000 ||
	    connfem_epaelna_get_fem_info(&fem))
		return -EPROBE_DEFER;
	gConEmiPhyBaseFinal = emi;
	gConEmiSizeFinal = size;
	sema_init(&g_halt_sem, 1);
	WRITE_ONCE(g_u4HaltFlag, 1);
	kalSetHalted(TRUE);
	wlanDebugInit();
	kalInitIOBuffer(FALSE);
	glResetInit(NULL);
	WRITE_ONCE(g_u4WlanInitFlag, 1);
	if (glRegisterBus(wlanProbe, wlanRemove) == WLAN_STATUS_SUCCESS)
		return 0;
	ret = bl8000_wlan_last_error();
	if (!ret)
		ret = -EIO;
	WRITE_ONCE(g_u4WlanInitFlag, 0);
	glResetUninit();
	kalUninitIOBuffer();
	gConEmiPhyBaseFinal = 0;
	gConEmiSizeFinal = 0;
	return ret;
}

void mtk_wcn_wlan_gen4_exit(void)
{
	if (!READ_ONCE(g_u4WlanInitFlag))
		return;
	if (gprWdev[0] || bl8000_wlan_owns_power() || bl8000_wlan_owns_rf()) {
		bl8000_wlan_fail(BL_WLAN_QUIESCE, -EBUSY);
		return;
	}
	glUnregisterBus(wlanRemove);
	WRITE_ONCE(g_u4WlanInitFlag, 0);
	glResetUninit();
	kalUninitIOBuffer();
	gConEmiPhyBaseFinal = 0;
	gConEmiSizeFinal = 0;
}

MODULE_DESCRIPTION("BL8000 built-in Gen4m Linux station");
MODULE_LICENSE("GPL v2");
