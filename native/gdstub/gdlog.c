/* Writes Android log records to the guest's /dev/socket/logdw (main buffer). */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>

#include "gdlog.h"

void gdlog(int prio, const char *tag, const char *fmt, ...) {
	static int fd = -1;
	if (fd < 0) {
		fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		strcpy(a.sun_path, "/dev/socket/logdw");
		if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
			close(fd);
			fd = -1;
			return;
		}
	}
	uint8_t buf[1024];
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	uint16_t tid = (uint16_t)syscall(__NR_gettid);
	uint32_t sec = (uint32_t)ts.tv_sec, nsec = (uint32_t)ts.tv_nsec;
	size_t n = 0;
	buf[n++] = 0; /* main log */
	memcpy(buf + n, &tid, 2); n += 2;
	memcpy(buf + n, &sec, 4); n += 4;
	memcpy(buf + n, &nsec, 4); n += 4;
	buf[n++] = (uint8_t)prio;
	size_t tl = strlen(tag) + 1;
	memcpy(buf + n, tag, tl); n += tl;
	va_list ap;
	va_start(ap, fmt);
	int m = vsnprintf((char *)buf + n, sizeof buf - n, fmt, ap);
	va_end(ap);
	if (m < 0) return;
	n += (size_t)m < sizeof buf - n ? (size_t)m + 1 : sizeof buf - n;
	send(fd, buf, n, MSG_DONTWAIT);
}
