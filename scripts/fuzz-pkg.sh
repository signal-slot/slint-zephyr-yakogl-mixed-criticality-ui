#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Fuzz the package parser and signature verifier on the host with libFuzzer + ASan.
#   scripts/fuzz-pkg.sh [seconds] [corpus dir]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SECS=${1:-60}; CORPUS=${2:-$ROOT/build/fuzz/corpus}
OUT=$ROOT/build/fuzz; mkdir -p "$OUT" "$CORPUS"
CC=${CC:-clang}
# a key of its own: the fuzzer needs a valid signature, not the checkout's key
[ -e "$OUT/fz.pem" ] || python3 "$ROOT/sdk/tools/pkgtool.py" keygen --out-key "$OUT/fz.pem" --out-pub "$OUT/fz.pub" >/dev/null
python3 "$ROOT/sdk/tools/pkgtool.py" header --pub "$OUT/fz.pub" --name dev > "$OUT/key.inc"
# seed corpus: a valid package and its tampered variants
head -c 3000 /dev/urandom > "$OUT/payload.bin"
echo '{"app_id":"fz","version":"1.0.0","capabilities":["log"],"stack_bytes":4096}' > "$OUT/app.json"
python3 "$ROOT/sdk/tools/pkgtool.py" sign --key "$OUT/fz.pem" --manifest "$OUT/app.json" --elf "$OUT/payload.bin" --out "$CORPUS/good.pkg" >/dev/null
for m in elf manifest signature key; do python3 "$ROOT/sdk/tools/pkgtool.py" tamper --mode $m --in "$CORPUS/good.pkg" --out "$CORPUS/bad_$m.pkg"; done
$CC -g -O1 -fsanitize=fuzzer,address,undefined -I"$ROOT/include" -I"$ROOT/third_party/monocypher" -I"$OUT" \
  -o "$OUT/pkg_fuzz" "$ROOT/tests/fuzz/pkg_fuzz.c" "$ROOT/lib/pkg/pkg.c" \
  "$ROOT/third_party/monocypher/monocypher.c" "$ROOT/third_party/monocypher/monocypher-ed25519.c"
"$OUT/pkg_fuzz" -max_total_time="$SECS" -max_len=8192 "$CORPUS" 2>&1 | tail -5
