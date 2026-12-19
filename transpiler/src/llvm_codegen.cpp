#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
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

#include "bimple.h"
#include "utils.h"
#include "llvm_codegen.h"

using namespace std::string_literals;

class llvm_codegen::impl {
    // bimple name -> llvm ir name
    std::unordered_map<std::string, std::string> name_map;
    // temporaries used for conditional results
    std::unordered_map<const bimple::cond*, std::string> cond_temps;
    std::vector<std::string> new_global_decls;
    unsigned llvmir_id = 0;
public:
    std::string generate_type(const std::unique_ptr<bimple::type>& type) {
        // std::cout<<*type<<std::endl;
        if(auto* ptr = bimple::downcast<bimple::integer>(type)) {
            return fmt::format("i{}", ptr->bits);
        } else if(auto* ptr = bimple::downcast<bimple::real>(type)) {
            // TODO bfloat, ppc_fp128
            switch(ptr->bits) {
                case 16: return "half";
                case 32: return "float";
                case 64: return "double";
                case 80: return "x86_fp80";
                case 128: return "fp128";
                default:
                    VERIFY(false, ptr->bits);
                    __builtin_unreachable();
            }
        } else if(auto* ptr = bimple::downcast<bimple::void_type>(type)) {
            return "void";
        } else if(auto* ptr = bimple::downcast<bimple::pointer>(type)) {
            return "ptr";
        } else if(auto* ptr = bimple::downcast<bimple::struct_type>(type)) {
            // MLFS patch: LLVM literal struct type
            std::vector<std::string> parts;
            for(auto& f : ptr->fields) parts.push_back(generate_type(f));
            return fmt::format("{{{}}}", fmt::format("{}", fmt::join(parts, ", ")));
        } else {
            VERIFY(false, "Unhandled type", type->tag);
            __builtin_unreachable();
        }
    }

    // MLFS: SysV AMD64 ABI coercion for struct-by-value parameters.
    // clang lowers an all-integer/pointer struct of size >8 and <=16 bytes to
    // 8-byte "chunks": each full 8-byte chunk is an i64, the trailing partial
    // chunk is i<bits> (e.g. 12-byte struct -> i64, i32; 16-byte -> i64, i64).
    // Returns false for structs we refuse (float fields, >16 bytes, nested
    // aggregates) so callers keep the loud VERIFY instead of miscompiling.
    bool struct_coerce_types(const bimple::struct_type* st, std::vector<std::string>& out) {
        if(st->size > 16 || st->size <= 8) return false;
        for(auto& f : st->fields) {
            if(!bimple::downcast<bimple::integer>(f) &&
               !bimple::downcast<bimple::boolean>(f) &&
               !bimple::downcast<bimple::pointer>(f)) {
                return false;
            }
        }
        std::size_t remaining = st->size;
        while(remaining > 0) {
            std::size_t chunk = std::min<std::size_t>(remaining, 8);
            out.push_back(fmt::format("i{}", chunk * 8));
            remaining -= chunk;
        }
        return !out.empty();
    }

    // LLVM literal struct type holding the coerce chunks (e.g. "{i64, i32}").
    // Empty string means the struct is not coerce-able (caller must VERIFY).
    std::string struct_coerce_llvm_type(const bimple::struct_type* st) {
        std::vector<std::string> tys;
        if(!struct_coerce_types(st, tys)) return "";
        return fmt::format("{{{}}}", fmt::join(tys, ", "));
    }

    // MLFS: refuse constant fptosi/fptoui that overflow the destination integer
    // type. LLVM would produce poison which, combined with `noundef`, is UB.
    void verify_real_int_range(const bimple::real_constant* rc, const bimple::integer* it) {
        if(!it) return;
        unsigned bits = it->bits;
        if(bits == 0 || bits >= 64) return; // >32-bit range needs wider parsing
        const std::string& s = rc->value;
        char* end = nullptr;
        double d = std::strtod(s.c_str(), &end);
        if(end == s.c_str() || std::isnan(d)) return; // unparseable: skip
        double lo = it->is_unsigned ? 0.0 : -std::pow(2.0, static_cast<int>(bits - 1));
        double hi = it->is_unsigned ? std::pow(2.0, static_cast<int>(bits)) - 1.0
                                    : std::pow(2.0, static_cast<int>(bits - 1)) - 1.0;
        VERIFY(d >= lo && d <= hi, "fptosi/fptoui constant out of range", d, bits);
    }

    std::string generate_atom(const std::unique_ptr<bimple::atom>& atom) {
        if(auto* ptr = bimple::downcast<bimple::variable>(atom)) {
            return llvm_name(ptr->name);
        } else if(auto* ptr = bimple::downcast<bimple::addr_expr>(atom)) {
            if(ptr->is_data) {
                static std::unordered_set<std::string> emitted_globals;
                if(emitted_globals.insert(ptr->name).second) {
                    new_global_decls.push_back(ptr->name);
                }
            }
            return fmt::format("@{}", ptr->name);
        } else if(auto* ptr = bimple::downcast<bimple::integer_constant>(atom)) {
            return std::to_string(ptr->value);
        } else if(auto* ptr = bimple::downcast<bimple::real_constant>(atom)) {
            return ptr->to_string(); // FIXME
        } else {
            // MLFS: virtual dispatch mem_ref args are intentionally unsupported.
            // Emitting a multi-instruction load here would corrupt call IR syntax.
            VERIFY(false, "Unhandled atom (virtual dispatch not supported)", atom->tag);
            VERIFY(false, "Unhandled atom", atom->tag);
            __builtin_unreachable();
        }
    }

    std::string generate_basic_assign(const bimple::unary_assignment* assignment) {
        ASSERT(assignment->op == bimple::operators::assign);
        // handle stores
        if(auto* l_mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
            auto tmp = new_temp();
            std::vector<std::string> lines;
            std::string offop = offset_operand(l_mem->offset, lines);
            lines.push_back(fmt::format(
                "{} = getelementptr i8, ptr {}, {}",
                tmp, generate_atom(l_mem->base), offop
            ));
            lines.push_back(fmt::format(
                "store {} {}, ptr {}",
                generate_type(assignment->rhs->type),
                generate_atom(assignment->rhs),
                tmp
            ));
            std::string res2;
            for(auto& l : lines) { if(!res2.empty()) res2 += '\n'; res2 += l; }
            return res2;
        }
        auto lhs = generate_atom(assignment->lhs);
        auto rhs = generate_atom(assignment->rhs);
        // handle basic integer copy or conversion
        auto* l_int = bimple::downcast<bimple::integer>(assignment->lhs->type);
        auto* r_int = bimple::downcast<bimple::integer>(assignment->rhs->type);
        if(l_int && r_int) {
            if(l_int->bits == r_int->bits) { // note: sign check not needed as llvm ints don't have signs
                // MLFS P2-3: an SSA copy needs no instruction.  The old
                // `or <ty> x, 0` was redundant and propagated poison to
                // noundef boundaries.  Alias the names instead; GIMPLE SSA
                // guarantees each lhs is assigned exactly once.
                auto* lv = bimple::downcast<bimple::variable>(assignment->lhs);
                auto* rv = bimple::downcast<bimple::variable>(assignment->rhs);
                if(lv && rv) {
                    VERIFY(name_map.contains(rv->name), "SSA copy source not defined");
                    name_map[lv->name] = name_map[rv->name];
                    return ""; // alias only; blank line is ignored by the IR parser
                }
                // Constant rhs: materialize a fresh value with a plain copy.
                return fmt::format(
                    "{} = or {} {}, 0",
                    lhs,
                    generate_type(assignment->rhs->type),
                    rhs
                );
            } else if(l_int->bits < r_int->bits) {
                return fmt::format(
                    "{} = trunc {} {} to {}",
                    lhs,
                    generate_type(assignment->rhs->type),
                    rhs,
                    generate_type(assignment->lhs->type)
                );
            } else if(l_int->bits > r_int->bits) {
                return fmt::format(
                    "{} = {} {} {} to {}",
                    lhs,
                    VERIFY(bimple::downcast<bimple::integer>(assignment->rhs->type))->is_unsigned ? "zext" : "sext",
                    generate_type(assignment->rhs->type),
                    rhs,
                    generate_type(assignment->lhs->type)
                );
            }
            VERIFY(false, "Unhandled bits for int conversion", l_int->bits, r_int->bits);
            __builtin_unreachable();
        }
        // handle basic pointer copy
        auto* l_ptr = bimple::downcast<bimple::pointer>(assignment->lhs->type);
        auto* r_ptr = bimple::downcast<bimple::pointer>(assignment->rhs->type);
        if(l_ptr && r_ptr) {
            return fmt::format(
                "{} = bitcast ptr {} to ptr",
                lhs,
                rhs
            );
        }
        // handle basic integer copy or conversion
        auto* l_real = bimple::downcast<bimple::real>(assignment->lhs->type);
        auto* r_real = bimple::downcast<bimple::real>(assignment->rhs->type);
        if(l_real && r_real) {
            if(l_real->bits == r_real->bits) { // note: sign check not needed as llvm ints don't have signs
                // raw copy
                return fmt::format(
                    "{0} = bitcast {1} {2} to {1}",
                    lhs,
                    generate_type(assignment->rhs->type),
                    rhs
                );
            } else if(l_real->bits < r_real->bits) {
                return fmt::format(
                    "{} = fptrunc {} {} to {}",
                    lhs,
                    generate_type(assignment->rhs->type),
                    rhs,
                    generate_type(assignment->lhs->type)
                );
            } else if(l_real->bits > r_real->bits) {
                return fmt::format(
                    "{} = fpext {} {} to {}",
                    lhs,
                    generate_type(assignment->rhs->type),
                    rhs,
                    generate_type(assignment->lhs->type)
                );
            }
            VERIFY(false, "Unhandled bits for real conversion", l_real->bits, r_real->bits);
            __builtin_unreachable();
        }
        // handle integer -> real
        if(l_real && r_int) {
            return fmt::format(
                "{} = {}itofp {} {} to {}",
                lhs,
                r_int->is_unsigned ? 'u' : 's',
                generate_type(assignment->rhs->type),
                rhs,
                generate_type(assignment->lhs->type)
            );
        }
        // handle real -> integer
        if(l_int && r_real) {
            // MLFS: refuse out-of-range constant conversions loudly; LLVM
            // fptosi/fptoui produce poison on overflow which taints `noundef`.
            if(auto* rc = bimple::downcast<bimple::real_constant>(assignment->rhs)) {
                verify_real_int_range(rc, l_int);
            }
            return fmt::format(
                "{} = fpto{}i {} {} to {}",
                lhs,
                l_int->is_unsigned ? 'u' : 's',
                generate_type(assignment->rhs->type),
                rhs,
                generate_type(assignment->lhs->type)
            );
        }
        // MLFS: struct-by-value SSA copy (`D.xxxx = s` for the return slot).
        // LLVM has no struct-copy instruction; alias the lhs bimple name to the
        // rhs SSA value. Both names were registered by generate_atom above.
        auto* l_st = bimple::downcast<bimple::struct_type>(assignment->lhs->type);
        auto* r_st = bimple::downcast<bimple::struct_type>(assignment->rhs->type);
        if(l_st && r_st) {
            auto* lv = bimple::downcast<bimple::variable>(assignment->lhs);
            auto* rv = bimple::downcast<bimple::variable>(assignment->rhs);
            VERIFY(lv && rv && name_map.contains(rv->name),
                   "struct SSA copy with unsupported operand");
            name_map[lv->name] = name_map[rv->name];
            return ""; // alias only; blank line is ignored by the IR parser
        }
        VERIFY(false, "Unhandled types for basic assign", *assignment->lhs->type, *assignment->rhs->type);
        __builtin_unreachable();
    }

    std::string generate_unary_assignment(const bimple::unary_assignment* assignment) {
        switch(assignment->op) {
            case bimple::operators::assign:
                return generate_basic_assign(assignment);
            // MLFS patch: struct field access -> extractvalue (by value) or
            // gep+load when the base is a pointer deref (this->x / p->x).
            case bimple::operators::field_ref:
                if(auto* mr = bimple::downcast<bimple::mem_ref>(assignment->rhs)) {
                    std::string ptr = new_temp();
                    std::string base_ptr = generate_atom(mr->base);
                    std::vector<std::string> lines;
                    if(!(bimple::downcast<bimple::integer_constant>(mr->offset)
                         && bimple::downcast<bimple::integer_constant>(mr->offset)->value == 0)) {
                        std::string offop = offset_operand(mr->offset, lines);
                        std::string adj = new_temp();
                        lines.push_back(fmt::format(
                            "{} = getelementptr i8, ptr {}, {}",
                            adj, base_ptr, offop
                        ));
                        base_ptr = adj;
                    }
                    lines.push_back(fmt::format(
                        "{} = getelementptr inbounds {}, ptr {}, i32 0, i32 {}",
                        ptr, generate_type(mr->type), base_ptr, assignment->field_index
                    ));
                    lines.push_back(fmt::format(
                        "{} = load {}, ptr {}",
                        generate_atom(assignment->lhs),
                        generate_type(assignment->lhs->type),
                        ptr
                    ));
                    {
                        std::string res;
                        for(auto& l : lines) {
                            if(!res.empty()) res += '\n';
                            res += l;
                        }
                        return res;
                    }
                }
                return fmt::format(
                    "{} = extractvalue {} {}, {}",
                    generate_atom(assignment->lhs),
                    generate_type(assignment->rhs->type),
                    generate_atom(assignment->rhs),
                    assignment->field_index
                );
            // MLFS patch: zero-init local struct SSA value
            case bimple::operators::zero_init:
                {
                    auto* var = VERIFY(bimple::downcast<bimple::variable>(assignment->lhs));
                    auto* st = VERIFY(bimple::downcast<bimple::struct_type>(var->type));
                    std::string res;
                    std::string cur = "zeroinitializer";
                    for(std::size_t i = 0; i < st->fields.size(); ++i) {
                        std::string nm = (i + 1 == st->fields.size()) ? rebind_name(var->name) : new_temp();
                        if(!res.empty()) res += '\n';
                        res += fmt::format("{} = insertvalue {} {}, {} zeroinitializer, {}",
                            nm, generate_type(var->type), cur, generate_type(st->fields[i]), i);
                        cur = nm;
                    }
                    return res;
                }
            // MLFS patch: struct field store from GIMPLE COMPONENT_REF lhs
            case bimple::operators::field_set:
                {
                    if(auto* mr = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                        std::vector<std::string> lines;
                        std::string base_ptr = generate_atom(mr->base);
                        if(!(bimple::downcast<bimple::integer_constant>(mr->offset)
                             && bimple::downcast<bimple::integer_constant>(mr->offset)->value == 0)) {
                            std::string offop = offset_operand(mr->offset, lines);
                            std::string adj = new_temp();
                            lines.push_back(fmt::format("{} = getelementptr i8, ptr {}, {}", adj, base_ptr, offop));
                            base_ptr = adj;
                        }
                        std::string ptr = new_temp();
                        lines.push_back(fmt::format(
                            "{} = getelementptr inbounds {}, ptr {}, i32 0, i32 {}",
                            ptr, generate_type(mr->type), base_ptr, assignment->field_index));
                        lines.push_back(fmt::format(
                            "store {} {}, ptr {}",
                            generate_type(assignment->rhs->type), generate_atom(assignment->rhs), ptr));
                        std::string res;
                        for(auto& l : lines) { if(!res.empty()) res += '\n'; res += l; }
                        return res;
                    }
                    if(auto* var = bimple::downcast<bimple::variable>(assignment->lhs)) {
                        std::string oldv = generate_atom(assignment->lhs);
                        std::string newv = rebind_name(var->name);
                        return fmt::format(
                            "{} = insertvalue {} {}, {} {}, {}",
                            newv, generate_type(var->type), oldv,
                            generate_type(assignment->rhs->type), generate_atom(assignment->rhs),
                            assignment->field_index);
                    }
                    VERIFY(false, "Unhandled field_set lhs", assignment->lhs->tag);
                    __builtin_unreachable();
                }
            case bimple::operators::mem_ref:
                {
                    auto* memref = VERIFY(bimple::downcast<bimple::mem_ref>(assignment->rhs));
                    // return fmt::format(
                    //     "{} = load {}, ptr {}",
                    //     generate_atom(assignment->lhs),
                    //     generate_type(assignment->lhs->type),
                    //     generate_atom(assignment->rhs)
                    // );
                    auto tmp = new_temp();
                    std::vector<std::string> lines;
                    std::string offop = offset_operand(memref->offset, lines);
                    lines.push_back(fmt::format(
                        "{} = getelementptr i8, ptr {}, {}",
                        tmp, generate_atom(memref->base), offop
                    ));
                    lines.push_back(fmt::format(
                        "{} = load {}, ptr {}",
                        generate_atom(assignment->lhs),
                        generate_type(assignment->lhs->type),
                        tmp
                    ));
                    std::string res;
                    for(auto& l : lines) { if(!res.empty()) res += '\n'; res += l; }
                    return res;
                }
            case bimple::operators::bit_not:
                // llvm doesn't have a bitwise not
                ASSERT(bimple::downcast<bimple::integer>(assignment->rhs->type));
                ASSERT(*assignment->lhs->type == *assignment->rhs->type);
                return fmt::format(
                    "{} = xor {} {}, -1",
                    generate_atom(assignment->lhs),
                    generate_type(assignment->rhs->type),
                    generate_atom(assignment->rhs)
                );
            case bimple::operators::neg:
                // llvm doesn't have a negation
                ASSERT(*assignment->lhs->type == *assignment->rhs->type);
                if(bimple::downcast<bimple::integer>(assignment->rhs->type)) {
                    return fmt::format(
                        "{} = sub{} {} 0, {}",
                        generate_atom(assignment->lhs),
                        nsw(assignment->rhs->type),
                        generate_type(assignment->rhs->type),
                        generate_atom(assignment->rhs)
                    );
                } else if(bimple::downcast<bimple::real>(assignment->rhs->type)) {
                    return fmt::format(
                        "{} = fneg {} {}",
                        generate_atom(assignment->lhs),
                        generate_type(assignment->rhs->type),
                        generate_atom(assignment->rhs)
                    );
                } else {
                    ASSERT(false, "Unhandled type for unary negation", assignment->rhs->type->tag);
                }
                ASSERT(bimple::downcast<bimple::integer>(assignment->rhs->type));
            default:
                VERIFY(false, "Unhandled unary operator", assignment->op);
                __builtin_unreachable();
        }
    }

    // MLFS: never emit `nsw`. Signed overflow is UB in C but LLVM `nsw` marks the
    // result poison, which combined with `noundef` can be optimized into wrong
    // code. GCC -O0 wraps; keep wrap semantics for correctness.
    const char* nsw(const std::unique_ptr<bimple::type>& type) {
        VERIFY(bimple::downcast<bimple::integer>(type));
        return "";
    }

    std::string generate_llvm_op(bimple::operators op, const std::unique_ptr<bimple::type>& type) {
        if(auto* int_type = bimple::downcast<bimple::integer>(type)) {
            switch(op) {
                case bimple::operators::mul:
                    return "mul"s + nsw(type);
                case bimple::operators::add:
                    return "add"s + nsw(type);
                case bimple::operators::sub:
                    return "sub"s + nsw(type);
                case bimple::operators::trunc_div:
                    return int_type->is_unsigned ? "udiv" : "sdiv";
                case bimple::operators::trunc_mod:
                    return int_type->is_unsigned ? "urem" : "srem";
                case bimple::operators::bit_and:
                    return "and";
                case bimple::operators::bit_or:
                    return "or";
                case bimple::operators::bit_xor:
                    return "xor";
                case bimple::operators::lshift:
                    return "shl";
                case bimple::operators::rshift:
                    return int_type->is_unsigned ? "lshr" : "ashr";
                default:
                    VERIFY(false, "Unhandled integer arithmetic operator", op);
                    __builtin_unreachable();
            }
        } else if(auto* real = bimple::downcast<bimple::real>(type)) {
            switch(op) {
                case bimple::operators::add:
                    return "fadd";
                case bimple::operators::sub:
                    return "fsub";
                case bimple::operators::mul:
                    return "fmul";
                case bimple::operators::rdiv:
                    return "fdiv";
                default:
                    VERIFY(false, "Unhandled floating point arithmetic operator", op);
                    __builtin_unreachable();
            }
        } else {
            VERIFY(false, "Unhandled type", *type, op);
            __builtin_unreachable();
        }
    }

    std::string generate_arithmetic_assignment(const bimple::binary_assignment* assignment) {
        ASSERT(*assignment->rhs1->type == *assignment->rhs2->type);
        // MLFS: refuse UB-inducing constant operands loudly. LLVM emits poison
        // for out-of-range shifts / div-by-zero / INT_MIN/-1, which then taints
        // the `noundef` function boundary.
        auto* ic = bimple::downcast<bimple::integer_constant>(assignment->rhs2);
        auto* it = bimple::downcast<bimple::integer>(assignment->rhs1->type);
        if(ic && it) {
            std::int64_t v = ic->value;
            switch(assignment->op) {
                case bimple::operators::lshift:
                case bimple::operators::rshift:
                    VERIFY(v >= 0 && v < static_cast<std::int64_t>(it->bits),
                           "shift count out of range", v, it->bits);
                    break;
                case bimple::operators::trunc_div:
                case bimple::operators::trunc_mod:
                    VERIFY(v != 0, "division by zero");
                    if(!it->is_unsigned && v == -1) {
                        auto* lhs_ic = bimple::downcast<bimple::integer_constant>(assignment->rhs1);
                        if(lhs_ic) {
                            std::int64_t minv = (it->bits == 64)
                                ? std::numeric_limits<std::int64_t>::min()
                                : (it->bits == 32 ? std::numeric_limits<std::int32_t>::min() : 0);
                            VERIFY(lhs_ic->value != minv, "signed division overflow (INT_MIN / -1)");
                        }
                    }
                    break;
                default:
                    break;
            }
        }
        // simple arithmetic (add, mul, div, ...)
        auto lhs = generate_atom(assignment->lhs);
        auto rhs1 = generate_atom(assignment->rhs1);
        auto rhs2 = generate_atom(assignment->rhs2);
        return fmt::format(
            "{} = {} {} {}, {}",
            lhs,
            generate_llvm_op(assignment->op, assignment->rhs1->type),
            generate_type(assignment->rhs1->type),
            rhs1,
            rhs2
        );
    }

    std::string generate_boolean_assignment(const bimple::binary_assignment* assignment) {
        ASSERT(*assignment->rhs1->type == *assignment->rhs2->type);
        ASSERT(assignment->rhs1->type->tag == bimple::type_tag::integer || assignment->rhs1->type->tag == bimple::type_tag::real);
        auto lhs_type = ASSERT(bimple::downcast<bimple::integer>(assignment->lhs->type));
        // simple arithmetic (add, mul, div, ...)
        if(lhs_type->bits > 1) {
            auto tmp = new_temp();
            auto lhs = generate_atom(assignment->lhs);
            auto rhs1 = generate_atom(assignment->rhs1);
            auto rhs2 = generate_atom(assignment->rhs2);
            return join(
                {
                    fmt::format(
                        "{} = {} {} {} {}, {}",
                        tmp,
                        assignment->rhs1->type->tag == bimple::type_tag::integer ? "icmp" : "fcmp",
                        generate_llvm_boolean_op(assignment->op, assignment->rhs1->type),
                        generate_type(assignment->rhs2->type),
                        rhs1,
                        rhs2
                    ),
                    fmt::format(
                        "{} = zext i1 {} to {}",
                        lhs,
                        tmp,
                        generate_type(assignment->lhs->type)
                    )
                },
                '\n'
            );
        } else {
            ASSERT(lhs_type->bits == 1);
            auto lhs = generate_atom(assignment->lhs);
            auto rhs1 = generate_atom(assignment->rhs1);
            auto rhs2 = generate_atom(assignment->rhs2);
            return fmt::format(
                "{} = {} {} {} {}, {}",
                lhs,
                assignment->rhs1->type->tag == bimple::type_tag::integer ? "icmp" : "fcmp",
                generate_llvm_boolean_op(assignment->op, assignment->rhs1->type),
                generate_type(assignment->rhs2->type),
                rhs1,
                rhs2
            );
        }
    }

    std::string generate_llvm_pointer_op(bimple::operators op, const std::unique_ptr<bimple::type>& type) {
        //if(auto* int_type = bimple::downcast<bimple::integer>(type)) {
            switch(op) {
                case bimple::operators::pointer_add:
                    return "add";
                default:
                    VERIFY(false, "Unhandled operator", op);
                    __builtin_unreachable();
            }
        //} else {
        //    VERIFY(false, "Unhandled type", *type);
        //    __builtin_unreachable();
        //}
    }

    std::string generate_pointer_arithmetic_assignment(const bimple::binary_assignment* assignment) {
        // MLFS: GIMPLE POINTER_PLUS_EXPR offset is in BYTES. The old code did
        // `udiv offset, sizeof(elem)` then GEP by element which silently lost
        // the remainder (wrong address). Byte-wise GEP is exact.
        VERIFY(assignment->op == bimple::operators::pointer_add);
        auto lhs = generate_atom(assignment->lhs);
        auto rhs1 = generate_atom(assignment->rhs1);
        auto rhs2 = generate_atom(assignment->rhs2);
        return fmt::format(
            "{} = getelementptr i8, ptr {}, {} {}",
            lhs, rhs1, generate_type(assignment->rhs2->type), rhs2
        );
    }

    std::string generate_binary_assignment(const bimple::binary_assignment* assignment) {
        switch(assignment->op) {
            case bimple::operators::mul:
            case bimple::operators::add:
            case bimple::operators::sub:
            case bimple::operators::trunc_div:
            case bimple::operators::trunc_mod:
            case bimple::operators::rdiv:
            case bimple::operators::bit_and:
            case bimple::operators::bit_or:
            case bimple::operators::bit_xor:
            case bimple::operators::lshift:
            case bimple::operators::rshift:
                return generate_arithmetic_assignment(assignment);
            case bimple::operators::pointer_add:
                return generate_pointer_arithmetic_assignment(assignment);
            case bimple::operators::lt:
            case bimple::operators::gt:
            case bimple::operators::lteq:
            case bimple::operators::gteq:
            case bimple::operators::eq:
            case bimple::operators::neq:
                return generate_boolean_assignment(assignment);
            default:
                VERIFY(false, "Unhandled binary operator", assignment->op);
                __builtin_unreachable();
        }
    }

    std::string generate_llvm_boolean_op(bimple::operators op, const std::unique_ptr<bimple::type>& type) {
        if(auto* int_type = bimple::downcast<bimple::integer>(type)) {
            switch(op) {
                case bimple::operators::lt:
                    return fmt::format("{}lt", int_type->is_unsigned ? 'u' : 's');
                case bimple::operators::gt:
                    return fmt::format("{}gt", int_type->is_unsigned ? 'u' : 's');
                case bimple::operators::lteq:
                    return fmt::format("{}le", int_type->is_unsigned ? 'u' : 's');
                case bimple::operators::gteq:
                    return fmt::format("{}ge", int_type->is_unsigned ? 'u' : 's');
                case bimple::operators::eq:
                    return "eq";
                case bimple::operators::neq:
                    return "ne";
                default:
                    VERIFY(false, "Unhandled comparison operator", op);
                    __builtin_unreachable();
            }
        } else if(auto* real_type = bimple::downcast<bimple::real>(type)) {
            switch(op) {
                case bimple::operators::lt:
                    return "olt";
                case bimple::operators::gt:
                    return "ogt";
                case bimple::operators::lteq:
                    return "ole";
                case bimple::operators::gteq:
                    return "oge";
                case bimple::operators::eq:
                    return "oeq";
                case bimple::operators::neq:
                    return "une";
                default:
                    VERIFY(false, "Unhandled comparison operator", op);
                    __builtin_unreachable();
            }
        } else {
            VERIFY(false, "Unhandled type", *type);
            __builtin_unreachable();
        }
    }

    std::string generate_cond(const bimple::cond* cond) {
        ASSERT(!cond_temps.contains(cond));
        auto tmp = new_temp();
        cond_temps.insert({cond, tmp});
        auto lhs = generate_atom(cond->lhs);
        auto rhs = generate_atom(cond->rhs);
        ASSERT(*cond->lhs->type == *cond->rhs->type);
        if(cond->lhs->type->tag == bimple::type_tag::integer) {
            return fmt::format(
                "{} = icmp {} {} {}, {}",
                tmp,
                generate_llvm_boolean_op(cond->op, cond->lhs->type),
                generate_type(cond->rhs->type),
                lhs,
                rhs
            );
        } else if(cond->lhs->type->tag == bimple::type_tag::real) {
            return fmt::format(
                "{} = fcmp {} {} {}, {}",
                tmp,
                generate_llvm_boolean_op(cond->op, cond->lhs->type),
                generate_type(cond->rhs->type),
                lhs,
                rhs
            );
        } else {
            VERIFY(false, "Unhandled type for conditional", cond->lhs->type->tag);
            __builtin_unreachable();
        }
    }

    std::string generate_statement(const std::unique_ptr<bimple::statement>& statement) {
        if(auto* ptr = bimple::downcast<bimple::unary_assignment>(statement)) {
            return generate_unary_assignment(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::binary_assignment>(statement)) {
            return generate_binary_assignment(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::cond>(statement)) {
            return generate_cond(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::function_return>(statement)) {
            if(ptr->value) {
                // MLFS: coerce >8-byte struct returns to the clang-style
                // eightbyte aggregate (e.g. {i64, i32} for a 12-byte struct),
                // so the SysV RAX:RDX return convention matches the caller.
                if(auto* st = bimple::downcast<bimple::struct_type>(ptr->value->type)) {
                    if(st->size > 8) {
                        auto coerce_ty = struct_coerce_llvm_type(st);
                        VERIFY(!coerce_ty.empty(),
                               "struct return >8 bytes: unsupported field types for ABI coercion", st->size);
                        auto slot = new_temp();
                        auto cv = new_temp();
                        auto val = llvm_name(ptr->value->name);
                        return join(
                            {
                                fmt::format("{} = alloca {}", slot, generate_type(ptr->value->type)),
                                fmt::format("store {} {}, ptr {}", generate_type(ptr->value->type), val, slot),
                                fmt::format("{} = load {}, ptr {}", cv, coerce_ty, slot),
                                fmt::format("ret {} {}", coerce_ty, cv)
                            },
                            '\n'
                        );
                    }
                }
                return fmt::format(
                    "ret {} {}",
                    generate_type(ptr->value->type),
                    llvm_name(ptr->value->name)
                );
            } else {
                return "ret void";
            }
        } else if(auto* ptr = bimple::downcast<bimple::call>(statement)) {
            // MLFS patch: callee may be pointer(function) or directly function
            // (C++ member functions come through METHOD_TYPE).
            const bimple::type* fn_type = ptr->fn->type.get();
            if(auto* fnptr = bimple::downcast<bimple::pointer>(ptr->fn->type)) {
                fn_type = fnptr->target_type.get();
            }
            auto* fnty = VERIFY(bimple::downcast<bimple::function_type>(fn_type));
            // MLFS patch: member call passes `this` as ptr, but by-value struct args
            // need alloca+store to materialize an address.
            std::vector<std::string> prologue;
            std::vector<std::string> call_args;
            for(std::size_t i = 0; i < ptr->args.size(); ++i) {
                const auto& arg = ptr->args[i];
                // MLFS patch: &local_struct -> alloca + store the SSA struct value
                if(auto* la = bimple::downcast<bimple::local_addr>(arg)) {
                    auto* pty = VERIFY(bimple::downcast<bimple::pointer>(la->type));
                    std::string pointee = generate_type(pty->target_type);
                    auto slot = new_temp();
                    prologue.push_back(fmt::format("{} = alloca {}", slot, pointee));
                    prologue.push_back(fmt::format("store {} {}, ptr {}", pointee, llvm_name(la->name), slot));
                    call_args.push_back(fmt::format("ptr noundef {}", slot));
                    continue;
                }
                std::string arg_ty = generate_type(arg->type);
                std::string arg_val = generate_atom(arg);
                bool expect_ptr = i < ptr->expected_args.size()
                    && !!bimple::downcast<bimple::pointer>(ptr->expected_args[i].get());
                auto* st = bimple::downcast<bimple::struct_type>(arg->type);
                bool is_struct = !!st;
                if(expect_ptr && is_struct) {
                    auto slot = new_temp();
                    prologue.push_back(fmt::format("{} = alloca {}", slot, arg_ty));
                    prologue.push_back(fmt::format("store {} {}, ptr {}", arg_ty, arg_val, slot));
                    call_args.push_back(fmt::format("ptr noundef {}", slot));
                } else if(is_struct && arg->type->size > 8) {
                    // MLFS: SysV ABI coercion at the call site: materialize the
                    // struct SSA value, then reload it as the clang-style i64
                    // chunk(s) the callee expects in registers.
                    std::vector<std::string> coerce_tys;
                    if(!struct_coerce_types(st, coerce_tys)) {
                        VERIFY(false, "call arg struct >8 bytes: unsupported field types for ABI coercion (refuse instead of silent miscompile)", arg->type->size);
                    }
                    auto slot = new_temp();
                    prologue.push_back(fmt::format("{} = alloca {}", slot, arg_ty));
                    prologue.push_back(fmt::format("store {} {}, ptr {}", arg_ty, arg_val, slot));
                    for(std::size_t c = 0; c < coerce_tys.size(); ++c) {
                        auto gp = new_temp();
                        auto cv = new_temp();
                        prologue.push_back(fmt::format("{} = getelementptr i8, ptr {}, i64 {}", gp, slot, c * 8));
                        prologue.push_back(fmt::format("{} = load {}, ptr {}", cv, coerce_tys[c], gp));
                        call_args.push_back(fmt::format("{} noundef {}", coerce_tys[c], cv));
                    }
                } else {
                    call_args.push_back(fmt::format("{} noundef {}", arg_ty, arg_val));
                }
            }
            // MLFS: coerce a >8-byte struct return from the clang-style
            // eightbyte aggregate back into the struct SSA value the rest of
            // the function expects (extractvalue / field_set).
            auto* ret_st = bimple::downcast<bimple::struct_type>(fnty->return_type);
            bool coerce_ret = ret_st && fnty->return_type->size > 8;
            std::string coerce_ret_ty;
            if(coerce_ret) {
                coerce_ret_ty = struct_coerce_llvm_type(ret_st);
                VERIFY(!coerce_ret_ty.empty(),
                       "struct return >8 bytes: unsupported field types for ABI coercion", ret_st->size);
            }
            std::string call_result = coerce_ret ? new_temp() : generate_atom(ptr->lhs);
            std::string call_line = fmt::format(
                "{} = call noundef {} {}({})",
                call_result,
                coerce_ret ? coerce_ret_ty : generate_type(fnty->return_type),
                generate_atom(ptr->fn),
                fmt::format("{}", fmt::join(call_args, ", "))
            );
            prologue.push_back(call_line);
            if(coerce_ret) {
                auto* lv = VERIFY(bimple::downcast<bimple::variable>(ptr->lhs));
                auto slot = new_temp();
                prologue.push_back(fmt::format("{} = alloca {}", slot, generate_type(fnty->return_type)));
                prologue.push_back(fmt::format("store {} {}, ptr {}", coerce_ret_ty, call_result, slot));
                auto structval = rebind_name(lv->name);
                prologue.push_back(fmt::format("{} = load {}, ptr {}", structval, generate_type(fnty->return_type), slot));
            }
            {
                std::string result;
                for(std::size_t i = 0; i < prologue.size(); ++i) {
                    if(i) result += '\n';
                    result += prologue[i];
                }
                return result;
            }
        } else {
            VERIFY(false, "Unhandled statement", statement->tag);
            __builtin_unreachable();
        }
    }

    std::string generate_phi(const bimple::phi& phi) {
        return fmt::format(
            "{} = phi {} {}",
            llvm_name(phi.result.name),
            generate_type(phi.result.type),
            format_list(
                phi.values,
                [this, &phi] (const std::pair<int, bimple::variable>& pair) {
                    const auto& [src, var] = pair;
                    VERIFY(*phi.result.type == *var.type, "phi operand type mismatch");
                    return fmt::format(
                        "[ {}, %{} ]",
                        llvm_name(var.name),
                        llvm_bb(src)
                    );
                }
            )
        );
    }

    std::string generate_terminator(const bimple::basic_block& bb) {
        if(bb.successors.size() == 1) {
            // MLFS P2-4: a fallthrough block must not end with a conditional.
            VERIFY(bb.statements.empty() || bb.statements.back()->tag != bimple::statement_tag::cond,
                   "conditional block has only one successor (broken edge mapping)");
            return fmt::format("br label %{}", llvm_bb(bb.successors[0]));
        } else if(bb.successors.size() == 2) {
            // MLFS P2-4: a two-successor block must end with a conditional
            // whose temp was generated in generate_cond.
            VERIFY(!bb.statements.empty(), "two-successor block has no statements");
            auto* cond = VERIFY(bimple::downcast<bimple::cond>(bb.statements.back()),
                                "two-successor block must end with a conditional");
            auto it = cond_temps.find(cond);
            VERIFY(it != cond_temps.end(), "conditional temp not generated");
            return fmt::format(
                "br i1 {}, label %{}, label %{}",
                it->second,
                llvm_bb(bb.successors[0]),
                llvm_bb(bb.successors[1])
            );
        } else {
            VERIFY(false, "unexpected successor count", bb.index, bb.successors.size());
            __builtin_unreachable();
        }
    }

    // std::vector<int> topological_sort(const std::vector<bimple::basic_block>& bbs) {
    //     std::vector<int> order;
    //     std::vector<bool> visited(bbs.size(), false);
    //     // dfs
    //     for(const auto& bb : bbs) {
    //         ASSERT(bb.index == &bb - &bbs.front());
    //         if(!visited[bb.index]) {
    //             std::stack<int> stack;
    //             stack.push(bb.index);
    //             while(!stack.empty()) {
    //                 auto node = stack.top();
    //                 // fmt::print("node {} : {}\n", order);
    //                 stack.pop();
    //                 if(!visited[node]) {
    //                     order.push_back(node);
    //                     visited[node] = true;
    //                     for(const auto& tgt : bbs[node].successors) {
    //                         stack.push(tgt);
    //                     }
    //                 }
    //             }
    //         }
    //     }
    //     // std::reverse(order.begin(), order.end());
    //     // fmt::print("->->->->->->->-> {}\n", order);
    //     return order;
    // }

    std::string generate(const bimple::function& fn) {
        new_global_decls.clear();
        std::string code;
        std::string ret_ty = generate_type(fn.return_type);
        if(auto* st = bimple::downcast<bimple::struct_type>(fn.return_type)) {
            if(st->size > 8) {
                auto coerce_ty = struct_coerce_llvm_type(st);
                VERIFY(!coerce_ty.empty(),
                       "struct return >8 bytes: unsupported field types for ABI coercion", st->size);
                ret_ty = coerce_ty;
            }
        }
        code += fmt::format("define noundef {} @{}(", ret_ty, fn.identifier);
        // generate function arguments
        std::vector<std::string> param_decls;
        std::vector<std::string> prologue;
        for(const auto& arg : fn.args) {
            const auto& [name, type] = arg;
            if(auto* st = bimple::downcast<bimple::struct_type>(type)) {
                if(type->size > 8) {
                    // MLFS: SysV ABI coercion at the definition: take the struct
                    // as clang-style i64 chunk(s) in registers, then re-materialize
                    // the struct SSA value (alloca + store chunks + load struct) so
                    // the existing extractvalue paths need no changes.
                    std::vector<std::string> coerce_tys;
                    if(!struct_coerce_types(st, coerce_tys)) {
                        VERIFY(false, "struct by-value param >8 bytes: unsupported field types for ABI coercion (refuse instead of silent miscompile)", type->size);
                    }
                    std::vector<std::string> coerce_names;
                    for(auto& ty : coerce_tys) {
                        auto cn = new_temp();
                        coerce_names.push_back(cn);
                        param_decls.push_back(fmt::format("{} noundef {}", ty, cn));
                    }
                    auto slot = new_temp();
                    prologue.push_back(fmt::format("{} = alloca {}", slot, generate_type(type)));
                    for(std::size_t c = 0; c < coerce_tys.size(); ++c) {
                        auto gp = new_temp();
                        prologue.push_back(fmt::format("{} = getelementptr i8, ptr {}, i64 {}", gp, slot, c * 8));
                        prologue.push_back(fmt::format("store {} {}, ptr {}", coerce_tys[c], coerce_names[c], gp));
                    }
                    auto structval = rebind_name(name);
                    prologue.push_back(fmt::format("{} = load {}, ptr {}", structval, generate_type(type), slot));
                    continue;
                }
            }
            param_decls.push_back(fmt::format("{} noundef {}", generate_type(type), llvm_name(name)));
        }
        code += fmt::format("{}", fmt::join(param_decls, ", "));
        code += fmt::format(") {{\n");
        if(!prologue.empty()) {
            // Coercion prologue lives in an implicit entry block; terminate it
            // before the first explicit basic-block label.
            int entry = 0;
            for(const auto& bb : fn.basic_blocks) {
                if(bb.index != 1) { entry = bb.index; break; }
            }
            for(auto& l : prologue) code += indent(l, 4, ' ') + "\n";
            code += indent(fmt::format("br label %{}", llvm_bb(entry)), 4, ' ') + "\n";
        }
        // function body
        // for(const auto& index : topological_sort(fn.basic_blocks)) {
        // for(const auto& index : fn.topological) {
        for(const auto& bb : fn.basic_blocks) {
            if(bb.index == 1) continue; // TODO
            code += fmt::format("{}:\n", llvm_bb(bb.index));
            for(const auto& phi : bb.phis) {
                code += indent(generate_phi(phi), 4, ' ') + "\n";
            }
            for(const auto& statement : bb.statements) {
                code += indent(generate_statement(statement), 4, ' ') + "\n";
            }
            // Handle terminator
            if(bb.successors[0] == 1) continue; // TODO: Hacky
            code += indent(generate_terminator(bb), 4, ' ') + "\n";
        }
        code += fmt::format("}}\n");
        if(!new_global_decls.empty()) {
            std::string decls;
            for(auto& n : new_global_decls) {
                decls += fmt::format("@{} = external global i8\n", n);
            }
            code = decls + code;
        }
        return code;
    }
private:
    // Note: Including %
    std::string llvm_name(const std::string& bimple_name) {
        if(name_map.contains(bimple_name)) {
            return fmt::format("%z{}", name_map.at(bimple_name));
        } else {
            return fmt::format("%z{}", name_map.insert({bimple_name, std::to_string(llvmir_id++)}).first->second);
        }
    }

    // Note: No %
    std::string llvm_bb(int bb_index) {
        return fmt::format("bb{}", bb_index);
    }

    std::string rebind_name(const std::string& bimple_name) {
        auto id = std::to_string(llvmir_id++);
        name_map.insert_or_assign(bimple_name, id);
        return fmt::format("%z{}", id);
    }

    // MLFS: mem_ref offsets can be pointer-typed zero constants; GEP needs int.
    std::string offset_operand(const std::unique_ptr<bimple::atom>& off, std::vector<std::string>& lines) {
        if(auto* ic = bimple::downcast<bimple::integer_constant>(off)) {
            // MLFS: pointer-typed null constant must not be printed as `ptr 0`
            return fmt::format("i64 {}", ic->value);
        }
        std::string v = generate_atom(off);
        if(bimple::downcast<bimple::pointer>(off->type)) {
            auto t = new_temp();
            lines.push_back(fmt::format("{} = ptrtoint ptr {} to i64", t, v));
            return fmt::format("i64 {}", t);
        }
        // MLFS P1-7: GEP indices are i64.  A narrower SSA offset would be
        // implicitly sign-extended by LLVM, which does not match GIMPLE's
        // unsigned byte offsets.  Extend explicitly with the correct sign.
        auto* oi = VERIFY(bimple::downcast<bimple::integer>(off->type),
                          "non-integer mem_ref offset not supported", off->type->tag);
        if(oi->bits == 64) return fmt::format("i64 {}", v);
        auto ext = new_temp();
        lines.push_back(fmt::format("{} = {} {} {} to i64",
            ext, oi->is_unsigned ? "zext" : "sext", generate_type(off->type), v));
        return fmt::format("i64 {}", ext);
    }

    std::string new_temp() {
        return fmt::format("%t{}", llvmir_id++);
    }
};

llvm_codegen::llvm_codegen() : pimpl(std::make_unique<impl>()) {}
llvm_codegen::~llvm_codegen() = default;

std::string llvm_codegen::generate(const bimple::function& fn) {
    return pimpl->generate(fn);
}
