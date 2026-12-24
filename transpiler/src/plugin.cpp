// gcc plugin stuff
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
#include <unistd.h>
#include <cstdlib>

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
#include "llvm_codegen.h"
#include "wyrm_globals.h"

using namespace std::string_literals;

// assertion for gcc
int plugin_is_GPL_compatible;

// learned how to create a pass from https://stackoverflow.com/questions/25626124/how-to-register-a-gimple-pass
static const struct pass_data llvm_transpilation_pass_data = {
                .type                   = GIMPLE_PASS,
                .name                   = "llvm_transpilation",
                .optinfo_flags          = OPTGROUP_NONE,
                // .has_gate               = false,
                // .has_execute            = true,
                .tv_id                  = TV_NONE,
                .properties_required    = PROP_gimple_any,
                .properties_provided    = 0,
                .properties_destroyed   = 0,
                .todo_flags_start       = 0,
                .todo_flags_finish      = 0
};

class llvm_transpilation_pass : public gimple_opt_pass {
public:
    llvm_transpilation_pass(gcc::context* ctx) : gimple_opt_pass(llvm_transpilation_pass_data, ctx) {}
    // 2026-12-25：讓 plugin 在 LTO 模式下也能輸出。in_lto_p 為 true 代表目前是
    // lto1（讀 LTO bytecode）；輸出檔名可由環境變數 WYRM_IR_OUT 指定，避免
    // lto1 的 plugin_init 把先前 cc1 產生的 x.ll 刪掉。

    // put the function you want to execute when the pass is executed
    // unsigned int execute() {return 0;}
    unsigned int execute(function* fun) {
        ASSERT(!fun->static_chain_decl);
        if(std::getenv("WYRM_LTO_ONLY") && !in_lto_p) {
            return 0;
        }
        if(std::getenv("WYRM_VERBOSE")) {
            fprintf(stderr, "WYRM_EXEC pid=%d in_lto_p=%d fn=%s\n",
                    (int)getpid(), (int)in_lto_p, get_name(fun->decl));
        }
        // std::vector<int> postorder(last_basic_block_for_fn(fun));
        // 2026-12-25：lto-wrapper 會從 lto1 的 stdout 讀取要交給連結器的
        // 物件檔名清單；plugin 任何 stdout 輸出都會被 ld 當成檔名
        // （實測 ld: cannot find 0: ...）。所有診斷一律改走 stderr，
        // 且預設靜默，只有 WYRM_VERBOSE=1 才印。
        const bool verbose = std::getenv("WYRM_VERBOSE") != nullptr;
        if(verbose) {
            fprintf(stderr, "============= Execute function =============\n");
            print_current_pass(stderr);
            fprintf(stderr, "%s:\n", get_name(fun->decl));
            dump_function_to_file(fun->decl, stderr, TDF_ALL_VALUES);
            fprintf(stderr, "Converting:\n");
        }

        bimple::function function = simple_gimple_to_bimple_converter().generate_function(fun);
        if(verbose) {
            std::cerr<<function.to_string(true)<<std::endl;
        }
        std::string x = llvm_codegen{}.generate(function);
        if(verbose) {
            std::cerr<<x;
        }
        wyrm_globals::defined_functions.insert(function.identifier);
        wyrm_globals::function_defs.push_back(x);
        if(verbose) {
            fprintf(stderr, "TRANSPILED SUCCESSFULLY\n");
            fprintf(stderr, "============================================\n");
        }
        return 0;
    }
};

int plugin_init(struct plugin_name_args* plugin_info, struct plugin_gcc_version* version) {
    // We check the current gcc loading this plugin against the gcc we used to
    // created this plugin
    if(!plugin_default_version_check (version, &gcc_version)) {
        std::cerr << "This GCC plugin is for version " << GCCPLUGIN_VERSION_MAJOR << "." << GCCPLUGIN_VERSION_MINOR << "\n";
        return 1;
    }

    const bool plugin_verbose = std::getenv("WYRM_VERBOSE") != nullptr;
    if(plugin_verbose) {
        std::cerr << "Plugin info\n";
        std::cerr << "===========\n\n";
        std::cerr << "Base name: " << plugin_info->base_name << "\n";
        std::cerr << "Full name: " << plugin_info->full_name << "\n";
        std::cerr << "Number of arguments of this plugin:" << plugin_info->argc << "\n";

        for(int i = 0; i < plugin_info->argc; i++) {
            std::cerr << "Argument " << i << ": Key: " << plugin_info->argv[i].key << ". Value: " << plugin_info->argv[i].value << "\n";
        }

        std::cerr << "\n";
        std::cerr << "Version info\n";
        std::cerr << "============\n\n";
        std::cerr << "Base version: " << version->basever << "\n";
        std::cerr << "Date stamp: " << version->datestamp << "\n";
        std::cerr << "Dev phase: " << version->devphase << "\n";
        std::cerr << "Revision: " << version->devphase << "\n";
        std::cerr << "Configuration arguments: " << version->configuration_arguments << "\n";
        std::cerr << "\n";

        std::cerr << "Plugin successfully initialized\n";
    }

    const char* const plugin_name = plugin_info->base_name;

    if(plugin_verbose) {
        fprintf(stderr, "WYRM_PLUGIN_INIT pid=%d in_lto_p=%d\n", (int)getpid(), (int)in_lto_p);
    }

    register_callback(
        plugin_name,
        PLUGIN_FINISH_UNIT,
        [](void* /*gcc_data*/, void* /*user_data*/) {
            wyrm_globals::flush_module();
        },
        nullptr
    );

    struct register_pass_info llvm_transpilation_info;
    llvm_transpilation_info.pass                         = new llvm_transpilation_pass(g);
    // 2026-12-25：改掛在 GIMPLE 最佳化最後的 optimized pass 之後；
    // LTO 模式下 lto1 的最佳化管線也含此 pass，才能在合併後的 GIMPLE 上轉譯。
    llvm_transpilation_info.reference_pass_name          = "optimized";
    llvm_transpilation_info.ref_pass_instance_number     = 1;
    llvm_transpilation_info.pos_op                       = PASS_POS_INSERT_AFTER;
    register_callback(
        plugin_name,
        PLUGIN_PASS_MANAGER_SETUP,
        NULL,
        &llvm_transpilation_info
    );

    // 2026-12-25：不再於 plugin_init 刪除輸出檔（lto-wrapper／lto1 會多次載入
    // plugin，且 in_lto_p 在 plugin_init 時尚未反映 ltrans 階段）；
    // 由外部驅動程式在啟動前清空 WYRM_IR_OUT。

    return 0;
}
