# Requires GNU make.

CC     ?= cc
CFLAGS ?= -g -O2
# Flags the code will not compile without, kept out of CFLAGS so that setting
# CFLAGS on the command line stays safe.
STD    := -std=c23 -Wall -Wextra -Wpedantic
SAN    := -fsanitize=address,undefined -fno-omit-frame-pointer

SRC     := $(wildcard src/*.c)
LIB     := $(filter-out src/main.c,$(SRC))
TESTBIN := $(patsubst tests/test_%.c,build/test_%,$(wildcard tests/test_*.c))

.PHONY: all check clean
all: build/jshg

build:
	@mkdir -p build

build/jshg: $(SRC) | build
	$(CC) $(STD) $(CFLAGS) -o $@ $(SRC)

build/test_%: tests/test_%.c $(LIB) | build
	$(CC) $(STD) -g -O1 $(SAN) -Isrc -o $@ $< $(LIB)

# The runtime is standalone: it links against nothing in src.
build/test_runtime: tests/test_runtime.c runtime/jshg.c | build
	$(CC) $(STD) -g -O1 $(SAN) -Iruntime -o $@ $^

# die() exits 1, so the sanitizers must exit with something else -- otherwise a
# real memory bug inside a rejection test reads as a correct rejection.
check: export ASAN_OPTIONS  = exitcode=66:abort_on_error=0
check: export UBSAN_OPTIONS = halt_on_error=1:exitcode=66
check: $(TESTBIN) build/mcp_compiles
	@for t in $(TESTBIN); do printf '%-28s' "$$t"; ./$$t || exit 1; done

# The generated header has to be valid, warning-free C23 on a real schema.
build/mcp_compiles: build/jshg schemas/mcp/schema.json
	./build/jshg -p Mcp schemas/mcp/schema.json > build/mcp.h
	printf '#include "mcp.h"\nint main(void) { return 0; }\n' > build/mcp_main.c
	$(CC) $(STD) -Ibuild -o $@ build/mcp_main.c

clean:
	rm -rf build
