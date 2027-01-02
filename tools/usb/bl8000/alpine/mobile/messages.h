/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_MESSAGES_H
#define BL8000_MESSAGES_H
#include "session.h"

unsigned int sms_length(const char *text, int kind);
void sms_receive(struct session *s, unsigned int slot, const struct line *line,
		 const char *hex, size_t n);
void sms_stored_hint(struct session *s, unsigned int slot);
void sms_invalidate(struct session *s, unsigned int slot);
void sms_pump(struct session *s);
void sms_finish(struct session *s);
bool sms_busy(struct session *s);
int sms_cached(const struct session *s, unsigned int slot, struct response *out);
int sms_dispatch(struct session *s, const struct request *r, struct response *out);
int sms_command(int argc, char **argv);
#endif
