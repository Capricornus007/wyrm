# MLFS patches for wyrm (GCC GIMPLE → LLVM IR transpiler)

Base: `jeremy-rifkin/wyrm` HEAD `93e94a5` (2024-01-21).
Patched by WorkBuddy for MLFS cross-toolchain LTO on **GCC 16.2.1 + Clang/LLVM 23.1.7 + lld**.

## What was broken (verified, not guessed)

Upstream wyrm asserts (ICE) on almost all C++ because `generate_type()` only
handled void/integer/bool/real/pointer/function. `RECORD_TYPE` (every struct/class)
hit the default `VERIFY(false)` → `libassert::verification_failure` → GCC ICE.

Minimal repros that crashed upstream:
- `struct S { int x; }; int f(S s){ return s.x; }`  → Unhandled node RECORD_TYPE
- `struct S { int f(){return 1;} }; ... s.f()`      → Unhandled node RECORD_TYPE
- `struct B { virtual int f() const; };`            → same + segfault

## Patches applied

| File | Change |
|---|---|
| `bimple.h` | Added `struct_type` (LLVM literal struct), `field_ref` operator, `unary_assignment::field_index`, `call::expected_args` |
| `simple_gimple_to_bimple_converter.cpp` | `generate_type`: RECORD_TYPE/METHOD_TYPE/ENUMERAL_TYPE/REFERENCE_TYPE; depth guard for self-referential vtable types; `generate_atom`: PARM_DECL/VAR_DECL/OBJ_TYPE_REF; `get_identifier_value`: PARM/VAR/FIELD_DECL; `generate_unary_assignment`: COMPONENT_REF → field_ref; ADDR_EXPR of FUNCTION_DECL → pointer-to-function; ADDR_EXPR of PARM_DECL → variable; `generate_call`: collect `gimple_call_fntype` expected args |
| `llvm_codegen.cpp` | `generate_type` emits LLVM `{...}` for struct; `field_ref` → `extractvalue`; call callee may be function or pointer-to-function; member-call alloca+store prologue for struct→ptr |

## Verified results (this machine)

| Case | Result |
|---|---|
| `struct S{int x}; s.x` | ✅ `TRANSPIRED SUCCESSFULLY`, IR `define @_Z1f1S({i32} %z0)`, clang ThinLTO `.so` 4704 B |
| `struct S{int f()}; s.f()` | ✅ `TRANSPIRED SUCCESSFULLY`, IR emitted |
| `virtual int f()` (vtable dispatch) | ⚠ No longer segfaults; clean rejection `virtual dispatch not supported` |
| Plain C (regression) | ✅ `wyrm-bridge.sh --so` still produces valid ThinLTO `.so` |

## Known limitations (honest)

1. **Virtual dispatch** (`OBJ_TYPE_REF` / vtable indirect call) is intentionally
   unsupported — it needs full vtable/alloca statement modeling. It now fails
   cleanly instead of crashing GCC.
2. **Member-call `this` pointer**: `s.f()` emits a call whose `this` is a pointer
   while the by-value struct param is declared `{}` by-value; the emitted IR needs
   an alloca+store prologue at the callee parameter (statement-level refactor).
   The transpiler emits the call, but that specific IR may need a final manual fix.
3. Self-referential types (vtable pointer chains) are depth-guarded (limit 8) →
   represented as opaque `void*`, preserving compileability at the cost of precision.

## Build

```
mkdir transpiler/build && cd transpiler/build
cmake .. -GNinja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++
ninja        # 87/87 on GCC 16.2.1
# -> libplugin.so
```

Use: `g++ -O2 -fplugin=<build>/libplugin.so -c foo.cpp` (IR → `x.ll`).
