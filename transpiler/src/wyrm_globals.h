#ifndef WYRM_GLOBALS_H
#define WYRM_GLOBALS_H

#include <string>
#include <vector>
#include <set>
#include <map>
#include <fstream>
#include <cstdlib>

namespace wyrm_globals {
    struct string_constant {
        std::string name;
        std::string bytes; // raw bytes，含 C 字串結尾 NUL（若 GIMPLE 有）
    };
    inline std::vector<string_constant> string_constants;
    inline std::set<std::string> emitted_string_constants;

    inline std::string intern_string(std::string bytes) {
        // 以內容去重，固定命名，讓同一個字串只發一次 global 宣告。
        std::string key;
        for(unsigned char c : bytes) {
            static const char hex[] = "0123456789abcdef";
            key += hex[c >> 4];
            key += hex[c & 15];
        }
        for(const auto& sc : string_constants) {
            if(sc.name == ".str." + key) return sc.name;
        }
        std::string name = ".str." + key;
        string_constants.push_back({name, std::move(bytes)});
        return name;
    }

    inline std::vector<std::string> function_defs;
    // 2026-12-25：symbol alias 定義（例如 init_module = alias efivarfs_init）。
    inline std::vector<std::string> alias_defs;
    inline std::set<std::string> defined_functions;
    inline std::set<std::string> defined_globals;
    // 2026-12-25：必須列入 LLVM @llvm.compiler.used 的符號。
    // __attribute__((used)) 的宣告，以及 module asm 文字中引用的本地定義。
    // 後者是因為 LLVM 看不懂 module asm 裡的符號引用，GlobalDCE 會把只在 asm
    // 裡被引用的 internal 函式／變數刪掉，留下未解析符號（例如 early_printk.o
    // 的 mem32_serial_out）。
    inline std::set<std::string> compiler_used;
    inline std::map<std::string, std::string> external_decls;
    inline std::map<std::string, std::string> global_vars;
    // 2026-12-25：全域初始值引用到的外部符號。flush_module 時才補上宣告，
    // 才能先知道該符號是否已在本編譯單元定義。
    inline std::set<std::string> referenced_functions;
    inline std::set<std::string> referenced_globals;
    // 2026-12-25：非 PIC（核心 -fno-PIE -mcmodel=kernel）時，外部與本地符號都標記 dso_local，
    // 與 clang 一致，也讓 inline asm 的 "i" constraint 接受符號位址。
    inline bool dso_local = false;
    // 2026-12-25：-fcf-protection=branch（核心 CONFIG_X86_KERNEL_IBT）與
    // -fpatchable-function-entry=N,M（核心 CONFIG_CALL_PADDING）的預設值。
    // clang 只在 C 前端會把這兩者轉成 IR 的 module flag／函式屬性；
    // 直接餵 .ll 時必須自己輸出，否則不會有 ENDBR 與 16-byte call padding。
    inline bool cf_protection_branch = false;
    inline int patchable_function_entry = -1;
    inline int patchable_function_prefix = -1;
    // 2026-12-26：-mfunction-return=thunk-extern（核心 CONFIG_MITIGATION_RETHUNK）。
    // clang 對 .ll 輸入不會自動加 fn_ret_thunk_extern 函式屬性。
    inline bool function_return_thunk_extern = false;
    // 2026-12-26：-mno-red-zone（核心 -mno-red-zone）。
    inline bool no_red_zone = false;
    // 2026-12-26：-fstack-protector 模式：0 無、1 ssp、2 sspreq（all）、
    // 3 sspstrong、4 explicit。
    inline int stack_protect_mode = 0;
    // 2026-12-26：-pg -mfentry／-mrecord-mcount，對應 LLVM IR 的
    // fentry-call 與 mrecord-mcount 函式屬性。
    inline bool profile_fentry = false;
    inline bool record_mcount = false;
    // 2026-12-26：-mstack-protector-guard-reg=gs
    // -mstack-protector-guard-symbol=__ref_stack_chk_guard 等（module flags）。
    inline std::string stack_protector_guard_reg;
    inline std::string stack_protector_guard_symbol;
    inline std::string stack_protector_guard_offset;
    // 2026-12-25：即使在 PIC（例如 arch/x86/boot/startup 的 -fPIC）下，
    // 具有 hidden visibility（include/linux/hidden.h）或非 TREE_PUBLIC 的符號
    // 也不可能被 interpose，與 clang 一樣標成 dso_local（LLVM 才接受
    // inline asm "i" constraint 的符號位址立即數）。
    inline std::set<std::string> dso_local_symbols;
    // 2026-12-25：函式內標籤（GIMPLE_LABEL）→ basic block index 的對照表，
    // 給 computed goto 的 &&label 初始值使用；key 為 (函式符號名稱, 標籤名稱)。
    inline std::map<std::pair<std::string, std::string>, int> label_blocks;
    inline bool symbol_is_dso_local(const std::string& name) {
        return dso_local || dso_local_symbols.contains(name);
    }
    // 2026-12-25：非 TREE_PUBLIC 的 static 函式／變數在 LLVM IR 必須是 internal
    // linkage，否則多個編譯單元之間會發生多重定義。DECL_WEAK 的公開符號用 weak。
    inline std::set<std::string> internal_symbols;
    inline std::set<std::string> weak_symbols;
    inline bool symbol_is_internal(const std::string& name) {
        return internal_symbols.contains(name);
    }
    inline bool symbol_is_weak(const std::string& name) {
        return weak_symbols.contains(name);
    }
    // 定義（函式／全域變數）的 linkage 前綴。internal 優先於 weak／dso_local。
    // 2026-12-25：weak 與 dso_local 必須同時輸出（`weak dso_local global ...`）。
    // 只輸出 `weak` 時 clang 會把 weak 外部變數當成可被 interpose，
    // 在 -mcmodel=kernel 下仍產生 R_X86_64_REX_GOTPCRELX，
    // 最後 vmlinux 連結時 arch/x86/kernel/vmlinux.lds.S 的
    // ASSERT(SIZEOF(.got) == 0) 會失敗（build13 實測）。
    inline std::string definition_linkage(const std::string& name) {
        if(symbol_is_internal(name)) return "internal ";
        if(symbol_is_weak(name)) {
            return symbol_is_dso_local(name) ? "weak dso_local " : "weak ";
        }
        if(symbol_is_dso_local(name)) return "dso_local ";
        return "";
    }
    // 宣告（declare）的 linkage 前綴。internal 符號不會出現在宣告裡。
    inline std::string declaration_linkage(const std::string& name) {
        if(symbol_is_weak(name) && !symbol_is_internal(name)) {
            return symbol_is_dso_local(name) ? "extern_weak dso_local " : "extern_weak ";
        }
        if(symbol_is_dso_local(name)) return "dso_local ";
        return "";
    }
    // 2026-12-25：原始碼中的檔案範圍 asm（例如核心的 EXPORT_SYMBOL 會產生
    // `.section ".export_symbol"`），以 LLVM `module asm` 原樣輸出。
    inline std::vector<std::string> module_asms;
    // 2026-12-25：硬體暫存器讀寫所用的 LLVM metadata。
    // 例如 `!llvm.named.register.rsp = !{!0}`、`!0 = !{!"rsp"}`。
    inline std::map<std::string, std::string> register_metadata;
    inline unsigned next_metadata_id = 0;
    inline std::string register_metadata_id(const std::string& reg) {
        auto it = register_metadata.find(reg);
        if(it != register_metadata.end()) return it->second;
        std::string id = "!" + std::to_string(next_metadata_id++);
        register_metadata.emplace(reg, id);
        return id;
    }

    inline std::string llvm_c_string(const std::string& bytes) {
        std::string out;
        for(unsigned char c : bytes) {
            if(c == '\\') out += "\\\\";
            else if(c == '"') out += "\\22"; // LLVM IR 字串不支援 \\"，必須用十六進位 \\22
            else if(c >= 32 && c < 127) out += static_cast<char>(c);
            else {
                static const char hex[] = "0123456789ABCDEF";
                out += '\\';
                out += hex[c >> 4];
                out += hex[c & 15];
            }
        }
        return out;
    }

    inline void flush_module() {
        const char* out_env = std::getenv("WYRM_IR_OUT");
        const char* out_path = (out_env && *out_env) ? out_env : "x.ll";
        std::ifstream check(out_path);
        bool empty = !check.good() || check.peek() == std::char_traits<char>::eof();
        check.close();
        std::ofstream f(out_path, std::ios_base::app);
        if(empty) {
            // 明確指定 x86_64 target triple，避免 clang 每次都警告
            // 「overriding the module target triple」。
            f << "target triple = \"x86_64-unknown-linux-gnu\"\n";
        }
        // module asm 裡的符號對 LLVM 最佳化器是不可見的；若該符號是本編譯單元定義的
        // internal 函式／變數，記得放進 @llvm.compiler.used，避免 GlobalDCE 把它刪掉。
        auto is_asm_ident_char = [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$';
        };
        for(const auto& asm_str : module_asms) {
            std::size_t i = 0;
            while(i < asm_str.size()) {
                unsigned char c = static_cast<unsigned char>(asm_str[i]);
                if(is_asm_ident_char(c)) {
                    std::size_t j = i + 1;
                    while(j < asm_str.size() &&
                          is_asm_ident_char(static_cast<unsigned char>(asm_str[j]))) {
                        j++;
                    }
                    std::string token = asm_str.substr(i, j - i);
                    if(defined_functions.contains(token) || defined_globals.contains(token)) {
                        compiler_used.insert(std::move(token));
                    }
                    i = j;
                } else {
                    i++;
                }
            }
        }
        for(const auto& asm_str : module_asms) {
            f << "module asm \"" << llvm_c_string(asm_str) << "\"\n";
        }
        if(!compiler_used.empty()) {
            std::string list;
            std::size_t n = 0;
            for(const auto& name : compiler_used) {
                if(n++) list += ", ";
                list += "ptr @" + name;
            }
            f << "@llvm.compiler.used = appending global [" << compiler_used.size()
              << " x ptr] [" << list << "], section \"llvm.metadata\"\n";
        }
        for(const auto& [name, decl] : global_vars) {
            f << decl << "\n";
        }
        for(const auto& [name, decl] : external_decls) {
            if(defined_functions.contains(name)) continue;
            f << decl << "\n";
        }
        for(const auto& name : referenced_functions) {
            if(defined_functions.contains(name)) continue;
            if(external_decls.contains(name)) continue;
            f << "declare " << declaration_linkage(name) << "void @" << name << "()\n";
        }
        for(const auto& name : referenced_globals) {
            if(global_vars.contains(name) || defined_globals.contains(name)) continue;
            f << "@" << name << " = external " << (symbol_is_dso_local(name) ? "dso_local " : "") << "global [0 x i8]\n";
        }
        for(const auto& def : function_defs) {
            f << def;
        }
        for(const auto& def : alias_defs) {
            f << def << "\n";
        }
        for(const auto& [reg, id] : register_metadata) {
            f << "!llvm.named.register." << reg << " = !{" << id << "}\n";
        }
        for(const auto& [reg, id] : register_metadata) {
            f << id << " = !{!\"" << reg << "\"}\n";
        }
        {
            // 2026-12-26：所有 module flag 匯集成同一個 !llvm.module.flags。
            // cf-protection-branch 的 behavior 是 8（Max），stack protector guard
            // 的 behavior 是 1（Error），與 clang 前端輸出一致。
            std::vector<std::string> mf_ids;
            std::vector<std::string> mf_defs;
            auto add_module_flag = [&](const std::string& definition) {
                std::string id = "!" + std::to_string(next_metadata_id++);
                mf_ids.push_back(id);
                mf_defs.push_back(id + " = " + definition);
            };
            if(cf_protection_branch) {
                add_module_flag("!{i32 8, !\"cf-protection-branch\", i32 1}");
            }
            if(!stack_protector_guard_reg.empty()) {
                add_module_flag(
                    "!{i32 1, !\"stack-protector-guard-reg\", !\"" +
                    stack_protector_guard_reg + "\"}"
                );
            }
            if(!stack_protector_guard_symbol.empty()) {
                add_module_flag(
                    "!{i32 1, !\"stack-protector-guard-symbol\", !\"" +
                    stack_protector_guard_symbol + "\"}"
                );
            }
            if(!stack_protector_guard_offset.empty()) {
                add_module_flag(
                    "!{i32 1, !\"stack-protector-guard-offset\", !\"" +
                    stack_protector_guard_offset + "\"}"
                );
            }
            if(!mf_ids.empty()) {
                f << "!llvm.module.flags = !{";
                for(size_t i = 0; i < mf_ids.size(); i++) {
                    if(i) f << ", ";
                    f << mf_ids[i];
                }
                f << "}\n";
                for(const auto& def : mf_defs) {
                    f << def << "\n";
                }
            }
        }
        register_metadata.clear();
        f.close();
        function_defs.clear();
        alias_defs.clear();
        external_decls.clear();
        global_vars.clear();
        defined_functions.clear();
        defined_globals.clear();
        compiler_used.clear();
        referenced_functions.clear();
        referenced_globals.clear();
        dso_local_symbols.clear();
        internal_symbols.clear();
        weak_symbols.clear();
        label_blocks.clear();
        module_asms.clear();
    }

}

#endif
