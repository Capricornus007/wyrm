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


# 4) arithmetic / shifts / div / compare / conversions
cat > "$TMP/s4.cpp" <<'EOF'
int add(int a, int b) { return a + b; }
unsigned uadd(unsigned a, unsigned b) { return a + b; }
int smul(int a, int b) { return a * b; }
int sdiv(int a, int b) { return a / b; }
unsigned udiv(unsigned a, unsigned b) { return a / b; }
int smod(int a, int b) { return a % b; }
int shl(int a, int b) { return a << b; }
int sar(int a, int b) { return a >> b; }
unsigned lsr(unsigned a, unsigned b) { return a >> b; }
int cmp_lt(int a, int b) { return a < b; }
unsigned ucmp_lt(unsigned a, unsigned b) { return a < b; }
double i2d(int a) { return (double)a; }
int d2i(double a) { return (int)a; }
long sextw(int a) { return (long)a; }
EOF
cat > "$TMP/d4.cpp" <<'EOF'
#include <cstdio>
int add(int,int); unsigned uadd(unsigned,unsigned); int smul(int,int);
int sdiv(int,int); unsigned udiv(unsigned,unsigned); int smod(int,int);
int shl(int,int); int sar(int,int); unsigned lsr(unsigned,unsigned);
int cmp_lt(int,int); unsigned ucmp_lt(unsigned,unsigned);
double i2d(int); int d2i(double); long sextw(int);
int main(){
  printf("%d %u %d %d %u %d %d %d %u %d %u %.1f %d %ld\n",
    add(3,4), uadd(4294967295u,2), smul(-3,7), sdiv(-7,2), udiv(7,2), smod(-7,2),
    shl(1,5), sar(-8,1), lsr(2147483648u,1), cmp_lt(-1,1), ucmp_lt(4294967295u,1),
    i2d(-5), d2i(-3.7), sextw(-9));
  return 0;
}
EOF
run_case arith "$TMP/s4.cpp" "$TMP/d4.cpp"


# 5) floating point + loop/phi
cat > "$TMP/s5.cpp" <<'EOF'
double dcalc(double a) { return a * 1.5 + 0.25; }
float fcalc(float a) { return a / 2.0f; }
int sum(int n) { int s = 0; for(int i = 0; i < n; i++) s += i; return s; }
EOF
cat > "$TMP/d5.cpp" <<'EOF'
#include <cstdio>
double dcalc(double); float fcalc(float); int sum(int);
int main(){ printf("%.3f %.3f %d\n", dcalc(2.0), fcalc(5.0f), sum(10)); return 0; }
EOF
run_case float-loop "$TMP/s5.cpp" "$TMP/d5.cpp"


# 6) virtual dispatch: second vfunc (vtable slot != 0)
cat > "$TMP/s6.cpp" <<'EOF'
struct B { virtual int f() { return 1; } virtual int g() { return 10; } };
struct D : B { int f() { return 2; } int g() { return 20; } };
int callf(B *b) { return b->f(); }
int callg(B *b) { return b->g(); }
EOF
cat > "$TMP/d6.cpp" <<'EOF'
#include <cstdio>
struct B { virtual int f(); virtual int g(); };
int B::f(){ return 1; } int B::g(){ return 10; }
int callf(B*); int callg(B*);
struct D : B { int f() override { return 2; } int g() override { return 20; } };
int main(){ D d; printf("%d %d\n", callf(&d), callg(&d)); return 0; }
EOF
run_case virtual-slot2 "$TMP/s6.cpp" "$TMP/d6.cpp" "-lstdc++"


# 7) multi-field struct pointer writes
cat > "$TMP/s7.cpp" <<'EOF'
struct P { int a; int b; };
int pw(P *p) { p->a = 3; p->b = 4; return p->a * 10 + p->b; }
EOF
cat > "$TMP/d7.cpp" <<'EOF'
#include <cstdio>
struct P { int a; int b; };
int pw(P*);
int main(){ P p; printf("%d\n", pw(&p)); return 0; }
EOF
run_case multi-field-ptr "$TMP/s7.cpp" "$TMP/d7.cpp"

# 8) nested struct + local multi-field
cat > "$TMP/s8.cpp" <<'EOF'
struct In { int v; };
struct Out { In i; int k; };
int nf() { Out o; o.i.v = 5; o.k = 6; return o.i.v * 10 + o.k; }
EOF
cat > "$TMP/d8.cpp" <<'EOF'
#include <cstdio>
extern "C" int _Z2nfv();
int main(){ printf("%d\n", _Z2nfv()); return 0; }
EOF
run_case nested-struct "$TMP/s8.cpp" "$TMP/d8.cpp"

# 9) boolean logic (&&)
cat > "$TMP/s9.cpp" <<'EOF'
int bl(int a, int b) { return (a < b) && (b < 10); }
EOF
cat > "$TMP/d9.cpp" <<'EOF'
#include <cstdio>
int bl(int,int);
int main(){ printf("%d %d %d\n", bl(3,5), bl(3,20), bl(9,5)); return 0; }
EOF
run_case bool-and "$TMP/s9.cpp" "$TMP/d9.cpp"


# 10) real precision/compare + bool (i1)
cat > "$TMP/s10.cpp" <<'EOF'
double d3(double a) { return a / 3.0; }
int dcmp(double a, double b) { return a < b; }
int fcmp(float a, float b) { return a == b; }
int btest(int a) { bool x = a > 0; bool y = !x; return y ? 1 : 0; }
EOF
cat > "$TMP/d10.cpp" <<'EOF'
#include <cstdio>
double d3(double); int dcmp(double,double); int fcmp(float,float); int btest(int);
int main(){
  printf("%.17g %d %d %d %d\n", d3(1.0), dcmp(1.0,2.0), dcmp(2.0,1.0), fcmp(0.5f,0.5f), btest(-3));
  return 0;
}
EOF
run_case real-bool "$TMP/s10.cpp" "$TMP/d10.cpp"


# 11) 16-byte all-integer struct by-value: SysV ABI i64-pair coercion.
#     big(v) -> 30 exercises the callee coercion (definition takes i64 pairs);
#     wrapper() builds a Big and calls big(v) -> 30 exercises the caller path.
cat > "$TMP/s11.cpp" <<'EOF'
struct Big { int a,b,c,d; };
int big(Big v) { return v.a + v.b*2 + v.c*3 + v.d*4; }
int wrapper() { Big v; v.a=1; v.b=2; v.c=3; v.d=4; return big(v); }
EOF
cat > "$TMP/d11.cpp" <<'EOF'
#include <cstdio>
struct Big { int a,b,c,d; };
int big(Big);
extern "C" int _Z7wrapperv();
int main(){ Big v; v.a=1; v.b=2; v.c=3; v.d=4; printf("%d %d\n", big(v), _Z7wrapperv()); return 0; }
EOF
run_case big-struct-abi "$TMP/s11.cpp" "$TMP/d11.cpp"

exit $fail
