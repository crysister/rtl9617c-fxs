# SPDX-License-Identifier: GPL-2.0-only
# Host unit-test & strict-compile runner for rtl9617c-fxs-h248.
# Usage: make -C rtl9617c-fxs-h248/tests check

CC ?= gcc
CFLAGS_COMMON := -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -Wshadow -Wformat=2
SANITIZERS ?= -fsanitize=address,undefined

.PHONY: check compile-check

check: compile-check
	@tmpdir=$$(mktemp -d); trap 'rm -rf "$$tmpdir"' EXIT; \
	$(CC) $(CFLAGS_COMMON) $(SANITIZERS) -I../src \
		test_h248.c ../src/megaco.c ../src/dtmf.c ../src/g711.c \
		-lm -o "$$tmpdir/test_h248" && \
	"$$tmpdir/test_h248"

compile-check:
	@tmpdir=$$(mktemp -d); trap 'rm -rf "$$tmpdir"' EXIT; \
	$(CC) $(CFLAGS_COMMON) -pthread -I../src \
		../src/fxs-h248d.c ../src/fxs_media.c ../src/megaco.c ../src/dtmf.c ../src/g711.c \
		-lm -o "$$tmpdir/fxs-h248d"
