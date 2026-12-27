# Requires GNU make.

CFLAGS ?= -g -O2
# Keep required flags separate from user-supplied CFLAGS.
STD    := -std=c23 -Wall -Wextra -Wpedantic
SAN    := -fsanitize=address,undefined -fno-omit-frame-pointer
# The anonymous structs inside unions stay, so clang is not asked about them.
CXXWARN := -Wall -Wextra -Wpedantic -Wno-nested-anon-types
# Tests build with debug info and sanitizers.
TESTCC   = $(CC) $(STD) -g -O1 $(SAN)

SRC     := $(wildcard src/*.c)
# Rebuild when #embedded runtime files change.
RUNTIME := $(wildcard runtime/*.[ch])
LIB     := $(filter-out src/main.c,$(SRC))
TESTBIN := $(patsubst tests/test_%.c,build/test_%,$(wildcard tests/test_*.c))
GENBIN  := build/mcp_traffic build/mcp_trusted build/mcp_layout \
           build/mcp_two_versions build/cxx17 build/cxx20 \
           build/mcp_choose build/extras build/meta build/two_headers \
           build/with_runtime build/keys build/keys_trusted \
           build/rx_match build/rx_cxx17 build/rx_cxx20 build/rx_sim build/rx_diff

.PHONY: all check clean bootstrap
all: build/schemac

build:
	@mkdir -p build

build/schemac: $(SRC) $(RUNTIME) src/js.h src/ucd.h | build
	$(CC) $(STD) $(CFLAGS) -o $@ $(SRC)

# Bootstrap the tracked schema reader from the extended 2020-12 dialect.
DIALECT := src/dialect/schemac-dialect.json
META    := $(wildcard src/dialect/json-schema-2020-12/*.json)

# Compare with the js.h this schemac was built from, not with git: a fixpoint
# need not be committed yet.
bootstrap: build/schemac
	@cp src/js.h build/js.h.prev
	./build/schemac -p Js -o src $(addprefix -r ,$(META)) $(DIALECT)
	@cmp -s build/js.h.prev src/js.h \
		&& echo "bootstrap: src/js.h reproduces" \
		|| { echo "bootstrap: src/js.h was stale, and has been regenerated" >&2; \
		     exit 1; }

# Regenerate the tracked table of Unicode properties, for a new version of Unicode.
# Nothing else needs the network or these files.
UNICODE := 18.0.0
UCD_DIR ?= build/ucd-$(UNICODE)
UCD     := PropertyValueAliases Scripts ScriptExtensions PropList DerivedCoreProperties \
           DerivedNormalizationProps extracted/DerivedGeneralCategory \
           extracted/DerivedBinaryProperties emoji/emoji-data

.PHONY: ucd
ucd: | build
	@mkdir -p $(UCD_DIR)
	cd $(UCD_DIR) && curl -fsS --remote-name-all https://www.unicode.org/license.txt \
	    $(UCD:%=https://www.unicode.org/Public/$(UNICODE)/ucd/%.txt)
	$(CC) $(STD) $(SAN) -o build/ucd tools/ucd.c
	./build/ucd $(UCD_DIR) > build/ucd.h
	mv build/ucd.h src/ucd.h

build/test_%: tests/test_%.c $(LIB) | build
	$(TESTCC) -Isrc -o $@ $< $(LIB)

# The runtime is standalone: it links against nothing in src.
build/test_runtime: tests/test_runtime.c runtime/schemac.c | build
	$(TESTCC) -Iruntime -o $@ $^

# The MCP headers the examples and tests use.
MCP      := examples/mcp/2026-07-28/mcp.h
MCP_2025 := examples/mcp/2025-06-18/mcp20250618.h

# Define before check expands its prerequisites; run via tests/examples.sh.
EXAMPLES := build/ex_server build/ex_client

build/ex_%: examples/mcp/%.c $(MCP)
	$(CC) $(STD) $(CFLAGS) -o $@ $<

# A header beside each example schema, tracked like src/js.h.
GALLERY := $(patsubst %.json,%.h,$(wildcard examples/*.json)) \
           examples/mcp/2024-11-05/mcp20241105.h $(MCP_2025) $(MCP)

.PHONY: gallery
gallery: $(GALLERY)
	@for h in $(GALLERY); do \
	    p=$$(basename $$h .h | tr 'a-z' 'A-Z'); \
	    printf '#define %s_IMPLEMENTATION\n#define SCHEMAC_DEFAULTS\n' \
	        $$p > build/gallery.c; \
	    printf '#include "%s"\nint main(void){return 0;}\n' \
	        $$h >> build/gallery.c; \
	    $(CC) $(STD) $(CFLAGS) -I. -o build/gallery build/gallery.c || exit 1; \
	done
	@echo "gallery: $(words $(GALLERY)) headers, all compile clean"

examples/%.h: examples/%.json build/schemac
	./build/schemac -o examples $<

examples/mcp/2024-11-05/mcp20241105.h: examples/mcp/2024-11-05/schema.json build/schemac
	./build/schemac -p Mcp20241105 -o $(@D) $<

# The draft-07 MCP schema exercises definitions and older vocabulary.
$(MCP_2025): examples/mcp/2025-06-18/schema.json build/schemac
	./build/schemac -p Mcp20250618 -o $(@D) $<

$(MCP): examples/mcp/2026-07-28/schema.json build/schemac
	./build/schemac -p Mcp -o $(@D) $<

# Print generated types. Use H=examples/mcp/2026-07-28/mcp.h for MCP.
H ?= examples/point.h
.PHONY: types
types: $(H)
	@awk '/^\/\/ --- types/{p=1} /^\/\/ --- runtime/{p=0} p' $(H)

# Use sanitizer exit code 66 to distinguish memory errors from die() rejection.
check: export ASAN_OPTIONS  = exitcode=66:abort_on_error=0
check: export UBSAN_OPTIONS = halt_on_error=1:exitcode=66
check: bootstrap gallery $(TESTBIN) $(GENBIN) $(EXAMPLES)
	@for t in $(TESTBIN) $(GENBIN); do printf '%-28s' "$$t"; ./$$t || exit 1; done
	@printf '%-28s' "examples"; ./tests/examples.sh build || exit 1
	@printf '%-28s' "cases"; $(RUNCASES) || exit 1

# Run tests/EXPECT. Update bug: rows when defects are fixed.
RUNCASES := CC='$(CC)' STD='$(STD)' SAN='$(SAN)' \
            ./tests/cases.sh build/schemac

.PHONY: cases
cases: build/schemac
	@$(RUNCASES)

# Compile generated headers and decode protocol messages.
build/mcp_two_versions: tests/mcp_two_versions.c $(MCP) $(MCP_2025)
	$(TESTCC) -I$(dir $(MCP)) -I$(dir $(MCP_2025)) -o $@ $<

# The measured document is included with #embed.
build/mcp_traffic: tests/mcp_traffic.c tests/mcp_tools_list.json $(MCP)
	$(TESTCC) -I$(dir $(MCP)) -o $@ tests/mcp_traffic.c

# The same messages decoded by the build that assumes they match the schema.
build/mcp_trusted: tests/mcp_traffic.c tests/mcp_tools_list.json $(MCP)
	$(TESTCC) -DSCHEMAC_VALIDATE=0 -I$(dir $(MCP)) -o $@ tests/mcp_traffic.c

# The Elm layout, which is opt-in.
build/mcp_layout: tests/layout.c $(MCP)
	$(TESTCC) -DSCHEMAC_PRETTY -I$(dir $(MCP)) -o $@ tests/layout.c

# Naming an undecidable union's branch while it is read.
build/mcp_choose: tests/choose.c $(MCP)
	$(TESTCC) -I$(dir $(MCP)) -o $@ tests/choose.c

# test_rx reaches into rx.c for the simulation, so it includes it.
build/test_rx: tests/test_rx.c src/rx.c src/rx.h src/ucd.h src/base.c | build
	$(TESTCC) -Isrc -o $@ tests/test_rx.c src/base.c

# Compile the matchers test_rx emits and run them against their subjects, as C
# and as C++, and the same subjects simulated.
build/rx_cases.c: build/test_rx
	./build/test_rx --emit $@

build/rx_sim.c: build/test_rx
	./build/test_rx --emit-sim $@

build/rx_match: build/rx_cases.c
	$(TESTCC) -Itests -o $@ $<

# A simulation per pattern is slow to optimise with sanitizers, so -O0.
build/rx_sim: build/rx_sim.c
	$(TESTCC) -O0 -Itests -o $@ $<

build/rx_cxx%: build/rx_cases.c
	$(CXX) -std=c++$* $(CXXWARN) -g -O1 $(SAN) -Itests -x c++ -o $@ $<

# Random patterns compiled both by rx.c and by the backtracking generator it
# replaced, run on random subjects: the two must agree. RX_DIFF is the seed for
# the patterns, how many, and how many subjects each.
RX_DIFF ?= 1 400 300

build/rx_diff_gen: tests/rx_diff.c tests/rx_backtrack.c src/rx.c src/rx.h src/ucd.h \
                   src/base.c | build
	$(TESTCC) -Isrc -o $@ tests/rx_diff.c src/base.c

build/rx_diff.c: build/rx_diff_gen
	./build/rx_diff_gen $(RX_DIFF) $@

# -O0 for the reason rx_sim is.
build/rx_diff: build/rx_diff.c
	$(TESTCC) -O0 -Itests -o $@ $<

# A longer run, over more seeds and subjects: minutes.
RX_DIFF_BIG   ?= 400 5000
RX_DIFF_SEEDS ?= 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17

.PHONY: rx_diff_big
rx_diff_big: export ASAN_OPTIONS  = exitcode=66:abort_on_error=0
rx_diff_big: export UBSAN_OPTIONS = halt_on_error=1:exitcode=66
rx_diff_big: build/rx_diff_gen
	@for s in $(RX_DIFF_SEEDS); do \
	    ./build/rx_diff_gen $$s $(RX_DIFF_BIG) build/rx_diff_big.c && \
	    $(TESTCC) -Itests -o build/rx_diff_big build/rx_diff_big.c && \
	    printf 'seed %-4s' $$s && ./build/rx_diff_big $$s || exit 1; \
	done

# Check nested enum compatibility in C++17 and C++20.
build/cxx%: tests/cxx.cpp $(MCP)
	$(CXX) -std=c++$* $(CXXWARN) -g -O1 $(SAN) -I$(dir $(MCP)) -Itests -o $@ $<

# Validators for the differential test, beside the headers whose decoders
# they are compared against. Each stamp stands for a header and its .inc.
build/val_emit: tests/val_emit.c $(LIB) $(RUNTIME) | build
	$(CC) $(STD) -g -O1 -Isrc -o $@ tests/val_emit.c $(LIB)

build/val/vt.stamp: build/val_emit tests/val.json
	@mkdir -p build/val
	./build/val_emit Vt tests/val.json build/val
	@touch $@

# A real protocol, for the unions a hand-written schema does not reach.
build/val/mv.stamp: build/val_emit examples/mcp/2026-07-28/schema.json
	@mkdir -p build/val
	./build/val_emit Mv examples/mcp/2026-07-28/schema.json build/val \
	    Tool JSONRPCMessage PrimitiveSchemaDefinition ServerResult
	@touch $@

# The generated headers carry the validators and every helper they use.
build/test_val: tests/test_val.c build/val/vt.stamp build/val/mv.stamp | build
	$(TESTCC) -Ibuild/val -Itests -o $@ tests/test_val.c

# Test typed extras, bounds, integer widths and nullable optional members.
build/ex.h: build/schemac tests/extras.json
	./build/schemac -p Ex -o build tests/extras.json

build/extras: tests/extras.c build/ex.h
	$(TESTCC) -Ibuild -o $@ tests/extras.c

# Key dispatch, under validation and without it.
build/keys.h: build/schemac tests/keys.json
	./build/schemac -p Keys -o build tests/keys.json

build/keys: tests/keys.c build/keys.h
	$(TESTCC) -Ibuild -o $@ tests/keys.c

build/keys_trusted: tests/keys.c build/keys.h
	$(TESTCC) -DSCHEMAC_VALIDATE=0 -Ibuild -o $@ tests/keys.c

build/meta: tests/meta.c src/js.h
	$(TESTCC) -Isrc -o $@ tests/meta.c

# bootstrap rewrites src/js.h, so under -j what includes it waits.
$(TESTBIN) build/meta build/val_emit: | bootstrap

# The standalone runtime beside a generated header, included in either order.
build/with_runtime: tests/with_runtime.c build/ex.h $(RUNTIME)
	$(CC) $(STD) -fsyntax-only -DRUNTIME_FIRST -Ibuild -Iruntime $<
	$(TESTCC) -Ibuild -Iruntime -o $@ $< runtime/schemac.c

# Check that only entry points and failure hooks are exported. Read the object:
# a linked program also carries the C runtime's and the sanitizers' symbols.
build/two_headers: tests/two_headers.c $(MCP) build/ex.h
	$(TESTCC) -Ibuild -I$(dir $(MCP)) -c -o $@.o tests/two_headers.c
	$(TESTCC) -o $@ $@.o
	@nm -g $@.o | awk '$$2 == "T" {print $$3}' \
		| grep -vE '^_?((mcp|ex)_(decode|encode)_.*|schemac_(mcp|ex)_(enc_)?fail_hook|main)$$' \
		| sed 's/^/  leaked: /' > build/two_headers.leaks; \
	if [ -s build/two_headers.leaks ]; then \
		cat build/two_headers.leaks; \
		echo "  internals reached the link"; \
		exit 1; \
	fi

clean:
	rm -rf build
