#!/bin/bash
# Run the schemas in tests/cases against tests/EXPECT, then the two example programs.
set -u

build=${1:?usage: tests/run.sh <build folder>}
tests=$(dirname "$0")
CC=${CC:-cc}
STD=${STD:--std=c23 -Wall -Wextra -Wpedantic}
SAN=${SAN:--fsanitize=address,undefined -fno-sanitize-recover -fno-omit-frame-pointer}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

checks=0
failures=0
bugs=0
bad() { # <row> <what went wrong> [evidence]
    failures=$((failures + 1))
    printf '\n  %s\n    %s\n' "$1" "$2" >&2
    [ -z "${3-}" ] || printf '%s\n' "$3" | sed 's/^/    | /' >&2
}

# --- the round trips ----------------------------------------------------------
#
# One program holds every header, each under its own prefix, and runs every row.

cat > "$work/head.c" <<'C'
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static jmp_buf trap;
static char    out[1 << 16];

// Names a caller may already have.
struct Str { int hex4, scan_ws; };
typedef struct Str Count, Arena;

[[noreturn]] static void fail(const char *err, const char *what)
{
    snprintf(out, sizeof out, *what ? "!%s %s" : "!%s", err, what);
    longjmp(trap, 1);
}
C

cat > "$work/tail.c" <<'C'
static const struct {
    const char *row, *in, *want;
    void      (*run)(char *buf, size_t n, struct Arena *data, struct Arena *scratch);
} rows[] = {
#include "rows.inc"
};

// Print the rows that went wrong. Name each on stderr first, in case it ends the run.
int main(void)
{
    static char mem[2][1 << 18];
    for (volatile size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        if (!SCHEMAC_VALIDATE && *rows[i].want == '!') continue;
        fprintf(stderr, "%s\n", rows[i].row);
        memset(mem, 0xbe, sizeof mem);
        size_t n   = strlen(rows[i].in);
        char  *buf = memcpy(malloc(n + !n), rows[i].in, n); // no NUL
        struct Arena data = arena(mem[0], sizeof mem[0]), scratch = arena(mem[1], sizeof mem[1]);
        if (!setjmp(trap)) rows[i].run(buf, n, &data, &scratch);
        if (strcmp(out, rows[i].want) != 0) printf("%s\t%s\n", rows[i].row, out);
        free(buf);
    }
    return 0;
}
C

# Write the header of case $name as c$id.h. A folder named after the case holds
# documents for -r.
generate() {
    local also=() f P=C$id
    for f in "$tests/cases/./$name"/*.json; do [ -f "$f" ] && also+=(-r "$f"); done
    "$build/schemac" -p "$P" --embed-schema -o "$work" ${also+"${also[@]}"} \
          "$tests/cases/$name.json" > "$work/c$id.msg" 2>&1 || return
    tr -s ' \n' ' ' < "$work/c$id.h" | grep -oE "c${id}_(de|en)code_[a-z0-9_]+\([^)]*\);" |
        sed -E 'h; s/([(,] *)[^,()]*[ *]([a-z]+)/\1\2/g; G; s/\n/ \/\/ /' > "$work/c$id.calls"
    cat >> "$work/head.c" <<C

#define ${P}_IMPLEMENTATION
#include "c$id.h"
static const char *const c${id}_err[] = {
$(sed -n "/^enum ${P}Err {/,/^};/s/^ *${P}_ERR_\([A-Z0-9]*\).*/    [${P}_ERR_\1] = \"\1\",/p" "$work/c$id.h")
};
void schemac_c${id}_fail_hook(const char *at, enum ${P}Err e) { (void)at; fail(c${id}_err[e], ""); }
#ifdef SCHEMAC__${P}_ENC_FAIL
void schemac_c${id}_enc_fail_hook(const char *what, enum ${P}Err e) { fail(c${id}_err[e], what); }
#endif
C
}

# Define c$id_$def, which reads $def (the root when empty) and writes it to out. Each
# call passes, for every parameter in the prototype, the variable of that name.
codec() {
    local type dec enc
    if [ -n "$def" ]; then dec=$(grep -m1 "_decode_.*struct C$id$def \*out" "$work/c$id.calls")
    else dec=$(grep -m1 "_decode_${name//-/_}(" "$work/c$id.calls" ||
               grep -m1 "_decode_" "$work/c$id.calls")
    fi || return
    type=${dec##*struct } type=${type% \**}
    enc=${dec%%(*}
    enc=$(grep -m1 "^${enc/decode/encode}(" "$work/c$id.calls")
    cat >> "$work/head.c" <<C
static void c${id}_$def(char *buf, size_t n, struct Arena *data, struct Arena *scratch)
{
    static struct $type value, *v = &value;
    memset(v, 0xbe, sizeof value);
    { struct $type *out = v; (void)data; (void)scratch; ${dec%% //*} }
    size_t cap = sizeof out;
    ${enc%% //*}
}
C
}

# Append a row for the program. \xNN stands for a byte that EXPECT cannot hold.
round_trip() { # <text> <input> <output>
    local field
    printf '{' >> "$work/rows"
    for field; do
        field=${field//\\/\\\\}
        printf '"%s", ' "${field//\"/\\\"}" >> "$work/rows"
    done
    echo "c${id}_$def}," >> "$work/rows"
}

declares() { # <identifier>, which spells the prefix SC_
    sed -n '/^\/\/ --- types /,/^\/\/ --- decode /p' "$work/c$id.h" |
        grep -qE "(^|[ *])${1/#SC_/C${id}_} *([;:,=[]|$)"
}

names=() # by id
defs=' '
id=0
while read -r want name detail; do
    case ${want:-#} in '#'*) continue;; esac
    row="$want $name $detail"
    checks=$((checks + 1))
    case $want in bug:*) bugs=$((bugs + 1)); want=${want#bug:};; esac
    def=
    case $name in *:*) def=${name#*:}; name=${name%:*};; esac

    [ "${names[id]-}" = "$name" ] ||
        for id in ${!names[@]} -1; do [ "$id" -lt 0 ] || [ "${names[id]}" != "$name" ] || break; done
    if [ "$id" -lt 0 ]; then
        id=${#names[@]}
        names+=("$name")
        generate
    fi
    if [ "$want" = refuse ]; then
        [ ! -f "$work/c$id.h" ] || bad "$row" "schemac accepted it"
        grep -qF -- "$detail" "$work/c$id.msg" ||
            bad "$row" "schemac did not say so" "$(cat "$work/c$id.msg")"
        continue
    fi
    [ -f "$work/c$id.h" ] || { bad "$row" "schemac wrote no header" "$(cat "$work/c$id.msg")"; continue; }

    case $want in
    clean)   ;; # compiled with the rest
    nodec)   ! grep -q "^void c${id}_decode_" "$work/c$id.h" || bad "$row" "it has a decoder now";;
    says)    grep -qF -- "$detail" "$work/c$id.msg" ||
                 bad "$row" "schemac did not say so" "$(cat "$work/c$id.msg")";;
    ident)   declares "$detail" || bad "$row" "the types do not declare it";;
    noident) ! declares "$detail" || bad "$row" "the types declare it";;
    rt)
        case $defs in *" $id:$def "*) ;; *)
            defs="$defs$id:$def "
            codec || { bad "$row" "there is no decoder to call"; continue; };;
        esac
        round_trip "$row" "${detail%% -> *}" "${detail##* -> }";;
    *)  bad "$row" "there is no such outcome";;
    esac
done < "$tests/EXPECT"

for f in "$tests"/cases/*.json; do
    name=$(basename "$f" .json)
    case " ${names[*]} " in *" $name "*) ;; *) bad "$name" "EXPECT has no row for it";; esac
done

cat "$work/head.c" "$work/tail.c" > "$work/rt.c"
sed -E 's/\\\\x([0-9a-f]{2})/\\x\1""/g' "$work/rows" > "$work/rows.inc"
for v in 0 1; do
    { $CC $STD -Werror -g -O0 $SAN -DSCHEMAC_VALIDATE=$v -c -o "$work/rt$v.o" "$work/rt.c" &&
          $CC $SAN -o "$work/rt$v" "$work/rt$v.o"; } 2> "$work/cc$v" &
done
wait
for v in 0 1; do
    mode="with SCHEMAC_VALIDATE=$v"
    [ -x "$work/rt$v" ] || { bad "$mode" "the headers do not compile" "$(head -30 "$work/cc$v")"; continue; }
    "$work/rt$v" > "$work/wrong" 2> "$work/log" ||
        bad "$mode" "the run ended early, on this row" \
            "$(awk '/^(bug:)?rt / { s = "" } { s = s $0 "\n" } END { printf "%s", s }' "$work/log" | head -20)"
    while IFS=$'\t' read -r row got; do bad "$row" "$mode it produced $got"; done < "$work/wrong"
done

leaks=$(nm -g "$work/rt1.o" | awk '$2 == "T" { print $3 }' |
        grep -vE '^_?(c[0-9]+_(de|en)code_.*|schemac_c[0-9]+_(enc_)?fail_hook|main)$')
[ -z "$leaks" ] || bad "names" "the headers export more than their functions" "$leaks"

# --- the examples -------------------------------------------------------------

mkfifo "$work/back"
checks=$((checks + 1))
limit() { perl -e 'alarm 10; exec @ARGV' "$@"; }
( set -o pipefail
  limit "$build/ex_client" < "$work/back" 2> "$work/said" |
      limit "$build/ex_server" > "$work/back" 2>> "$work/said" ) 2> /dev/null ||
    bad "the example programs" "they exited $?" "$(cat "$work/said")"
for line in 'server speaks 2025-11-25, offers tools: yes' 'tool add -- Add two integers.' \
            'add(2, 40) -> 42'; do
    grep -qF -- "$line" "$work/said" || bad "$line" "the example programs did not say so" "$(cat "$work/said")"
done

[ "$failures" -eq 0 ] || { printf '\n%d of %d checks failed\n' "$failures" "$checks" >&2; exit 1; }
echo "$checks checks passed, $bugs pinning known bugs"
