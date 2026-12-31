char msg[] = "cardinal";
int arr[4];
int g;
int add(int a, int b) { return a + b; }
int fib(int n) { if (n < 2) return n; return fib(n - 1) + fib(n - 2); }
int sum(int n) { int s = 0; for (int i = 1; i <= n; i++) { s += i; } return s; }
int strings(void) {
    int i;
    int s = 0;
    for (i = 0; i < 4; i++) arr[i] = i * i;
    for (i = 0; i < 4; i++) s += arr[i];
    char *p = msg;
    while (*p) { s += *p; p++; }
    return s;
}
int ops(int x) {
    int s = 0; int i = 0;
    while (i < 10) {
        i++;
        if (i % 2 == 0) continue;
        if (i > 7) break;
        s += i;
    }
    int z = 0;
    int t = (x > 0) ? x : -x;
    int b = (1 << 4) + (255 >> 2) + (5 & 3) + (5 | 2) + (5 ^ 1);
    int l = !0 + (z && ops(1)) + (1 || ops(1));
    return s + t + b + l;
}
int main(void) { g = 7; return fib(10) + sum(10) + g; }
int inc(int x) { return x + 1; }
int dbl(int x) { return x * 2; }
int (*fn_tbl[2])(int) = { inc, dbl };
int indirect(int i, int x) { return fn_tbl[i](x); }
int sw(int x) {
    switch (x) {
    case 0: return 10;
    case 1: return 20;
    case 2: return 30;
    case 3: return 40;
    default: return 50;
    }
}
int mem_size(void) { return __builtin_wasm_memory_size(0); }
int mem_grow(int pages) { return __builtin_wasm_memory_grow(0, pages); }
