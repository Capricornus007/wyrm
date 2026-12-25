#include <stdio.h>
int statics_a(int x);
int statics_b(int x);
int main(void) {
    printf("a=%d b=%d a2=%d b2=%d\n",
           statics_a(5), statics_b(5), statics_a(5), statics_b(5));
    return 0;
}
