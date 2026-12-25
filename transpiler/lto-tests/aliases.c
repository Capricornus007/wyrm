#include <stdio.h>
#include <string.h>
#include <stdint.h>

/* GCC symbol alias：函式別名（kernel 的 module_init → init_module） */
__attribute__((noinline)) int alias_target(int x) { return x * 3 + 1; }
int alias_fn(int x) __attribute__((alias("alias_target")));

/* 變數別名（同一個 TU 中同名 local static 被 GCC 合併，例如 pirqmap.5／pirqmap.6） */
int alias_var_value = 1234;
extern int alias_var __attribute__((alias("alias_var_value")));

/* GCC 會把布林上下文的 memcmp／strcmp／strncmp 轉成 __builtin_*_eq */
__attribute__((noinline)) int mcmp_eq(const char *a, const char *b, int n) { return memcmp(a, b, n) == 0; }
__attribute__((noinline)) int scmp_eq(const char *a, const char *b) { return strcmp(a, b) == 0; }
__attribute__((noinline)) int sncmp_eq(const char *a, const char *b, int n) { return strncmp(a, b, n) == 0; }

/* GCC optimized GIMPLE 仍保留的 bswap builtin */
__attribute__((noinline)) uint16_t b16(uint16_t x) { return __builtin_bswap16(x); }
__attribute__((noinline)) uint32_t b32(uint32_t x) { return __builtin_bswap32(x); }
__attribute__((noinline)) uint64_t b64(uint64_t x) { return __builtin_bswap64(x); }

/* GCC 17 會把 sprintf("%lu") 改寫成 __gcc_ultoa；wyrm-lto 必須關掉它 */
__attribute__((noinline)) int fmt_ul(char *buf, unsigned long v) { return sprintf(buf, "%lu", v); }

int main(int argc, char **argv) {
    char x[8] = "abcdefg";
    char y[8] = "abcdefg";
    char z[8] = "abcdxfg";
    int n = argc + 4;
    alias_var_value += argc;
    alias_var += 1;
    printf("alias=%d,%d,%d var=%d,%d\n", alias_target(2), alias_fn(3), alias_fn(4), alias_var_value, alias_var);
    printf("cmp=%d,%d,%d,%d,%d,%d\n", mcmp_eq(x, y, n), mcmp_eq(x, z, n),
           scmp_eq("ab", "ab"), scmp_eq("ab", "ac"),
           sncmp_eq(x, y, n), sncmp_eq(x, z, n));
    printf("bswap=%u,%u,%llu\n", (unsigned)b16(0x1234u), (unsigned)b32(0x12345678u),
           (unsigned long long)b64(0x0123456789abcdefULL));
    char buf[32];
    int fl = fmt_ul(buf, 123456789UL);
    printf("fmt=%d,%s\n", fl, buf);
    return 0;
}
