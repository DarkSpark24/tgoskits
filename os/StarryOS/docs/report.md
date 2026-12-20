# StarryOS TTY 作业控制实验报告

## 1. 实验背景和目标

在支持作业控制的 Shell 中，如果后台运行着一个标准输入连着控制终端的 `cat &`，它第一次读终端时就应该收到 `SIGTTIN` 并暂停；等用户执行 `fg` 将其调回前台后，刚才被中断的读取需要继续完成，将输入读出。写终端则适用另一套规则：通常后台进程往终端打印不受限制，但如果用户通过 `stty tostop` 开启了写限制，普通后台作业写终端就要收到 `SIGTTOU` 并暂停。无论读写，只要进程忽略或阻塞了对应的信号，或者自身属于孤儿进程组，内核都要按规则返回 `EIO` 或直接放行。

### 1.1 会话、进程组和终端的关系

判断一次终端读写能否放行，需要同时检查进程、进程组、会话和终端四方的状态。例如 Shell 启动了一个带管道的后台命令，Shell 在 A 组，管道中的两个进程在 B 组，三者位于同一会话中，但终端当前把前台交给了 A 组。

```mermaid
flowchart LR
    S[会话 Session] --> G1[进程组 A]
    S --> G2[进程组 B]
    G1 --> Shell[shell]
    G2 --> P1[作业进程 1]
    G2 --> P2[作业进程 2]
    S --> T[控制终端]
    T -->|前台组| G1
```

StarryOS 中与这套关系对应的结构如下：

| 对象 | 代码位置 | 主要字段与作用 |
| --- | --- | --- |
| 会话 `Session` | [session.rs](../kernel/src/task/process/session.rs) | 保存 `sid`、包含的 `process_groups` 以及关联的 `terminal` |
| 进程组 `ProcessGroup` | [group.rs](../kernel/src/task/process/group.rs) | 保存 `pgid`、所属 `session` 和成员列表 `processes`，用于发送组信号和判断孤儿组 |
| 终端作业状态 `JobControlState` | [job.rs](../kernel/src/pseudofs/dev/tty/terminal/job.rs) | 记录终端所属的 `session`，以及当前的 `foreground` 前台进程组 |
| 进程的控制终端绑定 | [task/mod.rs](../kernel/src/task/mod.rs) 与 [tty/mod.rs](../kernel/src/pseudofs/dev/tty/mod.rs) | 通过 `controlling_terminal()` 和 `BoundTty` 判断正在访问的设备是否为自身控制终端 |
| 信号状态 | [task/signal.rs](../kernel/src/task/signal.rs) 与 [action.rs](../signal/src/action.rs) | `thread.signal().blocked()` 记录线程屏蔽掩码，`signals.process().actions()` 记录进程信号处置 |

围绕这套关系，控制终端与前后台状态的建立和切换通常分为四步：
1. **建立会话**：进程调用 `setsid()`。StarryOS 的 [sys_setsid()](../kernel/src/syscall/task/job.rs) 创建新会话和初始进程组，并调用 `clear_controlling_terminal()` 清除原有的控制终端绑定。
2. **绑定控制终端**：会话首进程带 `O_NOCTTY` 打开从端，再显式调用 `TIOCSCTTY`。`Tty::bind_to_at()` 验证调用者为会话首进程后，在终端登记该会话、将首进程所在组设为前台组，并在进程中保存 `BoundTty` 绑定。
3. **移入后台**：子进程最初与父进程同组，调用 `setpgid(0, 0)` 后新建 B 组，而终端记录的前台组仍是 A。此时继续读原有的从端描述符就会触发后台检查。
4. **交接前台与恢复**：父进程调用 `tcsetpgrp(tty, job)` 将终端前台组从 A 改为 B，再发送 `SIGCONT`。在此过程中各进程所属的组本身不变，但前后台身份已经交换。

测试中同时使用了 `setpgid()` 和 `tcsetpgrp()`：前者移动同一进程的组归属，适合让测试进程反复进出前台；后者在不改变进程所属组的前提下移交终端，用于模拟 Shell 将后台作业调回前台并恢复执行的过程。

### 1.2 原有实现的不足

实验前的 StarryOS 已经能够切换前后台组（历史提交 `e194381a61` 已梳理了前台组判断时的锁顺序），也实现了键盘控制字符（`SIGINT`/`SIGTSTP`）发送和基本的作业停止唤醒（`do_job_stop()`），但设备读写和系统调用返回路径上存在以下缺失：

* **后台读统一返回 `WouldBlock`**：`Tty::read_at()` 在调用者不处于前台组时直接返回 `WouldBlock`。在非阻塞 I/O 路径 [poll_io_with_wake()](../kernel/src/task/future.rs) 中，遇到 `WouldBlock` 会先登记等待事件并重试一次；若重试后仍为 `WouldBlock` 且描述符带有 `O_NONBLOCK`，便向用户态返回 `EAGAIN`（其他错误如 `Io` 或 `Interrupted` 则直接返回）。因此旧版实现既没有区分信号处置并返回 `EIO`/`EINTR`，也没有向后台进程组发送 `SIGTTIN`。
* **脱离控制终端后误拒**：进程调用 `setsid()` 清空自身控制终端绑定后，若仍持有旧终端的从端描述符并尝试读取，由于旧逻辑仅比较当前组与设备前台组，导致合法访问非控制终端时仍被拒绝并返回 `EAGAIN`。
* **后台写缺少 `TOSTOP` 检查**：`TCSETS` 通过 `with_legacy()` 合入终端配置并交给 `apply_termios_update()` 保存，`Tty::write_at()` 加载终端属性后直接交给 [write_output_bytes()](../kernel/src/pseudofs/dev/tty/terminal/ldisc.rs) 进行输出处理（如开启相应标志时将换行转换为回车加换行），没有根据 `TOSTOP` 拦截后台写入或发送 `SIGTTOU`。
* **缺少孤儿进程组判定**：内核未实现 `ProcessGroup::is_orphaned()`，无法按规范拒绝孤儿进程组的后台读写。
* **作业恢复后无法重启系统调用**：设备层返回 `VfsError::Interrupted` 后，系统调用分发器未将其识别为可重启中断，导致按默认动作暂停的作业在 `SIGCONT` 唤醒后直接收到 `EINTR`，无法继续完成之前的读写。

---

## 2. 实现方式

### 2.1 访问规则和检查点

对照 Linux v6.12 的 [n_tty.c](https://github.com/torvalds/linux/blob/v6.12/drivers/tty/n_tty.c#L2123-L2134)（读路径 `job_control()` 调用）与 [写入检查](https://github.com/torvalds/linux/blob/v6.12/drivers/tty/n_tty.c#L2366-L2370)，以及公共检查函数 [__tty_check_change()](https://github.com/torvalds/linux/blob/v6.12/drivers/tty/tty_jobctrl.c#L16-L63)，后台读写控制终端按如下规则和顺序判断：

| 当前情况 | 读操作 | 写操作（关闭 `TOSTOP`） | 写操作（开启 `TOSTOP`） |
| --- | --- | --- | --- |
| 伪终端主端，或不是自身的控制终端 | 放行 | 放行 | 放行 |
| 没有前台组，或调用者在前台组 | 放行 | 放行 | 放行 |
| 在后台组，且忽略或阻塞了对应信号 | 返回 `EIO` | 放行 | 放行 |
| 其余后台孤儿进程组 | 返回 `EIO` | 放行 | 返回 `EIO` |
| 其余普通后台进程组 | 给调用组发 `SIGTTIN` | 放行 | 给调用组发 `SIGTTOU` |

规则的匹配顺序十分重要，尤其是同时满足“孤儿组”和“忽略/阻塞信号”的条件时。例如开启 `TOSTOP` 后，如果一个孤儿组将 `SIGTTOU` 设为忽略或阻塞，由于信号处置检查优先于孤儿组检查，该写操作仍然被放行；只有未忽略也未阻塞信号的孤儿组才会收到 `EIO`。

我们在 [tty/mod.rs](../kernel/src/pseudofs/dev/tty/mod.rs) 中将公共判断逻辑提取为 `check_job_control(signo)`，具体流程如下：

```mermaid
flowchart TD
    A[进入终端读写] --> B{伪终端主端}
    B -->|是| OK[放行]
    B -->|否| C{操作方向}
    C -->|读| R[选择 SIGTTIN]
    C -->|写| D{开启 TOSTOP}
    D -->|否| OK
    D -->|是| W[选择 SIGTTOU]
    R --> F{有前台组且调用者在后台}
    W --> F
    F -->|否| OK
    F -->|是| T{设备是自己的控制终端}
    T -->|否| OK
    T -->|是| I{忽略或阻塞对应信号}
    I -->|是| K{读操作}
    K -->|是| E[返回 EIO]
    K -->|否| OK
    I -->|否| O{孤儿进程组}
    O -->|是| E
    O -->|否| G[向调用者进程组发信号]
    G --> X[返回 Interrupted]
```

检查点均布置在实际传输数据之前，具体实现细节如下：
* **读入口**：`Tty::read_at()` 在获取行规程锁之前先调用 `check_job_control(SIGTTIN)`，确保读取被拒绝或中断时，不会从行规程的输入缓冲区中取走数据。
* **写入口**：`Tty::write_at()` 先通过 `load_termios()` 加载一份终端属性快照，再调用 [Termios::has_lflag()](../kernel/src/pseudofs/dev/tty/terminal/termios.rs) 检查 `TOSTOP` 标志。仅当 `TOSTOP` 开启时才调用 `check_job_control(SIGTTOU)`，检查通过后再将同一份属性快照与数据传入 `write_output_bytes()`。主端写入不受该检查约束，仍可用于模拟键盘输入。
* **控制终端比对**：参考同文件中 `TIOCNOTTY` 分支的做法，通过 `controlling_terminal()` 获取进程的控制终端绑定，尝试向下转型为 `BoundTty<R, W>`，并比较绑定内保存的 TTY 对象与当前设备是否一致。若进程无绑定、类型不匹配或不是同一设备，均直接放行。
* **信号处置与组投递**：确定当前访问受限后，`check_job_control(signo)` 查询当前进程动作表中该信号是否为 `SIG_IGN`，以及当前线程阻塞掩码中是否包含该信号。若未忽略且未阻塞，先检查调用者所在进程组是否为孤儿组；若不是孤儿组，则构造 `SignalInfo::new_kernel(signo)` 并调用 `send_signal_to_process_group_ref()` 向调用者进程组发送信号，随后返回 `VfsError::Interrupted`。
* **向量读写和状态轮询**：[syscall/fs/io.rs](../kernel/src/syscall/fs/io.rs) 中的 `sys_read`/`sys_readv`、`sys_write`/`sys_writev` 以及 `sys_preadv2`/`sys_pwritev2`（偏移量为 `-1` 时沿用当前文件偏移的分支）经过 VFS [文件层](../kernel/src/file/fs.rs) 后，最终均调用 `Tty::read_at()` 和 `Tty::write_at()`，因此一套检查即可覆盖所有读写入口。`Tty::poll()` 保留了原有结合前台状态与 `poll_read()` 计算可读性的逻辑，真正执行读写时再按当时的状态严格判断。

### 2.2 孤儿进程组判定

如果一个进程组中，没有任何成员的父进程与其位于同一会话但属于不同的进程组，则该组为孤儿进程组。这种组一旦因信号暂停，同会话内没有外部父进程能够将其调回前台并唤醒，因此不能使其停止，直接返回 `EIO`。

对照 Linux 的 [will_become_orphaned_pgrp()](https://github.com/torvalds/linux/blob/v6.12/kernel/exit.c#L327-L354)，我们在 [group.rs](../kernel/src/task/process/group.rs) 中实现了 `ProcessGroup::is_orphaned()`：
1. 调用 `self.processes()` 获取当前组成员引用的列表快照，释放组锁后再遍历。
2. 对每个成员，若其已无运行数据、找不到父进程，或者其父进程为根 PID 命名空间中的全局 `init` 进程（通过根命名空间 PID 判定），则该成员不构成有效的接管关系，直接跳过。
3. 使用 `.any()` 检查剩余成员：只要存在任意一个成员的父进程与其位于同一会话（`session` 相同）但处于不同进程组（`group` 不同），即表明不是孤儿组，提前返回 `false`；父进程位于同一进程组内也不满足接管条件（因会同时收到组停止信号）。遍历完所有成员仍未命中则返回 `true`。

### 2.3 多线程下的加锁顺序

测试中存在多个线程同时执行 `poll()`、`read()` 与 `setpgid()` 的场景。为避免死锁并延续仓库既有的锁序约定，访问检查中各锁的获取范围设计如下：
1. **前台组与当前组**：`JobControl::foreground()` 在自旋锁内将弱引用升级为 `Arc` 后立即释放自旋锁，随后再调用可能睡眠的 `Process::group()` 获取调用者所在进程组。
2. **控制终端与信号表**：`controlling_terminal()` 克隆 `BoundTty` 引用后返回；查询进程是否忽略信号时，信号动作表的锁仅在读取对应条目时短暂持有，随后立即释放，遍历成员或投递信号时不持有该锁。
3. **成员列表快照**：`ProcessGroup::processes()` 先根据成员数量预留 `Vec` 容量，再持锁拷贝成员 `Arc` 引用；若期间成员数增长超出容量，则释放锁后重新分配再尝试拷贝。因此 `is_orphaned()` 与 `send_signal_to_process_group_ref()` 均在无锁状态下遍历成员列表。
4. **配置快照复用**：`Tty::write_at()` 调用 `load_termios()` 取得属性引用后，`TOSTOP` 检查与后续输出处理共用该引用。

### 2.4 作业停止和恢复后的系统调用重启

当普通后台组读写触发信号时，设备层返回 `VfsError::Interrupted`。后续执行路径取决于用户是否安装了信号处理函数：
* 若安装了处理函数且未设置 `SA_RESTART`，任务返回用户态前执行处理函数，系统调用直接向用户返回 `EINTR`。
* 若为默认处置（`SIG_DFL`），内核进入 `do_job_stop()`（[signal.rs](../kernel/src/task/signal.rs)）。该函数先读取继续事件的计数，再尝试登记本次停止状态；若并发到达 `SIGCONT`，继续计数会递增从而使过时的停止请求失效。登记成功后向父进程报告 `CLD_STOPPED` 及实际信号编号，随后等待作业状态改变。当父进程交出前台并发送 `SIGCONT` 后，作业恢复执行，需要自动重新执行刚才被中断的读写调用。

对照 Linux v6.12 的 [RISC-V 信号返回路径](https://github.com/torvalds/linux/blob/v6.12/arch/riscv/kernel/signal.c#L420-L458)（为 `ERESTARTSYS` 恢复原参数与系统调用地址，或在不带 `SA_RESTART` 的处理函数下转为 `EINTR`），StarryOS 原有的系统调用分发器 [syscall/mod.rs](../kernel/src/syscall/mod.rs) 已为 `wait4` 和 `waitid` 实现了 `RestartableInterruption` 机制，但当时仅匹配了 `StarryError::Interrupted`。而 TTY 设备层返回的 `VfsError::Interrupted` 经 VFS 转换到达分发器时为 `StarryError::IoDomain(IoError::Interrupted)`。

为此，我们在 [syscall/mod.rs](../kernel/src/syscall/mod.rs) 和 [user.rs](../kernel/src/task/user.rs) 中补齐了读写中断的重启路径：
1. **错误与信号匹配**：在 `handle_syscall()` 中单独匹配 `StarryError::IoDomain(IoError::Interrupted)`，结合系统调用号判断方向，并检查当前线程及进程的待处理信号集合（合并视图位于 [signal/src/api/thread.rs](../signal/src/api/thread.rs)）：仅当读类调用（`read`/`readv`/`preadv2`）遇到待处理的 `SIGTTIN`，或写类调用（`write`/`writev`/`pwritev2`）遇到待处理的 `SIGTTOU` 时，才设置 `RestartableInterruption` 并将 `without_handler` 设为 `true`。
2. **上下文保存**：在 [user.rs](../kernel/src/task/user.rs) 的用户态返回循环中，内核核对当前陷阱来源为系统调用、返回值为 `-EINTR` 且策略允许重启后，保存首参数、系统调用号和继续执行的指令地址。在内核处理作业停止和 `SIGCONT` 唤醒期间，`without_handler` 标志确保重启信息保留至下一轮返回。
3. **指令与寄存器恢复**：若作业恢复期间未执行用户信号处理函数，`SyscallRestartInfo::restore_context()` 再次核对指令位置与 `-EINTR` 返回值，然后将程序计数器回退一条系统调用指令的长度，并恢复首参数（该寄存器与返回值共用）；在 x86_64 架构下还会同步恢复与返回值共用寄存器的系统调用号。回到用户态后，进程直接重入原系统调用并以前台身份完成读写。若存在用户处理函数，则由 `check_signals_with_outcome()` 沿用既有的 `SA_RESTART` 判定逻辑。

```mermaid
sequenceDiagram
    participant P as 父进程
    participant J as 后台作业
    participant K as 内核
    J->>K: read 或 write
    K->>J: 给作业所在组发 SIGTTIN / SIGTTOU
    K-->>P: waitpid(WUNTRACED) 报出作业停止
    P->>K: tcsetpgrp 交出控制终端
    P->>K: 发 SIGCONT 唤醒作业
    K->>J: 回退 PC 并恢复寄存器
    J->>K: 自动重试刚才的 read / write
    K-->>J: 返回实际读写的字节数
    J-->>P: 退出，父进程 waitpid 检查退出码
```

---

## 3. 测试方法与结果

### 3.1 测试设计

原有的 [test-tty-foreground-read](../../../test-suit/starryos/qemu/standard/system/devices/test-tty-foreground-read/src/main.c) 仅测试了前台读、开启 `O_NONBLOCK` 时的模糊后台拒读（同时接受 `EAGAIN` 和 `EIO`），以及多线程并发切组。实验保留了私有 `devpts` 挂载（`open_private_master()` 挂载 `newinstance,mode=0620,gid=5,ptmxmode=0666` 以避免与其他用例共用设备编号，并通过 `TIOCGPTN` 获取从端编号、`TIOCSPTLCK` 解锁从端）、前台读和并发切组部分，并新增了多组精确断言。

测试框架 [test_framework.h](../../../test-suit/starryos/common/include/test_framework.h) 使用进程局部的 `__pass` 和 `__fail` 计数器，`fork()` 派生子进程前记录 `failed_before`，子进程结束时通过 `_exit(__fail > failed_before)` 将该阶段是否出现失败传回父进程。为避免终端回显导致主端输入和输出混淆，测试开始时清除了 `ECHO` 标志，并约定：主端输入的测试数据均带 `\n`，从端写出的字符均为单个不带 `\n` 的字母。其中 `read_line()` 使用最多 5 秒超时的 `poll()` 等待输入后再比对长度和内容；`expect_output()` 在期待非空输出时使用最多 3 秒超时的 `poll()` 读取并校验精确长度和内容，随后再用 0 超时 `poll()` 确认无残留数据；期待为空（`""`）时则直接做 0 超时 `poll()` 确认没有提前输出。

各标记对应的检查点如下：

| 标记 | 发送方 | 测试阶段 | 期望结果 |
| --- | --- | --- | --- |
| `a\n` | 主端 | 初始前台读 | 从端读出 2 字节，确认基本输入正常 |
| `b\n` | 主端 | 后台反复读失败后切回前台 | 后台拒读不消耗数据，回前台后原样读出 `b\n` |
| `c\n` | 主端 | 并发切组多线程结束后 | 切回前台组，能读出完整的 `c\n` |
| `z\n`、`z` | 主端/从端 | `setsid()` 脱离原会话后 | 使用旧描述符仍能读出 `z\n` 并写出 `z` |
| `d`、`i`、`b`、`z` | 从端 | 关闭 `TOSTOP` 写、忽略/阻塞 `SIGTTOU` 写、脱离会话后写 | 主端严格按顺序收到 `dibz` 共 4 字节，无多余字符 |
| `x` | 从端 | 捕获 `SIGTTOU` 或孤儿组捕获信号时尝试写 | 调用报错，主端不收到 `x` |
| `o` | 从端 | 孤儿组将 `SIGTTOU` 改为 `SIG_IGN` 后再写 | 写入放行，主端仅收到 1 个 `o` |
| `r\n` | 主端 | 默认处置读作业停止，交出终端并 `SIGCONT` 恢复后 | 无用户态循环，一次 `SYS_read` 读回原 `r\n` |
| `w` | 从端 | 默认处置写作业停止，交出终端并 `SIGCONT` 恢复后 | 停止期间主端无数据，恢复后主端只收到 1 个 `w` |

关键机制的测试构造如下：
1. **信号处置与向量 I/O 单独测试**：进入并发多线程之前，先将成员进程固定在后台。先后测试忽略（`SIG_IGN`）、阻塞（`sigprocmask`，测完立即检查 `sigpending()` 确认无遗留信号）、捕获（安装不带 `SA_RESTART` 的处理函数，每次调用前清零记录变量，核对 `EINTR` 和信号编号）。其中向量读写测试包含 `readv`、`writev` 以及偏移量低位和高位均传 `-1L`、标志传 `0` 的 `preadv2`/`pwritev2`（对照 Linux [fs/read_write.c](https://github.com/torvalds/linux/blob/v6.12/fs/read_write.c#L1195-L1225) 的当前文件位置分支）。此外，对普通退出成员的 `waitpid()` 也加上了 `WUNTRACED`，防止成员意外停止时父进程陷入等待。
2. **组信号投递验证**：在两个信号均处于阻塞状态时，建立管道并 `fork` 一个子进程。子进程继承阻塞掩码和进程组，不访问终端设备，仅关闭管道写端并阻塞在读端。父进程先执行零超时 `poll()` 确认不触发信号，随后在终端上触发 `SIGTTIN` 和 `SIGTTOU` 并关闭写端；子进程读到文件尾后检查自身的 `sigpending()`，确认这两个信号同样送达了同组其他成员。
3. **停止恢复与孤儿组测试**：会话首进程（其父进程位于新建会话之外）`fork` 出子作业，子作业通过 `setpgid(0, 0)` 创建新的进程组，将信号设为 `SIG_DFL`，随后直接调用一次原始的 `SYS_read` 或 `SYS_write`（用户态不设重试循环）。父进程通过 `waitpid(..., WUNTRACED)` 等待，核对返回的 PID、检查 `WIFSTOPPED` 和 `WSTOPSIG`，并通过 `expect_output("")` 确认此时主端无输出。接着父进程调用 `tcsetpgrp()` 将前台交给仍处于停止状态的子作业。此时尚未发送 `SIGCONT`，会话首进程自身即处于后台孤儿进程组，随后立即调用 `orphan_io()`，测试捕获时返回 `EIO`、忽略 `SIGTTOU` 时放行写出 `o`。测完后发送 `SIGCONT` 唤醒子作业，父进程仍带 `WUNTRACED` 等待其结束（若再次停止则终止并报错），检验 `WIFEXITED` 退出状态及读写结果，最后通过 `tcsetpgrp()` 收回前台。
4. **并发切组**：保留 `READERS = 2` 与 `MOVERS = 2`（每线程 `MOVES_PER_MOVER = 2000` 轮切出再切回前台，共计 8000 次组设置）并发运行，校验 `move_errors == 0`、`reads > 0` 与 `unexpected_reads == 0`。由于 `read()` 执行时刻进程可能处于前台或后台，而输入队列为空，因此返回 `EAGAIN` 或 `EIO` 均属于正常结果，结束时验证进程回到前台且能读出 `c\n`。

### 3.2 测试结果

#### 1. 主用例修复前后对照

同一份增强后的测试运行在修改前后的 RISC-V StarryOS 和 WSL2 Linux 上，结果对照如下，修复后所有行为均与 Linux 一致：

| 检查项 | 修复前 StarryOS | 修复后 StarryOS / Linux |
| --- | --- | --- |
| 忽略 `SIGTTIN` 调用 `read` | `EAGAIN` (11) | `EIO` (5) |
| 阻塞 `SIGTTIN` 调用 `readv` | `EAGAIN` (11) | `EIO` (5) |
| 捕获 `SIGTTIN`（`readv` 和 `preadv2` 偏移 `-1`） | `EAGAIN`，`caught = 0` | `EINTR` (4)，`caught = 21` |
| 开启 `TOSTOP` 捕获 `SIGTTOU`（`writev` 和 `pwritev2` 偏移 `-1`） | 写出 1 字节，`caught = 0` | `EINTR` (4)，`caught = 22` |
| 同组子进程 `sigpending()` | 失败（未收到信号） | 两个信号位均置位 |
| 主端收到的输出序列 | 长度多出 1 字节（混入了失败的 `x`） | 恰好为 `dibz`，无剩余数据 |
| `setsid()` 脱离会话后读写旧从端 | 读返回 `EAGAIN` | 成功读出 `z\n` 并写出 `z` |
| 默认处置读作业停止并恢复 | 未暂停，直接报错退出 | 停在 `SIGTTIN`，恢复后读回 `r\n` |
| 默认处置写作业停止并恢复 | 未暂停，提前写出 `w` 后退出 | 停在 `SIGTTOU`（主端空），恢复后写出 `w` |
| 后台孤儿进程组测试 | 前序停止失败未执行到该阶段 | 捕获信号时均 `EIO`；忽略 `SIGTTOU` 写出 `o` |

#### 2. RISC-V QEMU 回归测试与改动分布

修改完成后在 RISC-V64 QEMU（4 核、512 MiB 内存配置）上逐一运行了与 TTY、进程组相关的五个系统测试，汇总均通过（`total=1 passed=1 failed=0`，外层退出码为 `0`）：

| 测试名称 | 主要测试内容 | 结果 |
| --- | --- | --- |
| `test-tty-foreground-read` | 后台读写、信号组播、停止恢复、孤儿组和并发切组 | 通过 |
| `bugfix-bug-tty-sigint` | 向主端写入 `0x03`/`0x1a`，验证行规程向前台组发送 `SIGINT`/`SIGTSTP`（可执行名为 `bug-tty-sigint`） | 通过 |
| `test-tty-termios-transaction` | 无效串口配置拒绝时保留原属性、旧接口保留自定义波特率、并发写入时属性更新与清空输入 | 通过 |
| `bugfix-tty-pgrp-namespace` | `tcgetpgrp()` 跟随前台切换，且在不可见前台组的嵌套 PID 命名空间内返回 `0`（说明内核必须以 `ProcessGroup` 引用而非数值 PID 保存状态） | 通过 |
| `bugfix-tty-open-controlling-terminal` | 会话首进程绑定控制终端、重复打开保留原前台组、跨会话隔离与非首进程不自动绑定 | 通过 |

本次改动涉及的文件及其分工如下：

| 文件 | 本次修改内容 |
| --- | --- |
| [tty/mod.rs](../kernel/src/pseudofs/dev/tty/mod.rs) | 实现 `check_job_control(signo)`，接入 `Tty::read_at()` 与受 `TOSTOP` 控制的 `Tty::write_at()` |
| [task/process/group.rs](../kernel/src/task/process/group.rs) | 实现 `ProcessGroup::is_orphaned()`，遍历成员及其父进程会话/组关系 |
| [syscall/mod.rs](../kernel/src/syscall/mod.rs) | 匹配读写系统调用的 `IoDomain(IoError::Interrupted)` 与待处理 `SIGTTIN`/`SIGTTOU`，开启无处理函数重启 |
| [task/signal.rs](../kernel/src/task/signal.rs) | 同步系统调用重启适用范围的注释，复用 `do_job_stop()` 与上下文恢复逻辑 |
| [task/user.rs](../kernel/src/task/user.rs) | 同步用户态返回循环的重启注释并整理导入格式 |
| [main.c](../../../test-suit/starryos/qemu/standard/system/devices/test-tty-foreground-read/src/main.c) | 扩展信号处置、向量 I/O、同组信号、停止恢复、孤儿组与主端字节校验 |

---

## 4. 遇到的问题和解决方法

### 4.1 内核与测试逻辑问题

1. **作业恢复后仍收到 `EINTR`，未重试原系统调用**
   * **现象**：设备层已经返回了 `VfsError::Interrupted`，默认读写的后台子作业也能够暂停，但发送 `SIGCONT` 唤醒后仍然直接收到 `EINTR` 并退出。
   * **原因**：排查 `handle_syscall()` 后发现，原有的重启分支仅匹配了 `wait4`/`waitid` 返回的 `StarryError::Interrupted`，而文件层将 `VfsError::Interrupted` 转换成了 `StarryError::IoDomain(IoError::Interrupted)`，导致未能匹配到该分支。
   * **解决**：在分发器中增加 `IoDomain(IoError::Interrupted)` 的匹配分支，并核对读写方向和待处理信号（读对应 `SIGTTIN`、写对应 `SIGTTOU`），确认吻合后才设置 `without_handler = true` 的重启标记。

2. **`setsid()` 之后使用旧描述符读终端被拒**
   * **现象**：成员进程调用 `setsid()` 创建新会话后，继续使用此前打开的从端写 `z` 可以成功，读 `z\n` 却报 `EAGAIN`。
   * **原因**：`setsid()` 清空了进程的控制终端绑定，但旧代码只将进程当前组与设备记录的前台组对比，新会话的组与旧前台组不同，因而被错误拦截。
   * **解决**：在 `check_job_control()` 中增加控制终端检查，将 `controlling_terminal()` 还原为 `BoundTty` 并比对是否为当前设备，不是自身控制终端则直接放行。

3. **旧测试断言掩盖了多个问题**
   * **现象**：早期基于旧版测试思路运行时，父进程 `waitpid()` 日志显示通过，但写作业实际上并未停止。
   * **原因**：`waitpid(..., WUNTRACED)` 无论等到子进程停止还是提前退出，都会返回子进程的 PID。旧测试未检查 `WIFSTOPPED`，写作业直接将字节写出并退出，父进程也获得了期望的 PID，随后主端又恰好读到了提前写出的字符，从而掩盖了未停止的问题。此外，原测试中 `read_refused()` 同时接受 `EAGAIN` 和 `EIO`，掩盖了后台读错误返回 `EAGAIN` 的缺陷。
   * **解决**：在固定后台状态下严格区分 `EAGAIN`、`EIO` 和 `EINTR`；父进程等待后先检查 `WIFSTOPPED` 和信号编号，并在恢复子进程前检查主端输出是否为空；同时关闭 `ECHO` 消除回显干扰。

4. **稳定构造孤儿进程组的方法**
   * **现象**：常规方式需要等待父进程退出、由 `init` 进程接管后才能形成孤儿组，测试中等待父进程退出容易引入时序不确定性。
   * **解决**：利用交接终端时的进程关系变化构造该状态。会话首进程的父进程本身位于新建会话之外，当它通过 `tcsetpgrp()` 将前台交给已经停止的子作业时，在发送 `SIGCONT` 之前，首进程自身即处于后台孤儿进程组。直接在此期间调用 `orphan_io()` 完成测试即可，无需等待任何进程退出。

### 4.2 编译和运行环境问题

1. **宿主机 Linux 对照测试挂载 `devpts` 报 `EINVAL`**
   * **原因**：测试代码挂载私有 `devpts` 时指定了 `gid=5`，但使用 `unshare --map-root-user` 仅将当前用户和组映射为 0，命名空间内并未映射 5 号组。
   * **解决**：改用 `unshare --user --map-user=0 --map-group=5 --mount --pid --fork --mount-proc`，并在其中为 `/tmp` 挂载临时 `tmpfs`，宿主对照即可正常运行。

2. **准备 RISC-V 根文件系统时 `libudev` 链接失败**
   * **原因**：`cargo xtask starry rootfs` 需要先编译宿主机工具 `tg-xtask`，其中的 `libudev-sys` 调用 `pkg-config` 找不到开发包。将 `libudev-dev` 解压到用户目录、修正 `libudev.pc` 内的路径配置并设置 `PKG_CONFIG_PATH` 后，`rust-lld` 又报错 `unable to find library -ludev`。检查后发现包中的 `libudev.so` 是一个相对软链接，指向同目录的 `libudev.so.1`，但开发包中只包含头文件和链接入口，运行库位于系统目录。
   * **解决**：在本地解压目录中补充一条 `libudev.so.1` 软链接，指向系统的 `/usr/lib/x86_64-linux-gnu/libudev.so.1`，编译通过。

3. **跨架构 `clippy` 缺少交叉编译器**
   * **原因**：运行 `cargo xtask clippy --package starry-kernel` 时，第一项 `aarch64` 即出现错误，报错提示 `gcc -print-sysroot` 找不到文件。查看 `lwprintf-rs 0.3.3` 的 `build.rs` 源码后发现，`get_sys_root()` 的报错文本固定写为 `gcc`，实际是根据 `CARGO_CFG_TARGET_ARCH` 拼接并调用 `<arch>-linux-musl-gcc`。
   * **解决**：参照仓库 `Dockerfile` 将 AArch64、LoongArch64 和 x86_64 的 musl 交叉编译器安装到本地用户目录，并用 `-dumpmachine` 和 `-print-sysroot` 验证路径无误后，重新执行 84 项检查全部通过。

4. **WSL 内存不足导致构建中断**
   * **原因**：宿主机总内存约 7 GiB，Rust 并行编译和链接容易耗尽内存导致 WSL 崩溃。
   * **解决**：设置 `CARGO_BUILD_JOBS=1`、关闭 release 的 LTO，并使用 `systemd-run --user --scope` 将内存上限限制为 `MemoryHigh=2500M`、`MemoryMax=3G`、`MemorySwapMax=0`，之后运行单个 RISC-V 用例和静态检查均保持稳定。
