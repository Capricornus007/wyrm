#ifndef LLVM_CODEGEN
#define LLVM_CODEGEN

#include <memory>
#include <string>

#include "bimple.h"

class llvm_codegen {
    class impl;
    std::unique_ptr<impl> pimpl;
public:
    llvm_codegen();
    ~llvm_codegen();
    std::string generate(const bimple::function& fn);
    // 2026-12-25：為沒有被任何函式引用的全域變數產生宣告／定義。
    void declare_global(const std::unique_ptr<bimple::atom>& atom);
    // 2026-12-25：輸出 symbol alias（例如核心 module_init 的 init_module）。
    void declare_alias(const std::string& name, const std::string& target,
                        const std::unique_ptr<bimple::type>& type,
                        bool is_function);
};

#endif
