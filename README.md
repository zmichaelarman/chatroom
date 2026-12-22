# chatroom

A small encrypted chat server in C.
Whatever one person types shows up for everyone else.

<img src="demo.gif" width="750">

I am working on this project to apply myself in network programming.
This project is inspired by the project `pollserver.c` from the book I read:
[Beej's Guide to Network Programming](https://beej.us/guide/bgnet/), with a few small changes
(listed below). I've been building on it to turn it into my own encrypted group chat.

## Install

You need a C compiler, `make` and OpenSSL. Linux or macOS both work.

```sh
brew install openssl            # macOS
sudo apt install libssl-dev     # Debian/Ubuntu
```

```sh
git clone https://github.com/zmichaelarman/chatroom
cd chatroom
make
make cert     # only once: makes cert.pem and key.pem
```

`key.pem` is the server's private key. Don't share it.

The Makefile uses `gcc-16`. To use a different compiler, edit the Makefile or do this:

```sh
make CC=gcc     # or CC=clang
```

`make clean` deletes the executable.

## Try it yourself

Open four terminals: one for the server and three for "users".

1. Terminal 1: `./chatd`
2. Terminals 2 to 4: `openssl s_client -quiet -connect localhost:9034`
3. Once you connect, you are immediately prompted to choose a nickname before you can chat.
4. Type something in one of them. It pops up in the other two, but not in your own.
5. Hit Ctrl-C in one of the clients. The server says it hung up, and everyone else keeps
   chatting.

You can also test this with another machine on the same WiFi by doing:
`openssl s_client -quiet -connect <server host IP>:9034`

To get the server host IP, type this command on the machine hosting the server: `ipconfig getifaddr en0`

Plain `nc` gets disconnected, since it doesn't speak TLS.

## Fixes for Beej's code

- ~~**`sendall()` instead of `send()`:** when the network is busy, part of a message could get
  dropped, so the server now keeps sending until the whole
  message gets through.~~
- Not needed anymore: each client's queue holds on to what didn't get sent.
- **Checks on `malloc`, `realloc` and `setsockopt`:** if the computer refuses one of these 
  requests, the server now says what went wrong and stops, instead of crashing or bugging.
- **`freeaddrinfo()` moved up:** if the server can't start, it now still cleans up after itself. 
- **`static` functions:** I'll be adding a lot more code across several files  
- **Ignoring `SIGPIPE`:** if someone disconnects right as a message is being sent to them, the 
  server now notes it and keeps going instead of crashing.
- **Non-blocking sockets and a queue for each person:** if someone pauses (Ctrl-Z), then they
  get a queue of unread messages.
- **1 MiB cap on each person's queue:** To protect server memory, users get kicked if they 
  pause (Ctrl-Z) too long.
- **Whole lines:** messages are sent only when someone hits Enter 
  (server would chunk messages over 256 bytes before). Lines over 1024 bytes 
  get the sender disconnected (it's easier this way, just don't send long messages).

## Improvements

- **Nicknames:** everyone picks a unique name before they can chat, and each message shows who
  sent it.
- **Join and leave notices:** everyone sees when someone joins or leaves.
- **Commands:** unknown commands and invalid names get an error.
  - `/nick <name>`: change your nickname
  - `/who`: list who's online
  - `/quit`: leave the chat
- **TLS encryption:** everything between the clients and the server is encrypted (TLS 1.3).
  Plain-text clients get disconnected.

## Current limitations

- The certificate is self-signed, so clients can't check who the server is without a copy of
  `cert.pem`.
- It's not end-to-end: the server can read every message.
- ~~Everything is plain text. Nothing is encrypted.~~
- ~~Long messages can arrive in chunks.~~
- ~~A slow client can hold/freeze server.~~
- ~~IPv4 only.~~
- ~~If someone drops out at the wrong moment, the server can crash.~~

I plan to fix these as the project grows.
