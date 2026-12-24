#include <riscv.h>

    .altmacro
    .align 2
    .macro SAVE_ALL
    LOCAL _restore_kernel_sp
    LOCAL _save_context

    # If coming from userspace, preserve the user stack pointer and load
    # the kernel stack pointer. If we came from the kernel, sscratch
    # will contain 0, and we should continue on the current stack.
    csrrw sp, sscratch, sp
    bnez sp, _save_context

_restore_kernel_sp:
    csrr sp, sscratch
_save_context:
    addi sp, sp, -36 * REGBYTES
    # save x registers
    STORE x0, 0*REGBYTES(sp)
    STORE x1, 1*REGBYTES(sp)
    STORE x3, 3*REGBYTES(sp)
    STORE x4, 4*REGBYTES(sp)
    STORE x5, 5*REGBYTES(sp)
    STORE x6, 6*REGBYTES(sp)
    STORE x7, 7*REGBYTES(sp)
    STORE x8, 8*REGBYTES(sp)
    STORE x9, 9*REGBYTES(sp)
    STORE x10, 10*REGBYTES(sp)
    STORE x11, 11*REGBYTES(sp)
    STORE x12, 12*REGBYTES(sp)
    STORE x13, 13*REGBYTES(sp)
    STORE x14, 14*REGBYTES(sp)
    STORE x15, 15*REGBYTES(sp)
    STORE x16, 16*REGBYTES(sp)
    STORE x17, 17*REGBYTES(sp)
    STORE x18, 18*REGBYTES(sp)
    STORE x19, 19*REGBYTES(sp)
    STORE x20, 20*REGBYTES(sp)
    STORE x21, 21*REGBYTES(sp)
    STORE x22, 22*REGBYTES(sp)
    STORE x23, 23*REGBYTES(sp)
    STORE x24, 24*REGBYTES(sp)
    STORE x25, 25*REGBYTES(sp)
    STORE x26, 26*REGBYTES(sp)
    STORE x27, 27*REGBYTES(sp)
    STORE x28, 28*REGBYTES(sp)
    STORE x29, 29*REGBYTES(sp)
    STORE x30, 30*REGBYTES(sp)
    STORE x31, 31*REGBYTES(sp)

    # get sr, epc, tval, cause
    # Set sscratch register to 0, so that if a recursive exception
    # occurs, the exception vector knows it came from the kernel
    csrrw s0, sscratch, x0
    csrr s1, sstatus
    csrr s2, sepc
    csrr s3, 0x143
    csrr s4, scause

    STORE s0, 2*REGBYTES(sp)
    STORE s1, 32*REGBYTES(sp)
    STORE s2, 33*REGBYTES(sp)
    STORE s3, 34*REGBYTES(sp)
    STORE s4, 35*REGBYTES(sp)
    .endm

    .macro RESTORE_ALL

    #lab5:填写你在lab5中实现的代码
    #lab3：填写你在lab3中实现的代码，并进行修改补充
    #
    # 恢复顺序：先用 t0 处理 CSR（此时通用寄存器还没恢复，可随意使用），
    #           再恢复 x1/x3..x31，最后恢复 t0 与 sp。
    #
    # 关键：必须维护 sscratch 的闭环
    #   用户态运行期间：sscratch = 本进程内核栈顶（SAVE_ALL 靠它把 trapframe
    #                   建在内核栈上）
    #   内核态运行期间：sscratch = 0（SAVE_ALL 靠它判断 trap 来自内核，
    #                   从而继续使用被打断的内核栈，支持嵌套 trap）
    LOCAL _restore_sscratch_kernel
    LOCAL _restore_sscratch_done

    LOAD t0, 32*REGBYTES(sp)          # 保存的 sstatus
    andi t1, t0, SSTATUS_SPP          # SPP == 0 表示要返回用户态
    bnez t1, _restore_sscratch_kernel
    # 返回用户态：sscratch = trapframe 之上的内核栈顶
    addi t1, sp, 36*REGBYTES
    csrw sscratch, t1
    j _restore_sscratch_done
_restore_sscratch_kernel:
    # 返回内核态：sscratch 必须清 0
    csrw sscratch, x0
_restore_sscratch_done:

    csrw sstatus, t0
    LOAD t0, 33*REGBYTES(sp)          # sepc
    csrw sepc, t0
    # stval / scause 只用于调试观察，不必写回

    # 恢复通用寄存器，x2(sp) 与 x5(t0) 留到最后
    LOAD x1, 1*REGBYTES(sp)
    LOAD x3, 3*REGBYTES(sp)
    LOAD x4, 4*REGBYTES(sp)
    LOAD x6, 6*REGBYTES(sp)
    LOAD x7, 7*REGBYTES(sp)
    LOAD x8, 8*REGBYTES(sp)
    LOAD x9, 9*REGBYTES(sp)
    LOAD x10, 10*REGBYTES(sp)
    LOAD x11, 11*REGBYTES(sp)
    LOAD x12, 12*REGBYTES(sp)
    LOAD x13, 13*REGBYTES(sp)
    LOAD x14, 14*REGBYTES(sp)
    LOAD x15, 15*REGBYTES(sp)
    LOAD x16, 16*REGBYTES(sp)
    LOAD x17, 17*REGBYTES(sp)
    LOAD x18, 18*REGBYTES(sp)
    LOAD x19, 19*REGBYTES(sp)
    LOAD x20, 20*REGBYTES(sp)
    LOAD x21, 21*REGBYTES(sp)
    LOAD x22, 22*REGBYTES(sp)
    LOAD x23, 23*REGBYTES(sp)
    LOAD x24, 24*REGBYTES(sp)
    LOAD x25, 25*REGBYTES(sp)
    LOAD x26, 26*REGBYTES(sp)
    LOAD x27, 27*REGBYTES(sp)
    LOAD x28, 28*REGBYTES(sp)
    LOAD x29, 29*REGBYTES(sp)
    LOAD x30, 30*REGBYTES(sp)
    LOAD x31, 31*REGBYTES(sp)

    LOAD x5, 5*REGBYTES(sp)           # t0 最后恢复（它是上面的中转寄存器）
    LOAD x2, 2*REGBYTES(sp)           # sp 最后恢复，等于丢掉整个 trapframe
    .endm

    .globl __alltraps
    .p2align 2
__alltraps:
    SAVE_ALL

    #lab3:填写你在lab3中完成的代码
    # sp should be the same as before "jal trap"
    # trap() 返回后 sp 仍指向本进程的 trapframe，直接落到 __trapret 恢复现场
    mv a0, sp
    jal trap

    .globl __trapret
__trapret:
    RESTORE_ALL
    # return from supervisor call
    sret
 
    .globl forkrets
forkrets:
    # set stack to this new process's trapframe
    move sp, a0
    j __trapret
