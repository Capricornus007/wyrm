#!/bin/bash
# 驗證 wyrm-lto：GCC LTO → Wyrm LLVM IR → clang+lld，輸出需與 GCC 原生編譯一致。
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
DRIVER="$TOP/wyrm-lto"
PLUGIN="${WYRM_PLUGIN:-$TOP/build/libplugin.so}"
CLANG="${CLANG:-clang}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

gcc -O1 -o "$TMP/gcc-ref" "$HERE/main.c" "$HERE/lib.c"
WYRM_PLUGIN="$PLUGIN" "$DRIVER" -O1 -o "$TMP/wyrm" "$HERE/main.c" "$HERE/lib.c"
WYRM_PLUGIN="$PLUGIN" "$DRIVER" --emit-llvm -O1 -o "$TMP/out.ll" "$HERE/main.c" "$HERE/lib.c"

ref=$("$TMP/gcc-ref")
got=$("$TMP/wyrm")
printf 'GCC : %s\nWyrm: %s\n' "$ref" "$got"
[ "$ref" = "$got" ] || { echo "FAIL: 輸出不一致" >&2; exit 1; }
grep -q '^target triple = "x86_64-unknown-linux-gnu"$' "$TMP/out.ll"
grep -q '^define .*@main(' "$TMP/out.ll"

# 單一 TU（cc1 / -c）模式：每個 TU 各自輸出 LLVM IR，再由 clang+lld 連結
WYRM_PLUGIN="$PLUGIN" "$DRIVER" --emit-llvm -c -O1 -o "$TMP/main.cc1.ll" "$HERE/main.c"
WYRM_PLUGIN="$PLUGIN" "$DRIVER" --emit-llvm -c -O1 -o "$TMP/lib.cc1.ll" "$HERE/lib.c"
clang -fuse-ld=lld -O1 "$TMP/main.cc1.ll" "$TMP/lib.cc1.ll" -o "$TMP/wyrm-cc1"
got_cc1=$("$TMP/wyrm-cc1")
printf 'Wyrm(cc1): %s\n' "$got_cc1"
[ "$ref" = "$got_cc1" ] || { echo "FAIL: cc1 模式輸出不一致" >&2; exit 1; }
echo "PASS: GCC LTO → Wyrm IR → clang+lld 與 GCC 原生輸出一致（LTO 與 cc1 模式）"
