#!/bin/sh
# The fast check of the pre-push hook and of CI: types, then lints, then bandage.
set -eu
cd "$(dirname "$0")/.."
PATH="$HOME/.blood/bin:$HOME/.local/bin:$PATH"
blood pkg fetch
blood check
# `blood lint` exits 1 for advice and warnings too, and the code has some. Only errors, or a crash, fail here.
out=$(mktemp)
trap 'rm -f "$out"' EXIT
status=0
blood lint > "$out" 2>&1 || status=$?
if [ "$status" -gt 1 ] || grep -qE ': error|^error' "$out" || { [ "$status" = 1 ] && ! grep -qE ': (advice|warning) lint' "$out"; }; then
    cat "$out"
    exit 1
fi
echo "ok: lint ($(grep -c ': warning lint' "$out" || true) warnings, no errors)"
if command -v bandage >/dev/null 2>&1; then
    bandage .
    echo "ok: bandage"
else
    echo "skip: bandage (not installed)"
fi
