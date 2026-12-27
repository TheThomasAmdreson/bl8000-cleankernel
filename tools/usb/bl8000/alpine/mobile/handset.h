/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_HANDSET_H
#define BL8000_HANDSET_H
#include "session.h"

/* All calls belong to the single serialized radio daemon. speech_pump
 * is also called from inside an AT request and never starts one. */
int speech_dispatch(struct session *s, const struct request *req, struct response *reply);
int speech_fd(const struct session *s);
int speech_wait(const struct session *s, int maximum);
void speech_pump(struct session *s);
void speech_verify(struct session *s);
bool speech_busy(const struct session *s);
int speech_quiet(struct session *s);
int speech_finish(struct session *s);
int active_voice_call(struct session *s, unsigned int slot, unsigned int index);
#endif
