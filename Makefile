# Requires GNU make.

CC     ?= cc
CFLAGS ?= -g -O2
# Flags the code will not compile without, kept out of CFLAGS so that setting
# CFLAGS on the command line stays safe.
STD    := -std=c23 -Wall -Wextra -Wpedantic
SAN    := -fsanitize=address,undefined -fno-omit-frame-pointer

SRC     := $(wildcard src/*.c)
# The generator pulls runtime/ in with #embed, so it has to rebuild when those
# change -- the compiler sees them, make otherwise would not.
RUNTIME := $(wildcard runtime/*.[ch])
LIB     := $(filter-out src/main.c,$(SRC))
TESTBIN := $(patsubst tests/test_%.c,build/test_%,$(wildcard tests/test_*.c))

.PHONY: all check clean
all: build/jshg

build:
	@mkdir -p build

build/jshg: $(SRC) $(RUNTIME) | build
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
check: $(TESTBIN) build/mcp_traffic build/mcp_trusted build/extras build/meta
	@for t in $(TESTBIN) build/mcp_traffic build/mcp_trusted build/extras build/meta; do \
		printf '%-28s' "$$t"; ./$$t || exit 1; done

# The generated code has to be valid, warning-free C23 on a real schema, and it
# has to decode real protocol messages.
build/mcp.c build/mcp.h: build/jshg schemas/mcp/schema.json
	./build/jshg -p Mcp -o build schemas/mcp/schema.json

build/mcp_traffic: tests/mcp_traffic.c build/mcp.c build/mcp.h
	$(CC) $(STD) -g -O1 $(SAN) -Ibuild -o $@ tests/mcp_traffic.c build/mcp.c

build/ex.c build/ex.h: build/jshg tests/extras.json
	./build/jshg -p Ex -o build tests/extras.json

# The JSON Schema 2020-12 meta-schema: $id, relative $ref across documents,
# $dynamicRef, recursion, and a type array naming object.
META := $(wildcard schemas/json-schema-2020-12/meta-*.json)

build/js.c build/js.h: build/jshg schemas/json-schema-2020-12/schema.json $(META)
	./build/jshg -p Js -o build $(addprefix -r ,$(META)) \
		schemas/json-schema-2020-12/schema.json

build/meta: tests/meta.c build/js.c build/js.h
	$(CC) $(STD) -g -O1 $(SAN) -Ibuild -o $@ tests/meta.c build/js.c

build/extras: tests/extras.c build/ex.c build/ex.h
	$(CC) $(STD) -g -O1 $(SAN) -Ibuild -o $@ tests/extras.c build/ex.c

# The same messages decoded by the build that assumes they match the schema.
build/mcp_trusted: tests/mcp_traffic.c build/mcp.c build/mcp.h
	$(CC) $(STD) -g -O1 $(SAN) -DMCP_VALIDATE=0 -Ibuild -o $@ \
		tests/mcp_traffic.c build/mcp.c

clean:
	rm -rf build
