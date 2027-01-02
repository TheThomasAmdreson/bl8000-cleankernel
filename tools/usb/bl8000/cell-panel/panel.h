/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_PANEL_H
#define BL8000_PANEL_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#define CANVAS_W 540
#define CANVAS_H 1230
#define MAX_TOUCH 64
#define ACM_INPUT 0x80u
#define ENTRY_CAP 512
#define MAX_RESPONSE 16384
#define MAX_MSG 48
#define MODE_STEP 7
#define MAIL_STEP 5
#define READ_STEP 17
#define MAX_LINES 160
#define CONFIRM_MS 1000
#define VIEW_MS 20000
#define IDLE_MS 120000
#define SESSION_MS 600000

enum page { MOBILE, CALLS, SMS, DATA };
enum prompt { NO_PROMPT, DESTINATION, MESSAGE, SEND_WORD, APN, PLMN, TONE_DIGIT };
struct input {
	enum prompt prompt;
	unsigned parts, layout, offset;
	bool caps, submit, cancel;
	char text[ENTRY_CAP], to[17], body[ENTRY_CAP];
};
enum operation {
	NONE, CLOSE, REFRESH, TAB, SELECT_SIM, DIGIT, ERASE, REVEAL,
	PAGE_BACK, PAGE_NEXT, OPEN_SMS, SMS_BACK, FAMILY, CANCEL, EXECUTE,
	KEY, LANG, CAPS, BACKSPACE, REVEAL_TEXT, ACCEPT_TEXT, CANCEL_TEXT, TECH,
	/* Only the entries below can invoke /sbin/phone. */
	STATUS, PROBE, NETWORK, MODES, SET_MODE, AUTO, MANUAL, ENABLE, BOTH, OFF,
	CALL_LIST, DIAL, ANSWER, REJECT, HANGUP, TONE, WATCH, ADMIT, DECLINE, AUDIO, PREPARE, TALK,
	MUTE, UNMUTE, QUIET, SMS_STATUS, SMS_ENABLE, SMS_DISABLE, SMS_LIST,
	SMS_READ, SMS_SEND, DATA_STATUS, ALLOW, UP, DOWN, DISALLOW, OP_COUNT
};

enum tone { NORMAL, POSITIVE, NOTICE, NEGATIVE };
struct action { enum operation op; unsigned arg; };
struct button { int x, y, w, h; struct action action; };
struct channel {
	char card[24], packet[24], voice[24];
	int cs, ps, eps, nr, ims, act, cfun, rat, nr_capable;
	int lte_dbm, nr_dbm; /* 0 unless the selected query returned a measurement. */
	unsigned generation, rings, events, ticket;
	bool watching;
};
struct modem {
	bool known, ready, ccif_only, eea;
	unsigned long session;
	int error, cleanup, hs1, hs2, missing, dma_error;
	char stage[32], failed[40], dma[40];
};
struct radio {
	bool known, ccif_only;
	ino_t socket_id;
	unsigned long session;
	unsigned primary;
	struct channel line[2];
};
struct call {
	unsigned id;
	bool known, single, voice, ims, incoming, active;
	char state[18];
	unsigned count;
};
struct audio {
	bool known, talking, muted, ready, uncertain;
	unsigned slot;
	char state[24];
	int error;
};
struct letter { unsigned id; bool incoming, ready; char state[20]; };
struct mailbox {
	bool known, enabled, sending, receiving, failed, list_valid;
	struct letter list[MAX_MSG];
	unsigned count;
};
struct internet {
	bool known, used, active, uncertain, v4, v6, dns;
	unsigned slot;
	int error, cleanup;
};
struct mode { unsigned id, rat, pref; };
struct model {
	struct input input;
	struct modem md;
	struct radio radio;
	struct call call;
	struct audio audio;
	struct mailbox mail;
	struct internet net;
	struct mode modes[34];
	unsigned mode_count, family, slot, tech;
	enum page page;
	bool show_modes, reading, reveal, quit, dirty;
	int offset;
	char digits[17], lines[MAX_LINES][160];
	unsigned line_count;
	char note[155];
	enum tone tone;
	int64_t reveal_until, hide_until, last_touch, started, next_status;
	struct action confirm;
	int64_t expires, pressed_at, repeat_block;
	int pressed;
	struct button buttons[MAX_TOUCH];
	unsigned nbuttons;
	struct action pending;
	/* These values bind a confirmation to the screen that was reviewed. */
	struct radio anchor;
	bool requested, precheck, explicit_status;
};

struct child {
	pid_t pid;
	ino_t socket_id;
	int fd, tty;
	enum prompt expected;
	char prompt_text[192];
	bool interactive;
	int64_t deadline;
	size_t n;
	char reply[MAX_RESPONSE + 1];
};

typedef struct _cairo cairo_t;
void erase(void *p, size_t size);
void model_begin(struct model *, int64_t now);
void forget_private(struct model *);
void note(struct model *, enum tone, const char *, ...) __attribute__((format(printf,3,4)));
void read_modem(struct model *);
bool available(const struct model *);
bool sim_ready(const struct model *);
bool parse_modem(struct modem *, const char *);
bool status_parse(struct radio *, const char *);
bool decipher(struct model *, struct action, const char *, int64_t);
void render(cairo_t *, struct model *, int, int, int64_t);
int hit(const struct model *, int, int);
void choose(struct model *, struct action, int64_t now);
void service(struct model *, struct child *, int64_t now);
int feed_terminal(struct model *, struct child *);
void close_private(struct child *);
int private_tty(struct child *, enum operation);
void drop_client(struct child *);
int command_start(struct model *, struct child *, struct action, int64_t now);
int command_read(struct child *, int64_t now);
const char *action_name(enum operation);
const char *family_name(unsigned);
const char *card_title(const struct channel *);
const char *reg_title(int);
const char *call_title(const char *);
bool operation_changes(enum operation);
bool requires_acm(struct action);
const char *tech_name(unsigned);
const char *row_keys(const struct input *, unsigned);
unsigned unit_size(unsigned char);
unsigned unit_count(const char *);
bool input_ready(const struct input *);
bool permitted(const struct model *, struct action);
int64_t clock_ms(void);
int init_terminal(void);
void restore_terminal(void);
void finish_terminal(void);

#endif
