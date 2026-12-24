# 操作系统实验报告 — Lab6：调度器

## 实验基本信息

| 项目 | 内容 |
|------|------|
| **实验名称** | Lab 6：调度器 |
| **小组成员** | 殷彬淳、肖文哲、税思远 |
| **完成日期** | 2026-12-24 |
| **实验环境** | WSL2 Ubuntu 24.04 · riscv64-unknown-elf-gcc 13.2.0 · QEMU 8.2.2 · GNU Make 4.3 |
| **最终得分** | 功能等价验证通过（启动项 8/8、RR/Stride PASS、priority 关键输出命中、无 panic）；正式 `make grade` 0/60（评分脚本 QEMU 启动器问题，见附录 B） |

### 小组分工

| 成员 | 负责的模块 / 任务 | 负责的报告章节 |
|------|------------------|----------------|
| 肖文哲 | 调度器框架与 RR 实现（`schedule()`、`default_sched.c`）、系统调用表合并 | 四.2、四.3 |
| 税思远 | Stride 调度器（`default_sched_stride.c`、`skew_heap`）、priority 注入验证与 GDB 调试记录 | 四.4、六、附录 B |
| 殷彬淳 | 前序实验回填（PMM / Trap / 进程 / 系统调用）、启动期两个关键 Bug 排查、报告统稿 | 三、四.1、四.5、五、七 |

---

## 一、实验目的

1. 理解调度器框架的分层设计：`sched_class` 以五个函数指针封装策略，通用 `schedule()` 只负责“入队—选择—出队—切换”的流程。
2. 掌握两种经典调度策略：时间片轮转（RR）与基于 stride 的加权公平调度（Stride），理解就绪队列数据结构对策略的影响。
3. 掌握进程调度与时钟中断、`need_resched`、`proc_run`、上下文切换之间的联动。
4. 使用 GDB 对启动期和调度器断言进行寄存器 / 内存级定位，形成“现象 → 假设 → 探针 → 根因 → 修复 → 验证”的闭环。

---

## 二、实验环境

| 成员 | AI 编程工具 | 底层模型 |
|------|------------|----------|
| 肖文哲 | VS Code / DeepSeek Harness | DeepSeek-V4-Flash |
| 税思远 | Trae（AI IDE）/ VS Code | DeepSeek-V4-Pro |
| 殷彬淳 | Cline（VS Code 插件） | DeepSeek-V4-Pro |

构建与测试链路：

```bash
make                                     # 编译内核与用户程序
make build-priority DEFS+=-DDEBUG_GRADE  # 注入测试后的 priority 镜像
qemu-system-riscv64 -machine virt -nographic -bios default -kernel bin/ucore.img
make grade                               # 正式评分（本机启动器问题见附录 B）
```

---

## 三、实验整体逻辑分析

本实验在 Lab5 的用户进程、页表与 Trap 闭环之上加入调度器抽象。当前骨架缺少前序实验代码，因此需要先回填物理内存、页表、Trap 入口与进程生命周期，否则内核无法启动，更无法进入调度器。调度主线可以概括为：

1. `sched_init()` 选定 `default_sched_class`，初始化 `struct run_queue`，并设置 `max_time_slice`。
2. `wakeup_proc()` 将进程状态改为 `PROC_RUNNABLE` 后调用 `sched_class_enqueue()`；`schedule()` 对当前仍可运行的进程再次入队。
3. `schedule()` 调用 `sched_class_pick_next()`，随后 `sched_class_dequeue()`，无候选时退回 `idleproc`，最终由 `proc_run()` 切换地址空间与 `switch_to()` 完成上下文切换。
4. 时钟中断在 `interrupt_handler()` 中调用 `sched_class_proc_tick(current)`，由具体调度类更新时间片并决定是否置 `need_resched`。

调度类必须实现的五个回调：

| 回调 | 作用 |
|------|------|
| `init` | 初始化指定 `run_queue` 的数据结构与计数 |
| `enqueue` | 将新就绪进程插入就绪队列 |
| `dequeue` | 将已选中的进程从就绪队列移除 |
| `pick_next` | 返回下一个应运行的进程，不负责移除 |
| `proc_tick` | 每次时钟中断更新调度相关信息，必要时置 `need_resched` |

`struct run_queue` 的关键字段：

| 字段 | 用途 |
|------|------|
| `run_list` | RR 使用的双向链表头，就绪进程通过 `proc->run_link` 挂入 |
| `proc_num` | 就绪队列中的进程数 |
| `max_time_slice` | 时间片上限，RR 入队时用于补满 `time_slice` |
| `lab6_run_pool` | Stride 使用的 `skew_heap` 根指针 |

RR 与 Stride 的核心差异：

| 维度 | `RR_scheduler` | `stride_scheduler` |
|------|----------------|-------------------|
| 就绪队列 | 双向链表 `run_list`，FIFO | `skew_heap` 最小堆，按 `lab6_stride` 排序 |
| 选择依据 | 取链表头，先来先服务 | 取堆顶，当前 stride 最小者 |
| 优先级 | 忽略 `lab6_priority` | 每次被选中累加 `BIG_STRIDE / priority` |
| 时间片 | `time_slice` 每次入队不足 5 则补满 | 同样使用 5 个 tick 的时间片 |
| `pick_next` 副作用 | 无 | 直接推进被选中进程的 stride |

`schedule()` 的“通用流程”与策略细节被解耦：`pick_next()` 只返回进程而不摘除，入队 / 出队由通用层统一负责；Stride 的堆顶进程在 `pick_next()` 后由 `schedule()` 调用 `dequeue()` 移除，因此下一次入队时才会带着更新后的 stride 重新进入堆。

---

## 四、实验内容与实现

### 1. 前序实验回填

当前 Lab6 骨架没有携带 Lab2–Lab5 的支撑代码，需要按 Lab5 的语义回填以下 8 个模块：

| 文件 | 补入 / 补全的函数与内容 |
|------|------------------------|
| `kern/mm/default_pmm.c` | `default_init`、`default_init_memmap`、`default_alloc_pages`、`default_free_pages`、`default_nr_free_pages`、`default_check` 六个 `pmm_manager` 回调；另抽 `insert_free_block()` 辅助函数，避免空闲链表插入时形成自环 |
| `kern/mm/pmm.c` | `page_init`、`page_remove`、`page_insert`、`copy_range`、`print_pgdir` 五个页框 / 页表相关函数；另补 `#include <proc.h>`。后续 3 处 `PTE_U` 修复见第五章问题 2 |
| `kern/mm/vmm.c` | `mm_unmap`、`dup_mmap` 两个 VMA 与地址空间复制函数 |
| `kern/process/switch.S` | `switch_to`：按 `struct context` 顺序保存 / 恢复 `ra、sp、s0–s11` 共 14 个寄存器 |
| `kern/trap/trapentry.S` | `__alltraps` / `__trapret` 与 `SAVE_ALL` / `RESTORE_ALL`，维护 `sscratch` 不变式，构造 36 个寄存器的 Trapframe |
| `kern/process/proc.c` | 17 个进程管理函数：`alloc_proc`、`kernel_thread`、`copy_mm`、`copy_thread`、`do_fork`、`load_icode`、`do_execve`、`kernel_execve`、`do_exit`、`do_yield`、`do_wait`、`do_kill`、`user_main`、`init_main`、`proc_init`、`cpu_idle`、`proc_run`；并补齐 `alloc_proc` 的字段初始化 |
| `kern/trap/trap.c` | `interrupt_handler` 中的时钟中断分支，改为调用 `sched_class_proc_tick(current)`，由调度类负责时间片 / 步长更新 |
| `kern/syscall/syscall.c` | 9 个基础 `sys_*`（exit / fork / wait / exec / yield / kill / getpid / putc / pgdir）实现，并用合并式 `syscalls[]` 表接入 `syscall()` 分发；Lab6 还接入 `sys_gettime` 与 `sys_lab6_set_priority` |

回填后的运行链路是：`entry.S` 建立 Sv39 页表并跳入高半区 → `pmm_init` / `vmm_init` 建立内核与 VMA 检查 → `proc_init` 创建 `idleproc` / `initproc` → `sched_init` 初始化调度类 → 用户程序通过系统调用、时钟中断驱动调度。

### 2. schedule() 与调度器框架

`kern/schedule/sched.c` 维护当前调度类 `sched_class` 与全局 `run_queue`。`wakeup_proc` 负责“状态变为可运行后入队”，`schedule` 负责“当前进程回队 → 选择下一个 → 出队 → 切换”。核心代码如下：

```c
void schedule(void) {
    bool intr_flag;
    struct proc_struct *next = NULL;
    local_intr_save(intr_flag);
    current->need_resched = 0;
    if (current->state == PROC_RUNNABLE) sched_class_enqueue(current);
    if ((next = sched_class_pick_next()) != NULL)
        sched_class_dequeue(next);
    if (next == NULL) next = idleproc;
    next->runs++;
    if (next != current) proc_run(next);
    local_intr_restore(intr_flag);
}
```

其中四个要点：

- 切换全程关闭中断，避免在“入队—选择—出队”之间被时钟中断打断而破坏队列。
- 当前进程若仍处于 `PROC_RUNNABLE` 必须重新入队，否则它会在一次调度后丢失 CPU 机会。
- `sched_class_dequeue(next)` 是通用层统一做的；RR 的 `pick_next` 和 Stride 的 `pick_next` 都只返回而不摘除。
- `proc_run` 在切换前先切换 `satp`（用户进程使用 `mm->pgdir`，内核线程回到 `boot_pgdir_va`），再进入 `switch_to`。

### 3. RR_scheduler 实现

`kern/schedule/default_sched.c` 定义 `default_sched_class`，类名为 `"RR_scheduler"`：

- `RR_init`：初始化 `run_list`，`proc_num=0`，`max_time_slice=MAX_TIME_SLICE`（5）。
- `RR_enqueue`：`time_slice` 为 0 时补满 5；用 `list_add_before` 插入队列尾部，`proc_num++`。
- `RR_pick_next`：返回 `run_list.next` 对应的进程；队列空返回 NULL。
- `RR_dequeue`：`list_del_init` 并 `proc_num--`。
- `RR_proc_tick`：时间片非零则递减，减到 0 置 `need_resched=1`。

```c
static void RR_enqueue(struct run_queue *rq, struct proc_struct *proc)
{
    if (proc->time_slice == 0)
        proc->time_slice = rq->max_time_slice;
    list_add_before(&(rq->run_list), &(proc->run_link));
    rq->proc_num++;
}
```

RR 的关键是**选择时不移动节点**：`pick_next` 只返回表头，随后 `schedule()` 调用 `RR_dequeue` 把它移走。这样 `RR_enqueue` 负责“入队尾”，`RR_dequeue` 负责“出队”，时间片在进程再次入队时按需补满。

### 4. stride_scheduler 实现

`kern/schedule/default_sched_stride.c` 定义 `stride_sched_class`，类名为 `"stride_scheduler"`，使用 `skew_heap` 作为最小堆。`struct proc_struct` 的 `lab6_run_pool` 是堆节点，`lab6_stride` 是排序键，`lab6_priority` 决定每次被选中的步长增量：

```c
#define BIG_STRIDE ((uint32_t)1 << 30)

static int proc_stride_comp_f(void *a, void *b)
{
    struct proc_struct *p = le2proc(a, lab6_run_pool);
    struct proc_struct *q = le2proc(b, lab6_run_pool);
    int32_t c = (int32_t)(p->lab6_stride - q->lab6_stride);
    return (c > 0) ? 1 : ((c == 0) ? 0 : -1);
}
```

实现要点：

- **比较器方向**：比较器返回 `-1` 表示第一个参数更小；`skew_heap_merge` 在 `comp(a,b) == -1` 时选择 `a` 作为根，因此堆顶是 `lab6_stride` 最小的进程。
- **入队 / 出队**：`stride_enqueue` 调用 `skew_heap_insert`，`stride_dequeue` 调用 `skew_heap_remove`；时间片不足 5 时补满。
- **pick_next**：堆非空时取根节点，按 `priority = lab6_priority > 0 ? lab6_priority : 1` 计算权重，执行 `lab6_stride += BIG_STRIDE / priority` 后返回；**不摘除**堆节点，摘除仍由 `schedule()` 的 `dequeue` 统一完成。
- **优先级为 0 的防御**：步长除数为 0 会出错，因此将 0 视为 1。
- **BIG_STRIDE** 取 `1 << 30`，是单次 stride 增量的基准；优先级越高，每次加得越少，被选中得越频繁。

```c
static struct proc_struct *stride_pick_next(struct run_queue *rq)
{
    if (rq->lab6_run_pool == NULL)
        return NULL;
    struct proc_struct *proc = le2proc(rq->lab6_run_pool, lab6_run_pool);
    uint32_t priority = proc->lab6_priority > 0 ? proc->lab6_priority : 1;
    proc->lab6_stride += BIG_STRIDE / priority;
    return proc;
}
```

### 5. alloc_proc 与 interrupt_handler 的 Lab6 适配

`alloc_proc` 在 Lab5 字段基础上增加 Lab6 调度字段：

```c
proc->rq = NULL;
list_init(&(proc->run_link));
proc->time_slice = 0;
proc->lab6_stride = 0;
proc->lab6_priority = 1;
skew_heap_init(&(proc->lab6_run_pool));
```

- `run_link` 是 RR 的链表节点，`lab6_run_pool` 是 Stride 的堆节点；二者都必须在分配时初始化，避免调度器访问未初始化指针。
- `time_slice` 初始为 0，首次入队时由具体调度类补满 `max_time_slice`。
- `lab6_priority` 默认 1；用户态可通过 `SYS_lab6_set_priority` 调用 `lab6_set_priority()` 修改，Stride 使用该值，RR 忽略它。
- `lab6_stride` 初始为 0；`skew_heap_insert` / `remove` 依赖 `lab6_run_pool` 的父子指针，初始化为空节点。

时钟中断路径的适配：

```c
case IRQ_S_TIMER:
    clock_set_next_event();
    ticks++;
    if (current != NULL)
        sched_class_proc_tick(current);
    if (ticks % TICK_NUM == 0)
        print_ticks();
    break;
```

`sched_class_proc_tick` 对普通进程调用 `sched_class->proc_tick(rq, proc)`，对 `idleproc` 直接置 `need_resched`。Lab5 时代时钟中断直接置 `current->need_resched = 1`，Lab6 改为通过调度类更新 `time_slice`，从而由调度策略决定何时需要让出 CPU。

---

## 五、关键问题与定位过程

> 本章记录两个会直接把内核卡死或“假重启”的问题。两者都发生在启动早期，表现都接近 QEMU 无输出，因此需要结合 OpenSBI 日志、GDB 断点和页表内存原始值逐步排除。

### 问题 1：开启 Sv39 后内核静默死机（`entry.S` 缺索引 2 恒等映射）

**现象**：QEMU 只打印 OpenSBI banner，内核没有任何字符输出，等待 20–40 秒无变化；若直接用 `-kernel bin/ucore.img` 启动，OpenSBI 的 `Domain0 Next Address` 为 `0x80200000`，说明跳转地址本身正确，问题在内核切换页表之后。

**定位手段**：在 `kern_entry` 的 `csrw satp; sfence.vma` 之后用 GDB 观察异常 CSR，并在 `0x80200038` 处设置断点：

```bash
(gdb) b *0x80200038
(gdb) c
(gdb) info registers scause sepc stvec satp
# scause = 0xc（instruction page fault）
# sepc   = 0x80200038
# stvec  = 0x0
```

`csrw satp` 之后，取下一条指令已经开始使用新页表，而 PC 仍然是物理地址 `0x80200000` 所在低半区（断点处为 `0x80200038`）。此时启动页表只在索引 511 建立了 `0xFFFFFFFFC0000000` 以上的高半区映射，索引 0/2 均未映射；取指立刻触发 `scause=12` 的 instruction page fault。由于 `stvec` 尚未由 `idt_init` 初始化（仍为 0），CPU 跳到 0 号地址后不断取指 / 陷入，表现为静默死机。

**根因**：`boot_page_table_sv39` 的 512 个页表项布局缺少低半区的 1 GiB 恒等映射，切换 Sv39 的瞬间当前 PC 无法继续执行；同时 `stvec=0` 使异常无法被正常处理，故障被放大为静默重启 / 卡死。

**修复**：按 2 + 1 + 508 + 1 = 512 项重排启动页表，在索引 2 增加 `0x80000000` 起的 1 GiB 恒等映射，保留索引 511 的高半区映射：

```asm
boot_page_table_sv39:
    .zero 8 * 2                              # 索引 0/1
    .quad (0x80000 << 10) | 0xcf             # 索引 2：恒等映射 0x80000000
    .zero 8 * 508                            # 索引 3..510
    .quad (0x80000 << 10) | 0xcf             # 索引 511：高半区
```

**验证**：重新编译后 QEMU 开始输出 `Special kernel symbols`、`DTB Init`、`memory management` 等启动信息；此时内核已能走过 entry.S，但后续仍暴露问题 2；两项修复完成后启动项才达到 8/8。GDB 在第一次 `pmm.c:532` 断点处还观测到 `boot_pgdir_va[0]=0x0`、`boot_pgdir_va[2]=0x200000cf`，即索引 0 为空、索引 2 已建立恒等映射。

### 问题 2：非叶 PTE 带 `PTE_U` 导致页错误、reset，二次启动时 532 断言失败

**现象**：修复恒等映射后，第一次启动能打印 3 个启动项并执行到 `check_pgdir() succeeded!`；随后没有 `kernel panic` 文本却发生重启（多次重启后出现 HartID / DTB 异常），最终在 `pmm.c:532` 输出 `kernel panic at kern/mm/pmm.c:532: assertion failed: get_page(boot_pgdir_va, 0x0, NULL) == NULL`。注意该断言首次启动时实际通过，532 断言失败是后续启动的次生现象。

**定位手段**：用 GDB 在 532 行设置断点，并额外用条件断点捕获“低地址页表项已经非零”的后续启动：

```bash
(gdb) b pmm.c:532
(gdb) c
(gdb) p/x boot_pgdir_va
(gdb) x/4gx boot_pgdir_va
(gdb) p get_page(boot_pgdir_va, 0x0, 0)
(gdb) bt
(gdb) b pmm.c:532 if boot_pgdir_va[0] != 0
(gdb) c
```

| 观测点 | 关键值 |
|--------|--------|
| 首次断点（第一次启动） | `boot_pgdir_va=0xffffffffc020a000`；`x/4gx` 得 `[0]=0x0, [1]=0x0, [2]=0x200000cf, [3]=0x0`；`get_page(...)=0x0`（NULL）；bt 前三帧为 `check_pgdir` → `pmm_init` → `kern_init`；此时 532 断言通过 |
| 条件断点（后续启动） | `boot_pgdir_va` 仍是 `0xffffffffc020a000`；`[0]=0x000000002012bc11`（V|U 非叶页表项），`[2]=0x200000cf`；`get_page(...)` 返回非 NULL（`0xffffffffc02c0b80`）；bt 前三帧仍为 `check_pgdir` → `pmm_init` → `kern_init` |

进一步对照 Lab5 可发现两处完全对应的差异：

- Lab6 `get_pte()` 在创建第一级 / 第二级非叶页表项时写的是 `pte_create(..., PTE_U | PTE_V)`（244、258 行）；Lab5 对应位置（246、261 行）**只写 `PTE_V`**。
- Lab6 `check_pgdir()` 552 行断言 `boot_pgdir_va[0] & PTE_U`；Lab5 553 行已改为 `assert(!(boot_pgdir_va[0] & PTE_U));`，并写明“非叶 PTE 的 U 位是保留位”。

**根因**：RISC-V Sv39 规定非叶 PTE 的 U/D/A 位为保留位。首次启动的 `check_pgdir` 只通过 `get_pte` / `page_insert` 软件读写页表，未真正对低地址做数据访问，所以断言能通过并打印成功；但非叶项中的 `PTE_U` 已经埋下。随后 `check_boot_pgdir` 在 0x100 处建立页表并执行 `strcpy((void *)0x100, str)`，这是第一次由硬件做页表遍历；保留位被置 1 触发页错误，QEMU 未打印 panic 便 reset。由于 reset 不清 RAM，首次启动留下的 `boot_pgdir_va[0]=0x2012bc11` 被保留，第二次启动在 532 行看到有效低地址映射，`get_page(...)` 不再返回 NULL，断言失败。`boot_hartid` / `boot_dtb` 的异常同样来自 reset 后的内存残留。

**修复**：按 Lab5 成对修复两处，仅改 3 行：

```c
/* get_pte：非叶项只保留有效位 V */
*pdep1 = pte_create(page2ppn(page), PTE_V);
*pdep0 = pte_create(page2ppn(page), PTE_V);

/* check_pgdir：同步把旧约定断言取反 */
assert(!(boot_pgdir_va[0] & PTE_U));
```

**验证**：修复后未注入镜像启动时，`memory management`、`check_alloc_page`、`check_pgdir`、`check_boot_pgdir`、`kmalloc_init`、`check_vma_struct`、`check_vmm`、`setup timer interrupts` 共 8/8 全部命中，无 `user panic`、无 `kernel panic`；注入单元测试后 `RR/Stride` 两项 PASS，priority 的 `kernel_execve`、`main: fork ok`、`set priority 1..5`、`all user-mode processes have quit`、`init check memory pass` 全部命中，QEMU 持续运行到 40 秒超时（退出码 124）。

---

## 六、测试与验证

### 1. 未注入镜像启动验证

| 验证项 | 结果 |
|--------|------|
| 构建 | `make -j4` 成功 |
| QEMU 命令 | `qemu-system-riscv64 -machine virt -nographic -bios default -kernel bin/ucore.img` |
| 启动项 | 8/8（memory management、check_alloc_page、check_pgdir、check_boot_pgdir、kmalloc_init、check_vma_struct、check_vmm、setup timer interrupts） |
| panic | 无 `user panic`、无 `kernel panic` |
| 退出 | 40 秒被 `timeout` 终止，EXIT=124；之后持续打印 `100 ticks` |

关键输出摘录：

```text
memory management: default_pmm_manager
check_alloc_page() succeeded!
check_pgdir() succeeded!
check_boot_pgdir() succeeded!
kmalloc_init() succeeded!
check_vma_struct() succeeded!
check_vmm() succeeded.
++ setup timer interrupts
```

### 2. 注入单元测试与 priority 验证

在 `/tmp/lab6_verify` 副本中执行 `inject.py`，普通 `make -j4` 成功后，再用 `make build-priority DEFS+=-DDEBUG_GRADE` 构造 priority 镜像；QEMU 使用 `-kernel bin/ucore.img`，40 秒超时。

| 验证项 | 结果 |
|--------|------|
| 单元测试 | `[Test RR Scheduler] PASS`、`[Test Stride Scheduler] PASS` |
| priority 加载 | `kernel_execve: pid = 2, name = "priority".` |
| priority 流程 | `main: fork ok`、`set priority to 1..5` 全部命中 |
| 结束条件 | `all user-mode processes have quit.`、`init check memory pass.` 命中 |
| panic | 无 `user panic`、无 `kernel panic` |
| 退出 | EXIT=124，40 秒超时，持续 `100 ticks` |

关键输出摘录：

```text
[Test RR Scheduler] PASS
[Test Stride Scheduler] PASS
kernel_execve: pid = 2, name = "priority".
main: fork ok,now need to wait pids.
set priority to 1
...
set priority to 5
all user-mode processes have quit.
init check memory pass.
```

### 3. 正式 grade 结果

| 评分项 | 结果 | 线索 |
|--------|------|------|
| check result（RR / Stride） | WRONG，0/60 的一部分 | 缺少 `[Test RR Scheduler] PASS`、`[Test Stride Scheduler] PASS` |
| priority 输出 | WRONG | 缺少 `kernel_execve`、`main: fork ok`、`set priority to 5..1`、`all user-mode processes have quit`、`init check memory pass` |
| check output | WRONG | 缺少 8 个启动项 |

`make grade` 的 gdb 路径已通过 `~/bin/riscv64-unknown-elf-gdb` → `/usr/bin/gdb-multiarch` 解决，且 `which riscv64-unknown-elf-gdb` 验证成功；但 grade 使用的 QEMU 参数是 `tools/grade.sh:328` 的 `-device loader,file=bin/ucore.img,addr=0x80200000`，其日志 `Domain0 Next Address: 0x0`，内核未进入，因此所有评分项均缺失，最终 `Total Score: 0/60`。这与直接使用 loader 启动时观察到的 OpenSBI 行为一致；同一份内核改用 `-kernel bin/ucore.img` 时，未注入与注入验证均通过。该分数反映的是评分环境的启动器问题，不是调度器功能失败；正式分数需要修正 grade 的 `qemuopts` 后复核。

---

## 七、实验总结与收获

### 1. 调度器抽象与 OS 原理对照

| 实验机制 | OS 原理对应 | 关键认识 |
|----------|-------------|----------|
| `sched_class` 五函数指针 | 调度策略与机制分离 | 通用 `schedule()` 不关心 RR/Stride 的差异，只依赖统一接口；策略通过 `default_sched_class` 替换 |
| `run_queue` + `time_slice` | 就绪队列与时间片轮转 | 时间片是 RR 的抢占粒度；`proc_tick` 只在时钟中断递减，减到 0 才置 `need_resched` |
| `skew_heap` + `stride` | 加权公平调度 | Stride 用累计虚拟时间实现比例公平；比较器方向决定最小 stride 在堆顶 |
| `switch_to` + `proc_run` | 上下文切换 | `switch_to` 只切换 callee-saved 寄存器和栈，地址空间切换由 `satp` 在前面完成 |
| `alloc_proc` 调度字段 | 进程控制块 | 调度器需要的队列节点、优先级、时间片必须在创建时初始化，否则第一次入队即访存错误 |

### 2. OS 原理中重要但实验未覆盖的内容

- **多核与 TLB Shootdown**：本实验为单核，未涉及多核下修改页表后的远程 TLB 失效与自旋锁竞争。
- **CFS 的 vruntime 红黑树**：本实验只实现 RR 与 Stride，未实现 CFS 的虚拟运行时间与红黑树选择。
- **按需调页与缺页异常**：本实验在 `load_icode` 中一次性分配用户页，未实现 Lazy Allocation / Swap；因此也不存在 `do_pgfault` 这条路径。
- **页表权限的细粒度控制**：为简化，所有用户页统一映射为 `U|R|W|X`，未区分只读代码段与可写数据段。

### 3. AI 协作开发经验

本次实验的初始骨架缺少 Lab2–Lab5 的支撑代码，**AI Agent 在“盘点缺失符号、按骨架版本回填前序代码、设计定点探针”上作用明显**：它快速列出了 PMM / 页表 / Trap / 进程 / 系统调用的缺口，并按 Lab5 语义补入函数；在“开启分页即死机”“页表全对却 fault”这类启动期问题上，通过 GDB 观察 `scause` / `sepc` / `stvec` / 原始 PTE，把范围一步步缩小到 `entry.S` 恒等映射与非叶 PTE 的保留位。

我们的协作模式是 **“AI 写补丁 → 人类在 WSL 编译并抛回报错 → AI 定点修复”** 的 Human-in-the-loop 闭环：由于本机没有图形化调试器，所有编译与 QEMU 验证都在 WSL 完成，日志和 GDB 输出就是最好的调试输入。这套流程把涉及 8 个模块回填、两个调度器实现、两个启动期 Bug 的任务压缩到了可接受的时间内。

---

## 附录 A：构建与运行

```bash
make                                     # 编译内核 + 用户程序
make qemu                                # 运行（Ctrl-A X 退出）
make grade                               # 自动注入测试并评分（本机启动器问题见附录 B）
make build-priority DEFS+=-DDEBUG_GRADE  # 构造 priority 验证镜像
```

## 附录 B：GDB 调试命令清单与验证记录

### B.1 启动期调试命令

```bash
# 终端 1：QEMU 冻结在第一条指令，gdbstub 监听 1234
qemu-system-riscv64 -machine virt -nographic -bios default \
  -kernel bin/ucore.img -s -S

# 终端 2：连接并观察 entry.S 的页表切换
gdb-multiarch bin/kernel \
  -ex 'set architecture riscv:rv64' \
  -ex 'target remote localhost:1234' \
  -ex 'b *0x80200038' \
  -ex 'c'

(gdb) info registers scause sepc stvec satp
(gdb) x/16i $pc
(gdb) x/24i 0x80200038

# 问题 2：观察 check_pgdir 的 532 行断言
(gdb) b pmm.c:532
(gdb) c
(gdb) p/x boot_pgdir_va
(gdb) x/4gx boot_pgdir_va
(gdb) p get_page(boot_pgdir_va, 0x0, 0)
(gdb) bt

# 捕获二次启动时低地址页表项已非零
(gdb) b pmm.c:532 if boot_pgdir_va[0] != 0
(gdb) c
```

关键观察项：

```text
p/x $scause      # 0xc = instruction page fault
p/x $sepc        # 0x80200038，satp 打开后取下一条指令的位置
p/x $stvec       # 0x0，idt_init 尚未初始化
x/4gx boot_pgdir_va
# 首次启动：[0]=0x0, [2]=0x200000cf
# 二次启动：[0]=0x2012bc11（V|U 非叶项）
```

> 若 WSL 中没有 `riscv64-unknown-elf-gdb`：`sudo apt install gdb-multiarch`，或创建软链 `~/bin/riscv64-unknown-elf-gdb -> /usr/bin/gdb-multiarch`。

### B.2 验证记录

- 未注入镜像：启动项 8/8，无 panic，40 秒超时后持续 `100 ticks`。
- 注入单元测试：`[Test RR Scheduler] PASS`、`[Test Stride Scheduler] PASS`；priority 的 `kernel_execve`、`main: fork ok`、`set priority 1..5`、`all user-mode processes have quit.`、`init check memory pass.` 全部命中；无 panic。
- 正式 `make grade`：gdb 路径已解决，但 `tools/grade.sh:328` 使用 `-device loader` 时 OpenSBI 的 `Domain0 Next Address: 0x0`，内核未进入，得分为 0/60；同一内核改用 `-kernel bin/ucore.img` 的等价验证通过。正式分数需修正评分脚本 `qemuopts` 后复核。