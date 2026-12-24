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
#include <except.h>
#include <gimple-ssa.h>
#include <tree-dfa.h>
#include <tree-ssanames.h>
#include <gimple-iterator.h>
#include <gimple-pretty-print.h>
#include <plugin-version.h>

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
    std::size_t type_size(tree type) {
        return TREE_INT_CST_LOW(TYPE_SIZE(type));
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

    std::unique_ptr<bimple::atom> make_var_addr(tree node) {
        auto ptr_type = std::make_unique<bimple::pointer>(
            generate_type(TREE_TYPE(node)), 64
        );
        uint64_t storage_bytes = type_size(TREE_TYPE(node)) / 8;
        if(storage_bytes == 0) storage_bytes = 1;
        if(is_local_var(node)) {
            // 區域變數用 ACE 名稱 + UID 當唯一 key，避免不同 scope 同名變數撞在一起。
            std::string lname = std::string(gcc_str(DECL_NAME(node)->identifier.id.str))
                + "." + std::to_string(DECL_UID(node));
            return std::make_unique<bimple::local_addr>(std::move(lname), std::move(ptr_type), storage_bytes);
        }
        std::string name = decl_name(node);
        auto ae = std::make_unique<bimple::addr_expr>(std::move(name), std::move(ptr_type));
        ae->is_variable = true;
        ae->storage_size = storage_bytes;
        ae->is_array_storage = (TREE_CODE(TREE_TYPE(node)) == ARRAY_TYPE);
        // 有實體定義（非 extern）的全域／靜態變數。
        if(!DECL_EXTERNAL(node)) {
            ae->is_definition = true;
            tree init = DECL_INITIAL(node);
            if(!ae->is_array_storage && init && TREE_CODE(init) == INTEGER_CST) {
                ae->has_initializer = true;
                ae->initializer = static_cast<uint64_t>(TREE_INT_CST_LOW(init));
            }
        }
        return ae;
    }

    std::unique_ptr<bimple::atom> make_string_addr(tree str) {
        std::string bytes(TREE_STRING_POINTER(str), TREE_STRING_LENGTH(str));
        return std::make_unique<bimple::addr_expr>(
            wyrm_globals::intern_string(std::move(bytes)),
            generate_type(TREE_TYPE(str))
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
                return make_var_addr(node);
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
                std::move(base), std::move(off), std::move(elem_type)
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
            generate_atom(idx), std::move(step)
        );
    }

    std::unique_ptr<bimple::type> generate_type(tree type) {
        switch(TREE_CODE(type)) {
            case VOID_TYPE:
                return std::make_unique<bimple::void_type>();
            case INTEGER_TYPE:
                return std::make_unique<bimple::integer>(unsigned(TYPE_PRECISION(type)), !!TYPE_UNSIGNED(type), type_size(type));
            case BOOLEAN_TYPE:
                // TODO
                return std::make_unique<bimple::integer>(unsigned(TYPE_PRECISION(type)), !!TYPE_UNSIGNED(type), type_size(type));
                // return std::make_unique<bimple::boolean>(type_size(type));
            case REAL_TYPE:
                return std::make_unique<bimple::real>(unsigned(TYPE_PRECISION(type)), type_size(type));
            case POINTER_TYPE:
                return std::make_unique<bimple::pointer>(generate_type(TREE_TYPE(type)), type_size(type));
            case ARRAY_TYPE:
                // 2026-12-25：字串常值等的 ADDR_EXPR 型別可能是 array_type；
                // 在 LLVM IR 位址就是 ptr，元素型別保留給後續 GEP。
                return std::make_unique<bimple::pointer>(generate_type(TREE_TYPE(type)), type_size(type));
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

    std::unique_ptr<bimple::atom> generate_atom(tree node) {
        switch(TREE_CODE(node)) {
            case IDENTIFIER_NODE:
            case SSA_NAME:
                return std::make_unique<bimple::variable>(
                    get_identifier_value(node),
                    generate_type(TREE_TYPE(node))
                );
            case INTEGER_CST:
                return std::make_unique<bimple::integer_constant>(
                    static_cast<uint64_t>(TREE_INT_CST_LOW(node)),
                    generate_type(TREE_TYPE(node))
                );
            case REAL_CST:
                return std::make_unique<bimple::real_constant>(
                    stringify_real_cst(node),
                    generate_type(TREE_TYPE(node))
                );
            case VAR_DECL:
                {
                    auto base = make_var_addr(node);
                    auto off = std::make_unique<bimple::integer_constant>(
                        0, std::make_unique<bimple::integer>(64, false, 64)
                    );
                    return std::make_unique<bimple::mem_ref>(
                        std::move(base), std::move(off), generate_type(TREE_TYPE(node))
                    );
                }
            case ARRAY_REF:
                return make_array_ref(node);
            case MEM_REF:
                return std::make_unique<bimple::mem_ref>(
                    generate_atom(TREE_OPERAND(node, 0)),
                    generate_atom(TREE_OPERAND(node, 1)),
                    generate_type(TREE_TYPE(node))
                );
            case TARGET_MEM_REF:
                return std::make_unique<bimple::mem_ref>(
                    generate_atom(TMR_BASE(node)),
                    generate_atom(TMR_OFFSET(node)),
                    generate_type(TREE_TYPE(node)),
                    TMR_INDEX(node) ? generate_atom(TMR_INDEX(node)) : nullptr,
                    TMR_STEP(node) ? generate_atom(TMR_STEP(node)) : nullptr,
                    TMR_INDEX2(node) ? generate_atom(TMR_INDEX2(node)) : nullptr,
                    nullptr
                );
            case ADDR_EXPR:
                // seems to be used for referencing storage or global items, e.g. function names
                if(TREE_CODE(TREE_OPERAND(node, 0)) == STRING_CST) {
                    return make_string_addr(TREE_OPERAND(node, 0));
                }
                if(TREE_CODE(TREE_OPERAND(node, 0)) == VAR_DECL) {
                    return make_var_addr(TREE_OPERAND(node, 0));
                }
                // 2026-12-25：&arr[i] / &"str"[i]（GIMPLE 常見形式：ADDR_EXPR(ARRAY_REF(...))）
                if(TREE_CODE(TREE_OPERAND(node, 0)) == ARRAY_REF) {
                    return make_address_of(TREE_OPERAND(node, 0));
                }
                return std::make_unique<bimple::addr_expr>(
                    get_referenced_value(TREE_OPERAND(node, 0)),
                    generate_type(TREE_TYPE(node))
                );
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
            case TRUNC_DIV_EXPR:
                op = bimple::operators::trunc_div;
                break;
            case TRUNC_MOD_EXPR:
                op = bimple::operators::trunc_mod;
                break;
            case RDIV_EXPR:
                op = bimple::operators::rdiv;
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
        bimple::operators op;
        switch(code) {
            case INTEGER_CST:
            case REAL_CST:
            case NOP_EXPR:
            case SSA_NAME:
            case FLOAT_EXPR: // used for int -> real
            case FIX_TRUNC_EXPR: // used for real -> int
                op = bimple::operators::assign;
                break;
            case VAR_DECL:
            case ARRAY_REF:
            case MEM_REF:
            case TARGET_MEM_REF:
                op = bimple::operators::mem_ref;
                break;
            case ADDR_EXPR:
                op = bimple::operators::assign;
                break;
            case BIT_NOT_EXPR:
                op = bimple::operators::bit_not;
                break;
            case NEGATE_EXPR:
                op = bimple::operators::neg;
                break;
            default:
                VERIFY(
                    false,
                    "Unhandled unary assignment operator",
                    get_tree_code_name(code)
                );
                __builtin_unreachable();
        }
        return std::make_unique<bimple::unary_assignment>(
            generate_atom(lhs),
            generate_atom(rhs),
            op
        );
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
        }
        switch(get_gimple_rhs_class(code)) {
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

    std::unique_ptr<bimple::call> generate_call(gcall* statement) {
        tree lhs = gimple_call_lhs(statement);
        tree fun = gimple_call_fn(statement);
        // VERIFY(
        //     false,
        //     "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx",
        //     get_tree_code_name(TREE_CODE(fun))
        // );
        std::vector<std::unique_ptr<bimple::atom>> args;
        for(int i = 0; i < gimple_call_num_args(statement); i++){
            tree arg = gimple_call_arg(statement, i);
            args.push_back(generate_atom(arg));
        }
        return std::make_unique<bimple::call>(
            generate_atom(fun),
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
                bbb.successors.push_back(e->dest->index);
            }
        }
        return bbb;
    }

    bimple::function generate_function(function* fun) {
        bimple::function function;
        function.identifier = decl_name(fun->decl);
        function.return_type = generate_type(TREE_TYPE(TREE_TYPE(fun->decl)));
        tree arg = DECL_ARGUMENTS(fun->decl);
        while(arg) {
            function.args.push_back(
                std::make_pair(
                    gcc_str(DECL_NAME(arg)->identifier.id.str),
                    generate_type(TREE_TYPE(arg))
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
        }
        function.basic_blocks.push_back(std::move(entry_bb));
        ASSERT(function.basic_blocks.back().index == function.basic_blocks.size() - 1);
        // handle exit block
        function.basic_blocks.push_back(generate_bb(EXIT_BLOCK_PTR_FOR_FN(fun)));
        ASSERT(function.basic_blocks.back().index == function.basic_blocks.size() - 1);
        // generate basic blocks
        basic_block bb;
        FOR_EACH_BB_FN(bb, fun) {
            function.basic_blocks.push_back(generate_bb(bb));
            ASSERT(function.basic_blocks.back().index == function.basic_blocks.size() - 1);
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
