CC     = gcc-16
CFLAGS = -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wpedantic -Werror -O2

# homebrew's openssl on macOS; empty on linux, where it comes with the system
OPENSSL  = $(shell brew --prefix openssl 2>/dev/null)
CPPFLAGS = $(if $(OPENSSL),-I$(OPENSSL)/include)
LDFLAGS  = $(if $(OPENSSL),-L$(OPENSSL)/lib)
LDLIBS   = -lssl -lcrypto

chatd: src/chatd.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

# self-signed certificate and private key for testing, valid for a year
cert:
	openssl req -x509 -newkey rsa:2048 -nodes -days 365 -keyout key.pem -out cert.pem \
		-subj "/CN=localhost" -addext "subjectAltName=DNS:localhost,IP:127.0.0.1,IP:::1"

clean:
	rm -f chatd

.PHONY: cert clean
