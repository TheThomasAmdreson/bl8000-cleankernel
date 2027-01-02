// SPDX-License-Identifier: GPL-2.0-only
/* Host-only parsing tests. Link model.c and keys.c. No service, tty, device,
 * display or command dispatch is compiled into this check. */
#include "panel.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define STATUS_PREFIX \
	"lk=verified lk_error=0 stage=ready state=4 ready=1 prepared=1 fs=1 " \
	"power=1 power_error=0 grant=1 session=7 poll_wait=0 failed_at=none " \
	"error=0 cleanup=0 probe_hs1=-1 probe_hs2=-1 hs1_missing=-1 " \
	"hif_wake_error=0 ccif_probe=0 "
#define DATA_OK "dma_check=ok dma_error=0 ccif_only=0\n"
#define EEA_VISIBLE "dma_check=eea-visible dma_error=0 ccif_only=0\n"
#define SLOT1 "slot=1 card=unknown generation=2 cfun=-1 rings=0 call_events=0\n"
#define SLOT2 "slot=2 card=absent generation=3 cfun=-1 rings=0 call_events=0\n"
#define RADIO "radio=attached primary=2 session=7 malformed=0 stray=0 ccif_only=1\n"

static void profiles(void)
{
	struct modem md;
	assert(!parse_modem(&md,""));
	assert(!parse_modem(&md,"stage=ready ready=1 error=0\n"));
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=ccif dma_check=pending dma_error=-11 ccif_only=1\n"));
	assert(md.ready && md.ccif_only && !md.eea);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=strict lk_dpmaif=guarded " DATA_OK));
	assert(md.ready && !md.ccif_only && !md.eea);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=strict lk_dpmaif=guarded " EEA_VISIBLE));
	assert(!md.ready);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=eea md_profile=unknown lk_dpmaif=guarded " EEA_VISIBLE));
	assert(!md.ready);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=eea md_profile=eea155 eea_pack=0 lk_dpmaif=guarded " EEA_VISIBLE));
	assert(!md.ready);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=eea md_profile=eea155 eea_pack=1 lk_dpmaif=guarded " EEA_VISIBLE));
	assert(md.ready && md.eea);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=eea md_profile=eea155 eea_pack=1 lk_dpmaif=guarded " DATA_OK));
	assert(md.ready && md.eea);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=eea md_profile=v151 lk_dpmaif=guarded " DATA_OK));
	assert(!md.ready);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=strict lk_dpmaif=unknown " DATA_OK));
	assert(!md.ready);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=strict lk_dpmaif=guarded dma_check=ok dma_error=-1 ccif_only=0\n"));
	assert(!md.ready);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=ccif lk_dpmaif=guarded " DATA_OK));
	assert(!md.ready);
	assert(parse_modem(&md,STATUS_PREFIX "dma_mode=strict dma_mode=eea lk_dpmaif=guarded " DATA_OK));
	assert(!md.ready);
}

static void fields(void)
{
	struct model m;
	model_begin(&m,20);
	assert(!available(&m));
	assert(!status_parse(&m.radio,RADIO SLOT1));
	assert(!status_parse(&m.radio,RADIO SLOT1 SLOT1));
	assert(!status_parse(&m.radio,RADIO SLOT1 SLOT2 SLOT2));
	assert(!status_parse(&m.radio,"radio=attached primary=2 primary=1 session=7 ccif_only=1\n" SLOT1 SLOT2));
	assert(status_parse(&m.radio,RADIO SLOT1 SLOT2));
	assert(!available(&m));
	assert(parse_modem(&m.md,STATUS_PREFIX "dma_mode=ccif dma_check=pending dma_error=-1 ccif_only=1\n"));
	assert(available(&m) && !sim_ready(&m));
	m.radio.session++;
	assert(!available(&m));
	m.radio.session--;
	m.radio.ccif_only=false;
	assert(!available(&m));
	m.radio.ccif_only=true;
#define REG "slot=1 erat=22\ncs=1 ps=5 eps=1 nr=1 ims=0 act=11 packet=NR\nvoice=UMTS\n"
	assert(decipher(&m,(struct action){NETWORK,0},REG
		"rf=lte source=query age_ms=400 rsrp_dbm=-104\n"
		"rf=nr source=query age_ms=1 ss_rsrp_dbm=-92 csi_rsrp_dbm=-73\n",10));
	assert(m.radio.line[0].lte_dbm==-104 && m.radio.line[0].nr_dbm==-92);
	assert(!m.radio.line[1].lte_dbm && !m.radio.line[1].nr_dbm);
	assert(decipher(&m,(struct action){NETWORK,0},REG
		"rf=lte source=event age_ms=50 rsrp_dbm=-104\n"
		"rf=nr source=query age_ms=0 ss_rsrp_dbm=na\n",20));
	assert(!m.radio.line[0].lte_dbm && !m.radio.line[0].nr_dbm);
	assert(decipher(&m,(struct action){NETWORK,0},REG
		"rf=lte source=query age_ms=10 rsrp_dbm=-45\n"
		"rf=lte source=query age_ms=9 rsrp_dbm=-100\n"
		"rf=nr source=query age_ms=20 ss_rsrp_dbm=-141\n",21));
	assert(!m.radio.line[0].lte_dbm && !m.radio.line[0].nr_dbm);
#undef REG
	assert(decipher(&m,(struct action){CALL_LIST,0},"slot=1 calls=0\n",0));
	assert(decipher(&m,(struct action){WATCH,0},"slot=1 call_watch=enabled\n",0));
	assert(m.radio.line[0].watching);
	m.radio.line[0].ticket=42;
	assert(!decipher(&m,(struct action){ADMIT,42},"slot=1 call_command=accepted\n",0));
	assert(decipher(&m,(struct action){ADMIT,42},"slot=1 call_offer=admitted\n",0));
	assert(!m.radio.line[0].ticket);
	{
		bool was = m.md.ccif_only;
		const char *packet = "slot=1 calls=1\nindex=2 state=active kind=ims-voice direction=0 group=0\n";
		m.md.ccif_only = true;
		assert(decipher(&m,(struct action){CALL_LIST,0},packet,0) && !m.call.voice);
		m.md.ccif_only = false;
		assert(decipher(&m,(struct action){CALL_LIST,0},packet,0) && m.call.ims && m.call.active);
		assert(decipher(&m,(struct action){CALL_LIST,0},
				"slot=1 calls=1\nindex=2 state=active kind=ims direction=0 group=0\n",0));
		assert(!m.call.voice && !m.call.active);
		m.md.ccif_only = was;
	}
	assert(!decipher(&m,(struct action){CALL_LIST,0},"slot=2 calls=0\n",0));
	assert(!decipher(&m,(struct action){CALL_LIST,0},"slot=1 calls=1\n",0));
	assert(decipher(&m,(struct action){AUDIO,0},"voice=closed local_pcm=0\n",0));
	assert(!m.audio.ready && !m.audio.talking);
	assert(decipher(&m,(struct action){SMS_STATUS,0},"slot=1 enabled=0 event_ready=0\n",0));
	assert(!m.mail.enabled && !m.mail.sending);
	assert(decipher(&m,(struct action){SMS_LIST,0},"messages=empty\n",0));
	assert(!m.mail.count && m.mail.list_valid);
	assert(!decipher(&m,(struct action){SMS_LIST,0},"id=0 direction=in state=ready\n",0));
	assert(decipher(&m,(struct action){SMS_LIST,0},"id=1 direction=in parts=1 total=1 state=ready\n",0));
	assert(m.mail.count==1 && m.mail.list[0].ready);
	assert(decipher(&m,(struct action){SMS_READ,1},"id=1 from=\"\" text=\"Строка\"\n",1000));
	assert(m.reading && !strcmp(m.lines[0],"Строка") && m.hide_until==1000+VIEW_MS);
	forget_private(&m);
	assert(!m.reading && !m.lines[0][0]);
	assert(!decipher(&m,(struct action){SMS_READ,2},"id=1 from=\"\" text=\"\"\n",0));
	assert(!decipher(&m,(struct action){SMS_READ,1},"id=1 from=\"\" text=\"\x80\"\n",0));
	assert(!decipher(&m,(struct action){SMS_READ,1},"id=1 from=\"\" text=\"\x1b\"\n",0));
	assert(decipher(&m,(struct action){DATA_STATUS,0},"data=unavailable reason=ccif-only\n",0));
	assert(!m.net.active);
	assert(decipher(&m,(struct action){DATA_STATUS,0},"data=off\n",0));
	assert(!m.net.active && !m.net.used);
	assert(decipher(&m,(struct action){MODES,0},"slot=1 current_erat=-1\nnr_modes=eea_ril_table legacy_erat_list=1\nandroid=9 erat=6 preference=0\n",0));
	assert(m.mode_count==1 && m.modes[0].id==9);
	assert(!decipher(&m,(struct action){MODES,0},"slot=1 current_erat=0\nandroid=34 erat=0 preference=0\n",0));
}

static void editor(void)
{
	struct input e={.prompt=MESSAGE};
	assert(!input_ready(&e));
	assert(unit_count("ABCабв")==6);
	e.layout=1;
	assert(unit_count(row_keys(&e,0))==11);
	e.prompt=SEND_WORD;
	assert(!input_ready(&e));
	e.prompt=APN;
	memset(e.text,'a',100);
	assert(!input_ready(&e));
	e.prompt=PLMN;
	assert(!input_ready(&e));
}

int main(void)
{
	profiles();
	fields();
	editor();
	puts("OK: profile gates, public status parser, mailbox bounds and keyboard");
	return 0;
}
