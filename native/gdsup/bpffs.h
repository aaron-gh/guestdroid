/* Stand-in /sys/fs/bpf (bpffs.c). */
#ifndef GD_BPFFS_H
#define GD_BPFFS_H
#include <stdint.h>

struct bpf_pin {
	char path[160]; /* guest path, /sys/fs/bpf/... */
	int is_prog;
	uint32_t type, key_size, value_size, max_entries, flags;
};

/* Creates the pins of the guest root's BPF objects below host (a directory gd-run.sh binds at
 * /sys/fs/bpf); kver is the kernel version as KVER(major, minor, sub). Returns the pin count. */
int bpffs_build(const char *root, const char *host, uint32_t kver, struct bpf_pin **out);

#endif
