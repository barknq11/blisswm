#ifndef BLISS_IPC_H
#define BLISS_IPC_H

#include "json.h"

/* Talking to blisswm from the suite: one-shot requests, and an event stream */

/* The socket path, or NULL when blisswm isn't running */
char *bliss_socket_path(void);

/* Send one command line and return the parsed reply ({"ok":..., "result":...}),
 * or NULL. Blocks, but blisswm answers in microseconds. */
struct json *bliss_request(const char *command);

/* Fire and forget: send a command without waiting for the reply */
void bliss_command(const char *command);

/* Open a subscription; returns a non-blocking fd, or -1. Feed it to
 * bliss_read_events whenever it's readable. */
int bliss_subscribe(const char *events);

/* Read what's available and call handle() for each complete event line.
 * Returns false once blisswm has hung up. */
struct bliss_events {
	char buf[65536];
	size_t len;
};
bool bliss_read_events(int fd, struct bliss_events *ev,
	void (*handle)(struct json *event, void *data), void *data);

#endif
