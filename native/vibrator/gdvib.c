#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "gdvib.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int sock = -1;

static int connect_host(void) {
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path, "/dev/gdinput");
	if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof a) == 0) return s;
	if (s >= 0) close(s);
	return -1;
}

void gdvib_send(unsigned int ms) {
	char line[32];
	int n = snprintf(line, sizeof line, "vibrate %u\n", ms);
	pthread_mutex_lock(&lock);
	for (int attempt = 0; attempt < 2; attempt++) {
		if (sock < 0) sock = connect_host();
		if (sock < 0) break;
		if (send(sock, line, (size_t)n, MSG_NOSIGNAL) == n) break;
		close(sock);
		sock = -1;
	}
	pthread_mutex_unlock(&lock);
}
