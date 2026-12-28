/* dnsproxyd (netd's resolver socket, which bionic's getaddrinfo and gethostbyname use, and
 * DnsResolver's resnsend): answered by a small DNS client that queries the host's name servers
 * (/.gd/dns, written by the app; public ones otherwise) over UDP. Wire format of
 * DnsProxyListener: requests are NUL-terminated words; replies start with "222\0" (result) or
 * "401\0" (failed), integers big-endian. */

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "dnsproxy.h"
#include "gdlog.h"

#define RESULT "222"
#define FAILED "401"
enum { T_A = 1, T_CNAME = 5, T_PTR = 12, T_AAAA = 28 };

struct server { struct sockaddr_storage sa; socklen_t len; };

static int read_servers(struct server *s, int max) {
	int n = 0;
	char line[128];
	FILE *f = fopen("/.gd/dns", "re");
	while (f && n < max && fgets(line, sizeof line, f)) {
		line[strcspn(line, " \t\r\n")] = 0;
		struct sockaddr_in *a4 = (struct sockaddr_in *)&s[n].sa;
		struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&s[n].sa;
		memset(&s[n], 0, sizeof s[n]);
		if (inet_pton(AF_INET, line, &a4->sin_addr) == 1) {
			a4->sin_family = AF_INET;
			a4->sin_port = htons(53);
			s[n++].len = sizeof *a4;
		} else if (inet_pton(AF_INET6, line, &a6->sin6_addr) == 1) {
			a6->sin6_family = AF_INET6;
			a6->sin6_port = htons(53);
			s[n++].len = sizeof *a6;
		}
	}
	if (f) fclose(f);
	if (n) return n;
	static const char *fallback[] = { "8.8.8.8", "1.1.1.1" };
	for (int i = 0; i < 2 && i < max; i++) {
		struct sockaddr_in *a4 = (struct sockaddr_in *)&s[i].sa;
		memset(&s[i], 0, sizeof s[i]);
		a4->sin_family = AF_INET;
		a4->sin_port = htons(53);
		inet_pton(AF_INET, fallback[i], &a4->sin_addr);
		s[i].len = sizeof *a4;
		n++;
	}
	return n;
}

/* Sends a DNS message to the servers in turn; the answer length, or -1. */
static int exchange(const uint8_t *q, int qlen, uint8_t *ans, int anslen) {
	struct server s[4];
	int ns = read_servers(s, 4);
	for (int attempt = 0; attempt < 2; attempt++) {
		for (int i = 0; i < ns; i++) {
			int fd = socket(s[i].sa.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
			if (fd < 0) continue;
			if (sendto(fd, q, (size_t)qlen, 0, (struct sockaddr *)&s[i].sa, s[i].len) == qlen) {
				struct pollfd p = { fd, POLLIN, 0 };
				while (poll(&p, 1, 2500) > 0) {
					ssize_t r = recv(fd, ans, (size_t)anslen, 0);
					if (r >= 12 && ans[0] == q[0] && ans[1] == q[1]) {
						close(fd);
						return (int)r;
					}
				}
			}
			close(fd);
		}
	}
	return -1;
}

static int make_query(const char *name, int type, uint8_t *q, int max) {
	int len = 12;
	uint16_t id = (uint16_t)(arc4random() & 0xffff);
	memset(q, 0, 12);
	q[0] = (uint8_t)(id >> 8);
	q[1] = (uint8_t)id;
	q[2] = 0x01; /* recursion desired */
	q[5] = 1;    /* one question */
	const char *p = name;
	while (*p) {
		const char *dot = strchr(p, '.');
		size_t l = dot ? (size_t)(dot - p) : strlen(p);
		if (l == 0 || l > 63 || len + (int)l + 6 > max) return -1;
		q[len++] = (uint8_t)l;
		memcpy(q + len, p, l);
		len += (int)l;
		p += l;
		if (*p == '.') p++;
	}
	q[len++] = 0;
	q[len++] = (uint8_t)(type >> 8);
	q[len++] = (uint8_t)type;
	q[len++] = 0;
	q[len++] = 1; /* IN */
	return len;
}

static int skip_name(const uint8_t *m, int len, int off) {
	while (off < len) {
		uint8_t l = m[off];
		if ((l & 0xc0) == 0xc0) return off + 2;
		if (l == 0) return off + 1;
		off += l + 1;
	}
	return -1;
}

/* The addresses of TYPE (A or AAAA) in an answer; count, or -1 if the lookup failed. */
static int lookup(const char *name, int type, uint8_t (*out)[16], int max) {
	uint8_t q[300], a[1500];
	int qlen = make_query(name, type, q, sizeof q);
	if (qlen < 0) return -1;
	int alen = exchange(q, qlen, a, sizeof a);
	if (alen < 12 || (a[3] & 0x0f) != 0) return alen < 12 ? -1 : 0; /* rcode: no such name etc. */
	int qd = a[4] << 8 | a[5], an = a[6] << 8 | a[7], off = 12, n = 0;
	for (int i = 0; i < qd && off >= 0; i++) { off = skip_name(a, alen, off); if (off >= 0) off += 4; }
	for (int i = 0; i < an && off >= 0 && off + 10 <= alen; i++) {
		off = skip_name(a, alen, off);
		if (off < 0 || off + 10 > alen) break;
		int t = a[off] << 8 | a[off + 1], rdlen = a[off + 8] << 8 | a[off + 9];
		off += 10;
		if (off + rdlen > alen) break;
		if (t == type && n < max && rdlen == (type == T_A ? 4 : 16)) {
			memset(out[n], 0, 16);
			memcpy(out[n], a + off, (size_t)rdlen);
			n++;
		}
		off += rdlen;
	}
	return n;
}

static int send_all(int fd, const void *buf, size_t len) {
	const uint8_t *p = buf;
	while (len) {
		ssize_t w = write(fd, p, len);
		if (w <= 0) return -1;
		p += w;
		len -= (size_t)w;
	}
	return 0;
}
static void be32(int fd, uint32_t v) { v = htonl(v); send_all(fd, &v, 4); }
static void code(int fd, const char *c) { send_all(fd, c, 4); } /* "222" and its NUL */
static void failed(int fd, const void *data, uint32_t len) {
	code(fd, FAILED);
	be32(fd, len);
	if (len) send_all(fd, data, len);
}

static int service_port(const char *serv, int *port) {
	static const struct { const char *name; int port; } known[] = {
		{ "http", 80 }, { "https", 443 }, { "domain", 53 }, { "ftp", 21 }, { "ssh", 22 },
		{ "smtp", 25 }, { "imap", 143 }, { "imaps", 993 }, { "pop3", 110 }, { "ntp", 123 },
	};
	if (!serv) { *port = 0; return 0; }
	char *end;
	long v = strtol(serv, &end, 10);
	if (*serv && !*end && v >= 0 && v < 65536) { *port = (int)v; return 0; }
	for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
		if (!strcmp(serv, known[i].name)) { *port = known[i].port; return 0; }
	return -1;
}

/* Addresses of a host name: numeric, localhost, or looked up (A and AAAA as FAMILY asks). */
struct addr { int family; uint8_t a[16]; };

static int resolve(const char *host, int family, int passive, struct addr *out, int max, int *err) {
	int n = 0;
	struct addr x = { 0 };
	*err = 0;
	if (!host) {
		if (family != AF_INET6) { out[n].family = AF_INET; memset(out[n].a, 0, 16); if (!passive) { out[n].a[0] = 127; out[n].a[3] = 1; } n++; }
		if (family != AF_INET && n < max) { out[n].family = AF_INET6; memset(out[n].a, 0, 16); if (!passive) out[n].a[15] = 1; n++; }
		return n;
	}
	if (inet_pton(AF_INET, host, x.a) == 1) { if (family == AF_INET6) { *err = EAI_NONAME; return 0; } x.family = AF_INET; out[0] = x; return 1; }
	if (inet_pton(AF_INET6, host, x.a) == 1) { if (family == AF_INET) { *err = EAI_NONAME; return 0; } x.family = AF_INET6; out[0] = x; return 1; }
	if (!strcasecmp(host, "localhost") || !strcasecmp(host, "ip6-localhost")) return resolve(NULL, family, 0, out, max, err);
	uint8_t a[16][16];
	int failures = 0;
	if (family != AF_INET6) {
		int k = lookup(host, T_A, a, 16);
		if (k < 0) failures++;
		for (int i = 0; i < k && n < max; i++) { out[n].family = AF_INET; memcpy(out[n].a, a[i], 16); n++; }
	}
	if (family != AF_INET) {
		int k = lookup(host, T_AAAA, a, 16);
		if (k < 0) failures++;
		for (int i = 0; i < k && n < max; i++) { out[n].family = AF_INET6; memcpy(out[n].a, a[i], 16); n++; }
	}
	if (!n) *err = failures ? EAI_AGAIN : EAI_NODATA;
	return n;
}

static void getaddrinfo_cmd(int fd, char **argv) {
	const char *host = strcmp(argv[1], "^") ? argv[1] : NULL;
	const char *serv = strcmp(argv[2], "^") ? argv[2] : NULL;
	int flags = atoi(argv[3]), family = atoi(argv[4]), socktype = atoi(argv[5]), protocol = atoi(argv[6]);
	if (flags == -1) flags = 0;
	if (family == -1) family = AF_UNSPEC;
	if (socktype == -1) socktype = 0;
	if (protocol == -1) protocol = 0;
	int port, err;
	if (service_port(serv, &port) < 0) { int32_t rv = EAI_SERVICE; failed(fd, &rv, 4); return; }
	struct addr addrs[32];
	int n = resolve(host, family, flags & AI_PASSIVE, addrs, 32, &err);
	if (!n) { int32_t rv = err ? err : EAI_NODATA; failed(fd, &rv, 4); return; }
	static const struct { int type, proto; } kinds[] = { { SOCK_STREAM, IPPROTO_TCP }, { SOCK_DGRAM, IPPROTO_UDP } };
	code(fd, RESULT);
	int first = 1;
	for (int i = 0; i < n; i++) {
		for (int k = 0; k < 2; k++) {
			if (socktype && socktype != kinds[k].type) continue;
			be32(fd, 1);
			be32(fd, (uint32_t)flags);
			be32(fd, (uint32_t)addrs[i].family);
			be32(fd, (uint32_t)kinds[k].type);
			be32(fd, (uint32_t)(protocol ? protocol : kinds[k].proto));
			if (addrs[i].family == AF_INET) {
				struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
				memcpy(&sa.sin_addr, addrs[i].a, 4);
				be32(fd, sizeof sa);
				send_all(fd, &sa, sizeof sa);
			} else {
				struct sockaddr_in6 sa = { .sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port) };
				memcpy(&sa.sin6_addr, addrs[i].a, 16);
				be32(fd, sizeof sa);
				send_all(fd, &sa, sizeof sa);
			}
			if (first && (flags & AI_CANONNAME) && host) {
				be32(fd, (uint32_t)strlen(host) + 1);
				send_all(fd, host, strlen(host) + 1);
			} else {
				be32(fd, 0);
			}
			first = 0;
		}
	}
	be32(fd, 0);
}

static void gethostbyname_cmd(int fd, char **argv) {
	const char *name = argv[2];
	int family = atoi(argv[3]), err;
	if (family != AF_INET6) family = AF_INET;
	struct addr addrs[16];
	int n = resolve(name, family, 0, addrs, 16, &err);
	if (!n) { failed(fd, NULL, 0); return; }
	code(fd, RESULT);
	be32(fd, (uint32_t)strlen(name) + 1);
	send_all(fd, name, strlen(name) + 1);
	be32(fd, 0); /* no aliases */
	be32(fd, (uint32_t)family);
	be32(fd, family == AF_INET ? 4 : 16);
	for (int i = 0; i < n; i++) {
		be32(fd, 16);
		send_all(fd, addrs[i].a, 16);
	}
	be32(fd, 0);
}

static int b64_decode(const char *in, uint8_t *out, int max) {
	int n = 0, bits = 0;
	uint32_t acc = 0;
	for (; *in && *in != '='; in++) {
		const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		const char *p = strchr(t, *in);
		if (!p || !*p) return -1;
		acc = acc << 6 | (uint32_t)(p - t);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (n >= max) return -1;
			out[n++] = (uint8_t)(acc >> bits);
		}
	}
	return n;
}

/* resnsend NETID FLAGS BASE64QUERY: the raw answer (rcode, length, message). */
static void resnsend_cmd(int fd, char **argv) {
	uint8_t q[1024], a[4096];
	int qlen = b64_decode(argv[3], q, sizeof q);
	if (qlen < 12) { be32(fd, (uint32_t)-EINVAL); return; }
	int alen = exchange(q, qlen, a, sizeof a);
	if (alen < 0) { be32(fd, (uint32_t)-ETIMEDOUT); return; }
	be32(fd, a[3] & 0x0f);
	be32(fd, (uint32_t)alen);
	send_all(fd, a, (size_t)alen);
}

static void *client(void *arg) {
	int fd = (int)(intptr_t)arg;
	char buf[2048];
	size_t len = 0;
	struct timeval tv = { 5, 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	while (len < sizeof buf - 1) {
		ssize_t r = read(fd, buf + len, sizeof buf - 1 - len);
		if (r <= 0) break;
		len += (size_t)r;
		if (memchr(buf, 0, len)) break;
	}
	buf[len] = 0;
	char *argv[10], *save = NULL;
	int argc = 0;
	for (char *t = strtok_r(buf, " ", &save); t && argc < 10; t = strtok_r(NULL, " ", &save)) argv[argc++] = t;
	if (argc == 8 && !strcmp(argv[0], "getaddrinfo")) getaddrinfo_cmd(fd, argv);
	else if (argc == 4 && !strcmp(argv[0], "gethostbyname")) gethostbyname_cmd(fd, argv);
	else if (argc == 4 && !strcmp(argv[0], "resnsend")) resnsend_cmd(fd, argv);
	else if (argc == 2 && !strcmp(argv[0], "getdnsnetid")) { code(fd, RESULT); be32(fd, (uint32_t)strtoul(argv[1], NULL, 10)); }
	else if (argc >= 1 && !strcmp(argv[0], "gethostbyaddr")) failed(fd, NULL, 0);
	else if (argc >= 1) gdlog(GDLOG_WARN, "netd", "dnsproxyd: unsupported request %s (%d words)", argv[0], argc);
	close(fd);
	return NULL;
}

void dnsproxy_client(int fd) {
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &a, client, (void *)(intptr_t)fd) != 0) close(fd);
	pthread_attr_destroy(&a);
}
