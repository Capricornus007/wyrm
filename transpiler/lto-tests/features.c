#include <stdio.h>
#include <string.h>
#include <stdint.h>
struct Point { int x; int y; long z; };
struct BF { unsigned a:3; unsigned b:5; int c:7; unsigned d:17; int e; };
union U { int i; unsigned u; unsigned char b[4]; };
struct Point gp = {11, 22, 33};
int garr[4] = {5, 6, 7, 8};
char gstr[8] = "wyrm";
int *gptr = 0;
static int scounter = 100;
__attribute__((noinline)) void setp(struct Point *p, int a, int b, long c) { p->x = a; p->y = b; p->z = c; }
__attribute__((noinline)) int getp(const struct Point *p) { return p->x * 100 + p->y + (int)p->z; }
__attribute__((noinline)) void copyp(struct Point *dst, const struct Point *src) { *dst = *src; }
__attribute__((noinline)) unsigned bf_get(const struct BF *bf) { return bf->a + bf->b * 10 + (unsigned)(bf->c + 100) * 1000 + bf->d; }
__attribute__((noinline)) void bf_set(struct BF *bf, unsigned a, unsigned b, int c, unsigned d) { bf->a = a; bf->b = b; bf->c = c; bf->d = d; }
__attribute__((noinline)) int sw(int x) {
    switch(x) {
        case 0: return 100; case 1: return 101; case 2: return 102; case 3: return 103;
        case 4: return 104; case 5: return 105; case 6: return 106; case 7: return 107;
        case 8: return 108; case 9: return 109; case 10: return 110; case 11: return 111;
        case 12: return 112; case 13: return 113; case 14: return 114; case 15: return 115;
        case 16: return 116; case 17: return 117; case 18: return 118; case 19: return 119;
        case 20: return 120; case 21: return 121; case 22: return 122; case 23: return 123;
        case 24: return 124; case 25: return 125; case 26: return 126; case 27: return 127;
        case 28: return 128; case 29: return 129; case 30: return 130;
        case -1: return -100;
        default: return -1;
    }
}
__attribute__((noinline)) int asm_add(int x, int y) {
    int r;
    __asm__ volatile("addl %1, %0" : "=r"(r) : "r"(x), "0"(y));
    return r;
}
__attribute__((noinline)) int asm_rw(int x) {
    __asm__ volatile("addl $5, %0" : "+r"(x));
    return x;
}
__attribute__((noinline)) int asm_mem(int *p) {
    int v;
    __asm__ volatile("movl (%1), %0" : "=r"(v) : "r"(p) : "memory");
    return v;
}
__attribute__((noinline)) int asm_mem_out(int *p) {
    __asm__ volatile("addl $5, %0" : "+m"(*p) : : "memory");
    return *p;
}
__attribute__((noinline)) int asm_mem_in(int *p) {
    int v;
    __asm__ volatile("movl %1, %0" : "=r"(v) : "m"(*p));
    return v;
}
__attribute__((noinline)) int asm_flags(int x, int y) {
    _Bool eq;
    __asm__ volatile("cmpl %2, %1" : "=@ccz"(eq) : "r"(x), "r"(y));
    return eq ? 1 : 0;
}
__attribute__((noinline)) unsigned long shift_mix(unsigned long x, int i) {
    return x << (i & 63);
}
__attribute__((noinline)) int bool_cast(int x) {
    _Bool b = x;
    return (int)b + (int)b * 10 + (b ? 100 : 0);
}
__attribute__((noinline)) int bool_cast_ptr(int *p) {
    _Bool b = p;
    return b ? 7 : -7;
}
register unsigned long test_sp asm("rsp");
__attribute__((noinline)) int sp_nonzero(void) {
    unsigned long sp = test_sp;
    return sp != 0;
}
__attribute__((noinline)) int sp_asm(int x) {
    int r;
    __asm__ volatile("movl %2, %0" : "=r"(r), "+r"(test_sp) : "r"(x));
    return r;
}
int main(int argc, char **argv) {
    struct Point p, q;
    setp(&p, argc + 1, 2, 3);
    copyp(&q, &p);
    printf("p=%d q=%d gp=%d garr=%d gstr=%s gptr=%d\n", getp(&p), getp(&q), getp(&gp),
           garr[0] + garr[1] + garr[2] + garr[3], gstr, gptr != 0);
    struct BF bf = {5, 17, -3, 70000, 9};
    printf("bf=%u\n", bf_get(&bf));
    bf_set(&bf, 1, 2, -5, 131071);
    printf("bf2=%u\n", bf_get(&bf));
    union U u;
    u.u = 0x04030201u;
    printf("u=%d %d %d %d\n", (int)u.b[0], (int)u.b[1], (int)u.b[2], (int)u.b[3]);
    int s = 0;
    for (int i = -2; i < 33; i++) s += sw(i);
    printf("sw=%d\n", s);
    int garr2[2] = {100, 200};
    printf("asm=%d rw=%d mem=%d out=%d in=%d flags=%d,%d shift=%lu\n",
           asm_add(10, 20), asm_rw(7), asm_mem(&garr[2]),
           asm_mem_out(&garr2[1]), asm_mem_in(&garr2[0]),
           asm_flags(3, 3), asm_flags(3, 4),
           shift_mix(0x123456789abcdef0UL, 12));
    printf("bool=%d,%d,%d,%d ptr=%d,%d\n",
           bool_cast(0), bool_cast(1), bool_cast(3), bool_cast(257),
           bool_cast_ptr(&garr[0]), bool_cast_ptr((int *)0));
    printf("sp=%d,%d\n", sp_nonzero(), sp_asm(42));
    scounter += argc;
    printf("scounter=%d\n", scounter);
    unsigned __int128 big = ((unsigned __int128)1 << 100) + 3;
    printf("big=%d\n", (int)(big >> 100));
    return 0;
}
