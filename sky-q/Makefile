# Host build and test (x86 gcc). The Hub binaries come from ../build_plugins.sh (v4, v4-time64).
CC ?= gcc
CFLAGS ?= -Wall -Werror -Os
SRC = skyq_plugin.c skyq_protocol.c

all: skyq

skyq: $(SRC) skyq_protocol.h ../common/plugin.h ../common/hub_devices.h
	$(CC) $(CFLAGS) -I../common $(SRC) -o $@

# the test's fake Hub API listens on 18089
skyq_test: $(SRC) skyq_protocol.h ../common/plugin.h ../common/hub_devices.h
	$(CC) $(CFLAGS) -DHUB_API_PORT=18089 -I../common $(SRC) -o $@

test: skyq_test
	timeout 180 python3 tests/mock_skyq.py ./skyq_test /tmp/skyq_test

clean:
	rm -f skyq skyq_test

.PHONY: all test clean
