CC      ?= cc
CFLAGS  ?= -O2 -pthread
CPPFLAGS ?=
LDFLAGS ?=

bench: bench.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ bench.c

clean:
	rm -f bench

.PHONY: clean
