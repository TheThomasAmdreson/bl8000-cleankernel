/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_CCCI_FS_H
#define BL8000_CCCI_FS_H

#include <stdint.h>
#include <sys/types.h>
#include "../../../../../include/uapi/linux/bl8000-nvdata.h"

#define BL_FS_INIT { .fd = -1 }

struct bl_fs_private;

/* One process and one event loop. Initialise with BL_FS_INIT or zero.
 * No caller-provided request buffer and no external file service.
 */
struct bl_fs {
	int fd, error, last_result;
	pid_t owner;
	uint64_t packets, requests, responses, denied, missing, unsupported;
	/* Once per decoded operation, including refusals. No names or bytes. */
	uint64_t nv_write_ops, protect_ops, protect_write_ops;
	uint32_t first_failed_op;
	int first_failed_result;
	unsigned int nv_indexed, nv_fetched;
	/* Immutable failure labels survive the release of private_data. */
	struct bl_nv_status nv;
	struct bl_fs_private *private_data;
};

/* Snapshot a local, private source tree below /run and claim ccci_fs.
 * Never starts the modem or mounts a filesystem.
 */
int bl_fs_start(struct bl_fs *s, const char *root);
/* Explicit alternative. Metadata only until the real MD requests a file. */
int bl_fs_start_nvdata(struct bl_fs *s);
/* One packet per call. Returns 1 for a complete request and response,
 * 0 for a timeout or an intermediate fragment, -errno for transport
 * failures. A negative modem operation result is sent on the wire.
 */
int bl_fs_read(struct bl_fs *s, int timeout_ms);
void bl_fs_stop(struct bl_fs *s);

#endif
