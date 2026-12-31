/* Host buffer protocol: the guest's allocator service (allocator.c) asks the host app (libgdhost)
 * for graphics buffers over the Unix socket bound in the guest as /dev/gdgralloc. The host
 * allocates them as AHardwareBuffers with the phone's own allocator, so the phone's GPU driver
 * in the guest can use them, and sends their native handles back.
 *
 * Request: struct gd_hostbuf_req. Reply, for each buffer (one for GD_HOSTBUF_SUPPORTED):
 * struct gd_hostbuf_reply, then num_ints ints; the num_fds descriptors come with the reply
 * header as SCM_RIGHTS.
 *
 * GD_HOSTBUF_PRESENT (hwcomposer.gd): the request carries a client target the host allocated,
 * its num_fds descriptors as SCM_RIGHTS and then its num_ints ints; the host shows it and replies
 * once the buffer shown before is released, with that release fence (num_fds 0 or 1) or status
 * -ENOENT when it cannot show the buffer (the guest then copies frames into the framebuffer). */
#ifndef GD_HOSTBUF_H
#define GD_HOSTBUF_H

#include <stdint.h>

#define GD_HOSTBUF_MAGIC 0x31424447 /* "GDB1" */
#define GD_HOSTBUF_MAX_FDS 4
#define GD_HOSTBUF_MAX_INTS 64

enum { GD_HOSTBUF_ALLOCATE = 1, GD_HOSTBUF_SUPPORTED = 2, GD_HOSTBUF_PRESENT = 3 };

struct gd_hostbuf_req {
	uint32_t magic, op;
	uint32_t width, height, layers, format;
	uint64_t usage;
	uint32_t count; /* GD_HOSTBUF_ALLOCATE: buffers of this description */
	uint32_t num_fds, num_ints; /* GD_HOSTBUF_PRESENT: the buffer's handle */
	uint32_t reserved;
};

struct gd_hostbuf_reply {
	int32_t status;   /* 0, or a negative errno; GD_HOSTBUF_SUPPORTED: 1 supported, 0 not */
	uint32_t stride;  /* pixels */
	uint32_t num_fds, num_ints;
};

#endif
