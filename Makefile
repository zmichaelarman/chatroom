CC     = gcc
CFLAGS = -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wpedantic -Werror -O2 -g

chatd: src/chatd.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f chatd

