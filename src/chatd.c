/*
 * poll() chat server designed to be built upon for more features
 * current version: user(s) connect with telnet or nc.
 * Everything a user sends forwarded to every other connected user.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>

#define PORT "9034"
#define MAX_OUTPUT_BYTES (1024 * 1024) // unsent bytes a client can fall behind before it is dropped
#define MAX_LINE_BYTES 1024            // longest line a client can send, including its '\n'

// state for one client; clients[i] goes with pfds[i]
struct client {
	char *out; // bytes still waiting to be sent
	size_t out_len;
	char in[MAX_LINE_BYTES]; // received bytes waiting for the rest of their line
	size_t in_len;
	int closing; // set to remove the client after the current pass over the arrays
};

// changed all functions except main to static because they are only used in this file

// convert an ipv4 or ipv6 address to a string
static const char *inet_ntop2(void *addr, char *buf, size_t size) {
	struct sockaddr_storage *sas = addr;
	struct sockaddr_in *sa4;
	struct sockaddr_in6 *sa6;
	void *src;

	switch (sas->ss_family) {
	case AF_INET:
		sa4 = addr;
		src = &(sa4->sin_addr);
		break;
	case AF_INET6:
		sa6 = addr;
		src = &(sa6->sin6_addr);
		break;
	default:
		return NULL;
	}

	return inet_ntop(sas->ss_family, src, buf, size);
}

// return a listening socket, or -1 on failure
static int get_listener_socket(void) {
	int listener;
	int yes = 1; // value that turns on the setsockopt() option
	int rv;

	struct addrinfo hints, *ai, *p;

	// look up the local address to bind to
	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;
	if ((rv = getaddrinfo(NULL, PORT, &hints, &ai)) != 0) {
		// changed prefix to chatd: in all log lines because that is this program's name
		fprintf(stderr, "chatd: %s\n", gai_strerror(rv));
		exit(1);
	}

	for (p = ai; p != NULL; p = p->ai_next) {
		listener = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
		if (listener < 0) {
			continue;
		}

		// let the server restart right away without "address already in use"
		// changed to check setsockopt() because a failure would silently break fast restarts
		if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(int)) == -1) {
			perror("setsockopt");
			exit(1);
		}

		if (bind(listener, p->ai_addr, p->ai_addrlen) < 0) {
			close(listener);
			continue;
		}

		break;
	}

	// changed to free the list before the check so it is also freed when nothing binds
	freeaddrinfo(ai);

	// no address could be bound
	if (p == NULL) {
		return -1;
	}

	if (listen(listener, 10) == -1) {
		return -1;
	}

	return listener;
}

// add a client to the poll and client arrays, doubling both when they are full
static void add_client(struct pollfd **pfds, struct client **clients, int newfd, int *fd_count,
                       int *fd_size) {
	if (*fd_count == *fd_size) {
		*fd_size *= 2;
		*pfds = realloc(*pfds, sizeof(**pfds) * (*fd_size));
		*clients = realloc(*clients, sizeof(**clients) * (*fd_size));
		// changed to exit if realloc() fails because a null pointer would crash the server
		// losing the old array on failure is fine because we exit
		if (*pfds == NULL || *clients == NULL) {
			perror("realloc");
			exit(1);
		}
	}

	(*pfds)[*fd_count].fd = newfd;
	(*pfds)[*fd_count].events = POLLIN; // report when there is data to read
	(*pfds)[*fd_count].revents = 0;

	(*clients)[*fd_count].out = NULL;
	(*clients)[*fd_count].out_len = 0;
	(*clients)[*fd_count].in_len = 0;
	(*clients)[*fd_count].closing = 0;

	(*fd_count)++;
}

// close the client at index i and remove it from both arrays
static void remove_client(struct pollfd pfds[], struct client clients[], int i, int *fd_count) {
	close(pfds[i].fd);
	free(clients[i].out);

	// overwrite it with the last entry because order does not matter
	pfds[i] = pfds[*fd_count - 1];
	clients[i] = clients[*fd_count - 1];

	(*fd_count)--;
}

// accept a new client and add it to the poll and client arrays
static void handle_new_connection(int listener, int *fd_count, int *fd_size, struct pollfd **pfds,
                                  struct client **clients) {
	struct sockaddr_storage remoteaddr; // big enough for an ipv4 or ipv6 address
	socklen_t addrlen;
	int newfd;
	char remote_ip[INET6_ADDRSTRLEN];

	addrlen = sizeof remoteaddr;
	newfd = accept(listener, (struct sockaddr *)&remoteaddr, &addrlen);

	if (newfd == -1) {
		perror("accept");
		return;
	}

	// non-blocking so a client that stops reading can never make the server wait
	if (fcntl(newfd, F_SETFL, O_NONBLOCK) == -1) {
		perror("fcntl");
		close(newfd);
		return;
	}

	add_client(pfds, clients, newfd, fd_count, fd_size);

	printf("chatd: new connection from %s on socket %d\n",
	       inet_ntop2(&remoteaddr, remote_ip, sizeof remote_ip), newfd);
}

// add bytes to a client's queue and ask poll() to report when the socket can take them
static void queue_output(struct pollfd *pfd, struct client *c, const char *buf, size_t len) {
	// nothing more goes to a client that is being removed
	if (c->closing) {
		return;
	}

	// drop a client this far behind so it can't use up the server's memory
	if (c->out_len + len > MAX_OUTPUT_BYTES) {
		printf("chatd: socket %d dropped: too slow\n", pfd->fd);
		c->closing = 1;
		return;
	}

	char *out = realloc(c->out, c->out_len + len);
	if (out == NULL) {
		perror("realloc");
		exit(1);
	}

	memcpy(out + c->out_len, buf, len);
	c->out = out;
	c->out_len += len;

	pfd->events = POLLIN | POLLOUT;
}

// send as much queued data as the socket will take; return -1 if the client should be closed
static int send_output(struct pollfd *pfd, struct client *c) {
	ssize_t n = send(pfd->fd, c->out, c->out_len, 0);

	if (n == -1) {
		if (errno == EAGAIN) {
			return 0; // the socket is full again, so wait for the next POLLOUT
		}
		perror("send");
		return -1;
	}

	// drop the sent bytes by moving the rest to the front
	memmove(c->out, c->out + n, c->out_len - n);
	c->out_len -= n;

	// stop asking for POLLOUT once empty, or poll() would return right away forever
	if (c->out_len == 0) {
		pfd->events = POLLIN;
	}

	return 0;
}

// queue one line (given without its '\n') for every client except the sender
static void broadcast_line(int listener, int fd_count, struct pollfd pfds[],
                           struct client clients[], int sender, char *line, size_t len) {
	if (len > 0 && line[len - 1] == '\r') {
		len--; // telnet ends lines with "\r\n"
	}
	if (len == 0) {
		return; // ignore empty lines
	}

	line[len] = '\n'; // end the line with just '\n', replacing any '\r'
	printf("chatd: recv from fd %d: %.*s", pfds[sender].fd, (int)len + 1, line);

	for (int j = 0; j < fd_count; j++) {
		if (j != sender && pfds[j].fd != listener) {
			queue_output(&pfds[j], &clients[j], line, len + 1);
		}
	}
}

// read from a client and broadcast every complete line; return -1 if the client should be closed
static int handle_client_data(int listener, int fd_count, struct pollfd pfds[],
                              struct client clients[], int i) {
	struct client *c = &clients[i];
	int sender_fd = pfds[i].fd;

	// read into the space after any unfinished line from last time
	int nbytes = recv(sender_fd, c->in + c->in_len, MAX_LINE_BYTES - c->in_len, 0);

	if (nbytes == -1 && errno == EAGAIN) {
		return 0; // nothing to read after all, which is fine on a non-blocking socket
	}

	if (nbytes <= 0) { // error or the client closed the connection
		if (nbytes == 0) {
			printf("chatd: socket %d hung up\n", sender_fd);
		} else {
			perror("recv");
		}
		return -1;
	}

	c->in_len += nbytes;

	char *start = c->in;
	char *newline;
	while ((newline = memchr(start, '\n', c->in + c->in_len - start)) != NULL) {
		broadcast_line(listener, fd_count, pfds, clients, i, start, newline - start);
		start = newline + 1;
	}

	// move the unfinished line, if any, to the front for the next recv()
	c->in_len -= start - c->in;
	memmove(c->in, start, c->in_len);

	// a full buffer with no '\n' means the line is too long
	if (c->in_len == MAX_LINE_BYTES) {
		printf("chatd: socket %d dropped: line too long\n", sender_fd);
		return -1;
	}

	return 0;
}

// handle every socket that poll() marked as ready
static void process_connections(int listener, int *fd_count, int *fd_size, struct pollfd **pfds,
                                struct client **clients) {
	for (int i = 0; i < *fd_count; i++) {
		short revents = (*pfds)[i].revents;
		int status = 0; // -1 means close this client

		if ((*pfds)[i].fd == listener) {
			if (revents & POLLIN) {
				handle_new_connection(listener, fd_count, fd_size, pfds, clients);
			}
			continue;
		}

		if ((*clients)[i].closing) {
			continue; // already marked for removal, so nothing more is read or sent
		}

		if (revents & (POLLIN | POLLHUP)) {
			status = handle_client_data(listener, *fd_count, *pfds, *clients, i);
		}
		if (status == 0 && (revents & POLLOUT)) {
			status = send_output(&(*pfds)[i], &(*clients)[i]);
		}

		if (status == -1) {
			(*clients)[i].closing = 1;
		}
	}

	// remove clients only after the loop above, because removing one moves another into its slot
	for (int i = 0; i < *fd_count; i++) {
		if ((*clients)[i].closing) {
			remove_client(*pfds, *clients, i, fd_count);
			// step back so the loop checks the entry that was moved into this slot
			i--;
		}
	}
}

// set up the listener, then handle events forever
int main(void) {
	int listener;

	// changed to ignore SIGPIPE because sending to a client that just hung up would kill the server
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		perror("signal");
		exit(1);
	}

	// start with room for 5 sockets; add_client() grows the arrays as needed
	int fd_size = 5;
	int fd_count = 0;
	struct pollfd *pfds = malloc(sizeof *pfds * fd_size);
	struct client *clients = malloc(sizeof *clients * fd_size);
	// changed to exit if malloc() fails because a null pointer would crash the server
	if (pfds == NULL || clients == NULL) {
		perror("malloc");
		exit(1);
	}

	listener = get_listener_socket();

	if (listener == -1) {
		fprintf(stderr, "error getting listening socket\n");
		exit(1);
	}

	// the listener goes in slot 0 and reports when a client is connecting
	pfds[0].fd = listener;
	pfds[0].events = POLLIN;
	// slot 0 is not a client, so its client entry stays empty
	memset(&clients[0], 0, sizeof clients[0]);

	fd_count = 1;

	puts("chatd: waiting for connections...");

	for (;;) {
		int poll_count = poll(pfds, fd_count, -1);

		if (poll_count == -1) {
			perror("poll");
			exit(1);
		}

		process_connections(listener, &fd_count, &fd_size, &pfds, &clients);
	}

	free(pfds);
	free(clients);
}
