#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
f=daemon/npufgd-zc.c
flags=(-std=gnu11 -Wall -Wextra -Werror -O2)
gcc "${flags[@]}" -fsyntax-only strict-source/$f
wrap=()
for symbol in open openat mmap ioctl geteuid fopen; do wrap+=("-Wl,--wrap=$symbol"); done
tmp=$(mktemp -d)
trap 'rm -f "$tmp/test"; rmdir "$tmp"' EXIT
gcc "${flags[@]}" test.c "${wrap[@]}" -o "$tmp/test"
"$tmp/test"
