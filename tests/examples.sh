#!/bin/bash
# Runs examples/client.c against examples/server.c the way their header
# comments say to, over a pipe and a fifo for the way back.
#
# Building them was not enough. The pair was failing at runtime for several
# commits -- the client never sent the per-request _meta the schema requires --
# while `make check` stayed green, because a build-only rule catches an example
# that stops compiling and nothing else.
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

# Job control, so the pair lands in a process group of its own and a timeout can
# take both halves down. Without it `kill` reaches the subshell and leaves two
# orphans blocked on the fifo.
set -m

# Requests go to the server's stdin, replies back through the fifo. stdout is
# the transport, so what a human reads is on stderr, from both sides.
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
