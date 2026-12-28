/*
 * gdshell (guest service) and gdsh (host client): a command channel into the running guest.
 * gdshell accepts connections on the socket init passes as ANDROID_SOCKET_gdshell, reads one
 * command line and runs it with /system/bin/sh -c, output on the connection. The socket lives in
 * the app's private directory, so only the app's user can connect.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include "gdshell.h"

int gdshell_main(void) {
	const char *v = getenv("ANDROID_SOCKET_gdshell");
	if (!v) return 1;
	int s = atoi(v);
	if (listen(s, 4) < 0) return 1;
	signal(SIGCHLD, SIG_IGN);
	for (;;) {
		int c = accept(s, NULL, NULL);
		if (c < 0) continue;
		if (fork() == 0) {
			close(s);
			char cmd[4096];
			size_t n = 0;
			while (n < sizeof cmd - 1) {
				ssize_t r = read(c, cmd + n, 1);
				if (r <= 0 || cmd[n] == '\n') break;
				n++;
			}
			cmd[n] = 0;
			dup2(c, 0);
			dup2(c, 1);
			dup2(c, 2);
			close(c);
			signal(SIGCHLD, SIG_DFL);
			execl("/system/bin/sh", "sh", "-c", cmd, (char *)NULL);
			_exit(127);
		}
		close(c);
	}
}

int gdsh_main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: gdsh SOCKET COMMAND... | gdsh SOCKET - (command on stdin)\n");
		return 2;
	}
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strncpy(a.sun_path, argv[1], sizeof a.sun_path - 1);
	if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
		perror("gdsh: connect");
		return 1;
	}
	if (argc == 3 && !strcmp(argv[2], "-")) {
		/* Command on stdin (one line). */
		char cmd[4096];
		size_t n = fread(cmd, 1, sizeof cmd - 2, stdin);
		while (n && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r')) n--;
		cmd[n++] = '\n';
		if (write(s, cmd, n) < 0) return 1;
	} else {
		for (int i = 2; i < argc; i++) dprintf(s, "%s%s", argv[i], i + 1 < argc ? " " : "\n");
	}
	shutdown(s, SHUT_WR);
	char buf[4096];
	ssize_t n;
	while ((n = read(s, buf, sizeof buf)) > 0) fwrite(buf, 1, (size_t)n, stdout);
	return 0;
}
