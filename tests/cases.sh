#!/bin/bash
# Run the schema cases defined in tests/cases/EXPECT.
set -u

gen=${1:?usage: tests/cases.sh <schemac> <cases-dir>}
dir=${2:?usage: tests/cases.sh <schemac> <cases-dir>}
driver=$(dirname "$0")/case_rt.c
# Fail if the test table cannot be read.
[ -r "$dir/EXPECT" ] || { echo "tests/cases.sh: cannot read $dir/EXPECT" >&2
                          exit 1; }

CC=${CC:-cc}
STD=${STD:--std=c23 -Wall -Wextra -Wpedantic}
SAN=${SAN:--fsanitize=address,undefined -fno-omit-frame-pointer}

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# Compilation diagnostics need only -fsyntax-only.
printf '#define SC_IMPLEMENTATION\n#define SCHEMAC_DEFAULTS\n#include "sc.h"\n' \
    > "$work/tu.c"

checks=0
failures=0
bugs=0
row=''
bad() { # <what went wrong> [evidence]
    failures=$((failures + 1))
    printf '\n  %s\n    %s' "$row" "$1" >&2
    if [ $# -gt 1 ] && [ -n "$2" ]; then
        printf '\n%s' "$(printf '%s' "$2" | sed 's/^/    | /')" >&2
    fi
}

# --- the outcomes -------------------------------------------------------------

# Store generator output in $msg, status in $genrc and headers in $out.
generate() {
    out=$work/$name
    rm -rf "$out"
    mkdir -p "$out"
    msg=$("$gen" -p Sc -o "$out" "$dir/$name.json" 2>&1)
    genrc=$?
}

compile() { # -> $ccout, and the status in $ccrc
    ccout=$($CC $STD -fsyntax-only -I"$out" "$work/tu.c" 2>&1)
    ccrc=$?
}

# Search type declarations only; JSON keys elsewhere could match renamed members.
declares() { # <identifier>
    sed -n '/^\/\/ --- types /,/^\/\/ --- decode /p' "$out/sc.h" |
        grep -qE "(^|[ *])$1 *([;:,=[]|$)"
}

# Discover the public decoder, decode the instance and re-encode it.
roundtrip() { # <instance> -> $rtout, status in $rtrc
    local dec type
    dec=$(sed -n 's/^void \(sc_decode_[a-z0-9_]*\)(.*/\1/p' "$out/sc.h" |
          head -1)
    if [ -z "$dec" ]; then
        bad "the header has no public decoder to call"
        return 1
    fi
    type=$(sed -n "/^void $dec(/,/);/p" "$out/sc.h" |
           sed -n 's/.*struct \(Sc[A-Za-z0-9_]*\) \*out[);]*$/\1/p')

    printf '%s' "$1" > "$out/instance.json"
    sed -n '/^enum ScErr {/,/^};/s/^ *SC_ERR_\([A-Z0-9]*\).*/[SC_ERR_\1] = "\1",/p' \
        "$out/sc.h" > "$out/errname.h"
    # -fno-sanitize-recover so that a `!ub` row reads the same run from a bare
    # shell as it does under check's UBSAN_OPTIONS.
    rtout=$($CC $STD -g -O1 $SAN -fno-sanitize-recover=all -I"$out" \
        -DCASE_INSTANCE="\"$out/instance.json\"" \
        -DCASE_TYPE="struct $type" \
        -DCASE_DECODE="$dec" \
        -DCASE_ENCODE="${dec/decode/encode}" \
        -o "$out/rt" "$driver" 2>&1)
    if [ $? -ne 0 ]; then
        bad "the round-trip driver did not build" "$rtout"
        return 1
    fi
    rtout=$("$out/rt" 2>&1)
    rtrc=$?
    return 0
}

# --- the table ----------------------------------------------------------------

seen=' '
while read -r want name detail; do
    case ${want:-#} in '#'*) continue;; esac
    row="$want $name"
    seen="$seen$name "
    checks=$((checks + 1))

    if [ ! -f "$dir/$name.json" ]; then
        bad "there is no such case"
        continue
    fi
    # bug: marks a known defect without changing how the outcome is checked.
    case $want in bug:*) bugs=$((bugs + 1));; esac
    want=${want#bug:}

    generate
    if [ "$want" = refuse ]; then
        if [ "$genrc" -eq 0 ]; then
            bad "schemac accepted it" "$msg"
        elif ! printf '%s' "$msg" | grep -qF -- "$detail"; then
            bad "schemac refused it, but not saying \"$detail\"" "$msg"
        fi
        continue
    fi
    if [ "$genrc" -ne 0 ] || [ ! -f "$out/sc.h" ]; then
        bad "schemac wrote no header" "$msg"
        continue
    fi

    case $want in
    clean)
        compile
        [ "$ccrc" -eq 0 ] || bad "the header does not compile" "$ccout"
        [ "$ccrc" -eq 0 ] && [ -n "$ccout" ] &&
            bad "the header compiles, with a diagnostic" "$ccout"
        ;;
    warn)
        compile
        if [ "$ccrc" -ne 0 ]; then
            bad "the header does not compile at all" "$ccout"
        elif ! printf '%s' "$ccout" | grep -qF -- "$detail"; then
            bad "no warning saying \"$detail\"" "${ccout:-no diagnostics}"
        fi
        ;;
    nocc)
        compile
        if [ "$ccrc" -eq 0 ]; then
            bad "the header compiles now" "${ccout:-no diagnostics}"
        elif ! printf '%s' "$ccout" | grep -qF -- "$detail"; then
            bad "it fails to compile, but not saying \"$detail\"" "$ccout"
        fi
        ;;
    nodec)
        grep -q '^void sc_decode_' "$out/sc.h" &&
            bad "the header now declares a public decoder"
        ;;
    ident|noident)
        if [ -z "$detail" ]; then
            bad "the row needs an identifier"
        elif declares "$detail"; then
            [ "$want" = noident ] && bad "the types declare \"$detail\""
        else
            [ "$want" = ident ] && bad "the types declare no \"$detail\""
        fi
        ;;
    rt)
        case $detail in
        *' -> '*) ;;
        *) bad "the row needs <instance> -> <output>"; continue;;
        esac
        inst=${detail%% -> *}
        expect=${detail##* -> }
        roundtrip "$inst" || continue
        if [ "$expect" = '!ub' ]; then
            [ "$rtrc" -eq 0 ] &&
                bad "the sanitizers did not fire" "$rtout"
            [ "$rtrc" -ne 0 ] &&
                ! printf '%s' "$rtout" | grep -qE 'runtime error|Sanitizer' &&
                bad "it died, but not under a sanitizer" "$rtout"
        elif [ "$rtout" != "$expect" ]; then
            bad "it produced $(printf '%s' "$rtout" | head -1), not $expect" \
                "$rtout"
        fi
        ;;
    *)
        bad "EXPECT names no outcome \"$want\""
        ;;
    esac
done < "$dir/EXPECT"

# Require an EXPECT row for every schema.
for f in "$dir"/*.json; do
    name=$(basename "$f" .json)
    row="(no row) $name"
    case $seen in *" $name "*) continue;; esac
    checks=$((checks + 1))
    bad "the case has no row in EXPECT"
done

if [ "$failures" -ne 0 ]; then
    printf '\n%d/%d checks failed\n' "$failures" "$checks" >&2
    exit 1
fi
echo "$checks checks passed, $bugs pinning known bugs"
