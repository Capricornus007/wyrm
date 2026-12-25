#include <stdio.h>
struct P { int x; int y; long z; };
struct Big { long a[6]; };
struct P mk(int x, int y, long z) { struct P p = {x, y, z}; return p; }
long sum(struct P p) { return p.x + p.y + p.z; }
long bigsum(struct Big b) { long s = 0; for(int i=0;i<6;i++) s += b.a[i]; return s; }
struct P add(struct P a, struct P b) { return mk(a.x+b.x, a.y+b.y, a.z+b.z); }
double fadd(double a, float b, int c) { return a + (double)b + (double)c; }
int cmp(double a, double b) { return a < b ? -1 : (a > b ? 1 : 0); }
int main(int argc, char** argv) {
    struct P p = mk(argc+1, 2, 3);
    struct P q = add(p, mk(10, 20, 30));
    struct Big b = {{1,2,3,4,5,6}};
    printf("p=%d,%d,%ld q=%d,%d,%ld sum=%ld big=%ld\n", p.x,p.y,p.z,q.x,q.y,q.z,sum(q),bigsum(b));
    printf("f=%.2f cmp=%d,%d,%d\n", fadd(1.5, 2.25f, 3), cmp(1.0,2.0), cmp(2.0,2.0), cmp(3.0,2.0));
    return 0;
}
