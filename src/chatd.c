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
#include <fcntl.h>
#include <ctype.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#define PORT "9034"
#define CERT_FILE "cert.pem" // made by "make cert"
#define KEY_FILE "key.pem"
#define MAX_OUTPUT_BYTES (1024 * 1024) // unsent bytes a client can fall behind before it is dropped
#define MAX_LINE_BYTES 1024            // longest line a client can send, including its '\n'
#define MAX_NICK_LEN 20

// state for one client; clients[i] goes with pfds[i]
struct client {
	SSL *ssl;           // the tls connection on top of the socket
	int handshake_done; // nothing is read or sent until the tls handshake is done
	char *out;          // bytes still waiting to be sent
	size_t out_len;
	char in[MAX_LINE_BYTES]; // received bytes waiting for the rest of their line
	size_t in_len;
	char nick[MAX_NICK_LEN + 1]; // empty until the client picks one
	int closing;                 // set to remove the client after the current pass over the arrays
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
	int no = 0;  // value that turns it off
	int rv;

	struct addrinfo hints, *ai, *p;

	// look up the local address to bind to
	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET6; // ipv6, which also takes ipv4 clients (see IPV6_V6ONLY below)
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

		// accept ipv4 clients on this ipv6 socket too
		if (setsockopt(listener, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof no) == -1) {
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
static void add_client(struct pollfd **pfds, struct client **clients, int newfd, SSL *ssl,
                       int *fd_count, int *fd_size) {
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

	(*clients)[*fd_count].ssl = ssl;
	(*clients)[*fd_count].handshake_done = 0;
	(*clients)[*fd_count].out = NULL;
	(*clients)[*fd_count].out_len = 0;
	(*clients)[*fd_count].in_len = 0;
	(*clients)[*fd_count].nick[0] = '\0';
	(*clients)[*fd_count].closing = 0;

	(*fd_count)++;
}

// close the client at index i and remove it from both arrays
static void remove_client(struct pollfd pfds[], struct client clients[], int i, int *fd_count) {
	// tell the client the connection is ending; on a non-blocking socket this is a best effort
	if (clients[i].handshake_done) {
		SSL_shutdown(clients[i].ssl);
		ERR_clear_error(); // it fails harmlessly if the connection is already broken
	}
	SSL_free(clients[i].ssl);
	close(pfds[i].fd);
	free(clients[i].out);

	// overwrite it with the last entry because order does not matter
	pfds[i] = pfds[*fd_count - 1];
	clients[i] = clients[*fd_count - 1];

	(*fd_count)--;
}

// add a string to a client's queue and ask poll() to report when the socket can take it
static void queue_output(struct pollfd *pfd, struct client *c, const char *text) {
	size_t len = strlen(text);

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

	memcpy(out + c->out_len, text, len);
	c->out = out;
	c->out_len += len;

	pfd->events = POLLIN | POLLOUT;
}

// queue a message for every client with a nickname except the one at index skip
static void broadcast(int fd_count, struct pollfd pfds[], struct client clients[], int skip,
                      const char *msg) {
	// checking for a nickname also skips the listener in slot 0
	for (int j = 0; j < fd_count; j++) {
		if (j != skip && clients[j].nick[0] != '\0') {
			queue_output(&pfds[j], &clients[j], msg);
		}
	}
}

// accept a new client and add it to the poll and client arrays
static void handle_new_connection(int listener, SSL_CTX *ctx, int *fd_count, int *fd_size,
                                  struct pollfd **pfds, struct client **clients) {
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

	// the handshake happens later in continue_handshake(), as data arrives
	SSL *ssl = SSL_new(ctx);
	if (ssl == NULL || SSL_set_fd(ssl, newfd) != 1) {
		ERR_print_errors_fp(stderr);
		SSL_free(ssl);
		close(newfd);
		return;
	}
	SSL_set_accept_state(ssl);

	add_client(pfds, clients, newfd, ssl, fd_count, fd_size);

	printf("chatd: new connection from %s on socket %d\n",
	       inet_ntop2(&remoteaddr, remote_ip, sizeof remote_ip), newfd);
}

// move the tls handshake forward; once it is done, ask for a nickname
// return -1 if the client should be closed
static int continue_handshake(struct pollfd *pfd, struct client *c) {
	int ret = SSL_do_handshake(c->ssl);

	if (ret == 1) {
		printf("chatd: socket %d is using %s with %s\n", pfd->fd, SSL_get_version(c->ssl),
		       SSL_get_cipher(c->ssl));
		c->handshake_done = 1;
		pfd->events = POLLIN;
		queue_output(pfd, c, "* enter a nickname:\n");
		return 0;
	}

	// wait for whatever the handshake needs next; asking for only that keeps poll() from spinning
	int err = SSL_get_error(c->ssl, ret);
	if (err == SSL_ERROR_WANT_READ) {
		pfd->events = POLLIN;
		return 0;
	}
	if (err == SSL_ERROR_WANT_WRITE) {
		pfd->events = POLLOUT;
		return 0;
	}

	printf("chatd: socket %d dropped: tls handshake failed\n", pfd->fd);
	ERR_print_errors_fp(stderr);
	return -1;
}

// send as much queued data as the socket will take; return -1 if the client should be closed
static int send_output(struct pollfd *pfd, struct client *c) {
	// partial write mode (set in main) lets this send part of the queue, like send()
	int n = SSL_write(c->ssl, c->out, (int)c->out_len);

	if (n <= 0) {
		int err = SSL_get_error(c->ssl, n);
		if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
			return 0; // the socket is full again, so wait for the next POLLOUT
		}
		printf("chatd: socket %d dropped: tls write failed\n", pfd->fd);
		ERR_print_errors_fp(stderr);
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

// nicknames are 1-20 letters, digits, '_' or '-', so one can never look like a server line
static int valid_nick(const char *s) {
	size_t len = strlen(s);
	if (len == 0 || len > MAX_NICK_LEN) {
		return 0;
	}

	for (size_t k = 0; k < len; k++) {
		// the cast keeps isalnum() defined for bytes above 127
		if (!isalnum((unsigned char)s[k]) && s[k] != '_' && s[k] != '-') {
			return 0;
		}
	}
	return 1;
}

static int nick_taken(int fd_count, struct client clients[], const char *nick) {
	for (int j = 0; j < fd_count; j++) {
		if (strcmp(clients[j].nick, nick) == 0) {
			return 1;
		}
	}
	return 0;
}

// set the nickname of the client at index i, from its first line or from /nick
static void choose_nick(int fd_count, struct pollfd pfds[], struct client clients[], int i,
                        const char *name) {
	if (!valid_nick(name)) {
		queue_output(&pfds[i], &clients[i],
		             "* nicknames are 1-20 characters: letters, digits, _ or -\n");
		return;
	}
	if (nick_taken(fd_count, clients, name)) {
		queue_output(&pfds[i], &clients[i], "* that nickname is taken\n");
		return;
	}

	// build the notice before the old nickname is overwritten
	// the longer format without %s, plus two nicknames
	char notice[sizeof "*  is now \n" + 2 * MAX_NICK_LEN];
	if (clients[i].nick[0] == '\0') {
		snprintf(notice, sizeof notice, "* %s joined\n", name);
	} else {
		snprintf(notice, sizeof notice, "* %s is now %s\n", clients[i].nick, name);
	}

	strcpy(clients[i].nick, name); // fits because valid_nick() checked the length
	printf("chatd: socket %d is now %s\n", pfds[i].fd, name);

	char reply[sizeof "* you are now \n" + MAX_NICK_LEN];
	snprintf(reply, sizeof reply, "* you are now %s\n", name);
	queue_output(&pfds[i], &clients[i], reply);
	broadcast(fd_count, pfds, clients, i, notice);
}

// handle a line starting with '/' from a client that has a nickname
static void handle_command(int fd_count, struct pollfd pfds[], struct client clients[], int i,
                           char *line) {
	// split "/command argument" at the first space
	char *arg = strchr(line, ' ');
	if (arg != NULL) {
		*arg++ = '\0';
	} else {
		arg = "";
	}

	if (strcmp(line, "/nick") == 0) {
		choose_nick(fd_count, pfds, clients, i, arg);
	} else if (strcmp(line, "/who") == 0) {
		// queued one piece at a time, because the list has no fixed size
		queue_output(&pfds[i], &clients[i], "* online:");
		const char *sep = " ";
		for (int j = 0; j < fd_count; j++) {
			if (clients[j].nick[0] != '\0') {
				queue_output(&pfds[i], &clients[i], sep);
				queue_output(&pfds[i], &clients[i], clients[j].nick);
				sep = ", ";
			}
		}
		queue_output(&pfds[i], &clients[i], "\n");
	} else if (strcmp(line, "/quit") == 0) {
		printf("chatd: socket %d quit\n", pfds[i].fd);
		clients[i].closing = 1; // the removal loop sends the leave notice
	} else {
		char reply[sizeof "* unknown command: \n" + MAX_LINE_BYTES];
		snprintf(reply, sizeof reply, "* unknown command: %s\n", line);
		queue_output(&pfds[i], &clients[i], reply);
	}
}

// handle one complete line (given without its '\n') from the client at index i
static void handle_line(int fd_count, struct pollfd pfds[], struct client clients[], int i,
                        char *line, size_t len) {
	if (len > 0 && line[len - 1] == '\r') {
		len--; // telnet ends lines with "\r\n"
	}
	if (len == 0) {
		return; // ignore empty lines
	}
	line[len] = '\0'; // make it a C string, replacing the '\r' or '\n'

	if (clients[i].nick[0] == '\0') {
		choose_nick(fd_count, pfds, clients, i, line);
		return;
	}
	if (line[0] == '/') {
		handle_command(fd_count, pfds, clients, i, line);
		return;
	}

	// "<nick>: <text>\n" plus the '\0'; the text and its '\n' fit in MAX_LINE_BYTES
	char msg[MAX_NICK_LEN + 2 + MAX_LINE_BYTES + 1];
	snprintf(msg, sizeof msg, "%s: %s\n", clients[i].nick, line);
	printf("chatd: %s", msg);
	broadcast(fd_count, pfds, clients, i, msg);
}

// read from a client and handle every complete line; return -1 if the client should be closed
static int handle_client_data(int fd_count, struct pollfd pfds[], struct client clients[], int i) {
	struct client *c = &clients[i];
	int sender_fd = pfds[i].fd;

	// openssl reads a whole record (up to 16 KB) at once, but this takes at most 1 KB, so keep
	// reading while openssl holds bytes that poll() can't see
	do {
		// read into the space after any unfinished line from last time
		int nbytes = SSL_read(c->ssl, c->in + c->in_len, MAX_LINE_BYTES - c->in_len);

		if (nbytes <= 0) {
			int err = SSL_get_error(c->ssl, nbytes);
			if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
				return 0; // no complete record yet, which is fine on a non-blocking socket
			}
			if (err == SSL_ERROR_ZERO_RETURN) {
				printf("chatd: socket %d hung up\n", sender_fd);
			} else {
				printf("chatd: socket %d dropped: tls read failed\n", sender_fd);
				ERR_print_errors_fp(stderr);
			}
			return -1;
		}

		c->in_len += nbytes;

		char *start = c->in;
		char *newline;
		// stop early after /quit so no later line gets through
		while (!c->closing && (newline = memchr(start, '\n', c->in + c->in_len - start)) != NULL) {
			handle_line(fd_count, pfds, clients, i, start, newline - start);
			start = newline + 1;
		}

		// move the unfinished line, if any, to the front for the next read
		c->in_len -= start - c->in;
		memmove(c->in, start, c->in_len);

		// a full buffer with no '\n' means the line is too long
		if (c->in_len == MAX_LINE_BYTES) {
			printf("chatd: socket %d dropped: line too long\n", sender_fd);
			return -1;
		}
	} while (!c->closing && SSL_has_pending(c->ssl));

	return 0;
}

// handle every socket that poll() marked as ready
static void process_connections(int listener, SSL_CTX *ctx, int *fd_count, int *fd_size,
                                struct pollfd **pfds, struct client **clients) {
	for (int i = 0; i < *fd_count; i++) {
		short revents = (*pfds)[i].revents;
		int status = 0; // -1 means close this client

		if ((*pfds)[i].fd == listener) {
			if (revents & POLLIN) {
				handle_new_connection(listener, ctx, fd_count, fd_size, pfds, clients);
			}
			continue;
		}

		if ((*clients)[i].closing) {
			continue; // already marked for removal, so nothing more is read or sent
		}

		if (!(*clients)[i].handshake_done) {
			if (revents != 0) {
				status = continue_handshake(&(*pfds)[i], &(*clients)[i]);
			}
		} else {
			if (revents & (POLLIN | POLLHUP)) {
				status = handle_client_data(*fd_count, *pfds, *clients, i);
			}
			if (status == 0 && (revents & POLLOUT)) {
				status = send_output(&(*pfds)[i], &(*clients)[i]);
			}
		}

		if (status == -1) {
			(*clients)[i].closing = 1;
		}
	}

	// remove clients only after the loop above, because removing one moves another into its slot
	for (int i = 0; i < *fd_count; i++) {
		if ((*clients)[i].closing) {
			// tell the others now, because remove_client() moves another client into this slot
			if ((*clients)[i].nick[0] != '\0') {
				char notice[sizeof "*  left\n" + MAX_NICK_LEN];
				snprintf(notice, sizeof notice, "* %s left\n", (*clients)[i].nick);
				broadcast(*fd_count, *pfds, *clients, i, notice);
			}
			remove_client(*pfds, *clients, i, fd_count);
			// start over: the moved entry needs checking, and the notice may have dropped
			// a client that was too slow at an index already passed
			i = -1;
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

	// one tls setup shared by every client
	SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
	if (ctx == NULL || SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
	    SSL_CTX_use_certificate_chain_file(ctx, CERT_FILE) != 1 ||
	    SSL_CTX_use_PrivateKey_file(ctx, KEY_FILE, SSL_FILETYPE_PEM) != 1) {
		ERR_print_errors_fp(stderr);
		fprintf(stderr, "chatd: can't set up tls with %s and %s (make cert)\n", CERT_FILE,
		        KEY_FILE);
		exit(1);
	}
	// treat a client closing without a tls goodbye (like ctrl-c) as a normal hang-up
	SSL_CTX_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
	// let SSL_write() send part of the queue, and allow the queue to move between calls
	SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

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

		process_connections(listener, ctx, &fd_count, &fd_size, &pfds, &clients);
	}

	SSL_CTX_free(ctx);
	free(pfds);
	free(clients);
}
