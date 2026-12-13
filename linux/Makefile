# SPDX-License-Identifier: MIT
#
# make            build build/g915fix
# make test       run the state-machine tests and the uinput end-to-end test
# make install    install the binary only (use install.sh for systemd/udev)

CC ?= cc
PYTHON ?= python3
PKG_CONFIG ?= pkg-config

CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -D_GNU_SOURCE
CPPFLAGS += -Isrc
LDFLAGS ?=
LDLIBS ?= -lm

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

BUILD := build
SOURCES := src/filter.c src/keynames.c src/config.c src/log.c src/g915fix.c
OBJECTS := $(SOURCES:src/%.c=$(BUILD)/%.o)

.PHONY: all test unit-test integration-test heatmap-test heatmap vm-test clean install

all: $(BUILD)/g915fix

$(BUILD)/g915fix: $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $(OBJECTS) $(LDLIBS)

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/keynames.o: src/keynames_table.h

$(BUILD)/filter_tests: tests/filter_tests.c src/filter.c src/filter.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/filter_tests.c src/filter.c $(LDLIBS)

$(BUILD)/proxy_test: tests/proxy_test.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/proxy_test.c

$(BUILD)/keynames_tests: tests/keynames_tests.c src/keynames.c src/keynames_table.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/keynames_tests.c src/keynames.c

$(BUILD)/config_tests: tests/config_tests.c src/config.c src/log.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/config_tests.c src/config.c src/log.c

$(BUILD):
	mkdir -p $(BUILD)

test: $(BUILD)/g915fix $(BUILD)/filter_tests $(BUILD)/keynames_tests \
      $(BUILD)/config_tests $(BUILD)/proxy_test
	$(BUILD)/filter_tests
	$(BUILD)/keynames_tests
	$(BUILD)/config_tests
	@if command -v $(PYTHON) >/dev/null 2>&1; then \
		$(PYTHON) tests/heatmap_tests.py; \
	else \
		echo "heatmap_tests: SKIP ($(PYTHON) not installed)"; \
	fi
	$(BUILD)/proxy_test $(BUILD)/g915fix

heatmap-test:
	$(PYTHON) tests/heatmap_tests.py

heatmap:
	$(PYTHON) tools/g915heatmap.py


unit-test: $(BUILD)/filter_tests $(BUILD)/keynames_tests $(BUILD)/config_tests
	$(BUILD)/filter_tests
	$(BUILD)/keynames_tests
	$(BUILD)/config_tests

integration-test: $(BUILD)/g915fix $(BUILD)/proxy_test
	$(BUILD)/proxy_test $(BUILD)/g915fix

# Runs the same integration test inside a throwaway QEMU VM, for hosts where
# uinput cannot be loaded (typically right after a kernel update, before the
# reboot). Safe: no disk, no network, no physical devices.
vm-test:
	tests/run_vm_test.sh

install: $(BUILD)/g915fix
	install -d "$(DESTDIR)$(BINDIR)"
	install -m 755 $(BUILD)/g915fix "$(DESTDIR)$(BINDIR)/g915fix"

clean:
	rm -rf $(BUILD)

-include $(OBJECTS:.o=.d) $(BUILD)/filter_tests.d $(BUILD)/proxy_test.d
