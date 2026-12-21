# Host build and test (x86 gcc). The Hub binaries come from ../build_plugins.sh (v4, v4-time64).
CC ?= gcc
CFLAGS ?= -Wall -Werror -Os
SRC = skyq_plugin.c skyq_protocol.c

all: skyq

skyq: $(SRC) skyq_protocol.h ../common/plugin.h
	$(CC) $(CFLAGS) -I../common $(SRC) -o $@

test: skyq
	timeout 180 python3 tests/mock_skyq.py ./skyq /tmp/skyq_test

clean:
	rm -f skyq

.PHONY: all test clean
