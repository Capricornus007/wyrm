// warning: #include order is important because gcc didn't setup the headers right
#include <gcc-plugin.h>
#include <tree-pass.h>
#include <context.h>
#include <tree.h>
#include <tree-cfg.h>
#include <gimple.h>
#include <cgraph.h>
#include <stringpool.h>
#include <attribs.h>
#include <value-range.h>
#include <opts.h>
#include <options.h>
#include <except.h>
#include <gimple-ssa.h>
#include <tree-dfa.h>
#include <tree-ssanames.h>
#include <gimple-iterator.h>
#include <gimple-pretty-print.h>
#include <plugin-version.h>
#include <fold-const.h>
#include <internal-fn.h>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <memory>
#include <new>
#include <stack>
#include <string_view>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef ASSERT_USE_MAGIC_ENUM
#define ASSERT_USE_MAGIC_ENUM
#endif
#include <assert.hpp>
#include <fmt/core.h>
#include <fmt/ranges.h>

#include "bs.h"
#include "bimple.h"
#include "utils.h"
#include "simple_gimple_to_bimple_converter.h"
#include "wyrm_globals.h"

using namespace std::string_literals;

// done for magic enum reasons
// copied from https://chromium.googlesource.com/chromiumos/third_party/gcc/+/refs/heads/factory-rambi-6420.B/gcc/gimple.h#71
enum class gimple_rhs_class_class {
    GIMPLE_INVALID_RHS,	/* The expression cannot be used on the RHS.  */
    GIMPLE_TERNARY_RHS,	/* The expression is a ternary operation.  */
    GIMPLE_BINARY_RHS,	/* The expression is a binary operation.  */
    GIMPLE_UNARY_RHS,	/* The expression is a unary operation.  */
    GIMPLE_SINGLE_RHS	/* The expression is a single object (an SSA
                            name, a _DECL, a _REF, etc.  */
};

// done for magic enum reasons
enum class gimple_code_class {
#define DEFGSCODE(SYM, STRING, STRUCT)	SYM,
#include "gimple.def"
#undef DEFGSCODE
    LAST_AND_UNUSED_GIMPLE_CODE
};

class simple_gimple_to_bimple_converter::impl {
public:
    // 2026-12-25：目前正在轉換的 GCC function，供 GIMPLE_SWITCH 查 basic block 使用。
    function* current_fun = nullptr;
    // 2026-12-25：.DIVMOD 的結果是實部商、虛部餘數（皆為完整寬度），
    // 與 .ADD_OVERFLOW 的 { iN, i1 } 不同；記錄這些 SSA 名稱。
    std::unordered_set<std::string> full_complex_names;
    // 2026-12-25：診斷訊息用的目前全域變數名稱。
    std::string current_global_name;

    // 2026-12-25：非 TREE_PUBLIC 或 hidden visibility（核心 hidden.h）的符號
    // 不會被 interpose，即使在 -fPIC 下也可標成 dso_local。
    bool decl_is_implicit_dso_local(tree decl) {
        if(!decl) return false;
        if(!TREE_PUBLIC(decl)) return true;
        return DECL_VISIBILITY(decl) == VISIBILITY_HIDDEN;
    }
    void record_symbol_dso_local(const std::string& name, tree decl) {
        if(wyrm_globals::dso_local || decl_is_implicit_dso_local(decl)) {
            wyrm_globals::dso_local_symbols.insert(name);
        }
        // 2026-12-25：static 函式／變數（!TREE_PUBLIC）在 LLVM IR 必須是
        // internal linkage，否則多個編譯單元的同名 static 符號會多重定義。
        if(decl) {
            if(!TREE_PUBLIC(decl)) {
                wyrm_globals::internal_symbols.insert(name);
            } else if(DECL_WEAK(decl)) {
                wyrm_globals::weak_symbols.insert(name);
            }
        }
    }

    std::size_t type_size(tree type) {
        if(TYPE_SIZE(type) == NULL_TREE || TREE_CODE(TYPE_SIZE(type)) != INTEGER_CST) {
            VERIFY(false, "型別沒有固定大小（不完整型別或 VLA）", get_tree_code_name(TREE_CODE(type)));
        }
        return TREE_INT_CST_LOW(TYPE_SIZE(type));
    }

    // 2026-12-25：全域初始值編碼用的輔助函式。
    uint64_t tree_type_bits(tree type) {
        if(type == NULL_TREE || TYPE_SIZE(type) == NULL_TREE ||
           TREE_CODE(TYPE_SIZE(type)) != INTEGER_CST) {
            return 0;
        }
        return static_cast<uint64_t>(TREE_INT_CST_LOW(TYPE_SIZE(type)));
    }

    static void write_bits(
        std::vector<uint8_t>& bytes,
        uint64_t bit_offset,
        const uint8_t* src,
        uint64_t nbits
    ) {
        for(uint64_t i = 0; i < nbits; i++) {
            uint64_t dst = bit_offset + i;
            if(dst / 8 >= bytes.size()) break;
            uint8_t bit = static_cast<uint8_t>((src[i / 8] >> (i % 8)) & 1u);
            if(bit) {
                bytes[dst / 8] |= static_cast<uint8_t>(1u << (dst % 8));
            } else {
                bytes[dst / 8] &= static_cast<uint8_t>(~(1u << (dst % 8)));
            }
        }
    }

    bool extract_address_target(
        tree node,
        std::string& symbol,
        bool& is_function,
        int64_t& addend
    ) {
        if(node == NULL_TREE) return false;
        switch(TREE_CODE(node)) {
            case COMPOUND_LITERAL_EXPR:
                // 2026-12-25：靜態複合字面值（C99 compound literal）在最佳化後
                // 仍可能以 COMPOUND_LITERAL_EXPR 包住匿名 VAR_DECL，例如
                // drivers/gpu/drm/i915/i915_pmu.c 的 I915_PMU_FORMAT_ATTR。
                return extract_address_target(
                    COMPOUND_LITERAL_EXPR_DECL(node), symbol, is_function, addend
                );
            case VAR_DECL:
            case FUNCTION_DECL:
            case PARM_DECL:
            case RESULT_DECL:
                symbol = decl_name(node);
                is_function = (TREE_CODE(node) == FUNCTION_DECL);
                return !symbol.empty();
            case STRING_CST: {
                std::string bytes(TREE_STRING_POINTER(node), TREE_STRING_LENGTH(node));
                symbol = wyrm_globals::intern_string(std::move(bytes));
                is_function = false;
                addend = 0;
                return true;
            }
            case ARRAY_REF: {
                if(!extract_address_target(TREE_OPERAND(node, 0), symbol, is_function, addend)) {
                    return false;
                }
                tree idx = TREE_OPERAND(node, 1);
                if(!idx || TREE_CODE(idx) != INTEGER_CST) return false;
                int64_t i = static_cast<int64_t>(TREE_INT_CST_LOW(idx));
                tree low = TREE_OPERAND(node, 2);
                int64_t lo = (low && TREE_CODE(low) == INTEGER_CST)
                    ? static_cast<int64_t>(TREE_INT_CST_LOW(low)) : 0;
                addend += (i - lo) * static_cast<int64_t>(element_byte_size(TREE_TYPE(node)));
                return true;
            }
            case COMPONENT_REF: {
                if(!extract_address_target(TREE_OPERAND(node, 0), symbol, is_function, addend)) {
                    return false;
                }
                tree field = TREE_OPERAND(node, 1);
                if(!field || TREE_CODE(field) != FIELD_DECL) return false;
                uint64_t bitpos = static_cast<uint64_t>(int_bit_position(field));
                if(bitpos % 8 != 0) return false;
                addend += static_cast<int64_t>(bitpos / 8);
                return true;
            }
            case MEM_REF: {
                if(!extract_constant_address(TREE_OPERAND(node, 0), symbol, is_function, addend)) {
                    return false;
                }
                tree off = TREE_OPERAND(node, 1);
                if(!off || TREE_CODE(off) != INTEGER_CST) return false;
                addend += static_cast<int64_t>(TREE_INT_CST_LOW(off));
                return true;
            }
            case TARGET_MEM_REF: {
                if(!extract_constant_address(TMR_BASE(node), symbol, is_function, addend)) {
                    return false;
                }
                if(TMR_OFFSET(node)) {
                    if(TREE_CODE(TMR_OFFSET(node)) != INTEGER_CST) return false;
                    addend += static_cast<int64_t>(TREE_INT_CST_LOW(TMR_OFFSET(node)));
                }
                if(TMR_INDEX(node)) {
                    if(TREE_CODE(TMR_INDEX(node)) != INTEGER_CST) return false;
                    int64_t idx = static_cast<int64_t>(TREE_INT_CST_LOW(TMR_INDEX(node)));
                    int64_t step = (TMR_STEP(node) && TREE_CODE(TMR_STEP(node)) == INTEGER_CST)
                        ? static_cast<int64_t>(TREE_INT_CST_LOW(TMR_STEP(node))) : 1;
                    addend += idx * step;
                }
                if(TMR_INDEX2(node)) {
                    if(TREE_CODE(TMR_INDEX2(node)) != INTEGER_CST) return false;
                    addend += static_cast<int64_t>(TREE_INT_CST_LOW(TMR_INDEX2(node)));
                }
                return true;
            }
            default:
                return false;
        }
    }

    bool extract_constant_address(
        tree expr,
        std::string& symbol,
        bool& is_function,
        int64_t& addend
    ) {
        if(expr == NULL_TREE) return false;
        switch(TREE_CODE(expr)) {
            case ADDR_EXPR:
                return extract_address_target(TREE_OPERAND(expr, 0), symbol, is_function, addend);
            case NOP_EXPR:
            case CONVERT_EXPR:
            case VIEW_CONVERT_EXPR:
            case NON_LVALUE_EXPR:
                return extract_constant_address(TREE_OPERAND(expr, 0), symbol, is_function, addend);
            case PLUS_EXPR:
            case POINTER_PLUS_EXPR: {
                tree a = TREE_OPERAND(expr, 0);
                tree b = TREE_OPERAND(expr, 1);
                if(TREE_CODE(b) == INTEGER_CST &&
                   extract_constant_address(a, symbol, is_function, addend)) {
                    addend += static_cast<int64_t>(TREE_INT_CST_LOW(b));
                    return true;
                }
                if(TREE_CODE(a) == INTEGER_CST &&
                   extract_constant_address(b, symbol, is_function, addend)) {
                    addend += static_cast<int64_t>(TREE_INT_CST_LOW(a));
                    return true;
                }
                return false;
            }
            default:
                return false;
        }
    }

    // 2026-12-25：診斷用：把初始值運算式的樹狀鏈（例如
    // addr_expr -> component_ref -> array_ref -> var_decl(...)）印出來。
    std::string describe_tree_chain(tree node) {
        std::string out;
        for(int depth = 0; node && depth < 24; depth++) {
            if(depth) out += " -> ";
            out += get_tree_code_name(TREE_CODE(node));
            switch(TREE_CODE(node)) {
                case COMPONENT_REF:
                case ARRAY_REF:
                case BIT_FIELD_REF:
                case MEM_REF:
                case TARGET_MEM_REF:
                case NOP_EXPR:
                case CONVERT_EXPR:
                case VIEW_CONVERT_EXPR:
                case NON_LVALUE_EXPR:
                case ADDR_EXPR:
                case POINTER_PLUS_EXPR:
                case PLUS_EXPR:
                    node = TREE_OPERAND(node, 0);
                    continue;
                case VAR_DECL:
                case PARM_DECL:
                case RESULT_DECL:
                case FUNCTION_DECL:
                case LABEL_DECL:
                    out += "(" + decl_name(node) + ")";
                    return out;
                case INTEGER_CST:
                    return out + "(const)";
                case CONSTRUCTOR:
                    return out + "(ctor)";
                case STRING_CST:
                    return out + "(str)";
                default:
                    return out;
            }
        }
        return out;
    }

    void encode_initializer_value(
        tree value,
        uint64_t bit_offset,
        uint64_t width_bits,
        std::vector<uint8_t>& bytes,
        std::vector<bimple::global_reloc>& relocs
    ) {
        if(value == NULL_TREE || value == error_mark_node) return;
        while(TREE_CODE(value) == VIEW_CONVERT_EXPR || TREE_CODE(value) == NON_LVALUE_EXPR) {
            value = TREE_OPERAND(value, 0);
        }
        tree vtype = TREE_TYPE(value);
        if(TREE_CODE(value) == CONSTRUCTOR) {
            walk_initializer(value, bit_offset, width_bits, bytes, relocs);
            return;
        }
        // 2026-12-25：位址常數可能被 NOP_EXPR/CONVERT_EXPR 包住（例如 `(void *)&var`），
        // 先拆掉轉型再嘗試解析成符號重定位。
        tree addr_candidate = value;
        while(TREE_CODE(addr_candidate) == NOP_EXPR || TREE_CODE(addr_candidate) == CONVERT_EXPR) {
            addr_candidate = TREE_OPERAND(addr_candidate, 0);
        }
        // 2026-12-25：標籤位址（&&label），例如 BPF JIT 的 jumptable。
        if(TREE_CODE(addr_candidate) == ADDR_EXPR &&
           TREE_CODE(TREE_OPERAND(addr_candidate, 0)) == LABEL_DECL) {
            std::string fn_name;
            int bb_index = -1;
            VERIFY(resolve_label_address(TREE_OPERAND(addr_candidate, 0),
                                          fn_name, bb_index),
                   "無法解析標籤位址", current_global_name);
            VERIFY(bit_offset % 8 == 0, "指標初始值未對齊位元組", current_global_name);
            bimple::global_reloc r;
            r.offset = bit_offset / 8;
            r.symbol = fn_name;
            r.is_label = true;
            r.label_bb = bb_index;
            relocs.push_back(std::move(r));
            return;
        }
        if(TREE_CODE(addr_candidate) == ADDR_EXPR ||
           TREE_CODE(addr_candidate) == POINTER_PLUS_EXPR ||
           TREE_CODE(addr_candidate) == PLUS_EXPR ||
           TREE_CODE(addr_candidate) == MEM_REF ||
           TREE_CODE(addr_candidate) == TARGET_MEM_REF) {
            std::string symbol;
            bool is_fn = false;
            int64_t addend = 0;
            if(extract_constant_address(addr_candidate, symbol, is_fn, addend)) {
                VERIFY(!symbol.empty(), "位址初始值缺少符號", current_global_name);
                VERIFY(bit_offset % 8 == 0, "指標初始值未對齊位元組", current_global_name);
                bimple::global_reloc r;
                r.offset = bit_offset / 8;
                r.symbol = symbol;
                r.addend = addend;
                r.is_function = is_fn;
                relocs.push_back(std::move(r));
                return;
            }
        }
        if(TREE_CODE(value) == RAW_DATA_CST) {
            // 2026-12-25：GCC 15+ 的字串／位元組初始值可能是 RAW_DATA_CST 片段。
            VERIFY(bit_offset % 8 == 0, "RAW_DATA_CST 未對齊位元組", current_global_name);
            uint64_t pos = bit_offset / 8;
            const char* data = RAW_DATA_POINTER(value);
            uint64_t len = static_cast<uint64_t>(RAW_DATA_LENGTH(value));
            for(uint64_t i = 0; i < len && pos + i < bytes.size(); i++) {
                bytes[pos + i] = static_cast<uint8_t>(data[i]);
            }
            return;
        }
        if(TREE_CODE(value) == STRING_CST) {
            const char* data = TREE_STRING_POINTER(value);
            uint64_t len = static_cast<uint64_t>(TREE_STRING_LENGTH(value));
            if(width_bits > 0) {
                len = std::min<uint64_t>(len, width_bits / 8);
            }
            uint64_t pos = bit_offset / 8;
            for(uint64_t i = 0; i < len && pos + i < bytes.size(); i++) {
                bytes[pos + i] = static_cast<uint8_t>(data[i]);
            }
            return;
        }
        if(vtype && TREE_CODE(vtype) == POINTER_TYPE) {
            tree stripped_ptr = value;
            while(TREE_CODE(stripped_ptr) == NOP_EXPR || TREE_CODE(stripped_ptr) == CONVERT_EXPR) {
                stripped_ptr = TREE_OPERAND(stripped_ptr, 0);
            }
            if(TREE_CODE(stripped_ptr) == INTEGER_CST) {
                uint64_t v = static_cast<uint64_t>(TREE_INT_CST_LOW(stripped_ptr));
                if(v == 0) {
                    return; // null 指標 = 全零
                }
                VERIFY(bit_offset % 8 == 0, "指標初始值未對齊位元組", current_global_name);
                bimple::global_reloc r;
                r.offset = bit_offset / 8;
                r.is_absolute = true;
                r.absolute_value = v;
                relocs.push_back(r);
                return;
            }
            VERIFY(false, "無法解析指標全域初始值",
                   current_global_name,
                   get_tree_code_name(TREE_CODE(value)),
                   describe_tree_chain(value));
        }
        tree stripped = value;
        while(TREE_CODE(stripped) == NOP_EXPR || TREE_CODE(stripped) == CONVERT_EXPR) {
            stripped = TREE_OPERAND(stripped, 0);
        }
        unsigned char buf[32] = {0};
        int n = native_encode_expr(stripped, buf, sizeof(buf));
        if(n <= 0) {
            VERIFY(false, "無法編碼全域初始值元素",
                   get_tree_code_name(TREE_CODE(value)),
                   get_tree_code_name(TREE_CODE(stripped)));
        }
        uint64_t nbits = width_bits;
        if(nbits == 0 || nbits > static_cast<uint64_t>(n) * 8) {
            nbits = static_cast<uint64_t>(n) * 8;
        }
        write_bits(bytes, bit_offset, buf, nbits);
        // 若欄位寬度大於值本身且值為負數，補上符號延伸的 1 位元。
        if(width_bits > nbits && TREE_CODE(stripped) == INTEGER_CST &&
           !TYPE_UNSIGNED(TREE_TYPE(stripped)) && tree_int_cst_sign_bit(stripped)) {
            unsigned char ones[32];
            for(int i = 0; i < 32; i++) ones[i] = 0xFF;
            write_bits(bytes, bit_offset + nbits, ones, width_bits - nbits);
        }
    }

    void walk_initializer(
        tree init,
        uint64_t bit_offset,
        uint64_t limit_bits,
        std::vector<uint8_t>& bytes,
        std::vector<bimple::global_reloc>& relocs
    ) {
        if(init == NULL_TREE || init == error_mark_node) return;
        if(TREE_CODE(init) != CONSTRUCTOR) {
            encode_initializer_value(init, bit_offset, limit_bits, bytes, relocs);
            return;
        }
        tree ctype = TREE_TYPE(init);
        if(ctype == NULL_TREE) {
            VERIFY(false, "CONSTRUCTOR 缺少型別");
        }
        unsigned n = CONSTRUCTOR_NELTS(init);
        for(unsigned i = 0; i < n; i++) {
            tree index = CONSTRUCTOR_ELT(init, i)->index;
            tree value = CONSTRUCTOR_ELT(init, i)->value;
            if(value == NULL_TREE || value == error_mark_node) continue;
            uint64_t field_bit = 0;
            uint64_t field_width = 0;
            if(TREE_CODE(ctype) == ARRAY_TYPE) {
                tree elem_type = TREE_TYPE(ctype);
                uint64_t elem_bits = tree_type_bits(elem_type);
                uint64_t idx = 0;
                if(index && TREE_CODE(index) == INTEGER_CST) {
                    idx = static_cast<uint64_t>(TREE_INT_CST_LOW(index));
                } else if(index && TREE_CODE(index) == RANGE_EXPR) {
                    tree lo = TREE_OPERAND(index, 0);
                    idx = (lo && TREE_CODE(lo) == INTEGER_CST) ? TREE_INT_CST_LOW(lo) : 0;
                } else {
                    VERIFY(false, "不支援的 CONSTRUCTOR 陣列索引",
                           get_tree_code_name(TREE_CODE(index)));
                }
                field_bit = bit_offset + idx * elem_bits;
                field_width = elem_bits;
            } else if(TREE_CODE(ctype) == RECORD_TYPE ||
                      TREE_CODE(ctype) == UNION_TYPE ||
                      TREE_CODE(ctype) == QUAL_UNION_TYPE) {
                if(index && TREE_CODE(index) == FIELD_DECL) {
                    field_bit = bit_offset + static_cast<uint64_t>(int_bit_position(index));
                    if(DECL_BIT_FIELD(index)) {
                        field_width = DECL_SIZE(index)
                            ? static_cast<uint64_t>(TREE_INT_CST_LOW(DECL_SIZE(index)))
                            : tree_type_bits(TREE_TYPE(index));
                    } else {
                        field_width = tree_type_bits(TREE_TYPE(index));
                    }
                } else {
                    VERIFY(false, "不支援的 CONSTRUCTOR 欄位索引",
                           get_tree_code_name(TREE_CODE(index)));
                }
            } else {
                VERIFY(false, "不支援的 CONSTRUCTOR 型別", get_tree_code_name(TREE_CODE(ctype)));
            }
            if(TREE_CODE(value) == CONSTRUCTOR) {
                walk_initializer(value, field_bit, field_width, bytes, relocs);
            } else {
                encode_initializer_value(value, field_bit, field_width, bytes, relocs);
            }
        }
    }

    // 2026-12-25：自動儲存期的區域變數（非 static、非 extern、位於函式內），
    // 包含參數與回傳值（PARM_DECL／RESULT_DECL）。
    bool is_local_var(tree node) {
        if(TREE_CODE(node) == PARM_DECL || TREE_CODE(node) == RESULT_DECL) return true;
        if(TREE_CODE(node) != VAR_DECL) return false;
        tree ctx = DECL_CONTEXT(node);
        return ctx != NULL_TREE && TREE_CODE(ctx) == FUNCTION_DECL
            && !TREE_STATIC(node) && !DECL_EXTERNAL(node);
    }

    std::string decl_name(tree node) {
        tree n = NULL_TREE;
        // 2026-12-25：只有 FUNCTION_DECL 或靜態儲存期 VAR_DECL 才保證有
        // DECL_ASSEMBLER_NAME；對自動變數呼叫會觸發
        // lhd_set_decl_assembler_name 的 gcc_assert 崩潰。
        if(TREE_CODE(node) == FUNCTION_DECL ||
           (TREE_CODE(node) == VAR_DECL &&
            (TREE_STATIC(node) || DECL_EXTERNAL(node) || TREE_PUBLIC(node)))) {
            n = DECL_ASSEMBLER_NAME(node);
        }
        if(n == NULL_TREE) n = DECL_NAME(node);
        std::string name = gcc_str(n->identifier.id.str);
        // 2026-12-25：GCC 對使用者指定 assembler name（例如 glibc 的
        // __asm__("__isoc23_strtol")，見 varasm.cc set_user_assembler_name）
        // 會在名稱前加 '*'，代表原樣輸出、不加目標平台前綴；LLVM IR 不需要這個字元。
        if(!name.empty() && name[0] == '*') name.erase(0, 1);
        return name;
    }

    // 2026-12-25：把 LABEL_DECL 解析成 (函式符號名稱, basic block index)。
    // 先查 generate_function 預先建立的 label_blocks，找不到再用 GCC CFG 查。
    bool resolve_label_address(tree label, std::string& fn_name, int& bb_index) {
        if(!label || TREE_CODE(label) != LABEL_DECL) return false;
        tree fn_decl = DECL_CONTEXT(label);
        if(!fn_decl || TREE_CODE(fn_decl) != FUNCTION_DECL) return false;
        fn_name = decl_name(fn_decl);
        std::string label_name = DECL_NAME(label)
            ? std::string(gcc_str(DECL_NAME(label)->identifier.id.str))
            : std::string();
        auto it = wyrm_globals::label_blocks.find({fn_name, label_name});
        if(it != wyrm_globals::label_blocks.end()) {
            bb_index = it->second;
            return true;
        }
        if(function* ifun = DECL_STRUCT_FUNCTION(fn_decl)) {
            if(ifun->cfg) {
                basic_block bb = label_to_block(ifun, label);
                if(bb) {
                    bb_index = bb->index;
                    wyrm_globals::label_blocks[{fn_name, label_name}] = bb_index;
                    return true;
                }
            }
        }
        return false;
    }

    std::unique_ptr<bimple::atom> make_var_addr(tree node) {
        if(TREE_CODE(node) == VAR_DECL && DECL_HARD_REGISTER(node) &&
           !is_local_var(node)) {
            VERIFY(false, "不支援檔案範圍硬體暫存器的位址", decl_name(node));
        }
        auto ptr_type = std::make_unique<bimple::pointer>(
            generate_type(TREE_TYPE(node)), 64
        );
        uint64_t storage_bytes = 0;
        tree var_type = TREE_TYPE(node);
        // 2026-12-25：變數實際大小以 DECL_SIZE 為準。struct 含 flexible array
        // member 且靜態初始化時（例如 net/sunrpc/xprtsock.c 的 xs_tcp_transport，
        // struct xprt_class 的 netid[]），TYPE_SIZE 只有到 flexible array 之前，
        // 真正物件大小延伸的部分記在 DECL_SIZE。
        tree size_tree = DECL_SIZE(node);
        if(size_tree == NULL_TREE || TREE_CODE(size_tree) != INTEGER_CST ||
           integer_zerop(size_tree)) {
            size_tree = TYPE_SIZE(var_type);
        }
        if(size_tree == NULL_TREE) {
            // 不完整陣列（例如核心的 `extern const unsigned char _ctype[];`）
            // 或不完整型別的 extern 符號：只會用到位址，大小未知。
            storage_bytes = 0;
        } else {
            if(TREE_CODE(size_tree) != INTEGER_CST) {
                VERIFY(false, "不支援可變長度陣列（VLA）型別");
            }
            storage_bytes = TREE_INT_CST_LOW(size_tree) / 8;
            if(storage_bytes == 0) storage_bytes = 1;
        }
        if(is_local_var(node)) {
            // 區域變數用 ACE 名稱 + UID 當唯一 key，避免不同 scope 同名變數撞在一起。
            // 2026-12-25：編譯器產生的人工變數（如 RESULT_DECL／暫存） DECL_NAME 可能為 NULL，
            // 原本直接解引用會 segfault。
            std::string base_name = DECL_NAME(node)
                ? std::string(gcc_str(DECL_NAME(node)->identifier.id.str))
                : std::string("tmp");
            std::string lname = base_name + "." + std::to_string(DECL_UID(node));
            return std::make_unique<bimple::local_addr>(std::move(lname), std::move(ptr_type), storage_bytes);
        }
        std::string name = decl_name(node);
        record_symbol_dso_local(name, node);
        current_global_name = name;
        auto ae = std::make_unique<bimple::addr_expr>(std::move(name), std::move(ptr_type));
        ae->is_variable = true;
        ae->storage_size = storage_bytes;
        ae->is_array_storage = (TREE_CODE(TREE_TYPE(node)) == ARRAY_TYPE);
        ae->alignment = DECL_ALIGN(node) / BITS_PER_UNIT;
        bool is_alias = false;
        if(TREE_CODE(node) == VAR_DECL) {
            if(varpool_node* vn = varpool_node::get(node)) {
                is_alias = vn->alias;
            }
        }
        ae->is_alias = is_alias;
        // 2026-12-25：__attribute__((used)) 的變數必須進 @llvm.compiler.used，
        // 否則 LLVM GlobalDCE 會把只被模組層級 asm 或 linker section 引用的內部變數刪掉。
        ae->is_used = DECL_PRESERVE_P(node);
        if(TREE_CODE(node) == VAR_DECL) {
            const char* sec = DECL_SECTION_NAME(node);
            if(sec) ae->section = sec;
        }
        // 有實體定義（非 extern）的全域／靜態變數。alias 節點由
        // generate_aliases() 輸出 alias 定義，這裡不輸出 second definition。
        if(!DECL_EXTERNAL(node) && !is_alias) {
            ae->is_definition = true;
            tree init = DECL_INITIAL(node);
            // 2026-12-25：LTO 模式下，聚合型別的初始值會被延後存放在 LTO section，
            // DECL_INITIAL 先暫且是 error_mark_node；要用 varpool_node::get_constructor()
            // 才會從光碟讀回來。不處理的話會把所有聚合全域誤以為沒有初始值
            // （靜默變成 0），這裡一定要先取真正的 init。
            if(init == error_mark_node) {
                if(varpool_node* vn = varpool_node::get(node)) {
                    init = vn->get_constructor();
                }
            }
            bool aggregate_storage = ae->is_array_storage ||
                TREE_CODE(var_type) == RECORD_TYPE ||
                TREE_CODE(var_type) == UNION_TYPE ||
                TREE_CODE(var_type) == QUAL_UNION_TYPE;
            if(aggregate_storage) {
                // 2026-12-25：聚合型別的初始值以目標位元組＋符號重定位表示輸出，
                // 不再靜默丟成 zeroinitializer。
                ae->has_bytes_initializer = true;
                ae->initializer_bytes.assign(storage_bytes, 0);
                if(init) {
                    if(TREE_CODE(init) == CONSTRUCTOR) {
                        walk_initializer(init, 0, storage_bytes * 8,
                                          ae->initializer_bytes, ae->relocations);
                    } else if(TREE_CODE(init) == STRING_CST) {
                        int n = native_encode_expr(init, ae->initializer_bytes.data(),
                                                    static_cast<int>(storage_bytes));
                        if(n <= 0) {
                            VERIFY(false, "無法編碼聚合全域初始值", decl_name(node));
                        }
                    } else {
                        VERIFY(false, "Unsupported aggregate global initializer",
                               get_tree_code_name(TREE_CODE(init)), decl_name(node));
                    }
                }
            } else if(init) {
                if(TREE_CODE(init) == INTEGER_CST) {
                    ae->has_initializer = true;
                    ae->initializer = static_cast<uint64_t>(TREE_INT_CST_LOW(init));
                } else if(TREE_CODE(init) == REAL_CST) {
                    ae->initializer_text = stringify_real_cst(init);
                } else {
                    std::string symbol;
                    bool is_fn = false;
                    int64_t addend = 0;
                    if(extract_constant_address(init, symbol, is_fn, addend)) {
                        ae->has_bytes_initializer = true;
                        ae->initializer_bytes.assign(storage_bytes, 0);
                        if(!symbol.empty()) {
                            ae->relocations.push_back(
                                bimple::global_reloc{0, symbol, addend, is_fn}
                            );
                        }
                    } else {
                        VERIFY(false, "Unsupported global initializer",
                               get_tree_code_name(TREE_CODE(init)), decl_name(node));
                    }
                }
            }
        }
        return ae;
    }

    std::unique_ptr<bimple::atom> make_string_addr(tree str) {
        std::string bytes(TREE_STRING_POINTER(str), TREE_STRING_LENGTH(str));
        // 2026-12-25：TREE_TYPE(str) 是 ARRAY_TYPE；位址的型別應該是指向元素的指標，
        // 才不會在指標運算／比較時被誤當成聚合型別。
        tree elem = TREE_TYPE(TREE_TYPE(str));
        return std::make_unique<bimple::addr_expr>(
            wyrm_globals::intern_string(std::move(bytes)),
            std::make_unique<bimple::pointer>(generate_type(elem), 64)
        );
    }

    uint64_t element_byte_size(tree type) {
        uint64_t bytes = type_size(type) / 8;
        if(bytes == 0) bytes = 1;
        return bytes;
    }

    // 2026-12-25：取得任意 tree 節點的位址（處理 &"str"[0]、&arr[i] 等）。
    std::unique_ptr<bimple::atom> make_address_of(tree node) {
        switch(TREE_CODE(node)) {
            case STRING_CST:
                return make_string_addr(node);
            case VAR_DECL:
            case PARM_DECL:
            case RESULT_DECL:
                return make_var_addr(node);
            case COMPOUND_LITERAL_EXPR:
                return make_address_of(COMPOUND_LITERAL_EXPR_DECL(node));
            case COMPONENT_REF:
                // 2026-12-25：取結構／聯合欄位的位址（例如 `u.b[3]` 的基底
                // COMPONENT_REF）。先前落到 default 會呼叫 generate_atom 而
                // 變成「先載入整個欄位值再當位址」，型別與語意都錯。
            case MEM_REF:
            case TARGET_MEM_REF:
                return make_lvalue_address(node);
            case ARRAY_REF: {
                auto base = make_address_of(TREE_OPERAND(node, 0));
                tree idx = TREE_OPERAND(node, 1);
                uint64_t esize = element_byte_size(TREE_TYPE(node));
                auto ptr_type = std::make_unique<bimple::pointer>(generate_type(TREE_TYPE(node)), 64);
                if(idx && TREE_CODE(idx) == INTEGER_CST) {
                    int64_t i = static_cast<int64_t>(TREE_INT_CST_LOW(idx));
                    tree low = TREE_OPERAND(node, 2);
                    int64_t lo = (low && TREE_CODE(low) == INTEGER_CST)
                        ? static_cast<int64_t>(TREE_INT_CST_LOW(low)) : 0;
                    uint64_t byte_off = static_cast<uint64_t>((i - lo) * static_cast<int64_t>(esize));
                    if(byte_off == 0) {
                        return base;
                    }
                    auto off = std::make_unique<bimple::integer_constant>(
                        byte_off, std::make_unique<bimple::integer>(64, false, 64)
                    );
                    return std::make_unique<bimple::pointer_offset>(
                        std::move(base), std::move(off), 1, std::move(ptr_type)
                    );
                }
                auto idx_atom = generate_atom(idx);
                return std::make_unique<bimple::pointer_offset>(
                    std::move(base), std::move(idx_atom), esize, std::move(ptr_type)
                );
            }
            default:
                return generate_atom(node);
        }
    }

    // 2026-12-25：ARRAY_REF 取值（arr[i]、"str"[i]）。
    std::unique_ptr<bimple::atom> make_array_ref(tree node) {
        auto base = make_address_of(TREE_OPERAND(node, 0));
        tree idx = TREE_OPERAND(node, 1);
        uint64_t esize = element_byte_size(TREE_TYPE(node));
        auto elem_type = generate_type(TREE_TYPE(node));
        if(idx && TREE_CODE(idx) == INTEGER_CST) {
            int64_t i = static_cast<int64_t>(TREE_INT_CST_LOW(idx));
            tree low = TREE_OPERAND(node, 2);
            int64_t lo = (low && TREE_CODE(low) == INTEGER_CST)
                ? static_cast<int64_t>(TREE_INT_CST_LOW(low)) : 0;
            uint64_t byte_off = static_cast<uint64_t>((i - lo) * static_cast<int64_t>(esize));
            auto off = std::make_unique<bimple::integer_constant>(
                byte_off, std::make_unique<bimple::integer>(64, false, 64)
            );
            return std::make_unique<bimple::mem_ref>(
                std::move(base), std::move(off), std::move(elem_type),
                nullptr, nullptr, nullptr, nullptr,
                false, 0, 0, nullptr, is_volatile_node(node)
            );
        }
        auto zero = std::make_unique<bimple::integer_constant>(
            0, std::make_unique<bimple::integer>(64, false, 64)
        );
        auto step = std::make_unique<bimple::integer_constant>(
            esize, std::make_unique<bimple::integer>(64, false, 64)
        );
        return std::make_unique<bimple::mem_ref>(
            std::move(base), std::move(zero), std::move(elem_type),
            generate_atom(idx), std::move(step),
            nullptr, nullptr, false, 0, 0, nullptr, is_volatile_node(node)
        );
    }

    struct component_layout {
        uint64_t byte_offset = 0;
        bool is_bitfield = false;
        uint64_t bit_offset = 0;
        uint64_t bit_width = 0;
        tree unit_type = NULL_TREE;
        uint64_t unit_bits = 0;
    };

    component_layout component_layout_of(tree node) {
        component_layout info;
        tree field = TREE_OPERAND(node, 1);
        VERIFY(field && TREE_CODE(field) == FIELD_DECL, "COMPONENT_REF 缺少 FIELD_DECL");
        uint64_t bitpos = static_cast<uint64_t>(int_bit_position(field));
        if(DECL_BIT_FIELD(field)) {
            tree rep = DECL_BIT_FIELD_REPRESENTATIVE(field);
            tree unit_type = NULL_TREE;
            uint64_t unit_bitpos = 0;
            uint64_t unit_bits = 0;
            if(rep && TREE_TYPE(rep)) {
                unit_type = TREE_TYPE(rep);
                unit_bitpos = static_cast<uint64_t>(int_bit_position(rep));
                unit_bits = DECL_SIZE(rep)
                    ? static_cast<uint64_t>(TREE_INT_CST_LOW(DECL_SIZE(rep)))
                    : tree_type_bits(unit_type);
            }
            if(unit_type == NULL_TREE) {
                unit_type = DECL_BIT_FIELD_TYPE(field);
                unit_bits = unit_type ? tree_type_bits(unit_type) : 0;
                if(unit_bits == 0) unit_bits = 32;
                unit_bitpos = bitpos & ~(unit_bits - 1);
            }
            // 2026-12-25：GCC 的 bitfield representative 在整群跨不過固定整數模式時
            // （例如 pci_dev 的一段 22 位元 bitfield）會給 BLKmode 的位元組陣列型別，
            // codegen 需要可做位元運算的整數承載型別，這裡改用相同位元寬度的 unsigned 整數。
            if(unit_bits == 0) unit_bits = 32;
            if(TREE_CODE(unit_type) != INTEGER_TYPE &&
               TREE_CODE(unit_type) != BOOLEAN_TYPE &&
               TREE_CODE(unit_type) != ENUMERAL_TYPE) {
                unit_type = NULL_TREE;
            }
            info.is_bitfield = true;
            info.unit_type = unit_type;
            info.unit_bits = unit_bits;
            info.byte_offset = unit_bitpos / 8;
            info.bit_offset = bitpos - unit_bitpos;
            info.bit_width = DECL_SIZE(field)
                ? static_cast<uint64_t>(TREE_INT_CST_LOW(DECL_SIZE(field)))
                : static_cast<uint64_t>(TYPE_PRECISION(TREE_TYPE(node)));
        } else {
            VERIFY(bitpos % 8 == 0, "欄位不是位元組對齊", bitpos, decl_name(field));
            info.byte_offset = bitpos / 8;
        }
        return info;
    }

    // 2026-12-25：取得任意 lvalue tree 的位址。
    std::unique_ptr<bimple::atom> make_lvalue_address(tree node) {
        switch(TREE_CODE(node)) {
            case COMPONENT_REF: {
                auto base = make_lvalue_address(TREE_OPERAND(node, 0));
                auto info = component_layout_of(node);
                if(info.byte_offset == 0) return base;
                auto off = std::make_unique<bimple::integer_constant>(
                    info.byte_offset, std::make_unique<bimple::integer>(64, false, 64)
                );
                auto ptr_type = std::make_unique<bimple::pointer>(
                    generate_type(TREE_TYPE(node)), 64
                );
                return std::make_unique<bimple::pointer_offset>(
                    std::move(base), std::move(off), 1, std::move(ptr_type)
                );
            }
            case MEM_REF: {
                auto base = generate_atom(TREE_OPERAND(node, 0));
                auto off = generate_atom(TREE_OPERAND(node, 1));
                auto ptr_type = std::make_unique<bimple::pointer>(
                    generate_type(TREE_TYPE(node)), 64
                );
                return std::make_unique<bimple::pointer_offset>(
                    std::move(base), std::move(off), 1, std::move(ptr_type)
                );
            }
            case TARGET_MEM_REF: {
                auto ptr_type = [this] (tree t) {
                    return std::make_unique<bimple::pointer>(generate_type(TREE_TYPE(t)), 64);
                };
                std::unique_ptr<bimple::atom> addr = std::make_unique<bimple::pointer_offset>(
                    generate_atom(TMR_BASE(node)),
                    generate_atom(TMR_OFFSET(node)),
                    1,
                    ptr_type(node)
                );
                if(TMR_INDEX(node)) {
                    uint64_t st = (TMR_STEP(node) && TREE_CODE(TMR_STEP(node)) == INTEGER_CST)
                        ? static_cast<uint64_t>(TREE_INT_CST_LOW(TMR_STEP(node))) : 1;
                    addr = std::make_unique<bimple::pointer_offset>(
                        std::move(addr), generate_atom(TMR_INDEX(node)), st, ptr_type(node)
                    );
                }
                if(TMR_INDEX2(node)) {
                    addr = std::make_unique<bimple::pointer_offset>(
                        std::move(addr), generate_atom(TMR_INDEX2(node)), 1, ptr_type(node)
                    );
                }
                return addr;
            }
            case ARRAY_REF:
                return make_address_of(node);
            case VAR_DECL:
            case PARM_DECL:
            case RESULT_DECL:
                return make_var_addr(node);
            case STRING_CST:
                return make_string_addr(node);
            default:
                return generate_atom(node);
        }
    }

    // 2026-12-25：COMPONENT_REF 取值（含 bitfield）。
    std::unique_ptr<bimple::atom> make_component_atom(tree node) {
        auto base = make_lvalue_address(TREE_OPERAND(node, 0));
        auto info = component_layout_of(node);
        auto off = std::make_unique<bimple::integer_constant>(
            info.byte_offset, std::make_unique<bimple::integer>(64, false, 64)
        );
        auto field_type = generate_type(TREE_TYPE(node));
        if(info.is_bitfield) {
            std::unique_ptr<bimple::type> storage_type;
            if(info.unit_type != NULL_TREE) {
                storage_type = generate_type(info.unit_type);
            } else {
                VERIFY(info.unit_bits > 0 && info.unit_bits <= 128,
                       "bitfield 承載寬度不支援", info.unit_bits);
                storage_type = std::make_unique<bimple::integer>(
                    info.unit_bits, true, info.unit_bits
                );
            }
            return std::make_unique<bimple::mem_ref>(
                std::move(base), std::move(off), std::move(field_type),
                nullptr, nullptr, nullptr, nullptr,
                true, info.bit_offset, info.bit_width, std::move(storage_type),
                is_volatile_node(node)
            );
        }
        return std::make_unique<bimple::mem_ref>(
            std::move(base), std::move(off), std::move(field_type),
            nullptr, nullptr, nullptr, nullptr,
            false, 0, 0, nullptr, is_volatile_node(node)
        );
    }

    std::unique_ptr<bimple::type> generate_type(tree type) {
        switch(TREE_CODE(type)) {
            case VOID_TYPE:
                return std::make_unique<bimple::void_type>();
            case INTEGER_TYPE: {
                unsigned precision = unsigned(TYPE_PRECISION(type));
                // 2026-12-25：GCC 最佳化器（例如 phiopt）會製造 <unnamed-unsigned:1>
                // 型別的 SSA 暫存（例如 `prephitmp_627`），並讓它與 _Bool 在同一個
                // PHI 中混合。與 _Bool 一致地以 i8 表示，避免 PHI 宣告成 i1 而運算元是 i8。
                if(precision == 1) {
                    return std::make_unique<bimple::integer>(
                        8, true, std::max<std::size_t>(type_size(type), 8), true
                    );
                }
                return std::make_unique<bimple::integer>(precision, !!TYPE_UNSIGNED(type), type_size(type));
            }
            case BOOLEAN_TYPE:
                // 2026-12-25：C 的 _Bool 在 ABI 上是 1 位元組（clang 也用 i8），
                // 不能對應成 i1：i1 會讓 LLVM 的 asm flag 輸出（=@cc）因
                // 「Glue output operand is of invalid type」而崩潰，也與 C ABI 不符。
                return std::make_unique<bimple::integer>(
                    8, true, std::max<std::size_t>(type_size(type), 8), true
                );
            case REAL_TYPE:
                return std::make_unique<bimple::real>(unsigned(TYPE_PRECISION(type)), type_size(type));
            case POINTER_TYPE:
                return std::make_unique<bimple::pointer>(generate_type(TREE_TYPE(type)), type_size(type));
            case ARRAY_TYPE:
                // 2026-12-25：陣列型別（例如 GIMPLE 的 `MEM <char[4]> [...] = {}`）視為聚合型別；
                // 指針／位址情境由 make_string_addr、make_var_addr 自行包成 pointer。
                if(TYPE_SIZE(type) == NULL_TREE) {
                    // 不完整陣列（例如核心的 `extern const unsigned char _ctype[];`）：
                    // 只有位址會被使用，標記為 incomplete 即可。
                    return std::make_unique<bimple::aggregate>(false, 0, true);
                }
                if(TREE_CODE(TYPE_SIZE(type)) != INTEGER_CST) {
                    VERIFY(false, "不支援可變長度陣列（VLA）型別");
                }
                return std::make_unique<bimple::aggregate>(
                    false, type_size(type), false
                );
            case RECORD_TYPE:
            case UNION_TYPE:
            case QUAL_UNION_TYPE:
                // 2026-12-25：struct／union 用等大小的位元組聚合型別表示。
                // LTO 的函式型別參數可能指向尚未補完的 struct（TYPE_SIZE 為 NULL）：
                // 指標在 LLVM IR 只需 ptr，這裡先建立 incomplete aggregate。
                if(TYPE_SIZE(type) == NULL_TREE) {
                    return std::make_unique<bimple::aggregate>(
                        TREE_CODE(type) != RECORD_TYPE, 0, true
                    );
                }
                return std::make_unique<bimple::aggregate>(
                    TREE_CODE(type) != RECORD_TYPE, type_size(type), false
                );
            case ENUMERAL_TYPE:
                // 2026-12-25：LTO 串流時可能遇到只宣告、未定義的 enum（例如
                // 函式型別的參數是指向不完整 enum 的指標）。LLVM opaque pointer
                // 只需要 ptr，這裡建立不完整整數型別；真要做為值使用時 codegen
                // 會明確拒絕。
                if(TYPE_SIZE(type) == NULL_TREE ||
                   TREE_CODE(TYPE_SIZE(type)) != INTEGER_CST) {
                    return std::make_unique<bimple::integer>(0, false, 0, false, true);
                }
                return std::make_unique<bimple::integer>(
                    unsigned(TYPE_PRECISION(type)), !!TYPE_UNSIGNED(type), type_size(type)
                );
            case COMPLEX_TYPE: {
                // 2026-12-25：GCC 的 .DIVMOD 回傳 complex int（實部商、虛部餘數），
                // 與 .ADD_OVERFLOW 等內建的 complex int 統一以 LLVM 的 { iN, iN } 表示；
                // overflow 結果的 i1 溢位旗標會在 codegen 中 zext 成 iN。
                // 這樣同一個 complex 型別的 PHI／常數（例如 __complex__ (16, 0)）
                // 不會因來源不同而出現 { iN, i1 } 與 { iN, iN } 的型別衝突。
                auto elem = generate_type(TREE_TYPE(type));
                return std::make_unique<bimple::complex_type>(
                    std::move(elem), false, type_size(type)
                );
            }
            case VECTOR_TYPE: {
                // 2026-12-25：GCC 最佳化器會把連續欄位初始化／加總轉成向量操作
                // （例如 `MEM <vector(2) unsigned int> [...] = { 0, 2147483648 };`）。
                auto elem = generate_type(TREE_TYPE(type));
                uint64_t total_bits = type_size(type);
                uint64_t elem_bits = tree_type_bits(TREE_TYPE(type));
                VERIFY(elem_bits > 0 && total_bits % elem_bits == 0,
                       "向量型別大小無法整除元素大小");
                unsigned length = static_cast<unsigned>(total_bits / elem_bits);
                return std::make_unique<bimple::vector_type>(
                    std::move(elem), length, total_bits
                );
            }
            case FUNCTION_TYPE:
                {
                    auto return_type = generate_type(TREE_TYPE(type));
                    std::vector<std::unique_ptr<bimple::type>> args;
                    // 2026-12-25：原本對 FUNCTION_TYPE 呼叫 DECL_ARGUMENTS(type)
                    // 會觸發 tree check（expected function_decl, have function_type）。
                    // 型别本身的參數型别清單在 TYPE_ARG_TYPES。
                    for(tree arg = TYPE_ARG_TYPES(type); arg; arg = TREE_CHAIN(arg)) {
                        tree argtype = TREE_VALUE(arg);
                        if(argtype == void_type_node) break;
                        args.push_back(generate_type(argtype));
                    }
                    return std::make_unique<bimple::function_type>(
                        std::move(return_type),
                        std::move(args),
                        stdarg_p(type)
                    );
                }
            default:
                VERIFY(
                    false,
                    "Unhandled node",
                    get_tree_code_name(TREE_CODE(type))
                );
                __builtin_unreachable();
        }
    }

    std::string get_identifier_value(tree node) {
        switch(TREE_CODE(node)) {
            case IDENTIFIER_NODE:
                return gcc_str(DECL_NAME(node)->identifier.id.str);
            case SSA_NAME:
                if(SSA_NAME_IDENTIFIER(node) != NULL_TREE) {
                    // auto y = SSA_NAME_VERSION(node);
                    // auto x = IDENTIFIER_POINTER(SSA_NAME_VAR(node));
                    // auto z = SSA_NAME_VAR(node);
                    return IDENTIFIER_POINTER(SSA_NAME_IDENTIFIER(node)) + "_"s + std::to_string(SSA_NAME_VERSION(node));
                } else {
                    return "_" + std::to_string(SSA_NAME_VERSION(node));
                }
            default:
                VERIFY(
                    false,
                    "Unhandled node",
                    get_tree_code_name(TREE_CODE(node))
                );
                __builtin_unreachable();
        }
    }

    std::string get_referenced_value(tree node) {
        switch(TREE_CODE(node)) {
            case FUNCTION_DECL:
                // TODO Probably wrong
                return decl_name(node);
            case VAR_DECL:
                return decl_name(node);
            default:
                VERIFY(
                    false,
                    "Unhandled node",
                    get_tree_code_name(TREE_CODE(node))
                );
                __builtin_unreachable();
        }
    }

    // 2026-12-25：volatile 存取集合（以 tree 位址為 key，僅在單一函式轉換期間使用）。
    std::unordered_set<const void*> volatile_nodes;
    void mark_volatile(tree node) {
        volatile_nodes.insert(static_cast<const void*>(node));
    }
    bool is_volatile_node(tree node) const {
        return volatile_nodes.contains(static_cast<const void*>(node));
    }

    std::unique_ptr<bimple::atom> generate_atom(tree node) {
        switch(TREE_CODE(node)) {
            case STRING_CST: {
                // 2026-12-25：字串／位元組常值作為聚合型別初始值。
                std::string raw(TREE_STRING_POINTER(node), TREE_STRING_LENGTH(node));
                std::vector<uint8_t> bytes(raw.begin(), raw.end());
                return std::make_unique<bimple::bytes_constant>(
                    std::move(bytes), generate_type(TREE_TYPE(node))
                );
            }
            case CONSTRUCTOR: {
                // 2026-12-25：GIMPLE 常見的 `MEM <char[4]> [...] = {}`（零初始化）。
                // 以左邊型別的大小編碼成位元組常值；非空 CONSTRUCTOR 若無法編碼就明確報錯。
                tree ctype = TREE_TYPE(node);
                if(ctype == NULL_TREE) {
                    VERIFY(false, "CONSTRUCTOR 缺少型別");
                }
                std::size_t nbytes = type_size(ctype) / 8;
                if(nbytes == 0) nbytes = 1;
                std::vector<uint8_t> bytes(nbytes, 0);
                if(CONSTRUCTOR_NELTS(node) > 0) {
                    int n = native_encode_expr(node, bytes.data(), static_cast<int>(nbytes));
                    if(n <= 0) {
                        VERIFY(false, "無法編碼 CONSTRUCTOR 初始值",
                               get_tree_code_name(TREE_CODE(ctype)));
                    }
                }
                return std::make_unique<bimple::bytes_constant>(
                    std::move(bytes), generate_type(ctype)
                );
            }
            case IDENTIFIER_NODE:
            case SSA_NAME: {
                std::string name = get_identifier_value(node);
                auto type = generate_type(TREE_TYPE(node));
                if(TREE_CODE(node) == SSA_NAME && full_complex_names.contains(name)) {
                    if(auto* ct = bimple::downcast<bimple::complex_type>(type)) {
                        ct->imag_is_i1 = false;
                    }
                }
                return std::make_unique<bimple::variable>(std::move(name), std::move(type));
            }
            case INTEGER_CST: {
                // 2026-12-25：超過 64 位元的整數常數（__int128）原本會靜默截斷成低 64 位，
                // 現在直接把高／低兩段完整保留；int 類型在 codegen 再依 bits 遮罩。
                auto type = generate_type(TREE_TYPE(node));
                auto* it = bimple::downcast<bimple::integer>(type);
                unsigned bits = it ? it->bits : 64;
                VERIFY(bits <= 128, "不支援超過 128 位元的整數常數", bits);
                uint64_t low = static_cast<uint64_t>(TREE_INT_CST_ELT(node, 0));
                uint64_t high = (bits > 64 && TREE_INT_CST_NUNITS(node) > 1)
                    ? static_cast<uint64_t>(TREE_INT_CST_ELT(node, 1))
                    : 0;
                if(bits <= 64) {
                    std::unique_ptr<bimple::type> t = std::move(type);
                    return std::make_unique<bimple::integer_constant>(low, std::move(t));
                }
                // 128 位元常數：以字串保存完整十進位值。
                auto* ic = new bimple::integer_constant(0, std::move(type));
                unsigned __int128 v = (static_cast<unsigned __int128>(high) << 64) | low;
                ic->wide_value = fmt::format("{}", v);
                return std::unique_ptr<bimple::atom>(ic);
            }
            case REAL_CST:
                return std::make_unique<bimple::real_constant>(
                    stringify_real_cst(node),
                    generate_type(TREE_TYPE(node))
                );
            case COMPLEX_CST:
                // 2026-12-25：`.DIVMOD` 的 PHI／常數（例如 __complex__ (16, 0)）。
                return std::make_unique<bimple::complex_constant>(
                    generate_atom(TREE_REALPART(node)),
                    generate_atom(TREE_IMAGPART(node)),
                    generate_type(TREE_TYPE(node))
                );
            case VECTOR_CST: {
                auto vtype = generate_type(TREE_TYPE(node));
                auto* vt = VERIFY(bimple::downcast<bimple::vector_type>(vtype));
                std::vector<std::unique_ptr<bimple::atom>> elems;
                for(unsigned i = 0; i < vt->length; i++) {
                    elems.push_back(generate_atom(VECTOR_CST_ELT(node, i)));
                }
                return std::make_unique<bimple::vector_constant>(
                    std::move(elems), std::move(vtype)
                );
            }
            case VAR_DECL:
            case PARM_DECL:
            case RESULT_DECL:
                {
                    // 2026-12-25：檔案範圍的硬體暫存器變數（核心的
                    // current_stack_pointer asm("rsp")）不是記憶體物件，
                    // 不能產生 @rsp 全域符號；改成 hard_register atom。
                    // 函式內的 register 變數仍由 is_local_var 走區域 alloca，
                    // 再靠 asm constraint 限制實際使用的暫存器。
                    if(TREE_CODE(node) == VAR_DECL && DECL_HARD_REGISTER(node) &&
                       !is_local_var(node)) {
                        return std::make_unique<bimple::hard_register>(
                            decl_name(node), generate_type(TREE_TYPE(node))
                        );
                    }
                    auto base = make_var_addr(node);
                    auto off = std::make_unique<bimple::integer_constant>(
                        0, std::make_unique<bimple::integer>(64, false, 64)
                    );
                    return std::make_unique<bimple::mem_ref>(
                        std::move(base), std::move(off), generate_type(TREE_TYPE(node)),
                        nullptr, nullptr, nullptr, nullptr,
                        false, 0, 0, nullptr, is_volatile_node(node)
                    );
                }
            case ARRAY_REF:
                return make_array_ref(node);
            case COMPONENT_REF:
                return make_component_atom(node);
            case VIEW_CONVERT_EXPR: {
                // 2026-12-25：呼叫參數等非指定位置可能直接出現
                // `__VIEW_CONVERT <union kid_t>(new->uid)`（同大小位元重新解讀）。
                // 以 atom 保留，由 codegen 在述句前產生 freeze／bitcast 暫存值。
                return std::make_unique<bimple::view_convert_expr>(
                    generate_atom(TREE_OPERAND(node, 0)),
                    generate_type(TREE_TYPE(node))
                );
            }
            case BIT_FIELD_REF: {
                // 2026-12-25：BIT_FIELD_REF 出現在非指定位置（例如包在
                // VIEW_CONVERT_EXPR 或呼叫參數中）。以 atom 保留運算，
                // 由 codegen 在述句前擷取位元欄位。
                tree src = TREE_OPERAND(node, 0);
                tree size_t = TREE_OPERAND(node, 1);
                tree off_t = TREE_OPERAND(node, 2);
                VERIFY(size_t && TREE_CODE(size_t) == INTEGER_CST,
                       "BIT_FIELD_REF 缺少寬度常數");
                VERIFY(off_t && TREE_CODE(off_t) == INTEGER_CST,
                       "BIT_FIELD_REF 缺少位移常數");
                uint64_t nbits = static_cast<uint64_t>(TREE_INT_CST_LOW(size_t));
                uint64_t boff = static_cast<uint64_t>(TREE_INT_CST_LOW(off_t));
                VERIFY(nbits > 0 && nbits <= 128, "BIT_FIELD_REF 寬度不支援", nbits);
                return std::make_unique<bimple::bit_field_ref>(
                    generate_atom(src), boff, nbits, generate_type(TREE_TYPE(node))
                );
            }
            case MEM_REF:
                return std::make_unique<bimple::mem_ref>(
                    generate_atom(TREE_OPERAND(node, 0)),
                    generate_atom(TREE_OPERAND(node, 1)),
                    generate_type(TREE_TYPE(node)),
                    nullptr, nullptr, nullptr, nullptr,
                    false, 0, 0, nullptr, is_volatile_node(node)
                );
            case TARGET_MEM_REF:
                return std::make_unique<bimple::mem_ref>(
                    generate_atom(TMR_BASE(node)),
                    generate_atom(TMR_OFFSET(node)),
                    generate_type(TREE_TYPE(node)),
                    TMR_INDEX(node) ? generate_atom(TMR_INDEX(node)) : nullptr,
                    TMR_STEP(node) ? generate_atom(TMR_STEP(node)) : nullptr,
                    TMR_INDEX2(node) ? generate_atom(TMR_INDEX2(node)) : nullptr,
                    nullptr,
                    false, 0, 0, nullptr, is_volatile_node(node)
                );
            case ADDR_EXPR: {
                // seems to be used for referencing storage or global items, e.g. function names
                tree target = TREE_OPERAND(node, 0);
                switch(TREE_CODE(target)) {
                    case STRING_CST:
                    case VAR_DECL:
                    case PARM_DECL:
                    case RESULT_DECL:
                    case COMPOUND_LITERAL_EXPR:
                    case ARRAY_REF:
                    case COMPONENT_REF:
                    case MEM_REF:
                    case TARGET_MEM_REF:
                        // 2026-12-25：&arr[i]、&struct.field、&MEM[...] 等
                        // （GIMPLE 常見形式：ADDR_EXPR(COMPONENT_REF(...))）。
                        return make_address_of(target);
                    case LABEL_DECL: {
                        // 2026-12-25：函式內標籤位址（&&label）。
                        std::string fn_name;
                        int bb_index = -1;
                        VERIFY(resolve_label_address(target, fn_name, bb_index),
                               "無法解析標籤位址");
                        auto ae = std::make_unique<bimple::addr_expr>(
                            std::move(fn_name),
                            generate_type(TREE_TYPE(node))
                        );
                        ae->is_label = true;
                        ae->label_bb = bb_index;
                        return ae;
                    }
                    default: {
                        std::string name = get_referenced_value(target);
                        record_symbol_dso_local(name, target);
                        return std::make_unique<bimple::addr_expr>(
                            std::move(name),
                            generate_type(TREE_TYPE(node))
                        );
                    }
                }
            }
            default:
                VERIFY(
                    false,
                    "Unhandled node",
                    get_tree_code_name(TREE_CODE(node))
                );
                __builtin_unreachable();
        }
    }

    std::unique_ptr<bimple::binary_assignment> generate_binary_assignment(gassign* statement) {
        tree_code code = gimple_assign_rhs_code(statement);
        tree lhs = gimple_assign_lhs(statement);
        tree rhs1 = gimple_assign_rhs1(statement);
        tree rhs2 = gimple_assign_rhs2(statement);
        bimple::operators op;
        switch(code) {
            case PLUS_EXPR:
                op = bimple::operators::add;
                break;
            case MINUS_EXPR:
                op = bimple::operators::sub;
                break;
            case MULT_EXPR:
                op = bimple::operators::mul;
                break;
            case POINTER_PLUS_EXPR:
                op = bimple::operators::pointer_add;
                break;
            case POINTER_DIFF_EXPR:
                op = bimple::operators::pointer_diff;
                break;
            case MIN_EXPR:
                op = bimple::operators::min;
                break;
            case MAX_EXPR:
                op = bimple::operators::max;
                break;
            case TRUNC_DIV_EXPR:
                op = bimple::operators::trunc_div;
                break;
            case TRUNC_MOD_EXPR:
                op = bimple::operators::trunc_mod;
                break;
            case EXACT_DIV_EXPR:
                // 2026-12-25：GCC 最佳化器在已知整除時產生 EXACT_DIV_EXPR，
                // 語意與 TRUNC_DIV_EXPR 相同（商向零截斷）。
                op = bimple::operators::trunc_div;
                break;
            case RDIV_EXPR:
                op = bimple::operators::rdiv;
                break;
            case RROTATE_EXPR:
                op = bimple::operators::rrotate;
                break;
            case LROTATE_EXPR:
                op = bimple::operators::lrotate;
                break;
            case WIDEN_MULT_EXPR:
                op = bimple::operators::widen_mult;
                break;
            case MULT_HIGHPART_EXPR:
                // 2026-12-25：高半部乘法（例如 BPF JIT 的 64x64→128 取高 64 位）。
                op = bimple::operators::mult_highpart;
                break;
            case COMPLEX_EXPR:
                // 2026-12-25：COMPLEX_EXPR (實部, 虛部)。
                op = bimple::operators::complex;
                break;
            case BIT_AND_EXPR:
                op = bimple::operators::bit_and;
                break;
            case BIT_IOR_EXPR:
                op = bimple::operators::bit_or;
                break;
            case BIT_XOR_EXPR:
                op = bimple::operators::bit_xor;
                break;
            case LSHIFT_EXPR:
                op = bimple::operators::lshift;
                break;
            case RSHIFT_EXPR:
                op = bimple::operators::rshift;
                break;
            case LT_EXPR:
                op = bimple::operators::lt;
                break;
            case GT_EXPR:
                op = bimple::operators::gt;
                break;
            case LE_EXPR:
                op = bimple::operators::lteq;
                break;
            case GE_EXPR:
                op = bimple::operators::gteq;
                break;
            case EQ_EXPR:
                op = bimple::operators::eq;
                break;
            case NE_EXPR:
                op = bimple::operators::neq;
                break;
            default:
                VERIFY(
                    false,
                    "Unhandled binary assignment operator",
                    get_tree_code_name(code)
                );
                __builtin_unreachable();
        }
        return std::make_unique<bimple::binary_assignment>(
            generate_atom(lhs),
            generate_atom(rhs1),
            generate_atom(rhs2),
            op
        );
    }

    std::unique_ptr<bimple::unary_assignment> generate_unary_assignment(gassign* statement) {
        tree_code code = gimple_assign_rhs_code(statement);
        tree lhs = gimple_assign_lhs(statement);
        tree rhs = gimple_assign_rhs1(statement);
        if(lhs && TREE_CODE(lhs) == BIT_FIELD_REF) {
            // 2026-12-25：左值是 BIT_FIELD_REF 的指定。whole-program LTO 會把
            // 聚合參數的欄位寫回表示成
            // `__BIT_FIELD_REF <unsigned char>(optval, 8, 64) = _204`。
            // 轉成對基底記憶體位置的位元欄位指定（bimple::mem_ref is_bitfield）。
            tree size_t = TREE_OPERAND(lhs, 1);
            tree off_t = TREE_OPERAND(lhs, 2);
            VERIFY(size_t && TREE_CODE(size_t) == INTEGER_CST,
                   "BIT_FIELD_REF 左值缺少寬度常數");
            VERIFY(off_t && TREE_CODE(off_t) == INTEGER_CST,
                   "BIT_FIELD_REF 左值缺少位移常數");
            uint64_t nbits = static_cast<uint64_t>(TREE_INT_CST_LOW(size_t));
            uint64_t boff = static_cast<uint64_t>(TREE_INT_CST_LOW(off_t));
            VERIFY(nbits > 0 && nbits <= 64, "BIT_FIELD_REF 左值寬度不支援", nbits);
            auto dst = generate_atom(TREE_OPERAND(lhs, 0));
            auto* dst_mem = bimple::downcast<bimple::mem_ref>(dst);
            VERIFY(dst_mem != nullptr,
                   "BIT_FIELD_REF 左值的基底不是記憶體位置",
                   get_tree_code_name(TREE_CODE(TREE_OPERAND(lhs, 0))));
            uint64_t byte_off = boff / 8;
            uint64_t bit_in_byte = boff % 8;
            uint64_t storage_bits = 8;
            while(storage_bits < bit_in_byte + nbits) storage_bits *= 2;
            VERIFY(storage_bits <= 64, "BIT_FIELD_REF 左值承載寬度超過 64 位元", storage_bits);
            if(auto* off_c = bimple::downcast<bimple::integer_constant>(dst_mem->offset.get())) {
                off_c->value += byte_off;
            } else {
                auto src_tree = TREE_OPERAND(lhs, 0);
                auto ptr_type = std::make_unique<bimple::pointer>(
                    generate_type(TREE_TYPE(src_tree)), 64
                );
                auto po = std::make_unique<bimple::pointer_offset>(
                    std::move(dst_mem->base), std::move(dst_mem->offset), 1,
                    std::move(ptr_type)
                );
                dst_mem->base = std::move(po);
                dst_mem->offset = std::make_unique<bimple::integer_constant>(
                    byte_off, std::make_unique<bimple::integer>(64, false, 64)
                );
            }
            dst_mem->type = std::make_unique<bimple::integer>(nbits, true, nbits);
            dst_mem->is_bitfield = true;
            dst_mem->bit_offset = bit_in_byte;
            dst_mem->bit_width = nbits;
            dst_mem->storage_type = std::make_unique<bimple::integer>(
                storage_bits, false, storage_bits
            );
            return std::make_unique<bimple::unary_assignment>(
                std::unique_ptr<bimple::atom>(std::move(dst)),
                generate_atom(rhs),
                bimple::operators::assign
            );
        }
        if(code == BIT_FIELD_REF) {
            // 2026-12-25：BIT_FIELD_REF <src, size_bits, bit_offset>
            // 從記憶體位置擷取任意位元欄位（核心常見於 struct 位元欄位。
            tree src_tree = TREE_OPERAND(rhs, 0);
            tree size_t = TREE_OPERAND(rhs, 1);
            tree off_t = TREE_OPERAND(rhs, 2);
            VERIFY(size_t && TREE_CODE(size_t) == INTEGER_CST,
                   "BIT_FIELD_REF 缺少寬度常數");
            VERIFY(off_t && TREE_CODE(off_t) == INTEGER_CST,
                   "BIT_FIELD_REF 缺少位移常數");
            uint64_t nbits = static_cast<uint64_t>(TREE_INT_CST_LOW(size_t));
            uint64_t boff = static_cast<uint64_t>(TREE_INT_CST_LOW(off_t));
            VERIFY(nbits > 0 && nbits <= 64, "BIT_FIELD_REF 寬度不支援", nbits);
            auto src = generate_atom(src_tree);
            auto* src_mem = bimple::downcast<bimple::mem_ref>(src);
            if(src_mem == nullptr) {
                // 2026-12-25：來源是 SSA 值（例如 `_446 = BIT_FIELD_REF <_46, 16, 16>`）
                // 時，以一般值運算在 codegen 中右移再截斷，不需要記憶體位置。
                auto ua = std::make_unique<bimple::unary_assignment>(
                    generate_atom(lhs),
                    std::move(src),
                    bimple::operators::bit_field_extract
                );
                ua->bit_offset = boff;
                ua->bit_width = nbits;
                return ua;
            }
            auto sm = std::unique_ptr<bimple::mem_ref>(
                static_cast<bimple::mem_ref*>(src.release())
            );
            uint64_t byte_off = boff / 8;
            uint64_t bit_in_byte = boff % 8;
            uint64_t storage_bits = 8;
            while(storage_bits < bit_in_byte + nbits) storage_bits *= 2;
            VERIFY(storage_bits <= 64, "BIT_FIELD_REF 承載寬度超過 64 位元", storage_bits);
            if(auto* off_c = bimple::downcast<bimple::integer_constant>(sm->offset.get())) {
                off_c->value += byte_off;
            } else {
                auto ptr_type = std::make_unique<bimple::pointer>(
                    generate_type(TREE_TYPE(src_tree)), 64
                );
                auto po = std::make_unique<bimple::pointer_offset>(
                    std::move(sm->base), std::move(sm->offset), 1, std::move(ptr_type)
                );
                sm->base = std::move(po);
                sm->offset = std::make_unique<bimple::integer_constant>(
                    byte_off, std::make_unique<bimple::integer>(64, false, 64)
                );
            }
            sm->type = std::make_unique<bimple::integer>(nbits, true, nbits);
            sm->is_bitfield = true;
            sm->bit_offset = bit_in_byte;
            sm->bit_width = nbits;
            sm->storage_type = std::make_unique<bimple::integer>(
                storage_bits, false, storage_bits
            );
            return std::make_unique<bimple::unary_assignment>(
                generate_atom(lhs),
                std::unique_ptr<bimple::atom>(std::move(sm)),
                bimple::operators::mem_ref
            );
        }
        bimple::operators op;
        switch(code) {
            case INTEGER_CST:
            case REAL_CST:
            case STRING_CST:
            case VECTOR_CST:
            case CONSTRUCTOR:
            case NOP_EXPR:
            case SSA_NAME:
            case FLOAT_EXPR: // used for int -> real
            case FIX_TRUNC_EXPR: // used for real -> int
                op = bimple::operators::assign;
                break;
            case VAR_DECL:
            case PARM_DECL:
            case RESULT_DECL:
            case ARRAY_REF:
            case COMPONENT_REF:
            case MEM_REF:
            case TARGET_MEM_REF:
                op = bimple::operators::mem_ref;
                break;
            case ADDR_EXPR:
            case ADDR_SPACE_CONVERT_EXPR:
                op = bimple::operators::assign;
                break;
            case BIT_NOT_EXPR:
                op = bimple::operators::bit_not;
                break;
            case REALPART_EXPR:
                op = bimple::operators::realpart;
                break;
            case IMAGPART_EXPR:
                op = bimple::operators::imagpart;
                break;
            case ABS_EXPR:
                op = bimple::operators::abs;
                break;
            case ABSU_EXPR:
                op = bimple::operators::absu;
                break;
            case NEGATE_EXPR:
                op = bimple::operators::neg;
                break;
            case VIEW_CONVERT_EXPR:
                // 2026-12-25：相同儲存大小、不同型別的重新解讀（GCC 向量最佳化
                // 常產生 VIEW_CONVERT_EXPR<vector(4) unsigned int>(vector(4) int)）。
                op = bimple::operators::view_convert;
                break;
            default:
                VERIFY(
                    false,
                    "Unhandled unary assignment operator",
                    get_tree_code_name(code)
                );
                __builtin_unreachable();
        }
        tree rhs_operand = rhs;
        if(TREE_CODE(rhs) == REALPART_EXPR || TREE_CODE(rhs) == IMAGPART_EXPR) {
            rhs_operand = TREE_OPERAND(rhs, 0);
        }
        while(rhs_operand &&
              (TREE_CODE(rhs_operand) == VIEW_CONVERT_EXPR ||
               TREE_CODE(rhs_operand) == NON_LVALUE_EXPR ||
               TREE_CODE(rhs_operand) == ADDR_SPACE_CONVERT_EXPR)) {
            rhs_operand = TREE_OPERAND(rhs_operand, 0);
        }
        auto lhs_atom = generate_atom(lhs);
        auto rhs_atom = generate_atom(rhs_operand);
        // 2026-12-25：硬體暫存器（如 current_stack_pointer asm("rsp")）不是
        // 記憶體位置，不能走 mem_ref 的載入路徑，改用一般的 assign。
        if(bimple::downcast<bimple::hard_register>(rhs_atom)) {
            op = bimple::operators::assign;
        }
        return std::make_unique<bimple::unary_assignment>(
            std::move(lhs_atom),
            std::move(rhs_atom),
            op
        );
    }

    std::unique_ptr<bimple::ternary_assignment> generate_ternary_assignment(gassign* statement) {
        tree lhs = gimple_assign_lhs(statement);
        tree cond = gimple_assign_rhs1(statement);
        tree tval = gimple_assign_rhs2(statement);
        tree fval = gimple_assign_rhs3(statement);
        // 2026-12-26：GCC 的 VEC_PERM_EXPR（向量排列）。三個運算元分別是
        // 兩個輸入向量與遮罩向量，對應 LLVM 的 shufflevector；不要走一般
        // 條件運算（cond ? tval : fval）路徑。
        if(gimple_assign_rhs_code(statement) == VEC_PERM_EXPR) {
            return std::make_unique<bimple::ternary_assignment>(
                generate_atom(lhs),
                generate_atom(cond),
                generate_atom(tval),
                generate_atom(fval),
                bimple::operators::vec_perm
            );
        }
        auto result = std::make_unique<bimple::ternary_assignment>(
            generate_atom(lhs),
            nullptr,
            generate_atom(tval),
            generate_atom(fval)
        );
        tree_code ccode = TREE_CODE(cond);
        bimple::operators cmp;
        switch(ccode) {
            case LT_EXPR: cmp = bimple::operators::lt; break;
            case GT_EXPR: cmp = bimple::operators::gt; break;
            case LE_EXPR: cmp = bimple::operators::lteq; break;
            case GE_EXPR: cmp = bimple::operators::gteq; break;
            case EQ_EXPR: cmp = bimple::operators::eq; break;
            case NE_EXPR: cmp = bimple::operators::neq; break;
            default: cmp = bimple::operators::assign; break;
        }
        if(cmp != bimple::operators::assign) {
            result->cond_is_comparison = true;
            result->cond_op = cmp;
            result->cond = generate_atom(TREE_OPERAND(cond, 0));
            result->cond_rhs = generate_atom(TREE_OPERAND(cond, 1));
        } else {
            result->cond = generate_atom(cond);
        }
        return result;
    }

    std::unique_ptr<bimple::assignment> generate_assignment(gassign* statement) {
        tree_code code = gimple_assign_rhs_code(statement);
        // 2026-12-25：GCC 在區域陣列/結構離開作用域時會插入
        // `arr = __CLOBBER(eos)` 的 CONSTRUCTOR 指定；這只是告知後端可重用
        // 儲存空間，不產生任何可觀察行為，直接略過。
        if(code == CONSTRUCTOR) {
            tree rhs1 = gimple_assign_rhs1(statement);
            if(rhs1 && TREE_CLOBBER_P(rhs1)) {
                return nullptr;
            }
            // 非 CLOBBER 的 CONSTRUCTOR（例如 `MEM <char[4]> [...] = {}`）：
            // 以左邊型別編碼成 bytes_constant，交給一般 assign 路徑產生存入。
            tree lhs = gimple_assign_lhs(statement);
            tree lhs_type = TREE_TYPE(lhs);
            if(TREE_CODE(lhs_type) == VECTOR_TYPE) {
                // 2026-12-25：向量 CONSTRUCTOR 無法用 native_encode_expr 編碼成位元組，
                // 改用 vector_constant（缺的元素補零）。
                auto vtype = generate_type(lhs_type);
                auto* vt = VERIFY(bimple::downcast<bimple::vector_type>(vtype));
                std::vector<std::unique_ptr<bimple::atom>> elems;
                elems.reserve(vt->length);
                tree elem_type = TREE_TYPE(lhs_type);
                for(unsigned i = 0; i < vt->length; i++) {
                    elems.push_back(generate_atom(build_zero_cst(elem_type)));
                }
                if(rhs1) {
                    for(unsigned i = 0; i < CONSTRUCTOR_NELTS(rhs1); i++) {
                        constructor_elt* ce = CONSTRUCTOR_ELT(rhs1, i);
                        uint64_t idx = i;
                        if(ce->index && TREE_CODE(ce->index) == INTEGER_CST) {
                            idx = static_cast<uint64_t>(TREE_INT_CST_LOW(ce->index));
                        }
                        if(idx < vt->length) {
                            elems[idx] = generate_atom(ce->value);
                        }
                    }
                }
                return std::make_unique<bimple::unary_assignment>(
                    generate_atom(lhs),
                    std::make_unique<bimple::vector_constant>(
                        std::move(elems), std::move(vtype)
                    ),
                    bimple::operators::assign
                );
            }
            std::size_t nbytes = type_size(lhs_type) / 8;
            if(nbytes == 0) nbytes = 1;
            std::vector<uint8_t> bytes(nbytes, 0);
            if(rhs1 && CONSTRUCTOR_NELTS(rhs1) > 0) {
                int n = native_encode_expr(rhs1, bytes.data(), static_cast<int>(nbytes));
                if(n <= 0) {
                    VERIFY(false, "無法編碼 CONSTRUCTOR 初始值",
                           get_tree_code_name(TREE_CODE(lhs_type)));
                }
            }
            return std::make_unique<bimple::unary_assignment>(
                generate_atom(lhs),
                std::make_unique<bimple::bytes_constant>(
                    std::move(bytes), generate_type(lhs_type)
                ),
                bimple::operators::assign
            );
        }
        // 2026-12-25：記錄這條指定是否為 volatile 存取（READ_ONCE／WRITE_ONCE 等），
        // 讓 codegen 產生 volatile load／store，避免被最佳化掉或重排。
        bool volatile_ops = gimple_has_volatile_ops(statement);
        if(volatile_ops) {
            tree vlhs = gimple_assign_lhs(statement);
            if(vlhs && (TREE_CODE(vlhs) == COMPONENT_REF || TREE_CODE(vlhs) == MEM_REF ||
                         TREE_CODE(vlhs) == TARGET_MEM_REF || TREE_CODE(vlhs) == ARRAY_REF)) {
                mark_volatile(vlhs);
            }
            tree vrhs = gimple_assign_rhs1(statement);
            if(vrhs && (TREE_CODE(vrhs) == COMPONENT_REF || TREE_CODE(vrhs) == MEM_REF ||
                         TREE_CODE(vrhs) == TARGET_MEM_REF || TREE_CODE(vrhs) == ARRAY_REF)) {
                mark_volatile(vrhs);
            }
        }
        switch(get_gimple_rhs_class(code)) {
            case GIMPLE_TERNARY_RHS:
                return generate_ternary_assignment(statement);
            case GIMPLE_BINARY_RHS:
                return generate_binary_assignment(statement);
            case GIMPLE_UNARY_RHS:
            case GIMPLE_SINGLE_RHS:
                return generate_unary_assignment(statement);
            default:
                VERIFY(
                    false,
                    "Unhandled gimple assignment operator",
                    static_cast<gimple_rhs_class_class>(get_gimple_rhs_class(code)),
                    get_tree_code_name(code)
                );
                __builtin_unreachable();
        }
    }

    std::unique_ptr<bimple::statement> generate_call(gcall* statement) {
        tree lhs = gimple_call_lhs(statement);
        tree fun = gimple_call_fn(statement);
        if(gimple_call_internal_p(statement)) {
            internal_fn ifn = gimple_call_internal_fn(statement);
            if(ifn == IFN_REDUC_PLUS) {
                // 2026-12-25：向量水平加總 `.REDUC_PLUS (vec)` → 純量結果。
                tree lhs = gimple_call_lhs(statement);
                tree arg0 = gimple_call_arg(statement, 0);
                if(lhs == NULL_TREE) return nullptr;
                return std::make_unique<bimple::unary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    bimple::operators::reduc_plus
                );
            }
            if(ifn == IFN_DEFERRED_INIT) {
                // -ftrivial-auto-var-init=zero：GCC 會插入 .DEFERRED_INIT 內建呼叫，
                // pattern 2 表示零初始化。直接轉成對左值的零指定。
                if(lhs == NULL_TREE) return nullptr;
                tree pattern = gimple_call_arg(statement, 1);
                VERIFY(pattern && TREE_CODE(pattern) == INTEGER_CST &&
                       TREE_INT_CST_LOW(pattern) == 2,
                       "DEFERRED_INIT 只支援零初始化模式",
                       pattern ? TREE_INT_CST_LOW(pattern) : 0);
                auto lhs_atom = generate_atom(lhs);
                auto ltype = generate_type(TREE_TYPE(lhs));
                if(auto* agg = bimple::downcast<bimple::aggregate>(ltype)) {
                    VERIFY(!agg->incomplete, "DEFERRED_INIT 的聚合型別不完整");
                    std::vector<uint8_t> zeros(agg->size ? agg->size : 1, 0);
                    return std::make_unique<bimple::unary_assignment>(
                        std::move(lhs_atom),
                        std::make_unique<bimple::bytes_constant>(
                            std::move(zeros), std::move(ltype)
                        ),
                        bimple::operators::assign
                    );
                }
                if(bimple::downcast<bimple::real>(ltype)) {
                    return std::make_unique<bimple::unary_assignment>(
                        std::move(lhs_atom),
                        std::make_unique<bimple::real_constant>(
                            "0.0", std::move(ltype)
                        ),
                        bimple::operators::assign
                    );
                }
                std::unique_ptr<bimple::type> rhs_type;
                if(bimple::downcast<bimple::pointer>(ltype)) {
                    rhs_type = std::make_unique<bimple::integer>(64, false, 64);
                } else {
                    rhs_type = std::move(ltype);
                }
                return std::make_unique<bimple::unary_assignment>(
                    std::move(lhs_atom),
                    std::make_unique<bimple::integer_constant>(
                        0, std::move(rhs_type)
                    ),
                    bimple::operators::assign
                );
            }
            if(ifn == IFN_ADD_OVERFLOW || ifn == IFN_SUB_OVERFLOW ||
               ifn == IFN_MUL_OVERFLOW) {
                tree arg0 = gimple_call_arg(statement, 0);
                tree arg1 = gimple_call_arg(statement, 1);
                bimple::operators op = ifn == IFN_ADD_OVERFLOW
                    ? bimple::operators::add_overflow
                    : (ifn == IFN_SUB_OVERFLOW
                        ? bimple::operators::sub_overflow
                        : bimple::operators::mul_overflow);
                bool is_unsigned = TYPE_UNSIGNED(TREE_TYPE(arg0));
                return std::make_unique<bimple::binary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    generate_atom(arg1),
                    op,
                    is_unsigned
                );
            }
            if(ifn == IFN_ACCESS_WITH_SIZE) {
                // 2026-12-25：.ACCESS_WITH_SIZE (ref, size, type, objsize) 只用於
                // object size 追蹤（-fsanitize=bounds／builtin_object_size）；
                // 執行時值就是第一個引數。
                if(lhs == NULL_TREE) return nullptr;
                tree arg0 = gimple_call_arg(statement, 0);
                return std::make_unique<bimple::unary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    bimple::operators::assign
                );
            }
            if(ifn == IFN_SAT_ADD || ifn == IFN_SAT_SUB) {
                // 2026-12-25：飽和加減。
                tree arg0 = gimple_call_arg(statement, 0);
                tree arg1 = gimple_call_arg(statement, 1);
                return std::make_unique<bimple::binary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    generate_atom(arg1),
                    ifn == IFN_SAT_ADD
                        ? bimple::operators::sat_add
                        : bimple::operators::sat_sub,
                    !!TYPE_UNSIGNED(TREE_TYPE(arg0))
                );
            }
            if(ifn == IFN_SAT_TRUNC) {
                // 2026-12-25：飽和截斷（來源較寬，結果為 lhs 寬度）。
                tree arg0 = gimple_call_arg(statement, 0);
                return std::make_unique<bimple::unary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    bimple::operators::sat_trunc
                );
            }
            if(ifn == IFN_CLZ || ifn == IFN_CTZ || ifn == IFN_FFS) {
                // 2026-12-25：前導／尾端零位元數與最低位元位置。
                tree arg0 = gimple_call_arg(statement, 0);
                bimple::operators op = ifn == IFN_CLZ
                    ? bimple::operators::clz
                    : (ifn == IFN_CTZ
                        ? bimple::operators::ctz
                        : bimple::operators::ffs);
                auto ua = std::make_unique<bimple::unary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    op
                );
                // .CLZ／.CTZ 的選用第二個引數是零值時的結果。
                if((ifn == IFN_CLZ || ifn == IFN_CTZ) &&
                   gimple_call_num_args(statement) > 1) {
                    tree zero_arg = gimple_call_arg(statement, 1);
                    if(zero_arg && TREE_CODE(zero_arg) == INTEGER_CST) {
                        ua->aux_constant =
                            static_cast<uint64_t>(TREE_INT_CST_LOW(zero_arg));
                        ua->has_aux_constant = true;
                    }
                }
                return ua;
            }
            if(ifn == IFN_DIVMOD) {
                // 2026-12-25：GCC 把同時使用商與餘數的除法合併成 .DIVMOD，
                // 回傳 complex：實部 = 商，虛部 = 餘數。
                VERIFY(lhs != NULL_TREE, "DIVMOD 缺少左值");
                full_complex_names.insert(get_identifier_value(lhs));
                tree arg0 = gimple_call_arg(statement, 0);
                tree arg1 = gimple_call_arg(statement, 1);
                return std::make_unique<bimple::binary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    generate_atom(arg1),
                    bimple::operators::divmod,
                    !!TYPE_UNSIGNED(TREE_TYPE(arg0))
                );
            }
            if(ifn == IFN_CRC) {
                // 2026-12-25：.CRC (crc, data, polynomial)。
                // 位元組數由 data 的位元寬度決定，polynomial 是結果寬度的常數。
                if(lhs == NULL_TREE) return nullptr;
                tree arg0 = gimple_call_arg(statement, 0);
                tree arg1 = gimple_call_arg(statement, 1);
                tree arg2 = gimple_call_arg(statement, 2);
                VERIFY(arg2 && TREE_CODE(arg2) == INTEGER_CST,
                       "CRC 的 polynomial 必須是整數常數");
                auto ba = std::make_unique<bimple::binary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    generate_atom(arg1),
                    bimple::operators::crc,
                    true
                );
                ba->aux_constant = static_cast<uint64_t>(TREE_INT_CST_LOW(arg2));
                ba->aux_bits = tree_type_bits(TREE_TYPE(arg1));
                return ba;
            }
            if(ifn == IFN_UADDC || ifn == IFN_USUBC) {
                // 2026-12-25：多精度加減帶進位／借位。
                // 回傳 complex：實部 = 結果，虛部 = 進位／借位（0 或 1）。
                VERIFY(lhs != NULL_TREE, "UADDC／USUBC 缺少左值");
                tree arg0 = gimple_call_arg(statement, 0);
                tree arg1 = gimple_call_arg(statement, 1);
                tree arg2 = gimple_call_arg(statement, 2);
                auto ba = std::make_unique<bimple::binary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    generate_atom(arg1),
                    ifn == IFN_UADDC
                        ? bimple::operators::uaddc
                        : bimple::operators::usubc,
                    true
                );
                ba->rhs3 = generate_atom(arg2);
                return ba;
            }
            if(ifn == IFN_SPACESHIP) {
                // 2026-12-25：GCC 17 的 .SPACESHIP (a, b, hint)（三向比較）：
                // 整數回傳 (a > b) - (a < b)，即 -1／0／1；
                // 浮點數另外有 unordered（回傳 2）。
                VERIFY(lhs != NULL_TREE, "SPACESHIP 缺少左值");
                tree arg0 = gimple_call_arg(statement, 0);
                tree arg1 = gimple_call_arg(statement, 1);
                return std::make_unique<bimple::binary_assignment>(
                    generate_atom(lhs),
                    generate_atom(arg0),
                    generate_atom(arg1),
                    bimple::operators::spaceship,
                    false
                );
            }
            if(ifn == IFN_ABNORMAL_DISPATCHER) {
                // GCC 於 CFG 建構時插入 .ABNORMAL_DISPATCHER 匯聚所有 abnormal edge
                // （setjmp／computed goto／例外）；GCC 自身的 expand_ABNORMAL_DISPATCHER
                // 是空實作，只作 CFG 標記，不產生任何程式碼，故 LLVM IR 無需輸出語句。
                // GCC 16 的 LTO 會在 ZFS lua/ldo.c 的 luaD_rawrunprotected 留下此呼叫。
                return nullptr;
            }
            VERIFY(false, "GIMPLE internal function call 尚未支援",
                   internal_fn_name(ifn));
        }
        // 2026-12-25：__builtin_unreachable() 不產生任何呼叫，
        // 由基本區塊的終止子輸出 LLVM 的 unreachable。
        if(fun && TREE_CODE(fun) == ADDR_EXPR) {
            tree target = TREE_OPERAND(fun, 0);
            if(target && TREE_CODE(target) == FUNCTION_DECL && DECL_NAME(target) &&
               std::string(IDENTIFIER_POINTER(DECL_NAME(target))) == "__builtin_unreachable") {
                return nullptr;
            }
        }
        // 2026-12-25：GCC 前端／最佳化器留在 optimized GIMPLE 的 builtin 呼叫。
        std::string builtin_name;
        if(fun && TREE_CODE(fun) == ADDR_EXPR) {
            tree target = TREE_OPERAND(fun, 0);
            if(target && TREE_CODE(target) == FUNCTION_DECL && DECL_NAME(target)) {
                builtin_name = IDENTIFIER_POINTER(DECL_NAME(target));
            }
        }
        // __builtin_clz／ctz 系列：轉成既有的 CLZ／CTZ 運算符。
        if(builtin_name == "__builtin_clz" || builtin_name == "__builtin_clzl" ||
           builtin_name == "__builtin_clzll" ||
           builtin_name == "__builtin_ctz" || builtin_name == "__builtin_ctzl" ||
           builtin_name == "__builtin_ctzll") {
            if(lhs == NULL_TREE) return nullptr;
            bool is_clz = builtin_name.find("clz") != std::string::npos;
            return std::make_unique<bimple::unary_assignment>(
                generate_atom(lhs),
                generate_atom(gimple_call_arg(statement, 0)),
                is_clz ? bimple::operators::clz : bimple::operators::ctz
            );
        }
        // __builtin_extract_return_addr：x86_64 上就是把回傳位址原樣傳回。
        if(builtin_name == "__builtin_extract_return_addr") {
            if(lhs == NULL_TREE) return nullptr;
            return std::make_unique<bimple::unary_assignment>(
                generate_atom(lhs),
                generate_atom(gimple_call_arg(statement, 0)),
                bimple::operators::assign
            );
        }
        // alloca／__builtin_alloca*：轉成 LLVM 動態 alloca。
        if(builtin_name == "alloca" || builtin_name == "__builtin_alloca" ||
           builtin_name == "__builtin_alloca_uninitialized") {
            if(lhs == NULL_TREE) return nullptr;
            return std::make_unique<bimple::unary_assignment>(
                generate_atom(lhs),
                generate_atom(gimple_call_arg(statement, 0)),
                bimple::operators::alloca
            );
        }
        // 2026-12-25：struct／union 以值傳遞或回傳的 ABI 與 LLVM IR 不一致，
        // 與 generate_function 相同，明確拒絕而不是產生靜默錯誤的程式碼。
        tree ret_type = gimple_call_return_type(statement);
        auto call_name = [&]() -> std::string {
            if(fun && TREE_CODE(fun) == ADDR_EXPR) fun = TREE_OPERAND(fun, 0);
            if(fun && TREE_CODE(fun) == FUNCTION_DECL && DECL_NAME(fun)) {
                return IDENTIFIER_POINTER(DECL_NAME(fun));
            }
            return std::string("<間接呼叫>");
        };
        (void)ret_type;
        std::vector<std::unique_ptr<bimple::atom>> args;
        for(int i = 0; i < gimple_call_num_args(statement); i++){
            tree arg = gimple_call_arg(statement, i);
            args.push_back(generate_atom(arg));
        }
        // 2026-12-25：GCC 最佳化器會把 memcmp(a,b,n) == 0 轉成呼叫
        // __builtin_memcmp_eq()（另有 strcmp_eq／strncmp_eq），此內部函式在
        // GCC 展開階段會被降成 memcmp／strcmp／strncmp。plugin 跑在 optimized
        // 之後、expand 之前，必須自己轉回真正的 libcall，否則會連到不存在的
        // 符號（例如 fs/efivarfs 的 efivarfs.ko 未定義 __builtin_memcmp_eq）。
        auto callee = generate_atom(fun);
        if(auto* ae = bimple::downcast<bimple::addr_expr>(callee)) {
            std::string mapped;
            if(ae->name == "__builtin_memcmp_eq" || ae->name == "__builtin_memcmp") {
                mapped = "memcmp";
            } else if(ae->name == "__builtin_strcmp_eq" || ae->name == "__builtin_strcmp") {
                mapped = "strcmp";
            } else if(ae->name == "__builtin_strncmp_eq" || ae->name == "__builtin_strncmp") {
                mapped = "strncmp";
            } else if(ae->name == "__builtin_bswap16") {
                // 2026-12-25：GCC optimized GIMPLE 仍保留 bswap builtin 呼叫，
                // 展開階段才會降成指令；轉成 LLVM 內建函式。
                mapped = "llvm.bswap.i16";
            } else if(ae->name == "__builtin_bswap32") {
                mapped = "llvm.bswap.i32";
            } else if(ae->name == "__builtin_bswap64") {
                mapped = "llvm.bswap.i64";
            } else if(ae->name == "__builtin_va_start") {
                mapped = "llvm.va_start";
                // GIMPLE 第二個引數是最後一個具名參數的索引；LLVM va_start 只需要 va_list 指標。
                if(args.size() > 1) args.resize(1);
            } else if(ae->name == "__builtin_va_copy") {
                mapped = "llvm.va_copy";
            } else if(ae->name == "__builtin_va_end") {
                mapped = "llvm.va_end";
            } else if(ae->name == "__builtin_return_address") {
                mapped = "llvm.returnaddress";
            } else if(ae->name == "__builtin_frame_address") {
                mapped = "llvm.frameaddress";
            } else if(ae->name == "__builtin_trap") {
                mapped = "llvm.trap";
            } else if(ae->name == "__builtin_prefetch") {
                mapped = "llvm.prefetch";
            } else if(ae->name == "__builtin_dwarf_cfa") {
                // 2026-12-26：GCC 的 __builtin_dwarf_cfa() 回傳 DWARF CFA，
                // 由 codegen 展開為 llvm.frameaddress(0) + 16。
                mapped = "wyrm.dwarf_cfa";
            }
            if(!mapped.empty()) {
                wyrm_globals::referenced_functions.erase(ae->name);
                ae->name = mapped;
            }
        }
        return std::make_unique<bimple::call>(
            std::move(callee),
            lhs == NULL_TREE ? nullptr : generate_atom(lhs),
            std::move(args)
        );
    }

    std::unique_ptr<bimple::function_return> generate_return(greturn* statement) {
        tree value = gimple_return_retval(statement);
        if(value == NULL_TREE) {
            return std::make_unique<bimple::function_return>();
        } else {
            return std::make_unique<bimple::function_return>(
                generate_atom(value)
            );
        }
    }

    std::unique_ptr<bimple::cond> generate_cond(gcond* statement) {
        tree_code code = gimple_cond_code(statement);
        tree lhs = gimple_cond_lhs(statement);
        tree rhs = gimple_cond_rhs(statement);
        bimple::operators op;
        switch(code) {
            case LT_EXPR:
                op = bimple::operators::lt;
                break;
            case GT_EXPR:
                op = bimple::operators::gt;
                break;
            case LE_EXPR:
                op = bimple::operators::lteq;
                break;
            case GE_EXPR:
                op = bimple::operators::gteq;
                break;
            case EQ_EXPR:
                op = bimple::operators::eq;
                break;
            case NE_EXPR:
                op = bimple::operators::neq;
                break;
            default:
                VERIFY(
                    false,
                    "Unhandled gimple condition operator",
                    static_cast<gimple_rhs_class_class>(get_gimple_rhs_class(code)),
                    get_tree_code_name(code)
                );
                __builtin_unreachable();
        }
        return std::make_unique<bimple::cond>(
            generate_atom(lhs),
            generate_atom(rhs),
            op
        );
    }

    // 2026-12-25：GIMPLE_SWITCH。
    std::unique_ptr<bimple::switch_stmt> generate_switch(gswitch* statement) {
        std::vector<std::pair<std::vector<uint64_t>, int>> cases;
        unsigned nlabels = gimple_switch_num_labels(statement);
        int default_target = -1;
        for(unsigned i = 0; i < nlabels; i++) {
            tree label = gimple_switch_label(statement, i);
            tree label_decl = CASE_LABEL(label);
            VERIFY(current_fun != nullptr, "generate_switch 不在函式上下文");
            basic_block target_bb = label_to_block(current_fun, label_decl);
            int target = target_bb->index;
            if(!CASE_LOW(label)) {
                default_target = target;
                continue;
            }
            uint64_t low = static_cast<uint64_t>(TREE_INT_CST_LOW(CASE_LOW(label)));
            uint64_t high = CASE_HIGH(label)
                ? static_cast<uint64_t>(TREE_INT_CST_LOW(CASE_HIGH(label)))
                : low;
            VERIFY(high >= low, "switch case 範圍反轉");
            VERIFY(high - low <= 100000, "switch case 範圍過大", high - low);
            std::vector<uint64_t> vals;
            for(uint64_t v = low; v <= high; v++) {
                vals.push_back(v);
                if(v == UINT64_MAX) break;
            }
            cases.emplace_back(std::move(vals), target);
        }
        VERIFY(default_target >= 0, "switch 缺少 default label");
        return std::make_unique<bimple::switch_stmt>(
            generate_atom(gimple_switch_index(statement)),
            std::move(cases),
            default_target
        );
    }

    // 2026-12-25：GIMPLE_ASM。
    std::unique_ptr<bimple::asm_stmt> generate_asm(gasm* statement) {
        auto out = std::make_unique<bimple::asm_stmt>();
        const char* str = gimple_asm_string(statement);
        out->template_str = str ? str : "";
        out->is_volatile = gimple_asm_volatile_p(statement);
        out->is_goto = gimple_asm_nlabels(statement) > 0;
        auto read_name = [] (tree cons) -> std::string {
            if(cons && TREE_CODE(cons) == TREE_LIST) {
                tree n = TREE_PURPOSE(cons);
                if(n && TREE_CODE(n) == IDENTIFIER_NODE) {
                    return IDENTIFIER_POINTER(n);
                }
                if(n && TREE_CODE(n) == STRING_CST) {
                    const char* data = TREE_STRING_POINTER(n);
                    int len = TREE_STRING_LENGTH(n);
                    if(len > 0 && data[len - 1] == '\0') len--;
                    return std::string(data, len);
                }
            }
            return "";
        };
        auto read_constraint = [] (tree cons) -> std::string {
            // GIMPLE 的 asm operand 是 TREE_LIST：TREE_PURPOSE 是另一個
            // TREE_LIST，真正的 constraint 字串在 TREE_VALUE 裡。
            if(cons && TREE_CODE(cons) == TREE_LIST) {
                cons = TREE_VALUE(cons);
            }
            if(!cons || TREE_CODE(cons) != STRING_CST) {
                return "";
            }
            // TREE_STRING_LENGTH 有時含結尾 NUL、有時不含（GCC 內部字串常數
            // 合併的差異），不能再無條件減一，否則會把 constraint 的最後一個
            // 字元砍掉（例如 "=r" 變成 "="、 "0" 變成空字串）。
            const char* data = TREE_STRING_POINTER(cons);
            int len = TREE_STRING_LENGTH(cons);
            if(len > 0 && data[len - 1] == '\0') {
                len--;
            }
            return std::string(data, len);
        };
        for(unsigned i = 0; i < gimple_asm_noutputs(statement); i++) {
            tree op = gimple_asm_output_op(statement, i);
            out->outputs.push_back({
                read_name(TREE_PURPOSE(op)),
                read_constraint(TREE_PURPOSE(op)),
                generate_atom(TREE_VALUE(op))
            });
        }
        for(unsigned i = 0; i < gimple_asm_ninputs(statement); i++) {
            tree op = gimple_asm_input_op(statement, i);
            out->inputs.push_back({
                read_name(TREE_PURPOSE(op)),
                read_constraint(TREE_PURPOSE(op)),
                generate_atom(TREE_VALUE(op))
            });
        }
        for(unsigned i = 0; i < gimple_asm_nlabels(statement); i++) {
            tree op = gimple_asm_label_op(statement, i);
            tree label_decl = TREE_VALUE(op);
            VERIFY(current_fun != nullptr, "generate_asm 不在函式上下文");
            basic_block target_bb = label_to_block(current_fun, label_decl);
            out->label_targets.push_back(target_bb->index);
        }
        for(unsigned i = 0; i < gimple_asm_nclobbers(statement); i++) {
            tree op = gimple_asm_clobber_op(statement, i);
            tree val = TREE_VALUE(op);
            std::string c;
            if(val && TREE_CODE(val) == STRING_CST) {
                const char* data = TREE_STRING_POINTER(val);
                int len = TREE_STRING_LENGTH(val);
                if(len > 0 && data[len - 1] == '\0') {
                    len--;
                }
                c.assign(data, len);
            } else if(val && TREE_CODE(val) == IDENTIFIER_NODE) {
                c = IDENTIFIER_POINTER(val);
            } else if(val) {
                c = get_tree_code_name(TREE_CODE(val));
            }
            out->clobbers.push_back(c);
        }
        return out;
    }

    std::unique_ptr<bimple::statement> generate_statement(gimple* statement) {
        switch(gimple_code(statement)) {
            case GIMPLE_ASSIGN:
                return generate_assignment(reinterpret_cast<gassign*>(statement));
            case GIMPLE_CALL:
                return generate_call(reinterpret_cast<gcall*>(statement));
            case GIMPLE_RETURN:
                return generate_return(reinterpret_cast<greturn*>(statement));
            case GIMPLE_COND:
                return generate_cond(reinterpret_cast<gcond*>(statement));
            case GIMPLE_SWITCH:
                return generate_switch(reinterpret_cast<gswitch*>(statement));
            case GIMPLE_ASM:
                return generate_asm(reinterpret_cast<gasm*>(statement));
            case GIMPLE_GOTO: {
                // 2026-12-25：一般 goto 已由 CFG 邊表示；computed goto
                // （例如 kernel/bpf/core.c 的 `goto *jumptable[...]`）需要
                // LLVM indirectbr，目標是跳轉位址，可能目標為本函式所有區塊。
                ggoto* gt = reinterpret_cast<ggoto*>(statement);
                tree dest = gimple_goto_dest(gt);
                if(TREE_CODE(dest) == LABEL_DECL) {
                    return {};
                }
                // 可能的目標（bb->succs）在 generate_bb 補上；不能列出所有區塊，
                // 否則 LLVM 會多出不存在的前驅邊，讓目標區塊的 PHI 驗證失敗。
                return std::make_unique<bimple::indirect_goto>(
                    generate_atom(dest), std::vector<int>()
                );
            }
            case GIMPLE_DEBUG: // 除錯資訊不影響程式行為
            case GIMPLE_PREDICT: // nothing for now
            case GIMPLE_LABEL:
            case GIMPLE_NOP:
                return {};
            default:
                VERIFY(
                    false,
                    "Unhandled gimple statement",
                    static_cast<gimple_code_class>(gimple_code(statement))
                );
                __builtin_unreachable();
        }
    }

    bimple::basic_block generate_bb(basic_block bb) {
        bimple::basic_block bbb;
        bbb.index = bb->index;
        // Handle phi nodes
        for(gphi_iterator it = gsi_start_phis(bb); !gsi_end_p(it); gsi_next(&it)) {
            gphi* phi = it.phi();
            tree result = gimple_phi_result(phi);
            // virtual memory phi
            if(TREE_CODE(TREE_TYPE(result)) == VOID_TYPE) {
                continue;
            }
            bimple::phi bimple_phi;
            bimple_phi.result = {get_identifier_value(result), generate_type(TREE_TYPE(result))};
            for (unsigned i = 0; i < gimple_phi_num_args(phi); i++) {
                basic_block src = gimple_phi_arg_edge(phi, i)->src;
                tree def = gimple_phi_arg_def(phi, i);
                bimple_phi.values.push_back({src->index, generate_atom(def)});
            }
            bbb.phis.push_back(std::move(bimple_phi));
        }
        // Handle statements
        for(gimple_stmt_iterator it = gsi_start_bb(bb); !gsi_end_p(it); gsi_next(&it)) {
            auto statement = generate_statement(gsi_stmt(it));
            if(statement) {
                bbb.statements.push_back(std::move(statement));
            }
        }
        // 2026-12-25：computed goto 的可能目標就是 GCC CFG 給的 abnormal 邊。
        if(!bbb.statements.empty() &&
           bbb.statements.back()->tag == bimple::statement_tag::indirect_goto) {
            auto* ig = bimple::downcast<bimple::indirect_goto>(bbb.statements.back());
            edge e;
            edge_iterator ei;
            FOR_EACH_EDGE(e, ei, bb->succs) {
                ig->targets.push_back(e->dest->index);
            }
        }
        // 2026-12-25：asm goto 的分支目標已經在 asm_stmt 中，另外找出 fallthrough 區塊。
        if(!bbb.statements.empty() && bbb.statements.back()->tag == bimple::statement_tag::asm_stmt) {
            auto* as = bimple::downcast<bimple::asm_stmt>(bbb.statements.back());
            if(as->is_goto) {
                edge e;
                edge_iterator ei;
                FOR_EACH_EDGE(e, ei, bb->succs) {
                    if(e->flags & EDGE_FALLTHRU) {
                        as->fallthrough_target = e->dest->index;
                        break;
                    }
                }
                if(as->fallthrough_target < 0) {
                    FOR_EACH_EDGE(e, ei, bb->succs) {
                        if(std::find(as->label_targets.begin(), as->label_targets.end(),
                                      e->dest->index) == as->label_targets.end()) {
                            as->fallthrough_target = e->dest->index;
                            break;
                        }
                    }
                }
                VERIFY(as->fallthrough_target >= 0, "asm goto 找不到 fallthrough 區塊");
            }
        }
        // Handle edges
        if(!bbb.statements.empty() && bbb.statements.back()->tag == bimple::statement_tag::cond) {
            // https://github.com/gcc-mirror/gcc/blob/5d2a360f0a541646abb11efdbabc33c6a04de7ee/gcc/tree-cfg.cc#L9511
            edge e = EDGE_SUCC(bb, 0);
            if(e->flags & EDGE_TRUE_VALUE) {
                VERIFY(EDGE_SUCC(bb, 1)->flags & EDGE_FALSE_VALUE);
                bbb.successors = {e->dest->index, EDGE_SUCC(bb, 1)->dest->index};
            } else if(e->flags & EDGE_FALSE_VALUE) {
                VERIFY(EDGE_SUCC(bb, 1)->flags & EDGE_TRUE_VALUE);
                bbb.successors = {EDGE_SUCC(bb, 1)->dest->index, e->dest->index};
            } else {
                VERIFY(false, "", e->flags);
            }
        } /*else if(auto cond = dynamic_cast<bimple::cond*>(bbb.statements.back().get())) {

        }*/ else {
            edge e;
            edge_iterator ei;
            FOR_EACH_EDGE(e, ei, bb->succs) {
                // EDGE_ABNORMAL（setjmp／computed goto／例外）不是 LLVM 的條件分支：
                // 若把 abnormal dispatcher 也算進 successors，setjmp 所在的區塊會變成
                // 「兩個後繼但最後述句不是 cond」，generate_terminator 就會 VERIFY 失敗
                // （GCC 16 LTO 編 ZFS lua/ldo.c 的 luaD_rawrunprotected 時實錘）。
                // computed goto 的間接分支目標已由上方 indirect_goto 單獨收集，不受影響。
                if(e->flags & EDGE_ABNORMAL) continue;
                bbb.successors.push_back(e->dest->index);
            }
        }
        return bbb;
    }

    // 2026-12-25：輸出本編譯單元的 symbol alias（init_module／cleanup_module 等）。
    std::vector<wyrm_alias_info> generate_aliases() {
        std::vector<wyrm_alias_info> result;
        symtab_node* node;
        FOR_EACH_SYMBOL(node) {
            if(!node->definition || !node->alias) continue;
            tree decl = node->decl;
            if(!decl) continue;
            if(TREE_CODE(decl) != FUNCTION_DECL && TREE_CODE(decl) != VAR_DECL) continue;
            symtab_node* target = node->ultimate_alias_target();
            if(!target || !target->decl || target->decl == decl) continue;
            std::string name = decl_name(decl);
            std::string target_name = decl_name(target->decl);
            if(name.empty() || target_name.empty() || name == target_name) continue;
            record_symbol_dso_local(name, decl);
            wyrm_alias_info info;
            info.name = std::move(name);
            info.target = std::move(target_name);
            info.type = generate_type(TREE_TYPE(decl));
            info.is_function = (TREE_CODE(decl) == FUNCTION_DECL);
            result.push_back(std::move(info));
        }
        return result;
    }

    // 2026-12-25：輸出本編譯單元所有有定義的全域／靜態變數。
    // GCC 的 GIMPLE 只有函式主體，未在本 TU 被函式引用的 global（例如
    // arch/x86/boot/video-mode.c 的 adapter、do_restore）不會出現在任何述句，
    // 只靠轉換函式會漏掉它們的定義，連結時就變成 undefined reference。
    std::vector<std::unique_ptr<bimple::atom>> generate_globals() {
        std::vector<std::unique_ptr<bimple::atom>> result;
        varpool_node* node;
        FOR_EACH_DEFINED_VARIABLE(node) {
            tree decl = node->decl;
            if(!decl || TREE_CODE(decl) != VAR_DECL) continue;
            if(node->in_other_partition || node->alias) continue;
            if(DECL_EXTERNAL(decl) || DECL_HARD_REGISTER(decl)) continue;
            if(DECL_HAS_VALUE_EXPR_P(decl)) continue;
            if(DECL_IN_CONSTANT_POOL(decl) && TREE_ASM_WRITTEN(decl)) continue;
            if(TYPE_SIZE(TREE_TYPE(decl)) == NULL_TREE) {
                fprintf(stderr, "wyrm: 跳過型別不完整的全域變數 %s\n",
                        decl_name(decl).c_str());
                continue;
            }
            result.push_back(make_var_addr(decl));
        }
        return result;
    }

    // 2026-12-25：產生型別的零值常數，用於補上 GCC 留下的未定義 default-def SSA_NAME。
    std::unique_ptr<bimple::atom> make_zero_atom(tree type) {
        auto btype = generate_type(type);
        switch(TREE_CODE(type)) {
            case INTEGER_TYPE:
            case BOOLEAN_TYPE:
            case ENUMERAL_TYPE:
            case POINTER_TYPE:
                return std::make_unique<bimple::integer_constant>(0, std::move(btype));
            case COMPLEX_TYPE: {
                auto elem_type = TREE_TYPE(type);
                if(!INTEGRAL_TYPE_P(elem_type)) return nullptr;
                auto real = std::make_unique<bimple::integer_constant>(
                    0, generate_type(elem_type)
                );
                auto imag = std::make_unique<bimple::integer_constant>(
                    0, generate_type(elem_type)
                );
                return std::make_unique<bimple::complex_constant>(
                    std::move(real), std::move(imag), std::move(btype)
                );
            }
            case VECTOR_TYPE: {
                tree elem_type = TREE_TYPE(type);
                if(!INTEGRAL_TYPE_P(elem_type)) return nullptr;
                auto* vt = VERIFY(bimple::downcast<bimple::vector_type>(btype));
                std::vector<std::unique_ptr<bimple::atom>> elems;
                for(unsigned i = 0; i < vt->length; i++) {
                    elems.push_back(std::make_unique<bimple::integer_constant>(
                        0, generate_type(elem_type)
                    ));
                }
                return std::make_unique<bimple::vector_constant>(
                    std::move(elems), std::move(btype)
                );
            }
            default:
                return nullptr;
        }
    }

    // 2026-12-26：依 GCC 的每函式 target options 產生 LLVM IR 的 target-features
    // 屬性。LTO 時 amdgpu display 的 FPU 編譯單元（-msse -msse2 -mhard-float）
    // 與一般核心程式碼（-mno-sse -mno-sse2 -mno-80387）會合併在同一個 LLVM
    // module；模組層 clang 旗標固定是核心基準（無 SSE／MMX／x87），因此要把
    // 個別函式啟用的 ISA 寫進 target-features，否則 FP 運算會被 clang 降成
    // 核心不提供的 libgcc 軟體浮點函式（__adddf3 等）。
    // 但 LLVM IR 的 "target-features" 函式屬性會覆蓋整個特徵集合（不是疊加在
    // 模組層旗標上）：只輸出正的 FPU 特徵會把 clang 模組層已設定好的 retpoline
    // 特徵（+retpoline-external-thunk 等）與 x86-64 基準特徵
    // （+cmov,+cx8,+fxsr）一併蓋掉，導致 FPU 函式內的 indirect call 沒有
    // __x86_indirect_thunk_*（objtool 報
    // "indirect call found in MITIGATION_RETPOLINE build"）。
    // 因此對需要非基準特徵的函式輸出完整字串：基準特徵、依
    // -mindirect-branch 決定的 retpoline 特徵，以及所有 ISA 特徵明確 +/-。
    // 注意不要輸出 3dnow：clang 24 會警告
    // "'-3dnow' is not a recognized feature for this target"。
    static std::string function_target_features(tree decl) {
        cl_target_option* to = target_opts_for_fn(decl);
        if(!to) return "";
        const HOST_WIDE_INT isa = to->x_ix86_isa_flags;
        const HOST_WIDE_INT tf = to->x_target_flags;
        const bool sse = (isa & OPTION_MASK_ISA_SSE) != 0;
        const bool sse2 = (isa & OPTION_MASK_ISA_SSE2) != 0;
        const bool sse3 = (isa & OPTION_MASK_ISA_SSE3) != 0;
        const bool ssse3 = (isa & OPTION_MASK_ISA_SSSE3) != 0;
        const bool sse4_1 = (isa & OPTION_MASK_ISA_SSE4_1) != 0;
        const bool sse4_2 = (isa & OPTION_MASK_ISA_SSE4_2) != 0;
        const bool sse4a = (isa & OPTION_MASK_ISA_SSE4A) != 0;
        const bool avx = (isa & OPTION_MASK_ISA_AVX) != 0;
        const bool avx2 = (isa & OPTION_MASK_ISA_AVX2) != 0;
        const bool avx512f = (isa & OPTION_MASK_ISA_AVX512F) != 0;
        const bool mmx = (isa & OPTION_MASK_ISA_MMX) != 0;
        const bool x87 = (tf & MASK_80387) != 0;
        // 模組層固定使用核心基準（-mno-sse -mno-sse2 ... -mno-80387）：
        // 沒有啟用任何非基準特徵時不輸出屬性，直接繼承模組層設定。
        if(!(sse || sse2 || sse3 || ssse3 || sse4_1 || sse4_2 || sse4a ||
             avx || avx2 || avx512f || mmx || x87)) {
            return "";
        }
        std::string features = "+cmov,+cx8,+fxsr";
        auto add = [&](bool enabled, const char* name) {
            features += ",";
            features += enabled ? "+" : "-";
            features += name;
        };
        add(sse, "sse");
        add(sse2, "sse2");
        add(sse3, "sse3");
        add(ssse3, "ssse3");
        add(sse4_1, "sse4.1");
        add(sse4_2, "sse4.2");
        add(sse4a, "sse4a");
        add(avx, "avx");
        add(avx2, "avx2");
        add(avx512f, "avx512f");
        add(mmx, "mmx");
        add(x87, "x87");
        switch(global_options.x_ix86_indirect_branch) {
            case indirect_branch_thunk_extern:
                features += ",+retpoline-external-thunk"
                            ",+retpoline-indirect-branches"
                            ",+retpoline-indirect-calls";
                break;
            case indirect_branch_thunk:
            case indirect_branch_thunk_inline:
                features += ",+retpoline-indirect-branches"
                            ",+retpoline-indirect-calls";
                break;
            default:
                features += ",-retpoline-external-thunk"
                            ",-retpoline-indirect-branches"
                            ",-retpoline-indirect-calls";
                break;
        }
        return features;
    }

    bimple::function generate_function(function* fun) {
        current_fun = fun;
        volatile_nodes.clear();
        full_complex_names.clear();
        bimple::function function;
        function.identifier = decl_name(fun->decl);
        function.target_features = function_target_features(fun->decl);
        record_symbol_dso_local(function.identifier, fun->decl);
        function.is_used = DECL_PRESERVE_P(fun->decl);
        // GCC 的 nocf_check 屬性掛在函式型別（FUNCTION_TYPE）的 attributes，
        // 不是 DECL_ATTRIBUTES。
        if(lookup_attribute("nocf_check", TYPE_ATTRIBUTES(TREE_TYPE(fun->decl))) ||
           lookup_attribute("nocf_check", DECL_ATTRIBUTES(fun->decl))) {
            function.nocf_check = true;
        }
        // 2026-12-26：不要把 notrace 函式加上 fentry，也不要對
        // __no_stack_protector 函式加 stack protector。
        if(lookup_attribute("no_instrument_function", DECL_ATTRIBUTES(fun->decl))) {
            function.no_instrument_function = true;
        }
        if(lookup_attribute("no_stack_protector", DECL_ATTRIBUTES(fun->decl)) ||
           lookup_attribute("no_stack_protector", TYPE_ATTRIBUTES(TREE_TYPE(fun->decl)))) {
            function.no_stack_protector = true;
        }
        if(lookup_attribute("stack_protect", DECL_ATTRIBUTES(fun->decl))) {
            function.stack_protect = true;
        }
        if(tree pfe = lookup_attribute("patchable_function_entry",
                                        DECL_ATTRIBUTES(fun->decl))) {
            tree args = TREE_VALUE(pfe);
            unsigned long n = tree_to_uhwi(TREE_VALUE(args));
            unsigned long m = TREE_CHAIN(args)
                ? tree_to_uhwi(TREE_VALUE(TREE_CHAIN(args)))
                : 0;
            if(m > n) m = 0;
            function.patchable_function_prefix = static_cast<int>(m);
            function.patchable_function_entry = static_cast<int>(n - m);
        }
        if(DECL_SECTION_NAME(fun->decl)) {
            function.section = DECL_SECTION_NAME(fun->decl);
        }
        // 2026-12-25：先記錄本函式所有 GIMPLE_LABEL 的區塊位置，供 computed
        // goto 的 &&label 使用（GCC 在 expand 之後會釋放 CFG，不能等到
        // PLUGIN_FINISH_UNIT 才查）。
        {
            basic_block bb;
            FOR_EACH_BB_FN(bb, fun) {
                for(gimple_stmt_iterator gsi = gsi_start_bb(bb);
                    !gsi_end_p(gsi); gsi_next(&gsi)) {
                    gimple* stmt = gsi_stmt(gsi);
                    if(gimple_code(stmt) != GIMPLE_LABEL) break;
                    tree label = gimple_label_label(as_a<glabel*>(stmt));
                    if(label && TREE_CODE(label) == LABEL_DECL && DECL_NAME(label)) {
                        wyrm_globals::label_blocks[{
                            function.identifier,
                            std::string(gcc_str(DECL_NAME(label)->identifier.id.str))
                        }] = bb->index;
                    }
                }
            }
        }
        function.return_type = generate_type(TREE_TYPE(TREE_TYPE(fun->decl)));
        function.varargs = stdarg_p(TREE_TYPE(fun->decl));
        tree arg = DECL_ARGUMENTS(fun->decl);
        while(arg) {
            auto arg_type = generate_type(TREE_TYPE(arg));
            std::string arg_name = DECL_NAME(arg)
                ? std::string(gcc_str(DECL_NAME(arg)->identifier.id.str))
                : std::string("tmp");
            function.args.push_back(
                std::make_pair(
                    arg_name,
                    std::move(arg_type)
                )
            );
            arg = DECL_CHAIN(arg);
        }
        // handle entry block
        auto entry_bb = generate_bb(ENTRY_BLOCK_PTR_FOR_FN(fun));
        // generate copies from args to initial ssa definitions
        for(arg = DECL_ARGUMENTS(fun->decl); arg != NULL; arg = DECL_CHAIN(arg)) {
            tree def = ssa_default_def(fun, arg);
            if(def) {
                entry_bb.statements.push_back(
                    std::make_unique<bimple::unary_assignment>(
                        generate_atom(def),
                        std::make_unique<bimple::variable>(
                            IDENTIFIER_POINTER(SSA_NAME_IDENTIFIER(def)),
                            generate_type(TREE_TYPE(def)) // TODO
                        ),
                        bimple::operators::assign
                    )
                );
            }
            // 2026-12-25：記憶體常駐的參數（例如 -O0 以值傳入的 struct、或取過
            // 位址的參數）在 GIMPLE 中直接以 PARM_DECL 存取，make_var_addr 會為它
            // 配置一個 alloca；必須在入口把 ABI 傳入的 LLVM 參數值寫進去，
            // 否則讀到的是未初始化的堆疊垃圾。
            if(TREE_ADDRESSABLE(arg) || !def) {
                auto off = std::make_unique<bimple::integer_constant>(
                    0, std::make_unique<bimple::integer>(64, false, 64)
                );
                auto lhs = std::make_unique<bimple::mem_ref>(
                    make_var_addr(arg),
                    std::move(off),
                    generate_type(TREE_TYPE(arg)),
                    nullptr, nullptr, nullptr, nullptr,
                    false, 0, 0, nullptr, false
                );
                std::string arg_name = DECL_NAME(arg)
                    ? std::string(gcc_str(DECL_NAME(arg)->identifier.id.str))
                    : std::string("tmp");
                auto rhs = std::make_unique<bimple::variable>(
                    std::move(arg_name),
                    generate_type(TREE_TYPE(arg))
                );
                entry_bb.statements.push_back(
                    std::make_unique<bimple::unary_assignment>(
                        std::move(lhs),
                        std::move(rhs),
                        bimple::operators::assign
                    )
                );
            }
        }
        // 2026-12-25：GCC 最佳化器（例如把 lib/vsprintf、kernel/sysctl 的內聯函式
        // 展開後）可能留下非參數的 default-def SSA_NAME（dump 中的
        // `size_t _78(D);`），代表原始程式在該路徑使用未初始化的值；GCC 自己編出來
        // 也是讀取未定義的暫存器／堆疊值。LLVM IR 不允許引用未定義的 SSA 名稱，
        // 因此在入口區塊把它初始化為零（指標為 null）。
        if(vec<tree, va_gc>* ssa_vec = SSANAMES(fun)) {
            for(unsigned i = 1; i < ssa_vec->length(); i++) {
                tree name = (*ssa_vec)[i];
                if(!name || TREE_CODE(name) != SSA_NAME) continue;
                if(!SSA_NAME_IS_DEFAULT_DEF(name)) continue;
                tree var = SSA_NAME_VAR(name);
                if(!var || TREE_CODE(var) == PARM_DECL) continue;
                if(TREE_CODE(TREE_TYPE(name)) == VOID_TYPE) continue;
                auto zero = make_zero_atom(TREE_TYPE(name));
                if(!zero) continue;
                entry_bb.statements.push_back(
                    std::make_unique<bimple::unary_assignment>(
                        generate_atom(name),
                        std::move(zero),
                        bimple::operators::assign
                    )
                );
            }
        }
        // 2026-12-25：GCC 最佳化過的基本區塊編號不保證連續（被刪除的區塊會留下空缺），
        // 不能假設 basic_blocks[k].index == k；原本的 ASSERT 在 NDEBUG 下被停用，
        // 啟用斷言後會誤報。留下原有 index（llvm_bb 依 index 命名）。
        function.basic_blocks.push_back(std::move(entry_bb));
        // handle exit block
        function.basic_blocks.push_back(generate_bb(EXIT_BLOCK_PTR_FOR_FN(fun)));
        // generate basic blocks
        basic_block bb;
        FOR_EACH_BB_FN(bb, fun) {
            function.basic_blocks.push_back(generate_bb(bb));
        }
        // topological order while we're here
        std::vector<int> postorder(last_basic_block_for_fn(fun));
        int nof_blocks = post_order_compute(postorder.data(), true, true);
        // for(int i = nof_blocks - 1; i >= 0; i--) {
        //     // basic_block gcc_bb = (*fun->cfg->x_basic_block_info)[postorder[i]];
        //     //gccbb2bb[gcc_bb] = func->build_bb();
        //     // debug_bb(gcc_bb);
        // }
        std::reverse(postorder.begin(), postorder.end());
        function.topological = std::move(postorder);
        return function;
    };

    // because gcc can't be normal in any regard
    const char* gcc_str(const unsigned char* gcc_str) {
        return reinterpret_cast<const char*>(gcc_str);
    }
};

simple_gimple_to_bimple_converter::simple_gimple_to_bimple_converter() : pimpl(std::make_unique<impl>()) {}

simple_gimple_to_bimple_converter::~simple_gimple_to_bimple_converter() = default;

bimple::function simple_gimple_to_bimple_converter::generate_function(function* fun) {
    return pimpl->generate_function(fun);
}

std::vector<std::unique_ptr<bimple::atom>> simple_gimple_to_bimple_converter::generate_globals() {
    return pimpl->generate_globals();
}

std::vector<wyrm_alias_info> simple_gimple_to_bimple_converter::generate_aliases() {
    return pimpl->generate_aliases();
}
