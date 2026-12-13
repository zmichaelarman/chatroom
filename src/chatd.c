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

#define PORT "9034"

// changed all functions except main to static because they are only used in this file

// convert an ipv4 or ipv6 address to a string
static const char *inet_ntop2(void *addr, char *buf, size_t size)
{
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
static int get_listener_socket(void)
{
    int listener;
    int yes=1; // value that turns on the setsockopt() option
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

    for(p = ai; p != NULL; p = p->ai_next) {
        listener = socket(p->ai_family, p->ai_socktype,
                p->ai_protocol);
        if (listener < 0) {
            continue;
        }

        // let the server restart right away without "address already in use"
        // changed to check setsockopt() because a failure would silently break fast restarts
        if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes,
                sizeof(int)) == -1) {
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

// add a socket to the poll array, doubling the array when it is full
static void add_to_pfds(struct pollfd **pfds, int newfd, int *fd_count,
        int *fd_size)
{
    if (*fd_count == *fd_size) {
        *fd_size *= 2;
        *pfds = realloc(*pfds, sizeof(**pfds) * (*fd_size));
        // changed to exit if realloc() fails because a null pointer would crash the server
        // losing the old array on failure is fine because we exit
        if (*pfds == NULL) {
            perror("realloc");
            exit(1);
        }
    }

    (*pfds)[*fd_count].fd = newfd;
    (*pfds)[*fd_count].events = POLLIN; // report when there is data to read
    (*pfds)[*fd_count].revents = 0;

    (*fd_count)++;
}

// remove the socket at index i from the poll array
static void del_from_pfds(struct pollfd pfds[], int i, int *fd_count)
{
    // overwrite it with the last entry because order does not matter
    pfds[i] = pfds[*fd_count-1];

    (*fd_count)--;
}

// accept a new client and add it to the poll array
static void handle_new_connection(int listener, int *fd_count,
        int *fd_size, struct pollfd **pfds)
{
    struct sockaddr_storage remoteaddr; // big enough for an ipv4 or ipv6 address
    socklen_t addrlen;
    int newfd;
    char remote_ip[INET6_ADDRSTRLEN];

    addrlen = sizeof remoteaddr;
    newfd = accept(listener, (struct sockaddr *)&remoteaddr,
            &addrlen);

    if (newfd == -1) {
        perror("accept");
    } else {
        add_to_pfds(pfds, newfd, fd_count, fd_size);

        printf("chatd: new connection from %s on socket %d\n",
                inet_ntop2(&remoteaddr, remote_ip, sizeof remote_ip),
                newfd);
    }
}

// keep calling send() until the whole buffer is sent
static int sendall(int s, char *buf, int *len)
{
    int total = 0; // bytes sent so far
    int bytesleft = *len;
    int n;

    while(total < *len) {
        n = send(s, buf+total, bytesleft, 0);
        if (n == -1) { break; }
        total += n;
        bytesleft -= n;
    }

    *len = total; // tell the caller how many bytes were sent

    return n==-1?-1:0; // -1 on failure, 0 on success
}

// read from a client and send it to everyone else, or close it if it hung up
static void handle_client_data(int listener, int *fd_count,
        struct pollfd *pfds, int *pfd_i)
{
    char buf[256];

    int nbytes = recv(pfds[*pfd_i].fd, buf, sizeof buf, 0);

    int sender_fd = pfds[*pfd_i].fd;

    if (nbytes <= 0) { // error or the client closed the connection
        if (nbytes == 0) {
            printf("chatd: socket %d hung up\n", sender_fd);
        } else {
            perror("recv");
        }

        close(pfds[*pfd_i].fd);

        del_from_pfds(pfds, *pfd_i, fd_count);

        // step back so the loop checks the entry that was moved into this slot
        (*pfd_i)--;

    } else {
        printf("chatd: recv from fd %d: %.*s", sender_fd,
                nbytes, buf);
        // send to every socket except the listener and the sender
        for(int j = 0; j < *fd_count; j++) {
            int dest_fd = pfds[j].fd;

            if (dest_fd != listener && dest_fd != sender_fd) {
                // changed to sendall() because send() can send only part of the message
                int len = nbytes; // copy because sendall() overwrites len with the bytes sent
                if (sendall(dest_fd, buf, &len) == -1) {
                    perror("send");
                }
            }
        }
    }
}

// handle every socket that poll() marked as ready
static void process_connections(int listener, int *fd_count, int *fd_size,
        struct pollfd **pfds)
{
    for(int i = 0; i < *fd_count; i++) {
        if ((*pfds)[i].revents & (POLLIN | POLLHUP)) {
            if ((*pfds)[i].fd == listener) {
                handle_new_connection(listener, fd_count, fd_size,
                        pfds);
            } else {
                handle_client_data(listener, fd_count, *pfds, &i);
            }
        }
    }
}

// set up the listener, then handle events forever
int main(void)
{
    int listener;

    // start with room for 5 sockets; add_to_pfds() grows the array as needed
    int fd_size = 5;
    int fd_count = 0;
    struct pollfd *pfds = malloc(sizeof *pfds * fd_size);
    // changed to exit if malloc() fails because a null pointer would crash the server
    if (pfds == NULL) {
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

    fd_count = 1;

    puts("chatd: waiting for connections...");

    for(;;) {
        int poll_count = poll(pfds, fd_count, -1);

        if (poll_count == -1) {
            perror("poll");
            exit(1);
        }

        process_connections(listener, &fd_count, &fd_size, &pfds);
    }

    free(pfds);
}
