// SPDX-License-Identifier: GPL-2.0-only
/*
 * Compile with -I tools/usb/bl8000/alpine/mobile and the real
 * bl_radio.c and bl_sms.c. No CMUX driver, socket or SIM is linked.
 * A synthetic, in-memory transcript rejects any unexpected transmission.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__APPLE__)
#define CLOCK_BOOTTIME CLOCK_MONOTONIC
#define EREMOTEIO 121
#define EUCLEAN 117
#endif

static bool packet_session, eea_ccif;
static FILE *state_read(const char *name, const char *mode)
{
	static char state[] =
		"lk=verified lk_error=0 stage=ready state=4 ready=1 prepared=1 "
		"fs=1 power=1 power_error=0 grant=1 session=43 "
		"failed_at=none error=0 cleanup=0 dma_mode=ccif ccif_only=1\n";

	assert(!strcmp(name, "/sys/kernel/bl8000_md/state"));
	assert(!strcmp(mode, "re"));
	static char plain[] =
		"lk=verified lk_error=0 stage=ready state=4 ready=1 prepared=1 "
		"fs=1 power=1 power_error=0 grant=1 session=43 "
		"failed_at=none error=0 cleanup=0 dma_mode=ccif md_profile=eea155 ccif_only=1\n";
	if (eea_ccif)
		return fmemopen(plain, sizeof(plain) - 1, "r");
	static char packet[] =
		"lk=verified lk_error=0 stage=ready state=4 ready=1 prepared=1 "
		"fs=1 power=1 power_error=0 grant=1 session=43 "
		"failed_at=none error=0 cleanup=0 lk_dpmaif=guarded dma_mode=eea "
		"md_profile=eea155 eea_pack=1 ccif_probe=0 "
		"dma_check=eea-visible dma_error=0 ccif_only=0\n";
	return packet_session ? fmemopen(packet, sizeof(packet) - 1, "r") :
		fmemopen(state, sizeof(state) - 1, "r");
}
#define fopen state_read
#include "session.c"
#undef fopen
#include "radio.c"
#include "messages.c"
#include "ussd.c"

static struct session s;
static struct response out;
static struct {
	int dlci;
	const char *tx, *rx;
} script[64];
static unsigned steps, next;
static bool waiting, connected, busy_data, busy_voice;
static int race;
static size_t written;
static bool cut_ss;

static void expect(int dlci, const char *tx, const char *rx)
{
	assert(steps < sizeof(script) / sizeof(script[0]));
	script[steps].dlci = dlci;
	script[steps].tx = tx;
	script[steps].rx = rx;
	++steps;
}
static void done(void)
{
	assert(!waiting && next == steps);
}
static void initialize(void)
{
	done();
	sms_finish(&s);
	memset(&s, 0, sizeof(s));
	s.major = 2;
	s.generation = 43;
	s.ccif_only = true;
	packet_session = eea_ccif = false;
	s.epoch = 1234;
	reset_slot(&s.slots[0]);
	reset_slot(&s.slots[1]);
	s.slots[0].sim = BL_SIM_READY;
	s.slots[1].sim = BL_SIM_ABSENT;
	s.subscribed[0] = s.subscribed[1] = true;
	memset(&out, 0, sizeof(out));
	steps = next = 0;
	connected = true;
	busy_data = busy_voice = false;
	race = 0;
	written = 0;
	cut_ss = false;
	for (int j = 0; j < BL_MUX_DLCIS; ++j)
		s.mux.n1[j] = BL_MUX_N1;
}
static struct request req(enum operation op)
{
	return (struct request){ .magic = IPC_MAGIC, .op = op, .slot = 1,
		.md_session = s.generation, .primary = s.major,
		.service_epoch = s.epoch, .card_generation = s.slots[0].generation };
}

static void feed_line(int dlci, const char *line)
{
	for (size_t i = 0, n = strlen(line); i < n; ++i)
		receive(&s, dlci, (const unsigned char *)line + i, 1);
}

int bl_mux_write(struct bl_mux *m, int dlci, const void *buf, size_t len)
{
	assert(m == &s.mux && !waiting && next < steps);
	assert(script[next].dlci == dlci);
	assert(len > 0 && len <= m->n1[dlci]);
	if (written && cut_ss) {
		assert(dlci == 27);
		next++;
		return -EIO;
	}
	if (written + len < strlen(script[next].tx) + 1) {
		assert(dlci == 27 && !memcmp(buf, script[next].tx + written, len));
		written += len;
		return 0;
	}
	assert(written + len == strlen(script[next].tx) + 1);
	assert(!memcmp(buf, script[next].tx + written, len - 1));
	written = 0;
	assert(((const char *)buf)[len - 1] == '\r');
	waiting = true;
	return 0;
}
int bl_mux_read(struct bl_mux *m, int ms)
{
	assert(m == &s.mux && waiting && ms >= 0);
	if (race && !strcmp(script[next].tx, "AT+CLCCS"))
		feed_line(7, race == 1 ? "RING\r\n" : "+ECPI: 1,6,,,,,\"\",,\"\"\r\n");
	if (race == 5 && !strcmp(script[next].tx, "AT+ES3G?"))
		feed_line(7, "+ESIMS: 0,0\r\n");
	if (race == 3 && !strcmp(script[next].tx, "AT+ECSQ"))
		feed_line(7, "+ECSQ: 12,9,1,0,0,-48,-288,4096,24,0\r\n");
	if (race == 4 && !strcmp(script[next].tx, "AT+ECSQ"))
		feed_line(7, "+ESIMS: 0,0\r\n");
	feed_line(script[next].dlci, script[next].rx);
	++next;
	waiting = false;
	return 1;
}
int bl_mux_open(struct bl_mux *m, int dlci)
{
	assert(m == &s.mux && dlci > 0 && dlci < BL_MUX_DLCIS);
	return 0;
}
int bl_mux_start(struct bl_mux *m, bl_mux_rx_fn fn, void *p)
{ (void)m; (void)fn; (void)p; abort(); }
void bl_mux_stop(struct bl_mux *m) { (void)m; abort(); }
bool client_connected(const struct session *session) { assert(session == &s); return connected; }
bool data_event(struct session *ss, int dlci, unsigned int slot, const char *txt, size_t n)
{ (void)ss; (void)dlci; (void)slot; (void)txt; (void)n; return false; }
void data_service(struct session *ss) { (void)ss; }
int speech_cached(struct session *ss, struct response *a)
{ (void)ss; return print_reply(a, "voice=closed local_pcm=0\n"); }
int data_cached(struct session *ss, struct response *a)
{ (void)ss; return print_reply(a, "cell_data=ccif-only\n"); }
bool data_busy(struct session *ss) { (void)ss; return busy_data; }
bool data_can_write(struct session *ss, unsigned int slot, int role)
{ (void)ss; (void)slot; (void)role; return true; }
int data_finish(struct session *ss) { (void)ss; abort(); }
int data_dispatch(struct session *ss, const struct request *r, struct response *o)
{ (void)ss; (void)r; (void)o; abort(); }
int speech_wait(const struct session *ss, int ms) { (void)ss; return ms; }
int speech_dispatch(struct session *ss, const struct request *r, struct response *o)
{ (void)ss; (void)r; (void)o; abort(); }
void speech_pump(struct session *ss) { (void)ss; }
bool speech_busy(const struct session *ss) { (void)ss; return busy_voice; }
int speech_quiet(struct session *ss) { (void)ss; abort(); }
int speech_finish(struct session *ss) { (void)ss; abort(); }
int check_card_before_input(struct request *r, bool pin) { (void)r; (void)pin; abort(); }
int read_line_private(char *buf, size_t n, const char *prompt, bool hide)
{ (void)buf; (void)n; (void)prompt; (void)hide; abort(); }
int radio_exchange(struct request *r, unsigned int n) { (void)r; (void)n; abort(); }
int read_uint(const char *buf, unsigned int lim, uint32_t *v)
{ (void)buf; (void)lim; (void)v; abort(); }

#define OK "OK\r\n"
#define READY "+CPIN: READY\r\n" OK
#define MD_NR "+EMDVER: \"REG_REPORT_MODE\",5\r\n" \
	      "+EMDVER: \"5G_SUPPORTED\",1\r\n" \
	      "+EMDVER: \"POWER_ON_WITHOUT_ESIMS\",1\r\n" OK

static void parse_eea(void)
{
	static const int rat[][3] = {
		{1,16,1}, {2,16,2}, {4,3,3}, {8,3,9}, {16,3,10}, {24,3,11},
		{32,3,15}, {48,3,15}, {64,3,15}, {72,3,15}, {96,3,15}, {136,3,15},
		{152,3,15}, {160,3,15}, {176,3,15}, {200,3,15}, {224,3,15},
		{256,6,6}, {512,8,8}, {1024,13,13}, {4096,14,14}, {8192,14,19},
		{16384,14,14}, {32768,20,20},
	};
	struct bl_radio_reply r;
	char buf[132];

	for (int code = 0; code < 65536; ++code) {
		int voice = 0, data = 0;
		for (size_t j = 0; j < sizeof(rat) / sizeof(rat[0]); ++j)
			if (rat[j][0] == code) {
				voice = rat[j][1];
				data = rat[j][2];
			}
		assert(bl_radio_reg_tech(code, true) == voice);
		assert(bl_radio_reg_tech(code, false) == data);
	}
	for (size_t j = 0; j < sizeof(rat) / sizeof(rat[0]); ++j) {
		int n = snprintf(buf, sizeof(buf), "+EGREG: 3,1,\"0000\",\"000000000\",%d,0,0,0,0,0",
				 rat[j][0]);
		assert(n > 0 && !bl_radio_parse(buf, (size_t)n, true, &r));
		assert(r.status == 1 && r.act == rat[j][0]);
	}
#define PARSE(str, solicited) bl_radio_parse(str, sizeof(str) - 1, solicited, &r)
	assert(PARSE("+EGREG: 3,1,\"0000\",\"000000000\",65536", true) == -EPROTO);
	assert(PARSE("+CREG: 3,1,\"0000\",\"000000000\",32768", true) == -EPROTO);
	assert(!PARSE("+ECPI: 1,6,,,,,\"\",,\"\"", false) && r.detail == -1);
	assert(!PARSE("+ECPI: 1,6,,,,1,\"\",,\"\",0", false) && r.detail == -1);
	assert(PARSE("+ECPI: 1,6,x,,,,\"\",,\"\"", false) == -EPROTO);
	assert(!PARSE("+ENRCABAND: 1,-1", true) && r.nr_ca[1] == -1 && r.nr_ca[2] == 0);
	assert(!PARSE("+ENRCABAND: 1,23,7", false) && r.nr_ca[2] == 7);
	assert(!PARSE("+ENRCABAND: 1", true) && r.mode == 1 && r.nr_ca[0] == -1);
	assert(PARSE("+ENRCABAND: 1,23,7,4", true) == -EPROTO);
	assert(!PARSE("+EMDVER: \"POWER_ON_WITHOUT_ESIMS\",0", true) && !r.version);
	assert(PARSE("+EMDVER: \"5G_SUPPORTED\",1,2", true) == -EPROTO);
	assert(PARSE("+EMDVER: \"OTHER\",1,2", true) == -ENOMSG);
	assert(!PARSE("+CIREG: 2,1,5", true) && r.ims_caps_valid && r.ims_caps == 5);
	assert(!PARSE("+CIREGU: 1,\"aF\"", false) && r.ims_caps == 175);
	assert(!PARSE("+CIREGU: 0,ff", false) && !r.ims_caps_valid);
	assert(!PARSE("+CIREGU: 1", false) && !r.ims_caps_valid);
	assert(!PARSE("+CIREP: 1,1", true) && r.status == 1);
	assert(!PARSE("+CIREPI: 1,0", false) && r.kind == BL_RADIO_SRVCC);
	assert(PARSE("+CIREGU: 1,100000000", false) == -EPROTO);
	assert(PARSE("+CIREGU: 1,4,0", false) == -EPROTO);
	assert(PARSE("+CIREG: 2,5", true) == -EPROTO);
	assert(PARSE("+CIREG: 2,1,1z", true) == -EPROTO);
	assert(PARSE("+EIMCFLAG: 4", false) == -EPROTO);
	assert(PARSE("+CIREP: 1,-1", true) == -EPROTO);
	assert(PARSE("+CIREPI: 2", false) == -EPROTO);
	assert(PARSE("+EIMSREGURI: PRIVATE_TOKEN", false) == -ENOMSG);
#undef PARSE
	assert(bl_radio_packet_tech(1, 32768, 4096, 1) == 20);
	assert(bl_radio_packet_tech(5, 32768, 8192, 2) == 20);
	assert(bl_radio_packet_tech(1, 4096, 8192, 1) == 19);
	assert(bl_radio_packet_tech(1, 4096, -1, -1) == 14);
	assert(bl_radio_packet_tech(0, 32768, 8192, 1) == 0);
	assert(bl_radio_packet_tech(3, 32768, 8192, 1) == 0);
	assert(bl_radio_packet_tech(-1, 32768, 4096, 1) == 14);
	assert(!strcmp(bl_radio_tech_name(20), "NR"));
	assert(!bl_radio_plmn_valid("123456", 6));
	assert(!bl_radio_plmn_valid("000000", 6));
	assert(!bl_radio_plmn_valid("01+01", 5));
	assert(!bl_radio_plmn_valid("00001", 4));
	assert(bl_radio_plmn_valid("00101", 5));
	assert(bl_radio_plmn_valid("001001", 6));
}

#define RF_LTE "+ECSQ: 17,22,-281,0,0,-41,-369,4096,-3,1\r\n"
#define RF_NR "+ECSQ: 0,0,0,0,0,-19,-335,32768,40,1,-49,-353,12\r\n"
#define RF_INCOMPLETE "+ECSQ: 0,0,0,0,0,-19,-340,32768,40,1\r\n"

static void begin_mapping(unsigned int requested)
{
	initialize();
	s.subscribed[0] = s.subscribed[1] = false;
	s.slots[0].sim = s.slots[1].sim = BL_SIM_UNKNOWN;
	s.major = requested ?: 1;
	s.discover_primary = !requested;
	s.eea_md1 = eea_ccif = true;
}

static void primary_protocol(void)
{
	static const char *const bad[] = {
		"+ES3G: 0\r\n" OK, "+ES3G: 4\r\n" OK, "+ES3G: 8\r\n" OK,
		"+ES3G: 3\r\n" OK, "+ES3G: 1,broken\r\n" OK, "+ES3G: -1\r\n" OK,
		"+ES3G: 1\r\n+ES3G: 1\r\n" OK, "+ES3G: \r\n" OK, OK
	};
	const char *mask[] = { NULL, "+ES3G: 1,4\r\n" OK, "+ES3G: 2\r\n" OK };

	for (unsigned int major = 1; major <= 2; ++major) {
		begin_mapping(0);
		feed_line(2, "+EIND: 1\r\n");
		expect(59, "AT+ES3G?", mask[major]);
		expect(55, "AT+ES3G?", mask[major]);
		for (unsigned int i = 1; i <= 2; ++i) {
			int dlci = i == major ? 59 : 55;

			expect(dlci, "ATE0Q0V1", OK);
			expect(dlci, "AT+CMEE=1", OK);
			expect(dlci, "AT+ESIMS=1", OK);
		}
		expect(major == 1 ? 61 : 57, "AT+CPIN?", READY);
		expect(major == 2 ? 61 : 57, "AT+CPIN?", "+CME ERROR: 10\r\n");
		assert(!radio_initialize(&s));
		assert(s.major == major && !s.discover_primary && s.primary_reports == 2);
		assert(s.slots[major - 1].sms_ready && !s.slots[2 - major].sms_ready);
		assert(s.slots[0].sim == BL_SIM_READY && s.slots[1].sim == BL_SIM_ABSENT);
		assert(!status(&s, 0, &out) && strstr(out.text, "primary_source=es3g"));
		assert(bind_primary(&s) == -EBUSY);
		done();
	}
	for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
		begin_mapping(0);
		expect(59, "AT+ES3G?", bad[i]);
		assert(radio_initialize(&s) == -EPROTO && !s.primary_reports);
		done();
	}
	begin_mapping(0);
	expect(59, "AT+ES3G?", mask[2]);
	expect(55, "AT+ES3G?", mask[1]);
	assert(radio_initialize(&s) == -EXDEV && !s.primary_reports && s.discover_primary);
	begin_mapping(2);
	expect(59, "AT+ES3G?", mask[1]);
	assert(radio_initialize(&s) == -EXDEV);
	begin_mapping(0);
	expect(59, "AT+ES3G?", mask[1]);
	expect(55, "AT+ES3G?", "ERROR\r\n");
	assert(radio_initialize(&s) == -ENODATA);
	begin_mapping(0);
	race = 5;
	expect(59, "AT+ES3G?", mask[2]);
	assert(radio_initialize(&s) == -ESTALE && s.discover_primary);
	begin_mapping(2);
	expect(59, "AT+ES3G?", mask[2]);
	expect(55, "AT+ES3G?", "ERROR\r\n");
	assert(!bind_primary(&s) && s.primary_reports == 1 && s.major == 2);
	assert(!status(&s,0,&out) && strstr(out.text, "primary_source=manual-one"));
	begin_mapping(1);
	expect(59, "AT+ES3G?", "ERROR\r\n");
	expect(55, "AT+ES3G?", "ERROR\r\n");
	assert(!bind_primary(&s) && !s.primary_reports && s.major == 1);
	assert(!status(&s,0,&out) && strstr(out.text, "primary_source=manual\n"));
	begin_mapping(0);
	s.eea_md1 = false;
	assert(radio_initialize(&s) == -EOPNOTSUPP);
	done();
}

static void signals(void)
{
	struct slot_state *p = &s.slots[0];
	struct bl_radio_reply e = { .kind = BL_RADIO_ECSQ, .signal_count = 10 };
	struct bl_rf v;

	initialize();
	packet_session = s.eea_md1 = true;
	s.ccif_only = false;
	expect(8, "AT+ECSQ", RF_LTE RF_INCOMPLETE RF_NR OK);
	assert(!read_signals(&s, 1));
	assert(p->rf[BL_RF_LTE].valid && p->rf[BL_RF_NR].valid);
	assert(!s.slots[1].rf[BL_RF_NR].valid);
	assert(!rf_status(p, &out));
	assert(strstr(out.text, "rsrp_dbm=-93 rsrq_db=-11 rssnr_tenth_db=-8 strength=21"));
	assert(strstr(out.text, "ss_rsrp_dbm=-84 ss_rsrq_db=-5 ss_sinr_db=10"));
	assert(strstr(out.text, "csi_rsrp_dbm=-89 csi_rsrq_db=-13 csi_sinr_db=3"));
	expect(8, "AT+ECSQ", RF_LTE "ERROR\r\n");
	assert(read_signals(&s, 1) == -EREMOTEIO);
	assert(!p->rf[BL_RF_LTE].valid && !p->rf[BL_RF_NR].valid);
	expect(8, "AT+ECSQ", RF_INCOMPLETE OK);
	assert(read_signals(&s, 1) == -ENODATA && !p->rf[BL_RF_NR].valid);
	feed_line(2, RF_NR);
	race = 3;
	expect(8, "AT+ECSQ", RF_LTE RF_NR OK);
	assert(!read_signals(&s, 1));
	assert(p->rf[BL_RF_LTE].value.power == -72 && p->rf[BL_RF_LTE].event);
	assert(!p->rf[BL_RF_NR].event && s.slots[1].rf[BL_RF_NR].event);
	race = 0;
	expect(8, "AT+ECSQ", RF_LTE OK);
	assert(!read_signals(&s, 1) && !p->rf[BL_RF_LTE].event);
	assert(p->rf[BL_RF_LTE].value.power == -93 && !p->rf[BL_RF_NR].valid);
	feed_line(7, RF_NR);
	clear_registration(p);
	assert(!p->rf[BL_RF_NR].valid && !p->rf[BL_RF_LTE].valid);
	race = 4;
	expect(8, "AT+ECSQ", RF_LTE RF_NR OK);
	assert(read_signals(&s, 1) == -ESTALE);
	assert(!p->rf[BL_RF_NR].valid && s.slots[1].rf[BL_RF_NR].valid);
	done();

	e.signal[7] = 2;
	e.signal[1] = 99;
	e.signal[2] = -317;
	assert(bl_radio_measure(&e, &v) == BL_RF_GSM && v.strength == 16 &&
	       v.quality == INT_MAX && v.power == -80);
	e.signal[1] = 8;
	assert(bl_radio_measure(&e, &v) == -ERANGE);
	e.signal[7] = 16;
	e.signal[3] = -399;
	assert(bl_radio_measure(&e, &v) == BL_RF_UMTS && v.power == -100 &&
	       v.strength == 6 && v.quality == 8);
	e.signal[7] = 256;
	e.signal[1] = -76;
	assert(bl_radio_measure(&e, &v) == BL_RF_CDMA && v.power == INT_MAX);
	e.signal[7] = 1024;
	assert(bl_radio_measure(&e, &v) == BL_RF_EVDO && v.quality == -76);
	e.signal[7] = 8192;
	e.signal[1] = 96;
	e.signal[5] = -7;
	e.signal[6] = -568;
	e.signal[8] = 220;
	assert(bl_radio_measure(&e, &v) == BL_RF_LTE && v.power == -140 &&
	       v.quality == -3 && v.ratio == 300);
	e.signal[7] = 32768;
	assert(bl_radio_measure(&e, &v) == -EPROTO);
	e.signal_count = 13;
	e.signal[8] = 168;
	e.signal[12] = 98;
	assert(bl_radio_measure(&e, &v) == BL_RF_NR && v.ratio == 40 && v.csi_ratio == 23);
	e.signal[5] = e.signal[6] = e.signal[8] = e.signal[10] = 32767;
	e.signal[11] = -172;
	e.signal[12] = -94;
	assert(bl_radio_measure(&e, &v) == BL_RF_NR && v.power == INT_MAX &&
	       v.quality == INT_MAX && v.ratio == INT_MAX && v.csi_quality == INT_MAX &&
	       v.csi_power == -44 && v.csi_ratio == -23);
	e.signal[8] = INT_MAX;
	assert(bl_radio_measure(&e, &v) == -ERANGE);
}

static void radio_events(void)
{
	struct request r;

	initialize();
	feed_line(7, "+EREG: 1,\"000000\",\"000000000\",4096,0,0\r\n");
	feed_line(7, "+EGREG: 5,\"000000\",\"000000000\",32768,\"00\",0,0,0,0,0\r\n");
	feed_line(2, "+EGREG: 1,\"000000\",\"000000000\",8192,\"00\",0,0,0,0,0\r\n");
	feed_line(7, "+ECPI: 1,6,,,,,\"\",,\"\"\r\n");
	feed_line(2, "+ENRCABAND: 1,78,0\r\n");
	assert(!s.failed && !s.malformed);
	assert(s.slots[0].cs_act == 4096 && s.slots[0].ps_act == 32768);
	assert(s.slots[0].changes == 1 && s.slots[1].changes == 0);
	assert(s.slots[1].ps_act == 8192 && s.slots[1].nr_ca[1] == 78);
	assert(s.slots[0].nr_ca[1] == -1);
	feed_line(7, "+ESIMS: 0,0\r\n");
	assert(s.slots[0].generation == 2 && s.slots[0].ps_act == -1);
	assert(s.slots[1].generation == 1 && s.slots[1].ps_act == 8192);
	initialize();
	packet_session = s.eea_md1 = true;
	s.ccif_only = false;
	r = req(OP_ACCESS);
	expect(57, "AT+CPIN?", READY);
	expect(8, "AT+EMDVER?", MD_NR);
	expect(55, "AT+ERAT?", "+ERAT: 0,0,22,128,0\r\n" OK);
	expect(8, "AT+E5GOPT?", "+E5GOPT: 7\r\n" OK);
	expect(57, "AT+EREG?", "+EREG: 3,1,\"0000\",\"000000000\",16,0,0\r\n" OK);
	expect(57, "AT+EGREG?", "+EGREG: 3,5,\"0000\",\"000000000\",32768,0,0,0,0,0\r\n" OK);
	expect(57, "AT+CEREG?", "+CEREG: 3,1\r\n" OK);
	expect(57, "AT+C5GREG?", "+C5GREG: 3,5\r\n" OK);
	expect(57, "AT+CIREG?", "+CIREG: 1,0,0\r\n" OK);
	expect(57, "AT+EOPS?", "+EOPS: 0,2,\"00101\",11\r\n" OK);
	expect(57, "AT+PSBEARER?", "+PSBEARER: 4096,1,0,0\r\n" OK);
	expect(8, "AT+ENRCABAND?", "+ENRCABAND: 1,78\r\n" OK);
	expect(8, "AT+ECSQ", RF_LTE RF_NR OK);
	assert(!radio_dispatch(&s, &r, &out));
	assert(strstr(out.text, "rf=lte source=query") && strstr(out.text, "rf=nr source=query"));
	assert(strstr(out.text, "packet_ril=20 packet=NR\n"));
	assert(strstr(out.text, "voice_ril=3 voice=UMTS nr_ca=1,78,0\n"));
	assert(!strstr(out.text, "00101"));
	done();
}
static void event_cache(void)
{
	initialize();
	feed_line(7, "+EGREG: 5,\"000000\",\"000000000\",32768,\"00\",0,0,0,0,0\r\n");
	for (unsigned i = 0; i < 3; ++i) {
		expect(57, "AT+EREG?", "ERROR\r\n");
		expect(57, "AT+EGREG?", i == 1 ?
		       "+EGREG: 3,1,\"0000\",\"000000000\",4096,0,0,0,0,0\r\n" OK :
		       "ERROR\r\n");
		expect(57, "AT+CEREG?", "ERROR\r\n");
		expect(57, "AT+CIREG?", "ERROR\r\n");
		expect(57, "AT+EOPS?", "ERROR\r\n");
		expect(57, "AT+PSBEARER?", "ERROR\r\n");
		expect(8, "AT+ECSQ", "ERROR\r\n");
		assert(read_registration(&s, 1) == (i == 2 ? -ENODATA : 0));
		assert(s.slots[0].ps_act == (i == 0 ? 32768 : i == 1 ? 4096 : -1));
		assert(s.slots[0].reg_events.ps == (i == 0 ? 1U : 0U));
		done();
	}
	feed_line(7, "+EGREG: 1\r\n");
	assert(s.slots[0].reg_events.ps);
	clear_registration(&s.slots[0]);
	assert(!s.slots[0].reg_events.ps && s.slots[0].ps == -1);
}

static void reports(void)
{
	struct request r;

	initialize();
	r = req(OP_ENABLE);
	r.arg = 1;
	expect(8, "AT+EMDVER?", MD_NR);
	expect(57, "AT+CPIN?", READY);
	expect(59, "AT+ESADM?", "+ESADM: 3\r\n" OK);
	expect(55, "AT+CMER=1,0,0,2,0", OK);
	expect(8, "AT+EMDVER?", MD_NR);
	expect(8, "AT+EREG=3", OK);
	expect(8, "AT+EGREG=3,1", "ERROR\r\n");
	expect(8, "AT+EGREG=3", OK);
	expect(8, "AT+PSBEARER=1", OK);
	expect(8, "AT+ECSQ=1", OK);
	expect(8, "AT+EOPS=3,2", OK);
	expect(8, "AT+EOPS=6,1", "ERROR\r\n");
	expect(8, "AT+EOPS=3,2", OK);
	expect(8, "AT+ENRCABAND=1", OK);
	expect(9, "AT+CCWA=1", OK);
	expect(9, "AT+ECPI=4294967295", OK);
	expect(59, "AT+EFUN=2", OK);
	expect(59, "AT+EFUN?", "+EFUN: 2\r\n" OK);
	assert(!radio_dispatch(&s, &r, &out));
	assert(s.slots[0].reports && !s.slots[1].reports && s.esims_initialized[0]);
	assert(strstr(out.text, "enabled_slots=1"));
	done();
	initialize();
	expect(8, "AT+EMDVER?", "+EMDVER: \"POWER_ON_WITHOUT_ESIMS\",0\r\n" OK);
	expect(55, "AT+ESIMS", OK);
	expect(57, "AT+CPIN?", READY);
	expect(57, "AT+CPIN?", READY);
	assert(!prepare_slot(&s, 1));
	assert(!prepare_slot(&s, 1));
	done();
	initialize();
	expect(8, "AT+EMDVER?", "+EMDVER: \"5G_SUPPORTED\",1\r\n+EMDVER: \"5G_SUPPORTED\",0\r\n" OK);
	assert(features(&s, 1) == -EPROTO && s.slots[0].nr_support == -1);
	done();
}

static void preferred(void)
{
	static const int expected[] = {
		2,0,1,2,7,7,7,10,11,6,14,3,5,1,1,5,2,6,2,5,6,10,14,15,
		19,27,22,30,21,21,22,21,22,30,
	};
	struct request r;
	struct bl_radio_rat rat;
	bool allowed;

	initialize();
	s.slots[0].modes = s.slots[1].modes = UINT64_MAX;
	s.slots[0].nr_support = s.slots[1].nr_support = 1;
	for (unsigned int i = 0; i <= 33; ++i) {
		int pref = 0, mode = expected[i];
		bool c2k = mode == 7 || mode == 10 || mode == 11 || mode == 14 ||
			   mode == 27 || mode == 30;
		if (i == 5) pref = 32;
		if (i == 6) pref = 64;
		if (i == 0 || i == 16 || i == 18) pref = 2;
		if (i == 9 || i == 10 || i == 17 || i == 20 || i == 22) pref = 4;
		if (i >= 24) pref = 128;
		assert(!check_mode(&s, 2, i, false, &rat));
		assert(rat.mode == mode && rat.preference == pref);
		assert(check_mode(&s, 1, i, false, &rat) == (c2k ? -EOPNOTSUPP : 0));
	}
	assert(check_mode(&s, 2, 101, false, &rat) == -EOPNOTSUPP);
	initialize();
	r = req(OP_SET_MODE);
	r.arg = 26;
	expect(57, "AT+CPIN?", READY);
	expect(8, "AT+EMDVER?", MD_NR);
	expect(55, "AT+ERAT=?", "+ERAT: (0-8, 10-12, 14)\r\n" OK);
	expect(55, "AT+ERAT?", "+ERAT: 0,0,6,4,0\r\n" OK);
	expect(8, "AT+E5GOPT?", "+E5GOPT: 5\r\n" OK);
	expect(9, "AT+CLCCS", OK);
	expect(55, "AT+ERAT=22,128", OK);
	expect(55, "AT+ERAT?", "+ERAT: 0,0,22,128,0\r\n" OK);
	assert(!radio_dispatch(&s, &r, &out));
	assert(strstr(out.text, "rat_readback=confirmed erat=22 preference=128"));
	assert(s.slots[0].modes == UINT64_C(0x5dff));
	done();
	initialize();
	s.slots[0].modes = UINT64_C(0x5dff);
	s.slots[0].nr_support = 1;
	expect(8, "AT+E5GOPT?", "ERROR\r\n");
	assert(!nr_legacy_modes(&s, 1, &allowed) && !allowed);
	assert(check_mode(&s, 1, 26, allowed, &rat) == -EOPNOTSUPP);
	s.slots[0].rat = 22;
	assert(!nr_legacy_modes(&s, 1, &allowed) && allowed);
	s.slots[0].modes ^= 1;
	assert(!nr_legacy_modes(&s, 1, &allowed) && !allowed);
	s.slots[0].modes = UINT64_C(0x5dff);
	s.slots[0].nr_support = 0;
	assert(!nr_legacy_modes(&s, 1, &allowed) && !allowed);
	done();
}

static void operator_selection(void)
{
	struct request r;

	for (int test = 0; test < 8; ++test) {
		initialize();
		r = req(OP_MANUAL);
		r.size = 5;
		memcpy(r.data, "00101", 5);
		if (test == 7) {
			++r.card_generation;
			assert(radio_dispatch(&s, &r, &out) == -ESTALE);
			done();
			continue;
		}
		if (test == 6) {
			r.arg = 3;
			r.flags = 1;
			assert(radio_dispatch(&s, &r, &out) == -EINVAL);
			done();
			continue;
		}
		expect(57, "AT+CPIN?", READY);
		if (test == 1) {
			r.arg = 11;
			r.flags = 1;
			expect(8, "AT+EMDVER?", MD_NR);
		}
		expect(8, "AT+EOPS=3,2", OK);
		expect(9, "AT+CLCCS", OK);
		if (test >= 3) {
			if (test == 5)
				connected = false;
			else
				race = test - 2;
			assert(radio_dispatch(&s, &r, &out) == (test == 5 ? -ECANCELED : -ESTALE));
			done();
			continue;
		}
		expect(8, test == 1 ? "AT+COPS=1, 2, \"00101\", 11" : "AT+COPS=1, 2, \"00101\"", OK);
		expect(57, "AT+EOPS?", test == 2 ? "+EOPS: 1,2,\"00102\",11\r\n" OK :
		       "+EOPS: 1,2,\"00101\",11\r\n" OK);
		assert(radio_dispatch(&s, &r, &out) == (test == 2 ? -ENODATA : 0));
		assert(strstr(out.text, test == 2 ? "operator_readback=unconfirmed do_not_repeat=1" :
			      "operator_readback=confirmed"));
		assert(!strstr(out.text, "00101") && !strstr(out.text, "00102"));
		done();
	}
	initialize();
	r = req(OP_AUTO);
	expect(57, "AT+CPIN?", READY);
	expect(9, "AT+CLCCS", OK);
	expect(8, "AT+EOPS=0", OK);
	expect(57, "AT+EOPS?", "+EOPS: 0,2,\r\n" OK);
	assert(!radio_dispatch(&s, &r, &out));
	assert(strstr(out.text, "automatic_selection=accepted\noperator_readback=confirmed"));
	done();
}
static void negative_ack(void)
{
	struct mailbox *b;

	initialize();
	s.sms = calloc(1, sizeof(*s.sms));
	assert(s.sms);
	b = &s.sms->slots[0];
	b->listening = b->configured = true;
	b->generation = s.slots[0].generation;
	feed_line(7, "+CDS: 9\r\n00\r\n");
	assert(b->count == 1 && b->rejected == 1);
	expect(10, "AT+ECDSCNMA=2, 3, \"00FF00\"", OK);
	sms_pump(&s);
	assert(b->ack_inflight);
	assert(!session_pump(&s, 20));
	assert(!b->ack_inflight);
	feed_line(7, "+CMT: ,9\r\nOK\r\n");
	assert(!s.stray && b->count == 1 && b->rejected == 2);
	expect(10, "AT+CNMA=2, 3, \"00FF00\"", OK);
	sms_pump(&s);
	assert(!session_pump(&s, 20));
	assert(!b->ack_inflight && !b->count);
	done();
	sms_finish(&s);
}
static void operator_survey(void)
{
	static const char good[] =
		"+COPS: (0,\"a,b\",\"x\",\"00101\",0),(1,\"a(b)\",\"\",\"00102\",\"ABCD\",2),"
		"(2,\"\\\"\",\"x\",\"001003\",7),(3,\"x\"\"y\",\"x\",\"00104\",11),"
		"(1,\"\",\"\",\"00105\",12),(2,\"\",\"\",\"00106\",13),,(0-4),(0-2)\r\n" OK;
	static const char *const invalid[] = {
		"+COPS: (1,\"a\",\"x\",\"00101\",7),(9,\"b\",\"y\",\"00102\",0)\r\n" OK,
		"+COPS: (1,\"a\",\"x\",\"00101\",1)\r\n" OK,
		"+COPS: (1,\"a\",\"x\",\"00101\",14)\r\n" OK,
		"+COPS: (1,\"a\",\"x\",\"00101\",7),,(0-2),(0-1),invalid\r\n" OK,
		"+COPS: (1,\"a\",\"x\",\"00101\",7)\r\nERROR\r\n",
		"+COPS: (1,\"a\",\"x\",\"00101\",7)\r\n+COPS: (2,\"b\",\"y\",\"00102\",0)\r\n" OK,
		"+COPS: (1,\"a\",\"x\",\"00A01\",0)\r\n" OK,
		"+COPS: (1,\"a\",\"x\",\"00101\",7\r\n" OK,
	};
	struct request r;
	static char large[BL_RADIO_SURVEY_LINE + 160];

	initialize();
	r = req(OP_SCAN);
	expect(57, "AT+CPIN?", READY);
	expect(9, "AT+CLCCS", OK);
	expect(56, "AT+COPS=?", good);
	assert(!radio_dispatch(&s, &r, &out));
	assert(strstr(out.text, "plmn=00101 state=unknown act=0 rat=2G\n"));
	assert(strstr(out.text, "plmn=00102 state=available act=2 rat=3G\n"));
	assert(strstr(out.text, "plmn=001003 state=current act=7 rat=4G\n"));
	assert(strstr(out.text, "plmn=00104 state=forbidden act=11 rat=5G\n"));
	assert(strstr(out.text, "slot=1 operators=6\n"));
	assert(!strstr(out.text, "ABCD") && !strstr(out.text, "a,b"));
	done();
	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
		initialize();
		r = req(OP_SCAN);
		expect(57, "AT+CPIN?", READY);
		expect(9, "AT+CLCCS", OK);
		expect(56, "AT+COPS=?", invalid[i]);
		assert(radio_dispatch(&s, &r, &out) < 0);
		assert(!out.size && !out.text[0]);
		done();
	}
	for (unsigned i = 0; i < 3; ++i) {
		size_t target = i == 0 ? LINE_CAP + 1 :
				i == 1 ? BL_RADIO_SURVEY_LINE : BL_RADIO_SURVEY_LINE + 1;
		const char *prefix = "+COPS: (1,\"", *tail = "\",\"\",\"00101\",7)";
		char *p;

		strcpy(large, prefix);
		p = large + strlen(prefix);
		memset(p, 'x', target - strlen(tail) - strlen(prefix));
		strcpy(large + target - strlen(tail), tail);
		strcat(large, "\r\n" OK);
		initialize();
		r = req(OP_SCAN);
		expect(57, "AT+CPIN?", READY);
		expect(9, "AT+CLCCS", OK);
		expect(56, "AT+COPS=?", large);
		assert(radio_dispatch(&s, &r, &out) == (i < 2 ? 0 : -EMSGSIZE));
		assert((!!out.size) == (i < 2));
		assert(!s.failed && !s.lines[56].len && !s.lines[56].drain_survey);
		for (size_t k = 0; k < sizeof(s.survey); ++k)
			assert(!s.survey[k]);
		expect(57, "AT+CPIN?", READY);
		assert(!require_sim(&s, 1));
		done();
	}
	initialize();
	r = req(OP_SCAN);
	busy_data = true;
	assert(radio_dispatch(&s, &r, &out) == -EBUSY);
	busy_data = false;
	busy_voice = true;
	assert(radio_dispatch(&s, &r, &out) == -EBUSY);
	busy_voice = false;
	done();
	initialize();
	r = req(OP_SCAN);
	expect(57, "AT+CPIN?", READY);
	expect(9, "AT+CLCCS", "+CLCCS: 1,1,,,,1,6,0,0,0,\"\",,,0\r\n" OK);
	assert(radio_dispatch(&s, &r, &out) == -EBUSY);
	done();
	initialize();
	r = req(OP_SCAN);
	race = 2;
	expect(57, "AT+CPIN?", READY);
	expect(9, "AT+CLCCS", OK);
	assert(radio_dispatch(&s, &r, &out) == -ESTALE);
	done();
	initialize();
	r = req(OP_SCAN);
	expect(57, "AT+CPIN?", READY);
	expect(9, "AT+CLCCS", OK);
	expect(56, "AT+COPS=?", "+COPS: ,,(0-4),(0-2)\r\n" OK);
	assert(!radio_dispatch(&s, &r, &out));
	assert(!strcmp(out.text, "slot=1 operators=0\n"));
	done();
}

#define ACTIVE "+CLCCS: 1,0,,,,1,6,0,0,0,\"\",,,0\r\n"
#define HELD "+CLCCS: 2,0,,,,1,13,0,0,0,\"\",,,0\r\n"
#define WAITING "+CLCCS: 3,1,,,,1,12,0,0,0,\"\",,,0\r\n"
#define GROUP_A "+CLCCS: 1,0,,,,1,6,1,0,0,\"\",,,0\r\n"
#define GROUP_B "+CLCCS: 2,1,,,,1,6,1,0,0,\"\",,,0\r\n"
#define IMS "+CLCCS: 2,0,,,,20,6,0,0,0,\"\",,,0\r\n"
static void extra_calls(void)
{
	static const struct {
		enum operation op;
		unsigned int a, b;
		const char *list, *wire;
	} actions[] = {
		{ OP_HOLD, 1, 0, ACTIVE OK, "AT+CHLD=2" },
		{ OP_RESUME, 2, 0, HELD OK, "AT+CHLD=2" },
		{ OP_SWAP, 1, 2, HELD ACTIVE OK, "AT+CHLD=2" },
		{ OP_TAKE, 1, 3, ACTIVE WAITING OK, "AT+CHLD=2" },
		{ OP_DISMISS, 1, 3, ACTIVE WAITING OK, "AT+CHLD=0" },
		{ OP_REPLACE, 1, 3, ACTIVE WAITING OK, "AT+CHLD=1" },
		{ OP_MERGE, 1, 2, ACTIVE HELD OK, "AT+CHLD=3" },
		{ OP_TRANSFER, 1, 2, ACTIVE HELD OK, "AT+CHLD=4" },
		{ OP_PRIVATE, 2, 0, GROUP_A GROUP_B OK, "AT+CHLD=22" },
		{ OP_TONE, 1, 0, ACTIVE OK, "AT+VTS=#" },
		{ OP_SECOND, 2, 0, HELD OK, "ATD5550100;" },
		{ OP_MERGE, 2, 1, ACTIVE HELD OK, NULL },
		{ OP_TAKE, 1, 2, ACTIVE HELD OK, NULL },
		{ OP_DISMISS, 1, 3, ACTIVE HELD WAITING OK, NULL },
		{ OP_TRANSFER, 1, 2, ACTIVE IMS OK, NULL },
		{ OP_RESUME, 1, 0, ACTIVE OK, NULL },
		{ OP_SECOND, 1, 0, ACTIVE OK, NULL },
		{ OP_HOLD, 1, 0, GROUP_A GROUP_B OK, NULL },
		{ OP_HOLD, 1, 0, ACTIVE ACTIVE OK, NULL },
		{ OP_PRIVATE, 3, 0, GROUP_A GROUP_B OK, NULL },
		{ OP_TONE, 2, 0, HELD OK, NULL },
		{ OP_TONE, 1, 0, ACTIVE OK, NULL },
	};
	struct call_identity key = {};
	struct request r;

	for (size_t i = 0; i < sizeof(actions) / sizeof(*actions); ++i) {
		initialize();
		r = req(actions[i].op);
		r.arg = actions[i].a;
		r.flags = actions[i].b;
		if (r.op == OP_TONE) {
			r.data[0] = actions[i].wire ? '#' : ';';
			r.size = 1;
			busy_voice = true;
		}
		if (r.op == OP_SECOND)
			strcpy(r.address, "5550100");
		expect(9, "AT+CLCCS", actions[i].list);
		if (actions[i].wire) {
			bool chld = r.op != OP_TONE && r.op != OP_SECOND;

			if (chld)
				expect(57, "AT+CREG?", "+CREG: 2,1,\"0000\",\"00000000\",2\r\n" OK);
			expect(chld ? 57 : 9, actions[i].wire, OK);
		}
		assert((!radio_dispatch(&s, &r, &out)) == !!actions[i].wire);
		assert(!strstr(out.text, "5550100") && !strstr(out.text, "VTS="));
		done();
	}
	initialize();
	r = req(OP_HOLD);
	r.arg = 1;
	race = 1;
	expect(9, "AT+CLCCS", ACTIVE OK);
	assert(radio_dispatch(&s, &r, &out) == -ESTALE);
	done();
	initialize();
	r = req(OP_HOLD);
	r.arg = 1;
	busy_voice = true;
	assert(radio_dispatch(&s, &r, &out) == -EBUSY);
	done();
	initialize();
	r = req(OP_TONE);
	r.arg = 1;
	r.size = 1;
	r.data[0] = '1';
	r.changes++;
	assert(radio_dispatch(&s, &r, &out) == -ESTALE);
	done();
	initialize();
	expect(9, "AT+CLCCS", ACTIVE HELD OK);
	assert(!active_voice_call(&s, 1, 1, &key, true));
	expect(9, "AT+CLCCS", HELD ACTIVE OK);
	assert(!active_voice_call(&s, 1, 1, &key, false));
	expect(9, "AT+CLCCS", ACTIVE OK);
	assert(active_voice_call(&s, 1, 1, &key, false) == -ESTALE);
	expect(9, "AT+CLCCS", GROUP_A GROUP_B OK);
	assert(active_voice_call(&s, 1, 1, &key, true) == -ENOTCONN);
	key.group = true;
	expect(9, "AT+CLCCS", GROUP_A GROUP_B OK);
	assert(!active_voice_call(&s, 1, 1, &key, true));
	expect(9, "AT+CLCCS", GROUP_A GROUP_B WAITING OK);
	assert(active_voice_call(&s, 1, 1, &key, false) == -EBUSY);
	expect(9, "AT+CLCCS", GROUP_A IMS OK);
	assert(active_voice_call(&s, 1, 1, &key, false) == -EOPNOTSUPP);
	done();
}

static void ims_events(void)
{
	struct request r;
	struct slot_state *p = &s.slots[0];

	initialize();
	r = req(OP_IMS_ON);
	assert(radio_dispatch(&s, &r, &out) == -EOPNOTSUPP);
	done();
	initialize();
	r = req(OP_IMS_PROBE);
	expect(57, "AT+CPIN?", READY);
	expect(10, "AT+EMULTIIMS?", "+EMULTIIMS: 2\r\n" OK);
	expect(10, "AT+CIREG?", "+CIREG: 2,1,5\r\n" OK);
	expect(10, "AT+CIREP?", "+CIREP: 1,1\r\n" OK);
	assert(!radio_dispatch(&s, &r, &out));
	assert(strstr(out.text, "ims_reg=1") && strstr(out.text, "voice_cap=1 sms_cap=1 vops=1"));
	feed_line(7, "+CIREPI: 0,1\r\n");
	assert(p->packet_voice.handovers == 1 && p->packet_voice.vops == 1);
	feed_line(7, "+CIREPI: 0\r\n+CIREGU: 1,4\r\n+ESPEECH: 1,4,0\r\n");
	assert(p->packet_voice.vops == 0 && p->packet_voice.caps == 4 && p->packet_voice.speech == 1);
	feed_line(2, "+CIREGU: 1,5\r\n");
	assert(s.slots[1].packet_voice.caps == 5 && p->packet_voice.caps == 4);
	feed_line(7, "+EIMS: 0\r\n");
	assert(!p->packet_voice.pending && p->ims == 1);
	feed_line(7, "+EIMCFLAG: 0\r\n");
	assert(!p->packet_voice.enabled && !p->ims && !p->packet_voice.caps_valid);
	feed_line(7, "+ESIMS: 1\r\n");
	assert(p->ims == -1 && p->packet_voice.enabled == -1 && p->packet_voice.vops == -1);
	done();
	for (int test = 0; test < 5; ++test) {
		initialize();
		packet_session = s.eea_md1 = true;
		s.ccif_only = false;
		r = req(test == 4 ? OP_IMS_OFF : OP_IMS_ON);
		expect(57, "AT+CPIN?", READY);
		expect(9, "AT+CLCCS", OK);
		expect(10, "AT+CIREG=2", OK);
		expect(10, "AT+EMULTIIMS?", test == 1 ? "+EMULTIIMS: 1\r\n" OK :
		       "+EMULTIIMS: 2\r\n" OK);
		expect(10, "AT+CIREP=1", OK);
		expect(10, "AT+CIREG?", test == 2 ? "+CIREG: 2,1,5\r\n" OK :
		       "+CIREG: 2,0,0\r\n" OK);
		expect(10, "AT+CIREP?", test == 3 ? "+CIREP: 0,1\r\n" OK :
		       "+CIREP: 1,1\r\n" OK);
		if (!test || test == 2)
			expect(54, "AT+EIMSPDN= \"onoff\", 1", OK);
		if (!test)
			expect(10, "AT+EIMS=1", "+EIMS: 1\r\n" OK);
		else if (test == 4)
			expect(10, "AT+EIMS=0", "+EIMS: 0\r\n+EIMCFLAG: 0\r\n" OK);
		assert((!radio_dispatch(&s, &r, &out)) == (!test || test == 2 || test == 4));
		if (!test) {
			assert(p->packet_voice.pending == 1 && !p->ims && p->packet_voice.enabled == -1);
			feed_line(7, "+EIMCFLAG: 1\r\n");
			assert(p->packet_voice.enabled == 1 && !p->ims);
			feed_line(7, "+CIREGU: 1,5\r\n");
			assert(p->ims == 1 && p->packet_voice.caps == 5);
			assert(p->packet_voice.listening);
			feed_line(10, "+EIMSPDN: \"notify\", 5, 1, \"ims\"\r\n");
			feed_line(7, "+EIMSPDN: \"notify\", 5, 1, \"emergency\"\r\n");
			feed_line(7, "+EIMSPDN: \"notify\", 5, 2, \"ims\"\r\n");
			feed_line(7, "+EIMSPDN: \"notify\", 5, 1, \"ims\", 1, 2\r\n");
			assert(!p->packet_voice.queued);
			feed_line(7, "+EIMSPDN: \"notify\", 5, 1, \"ims\", 1\r\n");
			feed_line(7, "+EIMSPDN: \"notify\", 5, 1, \"ims\", 1\r\n");
			assert(p->packet_voice.queued == 1 && !p->packet_voice.confirms);
			expect(54, "AT+EIMSPDN= \"confirm\", 5, 0", OK);
			ims_pump(&s);
			assert(!p->packet_voice.queued && p->packet_voice.confirms == 1);
			feed_line(7, "+EIMSPDN: \"notify\", 5, 0, \"ims\"\r\n");
			feed_line(7, "+EIMSPDN: \"reject\", 5, \"ims\"\r\n");
			ims_pump(&s);
			assert(!p->packet_voice.queued && p->packet_voice.rejects == 1);
			feed_line(7, "+EIMSPDN: \"notify\", 1, 1, \"ims\"\r\n+ESIMS: 1\r\n");
			ims_pump(&s);
			assert(!p->packet_voice.listening && !p->packet_voice.queued);
		} else if (test == 4) {
			assert(p->packet_voice.pending == -1 && !p->packet_voice.enabled);
		}
		done();
	}
}

static void ims_calls(void)
{
	struct request r;
	struct call_identity id = {.ims = true};
	struct slot_state *p;
	unsigned int i;

	initialize();
	packet_session = s.eea_md1 = true;
	s.ccif_only = false;
	p = &s.slots[0];
	assert(!ims_speech_ready(&s, 1));
	feed_line(7, "+CIREGU: 1,5\r\n+CIREPI: 1\r\n");
	assert(!ims_speech_ready(&s, 1));
	feed_line(7, "+ESPEECH: 1,4,0\r\n");
	assert(ims_speech_ready(&s, 1) && !ims_speech_ready(&s, 2));
	expect(9, "AT+CLCCS", IMS OK);
	assert(!active_voice_call(&s, 1, 2, &id, true));
	for (i = 21; i <= 25; ++i) {
		char str[80];
		snprintf(str, sizeof(str), "+CLCCS: 2,0,,,,%u,6,0,0,0,\"\",,,0\r\n" OK, i);
		expect(9, "AT+CLCCS", str);
		assert(active_voice_call(&s, 1, 2, &id, false) == -EOPNOTSUPP);
	}
	feed_line(7, "+CIREGU: 1,15\r\n");
	assert(!ims_speech_ready(&s, 1));
	feed_line(7, "+CIREGU: 1,5\r\n+ESPEECH: 0,4,0\r\n");
	assert(!ims_speech_ready(&s, 1));
	feed_line(7, "+ESPEECH: 1,4,0\r\n");
	assert(ims_speech_ready(&s, 1));
	p->packet_voice.error = -EPROTO;
	assert(!ims_speech_ready(&s, 1));
	p->packet_voice.error = 0;
	r = req(OP_CALLS);
	expect(9, "AT+CLCCS", IMS OK);
	assert(!radio_dispatch(&s, &r, &out) && strstr(out.text, "kind=ims-voice"));
	r = req(OP_HANGUP);
	r.arg = 2;
	expect(9, "AT+CLCCS", IMS OK);
	expect(57, "AT+CHLD=12", OK);
	assert(!radio_dispatch(&s, &r, &out));
	feed_line(7, "+ESIMS: 1\r\n");
	assert(!ims_speech_ready(&s, 1));
	done();
}

static void supplementary(void)
{
	struct request r;
	struct ussd_dialog *u;
	char text[BL_USSD_TEXT];

	assert(!bl_ussd_decode("041F04400438043204350442", 24, 72, text));
	assert(!strcmp(text, "Привет"));
	assert(!bl_ussd_decode("656E0410", 8, 17, text) && !strcmp(text, "А"));
	assert(!bl_ussd_decode("48690A1B65", 10, 15, text) && !strcmp(text, "Hi €"));
	assert(bl_ussd_decode("1B", 2, 15, text) && !*text);
	assert(bl_ussd_decode("000041", 6, 72, text) && !*text);
	assert(bl_ussd_decode("0041202E", 8, 72, text) && !*text);
	assert(bl_ussd_decode("0041FF00", 8, 68, text) && !*text);
	assert(bl_ussd_decode("001B", 4, -1, text) && !*text);
	assert(bl_radio_slot_dlci(1, 1, BL_RADIO_SS) == 26);
	assert(bl_radio_slot_dlci(1, 2, BL_RADIO_SS) == 27);
	for (int test = 0; test < 4; test++) {
		initialize();
		packet_session = s.eea_md1 = true;
		s.ccif_only = false;
		u = &s.slots[0].ussd;
		r = req(OP_USSD_START);
		strcpy(r.data, "*000#");
		r.size = 5;
		if (test == 3)
			r.data[2] = '"';
		else {
			expect(27, "AT+CUSD=1", OK);
			expect(27, "AT+EAPPROVE=\"*000#\"", test == 1 ? "+EAPPROVE: 0,0\r\n" OK :
			       test == 2 ? "ERROR\r\n" : "+EAPPROVE: 1,0\r\n" OK);
		}
		if (!test)
			expect(27, "AT+ECUSD=2,1,\"002A0030003000300023\",72", OK);
		assert((!radio_dispatch(&s, &r, &out)) == !test);
		assert(!strstr(out.text, "*000#"));
		if (test) {
			assert(!u->active);
			done();
			continue;
		}
		assert(u->active && u->waiting);
		feed_line(2, "+CUSD: 0,\"0041\",72\r\n");
		assert(u->waiting && !u->unread);
		feed_line(7, "+CUSD: 1,\"04100411\",72\r\n");
		assert(u->active && !u->waiting && u->unread && !strcmp(u->text,"АБ"));
		r = req(OP_USSD_READ);
		r.arg = u->serial;
		assert(!radio_dispatch(&s, &r, &out) && strstr(out.text,"АБ"));
		assert(!u->unread && !u->text[0] && radio_dispatch(&s, &r, &out) == -ENODATA);
		r = req(OP_USSD_REPLY);
		r.arg = u->serial;
		strcpy(r.data, "1"); r.size = 1;
		expect(27, "AT+EAPPROVE=\"1\"", "+EAPPROVE: 1,0\r\n" OK);
		expect(27, "AT+ECUSD=2,1,\"0031\",72", "+CUSD: 0,\"4F4B\",15\r\n" OK);
		assert(!radio_dispatch(&s, &r, &out) && !u->active && u->unread && !strcmp(u->text,"OK"));
		assert(radio_dispatch(&s, &r, &out) == -ESTALE);
		ussd_expire(&s, u->until);
		assert(!u->active && !u->unread && !u->text[0] && u->error == -ETIMEDOUT);
		done();
	}
	initialize();
	r = req(OP_SMS_STORAGE);
	expect(57, "AT+CPIN?", READY);
	expect(56, "AT+CPMS?", "+CPMS: \"SM\",3,10,\"SM\",3,10,\"SM\",3,10\r\n" OK);
	assert(!radio_dispatch(&s, &r, &out) && strstr(out.text, "used=3 capacity=10"));
	done();
}

static void ussd_framing(void)
{
	char command[USSD_WIRE_BYTES], approval[224];
	struct request r;

	for (int test = 0; test <= 2; ++test) {
		initialize();
		packet_session = s.eea_md1 = true;
		s.ccif_only = false;
		r = req(OP_USSD_START);
		r.size = USSD_MAX_DIGITS;
		r.data[0] = '*';
		memset(r.data + 1, '0', r.size - 2);
		r.data[r.size - 1] = '#';
		assert(!encode_request(&r, command) && strlen(command) > BL_MUX_N1);
		snprintf(approval, sizeof(approval), "AT+EAPPROVE=\"%.*s\"", (int)r.size, r.data);
		expect(27, "AT+CUSD=1", OK);
		expect(27, approval, "+EAPPROVE: 1,0\r\n" OK);
		expect(27, command, OK);
		if (test == 1)
			s.mux.n1[27] = 255;
		cut_ss = test == 2;
		assert(radio_dispatch(&s, &r, &out) == (cut_ss ? -EIO : 0));
		if (cut_ss)
			assert(s.failed == -EIO && written == BL_MUX_N1);
		else {
			assert(!written && s.slots[0].ussd.waiting);
			r = req(OP_USSD_CANCEL);
			r.arg = s.slots[0].ussd.serial;
			expect(27, "AT+ECUSD=2,2", OK);
			assert(!radio_dispatch(&s,&r,&out) && !s.slots[0].ussd.active);
		}
		done();
	}
}
static void incoming_indication(void)
{
	struct request r;
	const char *offer = "+EAIC: 2,\"5550100\",129,0,1234,\"\",\"\",0\r\n";
	for (int test = 0; test <= 6; test++) {
		uint32_t ticket;
		struct slot_state *p;

		initialize();
		packet_session = s.eea_md1 = true;
		s.ccif_only = false;
		p = &s.slots[0];
		feed_line(7, offer);
		assert(!has_offer(p));
		r = req(OP_CALL_WATCH);
		expect(9, "AT+CLCCS", OK);
		expect(9, "AT+ECPI=4294967295", OK);
		expect(9, "AT+EAIC=2", OK);
		assert(!radio_dispatch(&s, &r, &out));
		s.changing_network = false;
		feed_line(7, offer);
		assert(has_offer(p));
		ticket = p->offer.ticket;
		feed_line(7, offer);
		assert(ticket == p->offer.ticket);
		assert(!status(&s, 1, &out));
		assert(!strstr(out.text, "5550100") && !strstr(out.text, "1234"));
		r = req(test == 1 ? OP_DECLINE : OP_ADMIT);
		r.arg = ticket;
		r.changes = p->changes;
		r.rings = p->incoming;
		if (test == 0)
			expect(9, "AT+EAIC=0,2,1234", OK);
		else if (test == 1)
			expect(9, "AT+EAIC=1,2,1234", OK);
		else if (test == 2)
			feed_line(7, "+ECPI: 2,133,,,,,\"\",,\"\"\r\n");
		else if (test == 3)
			feed_line(7, "+ESIMS: 1\r\n");
		else if (test == 4)
			p->offer.expires = 1;
		else if (test == 5)
			feed_line(7, "+EAIC: 2,\"\",129,0,1235\r\n");
		else
			feed_line(7, "+EAIC: 2,\"\",129,0,not-a-number\r\n");
		assert((radio_dispatch(&s, &r, &out) == 0) == (test <= 1));
		assert(radio_dispatch(&s, &r, &out) < 0);
		done();
	}
}

static void sms_boundaries(void)
{
	struct bl_sms_submit parts[2];
	struct request r;
	char text[81];
	size_t count;

	initialize();
	r = req(OP_SMS_ON);
	r.slot = 0;
	assert(sms_dispatch(&s, &r, &out) == -EINVAL);
	assert(configure_delivery(&s, 0, false) == -EINVAL);
	r.slot = SLOTS + 1;
	assert(sms_dispatch(&s, &r, &out) == -EINVAL);
	assert(configure_delivery(&s, SLOTS + 1, true) == -EINVAL);
	done();
	memset(text, '^', sizeof(text));
	assert(!bl_sms_encode("123", 3, text, 80, 42, false, false, parts, 2, &count));
	assert(count == 1 && parts[0].alphabet == BL_SMS_GSM7);
	assert(!bl_sms_encode("123", 3, text, 81, 42, false, false, parts, 2, &count));
	assert(count == 2 && parts[0].alphabet == BL_SMS_GSM7 && parts[1].index == 2);
	assert(!bl_sms_encode("123", 3, "A^", 2, 42, false, false, parts, 2, &count));
	/* GSM 7-bit A, ESC, ^ packed at bit offsets 0/7/14. */
	assert(count == 1 && parts[0].hex_len >= 6 &&
	       !strcmp(parts[0].hex + parts[0].hex_len - 6, "C10D05"));
}

static void packet_identity(void)
{
	static const char prefix[] = "lk=verified lk_error=0 stage=ready state=4 ready=1 prepared=1 "
		"fs=1 power=1 power_error=0 grant=1 session=43 failed_at=none error=0 cleanup=0 ";
	const char *fixtures[] = {
		"dma_mode=strict dma_check=ok",
		"dma_mode=eea md_profile=eea155 eea_pack=1 dma_check=eea-visible",
		"dma_mode=eea md_profile=eea155 eea_pack=1 dma_check=ok",
		"dma_mode=strict dma_check=eea-visible",
		"dma_mode=eea md_profile=v151 eea_pack=1 dma_check=eea-visible",
		"dma_mode=eea md_profile=eea155 eea_pack=0 dma_check=eea-visible",
		"dma_mode=eea md_profile=eea155 eea_pack=1 dma_check=emi-swlock-shape",
		"dma_mode=ccif dma_check=ok",
		"dma_mode=strict dma_mode=eea md_profile=eea155 eea_pack=1 dma_check=ok",
		"dma_mode=strict dma_check=ok dma_check=unread",
		"dma_mode=strict dma_error=-95 dma_check=ok",
		"dma_mode=eea md_profile=eea155 dma_check=ok",
		"dma_check=ok",
	};
	for (size_t i = 0; i < sizeof(fixtures) / sizeof(*fixtures); i++) {
		unsigned long epoch = 0;
		char record[512];
		bool only = true;
		int n = snprintf(record, sizeof(record), "%slk_dpmaif=guarded ccif_probe=0 "
				 "%s dma_error=0 ccif_only=0\n", prefix, fixtures[i]);

		assert(n > 0 && (size_t)n < sizeof(record));
		assert((md_ready_identity(record, &epoch, &only) == 0) == (i < 3));
		assert(i < 3 ? epoch == 43 && !only : !epoch && only);
	}
}

int main(void)
{
	{
		struct request r;

		initialize();
		strcpy(s.slots[0].ussd.text, "PRIVATE_TOKEN");
		r = req(OP_CELL_REPORT);
		r.slot = 0;
		assert(!radio_dispatch(&s, &r, &out));
		assert(!strstr(out.text, "PRIVATE_TOKEN"));
		assert(strstr(out.text, "cell_ims=1 slot=1") && strstr(out.text, "cell_sms=2 slot=2"));
		assert(strstr(out.text, "voice=closed") && strstr(out.text,"cell_data=ccif-only"));
		done();
	}
	packet_identity();
	sms_boundaries();
	supplementary();
	ussd_framing();
	ims_events();
	ims_calls();
	incoming_indication();
	extra_calls();
	parse_eea();
	primary_protocol();
	signals();
	radio_events();
	event_cache();
	reports();
	preferred();
	operator_selection();
	negative_ack();
	operator_survey();
	puts("BL8000 EEA radio fixtures passed (in-memory, no modem)");
	return 0;
}
