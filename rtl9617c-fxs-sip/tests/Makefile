# SPDX-License-Identifier: GPL-2.0-only
CC ?= gcc
VOICE := ../../rtl9617c-fxs-h248/src
FLAGS := -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -Wshadow -Wformat=2 -I../src -I$(VOICE)
SANITIZERS ?= -fsanitize=address,undefined
SIP := ../src/sip.c ../src/ua.c
MEDIA := $(VOICE)/fxs_media.c $(VOICE)/g711.c $(VOICE)/dtmf.c

.PHONY: check compile-check integration
check: integration
	@tmpdir=$$(mktemp -d); trap 'rm -rf "$$tmpdir"' EXIT; \
	$(CC) $(FLAGS) $(SANITIZERS) test_sip.c $(SIP) -o "$$tmpdir/test_sip" && \
	"$$tmpdir/test_sip" && \
	$(CC) $(FLAGS) $(SANITIZERS) test_cid.c -lm -o "$$tmpdir/test_cid" && \
	"$$tmpdir/test_cid"

compile-check:
	@tmpdir=$$(mktemp -d); trap 'rm -rf "$$tmpdir"' EXIT; \
	$(CC) $(FLAGS) -pthread ../src/fxs-sipd.c $(SIP) $(MEDIA) -lm -o "$$tmpdir/fxs-sipd"

integration:
	@tmpdir=$$(mktemp -d); trap 'rm -rf "$$tmpdir"' EXIT; \
	$(CC) $(FLAGS) -pthread ../src/fxs-sipd.c $(SIP) $(MEDIA) -lm -o "$$tmpdir/fxs-sipd" && \
	python3 test_udp.py "$$tmpdir/fxs-sipd"
