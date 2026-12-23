# Requires GNU make.

PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
INSTALL ?= install

CC      ?= cc
# CFLAGS belongs to whoever is building; flags the code cannot compile without
# live in REQ_CFLAGS so that setting CFLAGS on the command line stays safe.
CFLAGS  ?= -g -O2
REQ_CFLAGS := -std=c23 -Wall -Wextra -Wpedantic -Wno-unused-parameter
SAN     := -fsanitize=address,undefined -fno-omit-frame-pointer

SRC     := $(wildcard src/*.c)
LIB     := $(filter-out src/main.c,$(SRC))
TESTSRC := $(wildcard tests/test_*.c)
TESTBIN := $(TESTSRC:tests/test_%.c=build/test_%)

.PHONY: all check test install uninstall clean
all: build/jshg

build:
	@mkdir -p build

build/jshg: $(SRC) | build
	$(CC) $(REQ_CFLAGS) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ $(SRC)

# Tests always build with sanitizers and with asserts on: the in-place unescape
# and the arena are where a silent overrun would otherwise look like success.
build/test_%: tests/test_%.c $(LIB) | build
	$(CC) $(REQ_CFLAGS) -g -O1 $(SAN) $(CPPFLAGS) -Isrc -o $@ $< $(LIB)

# die() exits 1, so the sanitizers must exit with something else -- otherwise a
# real memory bug inside a rejection test reads as a correct rejection.
check: export ASAN_OPTIONS  = exitcode=66:abort_on_error=0
check: export UBSAN_OPTIONS = halt_on_error=1:exitcode=66
check: $(TESTBIN)
	@for t in $(TESTBIN); do printf '%-28s' "$$t"; ./$$t || exit 1; done

test: check

install: build/jshg
	$(INSTALL) -d $(DESTDIR)$(BINDIR)
	$(INSTALL) -m 755 build/jshg $(DESTDIR)$(BINDIR)/jshg

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/jshg

clean:
	rm -rf build
