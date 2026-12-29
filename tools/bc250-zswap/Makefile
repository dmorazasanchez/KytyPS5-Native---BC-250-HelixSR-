CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror

all: kyty-zswap-helper kyty-zswap-lease

kyty-zswap-helper: kyty-zswap-helper.c
	$(CC) $(CFLAGS) -pthread -o $@ $<

kyty-zswap-lease: kyty-zswap-lease.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f kyty-zswap-helper kyty-zswap-lease

.PHONY: all clean
