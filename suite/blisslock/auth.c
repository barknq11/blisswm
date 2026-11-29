#define _GNU_SOURCE
#include <pthread.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

#include "lock.h"

/* Checking the password with PAM. pam_authenticate can take seconds (it
 * waits a while after a wrong password, on purpose), so it runs on its own
 * thread and the lock screen keeps drawing. The password lives in locked
 * memory and is wiped as soon as PAM is done with it.
 *
 * The PAM service is blisslock (installed to /etc/pam.d by make install),
 * else swaylock's, else login's. Test builds (BLISSLOCK_TEST) skip PAM and
 * accept "blisstest", so the unlock path can be tested without a real
 * password. */

static int result_fd = -1;
static bool result_ok;
static char *secret; /* the copy the thread checks */
static pthread_t thread;

#ifndef BLISSLOCK_TEST
static int conversation(int n, const struct pam_message **msgs, struct pam_response **out,
		void *data) {
	struct pam_response *replies = calloc(n, sizeof(*replies));
	if (!replies)
		return PAM_BUF_ERR;
	for (int i = 0; i < n; i++) {
		int style = msgs[i]->msg_style;
		if (style == PAM_PROMPT_ECHO_OFF || style == PAM_PROMPT_ECHO_ON) {
			replies[i].resp = strdup(secret);
			if (!replies[i].resp) {
				for (int j = 0; j < i; j++)
					free(replies[j].resp);
				free(replies);
				return PAM_BUF_ERR;
			}
		}
	}
	*out = replies;
	return PAM_SUCCESS;
}

static const char *service(void) {
	if (access("/etc/pam.d/blisslock", F_OK) == 0)
		return "blisslock";
	if (access("/etc/pam.d/swaylock", F_OK) == 0)
		return "swaylock";
	return "login";
}
#endif

static void *check(void *data) {
	bool ok = false;
#ifdef BLISSLOCK_TEST
	ok = !strcmp(secret, "blisstest");
	sleep(1); /* PAM takes a moment too */
#else
	struct passwd *pw = getpwuid(getuid());
	struct pam_conv conv = {conversation, NULL};
	pam_handle_t *pam = NULL;
	if (pw && pam_start(service(), pw->pw_name, &conv, &pam) == PAM_SUCCESS) {
		ok = pam_authenticate(pam, 0) == PAM_SUCCESS;
		pam_end(pam, PAM_SUCCESS);
	}
#endif
	explicit_bzero(secret, MAX_PASSWORD);
	result_ok = ok;
	uint64_t one = 1;
	if (write(result_fd, &one, sizeof(one)) < 0) {
		/* the main loop is gone */
	}
	return NULL;
}

int auth_init(void) {
	secret = malloc(MAX_PASSWORD);
	if (secret) {
		mlock(secret, MAX_PASSWORD);
		memset(secret, 0, MAX_PASSWORD);
	}
	result_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	return result_fd;
}

void auth_start(const char *password) {
	if (!secret)
		return;
	snprintf(secret, MAX_PASSWORD, "%s", password);
	if (pthread_create(&thread, NULL, check, NULL) != 0) {
		explicit_bzero(secret, MAX_PASSWORD);
		result_ok = false;
		uint64_t one = 1;
		if (write(result_fd, &one, sizeof(one)) < 0) {
			/* nothing to do */
		}
		return;
	}
	pthread_detach(thread);
}

bool auth_result(bool *ok) {
	uint64_t n;
	if (read(result_fd, &n, sizeof(n)) <= 0)
		return false;
	*ok = result_ok;
	return true;
}
