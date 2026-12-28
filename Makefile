# Requires GNU make.

CFLAGS ?= -g -O2
STD    := -std=c23 -Wall -Wextra -Wpedantic
SAN    := -fsanitize=address,undefined -fno-omit-frame-pointer
# Allow anonymous structs in unions.
CXXWARN := -Wall -Wextra -Wpedantic -Wno-nested-anon-types
TESTCC   = $(CC) $(STD) -g -O1 $(SAN)

SRC     := $(filter-out src/runtime.c,$(wildcard src/*.c))
# Embedded in the generator, not compiled into it.
RUNTIME := src/runtime.h src/runtime.c
LIB     := $(filter-out src/main.c,$(SRC))
TESTBIN := $(patsubst tests/test_%.c,build/test_%,$(wildcard tests/test_*.c))
GENBIN  := build/mcp_traffic build/mcp_trusted build/mcp_layout \
           build/mcp_two_versions build/cxx17 build/cxx20 \
           build/mcp_choose build/extras build/meta build/two_headers \
           build/with_runtime build/keys build/keys_trusted \
           build/inline build/inline_trusted \
           build/members build/members_trusted \
           build/rx_match build/rx_cxx17 build/rx_cxx20 build/rx_sim build/rx_diff

.PHONY: all check clean bootstrap
all: build/schemac

build:
	@mkdir -p build

build/schemac: $(SRC) $(RUNTIME) src/ucd.bin src/meta/js.h src/meta/schemac.json | build
	$(CC) $(STD) $(CFLAGS) -o $@ $(SRC)

# Bootstrap the tracked schema reader from the 2020-12 meta-schema and our extensions.
META := $(patsubst %,-r %,$(wildcard src/meta/2020-12/*.json)) src/meta/schemac.json

# Compare against the working copy used to build schemac.
bootstrap: build/schemac
	@cp src/meta/js.h build/js.h.prev
	./build/schemac -p Js -o src/meta $(META)
	@cmp -s build/js.h.prev src/meta/js.h \
		&& echo "bootstrap: src/meta/js.h reproduces" \
		|| { echo "bootstrap: src/meta/js.h was stale, and has been regenerated" >&2; \
		     exit 1; }

# Only the Unicode update downloads data.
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
	./build/ucd $(UCD_DIR) > build/ucd.bin
	mv build/ucd.bin src/ucd.bin

build/test_%: tests/test_%.c $(LIB) | build
	$(TESTCC) -Isrc -o $@ $< $(LIB)

build/test_runtime: tests/test_runtime.c src/runtime.c | build
	$(TESTCC) -Isrc -o $@ $^

MCP      := examples/mcp/2026-07-28/mcp.h
MCP_2025 := examples/mcp/2025-06-18/mcp20250618.h

# Define before check expands its prerequisites.
EXAMPLES := build/ex_server build/ex_client

build/ex_%: examples/mcp/%.c $(MCP)
	$(CC) $(STD) $(CFLAGS) -o $@ $<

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
	./build/schemac --embed-schema -o examples $<

examples/mcp/2024-11-05/mcp20241105.h: examples/mcp/2024-11-05/schema.json build/schemac
	./build/schemac --embed-schema -p Mcp20241105 -o $(@D) $<

$(MCP_2025): examples/mcp/2025-06-18/schema.json build/schemac
	./build/schemac --embed-schema -p Mcp20250618 -o $(@D) $<

$(MCP): examples/mcp/2026-07-28/schema.json build/schemac
	./build/schemac --embed-schema -p Mcp -o $(@D) $<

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

RUNCASES := CC='$(CC)' STD='$(STD)' SAN='$(SAN)' \
            ./tests/cases.sh build/schemac

.PHONY: cases
cases: build/schemac
	@$(RUNCASES)

build/mcp_two_versions: tests/mcp_two_versions.c $(MCP) $(MCP_2025)
	$(TESTCC) -I$(dir $(MCP)) -I$(dir $(MCP_2025)) -o $@ $<

build/mcp_traffic: tests/mcp_traffic.c tests/mcp_tools_list.json $(MCP)
	$(TESTCC) -I$(dir $(MCP)) -o $@ tests/mcp_traffic.c

build/mcp_trusted: tests/mcp_traffic.c tests/mcp_tools_list.json $(MCP)
	$(TESTCC) -DSCHEMAC_VALIDATE=0 -I$(dir $(MCP)) -o $@ tests/mcp_traffic.c

build/mcp_layout: tests/layout.c $(MCP) build/keys.h
	$(TESTCC) -DSCHEMAC_PRETTY -I$(dir $(MCP)) -Ibuild -o $@ tests/layout.c

build/mcp_choose: tests/choose.c $(MCP)
	$(TESTCC) -I$(dir $(MCP)) -o $@ tests/choose.c

# test_rx includes rx.c to force simulation.
build/test_rx: tests/test_rx.c src/rx.c src/schemac.h src/ucd.bin src/base.c | build
	$(TESTCC) -Isrc -o $@ tests/test_rx.c src/base.c

build/rx_cases.c: build/test_rx
	./build/test_rx --emit $@

build/rx_sim.c: build/test_rx
	./build/test_rx --emit-sim $@

build/rx_match: build/rx_cases.c
	$(TESTCC) -Itests -o $@ $<

# Optimizing every simulation under sanitizers is slow.
build/rx_sim: build/rx_sim.c
	$(TESTCC) -O0 -Itests -o $@ $<

build/rx_cxx%: build/rx_cases.c
	$(CXX) -std=c++$* $(CXXWARN) -g -O1 $(SAN) -Itests -x c++ -o $@ $<

# RX_DIFF sets the pattern seed, pattern count and subjects per pattern.
RX_DIFF ?= 1 400 300

build/rx_diff_gen: tests/rx_diff.c tests/rx_backtrack.c src/rx.c src/schemac.h src/ucd.bin \
                   src/base.c | build
	$(TESTCC) -Isrc -o $@ tests/rx_diff.c src/base.c

build/rx_diff.c: build/rx_diff_gen
	./build/rx_diff_gen $(RX_DIFF) $@

build/rx_diff: build/rx_diff.c
	$(TESTCC) -O0 -Itests -o $@ $<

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
build/cxx%: tests/cxx.cpp $(MCP) build/in.h
	$(CXX) -std=c++$* $(CXXWARN) -g -O1 $(SAN) -I$(dir $(MCP)) -Ibuild -Itests -o $@ $<

# Each stamp covers a header and its validator .inc file.
build/val_emit: tests/val_emit.c $(LIB) $(RUNTIME) | build
	$(CC) $(STD) -g -O1 -Isrc -o $@ tests/val_emit.c $(LIB)

build/val/vt.stamp: build/val_emit tests/val.json
	@mkdir -p build/val
	./build/val_emit Vt tests/val.json build/val
	@touch $@

build/val/mv.stamp: build/val_emit examples/mcp/2026-07-28/schema.json
	@mkdir -p build/val
	./build/val_emit Mv examples/mcp/2026-07-28/schema.json build/val \
	    Tool JSONRPCMessage PrimitiveSchemaDefinition ServerResult
	@touch $@

build/test_val: tests/test_val.c build/val/vt.stamp build/val/mv.stamp | build
	$(TESTCC) -Ibuild/val -Itests -o $@ tests/test_val.c

build/ex.h: build/schemac tests/extras.json
	./build/schemac -p Ex -o build tests/extras.json

build/extras: tests/extras.c build/ex.h
	$(TESTCC) -Ibuild -o $@ tests/extras.c

build/keys.h: build/schemac tests/keys.json
	./build/schemac -p Keys -o build tests/keys.json

build/keys: tests/keys.c build/keys.h
	$(TESTCC) -Ibuild -o $@ tests/keys.c

build/keys_trusted: tests/keys.c build/keys.h
	$(TESTCC) -DSCHEMAC_VALIDATE=0 -Ibuild -o $@ tests/keys.c

# Values stored in place, under validation and without it.
build/in.h: build/schemac tests/inline.json
	./build/schemac -p In -o build tests/inline.json

build/inline: tests/inline.c build/in.h
	$(TESTCC) -Ibuild -o $@ tests/inline.c

build/inline_trusted: tests/inline.c build/in.h
	$(TESTCC) -DSCHEMAC_VALIDATE=0 -Ibuild -o $@ tests/inline.c

build/members.h: build/schemac tests/members.json
	./build/schemac -p Members -o build tests/members.json

build/members: tests/members.c build/members.h
	$(TESTCC) -Ibuild -o $@ tests/members.c

build/members_trusted: tests/members.c build/members.h
	$(TESTCC) -DSCHEMAC_VALIDATE=0 -Ibuild -o $@ tests/members.c

build/meta: tests/meta.c src/meta/js.h
	$(TESTCC) -Isrc -o $@ tests/meta.c

# Serialize readers of src/meta/js.h with bootstrap under -j.
$(TESTBIN) build/meta build/val_emit: | bootstrap

build/with_runtime: tests/with_runtime.c build/ex.h $(RUNTIME)
	$(CC) $(STD) -fsyntax-only -DRUNTIME_FIRST -Ibuild -Isrc $<
	$(TESTCC) -Ibuild -Isrc -o $@ $< src/runtime.c

# Inspect the object to exclude C runtime and sanitizer symbols.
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
