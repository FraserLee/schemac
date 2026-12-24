#!/bin/bash
# Run the example client and server over a pipe and return FIFO.
set -u

bin=${1:?usage: tests/examples.sh <build-dir>}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

checks=0
want() { # <description> <pattern>
    checks=$((checks + 1))
    grep -q "$2" "$work/out" && return 0
    printf '\n  the pair did not %s\n' "$1" >&2
    sed 's/^/  | /' "$work/out" >&2
    exit 1
}

mkfifo "$work/back"

# Use a process group so a timeout kills both ends of the FIFO.
set -m

# Use stdin/stdout for transport and capture both programs' stderr.
(
    set -o pipefail
    "$bin/ex_client" < "$work/back" 2> "$work/out" \
        | "$bin/ex_server" 2>> "$work/out" > "$work/back"
) &
pair=$!

# Either side waiting on bytes the other will never send would hang the build.
for _ in $(seq 100); do
    kill -0 "$pair" 2>/dev/null || break
    sleep 0.1
done
if kill -0 "$pair" 2>/dev/null; then
    kill -9 -"$pair" 2>/dev/null
    printf '\n  the pair did not finish in 10s\n' >&2
    sed 's/^/  | /' "$work/out" >&2
    exit 1
fi

# Captured rather than tested inline: inside `if ! wait`, $? is the negation's.
checks=$((checks + 1))
wait "$pair" && status=0 || status=$?
if [ "$status" -ne 0 ]; then
    printf '\n  the pair exited %d\n' "$status" >&2
    sed 's/^/  | /' "$work/out" >&2
    exit 1
fi

want "read the discover reply" 'server speaks 2025-11-25, offers tools: yes'
want "list the server's one tool" '^tool add -- Add two integers\.$'
want "get its tool call answered" '^add(2, 40) -> 42$'

echo "$checks checks passed"
