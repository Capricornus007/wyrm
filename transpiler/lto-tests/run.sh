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
# 功能測試：struct／union、bitfield、volatile、switch、inline asm、全域初始化、
# 128 位元常數、struct 以值傳遞／回傳、浮點等，於 -O0／-O1／-O2 都需與 GCC 一致。
for src in features.c abi.c aliases.c; do
    for opt in -O0 -O1 -O2; do
        gcc "$opt" -o "$TMP/gcc-ref" "$HERE/$src"
        WYRM_PLUGIN="$PLUGIN" "$DRIVER" "$opt" -o "$TMP/wyrm" "$HERE/$src"
        ref=$("$TMP/gcc-ref")
        got=$("$TMP/wyrm")
        if [ "$ref" != "$got" ]; then
            printf 'FAIL: %s %s\nGCC :\n%s\nWyrm:\n%s\n' "$src" "$opt" "$ref" "$got" >&2
            exit 1
        fi
    done
done
# 多編譯單元的 static 符號（同名 static 函式／全域變數）在 LTO 與 cc1 模式
# 都不能造成多重定義；每個 TU 的 static 符號必須是 internal linkage。
gcc -O1 -o "$TMP/gcc-ref" "$HERE/statics_main.c" "$HERE/statics_a.c" "$HERE/statics_b.c"
WYRM_PLUGIN="$PLUGIN" "$DRIVER" -O1 -o "$TMP/wyrm" "$HERE/statics_main.c" "$HERE/statics_a.c" "$HERE/statics_b.c"
ref=$("$TMP/gcc-ref")
got=$("$TMP/wyrm")
if [ "$ref" != "$got" ]; then
    printf 'FAIL: statics LTO\nGCC :\n%s\nWyrm:\n%s\n' "$ref" "$got" >&2
    exit 1
fi
for f in statics_main statics_a statics_b; do
    WYRM_PLUGIN="$PLUGIN" "$DRIVER" --emit-llvm -c -O1 -o "$TMP/$f.ll" "$HERE/$f.c"
done
clang -fuse-ld=lld -O1 "$TMP/statics_main.ll" "$TMP/statics_a.ll" "$TMP/statics_b.ll" -o "$TMP/wyrm-statics-cc1"
got=$("$TMP/wyrm-statics-cc1")
if [ "$ref" != "$got" ]; then
    printf 'FAIL: statics cc1\nGCC :\n%s\nWyrm:\n%s\n' "$ref" "$got" >&2
    exit 1
fi
echo "PASS: GCC LTO → Wyrm IR → clang+lld 與 GCC 原生輸出一致（LTO、cc1 模式與功能／ABI／static linkage／symbol alias／memcmp_eq 測試）"
