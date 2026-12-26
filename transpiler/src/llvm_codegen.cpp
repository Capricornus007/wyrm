#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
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
    // 2026-12-25：asm goto 的輸出轉存指令必須放在 fallthrough 區塊的開頭。
    std::unordered_map<int, std::vector<std::string>> bb_prelude;
    // 2026-12-26：asm goto 的輸出在 GIMPLE 中於 fallthrough 與所有 label 邊都有效
    // （CC_HAS_ASM_GOTO_OUTPUT），但 callbr 是終止子，不能在它後面直接插入指令，
    // 而且單一 SSA 名稱只能定義一次。做法：
    //   callbr → 每條邊一個 trampoline 區塊（把輸出存進 alloca）
    //          → 原本的 fallthrough／label 區塊
    // 使用到輸出 SSA 名稱的地方改成從 alloca 載入。
    struct asm_trampoline {
        int target_bb = -1;
        std::vector<std::string> prelude; // generate_asm 填：extractvalue／store
        std::vector<std::string> late;    // generate_phi 填：PHI 輸入值的計算
    };
    std::map<std::string, asm_trampoline> asm_trampolines;
    // (asm 區塊 << 32 | 目標區塊) → 依序的 trampoline 標籤（不含 %）
    std::unordered_map<long long, std::vector<std::string>> asm_tramp_by_edge;
    // asm 區塊 → 依序的 trampoline 標籤（fallthrough 在前，再來是各 label）
    std::unordered_map<int, std::vector<std::string>> asm_block_labels;
    // asm goto 輸出 SSA 名稱 → 儲存該輸出值的 alloca
    struct asm_output_slot {
        std::string slot;
        std::string type;
    };
    std::unordered_map<std::string, asm_output_slot> asm_output_slots;
    // asm 區塊的 asm_stmt 指標 → 區塊編號
    std::unordered_map<const bimple::asm_stmt*, int> asm_stmt_bb;
    // bimple name -> llvm ir name
    std::unordered_map<std::string, std::string> name_map;
    // temporaries used for conditional results
    std::unordered_map<const bimple::cond*, std::string> cond_temps;
    unsigned llvmir_id = 0;
public:
    std::string generate_type(const std::unique_ptr<bimple::type>& type) {
        // std::cout<<*type<<std::endl;
        if(auto* ptr = bimple::downcast<bimple::integer>(type)) {
            VERIFY(!ptr->incomplete, "不完整的 enum 型別不可作為值使用");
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
        } else if(auto* ptr = bimple::downcast<bimple::aggregate>(type)) {
            // 2026-12-25：struct／union 以等大小位元組陣列表示（ptr->size 已轉為位元組）。
            VERIFY(!ptr->incomplete, "不完整的 struct／union 型別不可作為值使用");
            return fmt::format("[{} x i8]", ptr->size ? ptr->size : 1);
        } else if(auto* ptr = bimple::downcast<bimple::vector_type>(type)) {
            return fmt::format("<{} x {}>", ptr->length, generate_type(ptr->element_type));
        } else if(auto* ptr = bimple::downcast<bimple::complex_type>(type)) {
            std::string elem = generate_type(ptr->element_type);
            std::string imag = ptr->imag_is_i1 ? std::string("i1") : elem;
            return fmt::format("{{ {}, {} }}", elem, imag);
        } else if(auto* ptr = bimple::downcast<bimple::function_type>(type)) {
            std::string params;
            for(std::size_t i = 0; i < ptr->args.size(); i++) {
                if(i) params += ", ";
                params += generate_type(ptr->args[i]);
            }
            if(ptr->varargs) {
                if(!params.empty()) params += ", ";
                params += "...";
            }
            return fmt::format("{} ({})", generate_type(ptr->return_type), params);
        } else {
            VERIFY(false, "Unhandled type", type->tag);
            __builtin_unreachable();
        }
    }

    // 2026-12-26：把值 value（LLVM 型別 from_ty）位元重新解讀成 to_ty，
    // 結果定義在 res。LLVM 的 bitcast 不接受聚合型別（[N x i8]、{...}），
    // 聚合 ↔ 非聚合必須經由函式入口的 alloca 做記憶體往返；指標與整數
    // 之間只能用 ptrtoint／inttoptr。回傳可能含多行指令。
    std::string generate_reinterpret(
        const std::string& res,
        const std::string& from_ty,
        const std::string& value,
        const std::string& to_ty
    ) {
        if(from_ty == to_ty) {
            return fmt::format("{} = freeze {} {}", res, from_ty, value);
        }
        auto is_aggregate_type = [](const std::string& ty) {
            return !ty.empty() && (ty.front() == '[' || ty.front() == '{');
        };
        if(from_ty == "ptr" && to_ty == "ptr") {
            return fmt::format("{} = freeze ptr {}", res, value);
        }
        if(from_ty == "ptr" && !to_ty.empty() && to_ty.front() == 'i') {
            return fmt::format("{} = ptrtoint ptr {} to {}", res, value, to_ty);
        }
        if(to_ty == "ptr" && !from_ty.empty() && from_ty.front() == 'i') {
            return fmt::format("{} = inttoptr {} {} to ptr", res, from_ty, value);
        }
        if(is_aggregate_type(from_ty) || is_aggregate_type(to_ty)) {
            const std::string& slot_ty =
                is_aggregate_type(from_ty) ? from_ty : to_ty;
            auto slot = new_temp();
            allocas.push_back(fmt::format(
                "{} = alloca {}, align 16", slot, slot_ty
            ));
            return fmt::format(
                "store {} {}, ptr {}, align 1\n{} = load {}, ptr {}, align 1",
                from_ty, value, slot, res, to_ty, slot
            );
        }
        return fmt::format(
            "{} = bitcast {} {} to {}", res, from_ty, value, to_ty
        );
    }

    // 2026-12-25：LLVM IR 不接受把整數常數直接當成指標運算元（例如 ptr 0），
    // 必須是 null 或 inttoptr。只在「此處型別就是指標」的情境呼叫。
    std::string generate_pointer_atom(const std::unique_ptr<bimple::atom>& atom) {
        if(auto* ic = bimple::downcast<bimple::integer_constant>(atom)) {
            if(ic->value == 0) return "null";
            return fmt::format("inttoptr (i64 {} to ptr)", ic->value);
        }
        if(auto* bc = bimple::downcast<bimple::bytes_constant>(atom)) {
            // 2026-12-25：字串常數在 GIMPLE 中以 STRING_CST 出現（型別是陣列），
            // 放進指標型別的 PHI 等地方時要變成字串常數的全域符號。
            std::string raw(bc->bytes.begin(), bc->bytes.end());
            std::string name = wyrm_globals::intern_string(std::move(raw));
            ensure_string_constant(name);
            return "@" + name;
        }
        return generate_atom(atom);
    }

    bool is_pointer_type(const std::unique_ptr<bimple::type>& type) {
        return type && bimple::downcast<bimple::pointer>(type) != nullptr;
    }

    // 2026-12-25：字串常數 global 宣告，只在第一次被引用時輸出定義。
    void ensure_string_constant(const std::string& name) {
        if(wyrm_globals::emitted_string_constants.contains(name)) return;
        for(const auto& sc : wyrm_globals::string_constants) {
            if(sc.name == name) {
                globals.push_back(fmt::format(
                    "@{} = private unnamed_addr constant [{} x i8] c\"{}\"",
                    sc.name, sc.bytes.size(), wyrm_globals::llvm_c_string(sc.bytes)
                ));
                wyrm_globals::emitted_string_constants.insert(sc.name);
                break;
            }
        }
    }

    // 2026-12-25：讀取硬體暫存器（llvm.read_reg.i64 + named metadata）。
    // 檔案範圍的 current_stack_pointer asm("rsp") 走這條路，不再建立 @rsp 假全域。
    std::string generate_hard_register_read(const bimple::hard_register* hr) {
        std::string md = wyrm_globals::register_metadata_id(hr->name);
        const std::string rty = "i64";
        const std::string intr = "llvm.read_register.i64";
        wyrm_globals::external_decls.emplace(
            intr,
            fmt::format("declare {} @{}(metadata)", rty, intr)
        );
        auto raw = new_temp();
        pending.push_back(fmt::format(
            "{} = call {} @{}(metadata {})", raw, rty, intr, md
        ));
        if(auto* it = bimple::downcast<bimple::integer>(hr->type)) {
            if(it->bits == 64) return raw;
            auto res = new_temp();
            pending.push_back(fmt::format(
                "{} = trunc i64 {} to i{}", res, raw, it->bits
            ));
            return res;
        }
        if(bimple::downcast<bimple::pointer>(hr->type)) {
            auto res = new_temp();
            pending.push_back(fmt::format(
                "{} = inttoptr i64 {} to ptr", res, raw
            ));
            return res;
        }
        VERIFY(false, "不支援硬體暫存器的型別", hr->name, hr->type->tag);
        __builtin_unreachable();
    }

    // 2026-12-25：寫入硬體暫存器（llvm.write_register.i64）。
    std::string generate_hard_register_write(
        const bimple::hard_register* hr,
        const std::string& value
    ) {
        std::string md = wyrm_globals::register_metadata_id(hr->name);
        const std::string rty = "i64";
        const std::string intr = "llvm.write_register.i64";
        wyrm_globals::external_decls.emplace(
            intr,
            fmt::format("declare void @{}(metadata, {})", intr, rty)
        );
        std::string pre;
        std::string val = value;
        if(auto* it = bimple::downcast<bimple::integer>(hr->type)) {
            if(it->bits < 64) {
                auto t = new_temp();
                pre += fmt::format(
                    "{} = {} i{} {} to i64\n",
                    t, it->is_unsigned ? "zext" : "sext", it->bits, value
                );
                val = t;
            } else if(it->bits > 64) {
                auto t = new_temp();
                pre += fmt::format(
                    "{} = trunc i{} {} to i64\n", t, it->bits, value
                );
                val = t;
            }
        } else if(bimple::downcast<bimple::pointer>(hr->type)) {
            auto t = new_temp();
            pre += fmt::format("{} = ptrtoint ptr {} to i64\n", t, value);
            val = t;
        }
        return pre + fmt::format(
            "call void @{}(metadata {}, i64 {})", intr, md, val
        );
    }

    std::string generate_atom(const std::unique_ptr<bimple::atom>& atom) {
        if(auto* ptr = bimple::downcast<bimple::variable>(atom)) {
            // 2026-12-26：asm goto 的輸出 SSA 名稱：值存在 trampoline 寫入的
            // alloca 裡，使用時先載入到暫存。
            if(auto it = asm_output_slots.find(ptr->name);
               it != asm_output_slots.end()) {
                auto tmp = new_temp();
                pending.push_back(fmt::format(
                    "{} = load {}, ptr {}", tmp, it->second.type, it->second.slot
                ));
                return tmp;
            }
            return llvm_name(ptr->name);
        } else if(auto* ptr = bimple::downcast<bimple::addr_expr>(atom)) {
            if(ptr->is_label) {
                // 2026-12-25：函式內標籤位址（&&label）→ LLVM blockaddress。
                return fmt::format(
                    "blockaddress(@{}, %{})", ptr->name, llvm_bb(ptr->label_bb)
                );
            }
            if(ptr->name.rfind(".str.", 0) == 0) {
                ensure_string_constant(ptr->name);
            }
            // 2026-12-25：全域／靜態變數宣告（external global 或 global + 初始值）。
            // 函式符號沒有 is_variable，不會誤宣告成資料。
            if(ptr->is_variable && !ptr->is_alias &&
               !wyrm_globals::global_vars.contains(ptr->name)) {
                std::string t = generate_type(ptr->type);
                if(ptr->is_array_storage) {
                    t = fmt::format("[{} x i8]", ptr->storage_size ? ptr->storage_size : 1);
                } else if(auto* pt = bimple::downcast<bimple::pointer>(ptr->type)) {
                    auto* target_agg = bimple::downcast<bimple::aggregate>(pt->target_type);
                    if(target_agg && target_agg->incomplete) {
                        // 不完整型別的外部符號（例如只宣告指標的 extern 物件）：
                        // 只要符號位址可用即可，型別用最小的位元組陣列。
                        t = "[0 x i8]";
                    } else if(bimple::downcast<bimple::void_type>(pt->target_type)) {
                        // `extern const void __start_notes;` 這類只有位址的符號，
                        // LLVM 的 global 型別不能是 void。
                        t = "[0 x i8]";
                    } else if(bimple::downcast<bimple::function_type>(pt->target_type)) {
                        // 全域函式指標變數本身在 LLVM 就是 ptr。
                        t = "ptr";
                    } else {
                        t = generate_type(pt->target_type);
                    }
                }
                std::string decl;
                if(ptr->is_definition) {
                    std::string init;
                    if(ptr->has_bytes_initializer) {
                        std::vector<uint8_t> bytes = ptr->initializer_bytes;
                        if(bytes.empty()) bytes.push_back(0);
                        if(!ptr->relocations.empty()) {
                            // 含符號位址的初始值：以 packed struct 表示
                            // <{ [n x i8], ptr, ... }>，指標欄位放常數運算式。
                            auto relocs = ptr->relocations;
                            std::sort(
                                relocs.begin(), relocs.end(),
                                [](const bimple::global_reloc& a, const bimple::global_reloc& b) {
                                    return a.offset < b.offset;
                                }
                            );
                            std::vector<std::string> ty_fields;
                            std::vector<std::string> iv_fields;
                            std::size_t cur = 0;
                            for(const auto& r : relocs) {
                                VERIFY(
                                    r.offset >= cur && r.offset + 8 <= bytes.size(),
                                    "全域初始值 relocation 超出範圍",
                                    ptr->name, r.offset, bytes.size()
                                );
                                if(r.offset > cur) {
                                    std::size_t n = r.offset - cur;
                                    std::string chunk(
                                        bytes.begin() + cur,
                                        bytes.begin() + r.offset
                                    );
                                    ty_fields.push_back(fmt::format("[{} x i8]", n));
                                    iv_fields.push_back(fmt::format(
                                        "[{} x i8] c\"{}\"",
                                        n, wyrm_globals::llvm_c_string(chunk)
                                    ));
                                }
                                std::string target;
                                if(r.is_label) {
                                    // 2026-12-25：&&label 初始值 → LLVM blockaddress。
                                    target = fmt::format(
                                        "blockaddress(@{}, %{})",
                                        r.symbol,
                                        llvm_bb(r.label_bb)
                                    );
                                } else if(r.is_absolute) {
                                    // 2026-12-25：沒有符號的絕對常數初始值（例如指標欄位
                                    // 初始化成非零整數），以 inttoptr 常數運算式表示。
                                    target = fmt::format(
                                        "inttoptr (i64 {} to ptr)", r.absolute_value
                                    );
                                } else {
                                    if(r.symbol.rfind(".str.", 0) == 0) {
                                        ensure_string_constant(r.symbol);
                                    } else if(r.is_function) {
                                        wyrm_globals::referenced_functions.insert(r.symbol);
                                    } else {
                                        wyrm_globals::referenced_globals.insert(r.symbol);
                                    }
                                    target = "@" + r.symbol;
                                    if(r.addend != 0) {
                                        target = fmt::format(
                                            "getelementptr inbounds (i8, ptr {}, i64 {})",
                                            target, r.addend
                                        );
                                    }
                                }
                                ty_fields.push_back("ptr");
                                iv_fields.push_back("ptr " + target);
                                cur = r.offset + 8;
                            }
                            if(cur < bytes.size()) {
                                std::size_t n = bytes.size() - cur;
                                std::string chunk(bytes.begin() + cur, bytes.end());
                                ty_fields.push_back(fmt::format("[{} x i8]", n));
                                iv_fields.push_back(fmt::format(
                                    "[{} x i8] c\"{}\"",
                                    n, wyrm_globals::llvm_c_string(chunk)
                                ));
                            }
                            VERIFY(!ty_fields.empty(), "全域初始值為空", ptr->name);
                            auto join_fields = [](const std::vector<std::string>& fields) {
                                std::string out;
                                for(std::size_t i = 0; i < fields.size(); i++) {
                                    if(i) out += ", ";
                                    out += fields[i];
                                }
                                return out;
                            };
                            t = "<{ " + join_fields(ty_fields) + " }>";
                            init = "<{ " + join_fields(iv_fields) + " }>";
                        } else {
                            std::string raw(bytes.begin(), bytes.end());
                            t = fmt::format("[{} x i8]", raw.size());
                            init = fmt::format("c\"{}\"", wyrm_globals::llvm_c_string(raw));
                        }
                    } else if(!ptr->initializer_text.empty()) {
                        init = ptr->initializer_text;
                    } else if(ptr->has_initializer) {
                        // 2026-12-25：指標全域初始值若是 0 要輸出 null（LLVM IR 不接受 `ptr 0`），
                        // 整數則依目標位元數遮罩後輸出。
                        const bimple::type* var_type = ptr->type.get();
                        if(auto* pt = bimple::downcast<bimple::pointer>(ptr->type)) {
                            var_type = pt->target_type.get();
                        }
                        if(var_type->tag == bimple::type_tag::pointer) {
                            init = ptr->initializer == 0
                                ? std::string("null")
                                : fmt::format("inttoptr (i64 {} to ptr)", ptr->initializer);
                        } else if(auto* it = bimple::downcast<bimple::integer>(var_type)) {
                            uint64_t v = ptr->initializer;
                            if(it->bits < 64) {
                                v &= (uint64_t(1) << it->bits) - 1;
                            }
                            if(it->bits <= 64 && it->bits > 0 && ((v >> (it->bits - 1)) & 1)) {
                                // 以有號十進位表示，LLVM IR 對任意位寬整數常數皆接受負數
                                int64_t sv = static_cast<int64_t>(v);
                                if(it->bits < 64) {
                                    sv |= ~((int64_t(1) << it->bits) - 1);
                                }
                                init = fmt::format("{}", sv);
                            } else {
                                init = fmt::format("{}", v);
                            }
                        } else {
                            VERIFY(false, "全域初始化型別尚未支援", var_type->tag);
                            __builtin_unreachable();
                        }
                    } else {
                        init = "zeroinitializer";
                    }
                    std::string align = ptr->alignment
                        ? fmt::format(", align {}", ptr->alignment)
                        : "";
                    std::string section = ptr->section.empty()
                        ? std::string()
                        : fmt::format(
                            ", section \"{}\"",
                            wyrm_globals::llvm_c_string(ptr->section)
                        );
                    decl = fmt::format(
                        "@{} = {}global {} {}{}{}",
                        ptr->name,
                        wyrm_globals::definition_linkage(ptr->name),
                        t, init, align, section
                    );
                } else {
                    std::string ext = (wyrm_globals::symbol_is_weak(ptr->name) &&
                                        !wyrm_globals::symbol_is_internal(ptr->name))
                        ? std::string("extern_weak ")
                        : std::string("external ");
                    decl = fmt::format(
                        "@{} = {}{}global {}",
                        ptr->name,
                        ext,
                        wyrm_globals::symbol_is_dso_local(ptr->name) ? "dso_local " : "",
                        t
                    );
                }
                if(ptr->is_definition) {
                    wyrm_globals::defined_globals.insert(ptr->name);
                    if(ptr->is_used) {
                        wyrm_globals::compiler_used.insert(ptr->name);
                    }
                }
                wyrm_globals::global_vars.emplace(ptr->name, decl);
            }
            // 2026-12-25：函式符號被當成值使用（例如回呼指標 it_real_fn）
            // 時，flush_module 需要補上外部宣告。
            if(!ptr->is_variable && ptr->name.rfind(".str.", 0) != 0) {
                if(auto* pt = bimple::downcast<bimple::pointer>(ptr->type)) {
                    if(bimple::downcast<bimple::function_type>(pt->target_type)) {
                        wyrm_globals::referenced_functions.insert(ptr->name);
                    }
                }
            }
            return fmt::format("@{}", ptr->name);
        } else if(auto* ptr = bimple::downcast<bimple::hard_register>(atom)) {
            return generate_hard_register_read(ptr);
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
            // base 是指標：若為整數常數 0 需轉成 null，不能輸出 `ptr 0`。
            std::string base = generate_pointer_atom(ptr->base);
            // 全域符號加常數位移：直接產生 LLVM 常數表示式，讓 inline asm 的
            // 立即數 constraint（"i"(&sym.field)）能拿到常數而不是執行期暫存。
            if(bimple::downcast<bimple::addr_expr>(ptr->base) &&
               bimple::downcast<bimple::integer_constant>(ptr->offset)) {
                auto* ic = bimple::downcast<bimple::integer_constant>(ptr->offset);
                uint64_t byte_off = ic->value * (ptr->scale ? ptr->scale : 1);
                if(byte_off == 0) return base;
                return fmt::format(
                    "getelementptr inbounds (i8, ptr {}, i64 {})",
                    base, byte_off
                );
            }
            std::string off = generate_atom(ptr->offset);
            // 索引型別不一定是 i64（例如 int 陣列索引），先轉成 i64，
            // 否則 mul i64 會收到 i32 運算元而產生非法 LLVM IR。
            if(auto* it = bimple::downcast<bimple::integer>(ptr->offset->type)) {
                if(it->bits < 64) {
                    auto ct = new_temp();
                    pending.push_back(fmt::format(
                        "{} = {} {} {} to i64",
                        ct,
                        it->is_unsigned ? "zext" : "sext",
                        generate_type(ptr->offset->type),
                        off
                    ));
                    off = ct;
                } else if(it->bits > 64) {
                    auto ct = new_temp();
                    pending.push_back(fmt::format(
                        "{} = trunc {} {} to i64",
                        ct,
                        generate_type(ptr->offset->type),
                        off
                    ));
                    off = ct;
                }
            }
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
            if(!ptr->wide_value.empty()) {
                return ptr->wide_value; // 128 位元常數的完整十進位值
            }
            uint64_t v = ptr->value;
            if(auto* it = bimple::downcast<bimple::integer>(ptr->type)) {
                if(it->bits < 64) {
                    v &= ((uint64_t(1) << it->bits) - 1);
                }
            }
            return std::to_string(v);
        } else if(auto* ptr = bimple::downcast<bimple::real_constant>(atom)) {
            return ptr->to_string(); // FIXME
        } else if(auto* ptr = bimple::downcast<bimple::view_convert_expr>(atom)) {
            // 2026-12-25：VIEW_CONVERT_EXPR 出現在呼叫參數等位置：
            // 在述句前產生 freeze（同型別）或 bitcast（同大小不同型別）。
            std::string value = generate_atom(ptr->value);
            std::string ty = generate_type(ptr->type);
            std::string rty = generate_type(ptr->value->type);
            auto res = new_temp();
            if(ty != rty) {
                VERIFY(ptr->type->size == ptr->value->type->size,
                       "VIEW_CONVERT_EXPR 兩側大小不同",
                       ptr->type->size, ptr->value->type->size);
            }
            std::string code = generate_reinterpret(res, rty, value, ty);
            std::size_t start = 0;
            while(start <= code.size()) {
                std::size_t end = code.find('\n', start);
                if(end == std::string::npos) {
                    if(start < code.size()) pending.push_back(code.substr(start));
                    break;
                }
                pending.push_back(code.substr(start, end - start));
                start = end + 1;
            }
            return res;
        } else if(auto* ptr = bimple::downcast<bimple::bit_field_ref>(atom)) {
            // 2026-12-25：BIT_FIELD_REF 出現在非指定位置：
            // 於述句前把來源轉成整數、右移位移量、截斷到結果型別。
            std::string code;
            std::string src;
            std::string sty;
            unsigned src_bits = 0;
            uint64_t shift_bits = ptr->bit_offset;
            if(auto* src_mem = bimple::downcast<bimple::mem_ref>(ptr->source)) {
                VERIFY(!src_mem->is_bitfield,
                       "BIT_FIELD_REF 的記憶體來源不可已是位元欄位");
                std::string addr;
                code = generate_memref_addr(src_mem, &addr);
                uint64_t byte_off = ptr->bit_offset / 8;
                shift_bits = ptr->bit_offset % 8;
                uint64_t storage_bits = 8;
                while(storage_bits < shift_bits + ptr->bit_width) storage_bits *= 2;
                VERIFY(storage_bits <= 64,
                       "BIT_FIELD_REF 承載寬度超過 64 位元", storage_bits);
                auto addr2 = new_temp();
                if(!code.empty()) code += "\n";
                code += fmt::format(
                    "{} = getelementptr inbounds i8, ptr {}, i64 {}",
                    addr2, addr, byte_off
                );
                auto raw = new_temp();
                code += "\n" + fmt::format(
                    "{} = load i{}, ptr {}, align 1", raw, storage_bits, addr2
                );
                src = raw;
                sty = fmt::format("i{}", storage_bits);
                src_bits = static_cast<unsigned>(storage_bits);
            } else {
                src = generate_atom(ptr->source);
                if(auto* rt = bimple::downcast<bimple::integer>(ptr->source->type)) {
                    sty = generate_type(ptr->source->type);
                    src_bits = rt->bits;
                } else if(bimple::downcast<bimple::pointer>(ptr->source->type)) {
                    sty = "i64";
                    src_bits = 64;
                    auto pi = new_temp();
                    if(!code.empty()) code += "\n";
                    code += fmt::format("{} = ptrtoint ptr {} to i64", pi, src);
                    src = pi;
                } else if(auto* vt =
                              bimple::downcast<bimple::vector_type>(ptr->source->type)) {
                    auto* ei = VERIFY(bimple::downcast<bimple::integer>(vt->element_type));
                    src_bits = static_cast<unsigned>(vt->length * ei->bits);
                    VERIFY(src_bits > 0, "BIT_FIELD_REF 向量來源寬度為 0");
                    sty = fmt::format("i{}", src_bits);
                    auto bc = new_temp();
                    if(!code.empty()) code += "\n";
                    code += generate_reinterpret(
                        bc, generate_type(ptr->source->type), src, sty
                    );
                    src = bc;
                } else if(auto* ag =
                              bimple::downcast<bimple::aggregate>(ptr->source->type)) {
                    src_bits = static_cast<unsigned>(ag->size * 8);
                    VERIFY(src_bits > 0, "BIT_FIELD_REF 聚合來源大小為 0");
                    sty = fmt::format("i{}", src_bits);
                    auto bc = new_temp();
                    if(!code.empty()) code += "\n";
                    code += generate_reinterpret(
                        bc, generate_type(ptr->source->type), src, sty
                    );
                    src = bc;
                } else {
                    VERIFY(false, "BIT_FIELD_REF 來源型別不支援",
                           ptr->source->type->tag);
                }
            }
            VERIFY(shift_bits + ptr->bit_width <= src_bits,
                   "BIT_FIELD_REF 超出來源寬度",
                   shift_bits, ptr->bit_width, src_bits);
            if(shift_bits > 0) {
                auto sh = new_temp();
                if(!code.empty()) code += "\n";
                code += fmt::format(
                    "{} = lshr {} {}, {}", sh, sty, src, shift_bits
                );
                src = sh;
            }
            std::string rty = generate_type(ptr->type);
            std::string res = src;
            if(src_bits != ptr->bit_width) {
                auto tr = new_temp();
                if(!code.empty()) code += "\n";
                code += fmt::format(
                    "{} = trunc {} {} to {}", tr, sty, src, rty
                );
                res = tr;
            }
            if(!code.empty()) {
                std::size_t start = 0;
                while(start <= code.size()) {
                    std::size_t end = code.find('\n', start);
                    if(end == std::string::npos) {
                        if(start < code.size()) pending.push_back(code.substr(start));
                        break;
                    }
                    pending.push_back(code.substr(start, end - start));
                    start = end + 1;
                }
            }
            return res;
        } else if(auto* ptr = bimple::downcast<bimple::mem_ref>(atom)) {
            // 2026-12-25：巢狀 mem_ref（例如 -O0 GIMPLE 的
            // MEM[(int *)MEM[(long int *)&x]]）：先載入到暫存，指令放進
            // pending，於本述句之前輸出。
            auto tmp = new_temp();
            std::string code = generate_memref_load(ptr, tmp, ptr->type);
            std::size_t start = 0;
            while(start <= code.size()) {
                std::size_t end = code.find('\n', start);
                if(end == std::string::npos) {
                    if(start < code.size()) pending.push_back(code.substr(start));
                    break;
                }
                pending.push_back(code.substr(start, end - start));
                start = end + 1;
            }
            return tmp;
        } else if(auto* ptr = bimple::downcast<bimple::vector_constant>(atom)) {
            // 2026-12-25：LLVM 的向量字面值只能是常數；若元素含 SSA 值
            // （例如 `_150 = {_12, _11}`），改用 insertelement 指令。
            bool all_const = true;
            for(const auto& e : ptr->elements) {
                if(!bimple::downcast<bimple::integer_constant>(e) &&
                   !bimple::downcast<bimple::real_constant>(e)) {
                    all_const = false;
                    break;
                }
            }
            std::string vty = generate_type(ptr->type);
            if(!all_const) {
                std::string code;
                std::string cur = "zeroinitializer";
                for(size_t i = 0; i < ptr->elements.size(); i++) {
                    const auto& e = ptr->elements[i];
                    std::string ev = generate_atom(e);
                    std::string ety = generate_type(e->type);
                    auto t = new_temp();
                    code += fmt::format(
                        "{} = insertelement {} {}, {} {}, i32 {}",
                        t, vty, cur, ety, ev, i
                    );
                    if(i + 1 < ptr->elements.size()) code += "\n";
                    cur = t;
                }
                size_t start = 0;
                while(start <= code.size()) {
                    size_t end = code.find('\n', start);
                    if(end == std::string::npos) {
                        if(start < code.size()) pending.push_back(code.substr(start));
                        break;
                    }
                    pending.push_back(code.substr(start, end - start));
                    start = end + 1;
                }
                return cur;
            }
            std::string out = "<";
            for(size_t i = 0; i < ptr->elements.size(); i++) {
                if(i) out += ", ";
                const auto& e = ptr->elements[i];
                out += fmt::format("{} {}", generate_type(e->type), generate_atom(e));
            }
            out += ">";
            return out;
        } else if(auto* ptr = bimple::downcast<bimple::bytes_constant>(atom)) {
            // 2026-12-25：聚合型別常值初始化。
            if(ptr->bytes.empty()) {
                return std::string("zeroinitializer");
            }
            std::string raw(ptr->bytes.begin(), ptr->bytes.end());
            // 2026-12-25：STRING_CST 的 TREE_TYPE 可能已經是目的陣列型別
            // （例如 `char buffer[8] = {0};` 的 STRING_CST 長度 2、型別大小 8）。
            // LLVM 要求常數長度與 store 型別一致，依型別大小補零或截斷。
            if(auto* agg = bimple::downcast<bimple::aggregate>(ptr->type)) {
                if(!agg->incomplete) {
                    if(raw.size() < agg->size) {
                        raw.append(agg->size - raw.size(), '\0');
                    } else if(raw.size() > agg->size) {
                        raw.resize(agg->size);
                    }
                }
            }
            return fmt::format("c\"{}\"", wyrm_globals::llvm_c_string(raw));
        } else if(auto* ptr = bimple::downcast<bimple::complex_constant>(atom)) {
            // 2026-12-25：COMPLEX_CST，例如 __complex__ (16, 0)。
            auto* ct = VERIFY(bimple::downcast<bimple::complex_type>(ptr->type));
            std::string ety = generate_type(ct->element_type);
            std::string ity = ct->imag_is_i1 ? "i1" : ety;
            return fmt::format(
                "{{ {} {}, {} {} }}",
                ety, generate_atom(ptr->real_part),
                ity, generate_atom(ptr->imag_part)
            );
        } else {
            VERIFY(false, "Unhandled atom", atom->tag);
            __builtin_unreachable();
        }
    }

    // 2026-12-25：把任意位寬的整數常值轉成 LLVM IR 可接受的字面值。
    // bits <= 64 時依寬度遮罩；最高位為 1 時輸出有號十進位（LLVM 接受負數字面值）。
    std::string format_constant_bits(uint64_t v, unsigned bits) {
        if(bits > 0 && bits < 64) {
            v &= (uint64_t(1) << bits) - 1;
        }
        if(bits > 0 && bits <= 64 && ((v >> (bits - 1)) & 1)) {
            int64_t sv = static_cast<int64_t>(v);
            if(bits < 64) {
                sv |= ~((int64_t(1) << bits) - 1);
            }
            return fmt::format("{}", sv);
        }
        return fmt::format("{}", v);
    }

    // 2026-12-25：支援 64 位元以上（例如 bitfield 的 i80／i88／i128）的常數。
    // LLVM IR 接受最大到 2^bits-1 的無號十進位常數。
    std::string format_constant_bits_wide(unsigned __int128 v, unsigned bits) {
        if(bits == 0) return "0";
        if(bits <= 64) {
            return format_constant_bits(static_cast<uint64_t>(v), bits);
        }
        if(bits < 128) {
            v &= (((unsigned __int128)1) << bits) - 1;
        }
        if(v == 0) return "0";
        std::string s;
        while(v > 0) {
            unsigned digit = static_cast<unsigned>(v % 10);
            s.push_back(static_cast<char>('0' + digit));
            v /= 10;
        }
        std::reverse(s.begin(), s.end());
        return s;
    }

    // 2026-12-25：建立 mem_ref 的位址，處理 TARGET_MEM_REF 的 index*step。
    // out_addr 非 null 時回傳最後位址的 LLVM 值名稱。
    std::string generate_memref_addr(const bimple::mem_ref* m, std::string* out_addr = nullptr) {
        std::vector<std::string> lines;
        // 2026-12-25：offset／index 的型別不一定是 i64（例如 -O0 的迴圈變數是
        // i32），GEP 與加法都要求 i64，先明確轉型，否則 LLVM IR 會型別不符。
        auto to_i64 = [&](std::string val, const std::unique_ptr<bimple::type>& t) {
            if(auto* it = bimple::downcast<bimple::integer>(t)) {
                if(it->bits == 64) return val;
                auto tmp = new_temp();
                lines.push_back(fmt::format(
                    "{} = {} {} {} to i64",
                    tmp,
                    it->is_unsigned ? "zext" : "sext",
                    generate_type(t),
                    val
                ));
                return tmp;
            }
            return val;
        };
        std::string off = to_i64(generate_atom(m->offset), m->offset->type);
        auto add_index = [&](const std::unique_ptr<bimple::atom>& idx,
                              const std::unique_ptr<bimple::atom>& step) {
            if(!idx) return;
            std::string s = to_i64(generate_atom(idx), idx->type);
            if(step) {
                std::string st = to_i64(generate_atom(step), step->type);
                auto t = new_temp();
                lines.push_back(fmt::format("{} = mul i64 {}, {}", t, s, st));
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
            addr, generate_pointer_atom(m->base), off
        ));
        if(out_addr) *out_addr = addr;
        std::string code;
        for(const auto& line : lines) {
            if(!code.empty()) code += "\n";
            code += line;
        }
        return code;
    }

    // 2026-12-25：把 rhs（LLVM 值）從 rhs_type 轉成 lhs_type 並定義 lhs。
    std::string generate_conversion(
        const std::string& lhs,
        const std::unique_ptr<bimple::type>& lhs_type,
        const std::string& rhs,
        const std::unique_ptr<bimple::type>& rhs_type
    ) {
        auto* l_int = bimple::downcast<bimple::integer>(lhs_type);
        auto* r_int = bimple::downcast<bimple::integer>(rhs_type);
        if(l_int && r_int && l_int->is_boolean && !r_int->is_boolean) {
            // 2026-12-25：C 的 `(_Bool) x` 是「x != 0」，不是截斷；
            // 例如 (bool) 3 必須是 1。先比較再零擴充成目的地型別。
            auto tmp = new_temp();
            if(l_int->bits == 1) {
                return fmt::format(
                    "{} = icmp ne {} {}, 0",
                    lhs,
                    generate_type(rhs_type),
                    rhs
                );
            }
            return join(
                {
                    fmt::format(
                        "{} = icmp ne {} {}, 0",
                        tmp,
                        generate_type(rhs_type),
                        rhs
                    ),
                    fmt::format(
                        "{} = zext i1 {} to {}",
                        lhs,
                        tmp,
                        generate_type(lhs_type)
                    )
                },
                '\n'
            );
        }
        if(l_int && r_int) {
            if(l_int->bits == r_int->bits) {
                return fmt::format(
                    "{} = or {} {}, 0",
                    lhs,
                    generate_type(rhs_type),
                    rhs
                );
            } else if(l_int->bits < r_int->bits) {
                return fmt::format(
                    "{} = trunc {} {} to {}",
                    lhs,
                    generate_type(rhs_type),
                    rhs,
                    generate_type(lhs_type)
                );
            } else {
                return fmt::format(
                    "{} = {} {} {} to {}",
                    lhs,
                    r_int->is_unsigned ? "zext" : "sext",
                    generate_type(rhs_type),
                    rhs,
                    generate_type(lhs_type)
                );
            }
        }
        auto* l_ptr = bimple::downcast<bimple::pointer>(lhs_type);
        auto* r_ptr = bimple::downcast<bimple::pointer>(rhs_type);
        if(l_ptr && r_ptr) {
            return fmt::format("{} = bitcast ptr {} to ptr", lhs, rhs);
        }
        if(l_ptr && r_int) {
            return fmt::format(
                "{} = inttoptr {} {} to ptr",
                lhs,
                generate_type(rhs_type),
                rhs
            );
        }
        if(l_int && r_ptr) {
            // 2026-12-25：`(_Bool) ptr` 是「ptr != null」，不是 ptrtoint。
            if(l_int->is_boolean) {
                auto tmp = new_temp();
                if(l_int->bits == 1) {
                    return fmt::format("{} = icmp ne ptr {}, null", lhs, rhs);
                }
                return join(
                    {
                        fmt::format("{} = icmp ne ptr {}, null", tmp, rhs),
                        fmt::format(
                            "{} = zext i1 {} to {}",
                            lhs,
                            tmp,
                            generate_type(lhs_type)
                        )
                    },
                    '\n'
                );
            }
            return fmt::format(
                "{} = ptrtoint ptr {} to {}",
                lhs,
                rhs,
                generate_type(lhs_type)
            );
        }
        auto* l_real = bimple::downcast<bimple::real>(lhs_type);
        auto* r_real = bimple::downcast<bimple::real>(rhs_type);
        if(l_real && r_real) {
            if(l_real->bits == r_real->bits) {
                // 同型別浮點「複製」：同型別 bitcast 不是有效的型別轉換，
                // 改用 +(-0.0)，對所有 IEEE 值（含 ±0 與 NaN）都不改變數值。
                return fmt::format(
                    "{} = fadd {} {}, -0.0",
                    lhs,
                    generate_type(rhs_type),
                    rhs
                );
            } else if(l_real->bits < r_real->bits) {
                return fmt::format(
                    "{} = fptrunc {} {} to {}",
                    lhs,
                    generate_type(rhs_type),
                    rhs,
                    generate_type(lhs_type)
                );
            } else {
                return fmt::format(
                    "{} = fpext {} {} to {}",
                    lhs,
                    generate_type(rhs_type),
                    rhs,
                    generate_type(lhs_type)
                );
            }
        }
        if(l_real && r_int) {
            return fmt::format(
                "{} = {}itofp {} {} to {}",
                lhs,
                r_int->is_unsigned ? 'u' : 's',
                generate_type(rhs_type),
                rhs,
                generate_type(lhs_type)
            );
        }
        if(l_int && r_real) {
            return fmt::format(
                "{} = fpto{}i {} {} to {}",
                lhs,
                l_int->is_unsigned ? 'u' : 's',
                generate_type(rhs_type),
                rhs,
                generate_type(lhs_type)
            );
        }
        // 2026-12-25：複數型別複製。
        if(auto* lc = bimple::downcast<bimple::complex_type>(lhs_type)) {
            auto* rc = bimple::downcast<bimple::complex_type>(rhs_type);
            if(rc && *lc == *rc) {
                return fmt::format(
                    "{} = freeze {} {}",
                    lhs, generate_type(lhs_type), rhs
                );
            }
        }
        // 2026-12-25：向量型別複製。
        if(auto* lv = bimple::downcast<bimple::vector_type>(lhs_type)) {
            auto* rv = bimple::downcast<bimple::vector_type>(rhs_type);
            if(rv && *lv == *rv) {
                return fmt::format(
                    "{} = freeze {} {}",
                    lhs, generate_type(lhs_type), rhs
                );
            }
        }
        // 2026-12-26：向量逐元素轉型（GCC 自動向量化會產生
        // `<N x i32>` → `<N x double>` 的 FLOAT_EXPR、`<N x double>` →
        // `<N x i32>` 的 FIX_TRUNC_EXPR，以及不同寬度整數間的向量轉型）。
        if(auto* lv = bimple::downcast<bimple::vector_type>(lhs_type)) {
            auto* rv = bimple::downcast<bimple::vector_type>(rhs_type);
            if(rv) {
                VERIFY(lv->length == rv->length,
                       "向量轉型長度不同", lv->length, rv->length);
                std::string lty = generate_type(lhs_type);
                std::string rty = generate_type(rhs_type);
                auto* l_int = bimple::downcast<bimple::integer>(
                    lv->element_type
                );
                auto* r_int = bimple::downcast<bimple::integer>(
                    rv->element_type
                );
                auto* l_real = bimple::downcast<bimple::real>(lv->element_type);
                auto* r_real = bimple::downcast<bimple::real>(rv->element_type);
                if(l_int && r_int) {
                    if(l_int->bits == r_int->bits) {
                        return fmt::format(
                            "{} = or {} {}, zeroinitializer", lhs, rty, rhs
                        );
                    } else if(l_int->bits < r_int->bits) {
                        return fmt::format(
                            "{} = trunc {} {} to {}", lhs, rty, rhs, lty
                        );
                    } else {
                        return fmt::format(
                            "{} = {} {} {} to {}",
                            lhs,
                            r_int->is_unsigned ? "zext" : "sext",
                            rty,
                            rhs,
                            lty
                        );
                    }
                }
                if(l_real && r_real) {
                    if(l_real->bits == r_real->bits) {
                        return fmt::format("{} = freeze {} {}", lhs, rty, rhs);
                    } else if(l_real->bits < r_real->bits) {
                        return fmt::format(
                            "{} = fptrunc {} {} to {}", lhs, rty, rhs, lty
                        );
                    } else {
                        return fmt::format(
                            "{} = fpext {} {} to {}", lhs, rty, rhs, lty
                        );
                    }
                }
                if(l_real && r_int) {
                    return fmt::format(
                        "{} = {}itofp {} {} to {}",
                        lhs,
                        r_int->is_unsigned ? "ui" : "si",
                        rty,
                        rhs,
                        lty
                    );
                }
                if(l_int && r_real) {
                    return fmt::format(
                        "{} = fpto{}i {} {} to {}",
                        lhs,
                        l_int->is_unsigned ? "u" : "s",
                        rty,
                        rhs,
                        lty
                    );
                }
            }
        }
        // 2026-12-25：聚合型別（struct／union／陣列）同大小複製。
        if(bimple::downcast<bimple::aggregate>(lhs_type) &&
           bimple::downcast<bimple::aggregate>(rhs_type)) {
            VERIFY(
                lhs_type->size == rhs_type->size,
                "聚合型別大小不符",
                lhs_type->size,
                rhs_type->size
            );
            return fmt::format(
                "{} = freeze {} {}",
                lhs,
                generate_type(lhs_type),
                rhs
            );
        }
        VERIFY(false, "Unhandled types for basic assign", *lhs_type, *rhs_type);
        __builtin_unreachable();
    }

    // 2026-12-25：載入 mem_ref（含 bitfield 抽取、volatile、型別轉換）。
    std::string generate_memref_load(
        const bimple::mem_ref* m,
        const std::string& dest,
        const std::unique_ptr<bimple::type>& result_type
    ) {
        std::string addr;
        std::string code = generate_memref_addr(m, &addr);
        auto append = [&](const std::string& line) {
            if(!code.empty()) code += "\n";
            code += line;
        };
        std::string volatile_kw = m->is_volatile ? "volatile " : "";
        std::string loaded;
        if(m->is_bitfield) {
            VERIFY(m->storage_type != nullptr, "bitfield 缺少 storage_type");
            auto* storage_int = bimple::downcast<bimple::integer>(m->storage_type);
            VERIFY(storage_int != nullptr,
                   "bitfield 的 storage_type 不是整數",
                   m->storage_type->to_string());
            auto* field_int = VERIFY(bimple::downcast<bimple::integer>(m->type));
            VERIFY(m->bit_offset + m->bit_width <= storage_int->bits,
                   "bitfield 超出承載單位",
                   m->bit_offset, m->bit_width, storage_int->bits);
            std::string stype = generate_type(m->storage_type);
            auto raw = new_temp();
            // bitfield 的承載單位可能不是自然對齊（例如 3 位元組的 i24），
            // 明確標成 align 1 避免 LLVM 假設較大的對齊。
            append(fmt::format(
                "{} = load {}{}, ptr {}, align 1",
                raw, volatile_kw, stype, addr
            ));
            if(m->bit_offset > 0) {
                auto shifted = new_temp();
                append(fmt::format(
                    "{} = lshr {} {}, {}",
                    shifted, stype, raw, m->bit_offset
                ));
                raw = shifted;
            }
            if(field_int->bits < storage_int->bits) {
                auto tr = new_temp();
                append(fmt::format(
                    "{} = trunc {} {} to {}",
                    tr, stype, raw, generate_type(m->type)
                ));
                raw = tr;
            } else if(field_int->bits > storage_int->bits) {
                VERIFY(false, "bitfield 寬度大於承載單位", field_int->bits, storage_int->bits);
            }
            loaded = raw;
        } else {
            loaded = new_temp();
            append(fmt::format(
                "{} = load {}{}, ptr {}",
                loaded, volatile_kw, generate_type(m->type), addr
            ));
        }
        if(*result_type == *m->type) {
            append(fmt::format(
                "{} = freeze {} {}",
                dest, generate_type(result_type), loaded
            ));
        } else {
            append(generate_conversion(dest, result_type, loaded, m->type));
        }
        return code;
    }

    // 2026-12-25：儲存 value 到 mem_ref（含 bitfield RMW、volatile、型別轉換）。
    std::string generate_memref_store(
        const bimple::mem_ref* m,
        const std::string& value,
        const std::unique_ptr<bimple::type>& value_type
    ) {
        std::string addr;
        std::string code = generate_memref_addr(m, &addr);
        auto append = [&](const std::string& line) {
            if(!code.empty()) code += "\n";
            code += line;
        };
        std::string volatile_kw = m->is_volatile ? "volatile " : "";
        if(m->is_bitfield) {
            VERIFY(m->storage_type != nullptr, "bitfield 缺少 storage_type");
            auto* storage_int = bimple::downcast<bimple::integer>(m->storage_type);
            VERIFY(storage_int != nullptr,
                   "bitfield 的 storage_type 不是整數",
                   m->storage_type->to_string());
            auto* value_int = bimple::downcast<bimple::integer>(value_type);
            VERIFY(value_int != nullptr,
                   "bitfield 的寫入值不是整數",
                   value_type ? value_type->to_string() : std::string("null"));
            VERIFY(m->bit_offset + m->bit_width <= storage_int->bits,
                   "bitfield 超出承載單位",
                   m->bit_offset, m->bit_width, storage_int->bits);
            std::string stype = generate_type(m->storage_type);
            std::string v = value;
            if(value_int->bits < storage_int->bits) {
                auto t = new_temp();
                append(fmt::format(
                    "{} = zext {} {} to {}",
                    t, generate_type(value_type), v, stype
                ));
                v = t;
            } else if(value_int->bits > storage_int->bits) {
                auto t = new_temp();
                append(fmt::format(
                    "{} = trunc {} {} to {}",
                    t, generate_type(value_type), v, stype
                ));
                v = t;
            }
            if(m->bit_offset > 0) {
                auto t = new_temp();
                append(fmt::format(
                    "{} = shl {} {}, {}",
                    t, stype, v, m->bit_offset
                ));
                v = t;
            }
            auto oldv = new_temp();
            append(fmt::format(
                "{} = load {}{}, ptr {}, align 1",
                oldv, volatile_kw, stype, addr
            ));
            unsigned __int128 field_mask = m->bit_width >= 128
                ? ~static_cast<unsigned __int128>(0)
                : ((((unsigned __int128)1) << m->bit_width) - 1);
            unsigned __int128 shifted_mask = m->bit_offset >= 128
                ? 0
                : (field_mask << m->bit_offset);
            unsigned __int128 clear_mask = ~shifted_mask;
            if(storage_int->bits < 128) {
                clear_mask &=
                    ((((unsigned __int128)1) << storage_int->bits) - 1);
            }
            auto cleared = new_temp();
            append(fmt::format(
                "{} = and {} {}, {}",
                cleared,
                stype,
                oldv,
                format_constant_bits_wide(clear_mask, storage_int->bits)
            ));
            auto merged = new_temp();
            append(fmt::format(
                "{} = or {} {}, {}",
                merged, stype, cleared, v
            ));
            append(fmt::format(
                "store {}{} {}, ptr {}, align 1",
                volatile_kw, stype, merged, addr
            ));
            return code;
        }
        std::string v = value;
        if(!(*value_type == *m->type)) {
            auto t = new_temp();
            append(generate_conversion(t, m->type, value, value_type));
            v = t;
        }
        append(fmt::format(
            "store {}{} {}, ptr {}",
            volatile_kw,
            generate_type(m->type),
            v,
            addr
        ));
        return code;
    }

    std::string generate_basic_assign(const bimple::unary_assignment* assignment) {
        ASSERT(assignment->op == bimple::operators::assign);
        // handle stores
        if(auto* l_mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
            std::string store_val = is_pointer_type(assignment->rhs->type)
                ? generate_pointer_atom(assignment->rhs)
                : generate_atom(assignment->rhs);
            return generate_memref_store(l_mem, store_val, assignment->rhs->type);
        }
        auto lhs = generate_atom(assignment->lhs);
        std::string rhs = is_pointer_type(assignment->rhs->type)
            ? generate_pointer_atom(assignment->rhs)
            : generate_atom(assignment->rhs);
        return generate_conversion(lhs, assignment->lhs->type, rhs, assignment->rhs->type);
    }

    std::string generate_unary_assignment(const bimple::unary_assignment* assignment) {
        switch(assignment->op) {
            case bimple::operators::assign:
                return generate_basic_assign(assignment);
            case bimple::operators::view_convert: {
                // 2026-12-25：VIEW_CONVERT_EXPR：相同大小的位元重新解讀。
                // 同型別用 freeze 複製，不同型別用 bitcast。
                std::string rhs = is_pointer_type(assignment->rhs->type)
                    ? generate_pointer_atom(assignment->rhs)
                    : generate_atom(assignment->rhs);
                std::string ty = generate_type(assignment->lhs->type);
                std::string rty = generate_type(assignment->rhs->type);
                auto res = new_temp();
                std::string code;
                if(ty == rty) {
                    code = fmt::format("{} = freeze {} {}", res, rty, rhs);
                } else {
                    auto bit_width = [] (const std::unique_ptr<bimple::type>& t) -> uint64_t {
                        if(auto* it = bimple::downcast<bimple::integer>(t)) return it->bits;
                        if(auto* rt = bimple::downcast<bimple::real>(t)) return rt->bits;
                        if(auto* vt = bimple::downcast<bimple::vector_type>(t)) {
                            if(auto* ei = bimple::downcast<bimple::integer>(vt->element_type)) {
                                return uint64_t(vt->length) * ei->bits;
                            }
                        }
                        // 2026-12-25：struct／union（例如核心的 kid_t 聯合型別）在
                        // LLVM IR 是 [N x i8]，位元寬度 = 位元組數 * 8。
                        if(auto* ag = bimple::downcast<bimple::aggregate>(t)) {
                            return uint64_t(ag->size) * 8;
                        }
                        if(bimple::downcast<bimple::pointer>(t)) return 64;
                        return 0;
                    };
                    uint64_t lb = bit_width(assignment->lhs->type);
                    uint64_t rb = bit_width(assignment->rhs->type);
                    VERIFY(lb != 0 && lb == rb,
                           "VIEW_CONVERT_EXPR 兩側型別寬度不同",
                           lb, rb);
                    code = generate_reinterpret(res, rty, rhs, ty);
                }
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    return code + "\n" + generate_memref_store(mem, res, assignment->lhs->type);
                }
                std::string lhs = generate_atom(assignment->lhs);
                return code + "\n" +
                    generate_conversion(lhs, assignment->lhs->type, res, assignment->lhs->type);
            }
            case bimple::operators::reduc_plus: {
                // 2026-12-25：向量水平加總。
                auto* vt = VERIFY(bimple::downcast<bimple::vector_type>(assignment->rhs->type));
                std::string vty = generate_type(assignment->rhs->type);
                std::string ety = generate_type(vt->element_type);
                std::string val = generate_atom(assignment->rhs);
                bool is_float = bimple::downcast<bimple::real>(vt->element_type) != nullptr;
                std::string fty;
                if(is_float) {
                    fty = (ety == "double") ? "f64" : (ety == "half" ? "f16" : "f32");
                } else {
                    fty = ety;
                }
                std::string intr = fmt::format(
                    "llvm.vector.reduce.{}.v{}{}",
                    is_float ? "fadd" : "add",
                    vt->length,
                    fty
                );
                auto res = new_temp();
                std::string call;
                if(is_float) {
                    wyrm_globals::external_decls.emplace(
                        intr,
                        fmt::format("declare {} @{}({}, {})", ety, intr, ety, vty)
                    );
                    call = fmt::format(
                        "{} = call {} @{}({} -0.0, {} {})",
                        res, ety, intr, ety, vty, val
                    );
                } else {
                    wyrm_globals::external_decls.emplace(
                        intr,
                        fmt::format("declare {} @{}({})", ety, intr, vty)
                    );
                    call = fmt::format(
                        "{} = call {} @{}({} {})",
                        res, ety, intr, vty, val
                    );
                }
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    return call + "\n" +
                        generate_memref_store(mem, res, assignment->lhs->type);
                }
                std::string lhs = generate_atom(assignment->lhs);
                return call + "\n" +
                    generate_conversion(lhs, assignment->lhs->type, res, vt->element_type);
            }
            case bimple::operators::mem_ref:
                {
                    auto* rhs_mem = VERIFY(bimple::downcast<bimple::mem_ref>(assignment->rhs));
                    if(auto* lhs_mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                        // mem_ref = mem_ref：先載入暫存，再存到左邊
                        // （聚合複製、bitfield 對 bitfield、volatile 複製）。
                        auto tmp = new_temp();
                        std::string code = generate_memref_load(rhs_mem, tmp, assignment->rhs->type);
                        code += "\n";
                        code += generate_memref_store(lhs_mem, tmp, assignment->rhs->type);
                        return code;
                    }
                    std::string dest = generate_atom(assignment->lhs);
                    return generate_memref_load(rhs_mem, dest, assignment->lhs->type);
                }
            case bimple::operators::abs: {
                std::string rhs = is_pointer_type(assignment->rhs->type)
                    ? generate_pointer_atom(assignment->rhs)
                    : generate_atom(assignment->rhs);
                std::string ty = generate_type(assignment->rhs->type);
                auto res = new_temp();
                std::string code;
                if(auto* it = bimple::downcast<bimple::integer>(assignment->rhs->type)) {
                    if(it->is_unsigned) {
                        return generate_conversion(
                            generate_atom(assignment->lhs),
                            assignment->lhs->type,
                            rhs,
                            assignment->rhs->type
                        );
                    }
                    auto neg = new_temp();
                    auto cmp = new_temp();
                    code = join({
                        fmt::format("{} = sub nsw {} 0, {}", neg, ty, rhs),
                        fmt::format("{} = icmp slt {} {}, 0", cmp, ty, rhs),
                        fmt::format("{} = select i1 {}, {} {}, {} {}", res, cmp, ty, neg, ty, rhs)
                    }, '\n');
                } else if(auto* rt = bimple::downcast<bimple::real>(assignment->rhs->type)) {
                    std::string intr = fmt::format("llvm.fabs.f{}", rt->bits);
                    wyrm_globals::external_decls.emplace(
                        intr,
                        fmt::format("declare {} @{}({})", ty, intr, ty)
                    );
                    code = fmt::format("{} = call {} @{}({} {})", res, ty, intr, ty, rhs);
                } else {
                    VERIFY(false, "ABS_EXPR 不支援此型別", assignment->rhs->type->tag);
                    __builtin_unreachable();
                }
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    return code + "\n" +
                        generate_memref_store(mem, res, assignment->rhs->type);
                }
                std::string lhs = generate_atom(assignment->lhs);
                return code + "\n" +
                    generate_conversion(lhs, assignment->lhs->type, res, assignment->rhs->type);
            }
            case bimple::operators::realpart:
            case bimple::operators::imagpart: {
                auto* cty = VERIFY(bimple::downcast<bimple::complex_type>(assignment->rhs->type));
                std::string src = generate_atom(assignment->rhs);
                int idx = assignment->op == bimple::operators::realpart ? 0 : 1;
                auto res = new_temp();
                std::string code = fmt::format(
                    "{} = extractvalue {} {}, {}",
                    res, generate_type(assignment->rhs->type), src, idx
                );
                std::unique_ptr<bimple::type> part_type;
                if(idx == 0) {
                    part_type = std::make_unique<bimple::integer>(cty->element_type->size * 8, false, cty->element_type->size * 8);
                }
                // 由 rhs tree 型別取得正確的元素型別
                if(cty->imag_is_i1 && idx == 1) {
                    part_type = std::make_unique<bimple::integer>(1, false, 1);
                } else if(auto* ei = bimple::downcast<bimple::integer>(cty->element_type)) {
                    part_type = std::make_unique<bimple::integer>(ei->bits, ei->is_unsigned, ei->bits);
                } else if(auto* er = bimple::downcast<bimple::real>(cty->element_type)) {
                    part_type = std::make_unique<bimple::real>(er->bits, er->bits);
                } else {
                    VERIFY(false, "不支援的複數元素型別", cty->element_type->tag);
                }
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    return code + "\n" +
                        generate_memref_store(mem, res, part_type);
                }
                std::string lhs = generate_atom(assignment->lhs);
                return code + "\n" +
                    generate_conversion(lhs, assignment->lhs->type, res, part_type);
            }
            case bimple::operators::bit_field_extract: {
                // 2026-12-25：BIT_FIELD_REF 於非記憶體的值上：右移 bit_offset 位元，
                // 再截斷到 bit_width 位元。
                std::string src = generate_atom(assignment->rhs);
                std::string rty;
                unsigned src_bits = 0;
                std::string code;
                if(auto* rt = bimple::downcast<bimple::integer>(assignment->rhs->type)) {
                    rty = generate_type(assignment->rhs->type);
                    src_bits = rt->bits;
                } else if(bimple::downcast<bimple::pointer>(assignment->rhs->type)) {
                    // 2026-12-25：GCC 最佳化器會把 `&ptr` 的讀取轉成對指標的
                    // BIT_FIELD_REF（例如 kernel/time/posix-timers.c 的 jhash2
                    // 對 `(u32 *)&sig`、net/handshake/request.c 對 `&sk`）。
                    // 先 ptrtoint 成 i64 再做位元抽取。
                    src_bits = 64;
                    rty = "i64";
                    auto pi = new_temp();
                    code = fmt::format("{} = ptrtoint ptr {} to i64", pi, src);
                    src = pi;
                } else if(auto* vt =
                              bimple::downcast<bimple::vector_type>(assignment->rhs->type)) {
                    // 2026-12-25：GCC 最佳化器也會對 vector 做 BIT_FIELD_REF
                    // （例如 `BIT_FIELD_REF <vector(2) unsigned int>, 32, 32>`），
                    // 先 bitcast 成同寬整數再做位元抽取。
                    auto* ei = VERIFY(bimple::downcast<bimple::integer>(vt->element_type));
                    src_bits = static_cast<unsigned>(vt->length * ei->bits);
                    VERIFY(
                        src_bits > 0 && src_bits <= 128,
                        "BIT_FIELD_REF 向量來源寬度不支援",
                        src_bits
                    );
                    rty = fmt::format("i{}", src_bits);
                    auto bc = new_temp();
                    code = generate_reinterpret(
                        bc, generate_type(assignment->rhs->type), src, rty
                    );
                    src = bc;
                } else if(auto* ag =
                              bimple::downcast<bimple::aggregate>(assignment->rhs->type)) {
                    // 2026-12-26：GCC 最佳化器也會對 struct／union 做 BIT_FIELD_REF。
                    src_bits = static_cast<unsigned>(ag->size * 8);
                    VERIFY(
                        src_bits > 0 && src_bits <= 128,
                        "BIT_FIELD_REF 聚合來源寬度不支援",
                        src_bits
                    );
                    rty = fmt::format("i{}", src_bits);
                    auto bc = new_temp();
                    code = generate_reinterpret(
                        bc, generate_type(assignment->rhs->type), src, rty
                    );
                    src = bc;
                } else {
                    VERIFY(
                        false,
                        "BIT_FIELD_REF 來源型別不支援",
                        assignment->rhs->type->tag
                    );
                }
                VERIFY(
                    assignment->bit_offset + assignment->bit_width <= src_bits,
                    "BIT_FIELD_REF 超出來源寬度",
                    assignment->bit_offset,
                    assignment->bit_width,
                    src_bits
                );
                std::string shifted = src;
                if(assignment->bit_offset > 0) {
                    auto s = new_temp();
                    if(!code.empty()) code += "\n";
                    code += fmt::format(
                        "{} = lshr {} {}, {}",
                        s, rty, src, assignment->bit_offset
                    );
                    shifted = s;
                }
                std::unique_ptr<bimple::type> res_type =
                    std::make_unique<bimple::integer>(
                        assignment->bit_width, true, assignment->bit_width
                    );
                std::string res = shifted;
                if(src_bits != assignment->bit_width) {
                    auto tr = new_temp();
                    std::string line = fmt::format(
                        "{} = trunc {} {} to {}",
                        tr, rty, shifted, generate_type(res_type)
                    );
                    if(!code.empty()) code += "\n";
                    code += line;
                    res = tr;
                }
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    std::string st = generate_memref_store(mem, res, res_type);
                    return code.empty() ? st : code + "\n" + st;
                }
                std::string lhs = generate_atom(assignment->lhs);
                std::string conv = generate_conversion(
                    lhs, assignment->lhs->type, res, res_type
                );
                return code.empty() ? conv : code + "\n" + conv;
            }
            case bimple::operators::absu: {
                // 2026-12-25：ABSU_EXPR：有號來源的絕對值，存入無號型別。
                std::string rhs = generate_atom(assignment->rhs);
                std::string rty = generate_type(assignment->rhs->type);
                auto neg = new_temp();
                auto cmp = new_temp();
                auto res = new_temp();
                std::string code = join(
                    {
                        fmt::format("{} = sub {} 0, {}", neg, rty, rhs),
                        fmt::format("{} = icmp slt {} {}, 0", cmp, rty, rhs),
                        fmt::format(
                            "{} = select i1 {}, {} {}, {} {}",
                            res, cmp, rty, neg, rty, rhs
                        )
                    },
                    '\n'
                );
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    return code + "\n" +
                        generate_memref_store(mem, res, assignment->rhs->type);
                }
                std::string lhs = generate_atom(assignment->lhs);
                return code + "\n" +
                    generate_conversion(
                        lhs, assignment->lhs->type, res, assignment->rhs->type
                    );
            }
            case bimple::operators::sat_trunc: {
                // 2026-12-25：.SAT_TRUNC：較寬來源飽和截斷到 lhs 寬度。
                auto* ri = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs->type));
                auto* li = VERIFY(bimple::downcast<bimple::integer>(assignment->lhs->type));
                VERIFY(
                    ri->bits > li->bits,
                    "SAT_TRUNC 來源不比結果寬",
                    ri->bits, li->bits
                );
                VERIFY(
                    ri->bits <= 64,
                    "SAT_TRUNC 來源寬度尚未支援",
                    ri->bits
                );
                std::string src = generate_atom(assignment->rhs);
                std::string rty = generate_type(assignment->rhs->type);
                std::string lty = generate_type(assignment->lhs->type);
                auto tr = new_temp();
                std::string code = fmt::format(
                    "{} = trunc {} {} to {}", tr, rty, src, lty
                );
                auto cmp = new_temp();
                auto res = new_temp();
                if (ri->is_unsigned) {
                    uint64_t max_l = (uint64_t(1) << li->bits) - 1;
                    std::string rmax = format_constant_bits(max_l, ri->bits);
                    std::string lmax = format_constant_bits(max_l, li->bits);
                    code += "\n" + fmt::format(
                        "{} = icmp ugt {} {}, {}", cmp, rty, src, rmax
                    );
                    code += "\n" + fmt::format(
                        "{} = select i1 {}, {} {}, {} {}",
                        res, cmp, lty, lmax, lty, tr
                    );
                } else {
                    int64_t max_l = static_cast<int64_t>(
                        (uint64_t(1) << (li->bits - 1)) - 1
                    );
                    int64_t min_l = -static_cast<int64_t>(
                        uint64_t(1) << (li->bits - 1)
                    );
                    uint64_t rmask = ri->bits >= 64
                        ? ~uint64_t(0)
                        : ((uint64_t(1) << ri->bits) - 1);
                    uint64_t rmax_u = static_cast<uint64_t>(max_l) & rmask;
                    uint64_t rmin_u = static_cast<uint64_t>(min_l) & rmask;
                    std::string rmax = format_constant_bits(rmax_u, ri->bits);
                    std::string rmin = format_constant_bits(rmin_u, ri->bits);
                    std::string lmax = format_constant_bits(
                        static_cast<uint64_t>(max_l), li->bits
                    );
                    std::string lmin = format_constant_bits(
                        static_cast<uint64_t>(min_l), li->bits
                    );
                    auto cmp_hi = new_temp();
                    auto sel_hi = new_temp();
                    auto cmp_lo = new_temp();
                    code += "\n" + fmt::format(
                        "{} = icmp sgt {} {}, {}", cmp_hi, rty, src, rmax
                    );
                    code += "\n" + fmt::format(
                        "{} = select i1 {}, {} {}, {} {}",
                        sel_hi, cmp_hi, lty, lmax, lty, tr
                    );
                    code += "\n" + fmt::format(
                        "{} = icmp slt {} {}, {}", cmp_lo, rty, src, rmin
                    );
                    code += "\n" + fmt::format(
                        "{} = select i1 {}, {} {}, {} {}",
                        res, cmp_lo, lty, lmin, lty, sel_hi
                    );
                }
                std::string conv;
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    conv = generate_memref_store(mem, res, assignment->lhs->type);
                } else {
                    std::string lhs = generate_atom(assignment->lhs);
                    conv = generate_conversion(
                        lhs, assignment->lhs->type, res, assignment->lhs->type
                    );
                }
                return code + "\n" + conv;
            }
            case bimple::operators::clz:
            case bimple::operators::ctz: {
                // 2026-12-25：.CLZ／.CTZ；第二個參數（若有）是零值時的結果。
                auto* ri = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs->type));
                std::string src = generate_atom(assignment->rhs);
                std::string rty = generate_type(assignment->rhs->type);
                bool is_clz = assignment->op == bimple::operators::clz;
                std::string intr = fmt::format(
                    "llvm.{}.i{}", is_clz ? "ctlz" : "cttz", ri->bits
                );
                wyrm_globals::external_decls.emplace(
                    intr,
                    fmt::format("declare {} @{}({}, i1 immarg)", rty, intr, rty)
                );
                auto raw = new_temp();
                std::string code = fmt::format(
                    "{} = call {} @{}({} {}, i1 false)",
                    raw, rty, intr, rty, src
                );
                std::string res = raw;
                if(assignment->has_aux_constant &&
                   assignment->aux_constant != ri->bits) {
                    auto cmp = new_temp();
                    auto sel = new_temp();
                    code += "\n" + fmt::format(
                        "{} = icmp eq {} {}, 0", cmp, rty, src
                    );
                    code += "\n" + fmt::format(
                        "{} = select i1 {}, {} {}, {} {}",
                        sel,
                        cmp,
                        rty,
                        format_constant_bits(assignment->aux_constant, ri->bits),
                        rty,
                        raw
                    );
                    res = sel;
                }
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    return code + "\n" +
                        generate_memref_store(mem, res, assignment->rhs->type);
                }
                std::string lhs = generate_atom(assignment->lhs);
                return code + "\n" +
                    generate_conversion(
                        lhs, assignment->lhs->type, res, assignment->rhs->type
                    );
            }
            case bimple::operators::ffs: {
                // 2026-12-25：.FFS：ffs(0) = 0，其餘為 ctz(x) + 1。
                auto* ri = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs->type));
                std::string src = generate_atom(assignment->rhs);
                std::string rty = generate_type(assignment->rhs->type);
                std::string intr = fmt::format("llvm.cttz.i{}", ri->bits);
                wyrm_globals::external_decls.emplace(
                    intr,
                    fmt::format("declare {} @{}({}, i1 immarg)", rty, intr, rty)
                );
                auto raw = new_temp();
                auto inc = new_temp();
                auto cmp = new_temp();
                auto res = new_temp();
                std::string code = join(
                    {
                        fmt::format(
                            "{} = call {} @{}({} {}, i1 false)",
                            raw, rty, intr, rty, src
                        ),
                        fmt::format("{} = add {} {}, 1", inc, rty, raw),
                        fmt::format("{} = icmp ne {} {}, 0", cmp, rty, src),
                        fmt::format(
                            "{} = select i1 {}, {} {}, {} 0",
                            res, cmp, rty, inc, rty
                        )
                    },
                    '\n'
                );
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    return code + "\n" +
                        generate_memref_store(mem, res, assignment->rhs->type);
                }
                std::string lhs = generate_atom(assignment->lhs);
                return code + "\n" +
                    generate_conversion(
                        lhs, assignment->lhs->type, res, assignment->rhs->type
                    );
            }
            case bimple::operators::alloca: {
                // 2026-12-25：動態 alloca（GCC 的 alloca／__builtin_alloca）。
                // 大小若為 i32 等較窄整數，先零擴展成 i64。
                std::string prefix;
                std::string sz = generate_atom(assignment->rhs);
                std::string szty = generate_type(assignment->rhs->type);
                if(szty != "i64") {
                    auto* ri = bimple::downcast<bimple::integer>(assignment->rhs->type);
                    VERIFY(ri != nullptr, "alloca 大小必須是整數", szty);
                    auto t = new_temp();
                    if(ri->bits < 64) {
                        prefix += fmt::format("{} = zext {} {} to i64\n", t, szty, sz);
                    } else {
                        prefix += fmt::format("{} = trunc {} {} to i64\n", t, szty, sz);
                    }
                    sz = t;
                }
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    auto tmp = new_temp();
                    return prefix +
                        fmt::format("{} = alloca i8, i64 {}, align 16", tmp, sz) + "\n" +
                        generate_memref_store(mem, tmp, assignment->lhs->type);
                }
                std::string lhs = generate_atom(assignment->lhs);
                return prefix +
                    fmt::format("{} = alloca i8, i64 {}, align 16", lhs, sz);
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
        auto* it = bimple::downcast<bimple::integer>(type);
        if(!it) return "";
        return it->is_unsigned ? "" : " nsw";
    }

    std::string generate_llvm_op(bimple::operators op, const std::unique_ptr<bimple::type>& type) {
        if(auto* vec_type = bimple::downcast<bimple::vector_type>(type)) {
            // 2026-12-25：向量位元／算術運算（例如 `vect = vect & { 15, 63 }`）。
            bool is_float =
                bimple::downcast<bimple::real>(vec_type->element_type) != nullptr;
            switch(op) {
                case bimple::operators::bit_and:
                    return "and";
                case bimple::operators::bit_or:
                    return "or";
                case bimple::operators::bit_xor:
                    return "xor";
                case bimple::operators::add:
                    return is_float ? "fadd" : "add";
                case bimple::operators::sub:
                    return is_float ? "fsub" : "sub";
                case bimple::operators::mul:
                    return is_float ? "fmul" : "mul";
                case bimple::operators::rdiv:
                    return "fdiv";
                case bimple::operators::lshift:
                    return "shl";
                case bimple::operators::rshift: {
                    auto* ei = bimple::downcast<bimple::integer>(vec_type->element_type);
                    return (ei && ei->is_unsigned) ? "lshr" : "ashr";
                }
                default:
                    VERIFY(false, "Unhandled vector arithmetic operator", op);
                    __builtin_unreachable();
            }
        }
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

    // 2026-12-25：把整數值轉成指定整數型別，需要的指令附加到 code。
    std::string convert_int_value(
        const std::string& val,
        const std::unique_ptr<bimple::type>& from_type,
        const std::unique_ptr<bimple::type>& to_type,
        std::string& code
    ) {
        auto* fi = bimple::downcast<bimple::integer>(from_type);
        auto* ti = bimple::downcast<bimple::integer>(to_type);
        if(!fi || !ti || fi->bits == ti->bits) return val;
        auto t = new_temp();
        std::string line = fi->bits < ti->bits
            ? fmt::format(
                "{} = {} {} {} to {}",
                t, fi->is_unsigned ? "zext" : "sext",
                generate_type(from_type), val, generate_type(to_type)
            )
            : fmt::format(
                "{} = trunc {} {} to {}",
                t, generate_type(from_type), val, generate_type(to_type)
            );
        if(!code.empty()) code += "\n";
        code += line;
        return t;
    }

    // 2026-12-25：把原子轉成 i64（指標先 ptrtoint），給指標位元運算使用。
    std::string atom_to_i64(
        const std::unique_ptr<bimple::atom>& atom,
        std::string& code
    ) {
        if(is_pointer_type(atom->type)) {
            if(auto* ic = bimple::downcast<bimple::integer_constant>(atom)) {
                return format_constant_bits(ic->value, 64);
            }
            std::string p = generate_pointer_atom(atom);
            auto t = new_temp();
            if(!code.empty()) code += "\n";
            code += fmt::format("{} = ptrtoint ptr {} to i64", t, p);
            return t;
        }
        std::string v = generate_atom(atom);
        std::unique_ptr<bimple::type> i64 = std::make_unique<bimple::integer>(64, false, 64);
        return convert_int_value(v, atom->type, i64, code);
    }

    std::string generate_arithmetic_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：GCC 會對指標產生 BIT_AND_EXPR（例如 `p & -8B`
        // 把指標向下對齊），先 ptrtoint 成 i64 運算，結果再轉回指標。
        if(is_pointer_type(assignment->rhs1->type) ||
           is_pointer_type(assignment->rhs2->type)) {
            VERIFY(
                assignment->op == bimple::operators::bit_and ||
                assignment->op == bimple::operators::bit_or ||
                assignment->op == bimple::operators::bit_xor,
                "指標型別不支援此二元運算",
                assignment->op
            );
            std::string code;
            std::string a = atom_to_i64(assignment->rhs1, code);
            std::string b = atom_to_i64(assignment->rhs2, code);
            std::string op = assignment->op == bimple::operators::bit_and
                ? "and"
                : (assignment->op == bimple::operators::bit_or ? "or" : "xor");
            auto res = new_temp();
            if(!code.empty()) code += "\n";
            code += fmt::format("{} = {} i64 {}, {}", res, op, a, b);
            std::unique_ptr<bimple::type> i64 = std::make_unique<bimple::integer>(64, false, 64);
            if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                code += "\n" + generate_memref_store(mem, res, i64);
            } else {
                std::string lhs = generate_atom(assignment->lhs);
                code += "\n" + generate_conversion(
                    lhs, assignment->lhs->type, res, i64
                );
            }
            return code;
        }
        // simple arithmetic (add, mul, div, ...)
        auto lhs = generate_atom(assignment->lhs);
        auto rhs1 = generate_atom(assignment->rhs1);
        auto rhs2 = generate_atom(assignment->rhs2);
        std::string ty = generate_type(assignment->rhs1->type);
        // 2026-12-25：C 允許移位計數的型別與左運算元不同寬度
        // （例如 ~0UL << (i & 63)、int >> char）。LLVM 要求 shl/lshr/ashr
        // 的兩個運算元同寬，依 clang 的做法把計數 zext 或 trunc 成左運算元寬度。
        if(assignment->op == bimple::operators::lshift ||
           assignment->op == bimple::operators::rshift) {
            // 2026-12-26：向量移位（例如 GCC 自動向量化把 x / 1024 變成
            // `<N x i32> >> 10`）。LLVM 要求兩個運算元同型別，純量移位計數
            // 要先 splat 成向量；元素寬度不同時先做元素轉型。
            if(auto* l_vec = bimple::downcast<bimple::vector_type>(assignment->rhs1->type)) {
                auto* l_elem =
                    VERIFY(bimple::downcast<bimple::integer>(l_vec->element_type));
                std::string code;
                std::string count;
                if(auto* r_vec =
                       bimple::downcast<bimple::vector_type>(assignment->rhs2->type)) {
                    VERIFY(r_vec->length == l_vec->length,
                           "向量移位左右長度不同", l_vec->length, r_vec->length);
                    auto* r_elem =
                        VERIFY(bimple::downcast<bimple::integer>(r_vec->element_type));
                    count = rhs2;
                    if(r_elem->bits != l_elem->bits) {
                        auto tmp = new_temp();
                        code += generate_conversion(
                            tmp, assignment->rhs1->type, rhs2, assignment->rhs2->type
                        ) + "\n";
                        count = tmp;
                    }
                } else {
                    auto* r_int =
                        VERIFY(bimple::downcast<bimple::integer>(assignment->rhs2->type));
                    std::string scalar = rhs2;
                    if(r_int->bits != l_elem->bits) {
                        auto tmp = new_temp();
                        code += generate_conversion(
                            tmp, l_vec->element_type, rhs2, assignment->rhs2->type
                        ) + "\n";
                        scalar = tmp;
                    }
                    std::string ety = generate_type(l_vec->element_type);
                    std::string vty = generate_type(assignment->rhs1->type);
                    std::string mty = fmt::format("<{} x i32>", l_vec->length);
                    auto ins = new_temp();
                    auto spl = new_temp();
                    code += fmt::format(
                        "{} = insertelement {} poison, {} {}, i32 0\n",
                        ins, vty, ety, scalar
                    );
                    code += fmt::format(
                        "{} = shufflevector {} {}, {} poison, {} zeroinitializer\n",
                        spl, vty, ins, vty, mty
                    );
                    count = spl;
                }
                auto res = new_temp();
                code += fmt::format(
                    "{} = {} {} {}, {}",
                    res,
                    generate_llvm_op(assignment->op, assignment->rhs1->type),
                    ty,
                    rhs1,
                    count
                );
                if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                    return code + generate_memref_store(mem, res, assignment->rhs1->type);
                }
                std::string lhs_atom = generate_atom(assignment->lhs);
                return code + generate_conversion(
                    lhs_atom, assignment->lhs->type, res, assignment->rhs1->type
                );
            }
            auto* l_int = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs1->type));
            auto* r_int = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs2->type));
            if(l_int->bits != r_int->bits) {
                auto tmp = new_temp();
                std::string conv = r_int->bits < l_int->bits
                    ? fmt::format(
                        "{} = {} {} {} to {}",
                        tmp,
                        r_int->is_unsigned ? "zext" : "sext",
                        generate_type(assignment->rhs2->type),
                        rhs2,
                        ty
                    )
                    : fmt::format(
                        "{} = trunc {} {} to {}",
                        tmp,
                        generate_type(assignment->rhs2->type),
                        rhs2,
                        ty
                    );
                return conv + "\n" + fmt::format(
                    "{} = {} {} {}, {}",
                    lhs,
                    generate_llvm_op(assignment->op, assignment->rhs1->type),
                    ty,
                    rhs1,
                    tmp
                );
            }
        } else {
            VERIFY(
                *assignment->rhs1->type == *assignment->rhs2->type,
                "二元運算左右運算元型別不符",
                *assignment->rhs1->type,
                *assignment->rhs2->type
            );
        }
        return fmt::format(
            "{} = {} {} {}, {}",
            lhs,
            generate_llvm_op(assignment->op, assignment->rhs1->type),
            ty,
            rhs1,
            rhs2
        );
    }

    // 2026-12-25：把運算結果寫回 lhs（記憶體位置或 SSA 名稱）。
    std::string emit_result_to_lhs(
        const bimple::assignment* assignment,
        const std::string& code,
        const std::string& res,
        const std::unique_ptr<bimple::type>& res_type
    ) {
        std::string tail;
        if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
            tail = generate_memref_store(mem, res, res_type);
        } else if(auto* hr = bimple::downcast<bimple::hard_register>(assignment->lhs)) {
            std::string pre = code;
            std::string val = convert_int_value(
                res, res_type, assignment->lhs->type, pre
            );
            std::string wr = generate_hard_register_write(hr, val);
            tail = pre.empty() ? wr : pre + "\n" + wr;
        } else {
            std::string lhs = generate_atom(assignment->lhs);
            tail = generate_conversion(lhs, assignment->lhs->type, res, res_type);
        }
        return code.empty() ? tail : code + "\n" + tail;
    }

    std::string generate_widen_mult_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：WIDEN_MULT_EXPR：先把兩個運算元依各自 signedness
        // 擴展到結果型別再相乘（tree.def 定義的語意）。
        auto* li = VERIFY(bimple::downcast<bimple::integer>(assignment->lhs->type));
        auto* r1 = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs1->type));
        auto* r2 = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs2->type));
        VERIFY(
            r1->bits < li->bits && r2->bits < li->bits,
            "WIDEN_MULT 運算元不比結果窄",
            r1->bits, r2->bits, li->bits
        );
        std::string code;
        std::string a = convert_int_value(
            generate_atom(assignment->rhs1),
            assignment->rhs1->type,
            assignment->lhs->type,
            code
        );
        std::string b = convert_int_value(
            generate_atom(assignment->rhs2),
            assignment->rhs2->type,
            assignment->lhs->type,
            code
        );
        std::string ty = generate_type(assignment->lhs->type);
        auto res = new_temp();
        if(!code.empty()) code += "\n";
        code += fmt::format("{} = mul {} {}, {}", res, ty, a, b);
        return emit_result_to_lhs(assignment, code, res, assignment->lhs->type);
    }

    std::string generate_mult_highpart_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：MULT_HIGHPART_EXPR：對 N 位元整數型別，回傳 2N 位元乘積的高 N 位。
        // 兩個運算元必須與結果同寬、同 signedness（tree.def 定義）。
        auto* li = VERIFY(bimple::downcast<bimple::integer>(assignment->lhs->type));
        unsigned bits = li->bits;
        std::string code;
        std::string a = convert_int_value(
            generate_atom(assignment->rhs1),
            assignment->rhs1->type,
            assignment->lhs->type,
            code
        );
        std::string b = convert_int_value(
            generate_atom(assignment->rhs2),
            assignment->rhs2->type,
            assignment->lhs->type,
            code
        );
        std::string ty = generate_type(assignment->lhs->type);
        std::string wty = fmt::format("i{}", bits * 2);
        std::string ext = li->is_unsigned ? "zext" : "sext";
        std::string shift = li->is_unsigned ? "lshr" : "ashr";
        std::string ea = new_temp();
        std::string eb = new_temp();
        std::string prod = new_temp();
        std::string hi = new_temp();
        std::string res = new_temp();
        if(!code.empty()) code += "\n";
        code += fmt::format("{} = {} {} {} to {}\n", ea, ext, ty, a, wty);
        code += fmt::format("{} = {} {} {} to {}\n", eb, ext, ty, b, wty);
        code += fmt::format("{} = mul {} {}, {}\n", prod, wty, ea, eb);
        code += fmt::format("{} = {} {} {}, {}\n", hi, shift, wty, prod, bits);
        code += fmt::format("{} = trunc {} {} to {}", res, wty, hi, ty);
        return emit_result_to_lhs(assignment, code, res, assignment->lhs->type);
    }

    std::string generate_rotate_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：ROTATE_EXPR → llvm.fshl／llvm.fshr（移位量自動對寬度取模）。
        auto* li = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs1->type));
        std::string code;
        std::string x = convert_int_value(
            generate_atom(assignment->rhs1),
            assignment->rhs1->type,
            assignment->lhs->type,
            code
        );
        std::string n = convert_int_value(
            generate_atom(assignment->rhs2),
            assignment->rhs2->type,
            assignment->lhs->type,
            code
        );
        std::string ty = generate_type(assignment->lhs->type);
        std::string intr = fmt::format(
            "llvm.{}.i{}",
            assignment->op == bimple::operators::rrotate ? "fshr" : "fshl",
            li->bits
        );
        wyrm_globals::external_decls.emplace(
            intr,
            fmt::format("declare {} @{}({}, {}, {})", ty, intr, ty, ty, ty)
        );
        auto res = new_temp();
        if(!code.empty()) code += "\n";
        code += fmt::format(
            "{} = call {} @{}({} {}, {} {}, {} {})",
            res, ty, intr, ty, x, ty, x, ty, n
        );
        return emit_result_to_lhs(assignment, code, res, assignment->lhs->type);
    }

    std::string generate_divmod_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：.DIVMOD 回傳 complex：實部 = 商，虛部 = 餘數。
        auto* it = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs1->type));
        bool uns = assignment->is_unsigned || it->is_unsigned;
        std::string a = generate_atom(assignment->rhs1);
        std::string b = generate_atom(assignment->rhs2);
        std::string ty = generate_type(assignment->rhs1->type);
        std::string cty = fmt::format("{{ {}, {} }}", ty, ty);
        auto q = new_temp();
        auto r = new_temp();
        auto p1 = new_temp();
        auto p = new_temp();
        std::string code = join(
            {
                fmt::format("{} = {} {} {}, {}", q, uns ? "udiv" : "sdiv", ty, a, b),
                fmt::format("{} = {} {} {}, {}", r, uns ? "urem" : "srem", ty, a, b),
                fmt::format(
                    "{} = insertvalue {} zeroinitializer, {} {}, 0",
                    p1, cty, ty, q
                ),
                fmt::format(
                    "{} = insertvalue {} {}, {} {}, 1",
                    p, cty, p1, ty, r
                )
            },
            '\n'
        );
        return emit_result_to_lhs(assignment, code, p, assignment->lhs->type);
    }

    std::string generate_crc_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：.CRC (crc, data, polynomial)：依 GCC expr.cc 的
        // calculate_table_based_CRC 位元展開，每 byte 做 8 次 CRC 位元步驟。
        auto* li = VERIFY(bimple::downcast<bimple::integer>(assignment->lhs->type));
        unsigned N = li->bits;
        VERIFY(
            N == 8 || N == 16 || N == 32 || N == 64,
            "CRC 結果寬度不支援",
            N
        );
        unsigned dbits = static_cast<unsigned>(assignment->aux_bits);
        VERIFY(
            dbits >= 8 && dbits <= 64 && dbits % 8 == 0,
            "CRC 資料寬度不支援",
            dbits
        );
        std::string ty = generate_type(assignment->lhs->type);
        std::string data_ty = generate_type(assignment->rhs2->type);
        std::string code;
        std::string cur = convert_int_value(
            generate_atom(assignment->rhs1),
            assignment->rhs1->type,
            assignment->lhs->type,
            code
        );
        std::string data = generate_atom(assignment->rhs2);
        std::string poly = format_constant_bits(assignment->aux_constant, N);
        for(unsigned i = 0; i < dbits / 8; i++) {
            unsigned shift = dbits - 8 * (i + 1);
            std::string byte = data;
            if(dbits > 8) {
                if(shift > 0) {
                    auto sh = new_temp();
                    if(!code.empty()) code += "\n";
                    code += fmt::format(
                        "{} = lshr {} {}, {}", sh, data_ty, data, shift
                    );
                    byte = sh;
                }
                auto b8 = new_temp();
                if(!code.empty()) code += "\n";
                code += fmt::format(
                    "{} = trunc {} {} to i8", b8, data_ty, byte
                );
                byte = b8;
            }
            std::string bh = byte;
            if(N > 8) {
                auto e = new_temp();
                if(!code.empty()) code += "\n";
                code += fmt::format("{} = zext i8 {} to {}", e, byte, ty);
                bh = e;
            }
            std::string v;
            if(N > 8) {
                auto sh = new_temp();
                auto v0 = new_temp();
                if(!code.empty()) code += "\n";
                code += fmt::format("{} = shl {} {}, {}", sh, ty, bh, N - 8);
                code += "\n" + fmt::format(
                    "{} = xor {} {}, {}", v0, ty, cur, sh
                );
                v = v0;
            } else {
                auto v0 = new_temp();
                if(!code.empty()) code += "\n";
                code += fmt::format("{} = xor {} {}, {}", v0, ty, cur, bh);
                v = v0;
            }
            for(int bit = 0; bit < 8; bit++) {
                auto cmp = new_temp();
                auto shl = new_temp();
                auto xored = new_temp();
                auto sel = new_temp();
                code += "\n" + fmt::format(
                    "{} = icmp slt {} {}, 0", cmp, ty, v
                );
                code += "\n" + fmt::format(
                    "{} = shl {} {}, 1", shl, ty, v
                );
                code += "\n" + fmt::format(
                    "{} = xor {} {}, {}", xored, ty, shl, poly
                );
                code += "\n" + fmt::format(
                    "{} = select i1 {}, {} {}, {} {}",
                    sel, cmp, ty, xored, ty, shl
                );
                v = sel;
            }
            cur = v;
        }
        return emit_result_to_lhs(assignment, code, cur, assignment->lhs->type);
    }

    std::string generate_sat_addsub_assignment(
        const bimple::binary_assignment* assignment
    ) {
        // 2026-12-25：.SAT_ADD／.SAT_SUB → llvm.{u,s}{add,sub}.sat。
        auto* it = VERIFY(bimple::downcast<bimple::integer>(assignment->rhs1->type));
        bool uns = assignment->is_unsigned || it->is_unsigned;
        std::string ty = generate_type(assignment->lhs->type);
        std::string op = assignment->op == bimple::operators::sat_add
            ? "add" : "sub";
        std::string intr = fmt::format(
            "llvm.{}{}.sat.{}", uns ? "u" : "s", op, ty
        );
        wyrm_globals::external_decls.emplace(
            intr,
            fmt::format("declare {} @{}({}, {})", ty, intr, ty, ty)
        );
        std::string a = generate_atom(assignment->rhs1);
        std::string b = generate_atom(assignment->rhs2);
        auto res = new_temp();
        std::string code = fmt::format(
            "{} = call {} @{}({} {}, {} {})",
            res, ty, intr, ty, a, ty, b
        );
        return emit_result_to_lhs(assignment, code, res, assignment->lhs->type);
    }

    std::string generate_pointer_diff_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：GIMPLE 的 POINTER_DIFF_EXPR（指標相減）回傳整數差，
        // 以 ptrtoint 後相減實作。
        std::string p1 = generate_pointer_atom(assignment->rhs1);
        std::string p2 = generate_pointer_atom(assignment->rhs2);
        auto a = new_temp();
        auto b = new_temp();
        auto diff = new_temp();
        std::string code = fmt::format(
            "{} = ptrtoint ptr {} to i64\n{} = ptrtoint ptr {} to i64\n{} = sub nsw i64 {}, {}",
            a, p1, b, p2, diff, a, b
        );
        std::unique_ptr<bimple::type> i64 = std::make_unique<bimple::integer>(64, false, 64);
        if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
            code += "\n" + generate_memref_store(mem, diff, i64);
        } else {
            std::string lhs = generate_atom(assignment->lhs);
            code += "\n" + generate_conversion(lhs, assignment->lhs->type, diff, i64);
        }
        return code;
    }

    std::string generate_overflow_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：GCC 的 .ADD_OVERFLOW／.SUB_OVERFLOW／.MUL_OVERFLOW → LLVM 溢位內建。
        // 運算結果的型別與 signedness 由 lhs 的 complex 元素型別決定
        // （見 GCC expand_arith_overflow）；左右運算元先依各自 signedness
        // 轉成該型別，再呼叫 intrinsic。
        auto* lct = VERIFY(bimple::downcast<bimple::complex_type>(assignment->lhs->type));
        auto* lei = VERIFY(bimple::downcast<bimple::integer>(lct->element_type));
        std::string ty = generate_type(lct->element_type);
        std::string op = assignment->op == bimple::operators::add_overflow
            ? "add" : (assignment->op == bimple::operators::sub_overflow ? "sub" : "mul");
        std::string prefix = lei->is_unsigned ? "u" : "s";
        std::string intr = fmt::format("llvm.{}{}.with.overflow.{}", prefix, op, ty);
        std::string retty = fmt::format("{{ {}, i1 }}", ty);
        wyrm_globals::external_decls.emplace(
            intr,
            fmt::format("declare {} @{}({}, {})", retty, intr, ty, ty)
        );
        std::string code;
        std::string a = convert_int_value(
            generate_atom(assignment->rhs1),
            assignment->rhs1->type,
            lct->element_type,
            code
        );
        std::string b = convert_int_value(
            generate_atom(assignment->rhs2),
            assignment->rhs2->type,
            lct->element_type,
            code
        );
        auto res = new_temp();
        if(!code.empty()) code += "\n";
        code += fmt::format(
            "{} = call {} @{}({} {}, {} {})",
            res, retty, intr, ty, a, ty, b
        );
        // 2026-12-25：bimple 的 complex_type 一律是 { iN, iN }，
        // 把 intrinsic 的 { iN, i1 } 轉成 { iN, iN }（溢位旗標 zext）。
        std::string complex_ty = fmt::format("{{ {}, {} }}", ty, ty);
        auto val_part = new_temp();
        auto ov_part = new_temp();
        auto ov_ext = new_temp();
        auto packed1 = new_temp();
        auto packed = new_temp();
        code += "\n" + fmt::format(
            "{} = extractvalue {} {}, 0", val_part, retty, res
        );
        code += "\n" + fmt::format(
            "{} = extractvalue {} {}, 1", ov_part, retty, res
        );
        code += "\n" + fmt::format(
            "{} = zext i1 {} to {}", ov_ext, ov_part, ty
        );
        code += "\n" + fmt::format(
            "{} = insertvalue {} zeroinitializer, {} {}, 0",
            packed1, complex_ty, ty, val_part
        );
        code += "\n" + fmt::format(
            "{} = insertvalue {} {}, {} {}, 1",
            packed, complex_ty, packed1, ty, ov_ext
        );
        if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
            return code + "\n" +
                generate_memref_store(mem, packed, assignment->lhs->type);
        }
        std::string lhs = generate_atom(assignment->lhs);
        return code + "\n" +
            generate_conversion(lhs, assignment->lhs->type, packed, assignment->lhs->type);
    }

    std::string generate_complex_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：COMPLEX_EXPR (實部, 虛部) → { iN, iN }。
        auto* cty = VERIFY(bimple::downcast<bimple::complex_type>(assignment->lhs->type));
        std::string ety = generate_type(cty->element_type);
        std::string cty_s = fmt::format("{{ {}, {} }}", ety, ety);
        std::string code;
        std::string a = convert_int_value(
            generate_atom(assignment->rhs1),
            assignment->rhs1->type,
            cty->element_type,
            code
        );
        std::string b = convert_int_value(
            generate_atom(assignment->rhs2),
            assignment->rhs2->type,
            cty->element_type,
            code
        );
        auto p1 = new_temp();
        auto p = new_temp();
        if(!code.empty()) code += "\n";
        code += fmt::format(
            "{} = insertvalue {} zeroinitializer, {} {}, 0",
            p1, cty_s, ety, a
        );
        code += "\n" + fmt::format(
            "{} = insertvalue {} {}, {} {}, 1",
            p, cty_s, p1, ety, b
        );
        return emit_result_to_lhs(assignment, code, p, assignment->lhs->type);
    }

    std::string generate_uaddc_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：.UADDC／.USUBC (a, b, carry_in)：
        // 實部 = a ± b ± carry_in，虛部 = 進位／借位（0 或 1）。
        auto* cty = VERIFY(bimple::downcast<bimple::complex_type>(assignment->lhs->type));
        VERIFY(assignment->rhs3 != nullptr, "UADDC／USUBC 缺少第三運算元");
        std::string ety = generate_type(cty->element_type);
        std::string cty_s = fmt::format("{{ {}, {} }}", ety, ety);
        std::string code;
        std::string a = convert_int_value(
            generate_atom(assignment->rhs1),
            assignment->rhs1->type,
            cty->element_type,
            code
        );
        std::string b = convert_int_value(
            generate_atom(assignment->rhs2),
            assignment->rhs2->type,
            cty->element_type,
            code
        );
        std::string c = convert_int_value(
            generate_atom(assignment->rhs3),
            assignment->rhs3->type,
            cty->element_type,
            code
        );
        std::string op = assignment->op == bimple::operators::uaddc
            ? "uadd" : "usub";
        std::string intr = fmt::format("llvm.{}.with.overflow.{}", op, ety);
        std::string retty = fmt::format("{{ {}, i1 }}", ety);
        wyrm_globals::external_decls.emplace(
            intr,
            fmt::format("declare {} @{}({}, {})", retty, intr, ety, ety)
        );
        auto res1 = new_temp();
        auto s1 = new_temp();
        auto c1 = new_temp();
        auto res2 = new_temp();
        auto s2 = new_temp();
        auto c2 = new_temp();
        auto cy = new_temp();
        auto cy_ext = new_temp();
        auto p1 = new_temp();
        auto p = new_temp();
        if(!code.empty()) code += "\n";
        code += fmt::format(
            "{} = call {} @{}({} {}, {} {})",
            res1, retty, intr, ety, a, ety, b
        );
        code += "\n" + fmt::format(
            "{} = extractvalue {} {}, 0", s1, retty, res1
        );
        code += "\n" + fmt::format(
            "{} = extractvalue {} {}, 1", c1, retty, res1
        );
        code += "\n" + fmt::format(
            "{} = call {} @{}({} {}, {} {})",
            res2, retty, intr, ety, s1, ety, c
        );
        code += "\n" + fmt::format(
            "{} = extractvalue {} {}, 0", s2, retty, res2
        );
        code += "\n" + fmt::format(
            "{} = extractvalue {} {}, 1", c2, retty, res2
        );
        code += "\n" + fmt::format(
            "{} = or i1 {}, {}", cy, c1, c2
        );
        code += "\n" + fmt::format(
            "{} = zext i1 {} to {}", cy_ext, cy, ety
        );
        code += "\n" + fmt::format(
            "{} = insertvalue {} zeroinitializer, {} {}, 0",
            p1, cty_s, ety, s2
        );
        code += "\n" + fmt::format(
            "{} = insertvalue {} {}, {} {}, 1",
            p, cty_s, p1, ety, cy_ext
        );
        return emit_result_to_lhs(assignment, code, p, assignment->lhs->type);
    }

    std::string generate_minmax_assignment(const bimple::binary_assignment* assignment) {
        std::string a = is_pointer_type(assignment->rhs1->type)
            ? generate_pointer_atom(assignment->rhs1) : generate_atom(assignment->rhs1);
        std::string b = is_pointer_type(assignment->rhs2->type)
            ? generate_pointer_atom(assignment->rhs2) : generate_atom(assignment->rhs2);
        std::string ty = generate_type(assignment->rhs1->type);
        bool is_min = assignment->op == bimple::operators::min;
        auto cmp = new_temp();
        std::string cmp_line;
        if(auto* it = bimple::downcast<bimple::integer>(assignment->rhs1->type)) {
            std::string pred = it->is_unsigned
                ? (is_min ? "ult" : "ugt")
                : (is_min ? "slt" : "sgt");
            cmp_line = fmt::format("{} = icmp {} {} {}, {}", cmp, pred, ty, a, b);
        } else if(bimple::downcast<bimple::real>(assignment->rhs1->type)) {
            std::string pred = is_min ? "olt" : "ogt";
            cmp_line = fmt::format("{} = fcmp {} {} {}, {}", cmp, pred, ty, a, b);
        } else if(bimple::downcast<bimple::pointer>(assignment->rhs1->type)) {
            // 2026-12-25：指標 MIN／MAX（例如核心的 MIN(ptr, ptr)）以無號位址比較。
            std::string pred = is_min ? "ult" : "ugt";
            cmp_line = fmt::format("{} = icmp {} ptr {}, {}", cmp, pred, a, b);
        } else {
            VERIFY(false, "MIN／MAX 不支援此型別", assignment->rhs1->type->tag);
            __builtin_unreachable();
        }
        auto res = new_temp();
        std::string code = join({
            cmp_line,
            fmt::format("{} = select i1 {}, {} {}, {} {}", res, cmp, ty, a, ty, b)
        }, '\n');
        if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
            return code + "\n" + generate_memref_store(mem, res, assignment->rhs1->type);
        }
        std::string lhs = generate_atom(assignment->lhs);
        return code + "\n" +
            generate_conversion(lhs, assignment->lhs->type, res, assignment->rhs1->type);
    }

    std::string generate_spaceship_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：GCC 的 .SPACESHIP (a, b, hint)：回傳 -1（a < b）、
        // 0（a == b）、1（a > b）；浮點數的 unordered（NaN）為 2。
        std::string a = generate_atom(assignment->rhs1);
        std::string b = generate_atom(assignment->rhs2);
        std::string ty = generate_type(assignment->rhs1->type);
        std::string rty = generate_type(assignment->lhs->type);
        VERIFY(bimple::downcast<bimple::integer>(assignment->lhs->type) != nullptr,
               "SPACESHIP 的結果型別必須是整數", *assignment->lhs->type);
        std::string gt = new_temp();
        std::string lt = new_temp();
        std::string res = new_temp();
        std::string code;
        if(auto* it = bimple::downcast<bimple::integer>(assignment->rhs1->type)) {
            std::string gt_v = new_temp();
            std::string lt_v = new_temp();
            code = join({
                fmt::format(
                    "{} = icmp {} {} {}, {}",
                    gt, it->is_unsigned ? "ugt" : "sgt", ty, a, b
                ),
                fmt::format(
                    "{} = icmp {} {} {}, {}",
                    lt, it->is_unsigned ? "ult" : "slt", ty, a, b
                ),
                fmt::format("{} = zext i1 {} to {}", gt_v, gt, rty),
                fmt::format("{} = zext i1 {} to {}", lt_v, lt, rty),
                fmt::format("{} = sub {} {}, {}", res, rty, gt_v, lt_v),
            }, '\n');
        } else if(bimple::downcast<bimple::real>(assignment->rhs1->type)) {
            std::string uno = new_temp();
            std::string r_gt = new_temp();
            std::string r_lt = new_temp();
            code = join({
                fmt::format("{} = fcmp ogt {} {}, {}", gt, ty, a, b),
                fmt::format("{} = fcmp olt {} {}, {}", lt, ty, a, b),
                fmt::format("{} = fcmp uno {} {}, {}", uno, ty, a, b),
                fmt::format(
                    "{} = select i1 {}, {} 1, {} 0", r_gt, gt, rty, rty
                ),
                fmt::format(
                    "{} = select i1 {}, {} -1, {} {}", r_lt, lt, rty, rty, r_gt
                ),
                fmt::format(
                    "{} = select i1 {}, {} 2, {} {}", res, uno, rty, rty, r_lt
                ),
            }, '\n');
        } else {
            VERIFY(false, "SPACESHIP 不支援此型別", assignment->rhs1->type->tag);
            __builtin_unreachable();
        }
        return emit_result_to_lhs(assignment, code, res, assignment->lhs->type);
    }

    std::string generate_ternary_assignment(const bimple::ternary_assignment* assignment) {
        // 2026-12-26：VEC_PERM_EXPR → LLVM shufflevector。GCC 的遮罩元素是
        // 串接兩個輸入向量的索引（0..2N-1），與 LLVM shufflevector 相同。
        // GCC 的遮罩型別通常是 <N x i64>，LLVM 要求 <K x i32>。
        if(assignment->op == bimple::operators::vec_perm) {
            VERIFY(bimple::downcast<bimple::vector_type>(assignment->cond->type));
            std::string aty = generate_type(assignment->cond->type);
            std::string a = generate_atom(assignment->cond);
            std::string b = generate_atom(assignment->true_value);
            std::string pre;
            if(*assignment->cond->type != *assignment->true_value->type) {
                VERIFY(assignment->cond->type->size == assignment->true_value->type->size,
                       "VEC_PERM_EXPR 兩輸入向量大小不同",
                       assignment->cond->type->size,
                       assignment->true_value->type->size);
                auto bt = new_temp();
                pre = generate_reinterpret(
                          bt,
                          generate_type(assignment->true_value->type),
                          b,
                          aty
                      ) +
                      "\n";
                b = bt;
            }
            auto* mask_vc =
                VERIFY(bimple::downcast<bimple::vector_constant>(assignment->false_value));
            std::string mask = "<";
            for(std::size_t i = 0; i < mask_vc->elements.size(); i++) {
                auto* ic =
                    VERIFY(bimple::downcast<bimple::integer_constant>(mask_vc->elements[i]));
                if(i) mask += ", ";
                int64_t v = static_cast<int64_t>(ic->value);
                // 負值在 GCC 表示未定義的 lane；LLVM 不接受負索引，改用 0。
                if(v < 0) v = 0;
                mask += fmt::format("i32 {}", v);
            }
            mask += ">";
            std::string mask_ty = fmt::format("<{} x i32>", mask_vc->elements.size());
            auto res = new_temp();
            std::string code = pre + fmt::format(
                "{} = shufflevector {} {}, {} {}, {} {}",
                res,
                aty,
                a,
                aty,
                b,
                mask_ty,
                mask
            );
            if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
                return code + "\n" +
                    generate_memref_store(mem, res, assignment->cond->type);
            }
            std::string lhs = generate_atom(assignment->lhs);
            return code + "\n" +
                generate_conversion(lhs, assignment->lhs->type, res, assignment->cond->type);
        }
        std::string cond_val;
        if(assignment->cond_is_comparison) {
            auto cmp = new_temp();
            if(is_pointer_type(assignment->cond->type)) {
                std::string pred;
                switch(assignment->cond_op) {
                    case bimple::operators::eq: pred = "eq"; break;
                    case bimple::operators::neq: pred = "ne"; break;
                    case bimple::operators::lt: pred = "ult"; break;
                    case bimple::operators::gt: pred = "ugt"; break;
                    case bimple::operators::lteq: pred = "ule"; break;
                    case bimple::operators::gteq: pred = "uge"; break;
                    default: VERIFY(false, "不支援的指標比較運算子", assignment->cond_op);
                }
                pending.push_back(fmt::format(
                    "{} = icmp {} ptr {}, {}",
                    cmp, pred,
                    generate_pointer_atom(assignment->cond),
                    generate_pointer_atom(assignment->cond_rhs)
                ));
            } else {
                pending.push_back(fmt::format(
                    "{} = {} {} {} {}, {}",
                    cmp,
                    assignment->cond->type->tag == bimple::type_tag::integer ? "icmp" : "fcmp",
                    generate_llvm_boolean_op(assignment->cond_op, assignment->cond->type),
                    generate_type(assignment->cond->type),
                    generate_atom(assignment->cond),
                    generate_atom(assignment->cond_rhs)
                ));
            }
            cond_val = cmp;
        } else {
            cond_val = is_pointer_type(assignment->cond->type)
                ? generate_pointer_atom(assignment->cond)
                : generate_atom(assignment->cond);
            if(auto* it = bimple::downcast<bimple::integer>(assignment->cond->type)) {
                if(it->bits > 1) {
                    auto t = new_temp();
                    pending.push_back(fmt::format(
                        "{} = icmp ne {} {}, 0",
                        t, generate_type(assignment->cond->type), cond_val
                    ));
                    cond_val = t;
                }
            } else if(bimple::downcast<bimple::pointer>(assignment->cond->type)) {
                auto t = new_temp();
                pending.push_back(fmt::format("{} = icmp ne ptr {}, null", t, cond_val));
                cond_val = t;
            } else {
                auto t = new_temp();
                pending.push_back(fmt::format(
                    "{} = fcmp une {} {}, 0.0",
                    t, generate_type(assignment->cond->type), cond_val
                ));
                cond_val = t;
            }
        }
        std::string ty = generate_type(assignment->true_value->type);
        std::string tv = is_pointer_type(assignment->true_value->type)
            ? generate_pointer_atom(assignment->true_value)
            : generate_atom(assignment->true_value);
        std::string fv = is_pointer_type(assignment->false_value->type)
            ? generate_pointer_atom(assignment->false_value)
            : generate_atom(assignment->false_value);
        auto res = new_temp();
        std::string code = fmt::format(
            "{} = select i1 {}, {} {}, {} {}",
            res, cond_val, ty, tv, ty, fv
        );
        if(auto* mem = bimple::downcast<bimple::mem_ref>(assignment->lhs)) {
            return code + "\n" +
                generate_memref_store(mem, res, assignment->true_value->type);
        }
        std::string lhs = generate_atom(assignment->lhs);
        return code + "\n" +
            generate_conversion(lhs, assignment->lhs->type, res, assignment->true_value->type);
    }

    std::string generate_boolean_assignment(const bimple::binary_assignment* assignment) {
        // 2026-12-25：指標比較允許不同 pointee 型別（opaque pointer）。
        VERIFY(
            assignment->rhs1->type->tag == assignment->rhs2->type->tag,
            "比較運算左右運算元型別種類不符",
            *assignment->rhs1->type,
            *assignment->rhs2->type
        );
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
            case bimple::operators::widen_mult:
                return generate_widen_mult_assignment(assignment);
            case bimple::operators::mult_highpart:
                return generate_mult_highpart_assignment(assignment);
            case bimple::operators::rrotate:
            case bimple::operators::lrotate:
                return generate_rotate_assignment(assignment);
            case bimple::operators::divmod:
                return generate_divmod_assignment(assignment);
            case bimple::operators::crc:
                return generate_crc_assignment(assignment);
            case bimple::operators::sat_add:
            case bimple::operators::sat_sub:
                return generate_sat_addsub_assignment(assignment);
            case bimple::operators::pointer_add:
                return generate_pointer_arithmetic_assignment(assignment);
            case bimple::operators::pointer_diff:
                return generate_pointer_diff_assignment(assignment);
            case bimple::operators::min:
            case bimple::operators::max:
                return generate_minmax_assignment(assignment);
            case bimple::operators::add_overflow:
            case bimple::operators::sub_overflow:
            case bimple::operators::mul_overflow:
                return generate_overflow_assignment(assignment);
            case bimple::operators::complex:
                return generate_complex_assignment(assignment);
            case bimple::operators::uaddc:
            case bimple::operators::usubc:
                return generate_uaddc_assignment(assignment);
            case bimple::operators::spaceship:
                return generate_spaceship_assignment(assignment);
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
        // 2026-12-25：指標比較允許不同 pointee 型別（例如 void* 與 struct*、
        // 或 NULL），LLVM opaque pointer 都當成 ptr；只要求種類一致。
        VERIFY(
            cond->lhs->type->tag == cond->rhs->type->tag,
            "條件比較兩側型別種類不符",
            *cond->lhs->type,
            *cond->rhs->type
        );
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

    // 2026-12-25：GCC asm 模板 → LLVM inline asm 模板。
    // GCC 的 GIMPLE asm 字串中，具名運算元 `%[name]` 會被改成 `%[N]`
    // （N 是輸出在前、輸入在後的運算元編號），例如核心常見的
    // `%[new]`／`%[ptr]`；另外也保留對名稱的直接查表以防萬一。
    std::string translate_asm_template(const bimple::asm_stmt* a) {
        const std::string& tpl = a->template_str;
        std::unordered_map<std::string, std::string> names;
        std::unordered_map<size_t, std::string> constraints;
        size_t idx = 0;
        for(const auto& o : a->outputs) {
            if(!o.name.empty()) names.emplace(o.name, std::to_string(idx));
            constraints[idx] = o.constraint;
            idx++;
        }
        for(const auto& in : a->inputs) {
            if(!in.name.empty()) names.emplace(in.name, std::to_string(idx));
            constraints[idx] = in.constraint;
            idx++;
        }
        auto is_mask_operand = [&](const std::string& num) -> bool {
            size_t n = 0;
            for(char ch : num) n = n * 10 + size_t(ch - '0');
            auto it = constraints.find(n);
            // GCC 16 的 AVX-512 intrinsic 展開會產生 %k1 形式的 opmask
            // 運算元（constraint "k"／"Yk"）。LLVM 的 ${1:k} 是 SImode 暫存器
            // 修飾子，不能用在 opmask 上；對 k／Yk 約束的運算元直接輸出 $N，
            // LLVM 會依 k／^Yk 約束印出 %k1（在 {%...} 內則成 {%k1}）。
            return it != constraints.end() && it->second.find('k') != std::string::npos;
        };
        // GCC 16 的 AVX-512 內建展開會把 opmask 寫成 ${N:k} 或 %kN；
        // 兩者對 LLVM 都必須變成 $N（由 k／^Yk 約束印出 %k1）。
        bool avx512_tpl = tpl.find("zmm") != std::string::npos ||
                          tpl.find("vpcmp") != std::string::npos ||
                          tpl.find("{%") != std::string::npos;
        std::string out;
        for(size_t i = 0; i < tpl.size(); i++) {
            char c = tpl[i];
            if(c == '$') {
                if(i + 1 < tpl.size() && tpl[i + 1] == '{') {
                    size_t close = tpl.find('}', i + 2);
                    if(close != std::string::npos) {
                        std::string inner = tpl.substr(i + 2, close - (i + 2));
                        auto colon = inner.find(":k");
                        if(colon != std::string::npos && colon > 0) {
                            std::string num = inner.substr(0, colon);
                            bool digits = true;
                            for(char ch : num) if(ch < '0' || ch > '9') digits = false;
                            if(digits) {
                                out += (num.size() == 1) ? "$" + num : "${" + num + "}";
                                i = close;
                                continue;
                            }
                        }
                    }
                }
                out += "$$";
            } else if(c == '%') {
                VERIFY(i + 1 < tpl.size(), "asm 模板以單獨的 % 結尾");
                char n = tpl[i + 1];
                if(n == '%') {
                    out += '%';
                    i++;
                } else if(n == '=') {
                    out += "${:uid}";
                    i++;
                } else {
                    std::string mod;
                    size_t pos = i + 1;
                    // GCC 的運算元修飾子：%a0、%c0、%l1、%q[var]...
                    // 單一英文字母且後面緊接編號或 [name] 就視為修飾子，原樣轉給 LLVM
                    // （LLVM 若不支援會在編譯時明確報錯）。
                    if(n >= 'a' && n <= 'z' || n >= 'A' && n <= 'Z') {
                        char n2 = (pos + 1 < tpl.size()) ? tpl[pos + 1] : ' ';
                        if((n2 >= '0' && n2 <= '9') || n2 == '[') {
                            mod = std::string(1, n);
                            pos++;
                        }
                    }
                    bool valid = false;
                    std::string num;
                    if(pos < tpl.size() && tpl[pos] >= '0' && tpl[pos] <= '9') {
                        size_t j = pos;
                        while(j < tpl.size() && tpl[j] >= '0' && tpl[j] <= '9') j++;
                        num = tpl.substr(pos, j - pos);
                        pos = j;
                        valid = true;
                    } else if(pos < tpl.size() && tpl[pos] == '[') {
                        size_t j = tpl.find(']', pos + 1);
                        VERIFY(j != std::string::npos, "asm 模板的 %[ 缺少對應的 ]");
                        std::string inner = tpl.substr(pos + 1, j - (pos + 1));
                        VERIFY(!inner.empty(), "asm 模板的 %[] 是空的");
                        bool all_digits = true;
                        for(char ch : inner) {
                            if(ch < '0' || ch > '9') { all_digits = false; break; }
                        }
                        if(all_digits) {
                            num = inner;
                        } else {
                            auto it = names.find(inner);
                            VERIFY(it != names.end(), "asm 模板參考到不存在的具名運算元", inner);
                            num = it->second;
                        }
                        pos = j + 1;
                        valid = true;
                    }
                    if(!valid) {
                        // 例如 %al、%eax、%cr0：這些是字面暫存器名稱，
                        // 不是 GCC 運算元參考；保留 % 字元給 LLVM（AT&T 語法）。
                        VERIFY(mod.empty(), "asm 模板含尚未支援的 GCC modifier",
                               mod.empty() ? std::string("%") + n : "%" + mod + n);
                        out += '%';
                        continue;
                    }
                    if(mod.empty() || (mod == "k" && (is_mask_operand(num) || avx512_tpl))) {
                        if(num.size() == 1) out += "$" + num;
                        else out += "${" + num + "}";
                    } else {
                        out += "${" + num + ":" + mod + "}";
                    }
                    i = pos - 1;
                }
            } else {
                out += c;
            }
        }
        return out;
    }

    // 2026-12-25：GCC constraint → LLVM inline asm constraint。
    // 對照 clang 的 X86TargetInfo::convertConstraint()、
    // TargetInfo::simplifyConstraint() 與 validateOutputConstraint()。
    std::string translate_asm_constraint(const std::string& raw, char* leading = nullptr) {
        std::string out;
        size_t i = 0;
        if(leading && !raw.empty() && (raw[0] == '=' || raw[0] == '+')) {
            *leading = raw[0];
            i = 1;
        }
        auto is_alnum = [] (char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                   (c >= 'A' && c <= 'Z') || c == '_';
        };
        for(; i < raw.size(); i++) {
            char c = raw[i];
            switch(c) {
                case '@': {
                    size_t k = i + 1;
                    while(k < raw.size() && is_alnum(raw[k])) k++;
                    if(k > i + 1) {
                        out += "{" + raw.substr(i, k - i) + "}";
                        i = k - 1;
                    } else {
                        out += c;
                    }
                    break;
                }
                case 'a': out += "{ax}"; break;
                case 'b': out += "{bx}"; break;
                case 'c': out += "{cx}"; break;
                case 'd': out += "{dx}"; break;
                case 'S': out += "{si}"; break;
                case 'D': out += "{di}"; break;
                case 't': out += "{st}"; break;
                case 'u': out += "{st(1)}"; break;
                case 'W':
                    if(i + 1 < raw.size() && raw[i + 1] == 's') {
                        out += "^Ws";
                        i++;
                    } else {
                        out += c;
                    }
                    break;
                case 'Y':
                case 'j': {
                    bool two = false;
                    if(i + 1 < raw.size()) {
                        char n = raw[i + 1];
                        if(c == 'Y' && (n == 'z' || n == '2' || n == 't' ||
                                         n == 'i' || n == 'm' || n == 'k')) two = true;
                        if(c == 'j' && (n == 'r' || n == 'R')) two = true;
                    }
                    if(two) {
                        out += '^';
                        out += c;
                        out += raw[i + 1];
                        i++;
                    } else {
                        out += c;
                    }
                    break;
                }
                case 'g': out += "imr"; break;
                case ',': out += "|"; break;
                case '*':
                case '?':
                case '!':
                case '+':
                case '=':
                    break;
                case '#':
                    while(i + 1 < raw.size() && raw[i + 1] != ',') i++;
                    break;
                case '&':
                case '%':
                    out += c;
                    while(i + 1 < raw.size() && raw[i + 1] == c) i++;
                    break;
                default:
                    out += c;
                    break;
            }
        }
        return out;
    }

    // 2026-12-25：是否允許記憶體運算元（clang X86 validateAsmConstraint）。
    bool asm_constraint_allows_memory(const std::string& raw) {
        for(char c : raw) {
            if(c == 'm' || c == 'o' || c == 'V' || c == '<' || c == '>' ||
               c == 'g' || c == 'X') {
                return true;
            }
        }
        return false;
    }

    // 2026-12-25：是否允許暫存器運算元。
    bool asm_constraint_allows_register(const std::string& raw) {
        for(char c : raw) {
            switch(c) {
                case 'r':
                case 'g':
                case 'X':
                case 'a':
                case 'b':
                case 'c':
                case 'd':
                case 'S':
                case 'D':
                case 'A':
                case 't':
                case 'u':
                case 'q':
                case 'y':
                case 'v':
                case 'x':
                case 'k':
                case 'Q':
                case 'R':
                case 'l':
                case 'f':
                case 'W':
                case 'Y':
                case 'j':
                    return true;
                default:
                    break;
            }
        }
        return false;
    }

    // 2026-12-25：取得 asm 記憶體運算元的位址（指令放進 pending，
    // 於本述句之前輸出）。
    std::string generate_asm_operand_address(const std::unique_ptr<bimple::atom>& atom) {
        if(auto* m = bimple::downcast<bimple::mem_ref>(atom)) {
            std::string addr;
            std::string code = generate_memref_addr(m, &addr);
            size_t start = 0;
            while(start < code.size()) {
                size_t end = code.find('\n', start);
                if(end == std::string::npos) {
                    pending.push_back(code.substr(start));
                    break;
                }
                pending.push_back(code.substr(start, end - start));
                start = end + 1;
            }
            return addr;
        }
        if(bimple::downcast<bimple::variable>(atom)) {
            // SSA 值沒有固定位址：放到函式入口的 alloca 再把位址交給 asm。
            std::string tmp = new_temp();
            std::string ty = generate_type(atom->type);
            allocas.push_back(fmt::format("{} = alloca {}, align 16", tmp, ty));
            pending.push_back(fmt::format("store {} {}, ptr {}", ty, generate_atom(atom), tmp));
            return tmp;
        }
        if(bimple::downcast<bimple::local_addr>(atom) ||
           bimple::downcast<bimple::addr_expr>(atom) ||
           bimple::downcast<bimple::pointer_offset>(atom)) {
            return generate_atom(atom);
        }
        if(is_pointer_type(atom->type)) {
            return generate_pointer_atom(atom);
        }
        VERIFY(false, "asm 記憶體運算元無法取得位址", atom->tag);
        __builtin_unreachable();
    }

    // 2026-12-25：GIMPLE_ASM → LLVM inline asm。
    static long long asm_edge_key(int src, int dst) {
        return (static_cast<long long>(src) << 32) |
               static_cast<unsigned int>(dst);
    }

    // 2026-12-26：掃描函式內所有 asm goto，預先配置：
    //  - 每個變數輸出的 alloca（trampoline 寫、使用端讀）
    //  - 每條邊（fallthrough 與每個 label）的 trampoline 標籤
    void prepare_asm_goto(const bimple::function& fn) {
        asm_trampolines.clear();
        asm_tramp_by_edge.clear();
        asm_block_labels.clear();
        asm_output_slots.clear();
        asm_stmt_bb.clear();
        bb_prelude.clear();
        for(const auto& bb : fn.basic_blocks) {
            if(bb.statements.empty()) continue;
            auto* as = bimple::downcast<bimple::asm_stmt>(bb.statements.back());
            if(!as || !as->is_goto) continue;
            asm_stmt_bb[as] = bb.index;
            if(as->outputs.empty()) continue;
            for(const auto& o : as->outputs) {
                if(bimple::downcast<bimple::mem_ref>(o.value)) continue;
                if(bimple::downcast<bimple::hard_register>(o.value)) continue;
                auto* var = bimple::downcast<bimple::variable>(o.value);
                if(!var) continue;
                if(asm_output_slots.contains(var->name)) continue;
                auto slot = new_temp();
                std::string ty = generate_type(var->type);
                allocas.push_back(fmt::format(
                    "{} = alloca {}, align 16", slot, ty
                ));
                asm_output_slots[var->name] = { slot, ty };
            }
            std::vector<int> targets;
            targets.push_back(as->fallthrough_target);
            for(int t : as->label_targets) targets.push_back(t);
            int k = 0;
            for(int target : targets) {
                std::string label = fmt::format("asmbb{}_{}", bb.index, k++);
                asm_trampolines[label].target_bb = target;
                asm_tramp_by_edge[asm_edge_key(bb.index, target)].push_back(label);
                asm_block_labels[bb.index].push_back(label);
            }
        }
    }

    // 2026-12-26：把一個多行字串拆成數行，放入向量。
    static void append_lines(std::vector<std::string>& dst, const std::string& code) {
        std::size_t start = 0;
        while(start <= code.size()) {
            std::size_t end = code.find('\n', start);
            if(end == std::string::npos) {
                if(start < code.size()) dst.push_back(code.substr(start));
                break;
            }
            dst.push_back(code.substr(start, end - start));
            start = end + 1;
        }
    }

    // 2026-12-26：inline asm 的直接暫存器運算元若型別是聚合（struct／union 在
    // LLVM IR 以 [N x i8] 表示、complex 以 { ... } 表示），LLVM 後端會報
    // "Unsupported asm: input constraint with a matching output constraint of
    // incompatible type!"。clang 的做法是把這類運算元轉成同大小的整數
    // （例如 8 位元組的 pmd_t → i64），所以這裡也改用整數型別，值再經由
    // generate_reinterpret 轉換。
    std::string asm_operand_llvm_type(const std::unique_ptr<bimple::type>& type) {
        std::string ty = generate_type(type);
        if(!ty.empty() && (ty.front() == '[' || ty.front() == '{')) {
            VERIFY(type->size > 0 && type->size <= 16,
                   "inline asm 聚合運算元大小不支援（只支援 1–16 bytes）",
                   type->size);
            return fmt::format("i{}", type->size * 8);
        }
        return ty;
    }

    std::string generate_asm(const bimple::asm_stmt* a) {
        std::string tpl = translate_asm_template(a);
        std::vector<std::string> constraints;
        std::vector<std::string> args;
        // 允許記憶體 constraint 的輸出依 clang 規則變成間接輸出（=*），
        // 位址當成參數傳入，不列入 asm 的回傳值。
        std::vector<size_t> result_outputs;
        // 記憶體輸出若目標是 SSA 變數（沒有現成位址），先配置 alloca 給 asm 寫入，
        // 呼叫後再從 alloca 載入並定義該 SSA 名稱。
        std::vector<std::pair<size_t, std::string>> indirect_ssa_slots;
        for(size_t i = 0; i < a->outputs.size(); i++) {
            const auto& o = a->outputs[i];
            VERIFY(!o.constraint.empty(), "asm 輸出缺少 constraint");
            char lead = 0;
            std::string body = translate_asm_constraint(o.constraint, &lead);
            VERIFY(lead == '=' || lead == '+', "asm 輸出 constraint 必須以 = 或 + 開頭", o.constraint);
            if(auto* hr = bimple::downcast<bimple::hard_register>(o.value)) {
                // 2026-12-26：current_stack_pointer（asm("rsp")）是 GCC 的
                // ASM_CALL_CONSTRAINT，只表示 asm 內含 call、不是真的要把 rsp
                // 當成可寫輸出。若輸出 `={rsp}`，LLVM 會產生多餘的 rsp 存還指令，
                // 讓 objtool 的 CFA 追蹤失敗（unknown CFA base reg -1）。
                // 比照其他一般輸出使用暫存器 constraint，並在寫回結果時略過 rsp。
                if(hr->name == "rsp") {
                    constraints.push_back("=r");
                } else {
                    // 其他硬體暫存器維持實體暫存器 constraint（例如 `={ax}`）。
                    constraints.push_back("={" + hr->name + "}");
                }
                result_outputs.push_back(i);
                continue;
            }
            if(asm_constraint_allows_memory(o.constraint)) {
                constraints.push_back("=*" + body);
                std::string addr;
                if(auto* var = bimple::downcast<bimple::variable>(o.value)) {
                    // 2026-12-26：asm goto 的輸出已在 prepare_asm_goto 配好
                    // alloca（使用端直接從該位置載入）；其他 asm 維持原本做法。
                    if(auto it = asm_output_slots.find(var->name);
                       it != asm_output_slots.end()) {
                        addr = it->second.slot;
                    } else {
                        addr = new_temp();
                        std::string ty = generate_type(o.value->type);
                        allocas.push_back(fmt::format(
                            "{} = alloca {}, align 16", addr, ty
                        ));
                        indirect_ssa_slots.emplace_back(i, addr);
                    }
                } else {
                    addr = generate_asm_operand_address(o.value);
                }
                args.push_back(fmt::format("ptr elementtype({}) {}", generate_type(o.value->type), addr));
            } else {
                constraints.push_back("=" + body);
                result_outputs.push_back(i);
            }
        }
        for(const auto& in : a->inputs) {
            char lead = 0;
            std::string body = translate_asm_constraint(in.constraint, &lead);
            if(auto* hr = bimple::downcast<bimple::hard_register>(in.value)) {
                if(hr->name == "rsp") {
                    // 2026-12-26：保留原本的 matching constraint（例如 "1"）以對應
                    // 同編號、已改成 "=r" 的輸出；若不是 matching constraint，
                    // 則沿用一般暫存器 constraint。運算元值會用 read_register 讀 rsp。
                    std::string c = translate_asm_constraint(in.constraint, &lead);
                    if(c.empty()) c = "r";
                    constraints.push_back(c);
                } else {
                    constraints.push_back("{" + hr->name + "}");
                }
                args.push_back(fmt::format(
                    "{} {}", generate_type(in.value->type), generate_atom(in.value)
                ));
                continue;
            }
            bool indirect = asm_constraint_allows_memory(in.constraint) &&
                             !asm_constraint_allows_register(in.constraint);
            if(indirect) {
                constraints.push_back("*" + body);
                args.push_back(fmt::format("ptr elementtype({}) {}", generate_type(in.value->type), generate_asm_operand_address(in.value)));
            } else {
                constraints.push_back(body);
                std::string val = is_pointer_type(in.value->type)
                    ? generate_pointer_atom(in.value)
                    : generate_atom(in.value);
                std::string orig_ty = generate_type(in.value->type);
                std::string op_ty = asm_operand_llvm_type(in.value->type);
                if(op_ty != orig_ty) {
                    // 2026-12-26：聚合型別不能直接當 asm 暫存器運算元，先轉整數。
                    auto conv = new_temp();
                    append_lines(
                        pending,
                        generate_reinterpret(conv, orig_ty, val, op_ty)
                    );
                    val = conv;
                }
                args.push_back(fmt::format("{} {}", op_ty, val));
            }
        }
        if(a->is_goto) {
            for(size_t i = 0; i < a->label_targets.size(); i++) {
                constraints.push_back("!i");
            }
        }
        // GCC 對 x86 inline asm 隱含假設會改動 flags；LLVM 需要明確列出（同 clang 輸出）。
        auto add_clobber = [&](const std::string& c) {
            if(std::find(constraints.begin(), constraints.end(), c) == constraints.end()) {
                constraints.push_back(c);
            }
        };
        for(const auto& c : a->clobbers) {
            if(c == "memory") add_clobber("~{memory}");
            else if(c == "cc" || c == "flags") add_clobber("~{flags}");
            else if(c == "dirflag") add_clobber("~{dirflag}");
            else if(c == "fpsr") add_clobber("~{fpsr}");
            else add_clobber("~{" + c + "}");
        }
        add_clobber("~{dirflag}");
        add_clobber("~{fpsr}");
        add_clobber("~{flags}");
        std::string cons;
        for(size_t i = 0; i < constraints.size(); i++) {
            if(i) cons += ",";
            cons += constraints[i];
        }
        std::string arg_str;
        for(size_t i = 0; i < args.size(); i++) {
            if(i) arg_str += ", ";
            arg_str += args[i];
        }
        // 注意：非 volatile 但無輸出且無 memory clobber 的 asm 仍然可能是空指示；
        // 保守起見統一用 sideeffect，避免被 LLVM 刪掉或重排（與 GCC 實務一致）。
        std::string sideeffect = "sideeffect ";
        std::string tpl_escaped = wyrm_globals::llvm_c_string(tpl);
        // 2026-12-26：asm goto 的目標：若 prepare_asm_goto 已為此 asm 建立
        // trampoline，callbr 跳到 trampoline（先在該邊把輸出存進 alloca），
        // 再由 trampoline 跳到原始目標區塊。
        std::vector<std::string> goto_labels;
        if(a->is_goto) {
            auto it_bb = asm_stmt_bb.find(a);
            if(it_bb != asm_stmt_bb.end() && !a->outputs.empty()) {
                auto it = asm_block_labels.find(it_bb->second);
                if(it != asm_block_labels.end()) goto_labels = it->second;
            }
        }
        bool use_trampolines = a->is_goto && !goto_labels.empty();
        std::string fall_label = use_trampolines
            ? goto_labels[0]
            : llvm_bb(a->fallthrough_target);
        std::string label_list;
        if(use_trampolines) {
            for(size_t i = 1; i < goto_labels.size(); i++) {
                if(!label_list.empty()) label_list += ", ";
                label_list += "label %" + goto_labels[i];
            }
        } else {
            for(size_t i = 0; i < a->label_targets.size(); i++) {
                if(i) label_list += ", ";
                label_list += "label %" + llvm_bb(a->label_targets[i]);
            }
        }
        auto emit_indirect_ssa_outputs = [&](std::vector<std::string>& lines) {
            for(const auto& [idx, slot] : indirect_ssa_slots) {
                const auto& o = a->outputs[idx];
                std::string ty = generate_type(o.value->type);
                auto loaded = new_temp();
                lines.push_back(fmt::format("{} = load {}, ptr {}", loaded, ty, slot));
                std::string dest = generate_atom(o.value);
                lines.push_back(generate_conversion(dest, o.value->type, loaded, o.value->type));
            }
        };
        if(result_outputs.empty()) {
            if(a->is_goto) {
                // 沒有暫存器輸出：記憶體輸出由 asm 直接寫入目標位址／alloca，
                // 使用端再從 alloca 載入，因此不需要在邊上轉存。
                return fmt::format(
                    "callbr void asm {}\"{}\", \"{}\"({}) to label %{} [{}]",
                    sideeffect, tpl_escaped, cons, arg_str,
                    fall_label, label_list
                );
            }
            std::vector<std::string> post_lines;
            emit_indirect_ssa_outputs(post_lines);
            std::string code = fmt::format(
                "call void asm {}\"{}\", \"{}\"({})",
                sideeffect, tpl_escaped, cons, arg_str
            );
            for(const auto& line : post_lines) code += "\n" + line;
            return code;
        }
        std::vector<std::string> out_types;
        for(size_t idx : result_outputs) {
            out_types.push_back(asm_operand_llvm_type(a->outputs[idx].value->type));
        }
        std::string agg_type;
        if(out_types.size() > 1) {
            std::string agg = "{";
            for(size_t i = 0; i < out_types.size(); i++) {
                if(i) agg += ", ";
                agg += out_types[i];
            }
            agg += "}";
            agg_type = agg;
        }
        std::string res_tmp = new_temp();
        std::string ret_type = out_types.size() == 1 ? out_types[0] : agg_type;
        auto emit_result_stores = [&](std::vector<std::string>& lines) {
            for(size_t k = 0; k < result_outputs.size(); k++) {
                const auto& o = a->outputs[result_outputs[k]];
                std::string val = res_tmp;
                if(result_outputs.size() > 1) {
                    auto ex = new_temp();
                    lines.push_back(fmt::format(
                        "{} = extractvalue {} {}, {}", ex, agg_type, res_tmp, k
                    ));
                    val = ex;
                }
                // 2026-12-26：把 asm 回傳的整數型別轉回原始（可能是聚合）型別。
                std::string orig_ty = generate_type(o.value->type);
                if(out_types[k] != orig_ty) {
                    auto conv = new_temp();
                    append_lines(
                        lines,
                        generate_reinterpret(conv, out_types[k], val, orig_ty)
                    );
                    val = conv;
                }
                if(auto* mem = bimple::downcast<bimple::mem_ref>(o.value)) {
                    lines.push_back(generate_memref_store(mem, val, o.value->type));
                } else if(auto* hr = bimple::downcast<bimple::hard_register>(o.value)) {
                    // 2026-12-26：rsp 只讀不寫（ASM_CALL_CONSTRAINT）。
                    if(hr->name != "rsp") {
                        lines.push_back(generate_hard_register_write(hr, val));
                    }
                } else {
                    std::string dest = generate_atom(o.value);
                    lines.push_back(generate_conversion(dest, o.value->type, val, o.value->type));
                }
            }
        };
        if(a->is_goto) {
            std::string call = fmt::format(
                "{} = callbr {} asm {}\"{}\", \"{}\"({}) to label %{} [{}]",
                res_tmp, ret_type, sideeffect, tpl_escaped, cons, arg_str,
                fall_label, label_list
            );
            if(use_trampolines) {
                for(const auto& label : goto_labels) {
                    auto& pre = asm_trampolines[label].prelude;
                    for(size_t k = 0; k < result_outputs.size(); k++) {
                        const auto& o = a->outputs[result_outputs[k]];
                        std::string val = res_tmp;
                        if(result_outputs.size() > 1) {
                            auto ex = new_temp();
                            pre.push_back(fmt::format(
                                "{} = extractvalue {} {}, {}",
                                ex, agg_type, res_tmp, k
                            ));
                            val = ex;
                        }
                        // 2026-12-26：把 asm 回傳的整數型別轉回原始（可能是聚合）型別。
                        std::string orig_ty = generate_type(o.value->type);
                        if(out_types[k] != orig_ty) {
                            auto conv = new_temp();
                            append_lines(
                                pre,
                                generate_reinterpret(conv, out_types[k], val, orig_ty)
                            );
                            val = conv;
                        }
                        if(auto* mem = bimple::downcast<bimple::mem_ref>(o.value)) {
                            append_lines(pre, generate_memref_store(
                                mem, val, o.value->type
                            ));
                        } else if(auto* hr =
                                      bimple::downcast<bimple::hard_register>(o.value)) {
                            // 2026-12-26：rsp 只讀不寫。
                            if(hr->name != "rsp") {
                                append_lines(pre, generate_hard_register_write(hr, val));
                            }
                        } else if(auto* var =
                                      bimple::downcast<bimple::variable>(o.value)) {
                            auto it = asm_output_slots.find(var->name);
                            VERIFY(it != asm_output_slots.end(),
                                   "asm goto 輸出缺少儲存位置", var->name);
                            pre.push_back(fmt::format(
                                "store {} {}, ptr {}, align 1",
                                it->second.type, val, it->second.slot
                            ));
                        } else {
                            std::string dest = generate_atom(o.value);
                            append_lines(pre, generate_conversion(
                                dest, o.value->type, val, o.value->type
                            ));
                        }
                    }
                }
            } else {
                auto& pre = bb_prelude[a->fallthrough_target];
                emit_result_stores(pre);
                emit_indirect_ssa_outputs(pre);
            }
            return call;
        }
        std::string call = fmt::format(
            "{} = call {} asm {}\"{}\", \"{}\"({})",
            res_tmp, ret_type, sideeffect, tpl_escaped, cons, arg_str
        );
        std::vector<std::string> store_lines;
        emit_result_stores(store_lines);
        emit_indirect_ssa_outputs(store_lines);
        std::string code = call;
        for(const auto& line : store_lines) {
            code += "\n" + line;
        }
        return code;
    }

    std::string generate_statement_inner(const std::unique_ptr<bimple::statement>& statement) {
        if(auto* ptr = bimple::downcast<bimple::unary_assignment>(statement)) {
            return generate_unary_assignment(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::ternary_assignment>(statement)) {
            return generate_ternary_assignment(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::binary_assignment>(statement)) {
            return generate_binary_assignment(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::cond>(statement)) {
            return generate_cond(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::indirect_goto>(statement)) {
            return generate_indirect_goto(ptr);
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
            if(auto* fn_addr = bimple::downcast<bimple::addr_expr>(ptr->fn)) {
                if(fn_addr->name == "llvm.prefetch") {
                    // 2026-12-25：__builtin_prefetch(addr[, rw[, locality]]) →
                    // llvm.prefetch(ptr, rw, locality, is_data=1)。
                    VERIFY(!ptr->args.empty(), "prefetch 缺少位址");
                    std::string p0 = is_pointer_type(ptr->args[0]->type)
                        ? generate_pointer_atom(ptr->args[0])
                        : generate_atom(ptr->args[0]);
                    std::string p1 = ptr->args.size() > 1 ? generate_atom(ptr->args[1]) : "0";
                    std::string p2 = ptr->args.size() > 2 ? generate_atom(ptr->args[2]) : "3";
                    wyrm_globals::external_decls.emplace(
                        "llvm.prefetch",
                        "declare void @llvm.prefetch(ptr, i32 immarg, i32 immarg, i32 immarg)"
                    );
                    return fmt::format(
                        "call void @llvm.prefetch(ptr {}, i32 {}, i32 {}, i32 1)",
                        p0, p1, p2
                    );
                }
                if(fn_addr->name == "wyrm.dwarf_cfa") {
                    // 2026-12-26：__builtin_dwarf_cfa() → DWARF CFA（呼叫點前
                    // caller 的 %rsp，x86-64 上等於函式入口 %rsp + 8）。
                    // llvm.frameaddress(0) 在 x86-64 會強制建立 frame pointer
                    // （push %rbp; mov %rsp, %rbp），回傳 %rbp = 入口 %rsp - 8，
                    // 因此 CFA = %rbp + 16。
                    wyrm_globals::external_decls.emplace(
                        "llvm.frameaddress",
                        "declare ptr @llvm.frameaddress(i32 immarg)"
                    );
                    auto fa = new_temp();
                    auto cfa = new_temp();
                    std::string code = fmt::format(
                        "{} = call noundef ptr @llvm.frameaddress(i32 0)\n"
                        "{} = getelementptr inbounds i8, ptr {}, i64 16",
                        fa, cfa, fa
                    );
                    if(!ptr->lhs || bimple::downcast<bimple::void_type>(ftype->return_type)) {
                        return code;
                    }
                    if(auto* mem = bimple::downcast<bimple::mem_ref>(ptr->lhs)) {
                        return code + "\n" +
                            generate_memref_store(mem, cfa, ftype->return_type);
                    }
                    std::string lhs = generate_atom(ptr->lhs);
                    std::string lhs_ty = generate_type(ptr->lhs->type);
                    return code + "\n" +
                        generate_reinterpret(lhs, "ptr", cfa, lhs_ty);
                }
            }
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
                    static const std::map<std::string, std::string> intrinsic_decls = {
                        {"llvm.va_start", "declare void @llvm.va_start(ptr)"},
                        {"llvm.va_copy", "declare void @llvm.va_copy(ptr, ptr)"},
                        {"llvm.va_end", "declare void @llvm.va_end(ptr)"},
                        {"llvm.returnaddress", "declare ptr @llvm.returnaddress(i32 immarg)"},
                        {"llvm.frameaddress", "declare ptr @llvm.frameaddress(i32 immarg)"},
                        {"llvm.trap", "declare void @llvm.trap()"},
                        {"llvm.prefetch", "declare void @llvm.prefetch(ptr, i32 immarg, i32 immarg, i32 immarg)"},
                    };
                    auto intr = intrinsic_decls.find(fn_addr->name);
                    if(intr != intrinsic_decls.end()) {
                        wyrm_globals::external_decls.emplace(fn_addr->name, intr->second);
                    } else {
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
                            fmt::format(
                                "declare {}{} @{}({})",
                                wyrm_globals::declaration_linkage(fn_addr->name),
                                rtype,
                                fn_addr->name,
                                param_types
                            )
                        );
                    }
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
            // 2026-12-25：呼叫結果是記憶體位置（例如 -O0 的 RESULT_DECL／聚合回傳）
            // 時，先呼叫到暫存，再存回該位置；不能把 generate_atom(mem_ref) 的
            // 結果當成目的變數，否則會先產生一次多餘的 load 又重複定義同名暫存。
            if(auto* mem = bimple::downcast<bimple::mem_ref>(ptr->lhs)) {
                auto tmp = new_temp();
                std::string call_line = fmt::format(
                    "{} = call noundef {} {}({})",
                    tmp,
                    generate_type(ftype->return_type),
                    generate_atom(ptr->fn),
                    args
                );
                return call_line + "\n" +
                    generate_memref_store(mem, tmp, ftype->return_type);
            }
            return fmt::format(
                "{} = call noundef {} {}({})",
                generate_atom(ptr->lhs),
                generate_type(ftype->return_type),
                generate_atom(ptr->fn),
                args
            );
        } else if(auto* ptr = bimple::downcast<bimple::asm_stmt>(statement)) {
            return generate_asm(ptr);
        } else if(auto* ptr = bimple::downcast<bimple::switch_stmt>(statement)) {
            // switch 是指令基本區塊的結尾，由 generate_terminator 輸出。
            (void)ptr;
            return "";
        } else {
            VERIFY(false, "Unhandled statement", statement->tag);
            __builtin_unreachable();
        }
    }

    std::string generate_phi(
        const bimple::phi& phi,
        int bb_index,
        const std::unordered_map<int, int>& pred_counts,
        std::unordered_map<int, std::vector<std::string>>& late_instructions
    ) {
        // 2026-12-25：GIMPLE 的 PHI 對同一前驅只有一個參數，但 LLVM 要求每個
        // 前驅邊各一項（callbr 可能對同一目標有 fallthrough 與 label 兩條邊）。
        // GIMPLE 若有重複參數就照原樣，否則依 pred_counts 重複該值。
        std::unordered_map<int, int> existing;
        for(const auto& pair : phi.values) existing[pair.first]++;
        std::unordered_map<int, int> occurrence;
        std::vector<std::string> entries;
        for(const auto& pair : phi.values) {
            const auto& [src, val] = pair;
            // 2026-12-26：來源是 asm goto 區塊時，實際的 LLVM 前驅是該邊的
            // trampoline；PHI 輸入值的計算指令也要放在 trampoline 裡
            // （在輸出存進 alloca 之後）。
            auto tramp_it = asm_tramp_by_edge.find(asm_edge_key(src, bb_index));
            if(tramp_it != asm_tramp_by_edge.end()) {
                const auto& labels = tramp_it->second;
                int reps = (existing[src] == 1)
                    ? static_cast<int>(labels.size())
                    : 1;
                int base = (existing[src] == 1)
                    ? 0
                    : std::min(
                        occurrence[src]++,
                        static_cast<int>(labels.size()) - 1
                    );
                VERIFY(base + reps <= static_cast<int>(labels.size()),
                       "asm goto 邊上的 PHI 輸入數量超過邊數");
                for(int r = 0; r < reps; r++) {
                    const std::string& label = labels[base + r];
                    pending.clear();
                    std::string val_str = is_pointer_type(phi.result.type)
                        ? generate_pointer_atom(val)
                        : generate_atom(val);
                    if(!pending.empty()) {
                        auto& dst = asm_trampolines[label].late;
                        for(auto& line : pending) dst.push_back(std::move(line));
                        pending.clear();
                    }
                    entries.push_back(fmt::format("[ {}, %{} ]", val_str, label));
                }
                continue;
            }
            pending.clear();
            std::string val_str = is_pointer_type(phi.result.type)
                ? generate_pointer_atom(val)
                : generate_atom(val);
            // generate_atom 為了算 PHI 的輸入值所產生的指令，必須放在
            // 來源區塊的結尾（前驅），放進目前區塊會違反 LLVM 的支配關係。
            if(!pending.empty()) {
                auto& dst = late_instructions[src];
                for(auto& line : pending) dst.push_back(std::move(line));
                pending.clear();
            }
            int desired = 1;
            auto it = pred_counts.find(src);
            if(it != pred_counts.end() && it->second > 0) desired = it->second;
            int reps = (existing[src] == 1) ? desired : 1;
            for(int r = 0; r < reps; r++) {
                entries.push_back(fmt::format(
                    "[ {}, %{} ]", val_str, llvm_bb(src)
                ));
            }
        }
        std::string list;
        for(size_t i = 0; i < entries.size(); i++) {
            if(i) list += ", ";
            list += entries[i];
        }
        return fmt::format(
            "{} = phi {} {}",
            llvm_name(phi.result.name),
            generate_type(phi.result.type),
            list
        );
    }

    std::string generate_indirect_goto(const bimple::indirect_goto* ig) {
        std::string addr = generate_pointer_atom(ig->target);
        std::string labels;
        for(size_t i = 0; i < ig->targets.size(); i++) {
            if(i) labels += ", ";
            labels += "label %" + llvm_bb(ig->targets[i]);
        }
        return with_pending(fmt::format("indirectbr ptr {}, [{}]", addr, labels));
    }

    std::string generate_terminator(const bimple::basic_block& bb) {
        // 2026-12-25：switch 是指令區塊的結尾。
        if(!bb.statements.empty() &&
           bb.statements.back()->tag == bimple::statement_tag::indirect_goto) {
            auto* ig = VERIFY(bimple::downcast<bimple::indirect_goto>(
                bb.statements.back()
            ));
            pending.clear();
            return generate_indirect_goto(ig);
        }
        if(!bb.statements.empty() &&
           bb.statements.back()->tag == bimple::statement_tag::switch_stmt) {
            auto* sw = bimple::downcast<bimple::switch_stmt>(bb.statements.back());
            pending.clear();
            std::string idx = generate_atom(sw->index);
            std::string ty = generate_type(sw->index->type);
            auto* idx_int = VERIFY(bimple::downcast<bimple::integer>(sw->index->type));
            std::string body = fmt::format(
                "switch {} {}, label %{} [\n",
                ty, idx, llvm_bb(sw->default_target)
            );
            for(const auto& [vals, target] : sw->cases) {
                for(uint64_t v : vals) {
                    body += fmt::format(
                        "  {} {}, label %{}\n",
                        ty,
                        format_constant_bits(v, idx_int->bits),
                        llvm_bb(target)
                    );
                }
            }
            body += "  ]";
            return with_pending(std::move(body));
        }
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
        } else if(bb.successors.empty()) {
            // 沒有後繼者：noreturn 呼叫／__builtin_unreachable／結束區塊。
            // 若最後一個述句已是 return，就不再輸出終止子。
            if(!bb.statements.empty() &&
               bb.statements.back()->tag == bimple::statement_tag::function_return) {
                return "";
            }
            return "unreachable";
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
        // 2026-12-26：先掃描 asm goto，配置輸出 alloca 與 trampoline 標籤，
        // 後續 PHI 階段與述句階段都會用到。
        prepare_asm_goto(fn);
        std::string sig;
        // 2026-12-25：void 回傳不可帶 noundef（LLVM 不接受 noundef void）。
        if(bimple::downcast<bimple::void_type>(fn.return_type)) {
            sig += fmt::format(
                "define {}void @{}(",
                wyrm_globals::definition_linkage(fn.identifier),
                fn.identifier
            );
        } else {
            sig += fmt::format(
                "define {}noundef {} @{}(",
                wyrm_globals::definition_linkage(fn.identifier),
                generate_type(fn.return_type),
                fn.identifier
            );
        }
        // generate function arguments
        for(const auto& arg : fn.args) {
            const auto& [name, type] = arg;
            sig += fmt::format("{} noundef {}", generate_type(type), llvm_name(name));
            if(&arg != &fn.args.back()) sig += fmt::format(", ");
        }
        if(fn.varargs) {
            if(!fn.args.empty()) sig += ", ";
            sig += "...";
        }
        sig += ")";
        // 2026-12-25：clang 對 .ll 輸入不會自動把 -fcf-protection 與
        // -fpatchable-function-entry 轉成函式屬性，這裡依 GCC 的宣告屬性
        // 或全域設定補上。nocf_check 用於核心的 __noendbr。
        int pfe = fn.patchable_function_entry;
        int pfp = fn.patchable_function_prefix;
        if(pfe < 0) pfe = wyrm_globals::patchable_function_entry;
        if(pfp < 0) pfp = wyrm_globals::patchable_function_prefix;
        if(pfe >= 0 && pfp >= 0) {
            sig += fmt::format(
                " \"patchable-function-entry\"=\"{}\" \"patchable-function-prefix\"=\"{}\"",
                pfe, pfp
            );
        }
        if(fn.nocf_check) {
            // LLVM IR 的 nocf_check 是 enum attribute，不加引號。
            sig += " nocf_check";
        }
        // 2026-12-26：直接餵 .ll 給 clang 時，以下函式屬性不會由 C 前端自動加上，
        // 必須依 GCC 實際生效的選項與函式屬性自行輸出。
        if(wyrm_globals::no_red_zone) {
            sig += " noredzone";
        }
        if(wyrm_globals::function_return_thunk_extern) {
            sig += " fn_ret_thunk_extern";
        }
        // 2026-12-26：逐函式 LLVM target-features（例如 amdgpu display 的 FPU
        // 函式在模組層 -mno-sse 的基準上啟用 +sse,+sse2,+x87）。
        if(!fn.target_features.empty()) {
            sig += fmt::format(
                " \"target-features\"=\"{}\"", fn.target_features
            );
        }
        if(!fn.no_stack_protector) {
            switch(wyrm_globals::stack_protect_mode) {
                case 1: sig += " ssp"; break;
                case 2: sig += " sspreq"; break;
                case 3: sig += " sspstrong"; break;
                case 4:
                    if(fn.stack_protect) sig += " ssp";
                    break;
                default: break;
            }
        }
        if(!fn.no_instrument_function && wyrm_globals::profile_fentry) {
            sig += " \"fentry-call\"=\"true\"";
            if(wyrm_globals::record_mcount) {
                sig += " \"mrecord-mcount\"";
            }
        }
        // 2026-12-26：核心以 -fno-asynchronous-unwind-tables 建置，C 函式也
        // 不會拋例外；加上 nounwind 才不會生成 .eh_frame。
        sig += " nounwind";
        if(!fn.section.empty()) {
            sig += fmt::format(
                " section \"{}\"", wyrm_globals::llvm_c_string(fn.section)
            );
        }
        sig += " {\n";
        // function body
        // 2026-12-25：先計算每個目標區塊從各前驅來的邊數（callbr 的
        // fallthrough 與 label 可能指向同一個區塊）。
        std::unordered_map<int, std::unordered_map<int, int>> pred_counts;
        for(const auto& bb : fn.basic_blocks) {
            if(!bb.statements.empty() &&
               bb.statements.back()->tag == bimple::statement_tag::asm_stmt) {
                auto* as = bimple::downcast<bimple::asm_stmt>(bb.statements.back());
                if(as->is_goto) {
                    pred_counts[as->fallthrough_target][bb.index]++;
                    for(int t : as->label_targets) {
                        pred_counts[t][bb.index]++;
                    }
                    continue;
                }
            }
            for(int t : bb.successors) {
                pred_counts[t][bb.index]++;
            }
        }
        // 2026-12-25：先統一產生所有區塊的 PHI 行，同時把 generate_atom 為
        // PHI 輸入值產生的指令收集到「來源區塊」的結尾（late_instructions）。
        // 兩段式處理才能支援前驅區塊編號大於目標區塊（例如迴圈回邊）。
        std::unordered_map<int, std::vector<std::string>> phi_lines_by_bb;
        std::unordered_map<int, std::vector<std::string>> late_instructions;
        for(const auto& bb : fn.basic_blocks) {
            if(bb.index == 1) continue;
            std::vector<std::string> lines;
            auto pc_it = pred_counts.find(bb.index);
            std::unordered_map<int, int> empty_counts;
            const auto& counts = pc_it != pred_counts.end()
                ? pc_it->second : empty_counts;
            for(const auto& phi : bb.phis) {
                pending.clear();
                lines.push_back(generate_phi(phi, bb.index, counts, late_instructions));
                pending.clear();
            }
            phi_lines_by_bb[bb.index] = std::move(lines);
        }
        std::string code;
        for(const auto& bb : fn.basic_blocks) {
            if(bb.index == 1) continue; // TODO
            code += fmt::format("{}:\n", llvm_bb(bb.index));
            if(auto it = phi_lines_by_bb.find(bb.index); it != phi_lines_by_bb.end()) {
                for(const auto& line : it->second) {
                    code += indent(line, 4, ' ') + "\n";
                }
            }
            if(auto it = bb_prelude.find(bb.index); it != bb_prelude.end()) {
                for(const auto& line : it->second) {
                    code += indent(line, 4, ' ') + "\n";
                }
            }
            auto late = late_instructions.find(bb.index) != late_instructions.end()
                ? std::move(late_instructions[bb.index])
                : std::vector<std::string>();
            bool late_emitted = false;
            for(size_t si = 0; si < bb.statements.size(); si++) {
                const auto& statement = bb.statements[si];
                if(statement->tag == bimple::statement_tag::switch_stmt ||
                   statement->tag == bimple::statement_tag::indirect_goto) {
                    continue; // 由 generate_terminator 輸出
                }
                // callbr 是最後一條述句且本身是終止子，PHI 輸入值的計算指令要放在它之前。
                if(!late_emitted && si + 1 == bb.statements.size() &&
                   statement->tag == bimple::statement_tag::asm_stmt) {
                    auto* as = bimple::downcast<bimple::asm_stmt>(statement);
                    if(as->is_goto) {
                        for(const auto& line : late) {
                            code += indent(line, 4, ' ') + "\n";
                        }
                        late_emitted = true;
                    }
                }
                code += indent(generate_statement(statement), 4, ' ') + "\n";
            }
            if(!late_emitted) {
                for(const auto& line : late) {
                    code += indent(line, 4, ' ') + "\n";
                }
            }
            // Handle terminator
            if(!bb.successors.empty() && bb.successors[0] == 1) continue; // TODO: Hacky
            if(!bb.statements.empty() &&
               bb.statements.back()->tag == bimple::statement_tag::asm_stmt) {
                auto* as = bimple::downcast<bimple::asm_stmt>(bb.statements.back());
                if(as->is_goto) continue; // callbr 本身是終止子
            }
            code += indent(generate_terminator(bb), 4, ' ') + "\n";
        }
        // 2026-12-26：輸出 asm goto 的 trampoline 區塊（輸出轉存 + 跳到原目標）。
        for(const auto& [label, tramp] : asm_trampolines) {
            code += fmt::format("{}:\n", label);
            for(const auto& line : tramp.prelude) {
                code += indent(line, 4, ' ') + "\n";
            }
            for(const auto& line : tramp.late) {
                code += indent(line, 4, ' ') + "\n";
            }
            code += indent(fmt::format(
                "br label %{}", llvm_bb(tramp.target_bb)
            ), 4, ' ') + "\n";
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
        bb_prelude.clear();
        asm_trampolines.clear();
        asm_tramp_by_edge.clear();
        asm_block_labels.clear();
        asm_output_slots.clear();
        asm_stmt_bb.clear();
        return prefix + sig + code + fmt::format("}}\n");
    }

    // 2026-12-25：輸出 symbol alias（例如 init_module = alias efivarfs_init）。
    void declare_alias(const std::string& name, const std::string& target,
                        const std::unique_ptr<bimple::type>& type,
                        bool is_function) {
        std::string decl = fmt::format(
            "@{} = {}alias {}, ptr @{}",
            name,
            wyrm_globals::definition_linkage(name),
            generate_type(type),
            target
        );
        wyrm_globals::alias_defs.push_back(std::move(decl));
        if(is_function) {
            wyrm_globals::defined_functions.insert(name);
        } else {
            wyrm_globals::defined_globals.insert(name);
        }
    }

    // 2026-12-25：產生單一全域變數的宣告／定義（給未在函式中被引用的 global）。
    void declare_global(const std::unique_ptr<bimple::atom>& atom) {
        pending.clear();
        globals.clear();
        generate_atom(atom);
        // 初始化值若引用字串常數，ensure_string_constant 會把宣告放進 globals；
        // 這裡沒有函式可以前綴，改存進全域宣告表，flush_module 時一併輸出。
        for(auto& g : globals) {
            wyrm_globals::global_vars.emplace(g, g);
        }
        globals.clear();
        pending.clear();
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

void llvm_codegen::declare_global(const std::unique_ptr<bimple::atom>& atom) {
    pimpl->declare_global(atom);
}

void llvm_codegen::declare_alias(const std::string& name, const std::string& target,
                                 const std::unique_ptr<bimple::type>& type,
                                 bool is_function) {
    pimpl->declare_alias(name, target, type, is_function);
}
