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
#include <options.h>
#include <except.h>
#include <gimple-ssa.h>
#include <tree-dfa.h>
#include <tree-ssanames.h>
#include <gimple-iterator.h>
#include <gimple-pretty-print.h>
#include <lto-streamer.h>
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

// 2026-12-26：GCC 在 LTO 單一 partition 下會把同名的 static 符號改名為
// <name>.lto_priv.N（例如 io_serial_in 有 arch/x86/kernel/early_printk.c 與
// drivers/tty/serial/8250/8250_port.c 兩份），但檔案範圍 asm 的字串仍寫原始
// 名稱（例如 ANNOTATE_NOENDBR_SYM(io_serial_in)）。這會讓
// .discard.annotate_insn 的 reloc 指向未定義符號，objtool 報
// 「bad .discard.annotate_insn entry: N of type 1」。
// 因此在 LTO 模式下，把 asm 字串中的識別字換成 GCC 標記 ref_by_asm／
// must_remain_in_tu_name 的唯一候選（即被 asm 指到的原始 static 符號）。
// 若該名稱本身就是 asm 自己定義的標籤（例如 BTF_ID_LIST 的 bpf_lsm_hooks），
// 絕不替換。
static std::string rewrite_asm_renamed_symbols(
    const std::string& text,
    const std::unordered_map<std::string, int>& asm_ref_count,
    const std::unordered_map<std::string, std::string>& asm_ref_rename,
    const std::unordered_set<std::string>& asm_defined
) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while(i < text.size()) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        bool is_alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if(is_alpha || c == '_') {
            size_t j = i + 1;
            while(j < text.size()) {
                unsigned char d = static_cast<unsigned char>(text[j]);
                bool is_alnum = (d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z') ||
                                (d >= '0' && d <= '9');
                if(!is_alnum && d != '_') break;
                j++;
            }
            std::string ident = text.substr(i, j - i);
            const std::string* repl = nullptr;
            if(!asm_defined.count(ident)) {
                auto ait = asm_ref_count.find(ident);
                if(ait != asm_ref_count.end() && ait->second == 1) {
                    auto it = asm_ref_rename.find(ident);
                    if(it != asm_ref_rename.end()) repl = &it->second;
                }
            }
            if(repl) out += *repl;
            else out += ident;
            i = j;
        } else {
            out += text[i];
            i++;
        }
    }
    return out;
}

// 2026-12-26：收集 module asm 自己定義的符號名稱（標籤 `name:` 以及
// `.globl name`／`.global name`／`.weak name` 等指令的運算元），
// 避免把 asm 對自己符號的引用也改寫掉。
static void collect_asm_defined_names(
    const std::string& text,
    std::unordered_set<std::string>& out
) {
    auto ident_start = [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               ch == '_';
    };
    auto ident_char = [&](unsigned char ch) {
        return ident_start(ch) || (ch >= '0' && ch <= '9');
    };
    size_t i = 0;
    while(i < text.size()) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if(c == '.') {
            size_t j = i + 1;
            while(j < text.size() && ident_char(static_cast<unsigned char>(text[j]))) j++;
            std::string dir = text.substr(i + 1, j - i - 1);
            if(dir == "globl" || dir == "global" || dir == "weak" ||
               dir == "local" || dir == "hidden" || dir == "protected" ||
               dir == "internal" || dir == "set" || dir == "equ") {
                size_t k = j;
                while(k < text.size() &&
                      (text[k] == ' ' || text[k] == '\t' || text[k] == '\n')) k++;
                if(k < text.size() && ident_start(static_cast<unsigned char>(text[k]))) {
                    size_t l = k + 1;
                    while(l < text.size() &&
                          ident_char(static_cast<unsigned char>(text[l]))) l++;
                    out.insert(text.substr(k, l - k));
                    i = l;
                    continue;
                }
            }
            i = j;
        } else if(ident_start(c)) {
            size_t j = i + 1;
            while(j < text.size() &&
                  ident_char(static_cast<unsigned char>(text[j]))) j++;
            size_t k = j;
            while(k < text.size() &&
                  (text[k] == ' ' || text[k] == '\t' || text[k] == '\n')) k++;
            if(k < text.size() && text[k] == ':') {
                out.insert(text.substr(i, j - i));
            }
            i = j;
        } else {
            i++;
        }
    }
}

// 2026-12-25：把檔案範圍 asm（例如核心 EXPORT_SYMBOL 的 .export_symbol）
// 從 symtab 取出。GCC 會在 output_in_order() 之後清掉 asm 節點，因此必須在
// IPA pass 結束的回呼就先收集，不能等到 PLUGIN_FINISH_UNIT。
static void collect_toplevel_asm() {
    if(!symtab) return;
    const bool debug = std::getenv("WYRM_DEBUG_ASM_RENAME") != nullptr;
    std::unordered_map<std::string, int> asm_ref_count;
    std::unordered_map<std::string, std::string> asm_ref_rename;
    const std::string priv_suffix = ".lto_priv.";
    symtab_node* node;
    FOR_EACH_SYMBOL(node) {
        if(!node->definition) continue;
        const char* nm = node->name();
        const char* an = node->asm_name();
        if(!nm || !an) continue;
        std::string orig(nm), asmname(an);
        if(orig == asmname) continue;
        if(asmname.size() <= orig.size() + priv_suffix.size()) continue;
        if(asmname.compare(0, orig.size(), orig) != 0) continue;
        if(asmname.compare(orig.size(), priv_suffix.size(), priv_suffix) != 0) continue;
        if(node->ref_by_asm || node->must_remain_in_tu_name) {
            asm_ref_count[orig]++;
            asm_ref_rename[orig] = asmname;
        }
        if(debug) {
            fprintf(stderr, "WYRM_ASM_RENAME wpa=%s order=%d %s -> %s (file=%s src=%s) ref_by_asm=%d must_name=%d must_body=%d\n",
                    flag_wpa ? flag_wpa : "-", node->order,
                    orig.c_str(), asmname.c_str(),
                    node->lto_file_data && node->lto_file_data->file_name
                        ? node->lto_file_data->file_name : "?",
                    node->decl ? DECL_SOURCE_FILE(node->decl) : "?",
                    node->ref_by_asm, node->must_remain_in_tu_name,
                    node->must_remain_in_tu_body);
        }
    }
    std::vector<std::string> texts;
    for(asm_node* an = symtab->first_asm_symbol(); an;
        an = static_cast<asm_node*>(an->next)) {
        tree asm_str = an->asm_str;
        if(asm_str && TREE_CODE(asm_str) == ADDR_EXPR) {
            asm_str = TREE_OPERAND(asm_str, 0);
        }
        if(asm_str && TREE_CODE(asm_str) == STRING_CST) {
            std::string text(
                TREE_STRING_POINTER(asm_str),
                TREE_STRING_LENGTH(asm_str)
            );
            while(!text.empty() && text.back() == '\0') text.pop_back();
            if(!text.empty()) texts.push_back(std::move(text));
        }
    }
    std::unordered_set<std::string> asm_defined;
    for(const auto& text : texts) {
        collect_asm_defined_names(text, asm_defined);
    }
    if(debug) {
        fprintf(stderr, "WYRM_ASM_STAT asm_nodes=%zu asm_defined=%zu ref_bases=%zu\n",
                texts.size(), asm_defined.size(), asm_ref_count.size());
        for(const auto& [n, cnt] : asm_ref_count) {
            fprintf(stderr, "WYRM_ASM_REFBASE %s count=%d old=%s new=%s asm_defined=%d\n",
                    n.c_str(), cnt, n.c_str(), asm_ref_rename[n].c_str(),
                    (int)asm_defined.count(n));
        }
    }
    for(auto& text : texts) {
        text = rewrite_asm_renamed_symbols(
            text, asm_ref_count, asm_ref_rename, asm_defined
        );
        wyrm_globals::module_asms.push_back(std::move(text));
    }
}

static void load_wyrm_options();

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
        // 2026-12-26：除錯用，確認 LTO 時每個函式的 target options
        // （-msse／-msse2 只套用在 amdgpu display 的 FPU 編譯單元）。
        if(std::getenv("WYRM_DEBUG_TARGET")) {
            cl_target_option* to = target_opts_for_fn(fun->decl);
            HOST_WIDE_INT isa = to ? to->x_ix86_isa_flags : 0;
            int tf = to ? to->x_target_flags : 0;
            tree spec = DECL_FUNCTION_SPECIFIC_TARGET(fun->decl);
            fprintf(stderr,
                    "WYRM_TARGET pid=%d fn=%s spec=%d isa=%llx sse=%d sse2=%d tf=%x x87=%d global=%llx gsse=%d gsse2=%d\n",
                    (int)getpid(), get_name(fun->decl), spec ? 1 : 0,
                    (unsigned long long)isa,
                    (int)((isa & OPTION_MASK_ISA_SSE) != 0),
                    (int)((isa & OPTION_MASK_ISA_SSE2) != 0),
                    (unsigned)tf,
                    (int)((tf & MASK_80387) != 0),
                    (unsigned long long)global_options.x_ix86_isa_flags,
                    (int)((global_options.x_ix86_isa_flags & OPTION_MASK_ISA_SSE) != 0),
                    (int)((global_options.x_ix86_isa_flags & OPTION_MASK_ISA_SSE2) != 0));
        }
        // 2026-12-26：第一個函式進入 pass 時重新讀取 global_options（lto1 已於
        // 此時完成 LTO 選項合併），並更新 clang 旗標檔。
        static bool runtime_options_loaded = false;
        if(!runtime_options_loaded) {
            runtime_options_loaded = true;
            load_wyrm_options();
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

        // 2026-12-25：除錯用：WYRM_DUMP_FN=<函式名> 時，在轉換前把該函式的
        // optimized GIMPLE 印到 stderr，方便定位未支援的節點。
        if(const char* dump_fn = std::getenv("WYRM_DUMP_FN")) {
            if(std::string(dump_fn) == get_name(fun->decl)) {
                fprintf(stderr, "============= DUMP %s =============\n", get_name(fun->decl));
                dump_function_to_file(fun->decl, stderr, TDF_ALL_VALUES);
                fprintf(stderr, "============= END DUMP %s =============\n", get_name(fun->decl));
            }
        }
        bimple::function function = simple_gimple_to_bimple_converter().generate_function(fun);
        if(verbose) {
            std::cerr<<function.to_string(true)<<std::endl;
        }
        std::string x = llvm_codegen{}.generate(function);
        if(verbose) {
            std::cerr<<x;
        }
        if(function.is_used) {
            wyrm_globals::compiler_used.insert(function.identifier);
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

// 2026-12-26：從 GCC 目前生效的 global_options 讀取 Wyrm 需要轉成 LLVM IR
// 屬性的選項（含 LTO 連結階段由 lto1 載入的選項）。plugin_init 時部分 LTO
// 選項可能尚未完全套用，因此在第一個函式 pass 與 PLUGIN_FINISH_UNIT 會再呼叫
// 一次。
static void load_wyrm_options() {
    // 2026-12-25：非 PIC（核心 -fno-PIE -mcmodel=kernel）時標記 dso_local，
    // 與 clang 一致，也讓 inline asm 的 "i" constraint 接受符號位址。
    wyrm_globals::dso_local = (global_options.x_flag_pic == 0);
    // 2026-12-26：直接讀 GCC 實際生效的選項。LTO 最後連結（lto1）時，
    // GCC 的 lto-wrapper 會把各 LTO 物件 .gnu.lto_.opts 裡的選項（包含
    // -fcf-protection=branch、-mfunction-return=thunk-extern、
    // -fpatchable-function-entry=16,16、-mstack-protector-guard-* 等）還原到
    // global_options，即使 LDFINAL 命令列本身沒帶這些旗標也一樣。
    const bool cf_branch =
        (global_options.x_flag_cf_protection & CF_BRANCH) != 0 ||
        (std::getenv("WYRM_CF_PROTECTION_BRANCH") &&
         std::atoi(std::getenv("WYRM_CF_PROTECTION_BRANCH")) != 0);
    wyrm_globals::cf_protection_branch = cf_branch;
    wyrm_globals::function_return_thunk_extern =
        global_options.x_ix86_function_return == indirect_branch_thunk_extern;
    wyrm_globals::no_red_zone =
        (global_options.x_target_flags & MASK_NO_RED_ZONE) != 0;
    wyrm_globals::stack_protect_mode =
        static_cast<int>(global_options.x_flag_stack_protect);
    // 2026-12-26：-pg 是否真的生效要看模式：
    // - lto1（vmlinux.o／模組 LTO 連結）：GCC 的 lto1 不會從 .gnu.lto_.opts
    //   還原 -p，但 kernel LTO 連結需要 __fentry__ 呼叫（-mfentry 為 x86-64
    //   預設）；用 -mfentry／-mrecord-mcount（核心預設兩者皆有）決定。
    // - 單一 TU（-fno-lto，例如 vDSO）：必須真的帶 -pg（x_profile_flag），
    //   否則與 GCC 一樣不產生 __fentry__；vDSO 沒有 -pg，加了會連結失敗
    //   （__fentry__ 未定義、__mcount_loc 需要 -fPIC）。
    wyrm_globals::profile_fentry = in_lto_p
        ? (global_options.x_flag_fentry != 0 &&
           global_options.x_flag_record_mcount != 0)
        : (global_options.x_profile_flag != 0);
    wyrm_globals::record_mcount =
        global_options.x_flag_record_mcount != 0;
    if(global_options.x_ix86_stack_protector_guard_reg_str) {
        wyrm_globals::stack_protector_guard_reg =
            global_options.x_ix86_stack_protector_guard_reg_str;
    }
    if(global_options.x_ix86_stack_protector_guard_symbol_str) {
        wyrm_globals::stack_protector_guard_symbol =
            global_options.x_ix86_stack_protector_guard_symbol_str;
    }
    if(global_options.x_ix86_stack_protector_guard_offset_str) {
        wyrm_globals::stack_protector_guard_offset =
            global_options.x_ix86_stack_protector_guard_offset_str;
    }
    auto parse_patchable = [](const char* s, int* entry, int* prefix) {
        if(!s || !*s) return false;
        char* end = nullptr;
        long n = std::strtol(s, &end, 10);
        long m = (end && *end == ',') ? std::strtol(end + 1, nullptr, 10) : 0;
        if(n < 0) n = 0;
        if(m < 0) m = 0;
        if(m > n) m = 0;
        *entry = static_cast<int>(n - m);
        *prefix = static_cast<int>(m);
        return true;
    };
    int pfe_entry = -1, pfe_prefix = -1;
    if(!parse_patchable(global_options.x_flag_patchable_function_entry,
                         &pfe_entry, &pfe_prefix)) {
        if(const char* v = std::getenv("WYRM_PATCHABLE_FUNCTION_ENTRY")) {
            parse_patchable(v, &pfe_entry, &pfe_prefix);
        }
    }
    wyrm_globals::patchable_function_entry = pfe_entry;
    wyrm_globals::patchable_function_prefix = pfe_prefix;
    // 2026-12-26：除錯用環境變數，確認 plugin_init／lto1 pass 時的選項。
    if(std::getenv("WYRM_DEBUG_OPTIONS")) {
        fprintf(stderr,
            "WYRM_OPTIONS pid=%d in_lto=%d cf=%d ret=%d pfe=%d pfp=%d rawpfe=%s "
            "noredzone=%d ssp=%d fentry=%d profile=%d mcount=%d pic=%d "
            "cmodel=%d stkalign=%d guard=%s sym=%s\n",
            (int)getpid(), (int)in_lto_p,
            static_cast<int>(wyrm_globals::cf_protection_branch),
            static_cast<int>(wyrm_globals::function_return_thunk_extern),
            wyrm_globals::patchable_function_entry,
            wyrm_globals::patchable_function_prefix,
            global_options.x_flag_patchable_function_entry
                ? global_options.x_flag_patchable_function_entry : "(null)",
            static_cast<int>(wyrm_globals::no_red_zone),
            wyrm_globals::stack_protect_mode,
            static_cast<int>(wyrm_globals::profile_fentry),
            global_options.x_profile_flag,
            static_cast<int>(wyrm_globals::record_mcount),
            global_options.x_flag_pic,
            static_cast<int>(global_options.x_ix86_cmodel),
            global_options.x_ix86_preferred_stack_boundary_arg,
            wyrm_globals::stack_protector_guard_reg.c_str(),
            wyrm_globals::stack_protector_guard_symbol.c_str());
    }
    // 2026-12-26：LTO 最後連結時，wyrm-lto 的命令列沒有每編譯單元的
    // codegen 旗標（-mcmodel=kernel、-mno-sse、-mretpoline-external-thunk、
    // -mharden-sls=all 等），但 clang 讀 .ll 時仍需要這些 TargetMachine
    // 選項。由 plugin 依 global_options 寫出 clang 旗標檔，wyrm-lto 再附加。
    if(const char* flags_path = std::getenv("WYRM_CLANG_FLAGS_OUT");
       flags_path && *flags_path) {
        std::ofstream f(flags_path);
        if(f) {
            switch(global_options.x_ix86_cmodel) {
                case CM_32: f << "-mcmodel=32\n"; break;
                case CM_SMALL: f << "-mcmodel=small\n"; break;
                case CM_KERNEL: f << "-mcmodel=kernel\n"; break;
                case CM_MEDIUM: f << "-mcmodel=medium\n"; break;
                case CM_LARGE: f << "-mcmodel=large\n"; break;
                default: break;
            }
            if(global_options.x_target_flags & MASK_NO_RED_ZONE) {
                f << "-mno-red-zone\n";
            }
            if(global_options.x_ix86_preferred_stack_boundary_arg > 0) {
                int bytes = 1 << global_options.x_ix86_preferred_stack_boundary_arg;
                f << "-mstack-alignment=" << bytes << "\n";
            }
            // 2026-12-26：模組層一律用核心基準（無 SSE／MMX／x87 等）。
            // LTO 會把 amdgpu display 的 FPU 編譯單元（-msse -msse2
            // -mhard-float）與一般核心程式碼合併在同一個 module，且
            // global_options 會依目前函式變動；若用第一個函式的 ISA
            // 決定模組旗標，可能讓所有非 FPU 函式也帶 SSE。個別 FPU 函式
            // 由 LLVM IR 的 "target-features" 屬性逐函式覆寫。
            f << "-mno-sse\n";
            f << "-mno-sse2\n";
            f << "-mno-sse4a\n";
            f << "-mno-mmx\n";
            f << "-mno-3dnow\n";
            f << "-mno-avx\n";
            f << "-mno-avx2\n";
            f << "-mno-80387\n";
            f << "-mno-fp-ret-in-387\n";
            if(global_options.x_flag_skip_rax_setup) {
                f << "-mskip-rax-setup\n";
            }
            switch(global_options.x_ix86_indirect_branch) {
                case indirect_branch_thunk_extern:
                    f << "-mretpoline-external-thunk\n"; break;
                case indirect_branch_thunk:
                case indirect_branch_thunk_inline:
                    f << "-mretpoline\n"; break;
                default: break;
            }
            switch(global_options.x_ix86_harden_sls) {
                case harden_sls_return:
                    f << "-mharden-sls=return\n"; break;
                case harden_sls_indirect_jmp:
                    f << "-mharden-sls=indirect-jmp\n"; break;
                case harden_sls_all:
                    f << "-mharden-sls=all\n"; break;
                default: break;
            }
            if(!global_options.x_flag_jump_tables) {
                f << "-fno-jump-tables\n";
            }
            if(!global_options.x_flag_asynchronous_unwind_tables) {
                f << "-fno-asynchronous-unwind-tables\n";
            }
            if(global_options.x_flag_pic == 0) {
                f << "-fno-PIE\n";
            }
            f.close();
        }
    }
}

int plugin_init(struct plugin_name_args* plugin_info, struct plugin_gcc_version* version) {
    load_wyrm_options();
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

    // 2026-12-25：output_in_order() 會清掉 toplevel asm 節點，必須在
    // IPA pass 結束時（clear_asm_symbols 之前）就先收集。
    register_callback(
        plugin_name,
        PLUGIN_ALL_IPA_PASSES_END,
        [](void* /*gcc_data*/, void* /*user_data*/) {
            collect_toplevel_asm();
        },
        nullptr
    );
    register_callback(
        plugin_name,
        PLUGIN_FINISH_UNIT,
        [](void* /*gcc_data*/, void* /*user_data*/) {
            // 2026-12-25：LTO 模式下 cc1 階段不輸出 IR（由 lto1 的 pass 統一輸出），
            // 否則每個 cc1 都會把全域變數寫進同一個檔案。
            if(std::getenv("WYRM_LTO_ONLY") && !in_lto_p) {
                return;
            }
            // 2026-12-25：補上未被任何函式引用的全域／靜態變數定義。
            simple_gimple_to_bimple_converter converter;
            llvm_codegen codegen;
            for(auto& g : converter.generate_globals()) {
                codegen.declare_global(g);
            }
            for(auto& a : converter.generate_aliases()) {
                codegen.declare_alias(a.name, a.target, a.type, a.is_function);
            }
            // 若 IPA 回呼沒有先收集到（例如未跑 IPA 的呼叫情境），再試一次。
            if(wyrm_globals::module_asms.empty()) {
                collect_toplevel_asm();
            }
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
