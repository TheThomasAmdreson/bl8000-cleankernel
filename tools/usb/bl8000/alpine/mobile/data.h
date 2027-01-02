/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_MOBILE_DATA_H
#define BL8000_MOBILE_DATA_H
#include "session.h"

struct mobile_data;
bool data_event(struct session *s, int dlci, unsigned int slot,
		const char *text, size_t n);
void data_service(struct session *s);
bool data_busy(struct session *s);
bool data_can_write(struct session *s, unsigned int slot, int role);
int data_finish(struct session *s);
int data_cached(struct session *s, struct response *out);
int data_dispatch(struct session *s, const struct request *r, struct response *out);
int data_command(int argc, char **argv);

/* Fixed service DLCIs 44/45 are outside the DSDS c_id groups. */
#define BL_RADIO_NETAGENT (-2)
#endif
