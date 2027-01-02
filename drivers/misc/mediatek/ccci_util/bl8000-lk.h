/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __BL8000_MD_LK_H__
#define __BL8000_MD_LK_H__

#include <linux/types.h>
struct ccci_modem;
struct sk_buff;

struct bl8000_lk_report {
	const char *header, *bank, *slots, *dpmaif, *nc, *cache;
};

int bl8000_lk_status(void);
bool bl8000_lk_eea_md1(void);
bool bl8000_lk_eea_pack(void);
int bl8000_lk_check_eea_dma(void);
bool bl8000_md_eea_session(void);
int bl8000_lk_dpmaif_status(void);
int bl8000_lk_dma_result(const char **detail);
int bl8000_lk_ccif_probe_check(void);
const struct bl8000_lk_report *bl8000_lk_report(void);
void bl8000_md_hs1_required(unsigned int feature);
void bl8000_lk_unmap(void __iomem *ptr, phys_addr_t base);
const char *bl8000_lk_stage(void);
int bl8000_md_config(struct ccci_modem *md);
void bl8000_md_unmap(struct ccci_modem *md);
int bl8000_md_register(void);
int bl8000_md_run(const char **path);
int bl8000_md_stop(void);
bool bl8000_md_fs_connected(void);
int bl8000_ports_begin(void);
bool bl8000_md_probe_port_ok(bool fs);
void bl8000_ports_end(void);
void bl8000_port_counters(u32 counts[6]);
int bl8000_md_service(struct sk_buff *skb);
int bl8000_md_rpc(struct sk_buff *skb);
int bl8000_md_system(struct sk_buff *skb);
int bl8000_md_system_reply(unsigned int request);

#endif
