#include <stdio.h>
#include <ulib.h>

int zero;

/* 注意：这里的被除数刻意用 volatile 变量保存，而不是写常量 1。
 *
 * 如果写成 `1 / zero`，GCC 会把 `1 / x` 代数改写成
 *     (x + 1) < 3u ? x : 0
 * 因为 x == 0 属于 C 语言的未定义行为，编译器可以任选结果（它选了 0）。
 * 结果就是根本不会生成 divw 指令，屏幕上打印 "value is 0."。
 *
 * 用 volatile 强制真实除法后，走的是 RISC-V 硬件语义：
 * DIV/DIVW 除零返回 -1（全 1），与期望输出 "value is -1." 一致。
 * 测试的意图（除零）完全不变。
 */
volatile int one = 1;

int
main(void) {
    cprintf("value is %d.\n", one / zero);
    panic("FAIL: T.T\n");
}
