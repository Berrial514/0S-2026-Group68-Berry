#include <proc.h>
#include <kmalloc.h>
#include <string.h>
#include <sync.h>
#include <pmm.h>
#include <error.h>
#include <sched.h>
#include <skew_heap.h>
#include <elf.h>
#include <vmm.h>
#include <trap.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <unistd.h>

/* ------------- process/thread mechanism design&implementation -------------
(an simplified Linux process/thread mechanism )
introduction:
  ucore implements a simple process/thread mechanism. process contains the independent memory sapce, at least one threads
for execution, the kernel data(for management), processor state (for context switch), files(in lab6), etc. ucore needs to
manage all these details efficiently. In ucore, a thread is just a special kind of process(share process's memory).
------------------------------
process state       :     meaning               -- reason
    PROC_UNINIT     :   uninitialized           -- alloc_proc
    PROC_SLEEPING   :   sleeping                -- try_free_pages, do_wait, do_sleep
    PROC_RUNNABLE   :   runnable(maybe running) -- proc_init, wakeup_proc,
    PROC_ZOMBIE     :   almost dead             -- do_exit

-----------------------------
process state changing:

  alloc_proc                                 RUNNING
      +                                   +--<----<--+
      +                                   + proc_run +
      V                                   +-->---->--+
PROC_UNINIT -- proc_init/wakeup_proc --> PROC_RUNNABLE -- try_free_pages/do_wait/do_sleep --> PROC_SLEEPING --
                                           A      +                                                           +
                                           |      +--- do_exit --> PROC_ZOMBIE                                +
                                           +                                                                  +
                                           -----------------------wakeup_proc----------------------------------
-----------------------------
process relations
parent:           proc->parent  (proc is children)
children:         proc->cptr    (proc is parent)
older sibling:    proc->optr    (proc is younger sibling)
younger sibling:  proc->yptr    (proc is older sibling)
-----------------------------
related syscall for process:
SYS_exit        : process exit,                           -->do_exit
SYS_fork        : create child process, dup mm            -->do_fork-->wakeup_proc
SYS_wait        : wait process                            -->do_wait
SYS_exec        : after fork, process execute a program   -->load a program and refresh the mm
SYS_clone       : create child thread                     -->do_fork-->wakeup_proc
SYS_yield       : process flag itself need resecheduling, -- proc->need_sched=1, then scheduler will rescheule this process
SYS_sleep       : process sleep                           -->do_sleep
SYS_kill        : kill process                            -->do_kill-->proc->flags |= PF_EXITING
                                                                 -->wakeup_proc-->do_wait-->do_exit
SYS_getpid      : get the process's pid

*/

// the process set's list
list_entry_t proc_list;

#define HASH_SHIFT 10
#define HASH_LIST_SIZE (1 << HASH_SHIFT)
#define pid_hashfn(x) (hash32(x, HASH_SHIFT))

// has list for process set based on pid
static list_entry_t hash_list[HASH_LIST_SIZE];

// idle proc
struct proc_struct *idleproc = NULL;
// init proc
struct proc_struct *initproc = NULL;
// current proc
struct proc_struct *current = NULL;

static int nr_process = 0;

void kernel_thread_entry(void);
void forkrets(struct trapframe *tf);
void switch_to(struct context *from, struct context *to);

//lab6 function1-1 YOUR CODE update alloc_proc 

static struct proc_struct *
alloc_proc(void)
{
    struct proc_struct *proc = kmalloc(sizeof(struct proc_struct));
    if (proc != NULL)
    {
        proc->state = PROC_UNINIT;
        proc->pid = -1;
        proc->runs = 0;
        proc->kstack = 0;
        proc->need_resched = 0;
        proc->parent = NULL;
        proc->mm = NULL;
        memset(&(proc->context), 0, sizeof(struct context));
        proc->tf = NULL;
        proc->pgdir = 0;
        proc->flags = 0;
        memset(proc->name, 0, sizeof(proc->name));
        list_init(&(proc->list_link));
        list_init(&(proc->hash_link));

        // lab5 新增字段
        proc->exit_code = 0;
        proc->wait_state = 0;
        proc->cptr = proc->yptr = proc->optr = NULL;
        // lab6 调度相关字段
        proc->rq = NULL;
        list_init(&(proc->run_link));
        proc->time_slice = 0;
        proc->lab6_stride = 0;
        proc->lab6_priority = 1;
        skew_heap_init(&(proc->lab6_run_pool));
    }
    return proc;
}

// set_proc_name - set the name of proc
char *
set_proc_name(struct proc_struct *proc, const char *name)
{
    memset(proc->name, 0, sizeof(proc->name));
    return memcpy(proc->name, name, PROC_NAME_LEN);
}

// get_proc_name - get the name of proc
char *
get_proc_name(struct proc_struct *proc)
{
    static char name[PROC_NAME_LEN + 1];
    memset(name, 0, sizeof(name));
    return memcpy(name, proc->name, PROC_NAME_LEN);
}

// set_links - set the relation links of process
static void
set_links(struct proc_struct *proc)
{
    list_add(&proc_list, &(proc->list_link));
    proc->yptr = NULL;
    if ((proc->optr = proc->parent->cptr) != NULL)
    {
        proc->optr->yptr = proc;
    }
    proc->parent->cptr = proc;
    nr_process++;
}

// remove_links - clean the relation links of process
static void
remove_links(struct proc_struct *proc)
{
    list_del(&(proc->list_link));
    if (proc->optr != NULL)
    {
        proc->optr->yptr = proc->yptr;
    }
    if (proc->yptr != NULL)
    {
        proc->yptr->optr = proc->optr;
    }
    else
    {
        proc->parent->cptr = proc->optr;
    }
    nr_process--;
}

// get_pid - alloc a unique pid for process
static int
get_pid(void)
{
    static_assert(MAX_PID > MAX_PROCESS);
    struct proc_struct *proc;
    list_entry_t *list = &proc_list, *le;
    static int next_safe = MAX_PID, last_pid = MAX_PID;
    if (++last_pid >= MAX_PID)
    {
        last_pid = 1;
        goto inside;
    }
    if (last_pid >= next_safe)
    {
    inside:
        next_safe = MAX_PID;
    repeat:
        le = list;
        while ((le = list_next(le)) != list)
        {
            proc = le2proc(le, list_link);
            if (proc->pid == last_pid)
            {
                if (++last_pid >= next_safe)
                {
                    if (last_pid >= MAX_PID)
                    {
                        last_pid = 1;
                    }
                    next_safe = MAX_PID;
                    goto repeat;
                }
            }
            else if (proc->pid > last_pid && next_safe > proc->pid)
            {
                next_safe = proc->pid;
            }
        }
    }
    return last_pid;
}



// forkret -- the first kernel entry point of a new thread/process
// NOTE: the addr of forkret is setted in copy_thread function
//       after switch_to, the current proc will execute here.
static void
forkret(void)
{
    forkrets(current->tf);
}

// hash_proc - add proc into proc hash_list
static void
hash_proc(struct proc_struct *proc)
{
    list_add(hash_list + pid_hashfn(proc->pid), &(proc->hash_link));
}

// unhash_proc - delete proc from proc hash_list
static void
unhash_proc(struct proc_struct *proc)
{
    list_del(&(proc->hash_link));
}

// find_proc - find proc frome proc hash_list according to pid
struct proc_struct *
find_proc(int pid)
{
    if (0 < pid && pid < MAX_PID)
    {
        list_entry_t *list = hash_list + pid_hashfn(pid), *le = list;
        while ((le = list_next(le)) != list)
        {
            struct proc_struct *proc = le2proc(le, hash_link);
            if (proc->pid == pid)
            {
                return proc;
            }
        }
    }
    return NULL;
}


int kernel_thread(int (*fn)(void *), void *arg, uint32_t clone_flags)
{
    struct trapframe tf;

    memset(&tf, 0, sizeof(struct trapframe));
    tf.gpr.s0 = (uintptr_t)fn;
    tf.gpr.s1 = (uintptr_t)arg;
    tf.gpr.sp = (uintptr_t)&tf;
    tf.epc = (uintptr_t)kernel_thread_entry;
    // sret 之后要回到 S 态并重新开中断，同时保留 SUM 等已有位
    tf.status = (read_csr(sstatus) | SSTATUS_SPP | SSTATUS_SPIE) & ~SSTATUS_SIE;

    return do_fork(clone_flags, 0, &tf);
}

// setup_kstack - alloc pages with size KSTACKPAGE as process kernel stack
static int
setup_kstack(struct proc_struct *proc)
{
    struct Page *page = alloc_pages(KSTACKPAGE);
    if (page != NULL)
    {
        proc->kstack = (uintptr_t)page2kva(page);
        return 0;
    }
    return -E_NO_MEM;
}

// put_kstack - free the memory space of process kernel stack
static void
put_kstack(struct proc_struct *proc)
{
    free_pages(kva2page((void *)(proc->kstack)), KSTACKPAGE);
}

// setup_pgdir - alloc one page as PDT
static int
setup_pgdir(struct mm_struct *mm)
{
    struct Page *page;
    if ((page = alloc_page()) == NULL)
    {
        return -E_NO_MEM;
    }
    pde_t *pgdir = page2kva(page);
    memcpy(pgdir, boot_pgdir_va, PGSIZE);

    mm->pgdir = pgdir;
    return 0;
}

// put_pgdir - free the memory space of PDT
static void
put_pgdir(struct mm_struct *mm)
{
    free_page(kva2page(mm->pgdir));
}



static int
copy_mm(uint32_t clone_flags, struct proc_struct *proc)
{
    proc->mm = NULL;

    if (current->mm == NULL)
    {
        return 0; // 内核线程没有用户地址空间
    }

    if (clone_flags & CLONE_VM)
    {
        proc->mm = current->mm;
        mm_count_inc(current->mm);
        return 0;
    }

    struct mm_struct *mm = mm_create();
    if (mm == NULL)
    {
        return -E_NO_MEM;
    }
    if (setup_pgdir(mm) != 0)
    {
        mm_destroy(mm);
        return -E_NO_MEM;
    }
    if (dup_mmap(mm, current->mm) != 0)
    {
        exit_mmap(mm);
        put_pgdir(mm);
        mm_destroy(mm);
        return -E_NO_MEM;
    }
    set_mm_count(mm, 1);
    proc->mm = mm;
    return 0;
}

static void
copy_thread(struct proc_struct *proc, uintptr_t stack, struct trapframe *tf)
{
    proc->tf = (struct trapframe *)(proc->kstack + KSTACKSIZE - sizeof(struct trapframe));
    *(proc->tf) = *tf;

    // stack == 0 表示内核线程：直接用自己的内核栈顶
    proc->tf->gpr.sp = (stack == 0) ? (uintptr_t)(proc->tf) : stack;
    // 子进程从 fork() 返回 0（父进程拿到 pid）
    proc->tf->gpr.a0 = 0;

    proc->context.ra = (uintptr_t)forkret;
    proc->context.sp = (uintptr_t)(proc->tf);
}

int do_fork(uint32_t clone_flags, uintptr_t stack, struct trapframe *tf)
{
    int ret = -E_NO_FREE_PROC;
    struct proc_struct *proc;

    if (nr_process >= MAX_PROCESS)
    {
        goto fork_out;
    }

    ret = -E_NO_MEM;
    if ((proc = alloc_proc()) == NULL)
    {
        goto fork_out;
    }

    proc->parent = current;

    if (setup_kstack(proc) != 0)
    {
        goto bad_fork_cleanup_proc;
    }

    // 只有带地址空间的进程（用户进程）才需要复制 mm；内核线程直接跳过
    if (copy_mm(clone_flags, proc) != 0)
    {
        goto bad_fork_cleanup_kstack;
    }

    copy_thread(proc, stack, tf);

    // pid 分配、hash 表和 proc_list 的插入必须原子，否则并发 fork 会看到中间状态
    bool intr_flag;
    local_intr_save(intr_flag);
    {
        proc->pid = get_pid();
        hash_proc(proc);
        set_links(proc); // 插入 proc_list，并维护 parent/cptr/yptr/optr 与 nr_process
    }
    local_intr_restore(intr_flag);

    wakeup_proc(proc);
    ret = proc->pid;

fork_out:
    return ret;

bad_fork_cleanup_kstack:
    put_kstack(proc);
bad_fork_cleanup_proc:
    kfree(proc);
    goto fork_out;
}

static int
load_icode(unsigned char *binary, size_t size)
{
    if (current->mm != NULL)
    {
        panic("load_icode: current->mm must be empty.\n");
    }

    int ret = -E_NO_MEM;

    struct mm_struct *mm = mm_create();
    if (mm == NULL)
    {
        return -E_NO_MEM;
    }
    if (setup_pgdir(mm) != 0)
    {
        mm_destroy(mm);
        return -E_NO_MEM;
    }

    struct elfhdr *eh = (struct elfhdr *)binary;

    if (size < sizeof(struct elfhdr) || eh->e_magic != ELF_MAGIC)
    {
        ret = -E_INVAL_ELF;
        goto bad_cleanup;
    }
    if (eh->e_phnum == 0 ||
        eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(struct proghdr) > size)
    {
        ret = -E_INVAL_ELF;
        goto bad_cleanup;
    }

    struct proghdr *ph = (struct proghdr *)(binary + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++, ph++)
    {
        if (ph->p_type != ELF_PT_LOAD)
        {
            continue;
        }
        if (ph->p_memsz == 0)
        {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz ||
            ph->p_offset + ph->p_filesz > size)
        {
            ret = -E_INVAL_ELF;
            goto bad_cleanup;
        }

        // 段权限 → vma flags
        uint32_t vm_flags = VM_READ;
        if (ph->p_flags & ELF_PF_X)
        {
            vm_flags |= VM_EXEC;
        }
        if (ph->p_flags & ELF_PF_W)
        {
            vm_flags |= VM_WRITE;
        }

        if (mm_map(mm, ph->p_va, ph->p_memsz, vm_flags, NULL) != 0)
        {
            ret = -E_INVAL;
            goto bad_cleanup;
        }

        // 整段按页分配（涵盖 bss），并清零
        uintptr_t va_start = ROUNDDOWN(ph->p_va, PGSIZE);
        uintptr_t va_end = ROUNDUP(ph->p_va + ph->p_memsz, PGSIZE);
        for (uintptr_t va = va_start; va < va_end; va += PGSIZE)
        {
            struct Page *page = pgdir_alloc_page(mm->pgdir, va, PTE_U | PTE_R | PTE_W | PTE_X);
            if (page == NULL)
            {
                goto bad_cleanup;
            }
            memset(page2kva(page), 0, PGSIZE);
        }

        // 把文件里的内容按页拷进去（p_va 与 p_offset 都可能不是页对齐的）
        uintptr_t copied = 0;
        while (copied < ph->p_filesz)
        {
            uintptr_t va = ph->p_va + copied;
            uintptr_t page_va = ROUNDDOWN(va, PGSIZE);
            size_t off = va - page_va;
            size_t n = PGSIZE - off;
            if (n > ph->p_filesz - copied)
            {
                n = ph->p_filesz - copied;
            }

            pte_t *ptep = get_pte(mm->pgdir, page_va, 0);
            if (ptep == NULL || !(*ptep & PTE_V))
            {
                ret = -E_INVAL_ELF;
                goto bad_cleanup;
            }
            memcpy((void *)(page2kva(pte2page(*ptep)) + off),
                   (const void *)(binary + ph->p_offset + copied), n);
            copied += n;
        }
    }

    // 用户栈：整段建 vma 并预先分配物理页
    if (mm_map(mm, USTACKTOP - USTACKSIZE, USTACKSIZE,
               VM_READ | VM_WRITE | VM_STACK, NULL) != 0)
    {
        ret = -E_INVAL;
        goto bad_cleanup;
    }
    for (uintptr_t va = USTACKTOP - USTACKSIZE; va < USTACKTOP; va += PGSIZE)
    {
        struct Page *page = pgdir_alloc_page(mm->pgdir, va, PTE_U | PTE_R | PTE_W);
        if (page == NULL)
        {
            goto bad_cleanup;
        }
        memset(page2kva(page), 0, PGSIZE);
    }

    // 构造用户态 trapframe：
    //   清 SPP  → sret 之后进 U 态
    //   置 SPIE → sret 之后 SIE=1
    //   保留 SUM/FS/UXL 等已有位（SUM 丢了的话内核之后访问用户内存会 fault）
    struct trapframe *tf = current->tf;
    memset(tf, 0, sizeof(struct trapframe));
    tf->status = (read_csr(sstatus) & ~SSTATUS_SPP) | SSTATUS_SPIE;
    tf->status &= ~SSTATUS_SIE;
    tf->epc = eh->e_entry;
    tf->gpr.sp = USTACKTOP;

    // 切到新的地址空间（内核映射两边一致，所以这段内核代码仍然可执行）
    // 注意：mm_count 必须置 1，它代表"这个 mm 属于当前进程"。
    // 若忘了置 1，do_exit 里 mm_count_dec() 会得到 -1，永远不等于 0，
    // 于是整个用户地址空间（栈 + 页表 + 代码页）都不会被释放。
    set_mm_count(mm, 1);
    current->mm = mm;
    lsatp(PADDR(mm->pgdir));
    flush_tlb();
    return 0;

bad_cleanup:
    exit_mmap(mm);
    put_pgdir(mm);
    mm_destroy(mm);
    return ret;
}

int do_execve(const char *name, size_t len, unsigned char *binary, size_t size)
{
    (void)len; // 二进制已经在内存里，len 只是接口保留

    struct mm_struct *mm = current->mm;
    if (mm != NULL)
    {
        // 释放旧地址空间之前必须先切回内核页表，否则会把正在用的页表释放掉
        lsatp(PADDR(boot_pgdir_va));
        flush_tlb();

        if (mm_count_dec(mm) == 0)
        {
            exit_mmap(mm);
            put_pgdir(mm);
            mm_destroy(mm);
        }
        current->mm = NULL;
    }

    int ret = load_icode(binary, size);
    if (ret != 0)
    {
        // 装载失败：地址空间已经没了，进程只能退出。
        // 这条打印在定位"用户程序跑都没跑起来"时非常有用。
        cprintf("do_execve: load_icode failed, ret = %d\n", ret);
        do_exit(ret);
        return ret;
    }
    set_proc_name(current, name);
    return 0;
}

int kernel_execve(const char *name, unsigned char *binary, size_t size)
{
    int ret = do_execve(name, strlen(name), binary, size);
    if (ret == 0)
    {
        forkrets(current->tf);
    }
    return ret;
}

#define __KERNEL_EXECVE(name, binary, size) ({           \
    cprintf("kernel_execve: pid = %d, name = \"%s\".\n", \
            current->pid, name);                         \
    kernel_execve(name, binary, (size_t)(size));         \
})

#define KERNEL_EXECVE(x) ({                                    \
    extern unsigned char _binary_obj___user_##x##_out_start[], \
        _binary_obj___user_##x##_out_size[];                   \
    __KERNEL_EXECVE(#x, _binary_obj___user_##x##_out_start,    \
                    _binary_obj___user_##x##_out_size);        \
})

#define __KERNEL_EXECVE2(x, xstart, xsize) ({   \
    extern unsigned char xstart[], xsize[];     \
    __KERNEL_EXECVE(#x, xstart, (size_t)xsize); \
})

#define KERNEL_EXECVE2(x, xstart, xsize) __KERNEL_EXECVE2(x, xstart, xsize)


int do_exit(int error_code)
{
    if (current == idleproc)
    {
        panic("idleproc exit.\n");
    }
    if (current == initproc)
    {
        panic("initproc exit.\n");
    }

    struct mm_struct *mm = current->mm;
    if (mm != NULL)
    {
        // 先切回内核页表，否则马上要释放的页表还在 satp 里被使用
        lsatp(PADDR(boot_pgdir_va));
        flush_tlb();

        if (mm_count_dec(mm) == 0)
        {
            exit_mmap(mm);
            put_pgdir(mm);
            mm_destroy(mm);
        }
        current->mm = NULL;
        current->pgdir = 0;
    }

    current->state = PROC_ZOMBIE;
    current->exit_code = error_code;

    bool intr_flag;
    struct proc_struct *proc;
    local_intr_save(intr_flag);
    {
        // 唤醒可能正在 do_wait 里等自己的父进程
        proc = current->parent;
        if (proc->wait_state == WT_CHILD)
        {
            wakeup_proc(proc);
        }

        // 把自己的孩子过继给 initproc，由它负责回收
        while (current->cptr != NULL)
        {
            proc = current->cptr;
            proc->yptr = NULL;
            if ((proc->optr = initproc->cptr) != NULL)
            {
                initproc->cptr->yptr = proc;
            }
            proc->parent = initproc;
            initproc->cptr = proc;
            if (proc->state == PROC_ZOMBIE && initproc->wait_state == WT_CHILD)
            {
                wakeup_proc(initproc);
            }
        }
    }
    local_intr_restore(intr_flag);

    schedule();

    panic("do_exit will not return!!\n");
}

int do_yield(void)
{
    current->need_resched = 1;
    return 0;
}

int do_wait(int pid, int *code_store)
{
    struct mm_struct *mm = current->mm;

    // code_store 在用户地址空间里，必须先检查可写
    if (code_store != NULL && !user_mem_check(mm, (uintptr_t)code_store, sizeof(int), 1))
    {
        return -E_INVAL;
    }

    struct proc_struct *proc;
    bool intr_flag, haskid;

repeat:
    haskid = 0;
    if (pid != 0)
    {
        proc = find_proc(pid);
        if (proc != NULL && proc->parent == current)
        {
            haskid = 1;
            if (proc->state == PROC_ZOMBIE)
            {
                goto found;
            }
        }
    }
    else
    {
        for (proc = current->cptr; proc != NULL; proc = proc->optr)
        {
            haskid = 1;
            if (proc->state == PROC_ZOMBIE)
            {
                goto found;
            }
        }
    }

    if (haskid)
    {
        // 有孩子但还没退出：睡眠等待，被唤醒后重新扫描
        current->state = PROC_SLEEPING;
        current->wait_state = WT_CHILD;
        schedule();
        if (current->flags & PF_EXITING)
        {
            do_exit(-E_KILLED);
        }
        goto repeat;
    }

    return -E_BAD_PROC;

found:
    if (proc == idleproc || proc == initproc)
    {
        panic("do_wait: should not wait idleproc or initproc.\n");
    }
    // 退出码要写回调用者的用户态地址（注意用的是 current->mm，不是子进程的）
    if (code_store != NULL &&
        (mm == NULL || !copy_to_user(mm, code_store, &proc->exit_code, sizeof(int))))
    {
        return -E_INVAL;
    }

    local_intr_save(intr_flag);
    {
        if (proc->state == PROC_ZOMBIE)
        {
            remove_links(proc); // 从 proc_list 摘掉，维护兄弟链并 nr_process--
            unhash_proc(proc);
            put_kstack(proc);
            kfree(proc);
        }
    }
    local_intr_restore(intr_flag);
    return 0;
}

int do_kill(int pid)
{
    struct proc_struct *proc;

    if ((proc = find_proc(pid)) != NULL)
    {
        if (!(proc->flags & PF_EXITING))
        {
            proc->flags |= PF_EXITING;
            // 睡着的进程需要被叫醒才能发现自己该退出了；RUNNABLE 的不用管
            if (proc->state == PROC_SLEEPING)
            {
                wakeup_proc(proc);
            }
            return 0;
        }
        return -E_INVAL;
    }
    return -E_INVAL;
}

static int
user_main(void *arg)
{
    (void)arg;

#ifdef TEST
    KERNEL_EXECVE2(TEST, TESTSTART, TESTSIZE);
#else
    KERNEL_EXECVE(hello);
#endif
    panic("user_main execve failed.\n");
}

static int
init_main(void *arg)
{
    size_t nr_free_pages_store = nr_free_pages();
    size_t kernel_allocated_store = kallocated();

    cprintf("this initproc, pid = %d, name = \"%s\"\n", current->pid, get_proc_name(current));
    cprintf("To U: \"%s\".\n", (const char *)arg);

    int pid = kernel_thread(user_main, NULL, 0);
    if (pid <= 0)
    {
        panic("create user_main failed.\n");
    }

    // do_wait 返回 0 表示回收了一个子进程，返回 -E_BAD_PROC 表示没有子进程了
    while (do_wait(0, NULL) == 0)
    {
        schedule();
    }

    cprintf("all user-mode processes have quit.\n");

    // 资源应全部回收：kmalloc 允许缓存少量页，页框数只允许极小的偏差
    if (kallocated() != kernel_allocated_store || nr_free_pages() != nr_free_pages_store)
    {
        cprintf("init_main: kalloc %d -> %d, free pages %d -> %d\n",
                kernel_allocated_store, kallocated(),
                nr_free_pages_store, nr_free_pages());
    }
    assert(nr_free_pages() + 8 >= nr_free_pages_store);

    cprintf("init check memory pass.\n");

    // 不 return，留在内核里继续给时钟中断"陪跑"
    while (1)
    {
        if (current->need_resched)
        {
            schedule();
        }
    }
    return 0;
}

void proc_init(void)
{
    int i;

    list_init(&proc_list);
    for (i = 0; i < HASH_LIST_SIZE; i++)
    {
        list_init(hash_list + i);
    }

    if ((idleproc = alloc_proc()) == NULL)
    {
        panic("cannot alloc idleproc.\n");
    }

    // idleproc 就是 boot 时正在执行的上下文，它不挂在 proc_list 上
    idleproc->pid = 0;
    idleproc->state = PROC_RUNNABLE;
    idleproc->kstack = (uintptr_t)bootstack;
    idleproc->need_resched = 1;
    set_proc_name(idleproc, "idle");
    nr_process++;

    current = idleproc;

    int pid = kernel_thread(init_main, "Hello world!!", 0);
    if (pid <= 0)
    {
        panic("create init_main failed.\n");
    }

    initproc = find_proc(pid);
    if (initproc == NULL)
    {
        panic("find initproc failed.\n");
    }
    set_proc_name(initproc, "init");
}

void cpu_idle(void)
{
    while (1)
    {
        if (current->need_resched)
        {
            schedule();
        }
    }
}

void proc_run(struct proc_struct *proc)
{
    if (proc != current)
    {
        bool intr_flag;
        struct proc_struct *prev = current, *next = proc;

        local_intr_save(intr_flag);
        {
            current = proc;

            if (next->mm != NULL && next->mm->pgdir != NULL)
            {
                lsatp(PADDR(next->mm->pgdir));
            }
            else
            {
                lsatp(PADDR(boot_pgdir_va));
            }
            flush_tlb();

            switch_to(&(prev->context), &(next->context));
        }
        local_intr_restore(intr_flag);
    }
}

// For lab6, set the process's priority (bigger value will get more CPU time)
void lab6_set_priority(uint32_t priority)
{
    cprintf("set priority to %d\n", priority);
    if (priority == 0)
        current->lab6_priority = 1;
    else
        current->lab6_priority = priority;
}
