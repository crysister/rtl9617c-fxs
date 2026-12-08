# SPDX-License-Identifier: GPL-2.0-only
# Host unit-test runner for rtl9617c-fxs-v90d HTTP monitor security (CORS & DNS rebinding).
# Usage: make -C rtl9617c-fxs-v90d/tests check

CC ?= gcc
CFLAGS_COMMON := -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -Wshadow -Wformat=2
SANITIZERS ?= -fsanitize=address,undefined

.PHONY: check

check:
	@tmpdir=$$(mktemp -d); trap 'rm -rf "$$tmpdir"' EXIT; \
	$(CC) $(CFLAGS_COMMON) $(SANITIZERS) -pthread -I. -I../src \
		test_mon_http.c ../src/mon_http.c \
		-o "$$tmpdir/test_mon_http" && \
	"$$tmpdir/test_mon_http"
