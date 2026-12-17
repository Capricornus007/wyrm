# wyrm 的 MLFS 補丁說明

> 這是 [jeremy-rifkin/wyrm](https://github.com/jeremy-rifkin/wyrm)（GCC GIMPLE → LLVM IR 翻譯器）的修改版，
> 由 WorkBuddy 為 MLFS 的「跨工具鏈 LTO」需求修補。
> 原版基準：HEAD `93e94a5`（2024-01-21）。
> 測試環境：GCC 16.2.1 + Clang/LLVM 23.1.7 + lld。

## 一、原版哪裡壞了（實測，不是猜的）

原版碰到幾乎所有 C++ 都會讓 GCC 直接編譯失敗（internal compiler error）：
`generate_type()` 只認得 void、整數、布林、實數、指標、函式這六種型別；
遇到 `RECORD_TYPE`（每一個 struct、class 都是）就掉進預設的 `VERIFY(false)`，
libassert 丟出 verification_failure，GCC 於是崩潰。

會讓原版崩潰的最小例子：

| 例子 | 原版反應 |
|---|---|
| `struct S { int x; }; int f(S s) { return s.x; }` | Unhandled node `RECORD_TYPE` |
| `struct S { int f() { return 1; } }; ... s.f()` | Unhandled node `RECORD_TYPE` |
| `struct B { virtual int f() const; }; ...` | 同上，之後還會 segfault |

## 二、補了什麼

| 檔案 | 改動 |
|---|---|
| `bimple.h` | 新增 `struct_type`（欄位清單）；新增運算子 `field_ref`；`unary_assignment` 加 `field_index`；`call` 加 `expected_args` |
| `simple_gimple_to_bimple_converter.cpp` | `generate_type` 認得 `RECORD_TYPE`、`METHOD_TYPE`、`ENUMERAL_TYPE`、`REFERENCE_TYPE`，並加遞迴深度保護；`generate_atom` 認得 `PARM_DECL`、`VAR_DECL`、`OBJ_TYPE_REF`；`get_identifier_value` 認得參數、變數、欄位；`COMPONENT_REF` → `field_ref` 並算欄位索引；`&FUNCTION_DECL` → 指標（pointer-to-function）；`&參數` → 變數；`generate_call` 記錄被呼叫端期望的參數型別 |
| `llvm_codegen.cpp` | `struct_type` 印成 LLVM 的 `{...}`；`field_ref` → `extractvalue`；呼叫不限定「指標指到函式」；成員呼叫補 `alloca + store`（結構 → 指標） |

用白話講，每一項在修什麼：

### 1. 讓 struct、class 可以被翻譯
- `bimple.h` 新增 `struct_type` 型別（欄位清單）；LLVM 輸出成 `{...}` 這種結構型別。
- `generate_type()` 認得 `RECORD_TYPE`，把每個欄位（`FIELD_DECL`）展開成一個欄位型別。

### 2. 讀寫 struct 的欄位（`s.x`）
- 新的運算子 `field_ref`：GCC 的 GIMPLE 用 `COMPONENT_REF` 表示「取哪個欄位」，
  轉成 LLVM 的 `extractvalue`（從結構值裡拿出第 N 個欄位）。
- `unary_assignment` 增加 `field_index` 記住是第幾個欄位。

### 3. enum、C++ reference、成員函式型別
- `ENUMERAL_TYPE` 當成整數（跟它底層的整數型別一樣）。
- `REFERENCE_TYPE`（例如 `const B&`）當成指標（LLVM IR 沒有「參考」，只有指標）。
- `METHOD_TYPE`（C++ 成員函式的型別）用 `TYPE_ARG_TYPES` 取參數型別；
  原本 `FUNCTION_TYPE` 用 `DECL_ARGUMENTS` 會對型別節點 segfault，也改成 `TYPE_ARG_TYPES`。

### 4. 參數、區域變數、取位址
- `PARM_DECL`、`VAR_DECL`、`FIELD_DECL` 都能產生 atom／名稱。
- `&x`（`ADDR_EXPR`）：
  - 對一般參數或變數 → 當成變數用（不再誤當成全域 `@x`）。
  - 對函式（`FUNCTION_DECL`）→ 指標（pointer-to-function）型別。

### 5. 防止遞迴爆掉（自我指向的型別）
- C++ 的 vtable 指標會讓型別互相指向自己（class B → 欄位 vptr → 型別 vtable → …）。
- 加深度保護：超過 8 層就當成 `void*`（不透明指標）；寧可精確度少一點，也不要無限遞迴、segfault。

### 6. 呼叫（call）記錄被呼叫端期望的參數型別
- `bimple::call` 新增 `expected_args`（從 `gimple_call_fntype` 的 `TYPE_ARG_TYPES` 取得），
  用來判斷某個參數是不是該傳指標。

## 三、實測結果（這台機器）

| 案例 | 結果 |
|---|---|
| `struct S{int x};` 讀 `s.x` | ✅ 成功（TRANSPIRED SUCCESSFULLY）；IR `@_Z1f1S({i32} ...)`；clang ThinLTO 可產出 `.so`（4704 bytes） |
| `struct S{int f();}; s.f()` | ⚠ 有轉出 IR（兩個函式都出來了），但 `this` 指標約定還沒對上，clang 目前不接受（見限制 2） |
| `virtual int f()`（vtable 呼叫） | ⚠ 不再 segfault；改成明確拒絕：`virtual dispatch not supported` |
| 原本的純 C 案例（回歸測試） | ✅ `wyrm-bridge.sh --so` 仍能產出合法的 ThinLTO `.so` |

## 四、已知限制（老實說）

1. **虛擬函式呼叫（virtual dispatch）還沒做**：GCC 的 GIMPLE 用 `OBJ_TYPE_REF` 表示，
   需要完整的 vtable／間接呼叫模型。現在會明確報「不支援」，不再讓 GCC 崩潰。
2. **成員函式呼叫的 `this` 指標**：`s.f()` 會把呼叫轉出來，但目前被呼叫端的參數宣告成
   「結構值」、呼叫端傳的是「指標」，型別對不上；需要在被呼叫端補 `alloca + store`
   （或在參數上加 byval 約定）。這是陳述式（statement）層次的改動。
3. **自我指向的型別**（vtable 指標鏈）用深度 8 的保護降級成 `void*`：可編譯但不精確。

## 五、怎麼編

```
mkdir -p transpiler/build && cd transpiler/build
cmake .. -GNinja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++
ninja        # 在 GCC 16.2.1 上 87/87 全過
# 產物：libplugin.so
```

用法：`g++ -O2 -fplugin=<build>/libplugin.so -c foo.cpp`，IR 會寫到目前目錄的 `x.ll`。
