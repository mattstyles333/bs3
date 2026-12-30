#!/usr/bin/env bash
# Builds s0 and the pure-Blood bench binary, and takes the rivals from their official images. Needs Docker and Blood 0.0.28.
#   setup.sh DIR
set -euo pipefail
mkdir -p "$1"; bin=$(realpath "$1")
cd "$(dirname "$0")/.."
export PATH="$HOME/.blood/bin:$PATH" BLOOD_CC="$HOME/.local/opt/llvm-23/bin/clang"
for x in "rustfs/rustfs:1.1.0 /usr/bin/rustfs" "chrislusf/seaweedfs:4.59 /usr/bin/weed"; do
  image=${x%% *}; file=${x##* }
  [ -e "$bin/$(basename "$file")" ] && continue
  c=$(docker create "$image"); docker cp "$c:$file" "$bin/"; docker rm "$c" >/dev/null
done
blood pkg fetch
blood build bench.main --release -o "$bin/bench"
blood build server.main --release --opt 3 --lto thin -o "$bin/s0"
"$bin/bench" aiload gen -traces "$bin/traces" >"$bin/traces.sha256"
# lane, start, verb, key, offset, length, part size, parts at once
cd "$bin/traces"
for i in $(seq 0 7);  do printf '0\t-1\tPUT\tup/one-%d\t0\t67108864\t0\t0\n' "$i"; done >upload-1.tsv
for i in $(seq 0 47); do printf '%d\t-1\tPUT\tup/many-%d\t0\t67108864\t0\t0\n' $((i % 16)) "$i"; done >upload-16.tsv
printf '0\t-1\tPUT\tup/5g\t0\t5368709120\t0\t0\n' >upload-5g.tsv
printf '0\t-1\tGET\tup/5g\t0\t5368709120\t0\t0\n' >read-5g.tsv
