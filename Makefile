CC ?= cc
CFLAGS ?= -O2 -g
override CFLAGS += -std=c11 -Wall -Wextra -Werror -pthread

SRCS := $(wildcard src/*.c)
HDRS := $(wildcard src/*.h)

# memserver is only listed when present so the daemon builds on its own.
TARGETS := build/zerod \
	$(patsubst workloads/%.c,build/%,$(wildcard workloads/memserver.c))

all: $(TARGETS)

build/zerod: $(SRCS) $(HDRS) | build
	$(CC) $(CFLAGS) -D_GNU_SOURCE -o $@ $(SRCS)

build/memserver: workloads/memserver.c | build
	$(CC) $(CFLAGS) -o $@ $<

build:
	mkdir -p $@

clean:
	rm -rf build

.PHONY: all clean
