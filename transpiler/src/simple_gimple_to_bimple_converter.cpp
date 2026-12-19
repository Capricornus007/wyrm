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
#include <functional>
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

    // MLFS patch: depth guard for self-referential types (vtable pointers in C++ classes)
    unsigned type_depth = 0;
    std::unique_ptr<bimple::type> generate_type(tree type) {
        if(type_depth > 8) {
            return std::make_unique<bimple::pointer>(std::make_unique<bimple::void_type>(), type_size(type));
        }
        ++type_depth;
        struct DepthGuard { unsigned& d; ~DepthGuard(){ --d; } } depth_guard{type_depth};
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
            // MLFS patch: C++ reference behaves as a pointer in LLVM IR
            case REFERENCE_TYPE:
                return std::make_unique<bimple::pointer>(generate_type(TREE_TYPE(type)), type_size(type));
            // MLFS patch: enum behaves as its underlying integer
            case ENUMERAL_TYPE:
                return std::make_unique<bimple::integer>(unsigned(TYPE_PRECISION(type)), !!TYPE_UNSIGNED(type), type_size(type));
            // MLFS patch: GCC RECORD_TYPE = C/C++ struct/class. Expand FIELD_DECL chain.
            case RECORD_TYPE:
                {
                    // MLFS P2-1: an LLVM literal struct cannot model GCC's
                    // packed layout or bit-field packing.  Refuse loudly
                    // instead of silently producing a wrong memory layout.
                    VERIFY(!TYPE_PACKED(type),
                           "packed struct layout not supported (LLVM literal struct layout would differ)");
                    std::vector<std::unique_ptr<bimple::type>> fields;
                    // Skip zero-width / artificial base fields only when they carry no storage.
                    for(tree f = TYPE_FIELDS(type); f != NULL_TREE; f = DECL_CHAIN(f)) {
                        if(TREE_CODE(f) == FIELD_DECL) {
                            VERIFY(!DECL_PACKED(f) && !DECL_BIT_FIELD(f),
                                   "packed/bit-field struct member not supported (LLVM literal struct layout would differ)");
                            tree ft = TREE_TYPE(f);
                            // MLFS: flatten nested record fields so o.i.v = flat index
                            if(TREE_CODE(ft) == RECORD_TYPE) {
                                auto sub = generate_type(ft);
                                auto* st = bimple::downcast<bimple::struct_type>(sub);
                                for(auto& sf : st->fields) fields.push_back(std::move(sf));
                            } else {
                                fields.push_back(generate_type(ft));
                            }
                        }
                    }
                    return std::make_unique<bimple::struct_type>(std::move(fields), type_size(type));
                }
            // MLFS patch: vtable arrays (_ZTV*) - model as an aggregate of elements
            case ARRAY_TYPE:
                {
                    std::vector<std::unique_ptr<bimple::type>> elems;
                    std::size_t total = type_size(type);
                    std::size_t esz = TYPE_SIZE(TREE_TYPE(type)) ? type_size(TREE_TYPE(type)) : 0;
                    std::size_t cnt = (esz && total >= esz) ? (total / esz) : 1;
                    if(cnt == 0) cnt = 1;
                    for(std::size_t i = 0; i < cnt; ++i) {
                        elems.push_back(generate_type(TREE_TYPE(type)));
                    }
                    return std::make_unique<bimple::struct_type>(std::move(elems), total);
                }
            // MLFS patch: C++ METHOD_TYPE - args come from TYPE_ARG_TYPES, not DECL_ARGUMENTS
            case METHOD_TYPE:
                {
                    auto return_type = generate_type(TREE_TYPE(type));
                    std::vector<std::unique_ptr<bimple::type>> args;
                    for(tree t = TYPE_ARG_TYPES(type); t != NULL_TREE && t != void_list_node; t = TREE_CHAIN(t)) {
                        args.push_back(generate_type(TREE_VALUE(t)));
                    }
                    return std::make_unique<bimple::function_type>(std::move(return_type), std::move(args));
                }
            case FUNCTION_TYPE:
                {
                    auto return_type = generate_type(TREE_TYPE(type));
                    std::vector<std::unique_ptr<bimple::type>> args;
                    // MLFS patch: use TYPE_ARG_TYPES (not DECL_ARGUMENTS) - the latter
                    // segfaults on type nodes reached via vtable RECORD fields.
                    if(TYPE_ARG_TYPES(type) != NULL_TREE) {
                        for(tree t = TYPE_ARG_TYPES(type); t != NULL_TREE && t != void_list_node; t = TREE_CHAIN(t)) {
                            args.push_back(generate_type(TREE_VALUE(t)));
                        }
                    }
                    return std::make_unique<bimple::function_type>(
                        std::move(return_type),
                        std::move(args)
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
            case PARM_DECL:
            case VAR_DECL:
            case FIELD_DECL:
                if(DECL_NAME(node) != NULL_TREE) {
                    return gcc_str(DECL_NAME(node)->identifier.id.str);
                }
                return "_anon";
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
                return gcc_str(DECL_ASSEMBLER_NAME(node)->identifier.id.str);
            // MLFS patch: &param (e.g. C++ implicit `this` for member calls)
            case PARM_DECL:
            case VAR_DECL:
                return get_identifier_value(node);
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
            // MLFS patch: function parameters and locals as variables
            case PARM_DECL:
            case VAR_DECL:
                // MLFS P2-2: file-scope/static variables have no storage emitted
                // by the backend (only `external global i8` symbols for address
                // references).  A read-by-value would become an undefined SSA
                // register or a bogus global value, so refuse loudly.
                if(TREE_CODE(node) == VAR_DECL && (TREE_STATIC(node) || DECL_EXTERNAL(node))) {
                    VERIFY(false,
                           "global/static variable read by value not supported (no storage/initializer emitted)",
                           get_identifier_value(node));
                }
                return std::make_unique<bimple::variable>(
                    get_identifier_value(node),
                    generate_type(TREE_TYPE(node))
                );
            case INTEGER_CST:
                {
                    // MLFS: TREE_INT_CST_LOW is a 64-bit unsigned HOST_WIDE_INT
                    // holding the full bit pattern. Storing it in a 32-bit int
                    // truncated large constants silently (e.g. 2^32 -> 0).
                    // Refuse constants wider than 64 bits loudly.
                    auto low = TREE_INT_CST_LOW(node);
                    for(unsigned i = 1; i < TREE_INT_CST_NUNITS(node); ++i) {
                        auto unit = TREE_INT_CST_ELT(node, i);
                        VERIFY(unit == 0 || unit == ~static_cast<unsigned HOST_WIDE_INT>(0),
                               "integer constant wider than 64 bits not supported");
                    }
                    return std::make_unique<bimple::integer_constant>(
                        static_cast<std::int64_t>(low),
                        generate_type(TREE_TYPE(node))
                    );
                }
            case REAL_CST:
                return std::make_unique<bimple::real_constant>(
                    stringify_real_cst(node),
                    generate_type(TREE_TYPE(node))
                );
            case MEM_REF:
                return std::make_unique<bimple::mem_ref>(
                    generate_atom(TREE_OPERAND(node, 0)),
                    generate_atom(TREE_OPERAND(node, 1)),
                    generate_type(TREE_TYPE(node))
                );
            // MLFS patch: virtual dispatch - use the resolved call expression.
            case OBJ_TYPE_REF:
                return generate_atom(OBJ_TYPE_REF_EXPR(node));
            case ADDR_EXPR:
                // seems to be used for referencing storage or global items, e.g. function names
                {
                    tree op = TREE_OPERAND(node, 0);
                    // MLFS patch: &PARAM_DECL -> variable atom (LLVM %name), not global @name.
                    // This fixes member calls like S::f(&s) where s is a parameter.
                    // MLFS patch: address of a file-scope global (e.g. vtable _ZTV1B)
                    // is a real symbol, not an SSA variable.
                    if(TREE_CODE(op) == VAR_DECL
                       && (TREE_STATIC(op) || DECL_EXTERNAL(op))
                       && !(DECL_CONTEXT(op) && TREE_CODE(DECL_CONTEXT(op)) == FUNCTION_DECL)) {
                        // MLFS P2-2: a scalar/string initializer on a global
                        // would be silently dropped (only `external global`
                        // declarations are emitted).  CONSTRUCTOR inits (e.g.
                        // vtables provided by the link) are allowed.
                        tree init = DECL_INITIAL(op);
                        VERIFY(init == NULL_TREE || TREE_CODE(init) == CONSTRUCTOR,
                               "global variable with initializer not supported (initializer would be silently ignored)",
                               get_referenced_value(op));
                        return std::make_unique<bimple::addr_expr>(
                            get_referenced_value(op),
                            generate_type(TREE_TYPE(node)),
                            true
                        );
                    }
                    if(TREE_CODE(op) == PARM_DECL || TREE_CODE(op) == VAR_DECL) {
                        // MLFS patch: address of a struct-typed local/param is an
                        // alloca+store materialization, not a plain SSA register.
                        if(TREE_CODE(TREE_TYPE(op)) == RECORD_TYPE) {
                            return std::make_unique<bimple::local_addr>(
                                get_identifier_value(op),
                                generate_type(TREE_TYPE(node))
                            );
                        }
                        return std::make_unique<bimple::variable>(
                            get_identifier_value(op),
                            generate_type(TREE_TYPE(node))
                        );
                    }
                    // MLFS patch: &FUNCTION_DECL -> pointer-to-function type, not raw TREE_TYPE
                    if(TREE_CODE(op) == FUNCTION_DECL) {
                        return std::make_unique<bimple::addr_expr>(
                            get_referenced_value(op),
                            std::make_unique<bimple::pointer>(
                                generate_type(TREE_TYPE(op)),
                                type_size(TREE_TYPE(node))
                            )
                        );
                    }
                    return std::make_unique<bimple::addr_expr>(
                        get_referenced_value(op),
                        generate_type(TREE_TYPE(node))
                    );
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

    // MLFS patch: find a field's index in a RECORD_TYPE's FIELD_DECL chain
    std::size_t field_index(tree record_type, tree field) {
        std::size_t idx = 0;
        for(tree f = TYPE_FIELDS(record_type); f != NULL_TREE; f = DECL_CHAIN(f)) {
            if(f == field) return idx;
            if(TREE_CODE(f) == FIELD_DECL) ++idx;
        }
        return 0;
    }

    // MLFS: flattened field index (nested records are flattened in generate_type)
    std::size_t flat_field_count(tree record) {
        std::size_t n = 0;
        for(tree f = TYPE_FIELDS(record); f != NULL_TREE; f = DECL_CHAIN(f)) {
            if(TREE_CODE(f) != FIELD_DECL) continue;
            tree ft = TREE_TYPE(f);
            n += (TREE_CODE(ft) == RECORD_TYPE) ? flat_field_count(ft) : 1;
        }
        return n;
    }
    int find_field_flat(tree record, tree fld, std::size_t base) {
        std::size_t idx = 0;
        for(tree f = TYPE_FIELDS(record); f != NULL_TREE; f = DECL_CHAIN(f)) {
            if(TREE_CODE(f) != FIELD_DECL) continue;
            tree ft = TREE_TYPE(f);
            if(f == fld) return int(base + idx);
            if(TREE_CODE(ft) == RECORD_TYPE) {
                int r = find_field_flat(ft, fld, base + idx);
                if(r >= 0) return r;
                idx += flat_field_count(ft);
            } else {
                idx += 1;
            }
        }
        return -1;
    }
    std::size_t flat_field_index(tree record, tree fld) {
        int r = find_field_flat(record, fld, 0);
        return r < 0 ? 0 : std::size_t(r);
    }

    std::unique_ptr<bimple::unary_assignment> generate_unary_assignment(gassign* statement) {
        tree_code code = gimple_assign_rhs_code(statement);
        tree lhs = gimple_assign_lhs(statement);
        tree rhs = gimple_assign_rhs1(statement);
        // MLFS patch: s.x = v  (struct field store, value semantics)
        if(TREE_CODE(lhs) == COMPONENT_REF) {
            tree field = TREE_OPERAND(lhs, 1);
            tree root = TREE_OPERAND(lhs, 0);
            while(TREE_CODE(root) == COMPONENT_REF) root = TREE_OPERAND(root, 0);
            std::size_t cfidx = flat_field_index(TREE_TYPE(root), field);
            return std::make_unique<bimple::unary_assignment>(
                generate_atom(root),
                generate_atom(rhs),
                bimple::operators::field_set,
                cfidx
            );
        }
        bimple::operators op;
        std::size_t fidx = 0;
        switch(code) {
            // MLFS patch: struct field access (s.x) -> extractvalue
            case COMPONENT_REF:
                {
                    op = bimple::operators::field_ref;
                    tree root = TREE_OPERAND(rhs, 0);
                    while(TREE_CODE(root) == COMPONENT_REF) root = TREE_OPERAND(root, 0);
                    fidx = flat_field_index(TREE_TYPE(root), TREE_OPERAND(rhs, 1));
                    // store root back via a marker: handled below
                    rhs = root;
                }
                break;
            case INTEGER_CST:
            case REAL_CST:
            case NOP_EXPR:
            case SSA_NAME:
            // MLFS: GCC emits `D.xxxx = s` (VAR_DECL rhs) for struct SSA copies,
            // e.g. the copy into the return slot. Treat as a plain SSA copy.
            case VAR_DECL:
            case FLOAT_EXPR: // used for int -> real
            case FIX_TRUNC_EXPR: // used for real -> int
                op = bimple::operators::assign;
                break;
            case MEM_REF:
                op = bimple::operators::mem_ref;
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
        // For COMPONENT_REF the meaningful operand is the base object, not the FIELD_DECL node.
        tree atom_rhs = (code == COMPONENT_REF) ? rhs : rhs;
        return std::make_unique<bimple::unary_assignment>(
            generate_atom(lhs),
            generate_atom(atom_rhs),
            op,
            fidx
        );
    }

    std::unique_ptr<bimple::assignment> generate_assignment(gassign* statement) {
        tree_code code = gimple_assign_rhs_code(statement);
        // MLFS patch: skip only GCC artificial CONSTRUCTOR clobbers; refuse
        // any real CONSTRUCTOR initializer loudly instead of silently dropping
        // its values (P1-1).
        if(code == CONSTRUCTOR) {
            tree ctor = gimple_assign_rhs1(statement);
            VERIFY(TREE_CLOBBER_P(ctor),
                   "non-clobber CONSTRUCTOR initializer not supported (would be silently dropped)");
            return nullptr;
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
        std::vector<std::unique_ptr<bimple::atom>> args;
        for(int i = 0; i < gimple_call_num_args(statement); i++){
            tree arg = gimple_call_arg(statement, i);
            args.push_back(generate_atom(arg));
        }
        // MLFS patch: record callee's expected parameter types
        std::vector<std::unique_ptr<bimple::type>> expected_args;
        tree fntype = gimple_call_fntype(statement);
        // MLFS P1-6: GCC terminates TYPE_ARG_TYPES with void_list_node for
        // prototyped (non-variadic) functions, but with NULL_TREE for `...`.
        bool is_variadic = false;
        if(fntype && (TREE_CODE(fntype) == FUNCTION_TYPE || TREE_CODE(fntype) == METHOD_TYPE)) {
            for(tree t = TYPE_ARG_TYPES(fntype); t != NULL_TREE && t != void_list_node; t = TREE_CHAIN(t)) {
                if(TREE_CHAIN(t) == NULL_TREE) is_variadic = true;
                expected_args.push_back(generate_type(TREE_VALUE(t)));
            }
        }
        // Refuse mismatched arg/param counts loudly: relying on
        // `i < expected_args.size()` for struct-to-pointer coercion could
        // otherwise silently misalign arguments.  Extra args are permitted
        // only for variadic calls.
        VERIFY(is_variadic || args.size() == expected_args.size(),
               "call arg count does not match callee parameter count (possible varargs/member-call misalignment)",
               args.size(), expected_args.size());
        return std::make_unique<bimple::call>(
            generate_atom(fun),
            generate_atom(lhs),
            std::move(args),
            std::move(expected_args)
        );
    }

    std::unique_ptr<bimple::function_return> generate_return(greturn* statement) {
        tree value = gimple_return_retval(statement);
        if(value == NULL_TREE) {
            return std::make_unique<bimple::function_return>();
        } else {
            return std::make_unique<bimple::function_return>(
                bimple::variable {get_identifier_value(value), generate_type(TREE_TYPE(value))}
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
        std::cout<<bb->index<<std::endl;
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
                bimple_phi.values.push_back({src->index, bimple::variable{get_identifier_value(def), generate_type(TREE_TYPE(def))}});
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
            edge e = VERIFY(EDGE_SUCC(bb, 0), "conditional block has no successor edge");
            edge e2 = VERIFY(EDGE_SUCC(bb, 1), "conditional block has no second successor edge");
            VERIFY(e->dest && e2->dest, "conditional edge has no destination");
            if(e->flags & EDGE_TRUE_VALUE) {
                VERIFY(e2->flags & EDGE_FALSE_VALUE, "expected false edge as second successor of conditional");
                bbb.successors = {e->dest->index, e2->dest->index};
            } else if(e->flags & EDGE_FALSE_VALUE) {
                VERIFY(e2->flags & EDGE_TRUE_VALUE, "expected true edge as second successor of conditional");
                bbb.successors = {e2->dest->index, e->dest->index};
            } else {
                VERIFY(false, "unexpected first edge flags on conditional block", e->flags);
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
        function.identifier = gcc_str(DECL_ASSEMBLER_NAME(fun->decl)->identifier.id.str);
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
        // MLFS patch: initialize struct-typed local variables (value semantics)
        {
            vec<tree, va_gc> *decls = fun->local_decls;
            if(decls) {
                for(unsigned i = 0; i < vec_safe_length(decls); ++i) {
                    tree var = (*decls)[i];
                    if(TREE_CODE(var) == VAR_DECL && TREE_CODE(TREE_TYPE(var)) == RECORD_TYPE
                       && DECL_NAME(var) != NULL_TREE) {
                        std::string vname(gcc_str(DECL_NAME(var)->identifier.id.str));
                        entry_bb.statements.push_back(
                            std::make_unique<bimple::unary_assignment>(
                                std::make_unique<bimple::variable>(std::string(vname), generate_type(TREE_TYPE(var))),
                                std::make_unique<bimple::variable>(std::move(vname), generate_type(TREE_TYPE(var))),
                                bimple::operators::zero_init
                            )
                        );
                    }
                }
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
