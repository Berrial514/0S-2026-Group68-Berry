#include <unistd.h>
#include <proc.h>
#include <syscall.h>
#include <trap.h>
#include <stdio.h>
#include <pmm.h>
#include <assert.h>
#include <error.h>
#include <clock.h>

//lab5 请补充你在lab5中的代码


static int sys_exit(uint64_t arg[]);
static int sys_fork(uint64_t arg[]);
static int sys_wait(uint64_t arg[]);
static int sys_exec(uint64_t arg[]);
static int sys_yield(uint64_t arg[]);
static int sys_kill(uint64_t arg[]);
static int sys_getpid(uint64_t arg[]);
static int sys_putc(uint64_t arg[]);
static int sys_pgdir(uint64_t arg[]);

static int sys_gettime(uint64_t arg[]){
    return (int)ticks*10;
}
static int sys_lab6_set_priority(uint64_t arg[]){
    uint64_t priority = (uint64_t)arg[0];
    lab6_set_priority(priority);
    return 0;
}
static int (*syscalls[])(uint64_t arg[]) = {
    [SYS_exit]              sys_exit,
    [SYS_fork]              sys_fork,
    [SYS_wait]              sys_wait,
    [SYS_exec]              sys_exec,
    [SYS_yield]             sys_yield,
    [SYS_kill]              sys_kill,
    [SYS_getpid]            sys_getpid,
    [SYS_putc]              sys_putc,
    [SYS_pgdir]             sys_pgdir,
    [SYS_gettime]           sys_gettime,
    [SYS_lab6_set_priority]  sys_lab6_set_priority,
};

#define NUM_SYSCALLS        ((sizeof(syscalls)) / (sizeof(syscalls[0])))




static int
sys_exit(uint64_t arg[])
{
    return do_exit((int)arg[0]);
}

static int
sys_fork(uint64_t arg[])
{
    struct trapframe *tf = current->tf;
    // 用户栈指针保存在 trapframe 里；子进程复制这份 trapframe 后从 fork 返回 0
    return do_fork(0, tf->gpr.sp, tf);
}

static int
sys_wait(uint64_t arg[])
{
    return do_wait((int)arg[0], (int *)arg[1]);
}

static int
sys_exec(uint64_t arg[])
{
    // 注意：本函数只在内核已经验证过参数的情况下使用。
    // 本 lab 的用户态库没有暴露 sys_exec，实际唯一的调用者是
    // kernel_execve（二进制在 kernel 内存里），所以这里不做 user_mem_check。
    return do_execve((const char *)arg[0], (size_t)arg[1],
                     (unsigned char *)arg[2], (size_t)arg[3]);
}

static int
sys_yield(uint64_t arg[])
{
    (void)arg;
    return do_yield();
}

static int
sys_kill(uint64_t arg[])
{
    return do_kill((int)arg[0]);
}

static int
sys_getpid(uint64_t arg[])
{
    (void)arg;
    return current->pid;
}

static int
sys_putc(uint64_t arg[])
{
    cputchar((int)arg[0]);
    return 0;
}

static int
sys_pgdir(uint64_t arg[])
{
    (void)arg;
    print_pgdir();
    return 0;
}

void syscall(void)
{
    struct trapframe *tf = current->tf;
    uint64_t arg[5];
    int num = (int)tf->gpr.a0;

    arg[0] = tf->gpr.a1;
    arg[1] = tf->gpr.a2;
    arg[2] = tf->gpr.a3;
    arg[3] = tf->gpr.a4;
    arg[4] = tf->gpr.a5;

    // a0 既是入参（调用号）又是返回值容器，所以先取出号再覆盖它。
    // 表里未使用的槽位是 NULL（0 号槽位尤其要挡住），越界/空槽一律 -E_INVAL。
    if (num >= 1 && num < (int)NUM_SYSCALLS && syscalls[num] != NULL)
    {
        tf->gpr.a0 = (uintptr_t)syscalls[num](arg);
    }
    else
    {
        tf->gpr.a0 = (uintptr_t)(-E_INVAL);
    }
}
