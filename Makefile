# Requires GNU make.

CFLAGS ?= -g -O2
STD    := -std=c23 -Wall -Wextra -Wpedantic
SAN    := -fsanitize=address,undefined -fno-sanitize-recover -fno-omit-frame-pointer
TESTCC   = $(CC) $(STD) -g -O0 $(SAN)

SRC     := $(filter-out src/runtime.c,$(wildcard src/*.c))
# Embedded in the generator, not compiled into it.
RUNTIME := src/runtime.h src/runtime.c
TESTS   := build/test_runtime build/generated build/generated_trusted build/generated_cxx \
           build/test_rx build/rx

.PHONY: all check clean bootstrap
all: build/schemac

build:
	@mkdir -p build

META  := src/meta-schema
JS    := js2020-12 js2019-09 jsDraft-07 jsDraft-06 jsDraft-04 jsDraft-03

build/schemac: $(SRC:src/%.c=build/%.o)
	$(CC) $(CFLAGS) -o $@ $^

build/%.o: src/%.c src/schemac.h src/draft.h $(RUNTIME) src/ucd.bin $(JS:%=$(META)/%.h) \
           $(META)/schemac.json LICENSE | build
	$(CC) $(STD) $(CFLAGS) -c -o $@ $<

# Bootstrap the tracked schema readers from the published meta-schemas and our extensions.
# Lowering needs an encoder for 2020-12 only.
JS_2020-12  := -p Js $(patsubst %,-r %,$(wildcard $(META)/2020-12/*.json))
R_2019-09   := --decode-only $(patsubst %,-r %,$(wildcard $(META)/2019-09/*.json))
JS_2019-09  := -p Js19 $(R_2019-09)
JS_Draft-07 := -p Js07 $(R_2019-09) -r $(META)/draft-07/schema.json
JS_Draft-06 := -p Js06 $(R_2019-09) -r $(META)/draft-06/schema.json
JS_Draft-04 := -p Js04 $(R_2019-09) -r $(META)/draft-04/schema.json
JS_Draft-03 := -p Js03 $(R_2019-09) -r $(META)/draft-03/schema.json

# Compare against the working copies used to build schemac.
bootstrap: build/schemac
	@mkdir -p build/js && cp $(JS:%=$(META)/%.h) build/js
	$(foreach j,$(JS),./build/schemac $(JS_$(j:js%=%)) -r $(META)/schemac.json \
	    -o $(META)/$(j).h $(META)/$(j).json &&) true
	@for j in $(JS); do cmp -s build/js/$$j.h $(META)/$$j.h || stale="$$stale $$j.h"; done; \
	 [ -z "$$stale" ] && echo "bootstrap: $(JS:%=%.h) reproduce" \
		|| { echo "bootstrap:$$stale was stale, and has been regenerated" >&2; \
		     rm build/schemac; exit 1; }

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
	$(CC) $(STD) $(SAN) -o build/ucd src/tools/ucd.c
	./build/ucd $(UCD_DIR) > build/ucd.bin
	mv build/ucd.bin src/ucd.bin

MCP      := examples/mcp/2026-07-28/mcp.h
MCP_2025 := examples/mcp/2025-06-18/mcp20250618.h

# Define before check expands its prerequisites.
EXAMPLES := build/ex_server build/ex_client

build/ex_%: examples/mcp/%.c $(MCP)
	$(TESTCC) -o $@ $<

GALLERY := $(patsubst %.json,%.h,$(wildcard examples/*.json)) \
           examples/mcp/2024-11-05/mcp20241105.h $(MCP_2025) $(MCP)

.PHONY: gallery
gallery: $(GALLERY)
	@for h in $(GALLERY); do \
	    p=$$(basename $$h .h | tr 'a-z' 'A-Z'); \
	    printf '#define %s_IMPLEMENTATION\n#define SCHEMAC_DEFAULTS\n#include "%s"\n' \
	        $$p $$h | $(CC) $(STD) -Werror -I. -fsyntax-only -x c - || exit 1; \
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

check: bootstrap gallery $(TESTS) $(EXAMPLES)
	@for t in $(filter-out build/test_rx,$(TESTS)); do printf '%-24s' $$t; ./$$t || exit 1; done
	@printf '%-24s' cases; $(RUNCASES)

RUNCASES := CC='$(CC)' STD='$(STD)' SAN='$(SAN)' ./tests/run.sh build

.PHONY: cases
cases: build/schemac $(EXAMPLES)
	@$(RUNCASES)

build/test_runtime: tests/test_runtime.c src/runtime.c src/runtime.h tests/check.h | build
	$(TESTCC) -Isrc -o $@ $< src/runtime.c

build/api.h: tests/cases/api.json build/schemac
	./build/schemac -p Api -o build $<

build/generated: tests/generated.c build/api.h tests/check.h
	$(TESTCC) -Ibuild -o $@ $<

build/generated_trusted: tests/generated.c build/api.h tests/check.h
	$(TESTCC) -DSCHEMAC_VALIDATE=0 -DSCHEMAC_PRETTY -Ibuild -o $@ $<

# C++20 scopes nested enums differently.
build/generated_cxx: tests/generated.c build/api.h tests/check.h
	$(CXX) -std=c++20 -fsyntax-only -Ibuild -x c++ $<
	$(CXX) -std=c++17 -Wall -Wextra -Wpedantic -Wno-nested-anon-types -g -O0 $(SAN) \
	    -Ibuild -x c++ -o $@ $<

# It includes rx.c, whose automata are slow to build at -O0.
build/test_rx: tests/test_rx.c src/rx.c src/schemac.h src/ucd.bin src/base.c tests/check.h | build
	$(TESTCC) -O1 -Isrc -o $@ $< src/base.c

build/rx.c: build/test_rx
	@printf '%-24s' $<; ./$< $@

build/rx: build/rx.c
	$(TESTCC) -Itests -o $@ $<

SEEDS ?= 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17

.PHONY: rx_big
rx_big: build/test_rx
	@for s in $(SEEDS); do \
	    ./$< build/rx_big.c $$s 3000 400 && \
	    $(TESTCC) -Itests -o build/rx_big build/rx_big.c && ./build/rx_big || exit 1; \
	done

clean:
	rm -rf build
