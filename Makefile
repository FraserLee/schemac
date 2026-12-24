# Requires GNU make.

CC     ?= cc
CXX    ?= c++
CFLAGS ?= -g -O2
# Flags the code will not compile without, kept out of CFLAGS so that setting
# CFLAGS on the command line stays safe.
STD    := -std=c23 -Wall -Wextra -Wpedantic
SAN    := -fsanitize=address,undefined -fno-omit-frame-pointer
CXXWARN := -Wall -Wextra

SRC     := $(wildcard src/*.c)
# The generator pulls runtime/ in with #embed, so it has to rebuild when those
# change -- the compiler sees them, make otherwise would not.
RUNTIME := $(wildcard runtime/*.[ch])
LIB     := $(filter-out src/main.c,$(SRC))
TESTBIN := $(patsubst tests/test_%.c,build/test_%,$(wildcard tests/test_*.c))
GENBIN  := build/mcp_traffic build/mcp_trusted build/mcp_layout \
           build/mcp_two_versions build/cxx17 build/cxx20 \
           build/mcp_choose build/extras build/meta build/two_headers

.PHONY: all check clean bootstrap
all: build/schemac

build:
	@mkdir -p build

build/schemac: $(SRC) $(RUNTIME) src/js.h | build
	$(CC) $(STD) $(CFLAGS) -o $@ $(SRC)

# schemac reads a schema through a header it generated itself, from the dialect
# below: 2020-12 plus the four keywords it understands beyond the spec. src/js.h
# is tracked because building the generator needs it and generating it needs the
# generator. This closes the loop -- it regenerates with the binary just built
# and fails if what is committed has drifted, leaving the new copy in the tree.
DIALECT := schemas/schemac-dialect.json
META    := $(wildcard schemas/json-schema-2020-12/*.json)

bootstrap: build/schemac
	./build/schemac -p Js -o src $(addprefix -r ,$(META)) $(DIALECT)
	@git diff --quiet -- src/js.h \
		&& echo "bootstrap: src/js.h reproduces" \
		|| { echo "bootstrap: src/js.h was stale, and has been regenerated" >&2; \
		     exit 1; }

build/test_%: tests/test_%.c $(LIB) | build
	$(CC) $(STD) -g -O1 $(SAN) -Isrc -o $@ $< $(LIB)

# The runtime is standalone: it links against nothing in src.
build/test_runtime: tests/test_runtime.c runtime/schemac.c | build
	$(CC) $(STD) -g -O1 $(SAN) -Iruntime -o $@ $^

# Run against each other by tests/examples.sh, over a pipe and a fifo, because
# building them proved not to be enough: the pair was failing at runtime for
# several commits while this stayed green. Assigned above `check`, which expands
# its prerequisites where it is read.
EXAMPLES := build/ex_server build/ex_client

build/ex_%: examples/%.c build/mcp.h
	$(CC) $(STD) $(CFLAGS) -Ibuild -o $@ $<

# One header per example schema, each showing a different part of the type
# system, so the output can be read beside the schema that produced it. The
# headers are build output and are not tracked; `make gallery` rebuilds them.
GALLERY := $(patsubst schemas/examples/%.json,build/examples/%.h,\
                      $(wildcard schemas/examples/*.json))

.PHONY: gallery
gallery: $(GALLERY)
	@for h in $(GALLERY); do \
	    p=$$(basename $$h .h | tr 'a-z' 'A-Z'); \
	    printf '#define %s_IMPLEMENTATION\n#define %s_DEFAULTS\n#include "%s"\nint main(void){return 0;}\n' \
	        $$p $$p $$(basename $$h) > build/examples/tu.c; \
	    $(CC) $(STD) $(CFLAGS) -Ibuild/examples -o build/examples/tu build/examples/tu.c || exit 1; \
	done
	@rm -f build/examples/tu build/examples/tu.c
	@echo "gallery: $(words $(GALLERY)) headers, all compile clean"

# Just the schema's own types, out of any generated header: what the reader
# came for, without the runtime around it. H=build/mcp.h for the big one.
H ?= build/examples/point.h
.PHONY: types
types: $(H)
	@awk '/^\/\/ --- types/{p=1} /^\/\/ Runtime for generated/{p=0} p' $(H)

build/examples/%.h: schemas/examples/%.json build/schemac
	@mkdir -p build/examples
	./build/schemac -p $(shell echo $* | awk '{print toupper(substr($$0,1,1)) substr($$0,2)}') \
		-o build/examples $<

# die() exits 1, so the sanitizers must exit with something else -- otherwise a
# real memory bug inside a rejection test reads as a correct rejection.
check: export ASAN_OPTIONS  = exitcode=66:abort_on_error=0
check: export UBSAN_OPTIONS = halt_on_error=1:exitcode=66
check: $(TESTBIN) $(GENBIN) $(EXAMPLES) build/schemac
	@for t in $(TESTBIN) $(GENBIN); do printf '%-28s' "$$t"; ./$$t || exit 1; done
	@printf '%-28s' "examples"; ./tests/examples.sh build || exit 1
	@printf '%-28s' "cases"; $(RUNCASES) || exit 1

# One reduced schema per bug found by the corpus runs, in tests/cases, with the
# outcome each must produce in tests/cases/EXPECT. Most rows there pin
# behaviour that is wrong today, so that fixing one of these bugs fails the
# suite and the row gets flipped, rather than the fix going unrecorded.
RUNCASES := CC='$(CC)' STD='$(STD)' SAN='$(SAN)' \
            ./tests/cases.sh build/schemac tests/cases

.PHONY: cases
cases: build/schemac
	@$(RUNCASES)

# Generated output has to be valid, warning-free C23 on real schemas, and has
# to decode real messages. Each test defines <PREFIX>_IMPLEMENTATION itself.
build/mcp.h: build/schemac schemas/mcp/schema.json
	./build/schemac -p Mcp -o build schemas/mcp/schema.json

# The last widely deployed MCP release, which is what traffic in the wild still
# speaks. Written against draft-07, so it also exercises `definitions` and the
# older vocabulary that the 2020-12 meta-schema deliberately still carries.
build/mcp6.h: build/schemac schemas/mcp/2025-06-18/schema.json
	./build/schemac -p Mcp6 -o build schemas/mcp/2025-06-18/schema.json

build/mcp_two_versions: tests/mcp_two_versions.c build/mcp.h build/mcp6.h
	$(CC) $(STD) -g -O1 $(SAN) -Ibuild -o $@ $<

build/mcp_traffic: tests/mcp_traffic.c build/mcp.h
	$(CC) $(STD) -g -O1 $(SAN) -Ibuild -o $@ tests/mcp_traffic.c

# The same messages decoded by the build that assumes they match the schema.
build/mcp_trusted: tests/mcp_traffic.c build/mcp.h
	$(CC) $(STD) -g -O1 $(SAN) -DMCP_VALIDATE=0 -Ibuild -o $@ tests/mcp_traffic.c

# The Elm layout, which is opt-in.
build/mcp_layout: tests/layout.c build/mcp.h
	$(CC) $(STD) -g -O1 $(SAN) -DMCP_PRETTY -Ibuild -o $@ tests/layout.c

# Naming an undecidable union's branch while it is read.
build/mcp_choose: tests/choose.c build/mcp.h
	$(CC) $(STD) -g -O1 $(SAN) -Ibuild -o $@ tests/choose.c

# Included from C++, at both standards: C++17 and C++20 differ over enums
# nested in a struct, so a shim written for one has to be checked on the other.
build/cxx%: tests/cxx.cpp build/mcp.h
	$(CXX) -std=c++$* $(CXXWARN) -g -O1 $(SAN) -Ibuild -Itests -o $@ $<

# Paths the MCP spec has no example of: typed extras, bounds, integer widths,
# tuples, patternProperties, and absent-vs-null-vs-value.
build/ex.h: build/schemac tests/extras.json
	./build/schemac -p Ex -o build tests/extras.json

build/extras: tests/extras.c build/ex.h
	$(CC) $(STD) -g -O1 $(SAN) -Ibuild -o $@ tests/extras.c

build/meta: tests/meta.c src/js.h
	$(CC) $(STD) -g -O1 $(SAN) -Isrc -o $@ tests/meta.c

# Two generated headers in one translation unit, with nothing of either
# leaking into it beyond the entry points and the failure hooks.
build/two_headers: tests/two_headers.c build/mcp.h build/ex.h
	$(CC) $(STD) -g -O1 $(SAN) -Ibuild -o $@ tests/two_headers.c
	@nm -g $@ 2>/dev/null | grep ' T ' | awk '{print $$3}' \
		| grep -vE '^_(mcp|ex)_(decode|encode)_|^_(mcp|ex)_(enc_)?fail|^_main$$' \
		| grep -vE '^__mh_execute_header$$' \
		| sed 's/^/  leaked: /' > build/two_headers.leaks; \
	if [ -s build/two_headers.leaks ]; then \
		cat build/two_headers.leaks; \
		echo "  internals reached the link"; \
		exit 1; \
	fi

clean:
	rm -rf build
