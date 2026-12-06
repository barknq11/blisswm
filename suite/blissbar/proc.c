#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bar.h"

/* Shell jobs in the background: a script's output is collected through a
 * pipe the main loop polls, and handed over with its exit status when the
 * pipe closes. For nmcli, which can take seconds. The bar ignores SIGCHLD
 * (nothing waits), so the status comes back as the script's last line. */

struct proc {
	int fd;
	char *out;
	size_t len, cap;
	proc_done done;
	void *data;
};

static struct proc procs[MAX_PROCS] = {
	{.fd = -1}, {.fd = -1}, {.fd = -1}, {.fd = -1},
};

bool proc_run(const char *script, const char *const args[], proc_done done, void *data) {
	struct proc *p = NULL;
	for (int i = 0; i < MAX_PROCS && !p; i++)
		if (procs[i].fd < 0)
			p = &procs[i];
	if (!p)
		return false;
	int fds[2];
	if (pipe(fds) < 0)
		return false;
	const char *argv[16] = {"sh", "-c", "( eval \"$BLISSBAR_SCRIPT\" ); echo \"@status $?\"",
		"sh"};
	int n = 4;
	for (int i = 0; args && args[i] && n < 15; i++)
		argv[n++] = args[i];
	argv[n] = NULL;
	pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return false;
	}
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		dup2(fds[1], STDOUT_FILENO);
		int null = open("/dev/null", O_RDWR);
		if (null >= 0) {
			dup2(null, STDIN_FILENO);
			dup2(null, STDERR_FILENO);
		}
		close(fds[0]);
		close(fds[1]);
		setenv("BLISSBAR_SCRIPT", script, 1);
		execvp("sh", (char *const *)argv);
		_exit(127);
	}
	close(fds[1]);
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	*p = (struct proc){.fd = fds[0], .done = done, .data = data};
	return true;
}

int proc_fd(int slot) {
	return procs[slot].fd;
}

void proc_readable(int slot) {
	struct proc *p = &procs[slot];
	for (;;) {
		if (p->len + 4096 + 1 > p->cap) {
			size_t cap = p->cap ? p->cap * 2 : 8192;
			char *grown = realloc(p->out, cap);
			if (!grown)
				break;
			p->out = grown;
			p->cap = cap;
		}
		ssize_t n = read(p->fd, p->out + p->len, 4096);
		if (n > 0) {
			p->len += n;
			continue;
		}
		if (n < 0)
			return; /* EAGAIN: more later */
		break;      /* EOF */
	}
	close(p->fd);
	p->fd = -1;
	char *out = p->out ? p->out : strdup("");
	out[p->len] = '\0';
	/* The last line is "@status N" */
	int status = -1;
	char *mark = strstr(out, "@status ");
	char *last = NULL;
	while (mark) {
		last = mark;
		mark = strstr(mark + 1, "@status ");
	}
	if (last) {
		status = atoi(last + 8);
		*last = '\0';
	}
	proc_done done = p->done;
	void *data = p->data;
	*p = (struct proc){.fd = -1};
	if (done)
		done(status, out, data);
	free(out);
}
