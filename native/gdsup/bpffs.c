/* Stand-in /sys/fs/bpf: the pins bpfloader would create from the guest's BPF objects.
 *
 * bpfloader cannot create maps or load programs in an app. Android 14 and later open the pinned
 * maps (and check the modes, owners and labels of some) at boot, so this builds a directory with
 * one empty file per map and program, as bpfloader would pin them (Android 14 bpfloader rules:
 * location prefixes, pin_subdir, shared maps, kernel version ranges, ignore_on_* flags).
 * Ownership is proot's user.gd.owner xattr; labels are user.gd.selinux (gdsup reports them as
 * security.selinux). gdsup answers bpf() on these pins with in-memory maps (gdsup.c). */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "bpffs.h"

#define SHT_SYMTAB 2
#define SHF_EXECINSTR 4
#define STT_FUNC 2

struct elf {
	const uint8_t *d;
	size_t n;
	uint64_t shoff;
	unsigned shentsize, shnum, shstrndx;
};

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static const uint8_t *sh(const struct elf *e, unsigned i) {
	uint64_t o = e->shoff + (uint64_t)i * e->shentsize;
	return o + 64 <= e->n ? e->d + o : NULL;
}

static const char *sh_name(const struct elf *e, unsigned i) {
	const uint8_t *s = sh(e, i), *t = sh(e, e->shstrndx);
	if (!s || !t) return "";
	uint64_t o = u64(t + 24) + u32(s);
	return o < e->n ? (const char *)e->d + o : "";
}

static const uint8_t *sh_data(const struct elf *e, unsigned i, uint64_t *size) {
	const uint8_t *s = sh(e, i);
	if (!s) return NULL;
	uint64_t o = u64(s + 24), z = u64(s + 32);
	if (o > e->n || z > e->n - o) return NULL;
	*size = z;
	return e->d + o;
}

static int sh_find(const struct elf *e, const char *name) {
	for (unsigned i = 0; i < e->shnum; i++)
		if (!strcmp(sh_name(e, i), name)) return (int)i;
	return -1;
}

/* Symbols: calls fn for each symbol defined in section shndx (and of type STT_FUNC if func). */
struct sym { const char *name; uint64_t value; };

static int symbols(const struct elf *e, unsigned shndx, int func, struct sym *out, int max) {
	int n = 0;
	for (unsigned i = 0; i < e->shnum; i++) {
		const uint8_t *s = sh(e, i);
		if (!s || u32(s + 4) != SHT_SYMTAB) continue;
		uint64_t size, strsize;
		const uint8_t *tab = sh_data(e, i, &size);
		const uint8_t *str = sh_data(e, u32(s + 40), &strsize);
		if (!tab || !str) continue;
		for (uint64_t o = 0; o + 24 <= size && n < max; o += 24) {
			const uint8_t *y = tab + o;
			if ((uint16_t)(y[6] | y[7] << 8) != shndx) continue;
			if (func && (y[4] & 0xf) != STT_FUNC) continue;
			uint32_t nm = u32(y);
			if (nm >= strsize || !str[nm]) continue;
			out[n].name = (const char *)str + nm;
			out[n].value = u64(y + 8);
			n++;
		}
	}
	/* by address */
	for (int a = 1; a < n; a++)
		for (int b = a; b > 0 && out[b].value < out[b - 1].value; b--) {
			struct sym t = out[b]; out[b] = out[b - 1]; out[b - 1] = t;
		}
	return n;
}

static uint32_t section_u32(const struct elf *e, const char *name, uint32_t dflt) {
	int i = sh_find(e, name);
	uint64_t size;
	const uint8_t *p = i >= 0 ? sh_data(e, (unsigned)i, &size) : NULL;
	return p && size >= 4 ? u32(p) : dflt;
}

/* Ignore bits (ignore_on_eng, _user, _userdebug, _arm32, _aarch64, ...): userdebug arm64 guests. */
static int ignored(uint8_t bits) { return (bits & (1 << 2)) || (bits & (1 << 4)); }

static void label(const char *path, const char *ctx) {
	char v[96];
	snprintf(v, sizeof v, "u:object_r:%s:s0", ctx);
	lsetxattr(path, "user.gd.selinux", v, strlen(v), 0);
}

/* Directory for a pin prefix ("" or "name/"), created with bpffs's sticky 1777 and its label. */
static void pin_dir(const char *host, const char *prefix) {
	char path[512], ctx[64], d[64];
	snprintf(d, sizeof d, "%s", prefix);
	size_t l = strlen(d);
	if (l && d[l - 1] == '/') d[--l] = 0;
	snprintf(path, sizeof path, "%s/%s", host, d);
	mkdir(path, 01777);
	chmod(path, 01777);
	if (l) snprintf(ctx, sizeof ctx, "fs_bpf_%s", d);
	else snprintf(ctx, sizeof ctx, "fs_bpf");
	label(path, ctx);
}

static int add_pin(struct bpf_pin **pins, int *n, int *cap, const char *host, const char *prefix,
		   const char *file, const char *selinux_ctx, int mode, uint32_t uid, uint32_t gid,
		   const struct bpf_pin *info) {
	char guest[256], path[600];
	snprintf(guest, sizeof guest, "/sys/fs/bpf/%s%s", prefix, file);
	for (int i = 0; i < *n; i++)
		if (!strcmp((*pins)[i].path, guest)) return 0; /* first definition wins */
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 64;
		*pins = realloc(*pins, (size_t)*cap * sizeof **pins);
	}
	struct bpf_pin *p = &(*pins)[(*n)++];
	*p = *info;
	snprintf(p->path, sizeof p->path, "%s", guest);
	pin_dir(host, prefix);
	snprintf(path, sizeof path, "%s/%s%s", host, prefix, file);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) close(fd);
	char o[32];
	snprintf(o, sizeof o, "%u:%u", uid, gid);
	lsetxattr(path, "user.gd.owner", o, strlen(o), 0);
	if (selinux_ctx && *selinux_ctx) label(path, selinux_ctx);
	else {
		char ctx[64], d[64];
		snprintf(d, sizeof d, "%s", prefix);
		size_t l = strlen(d);
		if (l && d[l - 1] == '/') d[--l] = 0;
		if (l) snprintf(ctx, sizeof ctx, "fs_bpf_%s", d);
		else snprintf(ctx, sizeof ctx, "fs_bpf");
		label(path, ctx);
	}
	chmod(path, (mode_t)mode);
	return 1;
}

/* A fixed-size string field of a definition, as a prefix ("x/") or context. */
static void field(const uint8_t *p, size_t len, char *out, size_t outlen) {
	size_t l = strnlen((const char *)p, len);
	if (l >= outlen) l = outlen - 1;
	memcpy(out, p, l);
	out[l] = 0;
}

/* ---- Android 17 objects: definitions in .android_maps and .android_progs (180 bytes: type,
 * flags, uid, gid, mode, loader versions, kernel range, ..., the pin path at byte 106), map
 * sizes in the BTF of the .maps section (libbpf map definitions). ---- */

struct btf {
	const uint8_t *types, *strs;
	uint32_t types_len, strs_len;
	uint32_t n;
	const uint8_t **type; /* by id (1..n) */
};

static int btf_open(const struct elf *e, struct btf *b) {
	int s = sh_find(e, ".BTF");
	uint64_t size;
	const uint8_t *h = s >= 0 ? sh_data(e, (unsigned)s, &size) : NULL;
	memset(b, 0, sizeof *b);
	if (!h || size < 24 || (h[0] | h[1] << 8) != 0xeb9f) return -1;
	uint32_t hdr = u32(h + 4), toff = u32(h + 8), tlen = u32(h + 12), soff = u32(h + 16), slen = u32(h + 20);
	if ((uint64_t)hdr + toff + tlen > size || (uint64_t)hdr + soff + slen > size) return -1;
	b->types = h + hdr + toff;
	b->types_len = tlen;
	b->strs = h + hdr + soff;
	b->strs_len = slen;
	uint32_t cap = 256;
	b->type = malloc(cap * sizeof *b->type);
	for (uint32_t off = 0; off + 12 <= tlen;) {
		const uint8_t *t = b->types + off;
		uint32_t info = u32(t + 4), vlen = info & 0xffff, kind = (info >> 24) & 0x1f, extra;
		switch (kind) {
		case 1: case 14: case 17: extra = 4; break;                 /* INT, VAR, DECL_TAG */
		case 3: extra = 12; break;                                  /* ARRAY */
		case 4: case 5: case 15: case 19: extra = 12 * vlen; break; /* STRUCT, UNION, DATASEC, ENUM64 */
		case 6: case 13: extra = 8 * vlen; break;                   /* ENUM, FUNC_PROTO */
		default: extra = 0; break;
		}
		if (b->n + 2 > cap) { cap *= 2; b->type = realloc(b->type, cap * sizeof *b->type); }
		b->type[++b->n] = t;
		off += 12 + extra;
	}
	return 0;
}

static const char *btf_str(const struct btf *b, uint32_t off) {
	return off < b->strs_len ? (const char *)b->strs + off : "";
}

static uint32_t btf_kind(const uint8_t *t) { return (u32(t + 4) >> 24) & 0x1f; }

static uint64_t btf_size(const struct btf *b, uint32_t id, int depth) {
	if (id == 0 || id > b->n || depth > 32) return 0;
	const uint8_t *t = b->type[id];
	switch (btf_kind(t)) {
	case 1: case 4: case 5: case 6: case 16: case 19: return u32(t + 8);         /* sized kinds */
	case 2: return 8;                                                            /* PTR */
	case 3: return btf_size(b, u32(t + 12), depth + 1) * u32(t + 20);            /* ARRAY */
	case 8: case 9: case 10: case 11: case 18: return btf_size(b, u32(t + 8), depth + 1);
	default: return 0;
	}
}

/* A libbpf map definition member: __uint(name, n) is a pointer to an array of n elements,
 * __type(name, T) a pointer to T. */
static uint64_t btf_member_value(const struct btf *b, uint32_t id, int want_size) {
	if (id == 0 || id > b->n || btf_kind(b->type[id]) != 2) return 0;
	uint32_t target = u32(b->type[id] + 8);
	if (want_size) return btf_size(b, target, 0);
	if (target == 0 || target > b->n || btf_kind(b->type[target]) != 3) return 0;
	return u32(b->type[target] + 20);
}

struct btf_map { char name[64]; uint32_t type, key, value, max, flags; };

static int btf_maps(const struct btf *b, struct btf_map *out, int max) {
	int n = 0;
	for (uint32_t id = 1; id <= b->n; id++) {
		const uint8_t *t = b->type[id];
		if (btf_kind(t) != 15 || strcmp(btf_str(b, u32(t)), ".maps")) continue;
		uint32_t vlen = u32(t + 4) & 0xffff;
		for (uint32_t k = 0; k < vlen && n < max; k++) {
			uint32_t var = u32(t + 12 + 12 * k);
			if (var == 0 || var > b->n || btf_kind(b->type[var]) != 14) continue;
			uint32_t st = u32(b->type[var] + 8);
			while (st && st <= b->n && (btf_kind(b->type[st]) == 8 || btf_kind(b->type[st]) == 10 || btf_kind(b->type[st]) == 9))
				st = u32(b->type[st] + 8);
			if (st == 0 || st > b->n || btf_kind(b->type[st]) != 4) continue;
			struct btf_map *m = &out[n++];
			memset(m, 0, sizeof *m);
			snprintf(m->name, sizeof m->name, "%s", btf_str(b, u32(b->type[var])));
			uint32_t members = u32(b->type[st] + 4) & 0xffff;
			for (uint32_t j = 0; j < members; j++) {
				const uint8_t *mb = b->type[st] + 12 + 12 * j;
				const char *mn = btf_str(b, u32(mb));
				uint32_t mt = u32(mb + 4);
				if (!strcmp(mn, "type")) m->type = (uint32_t)btf_member_value(b, mt, 0);
				else if (!strcmp(mn, "max_entries")) m->max = (uint32_t)btf_member_value(b, mt, 0);
				else if (!strcmp(mn, "map_flags")) m->flags = (uint32_t)btf_member_value(b, mt, 0);
				else if (!strcmp(mn, "key")) m->key = (uint32_t)btf_member_value(b, mt, 1);
				else if (!strcmp(mn, "value")) m->value = (uint32_t)btf_member_value(b, mt, 1);
				else if (!strcmp(mn, "key_size")) m->key = (uint32_t)btf_member_value(b, mt, 0);
				else if (!strcmp(mn, "value_size")) m->value = (uint32_t)btf_member_value(b, mt, 0);
			}
		}
	}
	return n;
}

/* Prefix ("dir/") and file name of a pin path below /sys/fs/bpf. */
static int split_pin(const uint8_t *s, char *prefix, size_t plen, char *file, size_t flen) {
	char path[80];
	size_t n = strnlen((const char *)s, 70);
	if (n >= sizeof path || strncmp((const char *)s, "/sys/fs/bpf/", 12)) return -1;
	memcpy(path, s, n);
	path[n] = 0;
	const char *rest = path + 12, *slash = strrchr(rest, '/');
	snprintf(prefix, plen, "%.*s", slash ? (int)(slash - rest + 1) : 0, rest);
	snprintf(file, flen, "%s", slash ? slash + 1 : rest);
	return *file ? 0 : -1;
}

static void load_object_v2(const struct elf *e, const char *host, uint32_t kver, struct bpf_pin **pins, int *n,
			   int *cap) {
	struct btf b;
	struct btf_map bm[128];
	int nbm = btf_open(e, &b) == 0 ? btf_maps(&b, bm, 128) : 0;
	struct sym syms[512];
	char prefix[80], file[80], want[80];
	int ms = sh_find(e, ".android_maps");
	uint64_t msize = 0;
	const uint8_t *maps = ms >= 0 ? sh_data(e, (unsigned)ms, &msize) : NULL;
	int ns = maps ? symbols(e, (unsigned)ms, 0, syms, 512) : 0;
	for (int i = 0; i < ns; i++) {
		if (syms[i].value + 180 > msize) continue;
		const uint8_t *m = maps + syms[i].value;
		/* Two layouts: 180 bytes (Android 17.2: uid 8, gid 12, mode 16, kernel versions 28 and 32,
		 * pin path 106) and 192 (17.0: uid 20, gid 24, mode 28, kernel versions 40 and 44, pin
		 * path 118). */
		int wide = syms[i].value + 192 <= msize && !strncmp((const char *)m + 118, "/sys/fs/bpf/", 12) &&
			   strncmp((const char *)m + 106, "/sys/fs/bpf/", 12);
		unsigned o_uid = wide ? 20 : 8, o_kver = wide ? 40 : 28, o_pin = wide ? 118 : 106;
		uint32_t min_kver = u32(m + o_kver), max_kver = u32(m + o_kver + 4) ? u32(m + o_kver + 4) : 0xffffffffu;
		if (kver < min_kver || kver >= max_kver) continue;
		if (split_pin(m + o_pin, prefix, sizeof prefix, file, sizeof file) < 0) continue;
		struct bpf_pin info = { .is_prog = 0, .type = u32(m) };
		for (int k = 0; k < nbm; k++) {
			snprintf(want, sizeof want, "%s_def", bm[k].name);
			if (strcmp(want, syms[i].name)) continue;
			info.type = bm[k].type ? bm[k].type : info.type;
			info.key_size = bm[k].key;
			info.value_size = bm[k].value;
			info.max_entries = bm[k].max;
			info.flags = bm[k].flags;
		}
		add_pin(pins, n, cap, host, prefix, file, NULL, (int)(u32(m + o_uid + 8) & 07777), u32(m + o_uid), u32(m + o_uid + 4), &info);
	}
	int ps = sh_find(e, ".android_progs");
	uint64_t psize = 0;
	const uint8_t *progs = ps >= 0 ? sh_data(e, (unsigned)ps, &psize) : NULL;
	ns = progs ? symbols(e, (unsigned)ps, 0, syms, 512) : 0;
	for (int i = 0; i < ns; i++) {
		if (syms[i].value + 180 > psize) continue;
		const uint8_t *p = progs + syms[i].value;
		uint32_t min_kver = u32(p + 16), max_kver = u32(p + 20) ? u32(p + 20) : 0xffffffffu;
		if (kver < min_kver || kver >= max_kver) continue;
		if (split_pin(p + 106, prefix, sizeof prefix, file, sizeof file) < 0) continue;
		struct bpf_pin info = { .is_prog = 1 };
		add_pin(pins, n, cap, host, prefix, file, NULL, 0440, u32(p + 8), u32(p + 12), &info);
	}
	free(b.type);
}

static void load_object(const char *file, const char *objname, const char *prefix, const char *host,
			uint32_t kver, struct bpf_pin **pins, int *n, int *cap) {
	int fd = open(file, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return;
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size < 64) { close(fd); return; }
	uint8_t *d = malloc((size_t)st.st_size);
	if (!d || read(fd, d, (size_t)st.st_size) != st.st_size) { free(d); close(fd); return; }
	close(fd);
	struct elf e = { .d = d, .n = (size_t)st.st_size };
	if (memcmp(d, "\177ELF", 4) || d[4] != 2) { free(d); return; }
	e.shoff = u64(d + 0x28);
	e.shentsize = (unsigned)(d[0x3a] | d[0x3b] << 8);
	e.shnum = (unsigned)(d[0x3c] | d[0x3d] << 8);
	e.shstrndx = (unsigned)(d[0x3e] | d[0x3f] << 8);
	struct sym syms[512];

	if (sh_find(&e, ".android_maps") >= 0 || sh_find(&e, ".android_progs") >= 0) {
		load_object_v2(&e, host, kver, pins, n, cap);
		free(d);
		return;
	}

	/* Maps */
	int ms = sh_find(&e, "maps");
	uint32_t mdsize = section_u32(&e, "size_of_bpf_map_def", 116);
	uint64_t msize;
	const uint8_t *maps = ms >= 0 ? sh_data(&e, (unsigned)ms, &msize) : NULL;
	if (maps && mdsize >= 48) {
		int ns = symbols(&e, (unsigned)ms, 0, syms, 512);
		for (int i = 0; i < ns; i++) {
			if (syms[i].value + mdsize > msize) continue;
			const uint8_t *m = maps + syms[i].value;
			uint32_t min_kver = u32(m + 40), max_kver = u32(m + 44) ? u32(m + 44) : 0xffffffffu;
			if (kver < min_kver || kver >= max_kver) continue;
			char ctx[40] = "", sub[40] = "", fname[200];
			int shared = 0;
			if (mdsize >= 113) {
				field(m + 48, 32, ctx, sizeof ctx);
				field(m + 80, 32, sub, sizeof sub);
				shared = m[112];
			}
			if (mdsize >= 114 && ignored(m[113])) continue;
			uint32_t uid = mdsize >= 120 ? u32(m + 116) : 0;
			snprintf(fname, sizeof fname, "map_%s_%s", shared ? "" : objname, syms[i].name);
			struct bpf_pin info = {
				.is_prog = 0, .type = u32(m), .key_size = u32(m + 4), .value_size = u32(m + 8),
				.max_entries = u32(m + 12), .flags = u32(m + 16),
			};
			add_pin(pins, n, cap, host, *sub ? sub : prefix, fname, ctx, (int)(u32(m + 28) & 07777),
				uid, u32(m + 24), &info);
		}
	}

	/* Programs: code sections named like "schedcls/ingress6/clat_rawip", definitions <func>_def
	 * in the "progs" section. */
	int ps = sh_find(&e, "progs");
	uint32_t pdsize = section_u32(&e, "size_of_bpf_prog_def", 92);
	uint64_t psize = 0;
	const uint8_t *progs = ps >= 0 ? sh_data(&e, (unsigned)ps, &psize) : NULL;
	struct sym defs[256];
	int nd = progs ? symbols(&e, (unsigned)ps, 0, defs, 256) : 0;
	for (unsigned i = 0; i < e.shnum; i++) {
		const uint8_t *s = sh(&e, i);
		const char *name = sh_name(&e, i);
		if (!s || !(u64(s + 8) & SHF_EXECINSTR) || !strchr(name, '/')) continue;
		char pname[160];
		snprintf(pname, sizeof pname, "%s", name);
		char *dollar = strchr(pname, '$');
		if (dollar) *dollar = 0;
		for (char *c = pname; *c; c++) if (*c == '/') *c = '_';
		const uint8_t *def = NULL;
		struct sym fn[4];
		if (symbols(&e, i, 1, fn, 4) > 0) {
			char want[200];
			snprintf(want, sizeof want, "%s_def", fn[0].name);
			for (int k = 0; k < nd; k++)
				if (!strcmp(defs[k].name, want) && defs[k].value + 28 <= psize) def = progs + defs[k].value;
		}
		uint32_t uid = 0, gid = 0;
		char ctx[40] = "", sub[40] = "";
		if (def) {
			uid = u32(def);
			gid = u32(def + 4);
			if (kver < u32(def + 8) || kver >= (u32(def + 12) ? u32(def + 12) : 0xffffffffu)) continue;
			if (pdsize >= 18 && ignored(def[17])) continue;
			if (pdsize >= 92 && def + 92 <= progs + psize) {
				field(def + 28, 32, ctx, sizeof ctx);
				field(def + 60, 32, sub, sizeof sub);
			}
		}
		char fname[200];
		snprintf(fname, sizeof fname, "prog_%s_%s", objname, pname);
		struct bpf_pin info = { .is_prog = 1 };
		add_pin(pins, n, cap, host, *sub ? sub : prefix, fname, ctx, 0440, uid, gid, &info);
	}
	free(d);
}

/* Objects of a directory; prefix for those directly in it, and "<subdir>/" for those in its
 * subdirectories when subdirs is set. */
static void load_dir(const char *root, const char *dir, const char *prefix, int subdirs, const char *host,
		     uint32_t kver, struct bpf_pin **pins, int *n, int *cap) {
	char path[1024];
	snprintf(path, sizeof path, "%s%s", root, dir);
	DIR *d = opendir(path);
	if (!d) return;
	struct dirent *ent;
	while ((ent = readdir(d))) {
		if (ent->d_name[0] == '.') continue;
		char f[1280];
		snprintf(f, sizeof f, "%s/%s", path, ent->d_name);
		struct stat st;
		if (stat(f, &st) < 0) continue;
		if (S_ISDIR(st.st_mode)) {
			if (!subdirs) continue;
			char sub[512], pre[300];
			snprintf(sub, sizeof sub, "%s/%s", dir, ent->d_name);
			snprintf(pre, sizeof pre, "%s/", ent->d_name);
			load_dir(root, sub, pre, 0, host, kver, pins, n, cap);
			continue;
		}
		size_t l = strlen(ent->d_name);
		if (l < 3 || strcmp(ent->d_name + l - 2, ".o")) continue;
		char obj[256];
		snprintf(obj, sizeof obj, "%s", ent->d_name);
		obj[strcspn(obj, ".@")] = 0;
		load_object(f, obj, prefix, host, kver, pins, n, cap);
	}
	closedir(d);
}

int bpffs_build(const char *root, const char *host, uint32_t kver, struct bpf_pin **out) {
	struct bpf_pin *pins = NULL;
	int n = 0, cap = 0;
	mkdir(host, 01777);
	chmod(host, 01777);
	label(host, "fs_bpf");
	/* Android 14's locations: the Tethering module's objects ("tethering/", or their
	 * subdirectory), the system's (no prefix), the vendor's ("vendor/"). */
	load_dir(root, "/apex/com.android.tethering/etc/bpf", "tethering/", 1, host, kver, &pins, &n, &cap);
	/* (Android 17: objects in etc/bpf/mainline name their pins themselves.) */
	load_dir(root, "/system/etc/bpf", "", 0, host, kver, &pins, &n, &cap);
	load_dir(root, "/vendor/etc/bpf", "vendor/", 0, host, kver, &pins, &n, &cap);
	*out = pins;
	return n;
}
