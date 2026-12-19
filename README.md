# chatroom

*currently the server is NOT encrypted but I should be finished doing so very soon*

A small chat server in C.
Whatever one person types shows up for everyone else.

I am working on this project to apply myself in network programming.
This project is inspired by the project `pollserver.c` from the book I read:
[Beej's Guide to Network Programming](https://beej.us/guide/bgnet/), with a few small changes
(listed below). I'll be building on it from here to turn it into my own encrypted group chat.

## Install

You need a C compiler and `make`. Linux or macOS both work.

```sh
git clone https://github.com/zmichaelarman/chatroom
cd chatroom
make
```

The Makefile uses `gcc-16`. to use a different compiler, edit the Makefile or do this:

```sh
make CC=gcc     # or CC=clang
```

`make clean` to delete exec 

## Try it yourself

Open four terminals: one for the server and three for "users".

1. Terminal 1: `./chatd`
2. Terminals 2 to 4: `nc localhost 9034`
3. Type something in one of them. It pops up in the other two, but not in your own.
4. Hit Ctrl-C in one of the clients. The server says it hung up, and everyone else keeps
   chatting.

You can also test this with another machine on the same WiFi by doing: `nc <server host IP> 9034`

To get the server host IP, type this command on the machine hosting the server: `ipconfig getifaddr en0`

`telnet localhost 9034` also works, but macOS doesn't ship telnet anymore
(`brew install telnet` if you want it).

## Improvements

- ~~**`sendall()` instead of `send()`:** when the network is busy, part of a message could get
  dropped, so the server now keeps sending until the whole message gets through.~~
  - Not needed anymore: the queue for each person (below) holds onto any part of a message that
    hasn't gone out yet, so nothing gets cut off.
- **Checks on `malloc`, `realloc` and `setsockopt`:** if the computer refuses one of these
  requests, the server now says what went wrong and stops, instead of crashing or bugging.
- **`freeaddrinfo()` moved up:** if the server can't start, it now still cleans up after itself,
  instead of only cleaning up when everything goes well.
- **`static` functions:** I'll be adding a lot more code across several files 
- **Ignoring `SIGPIPE`:** if someone disconnects right as a message is being sent to them, the 
  server now notes it and keeps going instead of crashing.
- **Non-blocking sockets and a queue for each person:** if someone stops reading, the server now
  saves their messages for later and keeps going for everyone else, instead of freezing.
- **1 MiB cap on each person's queue:** if someone falls too far behind, the server disconnects
  them, so one stuck connection can't eat up all the memory.
- **Whole lines:** messages are sent only when someone hits Enter, so they never arrive in pieces.
  Lines over 1024 bytes get the sender disconnected.

## Current limitations

- Everything is plain text. Nothing is encrypted.
- ~~Long messages can arrive in chunks.~~
- ~~One slow client can hold everyone up.~~
- Runs on a single thread.
- IPv4 only.
- ~~If someone drops out at the wrong moment, the server can crash.~~

I plan to fix these as the project grows.
