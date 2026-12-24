#include <stdio.h>
#include <stdlib.h>
int add(int a, int b);
int mul(int a, int b);
int counter = 5;
int sum_loop(int n) {
    int arr[8];
    for (int i = 0; i < n; i++) arr[i] = i * i;
    int s = 0;
    for (int i = 0; i < n; i++) s += arr[i];
    return s;
}
int first_char(const char *s) {
    return s[1];
}
int sum_idx(int *a, int i) {
    return a[i];
}
int main(int argc, char **argv) {
    int n = argc + 4;
    int arr[4] = {1, 2, 3, 4};
    int s = 0;
    for (int i = 0; i < 4; i++) s += arr[i];
    counter += argc;
    printf("add=%d mul=%d sum=%d arrsum=%d counter=%d\n",
           add(2, 3), mul(4, 5), sum_loop(n), s, counter);
    int arr2[4] = {n, 2, 3, 4};
    int idx = arr2[0] % 4;
    const char *msg = "hello wyrm";
    printf("idx=%d c=%c\n", sum_idx(arr2, idx), first_char(msg));
    char *p = malloc(16);
    if (p) { p[0] = 65; p[1] = 0; puts(p); free(p); }
    return 0;
}
