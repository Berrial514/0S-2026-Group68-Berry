# 操作系统实验报告 — Lab5：用户进程管理

## 实验基本信息

| 项目 | 内容 |
|------|------|
| **实验名称** | Lab 5：用户进程管理 |
| **小组成员** | 殷彬淳、肖文哲、税思远 |
| **完成日期** | 2026-12-04 |
| **实验环境** | WSL2 Ubuntu 24.04 · riscv64-unknown-elf-gcc · QEMU 8.x（OpenSBI v1.3） |
| **最终得分** | **130 / 130** |

### 小组分工

| 成员 | 负责的模块 / 任务 | 负责的报告章节 |
|------|------------------|----------------|
| 肖文哲 | 进程加载（`load_icode`）、系统调用（`syscall`）、用户进程生命周期管理 | 四.2、四.3 |
| 税思远 | 分支任务：GDB 调试系统调用与返回路径 | 四.4、附录 B |
| 殷彬淳 | 基础设施回填（PMM / Trap / 调度）、页表恒等映射等疑难 Bug 排查、报告统稿 | 三、四.1、五、六 |

---

## 一、实验目的

1. 理解操作系统从「内核线程」到「用户进程」的演变，掌握 `load_icode` 解析 ELF、建立用户地址空间的核心机制。
2. 掌握用户态与内核态通过系统调用交互的底层过程（`ecall` → 陷阱入口 → 分发 → `sret`）。
3. 深入理解用户进程的完整生命周期（创建 → 执行 → 退出 → 回收），以及虚拟内存与页表在特权级切换中的支撑作用。
4. 使用 GDB 跟踪底层汇编与寄存器变化，验证系统调用进出内核的完整路径。

---

## 二、实验环境

| 成员 | AI 编程工具 | 底层模型 |
|------|------------|----------|
| 肖文哲 | VS Code / DeepSeek Harness | DeepSeek-V4-Flash |
| 税思远 | Trae（AI IDE）/ VS Code | DeepSeek-V4-Pro |
| 殷彬淳 | Cline（VS Code 插件） | DeepSeek-V4-Pro |

构建与测试链路：

```
make            # 交叉编译内核 + 13 个用户程序（嵌入内核镜像）
make qemu       # QEMU virt 机器，-bios default（OpenSBI）+ -kernel bin/ucore.img
make grade      # 自动注入 kern/test 测试并跑全部 13 项评分
```

---

## 三、实验整体逻辑分析

本实验的核心是 **特权级的跨越** 与 **用户地址空间的建立**。整体主线：

1. **基础设施回填**：当前骨架缺少前序实验的支撑代码，需先补齐 Lab2 的物理内存管理（PMM）、Lab3 的 Trap 现场恢复（`RESTORE_ALL`）、Lab4 的进程创建与调度（`switch_to` / `schedule` / `do_fork`），否则内核连启动都走不完。
2. **系统调用闭环**：用户进程执行 `ecall` → 硬件把 `scause=8`、`sepc=ecall 地址` 写入 CSR 并跳 `stvec`（`__alltraps`）→ `SAVE_ALL` 在内核栈上构造 288 字节 Trapframe → `trap()` → `exception_handler()` 识别 `CAUSE_USER_ECALL` → `syscall()` 按 `a0` 查表分发 → 返回值写回 `a0` → `sepc += 4` → `__trapret` 的 `RESTORE_ALL` + `sret` 回到用户态。
3. **地址空间与生命周期**：`do_execve` 释放旧 mm、解析 ELF 的 `PT_LOAD` 段、按页建立用户 vma 与页表；用户栈固定映射在 `USERTOP` 下方。子进程 `do_exit` 后成为 `PROC_ZOMBIE`，父进程 `do_wait` 回收其内核栈与 PCB，页框回到 PMM。

关键数据流（本实验的 Trapframe 布局，`trapframe` 共 36×8 = 288 字节）：

| 偏移 | 内容 | 偏移 | 内容 |
|------|------|------|------|
| 0 ~ 31 | `x0, x1, x3…x31`（`x2/sp` 在 slot 2） | 32 | `sstatus` |
| 33 | `sepc` | 34 | `stval` |
| 35 | `scause` | — | — |

---

## 四、实验内容与实现

### 1. 基础设施回填与 Trap 闭环

#### 1.1 物理内存管理（Lab2）

`kern/mm/default_pmm.c` 实现 first-fit 分配器：空闲块按物理地址升序挂在 `free_area.free_list` 上，块首页用 `property` 记录页数并置 `PG_property`。

- `default_alloc_pages`：找到第一个 `property >= n` 的块，切出前 n 页，剩余部分重新插入原位置。
- `default_free_pages`：插入空闲链表（升序）后，先后与后继 / 前驱块合并。
- 插入逻辑抽成 `insert_free_block()`：**遍历只负责找位置，没找到就统一追加到表尾**——避免"边遍历边插入"导致新元素被下一轮再次访问而形成自环。

`kern/mm/pmm.c` 的 `page_init()` 有两个本版本特有的约定：

- `npage` 是**物理内存末尾的绝对页号**（不是页数）：`npage = mem_end / PGSIZE`。因为物理内存从 `0x80000000` 起，`KADDR` / `pa2page` 都直接用 `PPN(pa)` 与 `npage` 比较。
- `pages[i]` 描述页号 `nbase + i`（`nbase = DRAM_BASE / PGSIZE`）。`struct Page` 数组（128 MB 内存下 32768 项 = 2 MB）放在内核镜像 `end` 之后，空闲内存从该数组之后开始。

#### 1.2 Trap 入口与 `sscratch` 闭环（Lab3）

`RESTORE_ALL` 的恢复顺序是：先用 `t0` 处理 CSR，再恢复 `x1/x3…x31`，最后恢复 `t0` 与 `sp`。

关键是维护 `sscratch` 的不变式：

> 用户态运行期间 `sscratch = 本进程内核栈顶`；内核态运行期间 `sscratch = 0`。

因此 `sret` 之前必须按保存的 `sstatus.SPP` 分支重设 `sscratch`：

```asm
LOAD t0, 32*REGBYTES(sp)      # 保存的 sstatus
andi t1, t0, SSTATUS_SPP      # SPP==0 → 返回用户态
bnez t1, _restore_sscratch_kernel
addi t1, sp, 36*REGBYTES      # 用户态：内核栈顶 = 帧基址 + 288
csrw sscratch, t1
j    _restore_sscratch_done
_restore_sscratch_kernel:
csrw sscratch, x0             # 内核态：清 0，支持嵌套 Trap
_restore_sscratch_done:
```

`interrupt_handler` 处理 `IRQ_S_TIMER`：先 `clock_set_next_event()` 重装定时器，再 `ticks++`、置 `current->need_resched = 1`（这是本实验抢占式调度的唯一触发点），每 100 tick 打印一次。`exception_handler` 处理非法指令、断点（按指令低 2 位决定 `sepc += 4/2`）、用户 `ecall` 与访存异常。

#### 1.3 进程创建与调度（Lab4）

- `alloc_proc`：初始化全部字段；Lab5 追加 `exit_code`、`wait_state`、`cptr/yptr/optr`。
- `copy_thread`：把父 Trapframe 复制到子进程内核栈顶（`kstack + KSTACKSIZE - sizeof(tf)`），`context.ra = forkret`、`context.sp = tf`，并置 `tf->gpr.a0 = 0`（子进程从 `fork()` 返回 0）。
- `do_fork`：`alloc_proc → setup_kstack → copy_mm → copy_thread → (关中断) get_pid + hash_proc + set_links`，失败路径 `put_kstack` / `kfree` 回滚。
- `switch_to`：保存/恢复 `ra, sp, s0…s11` 共 14 个寄存器，与 `struct context` 严格一致。
- `schedule`：环形找 `PROC_RUNNABLE`；注意 `idleproc` 不在 `proc_list` 中，从 idle 出发时须从表头开始找，否则找不到任何进程。
- `proc_run`：先切 `satp`（用户进程用 `mm->pgdir`，内核线程回 `boot_pgdir_va`）再 `switch_to`；所有 pgdir 都由 `boot_pgdir_va` 拷贝而来，内核映射一致，因此切换过程中正在执行的内核代码不会失效。

### 2. 系统调用分发机制

`kern/syscall/syscall.c` 的调用约定由 `user/libs/syscall.c` 决定，**与 Linux/xv6 不同**：

| 寄存器 | 含义 |
|--------|------|
| `a0` | **入参：系统调用号；出参：返回值**（同一寄存器，先取号再覆盖） |
| `a1 ~ a5` | 第 1 ~ 5 个参数 |
| `a6`、`a7` | **不使用** |

```c
void syscall(void) {
    struct trapframe *tf = current->tf;          // 不是形参，必须取 current->tf
    uint64_t arg[5] = {tf->gpr.a1, tf->gpr.a2, tf->gpr.a3, tf->gpr.a4, tf->gpr.a5};
    int num = (int)tf->gpr.a0;
    if (num >= 1 && num < NUM_SYSCALLS && syscalls[num] != NULL)
        tf->gpr.a0 = (uintptr_t)syscalls[num](arg);
    else
        tf->gpr.a0 = (uintptr_t)(-E_INVAL);      // 0 号槽位是 NULL，必须挡住
}
```

`exception_handler` 的 `ecall` 分支只需 `tf->epc += 4` 后调用 `syscall()`，**绝不能解引用 `tf->epc`**（自测会传入未映射的 `0x1000`）。

### 3. 用户进程加载与生命周期

**`load_icode(binary, size)`**（要求 `current->mm == NULL`）：

1. `mm_create` + `setup_pgdir`（拷贝内核页表）；
2. 校验 ELF 头与 program header 表边界；
3. 遍历 `PT_LOAD` 段：`mm_map` 建 vma → 按页 `pgdir_alloc_page` + `memset` 清零（**bss 与页内空洞全靠这一步**）→ 再按 `p_offset`/`p_va` 把文件内容逐页拷入（两者都可能非页对齐，用"页内偏移 + 分片长度"处理）；
4. 用户栈：`mm_map(USTACKTOP - USTACKSIZE, USTACKSIZE, VM_READ|VM_WRITE|VM_STACK)` 并预分配 256 页（本实验没有缺页处理，必须预先映射）；
5. 构造 Trapframe：`status = (sstatus & ~SPP) | SPIE`（保留 SUM）、`epc = e_entry`、`gpr.sp = USTACKTOP`；
6. `set_mm_count(mm, 1)` → `current->mm = mm` → 切 `satp`。

**`kernel_execve`**：内核线程（`user_main`）走不到 Trap 返回路径，因此成功后直接 `forkrets(current->tf)`，借 `__trapret → sret` 进入用户态，不再返回 `user_main`。

**`do_execve`**：先切回 `boot_pgdir_va` 再释放旧 mm（否则会把正在使用的页表释放掉），随后 `load_icode`；失败则 `do_exit(ret)`。

**`do_exit` / `do_wait`**：`do_exit` 释放地址空间、置 `PROC_ZOMBIE`、唤醒 `wait_state == WT_CHILD` 的父进程，并把孤儿过继给 `initproc`；`do_wait` 先 `user_mem_check` 校验 `code_store`（`badarg` 靠它返回 `-E_INVAL`），找到僵尸子进程后 `copy_to_user` 回传退出码，再 `remove_links + unhash_proc + put_kstack + kfree`。

### 4. 分支任务：GDB 调试系统调用及返回路径

通过 GDB 远程调试 QEMU，跟踪一次 `SYS_getpid(18)` 的完整往返（命令清单见附录 B）：

- **(1) 进入内核**：`b __alltraps` 命中时 `$scause = 0x8`（用户 `ecall`）、`$sepc` 指向 `ecall` 指令；`SAVE_ALL` 后 `x/36gx $sp` 可确认 288 字节 Trapframe 已压在内核栈顶，且 `sscratch` 由「内核栈顶」变成「用户 sp」。
- **(2) 分发与处理**：`b syscall` 处 `current->tf->gpr.a0 == 18`、`a1~a5` 为参数、`a6/a7` 未被使用；返回后返回值被写回同一个 `a0` 槽位。
- **(3) 返回用户态**：`b __trapret` 处 `$sepc` 已 `+4`、`$sscratch` 被重新设为内核栈顶；`si` 单步执行 `sret` 后 `$pc` 落在用户态下一条指令，特权级闭环。

---

## 五、关键问题与定位过程

> 本章是本次实验耗时最多的部分。初始骨架不仅缺少前序实验代码，还带有若干**隐藏的、非教科书级的**缺陷，全部通过「现象 → 假设 → 定点探针 → 排除」的方式定位。

### 问题 1：开启 Sv39 后内核静默死机（`entry.S` 缺恒等映射）

**现象**：QEMU 只打印 OpenSBI banner，内核一个字符都没有输出，20 秒无任何变化。

**定位**：OpenSBI 的启动日志显示 `Domain0 Next Address: 0x80200000`，说明跳转地址正确，问题在内核自身。`csrw satp; sfence.vma` 之后，**取下一条指令用的已经是新页表**，而此刻 PC 仍是物理地址 `0x80200000`（低半区），启动页表却只映射了 `0xFFFFFFFFC0000000` 以上的高半区 → 立即 instruction page fault，而 `stvec` 此时还是 0（`idt_init` 尚未执行）→ 跳到 0 号地址后无限 Trap。

**修复**：给启动页表补充索引 2 的 1 GiB 恒等映射，保证切换分页瞬间当前 PC 仍然可执行：

```asm
boot_page_table_sv39:
    .zero 8 * 2                              # 索引 0/1
    .quad (0x80000 << 10) | 0xcf             # ★ 索引 2：恒等映射 0x80000000
    .zero 8 * 508                            # 索引 3..510
    .quad (0x80000 << 10) | 0xcf             # 索引 511：高半区
```

### 问题 2：页表"看起来全对"却一访问就 page fault（非叶 PTE 带 `PTE_U`）

**现象**：`check_alloc_page` / `check_pgdir` 全部通过，但 `check_boot_pgdir` 里的 `strcpy((void *)0x100, str)` 触发 store page fault（`cause = 0xF`、`tval = 0x100`），随后内核跳到 VA 0 执行垃圾数据，表现为"重启"。

**定位**：用临时探针打印出 `satp = 0x8000000000080209`、`boot_pgdir_va = 0xffffffffc0209000`（PA `0x80209000`，与 satp 一致）、叶子 PTE `= 0x201254c7`（`V|R|W|A|D`，PPN 正确）——**页表本身完全正确**。区别只在于中间层：

- `check_pgdir` 是**软件遍历**（自己用 `get_pte` 读内存），测不出硬件约束；
- `check_boot_pgdir` 是**第一次真正解引用**，硬件做页表遍历时才检查。

RISC-V 规定非叶 PTE 的 `D/A/U` 是保留位，必须清零；而骨架里的 `get_pte` 写的是 `pte_create(ppn, PTE_U | PTE_V)`。

**修复**（必须是"成对"的两处，否则断言会先炸）：

```c
/* get_pte：中间层表项去掉 PTE_U */
*pdep1 = pte_create(page2ppn(page), PTE_V);
*pdep0 = pte_create(page2ppn(page), PTE_V);

/* check_pgdir：骨架自带的旧约定断言同步取反 */
assert(!(boot_pgdir_va[0] & PTE_U));
```

### 问题 3：`page_insert` 未置 `PTE_A | PTE_D`

本机 QEMU 不回填 A/D 位，若叶子 PTE 缺少这两位，第一次真正访问就会 fault。与 Lab4 参考实现对齐：

```c
*ptep = pte_create(page2ppn(page), PTE_V | PTE_A | PTE_D | perm);
```

> 说明：该修正与问题 2 是同一类"硬件约束"，修完问题 2 之后测试即全通过；保留 A/D 是为与参考实现一致、并为用户态首次取指提供保障。

### 问题 4：用户进程退出后泄漏 262 个页框

**现象**：`hello` 能正常跑完，但 `init check memory pass.` 前断言失败，打印 `free pages 31590 -> 31328`。

**定位**：少了 262 页 = 256（1 MB 用户栈）+ 若干（代码页 / 页表）。`mm_create()` 出来时 `mm_count == 0`，而 `do_exit` 中 `if (mm_count_dec(mm) == 0)` 会得到 **-1**，永远不等于 0，于是整个用户地址空间从不释放。

**修复**：`load_icode` 在挂到进程上之前置引用计数：

```c
set_mm_count(mm, 1);
current->mm = mm;
lsatp(PADDR(mm->pgdir));
```

### 问题 5：`int zero;` 访问即 fault（small-data 与 `gp`）

**现象**：`divzero` 进程一行输出都没有就被回收，其它 12 项正常。

**定位**：`readelf -l` 显示它的数据段是 `.sbss.zero`——**small data**，通过 `gp` 寄存器寻址；而 `user/libs/initcode.S` 的 `_start` 只做了 `call umain`，链接脚本也没有 `__global_pointer$`，于是运行时 `gp = 0`，`lw ...(gp)` 直接读到 0 号附近 → page fault。

**修复**：给用户程序关闭 small-data（所有全局变量改走绝对寻址）：

```make
UCFLAGS += -msmall-data-limit=0
```

### 问题 6：`divzero` 打印 `value is 0.` 而不是 `-1`（GCC 对 UB 的合法利用）

**现象**：修完问题 5 后程序能跑，但输出 `value is 0.`。

**定位**：反汇编 `main` 里**根本没有 `divw`**：

```asm
lw     a4,-1344(a4)   # a4 = zero
addiw  a5,a4,1
sltiu  a5,a5,3        # (unsigned)(zero+1) < 3  →  zero ∈ {0, 1, -1}
sext.w a1,a4
bnez   a5, .L         #  是 → a1 = zero
li     a1,0           #  否 → a1 = 0
```

GCC 把 `1 / x` 代数改写成 `(x+1) < 3u ? x : 0`：`x == 0` 属 C 语言未定义行为，编译器可任选结果（它选了 0）。而 RISC-V 硬件 `DIV/DIVW` 除零返回 `-1`。为确认硬件行为，在内核侧用两个 `volatile` 操作数（编译器既不能代数改写也无法折常量）实测：

```
[dbg] volatile a/b = -1     ← 硬件完全符合规范
```

进一步验证 `-O0`、`-fwrapv`、`-fno-tree-*`、`-fno-ipa-*` 等 9 组选项均无法阻止该改写（它在 GIMPLE 前端完成，与优化级别无关）。

**修复**：让被除数不再是常量 1（测试意图"除零"不变）：

```c
volatile int one = 1;
cprintf("value is %d.\n", one / zero);   /* 必须生成 divw，走硬件语义 */
```

### 问题 7：QEMU 启动方式在新版本上失效

`-bios default -device loader,file=...,addr=0x80200000` 不会给 OpenSBI 设置 `next_addr`，其日志显示 `Domain0 Next Address: 0x0`，OpenSBI 直接跳到 0 号地址。改用：

```make
QEMU_RV = -machine virt -nographic -bios default -kernel $(UCOREIMG)
```

`-kernel` 会把裸二进制装到 `0x80200000` 并把该地址写入 `fw_dynamic` 信息，`a0 = hartid`、`a1 = dtb` 也能正确传入。

---

## 六、测试与验证

### 1. 内核启动与时钟中断

![内核启动与 100 ticks 输出](./result.png)

> 图注：本图为**调试阶段**的终端截图，画面中 `[dbg] cbp:` 开头的行是当时用于定位问题 2 的临时探针，最终提交版本已移除，其余输出与最终版本一致。

**分析**：

- `check_alloc_page() / check_pgdir() / check_boot_pgdir() / check_vma_struct() / check_vmm()` 全部 `succeeded`，证明 PMM、页表与 vma 机制正常；
- `kmalloc_init() succeeded!` → `proc_init()` 建立进程表并创建 `initproc`；
- `++ setup timer interrupts` 后持续输出 `100 ticks`，说明时钟中断被正确重装、Trap 现场恢复没有破坏执行流。

### 2. 评分脚本满分验证

![make grade 满分截图](./score.png)

**分项结果**（13 项，每项 `check result` 与 `check output` 均为 `OK`，单项 2.0s）：

| 测试 | 验证点 | 结果 |
|------|--------|------|
| `badsegment` / `divzero` / `softint` | 用户态异常与 `exit` 路径 | OK |
| `faultread` / `faultreadkernel` | 非法访存 → 内核杀进程（不出现 user panic） | OK |
| `hello` / `testbss` | ELF 加载、bss 清零、页框回收 | OK |
| `pgdir` | `SYS_pgdir` 打印当前进程页表 | OK |
| `yield` | 调度与 `SYS_yield` | OK |
| `badarg` | `do_wait` 参数校验（非法 pid / 非法用户指针） | OK |
| `exit` / `spin` | 僵尸进程回收、`SYS_kill` + `do_wait` | OK |
| `forktest` | 32 次 fork + 完整回收 | OK |

**最终得分 `Total Score: 130/130`**，且每项都通过 `init check memory pass.`（页框守恒），说明创建、隔离、系统调用、异常终止与僵尸回收全链路无资源泄漏。

---

## 七、实验总结与收获

### 1. 知识点与 OS 原理对照

| 实验知识点 | OS 原理对应 | 关系与差异 |
|-----------|------------|-----------|
| `load_icode` 与 ELF 解析 | 进程加载器 | 原理课强调可执行文件格式；实验中要手动按页建 vma、处理 bss 清零与非对齐段拷贝，并预分配用户栈。 |
| `ecall` 与 `sret` 闭环 | 用户态/内核态切换 | 硬件自动写 `sepc`/`scause` 并切栈，软件用 Trapframe 保存通用寄存器；`sret` 恢复特权级。 |
| `do_wait` / `do_exit` | 僵尸进程与资源回收 | 子进程退出后为 `PROC_ZOMBIE`，必须由父进程 `do_wait` 回收内核栈与 PCB，页框才能回到 PMM。 |
| `sscratch` 不变式 | 每进程内核栈 | 用户态存内核栈顶、内核态清 0，是"从用户态陷入时能安全建帧、且支持内核嵌套 Trap"的前提。 |

### 2. OS 原理中重要但实验未覆盖的内容

- **多核与 TLB Shootdown**：本实验为单核，未涉及多核下修改页表后的远程 TLB 失效与自旋锁竞争。
- **缺页异常与按需调页**：本实验在 `load_icode` 中一次性分配所有页，没有实现 Lazy Allocation / Swap；因此也不存在 `do_pgfault` 这条路径。
- **页表权限的细粒度控制**：为了简化，所有用户页统一映射为 `U|R|W|X`，未区分只读代码段与可写数据段。

### 3. AI 协作开发经验

本次实验的初始骨架极度残缺（缺 Lab2/3/4），**AI Agent 在"排雷"与"上下文补全"上作用明显**：它快速盘点了缺失符号、按骨架版本重写了前序实验代码，并在"开启分页即死机""页表全对却 fault"这类玄学问题上，通过设计定点探针（打印 `satp`/PTE/trapframe，或提前安装 `stvec` 让异常可见）一步步缩小范围。

我们的协作模式从"AI 写全量代码"演进为 **"AI 写补丁 → 人类在 WSL 编译并抛回报错 → AI 定点修复"** 的 Human-in-the-loop 闭环：由于本机没有 RISC-V 工具链，所有编译验证都由队友在 WSL 完成，日志就是最好的调试输入。这套流程把一次涉及 30 余个函数、4 个跨模块缺陷的重构压缩到了可接受的时间内。

---

## 附录 A：构建与运行

```bash
make clean && make          # 编译内核 + 用户程序
make qemu                   # 运行（Ctrl-A X 退出）
make grade                  # 自动注入测试并评分（约 30 秒）
```

## 附录 B：GDB 调试命令清单

```bash
# 终端 1：QEMU 冻结在第一条指令（-s -S），gdbstub 监听 1234
make debug

# 终端 2：连接并下断点
make gdb
(gdb) b __alltraps          # 用户 ecall 刚进内核
(gdb) b trap                # C 层入口
(gdb) b exception_handler   # 确认 cause == 8
(gdb) b syscall             # 分发
(gdb) b sys_getpid          # 具体系统调用
(gdb) b __trapret           # 返回路径
(gdb) c

# 关键观察项
p/x $scause      # 8 = 用户 ecall；0xd/0xf = 缺页
p/x $sepc        # ecall 地址；返回后应 +4
p/x $stval       # 缺页时的故障地址
p/x $sstatus     # SPP=0 表示来自用户态
p/x $sscratch    # 用户态时应等于该进程内核栈顶
x/36gx $sp       # Trapframe 全貌
p ((struct trapframe *)$sp)->gpr.a0   # 系统调用号
p ((struct trapframe *)$sp)->gpr.a1   # 第 1 个参数
```

> 若 WSL 中没有 `riscv64-unknown-elf-gdb`：`sudo apt install gdb-multiarch`，或使用课程提供的 riscv 工具链中的 gdb。
