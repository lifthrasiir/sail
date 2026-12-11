CC ?= cc
MINGW ?= x86_64-w64-mingw32-gcc
CFLAGS ?= -O2 -Wall -Wextra

all: sail

sail: sail.c
	$(CC) $(CFLAGS) -o $@ sail.c

sail.exe: sail.c
	$(MINGW) $(CFLAGS) -o $@ sail.c

test: sail
	./test.sh ./sail "$${TMPDIR:-/tmp}/sail-test"

clean:
	rm -f sail sail.exe

.PHONY: all test clean
