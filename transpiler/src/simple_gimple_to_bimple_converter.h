#ifndef SIMPLE_GIMPLE_TO_BIMPLE_CONVERTER
#define SIMPLE_GIMPLE_TO_BIMPLE_CONVERTER

#include <tree.h>

#include <memory>
#include <string>
#include <vector>

#include "bimple.h"

// 2026-12-25：GCC 的 symbol alias（例如 core 的 module_init() 會產生
// init_module = alias(efivarfs_init)、module_exit() 產生 cleanup_module）。
struct wyrm_alias_info {
    std::string name;
    std::string target;
    std::unique_ptr<bimple::type> type;
    bool is_function = false;
};

class simple_gimple_to_bimple_converter {
    class impl;
    std::unique_ptr<impl> pimpl;
public:
    simple_gimple_to_bimple_converter();
    ~simple_gimple_to_bimple_converter();
    bimple::function generate_function(function* fun);
    // 2026-12-25：輸出本編譯單元所有有定義的全域／靜態變數（即使沒有被任何函式引用）。
    // GCC 的 GIMPLE 只含函式主體，未在本 TU 被引用的 global（例如 video-mode.c 的
    // adapter、do_restore）不會出現在任何述句中，必須另外走 varpool 才會輸出。
    std::vector<std::unique_ptr<bimple::atom>> generate_globals();
    // 2026-12-25：輸出本編譯單元的函式／變數 alias。
    std::vector<wyrm_alias_info> generate_aliases();
};

#endif
