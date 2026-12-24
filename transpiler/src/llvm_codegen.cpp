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

#include "bimple.h"
#include "utils.h"
#include "llvm_codegen.h"
#include "wyrm_globals.h"

using namespace std::string_literals;

class llvm_codegen::impl {
    std::vector<std::string> globals;
    std::vector<std::string> allocas;
    std::unordered_map<std::string, std::string> local_addrs;
    // 2026-12-25：generate_atom 需要插入指令時（例如 pointer_offset 的 GEP），
    // 先暫存在這裡，由 generate_statement 統一補在述句前面。
    std::vector<std::string> pending;
    // bimple name -> llvm ir name
    std::unordered_map<std::string, std::string> name_map;
    // temporaries used for conditional results
    std::unordered_map<const bimple::cond*, std::string> cond_temps;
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
        } else {
            VERIFY(false, "Unhandled type", type->tag);
            __builtin_unreachable();
        }
    }

    // 2026-12-25：LLVM IR 不接受把整數常數直接當成指標運算元（例如 ptr 0），
    // 必須是 null 或 inttoptr。只在「此處型別就是指標」的情境呼叫。
    std::string generate_pointer_atom(const std::unique_ptr<bimple::atom>& atom) {
        if(auto* ic = bimple::downcast<bimple::integer_constant>(atom)) {
            if(ic->value == 0) return "null";
            return fmt::format("inttoptr (i64 {} to ptr)", ic->value);
        }
        return generate_atom(atom);
    }

    bool is_pointer_type(const std::unique_ptr<bimple::type>& type) {
        return type && bimple::downcast<bimple::pointer>(type) != nullptr;
    }

    std::string generate_atom(const std::unique_ptr<bimple::atom>& atom) {
        if(auto* ptr = bimple::downcast<bimple::variable>(atom)) {
            return llvm_name(ptr->name);
        } else if(auto* ptr = bimple::downcast<bimple::addr_expr>(atom)) {
            // 字串常數 global 宣告：只在第一次使用時輸出定義。
            if(ptr->name.rfind(".str.", 0) == 0 &&
               !wyrm_globals::emitted_string_constants.contains(ptr->name)) {
                for(const auto& sc : wyrm_globals::string_constants) {
                    if(sc.name == ptr->name) {
                        globals.push_back(fmt::format(
                            "@{} = private unnamed_addr constant [{} x i8] c\"{}\"",
                            sc.name, sc.bytes.size(), wyrm_globals::llvm_c_string(sc.bytes)
                        ));
                        wyrm_globals::emitted_string_constants.insert(sc.name);
                        break;
                    }
                }
            }
            // 2026-12-25：全域／靜態變數宣告（external global 或 global + 初始值）。
            // 函式符號沒有 is_variable，不會誤宣告成資料。
            if(ptr->is_variable && !wyrm_globals::global_vars.contains(ptr->name)) {
                std::string t = generate_type(ptr->type);
                if(auto* pt = bimple::downcast<bimple::pointer>(ptr->type)) {
                    t = generate_type(pt->target_type);
                }
                if(ptr->is_array_storage) {
                    t = fmt::format("[{} x i8]", ptr->storage_size ? ptr->storage_size : 1);
                }
                std::string decl;
                if(ptr->is_definition) {
                    std::string init = ptr->has_initializer
                        ? std::to_string(ptr->initializer)
                        : std::string("zeroinitializer");
                    decl = fmt::format("@{} = global {} {}", ptr->name, t, init);
                } else {
                    decl = fmt::format("@{} = external global {}", ptr->name, t);
                }
                wyrm_globals::global_vars.emplace(ptr->name, decl);
            }
            return fmt::format("@{}", ptr->name);
        } else if(auto* ptr = bimple::downcast<bimple::local_addr>(atom)) {
            // 2026-12-25：自動儲存期區域變數，在函式入口 alloca 一次。
            // 用位元組大小配置，才能容納區域陣列／結構（ptr->type->size 為位元組數）。
            auto it = local_addrs.find(ptr->name);
            if(it != local_addrs.end()) return it->second;
            auto tmp = new_temp();
            std::size_t sz = ptr->storage_size;
            if(sz == 0) sz = 1;
            allocas.push_back(fmt::format("{} = alloca i8, i64 {}, align 16", tmp, sz));
            local_addrs.emplace(ptr->name, tmp);
            return tmp;
        } else if(auto* ptr = bimple::downcast<bimple::pointer_offset>(atom)) {
            // 2026-12-25：pointer_offset → 位元組 GEP（scale 為元素大小）。
            std::string base = generate_atom(ptr->base);
            std::string off = generate_atom(ptr->offset);
            if(ptr->scale != 1) {
                auto mt = new_temp();
                pending.push_back(fmt::format(
                    "{} = mul i64 {}, {}", mt, off, ptr->scale
                ));
                off = mt;
            }
            auto tmp = new_temp();
            pending.push_back(fmt::format(
                "{} = getelementptr inbounds i8, ptr {}, i64 {}", tmp, base, off
            ));
            return tmp;
        } else if(auto* ptr = bimple::downcast<bimple::integer_constant>(atom)) {
            uint64_t v = ptr->value;
            if(auto* it = bimple::downcast<bimple::integer>(ptr->type)) {
                if(it->bits < 64) {
                    v &= ((uint64_t(1) << it->bits) - 1);
                }
            }
            return std::to_string(v);
        } else if(auto* ptr = bimple::downcast<bimple::real_constant>(atom)) {
            return ptr->to_string(); // FIXME
        } else {
            VERIFY(false, "Unhandled atom", atom->tag);
            __builtin_unreachable();
        }
    }

    // 2026-12-25：建立 mem_ref 的位址，處理 TARGET_MEM_REF 的 index*step。
    std::string generate_memref_addr(const bimple::mem_ref* m) {
        std::vector<std::string> lines;
        std::string off = generate_atom(m->offset);
        auto add_index = [&](const std::unique_ptr<bimple::atom>& idx,
                              const std::unique_ptr<bimple::atom>& step) {
            if(!idx) return;
            std::string s = generate_atom(idx);
            if(step) {
                auto t = new_temp();
                lines.push_back(fmt::format("{} = mul i64 {}, {}", t, s, generate_atom(step)));
                s = t;
            }
            auto t2 = new_temp();
            lines.push_back(fmt::format("{} = add i64 {}, {}", t2, off, s));
            off = t2;
        };
        add_index(m->index, m->step);
        add_index(m->index2, m->step2);
        auto addr = new_temp();
        lines.push_back(fmt::format(
            "{} = getelementptr inbounds i8, ptr {}, i64 {}",
            addr, generate_atom(m->base), off
        ));
        std::string code;
        for(const auto& line : lines) {
            if(!code.empty()) code += "\n";
            code += line;
        }
        return code;
    }

    std::string generate_basic_assign(const bimple::unary_assignment* assignment) {
        ASSERT(assignment->op == bimple::operators::assign);
        // handle stores
        if(auto* l_mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
            auto addr_code = generate_memref_addr(l_mem);
            // 最後一行設定的 temp 就是位址
            auto pos = addr_code.rfind(" = getelementptr inbounds i8, ptr ");
            auto addr_start = addr_code.rfind('%', pos) ;
            auto addr = addr_code.substr(addr_start, addr_code.find(' ', addr_start) - addr_start);
            std::string store_val = is_pointer_type(assignment->rhs->type)
                ? generate_pointer_atom(assignment->rhs)
                : generate_atom(assignment->rhs);
            return addr_code + "\n" + fmt::format(
                "store {} {}, ptr {}",
                generate_type(assignment->rhs->type),
                store_val,
                addr
            );
        }
        auto lhs = generate_atom(assignment->lhs);
        auto rhs = generate_atom(assignment->rhs);
        // handle basic integer copy or conversion
        auto* l_int = bimple::downcast<bimple::integer>(assignment->lhs->type);
        auto* r_int = bimple::downcast<bimple::integer>(assignment->rhs->type);
        if(l_int && r_int) {
            if(l_int->bits == r_int->bits) { // note: sign check not needed as llvm ints don't have signs
                // raw copy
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
                generate_pointer_atom(assignment->rhs)
            );
        }
        // 2026-12-25：GIMPLE 常見的 int <-> pointer 轉換（nop_expr）。
        if(l_ptr && r_int) {
            return fmt::format(
                "{} = inttoptr {} {} to ptr",
                lhs,
                generate_type(assignment->rhs->type),
                rhs
            );
        }
        if(l_int && r_ptr) {
            return fmt::format(
                "{} = ptrtoint ptr {} to {}",
                lhs,
                rhs,
                generate_type(assignment->lhs->type)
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
            return fmt::format(
                "{} = fpto{}i {} {} to {}",
                lhs,
                l_int->is_unsigned ? 'u' : 's',
                generate_type(assignment->rhs->type),
                rhs,
                generate_type(assignment->lhs->type)
            );
        }
        VERIFY(false, "Unhandled types for basic assign", *assignment->lhs->type, *assignment->rhs->type);
        __builtin_unreachable();
    }

    std::string generate_unary_assignment(const bimple::unary_assignment* assignment) {
        switch(assignment->op) {
            case bimple::operators::assign:
                return generate_basic_assign(assignment);
            case bimple::operators::mem_ref:
                {
                    auto* memref = VERIFY(bimple::downcast<bimple::mem_ref>(assignment->rhs));
                    auto addr_code = generate_memref_addr(memref);
                    auto pos = addr_code.rfind(" = getelementptr inbounds i8, ptr ");
                    auto addr_start = addr_code.rfind('%', pos);
                    auto addr = addr_code.substr(addr_start, addr_code.find(' ', addr_start) - addr_start);
                    // 2026-12-25：MEM_REF 的 offset 是以位元組計，不可再除以元素大小。
                    return addr_code + "\n" + fmt::format(
                        "{} = load {}, ptr {}",
                        generate_atom(assignment->lhs),
                        generate_type(assignment->lhs->type),
                        addr
                    );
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

    const char* nsw(const std::unique_ptr<bimple::type>& type) {
        return VERIFY(bimple::downcast<bimple::integer>(type))->is_unsigned ? "" : " nsw";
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
        // 2026-12-25：支援指標比較（例如 `int x = p != 0;`）。
        if(assignment->rhs1->type->tag == bimple::type_tag::pointer) {
            auto tmp = new_temp();
            auto lhs = generate_atom(assignment->lhs);
            auto rhs1 = generate_pointer_atom(assignment->rhs1);
            auto rhs2 = generate_pointer_atom(assignment->rhs2);
            std::string pred;
            switch(assignment->op) {
                case bimple::operators::eq: pred = "eq"; break;
                case bimple::operators::neq: pred = "ne"; break;
                case bimple::operators::lt: pred = "ult"; break;
                case bimple::operators::gt: pred = "ugt"; break;
                case bimple::operators::lteq: pred = "ule"; break;
                case bimple::operators::gteq: pred = "uge"; break;
                default: VERIFY(false, "Unhandled pointer comparison", assignment->op); __builtin_unreachable();
            }
            auto lhs_bits = VERIFY(bimple::downcast<bimple::integer>(assignment->lhs->type))->bits;
            if(lhs_bits > 1) {
                return join(
                    {
                        fmt::format("{} = icmp {} ptr {}, {}", tmp, pred, rhs1, rhs2),
                        fmt::format("{} = zext i1 {} to {}", lhs, tmp, generate_type(assignment->lhs->type))
                    },
                    '\n'
                );
            }
            return fmt::format("{} = icmp {} ptr {}, {}", lhs, pred, rhs1, rhs2);
        }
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
        // 2026-12-25：GIMPLE 的 POINTER_PLUS_EXPR 第二運算元是以位元組計的位移
        // （例如 int* p + 4*i 會給 4 的倍數）。原本除以「目標型別大小」再以該型別做
        // GEP，遇到指向陣列的指標（int (*)[4]）會因 ARRAY_TYPE 被轉成 ptr 而算錯。
        // 直接用 i8 GEP 加原始位元組數，對所有指標型別都正確。
        auto lhs = generate_atom(assignment->lhs);
        auto rhs1 = generate_pointer_atom(assignment->rhs1);
        auto rhs2 = generate_atom(assignment->rhs2);
        VERIFY(assignment->op == bimple::operators::pointer_add);
        return fmt::format(
            "{} = getelementptr inbounds i8, ptr {}, {} {}",
            lhs,
            rhs1,
            generate_type(assignment->rhs2->type),
            rhs2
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

    std::string pointer_operand(const std::unique_ptr<bimple::atom>& atom) {
        return generate_pointer_atom(atom);
    }

    std::string generate_cond(const bimple::cond* cond) {
        ASSERT(!cond_temps.contains(cond));
        auto tmp = new_temp();
        cond_temps.insert({cond, tmp});
        auto lhs = generate_atom(cond->lhs);
        auto rhs = generate_atom(cond->rhs);
        ASSERT(*cond->lhs->type == *cond->rhs->type);
        if(cond->lhs->type->tag == bimple::type_tag::pointer) {
            std::string pred;
            switch(cond->op) {
                case bimple::operators::eq: pred = "eq"; break;
                case bimple::operators::neq: pred = "ne"; break;
                case bimple::operators::lt: pred = "ult"; break;
                case bimple::operators::gt: pred = "ugt"; break;
                case bimple::operators::lteq: pred = "ule"; break;
                case bimple::operators::gteq: pred = "uge"; break;
                default: VERIFY(false, "Unhandled pointer comparison", cond->op); __builtin_unreachable();
            }
            return fmt::format(
                "{} = icmp {} ptr {}, {}",
                tmp,
                pred,
                generate_pointer_atom(cond->lhs),
                pointer_operand(cond->rhs)
            );
        } else if(cond->lhs->type->tag == bimple::type_tag::integer) {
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

    // 2026-12-25：把 generate_atom 暫存的指令補在述句之前。
    std::string with_pending(std::string body) {
        if(pending.empty()) return body;
        std::string prefix;
        for(const auto& line : pending) {
            prefix += line;
            prefix += "\n";
        }
        pending.clear();
        return prefix + body;
    }

    std::string generate_statement(const std::unique_ptr<bimple::statement>& statement) {
        pending.clear();
        std::string body = generate_statement_inner(statement);
        return with_pending(std::move(body));
    }

    std::string generate_statement_inner(const std::unique_ptr<bimple::statement>& statement) {
        if(auto* ptr = bimple::downcast<bimple::unary_assignment>(statement)) {
            return generate_unary_assignment(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::binary_assignment>(statement)) {
            return generate_binary_assignment(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::cond>(statement)) {
            return generate_cond(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::function_return>(statement)) {
            if(ptr->value) {
                std::string ret_val = is_pointer_type(ptr->value->type)
                    ? generate_pointer_atom(ptr->value)
                    : generate_atom(ptr->value);
                return fmt::format(
                    "ret {} {}",
                    generate_type(ptr->value->type),
                    ret_val
                );
            } else {
                return "ret void";
            }
        } else if(auto* ptr = bimple::downcast<bimple::call>(statement)) {
            // FIXME libassert issue due to a pragma when this was inlined...?
            auto* fnptr = VERIFY(bimple::downcast<bimple::pointer>(ptr->fn->type));
            auto* ftype = VERIFY(bimple::downcast<bimple::function_type>(fnptr->target_type));
            auto args = format_list(
                ptr->args,
                [this] (const std::unique_ptr<bimple::atom>& arg) {
                    std::string val = is_pointer_type(arg->type)
                        ? generate_pointer_atom(arg)
                        : generate_atom(arg);
                    return fmt::format("{} noundef {}", generate_type(arg->type), val);
                }
            );
            // 2026-12-25：LLVM IR 需要外部函式宣告（如 printf）。
            // 先記錄，PLUGIN_FINISH_UNIT 時排除本模組已定義的函式再輸出。
            if(auto* fn_addr = bimple::downcast<bimple::addr_expr>(ptr->fn)) {
                if(fn_addr->name.rfind(".str.", 0) != 0) {
                    std::string param_types = format_list(
                        ftype->args,
                        [this] (const std::unique_ptr<bimple::type>& arg) {
                            return generate_type(arg);
                        }
                    );
                    if(ftype->varargs) {
                        if(!param_types.empty()) param_types += ", ";
                        param_types += "...";
                    }
                    std::string rtype = generate_type(ftype->return_type);
                    wyrm_globals::external_decls.emplace(
                        fn_addr->name,
                        fmt::format("declare {} @{}({})", rtype, fn_addr->name, param_types)
                    );
                }
            }
            if(!ptr->lhs || bimple::downcast<bimple::void_type>(ftype->return_type)) {
                return fmt::format(
                    "call {} {}({})",
                    generate_type(ftype->return_type),
                    generate_atom(ptr->fn),
                    args
                );
            }
            return fmt::format(
                "{} = call noundef {} {}({})",
                generate_atom(ptr->lhs),
                generate_type(ftype->return_type),
                generate_atom(ptr->fn),
                args
            );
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
                [this, &phi] (const std::pair<int, std::unique_ptr<bimple::atom>>& pair) {
                    const auto& [src, val] = pair;
                    return fmt::format(
                        "[ {}, %{} ]",
                        is_pointer_type(phi.result.type)
                            ? generate_pointer_atom(val)
                            : generate_atom(val),
                        llvm_bb(src)
                    );
                }
            )
        );
    }

    std::string generate_terminator(const bimple::basic_block& bb) {
        if(bb.successors.size() == 1) {
            // Assuming fallthrough TODO
            return fmt::format("br label %{}", llvm_bb(bb.successors[0]));
        } else if(bb.successors.size() == 2) {
            // assuming branch TODO
            auto* cond = VERIFY(bimple::downcast<bimple::cond>(bb.statements.back()));
            return fmt::format(
                "br i1 {}, label %{}, label %{}",
                cond_temps.at(cond),
                llvm_bb(bb.successors[0]),
                llvm_bb(bb.successors[1])
            );
        } else {
            VERIFY(false, bb.index, bb.successors.size());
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
        std::string sig;
        // 2026-12-25：void 回傳不可帶 noundef（LLVM 不接受 noundef void）。
        if(bimple::downcast<bimple::void_type>(fn.return_type)) {
            sig += fmt::format("define void @{}(", fn.identifier);
        } else {
            sig += fmt::format("define noundef {} @{}(", generate_type(fn.return_type), fn.identifier);
        }
        // generate function arguments
        for(const auto& arg : fn.args) {
            const auto& [name, type] = arg;
            sig += fmt::format("{} noundef {}", generate_type(type), llvm_name(name));
            if(&arg != &fn.args.back()) sig += fmt::format(", ");
        }
        sig += fmt::format(") {{\n");
        // function body
        std::string code;
        for(const auto& bb : fn.basic_blocks) {
            if(bb.index == 1) continue; // TODO
            code += fmt::format("{}:\n", llvm_bb(bb.index));
            for(const auto& phi : bb.phis) {
                pending.clear();
                code += indent(with_pending(generate_phi(phi)), 4, ' ') + "\n";
            }
            for(const auto& statement : bb.statements) {
                code += indent(generate_statement(statement), 4, ' ') + "\n";
            }
            // Handle terminator
            if(bb.successors[0] == 1) continue; // TODO: Hacky
            code += indent(generate_terminator(bb), 4, ' ') + "\n";
        }
        // 2026-12-25：allocas 在生成述句時才被發現，全部產生後插入 entry block 開頭。
        if(!allocas.empty()) {
            std::string alloca_code;
            for(const auto& a : allocas) {
                alloca_code += indent(a, 4, ' ') + "\n";
            }
            auto nl = code.find('\n');
            if(nl == std::string::npos) {
                code = alloca_code + code;
            } else {
                code.insert(nl + 1, alloca_code);
            }
        }
        std::string prefix;
        for(const auto& g : globals) {
            prefix += g;
            prefix += "\n";
        }
        globals.clear();
        allocas.clear();
        local_addrs.clear();
        return prefix + sig + code + fmt::format("}}\n");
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

    std::string new_temp() {
        return fmt::format("%t{}", llvmir_id++);
    }
};

llvm_codegen::llvm_codegen() : pimpl(std::make_unique<impl>()) {}
llvm_codegen::~llvm_codegen() = default;

std::string llvm_codegen::generate(const bimple::function& fn) {
    return pimpl->generate(fn);
}
