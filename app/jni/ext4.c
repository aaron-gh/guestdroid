/*
 * Read-only ext4 image extraction into a directory (no mount needed).
 *
 * Supports what Android system images use: extents (and old block maps), linear and hashed
 * directories (read as linear blocks), inline data, fast and slow symlinks, 32- and 64-bit group
 * descriptors. Hard links are written as copies (apps cannot create hard links). File owners
 * go to the "user.gd.owner" xattr ("uid:gid"), which GuestDroid's proot reports to the guest;
 * the SELinux label goes to "user.gd.selinux". Holes stay holes.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/xattr.h>

#include "ext4.h"

#define EXT4_EXTENTS_FL 0x80000
#define EXT4_INLINE_DATA_FL 0x10000000
#define INCOMPAT_64BIT 0x80

struct fs {
	int fd;
	uint64_t base; /* byte offset of the filesystem in the image file */
	uint32_t block_size;
	uint32_t inodes_per_group;
	uint32_t inode_size;
	uint32_t desc_size;
	uint64_t groups;
	uint64_t gdt_block;
	uint8_t *gdt;
	struct ext4_progress *progress;
	char err[256];
};

struct inode {
	uint16_t mode;
	uint32_t uid, gid;
	uint64_t size;
	uint32_t flags;
	uint8_t block[60];
	uint64_t file_acl;
	uint8_t raw[1024];
	uint32_t raw_size;
};

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int pread_full(int fd, void *buf, size_t n, uint64_t off) {
	uint8_t *b = buf;
	while (n) {
		ssize_t r = pread(fd, b, n, (off_t)off);
		if (r <= 0) return -1;
		b += r;
		n -= (size_t)r;
		off += (uint64_t)r;
	}
	return 0;
}

static int read_block(struct fs *fs, uint64_t block, void *buf) {
	return pread_full(fs->fd, buf, fs->block_size, fs->base + block * fs->block_size);
}

static int read_inode(struct fs *fs, uint32_t ino, struct inode *in) {
	uint64_t group = (ino - 1) / fs->inodes_per_group;
	uint64_t index = (ino - 1) % fs->inodes_per_group;
	if (group >= fs->groups) return -1;
	const uint8_t *d = fs->gdt + group * fs->desc_size;
	uint64_t table = le32(d + 8);
	if (fs->desc_size >= 64) table |= (uint64_t)le32(d + 0x28) << 32;
	uint32_t sz = fs->inode_size < sizeof in->raw ? fs->inode_size : (uint32_t)sizeof in->raw;
	if (pread_full(fs->fd, in->raw, sz, fs->base + table * fs->block_size + index * fs->inode_size) < 0) return -1;
	in->raw_size = sz;
	const uint8_t *r = in->raw;
	in->mode = le16(r);
	in->uid = le16(r + 2) | (uint32_t)le16(r + 0x78) << 16;
	in->gid = le16(r + 0x18) | (uint32_t)le16(r + 0x7a) << 16;
	in->size = le32(r + 4) | (uint64_t)le32(r + 0x6c) << 32;
	in->flags = le32(r + 0x20);
	memcpy(in->block, r + 0x28, 60);
	in->file_acl = le32(r + 0x68) | (uint64_t)le16(r + 0x76) << 32;
	return 0;
}

/* Calls fn for each mapped extent: logical block, physical block, count. */
typedef int (*extent_fn)(struct fs *fs, void *ctx, uint64_t lblk, uint64_t pblk, uint32_t count);

static int walk_extent_node(struct fs *fs, const uint8_t *node, int depth_limit, extent_fn fn, void *ctx) {
	if (le16(node) != 0xF30A) return -1;
	uint16_t entries = le16(node + 2);
	uint16_t depth = le16(node + 6);
	if (depth_limit < 0) return -1;
	for (uint16_t i = 0; i < entries; i++) {
		const uint8_t *e = node + 12 + 12 * i;
		if (depth == 0) {
			uint32_t lblk = le32(e);
			uint16_t len = le16(e + 4);
			if (len > 32768) len -= 32768; /* uninitialized extent: reads as zeros */
			else {
				uint64_t pblk = (uint64_t)le16(e + 6) << 32 | le32(e + 8);
				if (fn(fs, ctx, lblk, pblk, len) < 0) return -1;
			}
		} else {
			uint64_t child = (uint64_t)le16(e + 8) << 32 | le32(e + 4);
			uint8_t *buf = malloc(fs->block_size);
			if (!buf || read_block(fs, child, buf) < 0) { free(buf); return -1; }
			int r = walk_extent_node(fs, buf, depth_limit - 1, fn, ctx);
			free(buf);
			if (r < 0) return -1;
		}
	}
	return 0;
}

static int walk_blockmap(struct fs *fs, uint64_t block, int level, uint64_t *lblk, uint64_t nblocks, extent_fn fn, void *ctx) {
	uint32_t per = fs->block_size / 4;
	if (block == 0) { /* hole */
		uint64_t span = 1;
		for (int i = 0; i < level; i++) span *= per;
		*lblk += span;
		return 0;
	}
	if (level == 0) {
		int r = fn(fs, ctx, *lblk, block, 1);
		(*lblk)++;
		return r;
	}
	uint8_t *buf = malloc(fs->block_size);
	if (!buf || read_block(fs, block, buf) < 0) { free(buf); return -1; }
	for (uint32_t i = 0; i < per && *lblk < nblocks; i++)
		if (walk_blockmap(fs, le32(buf + 4 * i), level - 1, lblk, nblocks, fn, ctx) < 0) { free(buf); return -1; }
	free(buf);
	return 0;
}

static int walk_blocks(struct fs *fs, const struct inode *in, extent_fn fn, void *ctx) {
	if (in->flags & EXT4_EXTENTS_FL) return walk_extent_node(fs, in->block, 5, fn, ctx);
	uint64_t nblocks = (in->size + fs->block_size - 1) / fs->block_size;
	uint64_t lblk = 0;
	for (int i = 0; i < 12 && lblk < nblocks; i++)
		if (walk_blockmap(fs, le32(in->block + 4 * i), 0, &lblk, nblocks, fn, ctx) < 0) return -1;
	for (int level = 1; level <= 3 && lblk < nblocks; level++)
		if (walk_blockmap(fs, le32(in->block + 4 * (11 + level)), level, &lblk, nblocks, fn, ctx) < 0) return -1;
	return 0;
}

/* Inline data: up to 60 bytes in i_block, the rest in the "system.data" in-inode xattr. */
static size_t inline_data(const struct inode *in, uint8_t *out, size_t cap) {
	size_t n = in->size < 60 ? (size_t)in->size : 60;
	if (n > cap) n = cap;
	memcpy(out, in->block, n);
	if (in->size <= 60 || in->raw_size <= 160) return n;
	uint16_t extra = le16(in->raw + 0x80);
	size_t off = 128 + extra;
	if (off + 4 > in->raw_size || le32(in->raw + off) != 0xEA020000) return n;
	const uint8_t *base = in->raw + off + 4;
	const uint8_t *e = base;
	while (e + 16 <= in->raw + in->raw_size && le32(e) != 0) {
		uint8_t name_len = e[0], index = e[1];
		uint16_t value_off = le16(e + 2);
		uint32_t value_size = le32(e + 8);
		if (index == 7 && name_len == 4 && !memcmp(e + 16, "data", 4)) {
			size_t take = value_size;
			if (n + take > cap) take = cap - n;
			if (base + value_off + take <= in->raw + in->raw_size) memcpy(out + n, base + value_off, take);
			return n + take;
		}
		e += (16 + name_len + 3) & ~3u;
	}
	return n;
}

/* SELinux label from the in-inode xattrs (index 6 "security.", name "selinux"). */
static int selinux_label(const struct inode *in, char *out, size_t cap) {
	if (in->raw_size <= 160) return -1;
	uint16_t extra = le16(in->raw + 0x80);
	size_t off = 128 + extra;
	if (off + 4 > in->raw_size || le32(in->raw + off) != 0xEA020000) return -1;
	const uint8_t *base = in->raw + off + 4;
	const uint8_t *e = base;
	while (e + 16 <= in->raw + in->raw_size && le32(e) != 0) {
		uint8_t name_len = e[0], index = e[1];
		uint16_t value_off = le16(e + 2);
		uint32_t value_size = le32(e + 8);
		if (index == 6 && name_len == 7 && !memcmp(e + 16, "selinux", 7) && value_size < cap &&
		    base + value_off + value_size <= in->raw + in->raw_size) {
			memcpy(out, base + value_off, value_size);
			out[value_size] = 0;
			return 0;
		}
		e += (16 + name_len + 3) & ~3u;
	}
	return -1;
}

struct copy_ctx { int out; uint64_t size; uint8_t *buf; };

static int copy_extent(struct fs *fs, void *vctx, uint64_t lblk, uint64_t pblk, uint32_t count) {
	struct copy_ctx *c = vctx;
	for (uint32_t i = 0; i < count; i++) {
		uint64_t off = (lblk + i) * fs->block_size;
		if (off >= c->size) break;
		size_t n = fs->block_size;
		if (off + n > c->size) n = (size_t)(c->size - off);
		if (read_block(fs, pblk + i, c->buf) < 0) return -1;
		if (pwrite(c->out, c->buf, n, (off_t)off) != (ssize_t)n) return -1;
		if (fs->progress) fs->progress->bytes += n;
	}
	return 0;
}

static void set_meta(const char *path, const struct inode *in, int is_link) {
	char v[32];
	snprintf(v, sizeof v, "%u:%u", in->uid, in->gid);
	if (!is_link) {
		setxattr(path, "user.gd.owner", v, strlen(v), 0);
		char label[256];
		if (selinux_label(in, label, sizeof label) == 0) setxattr(path, "user.gd.selinux", label, strlen(label), 0);
		/* The owner (the app's uid, which every guest process runs as) keeps read and write, and
		 * search on directories: guest root writes where Android's root could. */
		chmod(path, (in->mode & 07777) | ((in->mode & 0xF000) == 0x4000 ? 0700 : 0600));
	}
}

static int extract_file(struct fs *fs, const struct inode *in, const char *path) {
	int out = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (out < 0) return -1;
	int r = 0;
	if (in->flags & EXT4_INLINE_DATA_FL) {
		uint8_t buf[1024];
		size_t n = inline_data(in, buf, sizeof buf);
		if (write(out, buf, n) != (ssize_t)n) r = -1;
	} else {
		struct copy_ctx c = { out, in->size, malloc(fs->block_size) };
		r = c.buf ? walk_blocks(fs, in, copy_extent, &c) : -1;
		free(c.buf);
	}
	if (r == 0 && ftruncate(out, (off_t)in->size) < 0) r = -1;
	close(out);
	set_meta(path, in, 0);
	return r;
}

static int extract_symlink(struct fs *fs, const struct inode *in, const char *path) {
	char target[4096];
	if (in->size >= sizeof target) return -1;
	if (in->flags & EXT4_INLINE_DATA_FL) {
		inline_data(in, (uint8_t *)target, sizeof target - 1);
	} else if (in->size < 60 && !(in->flags & EXT4_EXTENTS_FL)) {
		memcpy(target, in->block, (size_t)in->size);
	} else {
		/* Slow symlink: the target is in the first data block. */
		uint8_t *buf = malloc(fs->block_size);
		struct { uint64_t pblk; int found; } f = { 0, 0 };
		if (!buf) return -1;
		if (in->flags & EXT4_EXTENTS_FL) {
			const uint8_t *e = in->block + 12;
			if (le16(in->block) == 0xF30A && le16(in->block + 2) > 0 && le16(in->block + 6) == 0) {
				f.pblk = (uint64_t)le16(e + 6) << 32 | le32(e + 8);
				f.found = 1;
			}
		} else {
			f.pblk = le32(in->block);
			f.found = f.pblk != 0;
		}
		if (!f.found || read_block(fs, f.pblk, buf) < 0) { free(buf); return -1; }
		memcpy(target, buf, (size_t)in->size);
		free(buf);
	}
	target[in->size] = 0;
	unlink(path);
	return symlink(target, path);
}

struct dir_entry { uint32_t ino; uint8_t type; char name[256]; };

struct dir_ctx { struct dir_entry *ents; size_t n, cap; uint8_t *buf; };

static void dir_parse(struct dir_ctx *d, const uint8_t *b, size_t len) {
	size_t off = 0;
	while (off + 8 <= len) {
		uint32_t ino = le32(b + off);
		uint16_t rec = le16(b + off + 4);
		uint8_t name_len = b[off + 6];
		uint8_t type = b[off + 7];
		if (rec < 8 || off + rec > len) break;
		if (ino && name_len && off + 8 + name_len <= len && type != 0xDE /* checksum tail */) {
			if (d->n == d->cap) {
				d->cap = d->cap ? d->cap * 2 : 64;
				d->ents = realloc(d->ents, d->cap * sizeof *d->ents);
			}
			struct dir_entry *e = &d->ents[d->n++];
			e->ino = ino;
			e->type = type;
			memcpy(e->name, b + off + 8, name_len);
			e->name[name_len] = 0;
		}
		off += rec;
	}
}

static int dir_extent(struct fs *fs, void *vctx, uint64_t lblk, uint64_t pblk, uint32_t count) {
	struct dir_ctx *d = vctx;
	for (uint32_t i = 0; i < count; i++) {
		if (read_block(fs, pblk + i, d->buf) < 0) return -1;
		dir_parse(d, d->buf, fs->block_size);
	}
	return 0;
}

/* Hard links: the first path of each multiply-linked inode, to copy from. */
struct seen { uint32_t ino; char *path; };
static struct seen *seens;
static size_t nseen, capseen;

static const char *seen_path(uint32_t ino) {
	for (size_t i = 0; i < nseen; i++) if (seens[i].ino == ino) return seens[i].path;
	return NULL;
}

static void remember(uint32_t ino, const char *path) {
	if (nseen == capseen) {
		capseen = capseen ? capseen * 2 : 256;
		seens = realloc(seens, capseen * sizeof *seens);
	}
	seens[nseen].ino = ino;
	seens[nseen].path = strdup(path);
	nseen++;
}

static int copy_path(const char *from, const char *to) {
	int in = open(from, O_RDONLY | O_CLOEXEC), out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	int r = (in >= 0 && out >= 0) ? 0 : -1;
	char buf[65536];
	ssize_t n;
	while (r == 0 && (n = read(in, buf, sizeof buf)) > 0)
		if (write(out, buf, (size_t)n) != n) r = -1;
	if (in >= 0) close(in);
	if (out >= 0) close(out);
	return r;
}

static int extract_dir(struct fs *fs, uint32_t ino, const char *path, int depth) {
	if (depth > 64) return -1;
	struct inode in;
	if (read_inode(fs, ino, &in) < 0) return -1;
	mkdir(path, 0700);
	struct dir_ctx d = { 0 };
	if (in.flags & EXT4_INLINE_DATA_FL) {
		uint8_t buf[1024];
		size_t n = inline_data(&in, buf, sizeof buf);
		/* Inline directories start with the parent inode (4 bytes), then entries. */
		if (n > 4) dir_parse(&d, buf + 4, n - 4);
	} else {
		d.buf = malloc(fs->block_size);
		if (!d.buf || walk_blocks(fs, &in, dir_extent, &d) < 0) {
			snprintf(fs->err, sizeof fs->err, "directory %s unreadable", path);
			free(d.buf);
			free(d.ents);
			return -1;
		}
		free(d.buf);
	}
	int r = 0;
	for (size_t i = 0; i < d.n && r == 0; i++) {
		struct dir_entry *e = &d.ents[i];
		if (!strcmp(e->name, ".") || !strcmp(e->name, "..") || !strcmp(e->name, "lost+found")) continue;
		size_t pl = strlen(path) + strlen(e->name) + 2;
		char *child = malloc(pl);
		snprintf(child, pl, "%s/%s", path, e->name);
		struct inode cin;
		if (read_inode(fs, e->ino, &cin) < 0) { free(child); r = -1; break; }
		uint16_t links = le16(cin.raw + 0x1a);
		switch (cin.mode & 0xF000) {
		case 0x4000: r = extract_dir(fs, e->ino, child, depth + 1); break;
		case 0x8000: {
			const char *first = links > 1 ? seen_path(e->ino) : NULL;
			if (first) {
				r = copy_path(first, child);
				set_meta(child, &cin, 0);
			} else {
				r = extract_file(fs, &cin, child);
				if (links > 1) remember(e->ino, child);
			}
			if (fs->progress) fs->progress->files++;
			break;
		}
		case 0xA000: r = extract_symlink(fs, &cin, child); break;
		default: break; /* devices, FIFOs and sockets are not needed from system images */
		}
		if (r < 0 && !fs->err[0]) snprintf(fs->err, sizeof fs->err, "%s: %s", child, strerror(errno));
		free(child);
		if (fs->progress && fs->progress->cancel) { r = -1; snprintf(fs->err, sizeof fs->err, "cancelled"); }
	}
	free(d.ents);
	set_meta(path, &in, 0);
	return r;
}

int ext4_extract(const char *image, uint64_t offset, const char *dest, struct ext4_progress *progress,
                 char *err, size_t errlen) {
	struct fs fs = { .progress = progress, .base = offset };
	fs.fd = open(image, O_RDONLY | O_CLOEXEC);
	if (fs.fd < 0) { snprintf(err, errlen, "%s: %s", image, strerror(errno)); return -1; }
	int result = -1;
	uint8_t sb[1024];
	if (pread_full(fs.fd, sb, sizeof sb, offset + 1024) < 0) {
		snprintf(err, errlen, "cannot read the image");
		goto out;
	}
	if (le16(sb + 0x38) != 0xEF53) {
		if (le32(sb) == 0xE0F5E1E2) { /* EROFS (newer Google images) */
			close(fs.fd);
			return erofs_extract(image, offset, dest, progress, err, errlen);
		}
		snprintf(err, errlen, "not an ext4 or EROFS image");
		goto out;
	}
	fs.block_size = 1024u << le32(sb + 0x18);
	uint64_t blocks = le32(sb + 4);
	uint32_t blocks_per_group = le32(sb + 0x20);
	fs.inodes_per_group = le32(sb + 0x28);
	uint32_t rev = le32(sb + 0x4c);
	fs.inode_size = rev >= 1 ? le16(sb + 0x58) : 128;
	uint32_t incompat = le32(sb + 0x60);
	if (incompat & INCOMPAT_64BIT) blocks |= (uint64_t)le32(sb + 0x150) << 32;
	fs.desc_size = (incompat & INCOMPAT_64BIT) ? le16(sb + 0xfe) : 32;
	if (fs.desc_size < 32) fs.desc_size = 32;
	uint32_t first_data_block = le32(sb + 0x14);
	fs.groups = (blocks - first_data_block + blocks_per_group - 1) / blocks_per_group;
	fs.gdt_block = first_data_block + 1;
	fs.gdt = malloc(fs.groups * fs.desc_size);
	if (!fs.gdt || pread_full(fs.fd, fs.gdt, fs.groups * fs.desc_size, offset + fs.gdt_block * fs.block_size) < 0) {
		snprintf(err, errlen, "cannot read group descriptors");
		goto out;
	}
	mkdir(dest, 0700);
	result = extract_dir(&fs, 2, dest, 0);
	if (result < 0) snprintf(err, errlen, "%s", fs.err[0] ? fs.err : "extraction failed");
out:
	for (size_t i = 0; i < nseen; i++) free(seens[i].path);
	free(seens);
	seens = NULL;
	nseen = capseen = 0;
	free(fs.gdt);
	close(fs.fd);
	return result;
}
