#include <mmu.h>
#include <memlayout.h>

    .section .text,"ax",%progbits
    .globl kern_entry
kern_entry:
    # a0: hartid
    # a1: dtb physical address
    # save hartid and dtb address
    la t0, boot_hartid
    sd a0, 0(t0)
    la t0, boot_dtb
    sd a1, 0(t0)
    # t0 := 三级页表的虚拟地址
    lui     t0, %hi(boot_page_table_sv39)
    # t1 := 0xffffffff40000000 即虚实映射偏移量
    li      t1, 0xffffffffc0000000 - 0x80000000
    # t0 减去虚实映射偏移量 0xffffffff40000000，变为三级页表的物理地址
    sub     t0, t0, t1
    # t0 >>= 12，变为三级页表的物理页号
    srli    t0, t0, 12

    # t1 := 8 << 60，设置 satp 的 MODE 字段为 Sv39
    li      t1, 8 << 60
    # 将刚才计算出的预设三级页表物理页号附加到 satp 中
    or      t0, t0, t1
    # 将算出的 t0(即新的MODE|页表基址物理页号) 覆盖到 satp 中
    csrw    satp, t0
    # 使用 sfence.vma 指令刷新 TLB
    sfence.vma
    # 从此进入 Sv39 分页模式：
    #   * 低半区 0x80000000 由索引 2 恒等映射，所以当前 PC(0x80200000) 仍可执行；
    #   * 高半区 0xffffffffc0000000 由索引 511 映射到 0x80000000，
    #     下面的 lui/jr 跳过去之后用的就是内核的虚拟地址。
    
    # 我们在虚拟内存空间中：随意将 sp 设置为虚拟地址！
    lui sp, %hi(bootstacktop)

    # 我们在虚拟内存空间中：随意跳转到虚拟地址！
    # 跳转到 kern_init
    lui t0, %hi(kern_init)
    addi t0, t0, %lo(kern_init)
    jr t0

.section .data
    # .align 2^12
    .align PGSHIFT
    .global bootstack
bootstack:
    .space KSTACKSIZE
    .global bootstacktop
bootstacktop:

.section .data
    # 由于我们要把这个页表放到一个页里面，因此必须 12 位对齐
    .align PGSHIFT
    .global boot_page_table_sv39
# 分配 4KiB 内存给预设的三级页表（512 项）
boot_page_table_sv39:
    # 索引 0/1：0x00000000 与 0x40000000 两个 1G 区间不映射
    .zero 8 * 2

    # 索引 2：恒等映射 0x80000000 起的 1G —— 这一项是必须的！
    # csrw satp 之后，"取下一条指令"用的已经是新页表，而此刻 PC 还是物理
    # 地址 0x80200000（低半区）。如果这里不恒等映射，就会立刻触发
    # instruction page fault，而 stvec 此时还是 0（idt_init 尚未执行），
    # CPU 跳到 0 号地址后无限 trap —— 表现就是 QEMU 静默卡死、没有任何输出。
    .quad (0x80000 << 10) | 0xcf # VRWXAD: PA 0x80000000

    # 索引 3..510：其余 1G 区间不映射
    .zero 8 * 508

    # 索引 511：0xffffffff_c0000000 映射到 0x80000000（1G），
    # 即内核与 KADDR(pa) 所在的高半区
    .quad (0x80000 << 10) | 0xcf # VRWXAD

    .global boot_hartid
boot_hartid:
    .quad 0
    .global boot_dtb
boot_dtb:
    .quad 0
