#ifndef GD_EXT4_H
#define GD_EXT4_H
#include <stddef.h>
#include <stdint.h>

struct ext4_progress {
	volatile uint64_t bytes;  /* file data written */
	volatile uint64_t files;  /* regular files written */
	volatile int cancel;      /* set to stop */
};

/* Extracts the ext4 filesystem at byte OFFSET of IMAGE into the directory DEST. 0, or -1 with
 * ERR set. */
int ext4_extract(const char *image, uint64_t offset, const char *dest, struct ext4_progress *progress, char *err, size_t errlen);

/* The same for an EROFS filesystem (erofs.c); ext4_extract hands EROFS images to it. */
int erofs_extract(const char *image, uint64_t offset, const char *dest, struct ext4_progress *progress, char *err, size_t errlen);
#endif
