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
    inline std::set<std::string> defined_functions;
    inline std::map<std::string, std::string> external_decls;
    inline std::map<std::string, std::string> global_vars;

    inline void flush_module() {
        if(function_defs.empty() && external_decls.empty()) return;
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
        for(const auto& [name, decl] : global_vars) {
            f << decl << "\n";
        }
        for(const auto& [name, decl] : external_decls) {
            if(defined_functions.contains(name)) continue;
            f << decl << "\n";
        }
        for(const auto& def : function_defs) {
            f << def;
        }
        f.close();
        function_defs.clear();
        external_decls.clear();
        global_vars.clear();
        defined_functions.clear();
    }

    inline std::string llvm_c_string(const std::string& bytes) {
        std::string out;
        for(unsigned char c : bytes) {
            if(c == '\\') out += "\\\\";
            else if(c == '"') out += "\\\"";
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
}

#endif
