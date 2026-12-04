/* 测试样本：多文件、static 函数、内联、有初值的全局变量(.data：装载地址在 Flash，运行地址在 RAM) */
#include "sub/b.h"
volatile int g_x;
int g_arr[8];
int g_init[4] = {1, 2, 3, 4};
const unsigned g_product_id __attribute__((section(".product_id"), used)) = 0x12345678;
static int helper(int v) { for (int i = 0; i < 8; i++) g_arr[i] += v * i + g_init[i & 3]; return g_arr[3]; }
int compute(int n) { int s = 0; for (int i = 0; i < n; i++) { s += helper(i); s ^= inl(s); } return s; }
void _start(void) { for (;;) { g_x = compute(g_x); g_x += other(g_x); } }
