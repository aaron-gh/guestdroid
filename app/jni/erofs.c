/*
 * Read-only EROFS image extraction into a directory (no mount needed), as ext4.c does for ext4:
 * the newer Google system images (Android 17 with Google APIs or Play) use EROFS.
 *
 * Supports flat (plain and inline-tail) and chunk-based files, and LZ4-compressed files with full
 * or compact indexes, big physical clusters and plain (shifted or interlaced) clusters.
 * Tail-packed and fragment data (ztailpacking, fragments) and other algorithms are reported as
 * unsupported. Owners and SELinux labels go to user.gd.owner and user.gd.selinux; hard links are
 * written as copies.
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

#define EROFS_MAGIC 0xE0F5E1E2u
#define INCOMPAT_ZERO_PADDING 0x1
#define INCOMPAT_ZTAILPACKING 0x10
#define INCOMPAT_FRAGMENTS 0x20
#define NULL_ADDR 0xffffffffu

enum { FLAT_PLAIN = 0, COMPRESSED_FULL = 1, FLAT_INLINE = 2, COMPRESSED_COMPACT = 3, CHUNK_BASED = 4 };
enum { LC_PLAIN = 0, LC_HEAD1 = 1, LC_NONHEAD = 2, LC_HEAD2 = 3 };
#define ADVISE_COMPACTED_2B 0x1
#define ADVISE_BIG_PCLUSTER_1 0x2
#define ADVISE_BIG_PCLUSTER_2 0x4
#define ADVISE_INLINE_PCLUSTER 0x8
#define ADVISE_INTERLACED 0x10
#define ADVISE_FRAGMENT 0x20
#define LI_D0_CBLKCNT (1u << 11)

struct efs {
	int fd;
	uint64_t base;
	unsigned blkbits;
	uint32_t blksz;
	uint64_t meta, xattr; /* byte offsets of the metadata and shared xattr areas */
	uint32_t incompat;
	struct ext4_progress *progress;
	char err[256];
};

struct einode {
	uint64_t nid, pos; /* pos: byte offset of the inode in the image file */
	unsigned isize, xsize, layout;
	uint16_t mode, xcount;
	uint32_t uid, gid, nlink, iu;
	uint64_t size;
};

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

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

static int read_inode(struct efs *fs, uint64_t nid, struct einode *in) {
	uint8_t r[64];
	memset(in, 0, sizeof *in);
	in->nid = nid;
	in->pos = fs->meta + nid * 32;
	if (pread_full(fs->fd, r, sizeof r, in->pos) < 0) return -1;
	uint16_t format = le16(r);
	in->layout = (format >> 1) & 7;
	in->xcount = le16(r + 2);
	in->mode = le16(r + 4);
	if (format & 1) { /* extended */
		in->isize = 64;
		in->size = le64(r + 8);
		in->iu = le32(r + 16);
		in->uid = le32(r + 24);
		in->gid = le32(r + 28);
		in->nlink = le32(r + 44);
	} else {
		in->isize = 32;
		in->nlink = le16(r + 6);
		in->size = le32(r + 8);
		in->iu = le32(r + 16);
		in->uid = le16(r + 24);
		in->gid = le16(r + 26);
	}
	in->xsize = in->xcount ? 12 + 4 * (in->xcount - 1u) : 0;
	return 0;
}

/* ---- xattrs: the SELinux label (index 6 "security.", name "selinux") ---- */

static int xattr_entry_label(struct efs *fs, uint64_t pos, uint64_t end, char *out, size_t cap, uint64_t *next) {
	uint8_t h[4];
	if (pos + 4 > end || pread_full(fs->fd, h, 4, pos) < 0) return -1;
	uint8_t nl = h[0], idx = h[1];
	uint16_t vs = le16(h + 2);
	*next = pos + ((4u + nl + vs + 3) & ~3u);
	if (idx == 6 && nl == 7 && vs < cap) {
		char name[7];
		if (pread_full(fs->fd, name, 7, pos + 4) == 0 && !memcmp(name, "selinux", 7) &&
		    pread_full(fs->fd, out, vs, pos + 4 + 7) == 0) {
			out[vs] = 0;
			while (vs && out[vs - 1] == 0) out[--vs] = 0;
			return 0;
		}
	}
	return 1;
}

static int selinux_label(struct efs *fs, const struct einode *in, char *out, size_t cap) {
	if (!in->xsize) return -1;
	uint64_t start = in->pos + in->isize, end = start + in->xsize, next;
	uint8_t h[12];
	if (pread_full(fs->fd, h, 12, start) < 0) return -1;
	unsigned shared = h[4];
	for (unsigned i = 0; i < shared; i++) {
		uint8_t id[4];
		if (pread_full(fs->fd, id, 4, start + 12 + 4 * i) < 0) return -1;
		if (xattr_entry_label(fs, fs->xattr + (uint64_t)le32(id) * 4, UINT64_MAX, out, cap, &next) == 0) return 0;
	}
	uint64_t pos = start + 12 + 4ull * shared;
	while (pos < end) {
		int r = xattr_entry_label(fs, pos, end, out, cap, &next);
		if (r == 0) return 0;
		if (r < 0 || next <= pos) break;
		pos = next;
	}
	return -1;
}

static void set_meta(struct efs *fs, const char *path, const struct einode *in) {
	char v[32];
	snprintf(v, sizeof v, "%u:%u", in->uid, in->gid);
	setxattr(path, "user.gd.owner", v, strlen(v), 0);
	char label[256];
	if (selinux_label(fs, in, label, sizeof label) == 0) setxattr(path, "user.gd.selinux", label, strlen(label), 0);
	/* As ext4.c: the owner (the app's uid) keeps read and write, and search on directories. */
	chmod(path, (in->mode & 07777) | ((in->mode & 0xF000) == 0x4000 ? 0700 : 0600));
}

/* ---- data: delivered in pieces to a sink (a file or a buffer) ---- */

typedef int (*sink_fn)(void *ctx, uint64_t off, const uint8_t *data, size_t len);

static int read_raw(struct efs *fs, uint64_t pos, size_t len, uint64_t off, sink_fn sink, void *ctx) {
	uint8_t buf[65536];
	while (len) {
		size_t n = len < sizeof buf ? len : sizeof buf;
		if (pread_full(fs->fd, buf, n, pos) < 0 || sink(ctx, off, buf, n) < 0) return -1;
		pos += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int data_flat(struct efs *fs, const struct einode *in, sink_fn sink, void *ctx) {
	uint64_t size = in->size;
	if (!size) return 0;
	uint64_t full = in->layout == FLAT_INLINE ? size / fs->blksz * fs->blksz : size;
	if (full) {
		if (in->iu == NULL_ADDR) return -1;
		if (read_raw(fs, fs->base + (uint64_t)in->iu * fs->blksz, (size_t)full, 0, sink, ctx) < 0) return -1;
	}
	if (full < size) /* the tail, after the inode and its xattrs */
		return read_raw(fs, in->pos + in->isize + in->xsize, (size_t)(size - full), full, sink, ctx);
	return 0;
}

static int data_chunks(struct efs *fs, const struct einode *in, sink_fn sink, void *ctx) {
	unsigned format = in->iu & 0xffff;
	unsigned chunkbits = fs->blkbits + (format & 0x1f);
	int indexes = format & 0x20;
	uint64_t chunk = 1ull << chunkbits, n = (in->size + chunk - 1) >> chunkbits;
	uint64_t pos = in->pos + in->isize + in->xsize;
	if (indexes) pos = (pos + 7) & ~7ull;
	for (uint64_t i = 0; i < n; i++) {
		uint8_t e[8];
		uint32_t blk;
		if (indexes) {
			if (pread_full(fs->fd, e, 8, pos + 8 * i) < 0) return -1;
			if (le16(e + 2)) { errno = ENOTSUP; return -1; } /* another device */
			blk = le32(e + 4);
		} else {
			if (pread_full(fs->fd, e, 4, pos + 4 * i) < 0) return -1;
			blk = le32(e);
		}
		uint64_t off = i << chunkbits, len = in->size - off < chunk ? in->size - off : chunk;
		if (blk == NULL_ADDR) continue; /* a hole */
		if (read_raw(fs, fs->base + ((uint64_t)blk << fs->blkbits), (size_t)len, off, sink, ctx) < 0) return -1;
	}
	return 0;
}

/* LZ4 block format, decoding until OUTLEN bytes are produced or the input ends. Returns the
 * bytes produced, or -1 for invalid input. */
static long lz4_decode(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen) {
	size_t ip = 0, op = 0;
	while (ip < inlen && op < outlen) {
		unsigned token = in[ip++];
		size_t lit = token >> 4;
		if (lit == 15) {
			unsigned b;
			do {
				if (ip >= inlen) return -1;
				b = in[ip++];
				lit += b;
			} while (b == 255);
		}
		if (ip + lit > inlen) return -1;
		size_t take = lit < outlen - op ? lit : outlen - op;
		memcpy(out + op, in + ip, take);
		ip += lit;
		op += take;
		if (op >= outlen || ip >= inlen) break; /* the last sequence has literals only */
		if (ip + 2 > inlen) return -1;
		size_t dist = in[ip] | (size_t)in[ip + 1] << 8;
		ip += 2;
		size_t mlen = token & 15;
		if (mlen == 15) {
			unsigned b;
			do {
				if (ip >= inlen) return -1;
				b = in[ip++];
				mlen += b;
			} while (b == 255);
		}
		mlen += 4;
		if (!dist || dist > op) return -1;
		for (size_t k = 0; k < mlen && op < outlen; k++, op++) out[op] = out[op - dist];
	}
	return (long)op;
}

/* One logical cluster's index entry (the kernel's z_erofs_maprecorder, reduced). */
struct lrec {
	unsigned type;
	unsigned clusterofs;
	unsigned delta0, delta1;
	uint32_t pblk, cblks;
};

struct zinfo {
	struct efs *fs;
	const struct einode *in;
	unsigned lbits, advise, algs;
	uint64_t total;   /* logical clusters */
	uint64_t ebase;   /* the index area */
};

static unsigned decode_bits(unsigned lobits, const uint8_t *in, unsigned pos, unsigned *type) {
	uint32_t v = le32(in + pos / 8) >> (pos & 7);
	*type = (v >> lobits) & 3;
	return v & ((1u << lobits) - 1);
}

static int load_full(struct zinfo *z, uint64_t lcn, struct lrec *m) {
	uint8_t d[8];
	if (pread_full(z->fs->fd, d, 8, z->ebase + lcn * 8) < 0) return -1;
	unsigned advise = le16(d);
	memset(m, 0, sizeof *m);
	m->type = advise & 3;
	if (m->type == LC_NONHEAD) {
		m->clusterofs = 1u << z->lbits;
		m->delta0 = le16(d + 4);
		if (m->delta0 & LI_D0_CBLKCNT) {
			m->cblks = m->delta0 & ~LI_D0_CBLKCNT;
			m->delta0 = 1;
		}
		m->delta1 = le16(d + 6);
	} else {
		m->clusterofs = le16(d + 2);
		m->pblk = le32(d + 4);
	}
	return 0;
}

static int load_compact(struct zinfo *z, uint64_t lcn, struct lrec *m) {
	uint64_t ebase = z->ebase;
	unsigned initial4 = (unsigned)((32 - ebase % 32) / 4);
	if (initial4 == 8) initial4 = 0;
	uint64_t c2b = 0;
	if ((z->advise & ADVISE_COMPACTED_2B) && initial4 < z->total) c2b = (z->total - initial4) / 16 * 16;
	uint64_t pos = ebase, l = lcn;
	unsigned ashift;
	if (l < initial4) {
		ashift = 2;
	} else {
		pos += initial4 * 4ull;
		l -= initial4;
		if (l < c2b) {
			ashift = 1;
		} else {
			pos += c2b * 2;
			l -= c2b;
			ashift = 2;
		}
	}
	pos += l << ashift;
	unsigned vcnt;
	if ((1u << ashift) == 4 && z->lbits <= 14) vcnt = 2;
	else if ((1u << ashift) == 2 && z->lbits <= 12) vcnt = 16;
	else { errno = ENOTSUP; return -1; }
	unsigned packsz = vcnt << ashift;
	uint64_t packstart = pos & ~(uint64_t)(packsz - 1);
	uint8_t in[64 + 4];
	memset(in, 0, sizeof in);
	if (pread_full(z->fs->fd, in, packsz, packstart) < 0) return -1;
	int big = z->advise & ADVISE_BIG_PCLUSTER_1;
	unsigned lobits = z->lbits > 12 ? z->lbits : 12;
	unsigned encodebits = (packsz - 4) * 8 / vcnt;
	int i = (int)((pos - packstart) >> ashift);
	unsigned type, lo = decode_bits(lobits, in, encodebits * (unsigned)i, &type);
	memset(m, 0, sizeof *m);
	m->type = type;
	if (type == LC_NONHEAD) {
		m->clusterofs = 1u << z->lbits;
		if (lo & LI_D0_CBLKCNT) {
			if (!big) { errno = EINVAL; return -1; }
			m->cblks = lo & ~LI_D0_CBLKCNT;
			m->delta0 = 1;
			return 0;
		} else if (i + 1 != (int)vcnt) {
			m->delta0 = lo;
			return 0;
		}
		unsigned t2;
		lo = decode_bits(lobits, in, encodebits * (unsigned)(i - 1), &t2);
		if (t2 != LC_NONHEAD) lo = 0;
		else if (lo & LI_D0_CBLKCNT) lo = 1;
		m->delta0 = lo + 1;
		return 0;
	}
	m->clusterofs = lo;
	uint32_t nblk;
	if (!big) {
		nblk = 1;
		while (i > 0) {
			--i;
			lo = decode_bits(lobits, in, encodebits * (unsigned)i, &type);
			if (type == LC_NONHEAD) i -= (int)lo;
			if (i >= 0) ++nblk;
		}
	} else {
		nblk = 0;
		while (i > 0) {
			--i;
			lo = decode_bits(lobits, in, encodebits * (unsigned)i, &type);
			if (type == LC_NONHEAD) {
				if (lo & LI_D0_CBLKCNT) {
					--i;
					nblk += lo & ~LI_D0_CBLKCNT;
					continue;
				}
				if (lo <= 1) { errno = EINVAL; return -1; }
				i -= (int)lo - 2;
				continue;
			}
			++nblk;
		}
	}
	m->pblk = le32(in + packsz - 4) + nblk;
	return 0;
}

static int load_lcluster(struct zinfo *z, uint64_t lcn, struct lrec *m) {
	return z->in->layout == COMPRESSED_FULL ? load_full(z, lcn, m) : load_compact(z, lcn, m);
}

/* Decodes one extent: logical bytes [la, la + llen) from the physical cluster at pblk. */
static int decode_extent(struct zinfo *z, unsigned type, uint32_t pblk, uint32_t cblks, uint64_t la, size_t llen,
                         sink_fn sink, void *ctx) {
	struct efs *fs = z->fs;
	size_t plen = (size_t)cblks << fs->blkbits;
	uint8_t *src = malloc(plen), *out = NULL;
	int r = -1;
	if (!src || pread_full(fs->fd, src, plen, fs->base + ((uint64_t)pblk << fs->blkbits)) < 0) goto done;
	if (type == LC_PLAIN) {
		if (llen > plen) { errno = EINVAL; goto done; }
		if (z->advise & ADVISE_INTERLACED) {
			/* The first part (to the end of the logical block) is stored at the end. */
			size_t cur = fs->blksz - (size_t)(la & (fs->blksz - 1));
			if (cur > llen) cur = llen;
			if (sink(ctx, la, src + plen - cur, cur) < 0 || sink(ctx, la + cur, src, llen - cur) < 0) goto done;
		} else if (sink(ctx, la, src, llen) < 0) {
			goto done;
		}
		r = 0;
		goto done;
	}
	unsigned alg = type == LC_HEAD1 ? (z->algs & 0xf) : (z->algs >> 4);
	if (alg != 0) { errno = ENOTSUP; snprintf(fs->err, sizeof fs->err, "compression algorithm %u is not supported", alg); goto done; }
	size_t margin = 0;
	if (fs->incompat & INCOMPAT_ZERO_PADDING)
		while (margin < plen && margin < fs->blksz && !src[margin]) margin++;
	out = malloc(llen ? llen : 1);
	if (!out) goto done;
	long n = lz4_decode(src + margin, plen - margin, out, llen);
	if (n < 0 || (size_t)n != llen) { errno = EINVAL; snprintf(fs->err, sizeof fs->err, "corrupt compressed data"); goto done; }
	r = sink(ctx, la, out, llen);
done:
	free(src);
	free(out);
	return r;
}

static int data_compressed(struct efs *fs, const struct einode *in, sink_fn sink, void *ctx) {
	if (!in->size) return 0;
	uint64_t hpos = (in->pos + in->isize + in->xsize + 7) & ~7ull;
	uint8_t h[8];
	if (pread_full(fs->fd, h, 8, hpos) < 0) return -1;
	struct zinfo z = { .fs = fs, .in = in, .advise = le16(h + 4), .algs = h[6] };
	if (h[7] & 0x80 || z.advise & (ADVISE_FRAGMENT | ADVISE_INLINE_PCLUSTER)) {
		snprintf(fs->err, sizeof fs->err, "tail-packed or fragment data is not supported");
		errno = ENOTSUP;
		return -1;
	}
	z.lbits = fs->blkbits + (h[7] & 7);
	z.total = (in->size + (1ull << z.lbits) - 1) >> z.lbits;
	z.ebase = in->layout == COMPRESSED_FULL ? hpos + 8 + 0 : hpos + 8;
	if (in->layout == COMPRESSED_FULL) z.ebase = ((in->pos + in->isize + in->xsize + 7) & ~7ull) + 8 + 8;
	/* The heads in order: each extent runs to the next head (the last to the end of the file). */
	uint64_t cur_la = 0;
	int have = 0;
	unsigned cur_type = 0;
	uint32_t cur_pblk = 0, cur_cblks = 0;
	for (uint64_t lcn = 0; lcn <= z.total; lcn++) {
		struct lrec m;
		int head = 0;
		uint64_t la = in->size;
		if (lcn < z.total) {
			if (load_lcluster(&z, lcn, &m) < 0) return -1;
			if (m.type != LC_NONHEAD) {
				head = 1;
				la = (lcn << z.lbits) | m.clusterofs;
			}
		}
		if (!head && lcn < z.total) continue;
		if (have && la > cur_la) {
			uint64_t end = la < in->size ? la : in->size;
			if (decode_extent(&z, cur_type, cur_pblk, cur_cblks, cur_la, (size_t)(end - cur_la), sink, ctx) < 0) return -1;
		}
		if (lcn == z.total) break;
		/* The physical cluster's size: one logical cluster, or the count in the next entry. */
		uint32_t cblks = 1u << (z.lbits - fs->blkbits);
		if (!(m.type == LC_PLAIN || (m.type == LC_HEAD1 && !(z.advise & ADVISE_BIG_PCLUSTER_1)) ||
		      (m.type == LC_HEAD2 && !(z.advise & ADVISE_BIG_PCLUSTER_2))) && lcn + 1 < z.total) {
			struct lrec n;
			if (load_lcluster(&z, lcn + 1, &n) < 0) return -1;
			if (n.type == LC_NONHEAD && n.cblks) cblks = n.cblks;
		}
		have = 1;
		cur_la = la;
		cur_type = m.type;
		cur_pblk = m.pblk;
		cur_cblks = cblks;
	}
	return 0;
}

static int read_data(struct efs *fs, const struct einode *in, sink_fn sink, void *ctx) {
	switch (in->layout) {
	case FLAT_PLAIN:
	case FLAT_INLINE: return data_flat(fs, in, sink, ctx);
	case CHUNK_BASED: return data_chunks(fs, in, sink, ctx);
	case COMPRESSED_FULL:
	case COMPRESSED_COMPACT: return data_compressed(fs, in, sink, ctx);
	default: errno = ENOTSUP; return -1;
	}
}

struct file_sink { int fd; struct ext4_progress *progress; };

static int to_file(void *ctx, uint64_t off, const uint8_t *data, size_t len) {
	struct file_sink *f = ctx;
	if (pwrite(f->fd, data, len, (off_t)off) != (ssize_t)len) return -1;
	if (f->progress) f->progress->bytes += len;
	return 0;
}

struct mem_sink { uint8_t *buf; size_t cap; };

static int to_mem(void *ctx, uint64_t off, const uint8_t *data, size_t len) {
	struct mem_sink *m = ctx;
	if (off + len > m->cap) return -1;
	memcpy(m->buf + off, data, len);
	return 0;
}

static uint8_t *read_all(struct efs *fs, const struct einode *in) {
	if (in->size > (64u << 20)) return NULL;
	struct mem_sink m = { calloc(1, (size_t)in->size + 1), (size_t)in->size };
	if (!m.buf || read_data(fs, in, to_mem, &m) < 0) { free(m.buf); return NULL; }
	return m.buf;
}

/* ---- the tree ---- */

struct seen { uint64_t nid; char *path; };
static struct seen *seens;
static size_t nseen, capseen;

static const char *seen_path(uint64_t nid) {
	for (size_t i = 0; i < nseen; i++) if (seens[i].nid == nid) return seens[i].path;
	return NULL;
}

static void remember(uint64_t nid, const char *path) {
	if (nseen == capseen) {
		capseen = capseen ? capseen * 2 : 256;
		seens = realloc(seens, capseen * sizeof *seens);
	}
	seens[nseen].nid = nid;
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

static int extract_file(struct efs *fs, const struct einode *in, const char *path) {
	int out = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (out < 0) return -1;
	struct file_sink f = { out, fs->progress };
	int r = read_data(fs, in, to_file, &f);
	if (r == 0 && ftruncate(out, (off_t)in->size) < 0) r = -1;
	close(out);
	set_meta(fs, path, in);
	return r;
}

static int extract_symlink(struct efs *fs, const struct einode *in, const char *path) {
	if (in->size >= 4096) return -1;
	uint8_t *t = read_all(fs, in);
	if (!t) return -1;
	unlink(path);
	int r = symlink((char *)t, path);
	free(t);
	return r;
}

static int extract_dir(struct efs *fs, uint64_t nid, const char *path, int depth) {
	if (depth > 64) return -1;
	struct einode in;
	if (read_inode(fs, nid, &in) < 0) return -1;
	mkdir(path, 0700);
	uint8_t *d = read_all(fs, &in);
	if (!d && in.size) {
		snprintf(fs->err, sizeof fs->err, "directory %s unreadable", path);
		return -1;
	}
	int r = 0;
	for (uint64_t b = 0; b < in.size && r == 0; b += fs->blksz) {
		const uint8_t *blk = d + b;
		size_t blen = in.size - b < fs->blksz ? (size_t)(in.size - b) : fs->blksz;
		if (blen < 12) break;
		unsigned count = le16(blk + 8) / 12;
		for (unsigned i = 0; i < count && r == 0; i++) {
			const uint8_t *e = blk + 12 * i;
			uint64_t cnid = le64(e);
			unsigned off = le16(e + 8);
			unsigned end = i + 1 < count ? le16(e + 12 + 8) : (unsigned)blen;
			if (off >= blen || end > blen || end < off) { r = -1; break; }
			size_t nl = end - off;
			while (nl && blk[off + nl - 1] == 0) nl--;
			if (!nl || nl > 255) continue;
			char name[256];
			memcpy(name, blk + off, nl);
			name[nl] = 0;
			if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
			size_t pl = strlen(path) + nl + 2;
			char *child = malloc(pl);
			snprintf(child, pl, "%s/%s", path, name);
			struct einode cin;
			if (read_inode(fs, cnid, &cin) < 0) { free(child); r = -1; break; }
			switch (cin.mode & 0xF000) {
			case 0x4000: r = extract_dir(fs, cnid, child, depth + 1); break;
			case 0x8000: {
				const char *first = cin.nlink > 1 ? seen_path(cnid) : NULL;
				if (first) {
					r = copy_path(first, child);
					set_meta(fs, child, &cin);
				} else {
					r = extract_file(fs, &cin, child);
					if (cin.nlink > 1) remember(cnid, child);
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
	}
	free(d);
	set_meta(fs, path, &in);
	return r;
}

int erofs_extract(const char *image, uint64_t offset, const char *dest, struct ext4_progress *progress,
                  char *err, size_t errlen) {
	struct efs fs = { .progress = progress, .base = offset };
	fs.fd = open(image, O_RDONLY | O_CLOEXEC);
	if (fs.fd < 0) { snprintf(err, errlen, "%s: %s", image, strerror(errno)); return -1; }
	int result = -1;
	uint8_t sb[128];
	if (pread_full(fs.fd, sb, sizeof sb, offset + 1024) < 0 || le32(sb) != EROFS_MAGIC) {
		snprintf(err, errlen, "not an EROFS image");
		goto out;
	}
	fs.blkbits = sb[12];
	if (fs.blkbits < 9 || fs.blkbits > 16) { snprintf(err, errlen, "unsupported EROFS block size"); goto out; }
	fs.blksz = 1u << fs.blkbits;
	uint64_t root = le16(sb + 14);
	fs.meta = offset + (uint64_t)le32(sb + 40) * fs.blksz;
	fs.xattr = offset + (uint64_t)le32(sb + 44) * fs.blksz;
	fs.incompat = le32(sb + 80);
	if (le16(sb + 86)) { snprintf(err, errlen, "EROFS images on more than one device are not supported"); goto out; }
	mkdir(dest, 0700);
	result = extract_dir(&fs, root, dest, 0);
	if (result < 0) snprintf(err, errlen, "%s", fs.err[0] ? fs.err : "extraction failed");
out:
	for (size_t i = 0; i < nseen; i++) free(seens[i].path);
	free(seens);
	seens = NULL;
	nseen = capseen = 0;
	close(fs.fd);
	return result;
}
