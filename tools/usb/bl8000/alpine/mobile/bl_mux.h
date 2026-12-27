/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_NATIVE_MUX_H
#define BL8000_NATIVE_MUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define BL_MUX_DLCIS 64
#define BL_MUX_N1 512
#define BL_MUX_INIT { .fd = -1 }

enum bl_mux_channel_state {
	BL_MUX_CLOSED,
	BL_MUX_OPENING,
	BL_MUX_OPEN,
	BL_MUX_CLOSING,
	BL_MUX_REFUSED,
};

typedef void (*bl_mux_rx_fn)(void *opaque, int dlci,
			     const unsigned char *buf, size_t len);

/*
 * Caller-owned, one instance per daemon. Initialise with BL_MUX_INIT or
 * zeroes after daemonisation. No threads, inherited file descriptors,
 * raw command socket or implicit reconnects. All calls use one event loop.
 * The callback must copy what it needs and defer all API calls until return.
 * Its data is a stream fragment, never necessarily a whole response.
 */
struct bl_mux {
	int fd;
	int error;		/* sticky transport error, cleared by fresh start */
	pid_t owner;
	enum bl_mux_channel_state state[BL_MUX_DLCIS];
	bool paused[BL_MUX_DLCIS];
	bool flow_off;
	uint16_t n1[BL_MUX_DLCIS];
	uint64_t rx_frames, tx_frames, duplicate_ack, refused, bad_frames;
	uint64_t remote_closes;

	/* Private to bl_mux.c. Do not read or write fd outside this API. */
	bl_mux_rx_fn receive;
	void *opaque;
	bool busy, online, stopping, synced, cld_ack, touched;
	int64_t partial_deadline;
	unsigned char input[4096];
	size_t pos, end;
	unsigned char frame[BL_MUX_N1 + 6];
	size_t used, need;
};

/* start opens only the control DLCI. A refused data DLCI is not retried. */
int bl_mux_start(struct bl_mux *m, bl_mux_rx_fn rx, void *arg);
int bl_mux_open(struct bl_mux *m, int dlci);
/* Nonnegative timeout in milliseconds, 0 for a single nonblocking pump.
 * Returns a frame count (including control frames), zero or -errno.
 */
int bl_mux_read(struct bl_mux *m, int timeout_ms);
/* One complete UIH payload. -EAGAIN means no data bytes were sent, pump
 * input and re-evaluate the request. A different I/O error may be ambiguous.
 * Never infer a modem response or retransmit a request on transport error.
 */
int bl_mux_write(struct bl_mux *m, int dlci, const void *data, size_t len);
void bl_mux_stop(struct bl_mux *m);

#endif
