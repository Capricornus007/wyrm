#!/bin/bash
# verify-diff.sh - wyrm 防靜默算錯閘門
# 每個案例：(1) g++17 + wyrm plugin 轉出 x.ll
#           (2) clang24 -x ir 檢查 IR 合法
#           (3) GCC 實編執行 vs wyrm IR(clang 編) 執行，輸出必須逐字相同
# 用法: GCC_FULL=... CLANG24=... ./verify-diff.sh
set -u
ROOT=$(cd "$(dirname "$0")" && pwd)
GCC=${GCC_FULL:-/mnt/rpool/work/install/gcc-full/bin/g++}
CLANG=${CLANG24:-/mnt/rpool/work/install/llvm-full/bin/clang}
PLUGIN=${PLUGIN:-$ROOT/build/libplugin.so}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

run_case() { # $1=name  $2=src.cpp  $3=driver.cpp  $4=extra link flags
  local name=$1 src=$2 drv=$3 flags=${4:-}
  local d="$TMP/$name"; mkdir -p "$d"; cp "$src" "$d/t.cpp"; cp "$drv" "$d/drv.cpp"
  ( cd "$d" || exit 1
    rm -f x.ll
    "$GCC" -O0 -fplugin="$PLUGIN" -c t.cpp -o /dev/null >/dev/null 2>&1 || { echo "$name: transpile FAIL"; exit 1; }
    [ -s x.ll ] || { echo "$name: no x.ll"; exit 1; }
    "$CLANG" -x ir -c x.ll -o t_wyrm.o 2>/dev/null || { echo "$name: IR invalid"; exit 1; }
    "$GCC" -O0 t.cpp drv.cpp $flags -o real 2>/dev/null || { echo "$name: gcc link FAIL"; exit 1; }
    ./real > out_gcc 2>/dev/null
    "$CLANG" t_wyrm.o drv.cpp $flags -o wyrm 2>/dev/null || { echo "$name: wyrm link FAIL"; exit 1; }
    ./wyrm > out_wyrm 2>/dev/null
    if cmp -s out_gcc out_wyrm; then echo "$name: PASS ($(tr -d '\n' < out_gcc))";
    else echo "$name: MISMATCH gcc=$(cat out_gcc) wyrm=$(cat out_wyrm)"; exit 1; fi
  ) || fail=1
}

# 1) struct value read: f(S s)->s.x
cat > "$TMP/s1.cpp" <<'EOF'
struct S { int x; };
int f(S s) { return s.x; }
EOF
cat > "$TMP/d1.cpp" <<'EOF'
#include <cstdio>
struct S { int x; };
int f(S s);
int main(){ S s; s.x = 5; printf("%d\n", f(s)); return 0; }
EOF
run_case struct-read "$TMP/s1.cpp" "$TMP/d1.cpp"

# 2) member call: s.x=7; s.f() -> 7
cat > "$TMP/s2.cpp" <<'EOF'
struct S { int x; int f() { return x; } };
int g() { S s; s.x = 7; return s.f(); }
EOF
cat > "$TMP/d2.cpp" <<'EOF'
#include <cstdio>
extern "C" int _Z1gv();
int main(){ printf("%d\n", _Z1gv()); return 0; }
EOF
run_case member-call "$TMP/s2.cpp" "$TMP/d2.cpp"

# 3) virtual dispatch through real vtable of D: g(&d) -> 2
cat > "$TMP/s3.cpp" <<'EOF'
struct B { virtual int f() { return 1; } };
struct D : B { int f() { return 2; } };
int g(B *b) { return b->f(); }
EOF
cat > "$TMP/d3.cpp" <<'EOF'
#include <cstdio>
struct B { virtual int f(); };
int B::f(){ return 1; }
int g(B *b);
struct D : B { int f() override { return 2; } };
int main(){ D d; printf("%d\n", g(&d)); return 0; }
EOF
run_case virtual-call "$TMP/s3.cpp" "$TMP/d3.cpp" "-lstdc++"

exit $fail
