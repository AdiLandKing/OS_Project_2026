CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -std=c11 -D_POSIX_C_SOURCE=200809L
TARGETS = file-server file-client

.PHONY: all clean

all: $(TARGETS)

file-server: file-server.c
	$(CC) $(CFLAGS) -o $@ $<

file-client: file-client.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(TARGETS)
