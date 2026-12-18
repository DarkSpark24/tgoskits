# StarryOS 作业控制实验开发报告

在 shell 里运行 `cat &`，后台的 cat 一读终端就应该停下来。执行 `fg` 以后，刚才那次读取应该能继续。写入的规则稍有不同，平时后台程序可以打印进度，用户执行 `stty tostop` 后才需要暂停它。这个实验用一对伪终端重现这两个过程，观察父进程收到的停止通知和终端两端实际传输的字节。

## 1. 原有实现

实验从 TGOSKits 的 `dev` 分支提交 `81a9e855d8` 开始。先用已有用例跑通终端，再沿着文件读写路径查找缺少的判断。

### 1.1 会话和前台进程组

shell 可以通过 `setsid()` 建立会话，用 `TIOCSCTTY` 取得控制终端。它为每个作业安排进程组，通过 `tcsetpgrp()` 把终端交给其中一组。父进程和子进程可以持有同一个文件描述符，切换进程组后，两者访问这个终端的结果就可能不同。

```mermaid
flowchart LR
    S[会话 Session] --> G1[进程组 A]
    S --> G2[进程组 B]
    G1 --> Shell[shell]
    G2 --> P1[管道中的进程 1]
    G2 --> P2[管道中的进程 2]
    S --> T[控制终端]
    T -->|JobControl.foreground| G1
```

[进程组](../kernel/src/task/process/group.rs)保存会话和组成员。[终端的 JobControl](../kernel/src/pseudofs/dev/tty/terminal/job.rs)用弱引用记录会话和前台组。进程还单独保存控制终端绑定。程序即使继承了已打开的终端，调用 `setsid()` 后也可能已经脱离原来的控制关系。

### 1.2 原版测试

在 WSL 的 Linux 和 RISC-V StarryOS 上分别运行 [test-tty-foreground-read](../../../test-suit/starryos/qemu/standard/system/devices/test-tty-foreground-read/src/main.c)。原版两边都通过了。StarryOS 完成了 8000 次进程组切换和 4696 次读取。并发阶段的读取次数随调度变化，测试关注的是切组能完成，最后一行输入也能原样读出。

查看 `member_reads_terminal()` 后发现，测试忽略了两个停止信号，后台读取同时接受 `EAGAIN` 和 `EIO`。[Tty::read_at()](../kernel/src/pseudofs/dev/tty/mod.rs) 当时直接返回 `WouldBlock`，恰好能通过这个判断。写入路径则直接输出。历史提交 `e194381a61` 解决了前台判断的锁顺序问题，这次沿用它释放自旋锁后再查进程组的做法。

## 2. 设计选择

实验对照 Linux v6.12 的 [行规程](https://github.com/torvalds/linux/blob/v6.12/drivers/tty/n_tty.c#L2133)、[终端访问检查](https://github.com/torvalds/linux/blob/v6.12/drivers/tty/tty_jobctrl.c#L33-L63)和[孤儿进程组判断](https://github.com/torvalds/linux/blob/v6.12/kernel/exit.c#L327-L354)。下面按优先级列出访问自己的控制终端时能观察到的结果。

| 调用条件 | 读 | 写，关闭 TOSTOP | 写，开启 TOSTOP |
| --- | --- | --- | --- |
| 前台组 | 正常读 | 正常写 | 正常写 |
| 后台组，忽略或阻塞对应信号 | EIO | 正常写 | 正常写 |
| 其余后台孤儿组 | EIO | 正常写 | EIO |
| 其余后台组 | 向组发送 SIGTTIN | 正常写 | 向组发送 SIGTTOU |

信号处置属于进程，阻塞掩码属于调用线程。孤儿组要检查整组成员的父子关系。后台组里只要有一个有效成员的父进程在同一会话的另一个组里，就有机会由父进程把作业调回前台。判断时还要排除全局 init。

### 2.1 检查位置

在系统调用层逐个处理会重复判断文件类型，还容易漏掉向量读写。把检查放进 `poll()` 又会让单纯查询就触发停止。选择在 TTY 读写入口、取走输入或送出字节之前检查。主端和其他会话的终端直接通行。写入复用已有 `Termios::has_lflag()`，只在启用 `TOSTOP` 时查组。用进程组对象投递，避免在不同 PID 命名空间里重复解释数字编号。

### 2.2 停止和恢复

沿用 [信号模块](../kernel/src/task/signal.rs) 的组投递、停止通知和 `SIGCONT` 唤醒机制。终端检查先取得对象引用，释放锁后再查父子关系和发信号。父进程用 `waitpid(WUNTRACED)` 检查停止原因，切换前台，再恢复作业。需要检查原系统调用能否继续、拒绝的读取有没有消耗输入、暂停的写入有没有提前或重复输出。这些结果可以从用户态观察。

这个改动涉及停止与唤醒，尤其要防止持锁睡眠和重试引起的重复输出。实验保留现有文件接口、终端配置格式和默认值，回滚时可在同一基准上撤销相关代码及测试提交，无需迁移磁盘数据。

## 3. 复现问题时遇到的困难

原版用例在 Linux 和 StarryOS 上都通过了。为了查清两边在什么条件下开始出现差异，我保留了原来的伪终端和并发切组测试，分两次补充检查。提交 `9a83403a44` 先看调用者的返回值和信号，提交 `7607bf43aa` 再看同组进程、父进程和终端主端各自观察到了什么。这时内核还保持原样。

### 3.1 Linux 挂载伪终端失败

第一次在 WSL 上跑对照程序时，`open_private_master()` 在挂载私有 devpts 时就返回了 `EINVAL`。测试还没走到创建会话和切换进程组的地方，得先解决设备创建的问题。

我按函数里的执行顺序检查了挂载目录、挂载参数和打开 `ptmx` 的位置。引起注意的是挂载选项里的 `gid=5`。启动命令用了 `unshare --map-root-user`，当前用户和组在新命名空间里都映射到 0，挂载时指定的组号 5 没有对应的映射。即使进程在里面看到自己的用户号是 0，也用不了这个组号。

我保留了用例里的挂载参数，把启动选项换成 `--map-user=0 --map-group=5`，在独立的挂载命名空间里给 `/tmp` 挂上 tmpfs。再次运行时，程序成功打开主端、解锁从端，随后通过了前台读取检查。这样 Linux 和 StarryOS 就能使用同一份测试源码，完整命令见第 5.1 节。

### 3.2 原版测试漏掉了错误码差异

原版程序先向主端写入 `b\n`，后台读取失败，回到前台又能读出这行字。光看这个过程，两边表现一样。我回头检查断言，发现 `member_reads_terminal()` 一开始就忽略了 `SIGTTIN`，随后又用 `read_refused()` 同时接受 `EAGAIN` 和 `EIO`。只要读不到数据，这两种结果都能通过。

我把固定进程组和并发切组分开检查。在 `background_io()` 里，调用者已经进入自己的后台组，主端也写完了整行。先忽略 `SIGTTIN` 做一次 `read()`，再安装处理函数并阻塞信号，做一次 `readv()`。两次都要求返回 `EIO`。Linux 通过了，旧版 StarryOS 在两处都报出 `expected errno=5 got ret=-1 errno=11`。切回前台后，两边又都读到了完整的 `b\n`。输入一直在队列里，差异就出在后台读取被拒绝时返回了什么。

并发阶段仍沿用 `read_refused()`。这时没人输入，另外两个线程还在反复切组。即使刚才的 `poll()` 在后台执行，轮到 `read()` 时进程也可能已经回到前台。前台空读可以返回 `EAGAIN`，后台拒读应返回 `EIO`。把两段测试分开后，固定场景能稳定复现错误，并发场景也能继续检查切组期间有没有异常读入或卡住。

### 3.3 只看调用者无法确认组信号

第一次补完测试后，`record_signal()` 可以记录调用者收到的信号。这里还漏了一种情况。假如内核只给发起读写的进程发信号，它照样能记录到正确的编号，管道里的其他进程却会继续运行。

我在 `background_io()` 里加了一个同组子进程。派生之前先阻塞两个信号，用 `sigpending()` 确认刚才被阻塞的读写没有留下待处理信号。随后让子进程继承掩码，只有发起读写的进程解除阻塞。这样，调用者可以用处理函数记录信号，另一个成员可以直接检查自己的待处理信号集合。

还得保证子进程检查时，两次操作都已经完成。我让它关闭自己的管道写端，等待管道读到文件尾。调用者做完读写才关闭最后一个写端。这样无论哪个进程先得到调度，子进程都在读写完成后检查。旧内核的 `both signals reached the other group member` 断言失败。改用 `send_signal_to_process_group_ref()` 后，同组子进程同时查到了 `SIGTTIN` 和 `SIGTTOU`，调用者在单独执行 `poll()` 时也没有收到信号。

### 3.4 从汇总失败追到第一条断言

旧内核最后只打印了 `DONE: 2 pass, 1 fail`，往前翻却有十几行 `FAIL`。最外层失败的是 `the session's checks all passed`。单看这条信息，很容易把排查方向放到会话创建上。

我沿着 `main()`、`session_with_terminal()` 和 `member_reads_terminal()` 的调用关系往回查。每次 `fork()` 后，子进程都有自己的失败计数。子进程用 `_exit(__fail > failed_before)` 把这一阶段有没有出错告诉父进程。父进程检查到退出状态异常，又记一次失败。因此同一次后台读错了，后面还会出现成员检查失败、会话检查失败两条记录。

实际排查时，我先按输出顺序找带有期望值和实际值的断言，再核对后面的父进程状态和主端数据。这样能把第一个读错误、后面多出的输出和两次没有停下来的作业分别查清。修复后，子进程的各项断言通过，最外层变成 `DONE: 3 pass, 0 fail`，运行器也从 1 项失败变成 1 项通过。

## 4. 内核问题的定位和修复

我从 [sys_read 和 sys_readv](../kernel/src/syscall/fs/io.rs) 跟到[文件层](../kernel/src/file/fs.rs)，再找到 VFS 最终调用的 [TTY 设备](../kernel/src/pseudofs/dev/tty/mod.rs)。普通读和向量读都会经过 `read_at()`，写操作也有共同的 `write_at()`。设备层能决定是否允许这次访问，作业恢复后如何继续执行则要沿着系统调用的返回路径去查。

### 4.1 后台有输入却一直报暂时不可读

第 3.2 节的两次读取都忽略或阻塞了信号。为了看清信号能送达时会发生什么，我解除阻塞，保留不带 `SA_RESTART` 的处理函数，再执行 `readv()`。旧内核依旧返回 11，记录信号的变量 `caught` 也一直是 0。Linux 在同一步返回 4，即 `EINTR`，处理函数记下了 21，即 `SIGTTIN`。改变信号处置后，旧内核走的还是同一条路径。

我先查了非阻塞读取。[poll_io_with_wake()](../kernel/src/task/future.rs) 收到 `WouldBlock` 后会登记等待，再试一次。第二次仍然得到这个错误时，非阻塞调用就把它返回给用户。再往下看旧版 `Tty::read_at()`，只要调用者在后台，它就在读取行规程的缓冲区之前返回 `WouldBlock`。这就解释了为什么队列里明明有一行字，用户看到的结果却和空读相同，也解释了为什么更换信号处理函数没有效果。

提交 `4da97b2057` 在从端读取前调用 `check_job_control(SIGTTIN)`。检查通过后才获取行规程的锁。对于自己的控制终端，后台调用者阻塞或忽略了信号时返回 `VfsError::Io`。信号可以送达且进程组有父进程能接管作业时，内核向该组投递 `SIGTTIN`，返回 `VfsError::Interrupted`，让信号处理路径接手。

重新跑同一组检查，忽略和阻塞时都得到了 5，捕获时得到了 4 和信号编号 21。最后切回前台，一次读出了原来的 `b\n`。这一步确认了这几次后台读取都没有消耗输入。

### 4.2 脱离会话后仍然读不到旧终端

并发切组结束时，成员进程在前台读到了 `c\n`。接着 `setsid()` 成功，测试沿用刚才的文件描述符，从主端输入 `z\n`。旧内核此时却报出 `expected=2 got=-1`，错误码又是 11。同一个描述符在前一步刚读成功，后面的写操作也返回了 1，值得查的是创建新会话改变了什么。

旧版 `current_in_foreground()` 比较当前组和终端记录的前台组。执行 `setsid()` 后，进程到了新会话，旧终端的前台组仍留在原会话里。两个组自然不同。这里还缺一个条件，设备必须是调用者当前的控制终端，作业控制规则才适用。

我参考同一文件里 `TIOCNOTTY` 的处理方式，从 `controlling_terminal()` 取得绑定，再用 `BoundTty` 比较绑定的设备和正在读写的对象。调用者没有绑定，或者绑定指向另一台设备时，都直接沿用普通读写路径。复测时保留原来的描述符，读返回 2，内容确实是 `z\n`。写出的 `z` 也出现在了主端。

### 4.3 开启写限制后主端多出一个字节

旧内核里，`writev()` 返回了 1，处理函数记录的信号编号却是 0。主端的 `expect_output("dibz")` 同时报出 `expected=4 got=5`。我先检查终端配置，再从这五个字节的来源查起。

配置阶段关掉了回显，避免从主端键入的行又被当作程序输出读回来。关闭 `TOSTOP` 时，后台写出的 `d` 正常到达。回到前台开启标志后，`tcsetattr()` 成功，紧跟着的 `tcgetattr()` 也读到了 `TOSTOP`。这两项结果把排查范围缩到了终端使用配置的地方。

我给不同条件下的输出分别选了一个字符。除了 `d`，忽略信号时的 `i`、阻塞时的 `b` 和脱离会话后的 `z` 都应该到达。提交 `7607bf43aa` 的测试里，剩下那次写入正是用 `writev()` 发出的 `x`。它返回了 1，刚好解释了主端多出的一个字节。再查旧版 `write_at()`，它读出终端配置后直接调用 `write_output_bytes()` 处理输出格式，途中没有检查 `TOSTOP`。

提交 `72742250aa` 复用 `Termios::has_lflag()`，在从端送出字节之前检查 `TOSTOP`。开启时调用 `check_job_control(SIGTTOU)`。这里对忽略和阻塞信号的处理要和读操作分开，否则原本允许的 `i` 和 `b` 也会丢失。修复后 `writev()` 返回 `EINTR`，处理函数记下 22。主端读到的 4 字节逐个匹配 `dibz`，紧接着的 `poll()` 也确认没有剩余输出。

### 4.4 怎样稳定复现孤儿进程组

旧内核日志里找不到 `orphan_io()` 的结果。我检查了它的调用条件，发现 `stop_and_resume()` 在子进程没有停止时就提前返回了。要测试孤儿组，得先让普通后台作业停下来，再把终端交出去。这里可以直接利用交接前后父子进程的关系。

`session_with_terminal()` 建立会话后，父进程和子作业分属两个组。子作业的父进程在同一会话的另一个组里，所以子作业所在的组可以正常收到停止信号。反过来看，会话首进程自己的父进程留在会话外。等前面的成员退出，首进程所在的组就只剩它自己。执行 `tcsetpgrp(tty, job)` 后，这个孤儿组刚好转到后台。整个过程只需要等一次确定的停止通知，省去了猜测父进程何时退出、子进程何时被接管的麻烦。

这个例子也说明，进程有父进程，所在的组仍可能是孤儿组。我在 [ProcessGroup::is_orphaned()](../kernel/src/task/process/group.rs) 中复用 `processes()` 取得成员快照，释放成员锁后再检查父子关系。跳过已失去运行数据的成员、找不到父进程的成员以及父进程为全局 init 的成员。只要有一个有效成员的父进程与它同会话、不同组，整个组就不属于孤儿组。

复测中，父进程在后台读一个字节、尝试写 `x`，两次都得到 `EIO`，处理函数记录仍为 0。接着只把 `SIGTTOU` 改成忽略，再写 `o`，主端恰好收到一个 `o`。两次写入之间进程组和终端配置都没变，这就验证了判断顺序。先处理忽略或阻塞，再判断孤儿组，否则第二次写入也会被拒绝。

### 4.5 父进程等到了子进程却没等到停止

旧日志里的三条记录看起来互相矛盾。写作业的 `resume the original write` 显示成功，父进程的 `wait for a job stop` 也通过了，下一条 `job stopped for the expected signal` 却失败了。读作业同样没通过停止检查。

我把两次 `waitpid()` 的返回值和 `status` 分开看。旧日志里父进程先后等到了编号 10 和 11 的子进程。`WUNTRACED` 让父进程也能等到停止事件，子进程退出时同样会返回它的进程号。旧内核里的读作业拿到 `EAGAIN` 后退出，写作业直接写完了一个字节就退出了。写入长度碰巧符合预期，实际发生的时间却早于父进程交出终端。

我沿着 [do_job_stop()](../kernel/src/task/signal.rs) 查到，已有代码会记录停止原因、通知父进程并等待继续事件。设备层补齐组信号后就能复用这条路径。测试先用 `WIFSTOPPED` 确认状态，再用 `WSTOPSIG` 核对原因。此时还要调用 `expect_output("")` 确认主端没有提前收到字符。修复后读、写作业分别因 `SIGTTIN` 和 `SIGTTOU` 停止，两次交接前主端都没有多余输出。

### 4.6 恢复后怎样继续原来的读写

停止通知只能说明作业已经暂停。接下来要查的是，父进程发出 `SIGCONT` 后，子进程会从哪条指令继续。第 3 节里安装了信号处理函数的用例要求看到 `EINTR`，这里使用默认处置的作业却要在恢复后完成原来的调用。两种场景从设备层返回的都是 `VfsError::Interrupted`。

我对照 Linux v6.12 的 [RISC-V 信号返回路径](https://github.com/torvalds/linux/blob/v6.12/arch/riscv/kernel/signal.c#L420-L458)，再沿着 StarryOS 的 [handle_syscall()](../kernel/src/syscall/mod.rs) 和[用户态返回循环](../kernel/src/task/user.rs) 追踪重启信息。原来 `wait4` 和 `waitid` 已经用 `RestartableInterruption` 保留了内核处理信号后的重启机会。这里有个容易漏掉的细节，等待子进程返回的是 `StarryError::Interrupted`，终端错误经过文件层到达分发器时已经变成了 `StarryError::IoDomain(IoError::Interrupted)`。仅把读写的系统调用号加到原先的等待分支里，错误类型就匹配不上。

提交 `fa45c37a44` 单独匹配这类 I/O 中断，再核对调用方向和待处理信号。读操作对应 `SIGTTIN`，写操作对应 `SIGTTOU`。匹配后，返回循环在内核处理停止事件时保留重启信息。恢复执行且没有用户处理函数接手时，`SyscallRestartInfo::restore_context()` 检查返回位置和错误码，恢复第一个参数并把指令指针退回系统调用指令。已经返回成功字节数的调用不会进入这个分支。

为了看出重试究竟发生在哪里，`stop_and_resume()` 里的子进程只发起一次原始系统调用，用户程序里没有重试循环。父进程先确认作业已经停止，再交出终端并发送继续信号。

```mermaid
sequenceDiagram
    participant P as 父进程
    participant J as 后台作业
    participant K as 内核
    J->>K: read 或 write
    K->>J: 向作业所在组投递停止信号
    K-->>P: waitpid 报告停止原因
    P->>K: tcsetpgrp 交出终端
    P->>K: SIGCONT
    J->>K: 重试原来的系统调用
    K-->>J: 返回实际读写长度
    J-->>P: 退出，父进程用 waitpid 检查退出状态
```

如果先发 `SIGCONT`，子进程可能赶在前台切换之前重试，再次陷入停止。因此，`stop_and_resume()` 在恢复后的第二次 `waitpid()` 中也使用了 `WUNTRACED`。这样一旦作业再次停止，父进程就能报出失败并回收子进程。复测中，读作业一次读回了 `r\n`，写作业只输出了一个 `w`，两次等待都确认了子进程正常退出。第 4.1 节和第 4.3 节安装处理函数的用例仍然得到 `EINTR`。

## 5. 复现实验

用同一份 C 程序做两次对照。Linux 宿主机提供实际运行结果，Linux v6.12 源码用来解释检查顺序。StarryOS 使用仓库固定的 Rust 工具链和 RISC-V QEMU 配置，客户机分配 512 MiB 内存、4 个虚拟 CPU。

### 5.1 宿主机

在仓库根目录编译，保留原有的多线程切组测试。这里使用的宿主内核为 WSL2 的 Linux 6.6.87.2，运行时需要允许创建用户、挂载和 PID 命名空间。

```bash
mkdir -p target/oslab
gcc -Wall -Wextra -Werror -pthread -Itest-suit/starryos/common/include \
  test-suit/starryos/qemu/standard/system/devices/test-tty-foreground-read/src/main.c \
  -o target/oslab/linux-job
timeout 30 unshare --user --map-user=0 --map-group=5 --mount --pid --fork --mount-proc \
  sh -ec 'mount -t tmpfs tmpfs /tmp; exec target/oslab/linux-job'
```

程序最外层的统计只计算主进程的检查。子进程通过退出状态逐层报告成败，查看每一项的输出可以分清是组信号、停止原因还是最终字节内容出了问题。

### 5.2 StarryOS

在提交 `7607bf43aa` 上运行可以复现旧内核的失败。切换到课程分支最新提交后，执行相同命令。这里使用 `systemd-run` 控制整个编译和运行进程树的内存。WSL 里可用内存超过 4 GiB 时再启动，每次只跑一个用例。

```bash
export CARGO_BUILD_JOBS=1 CARGO_PROFILE_RELEASE_LTO=off
export TGOS_IMAGE_DOWNLOAD_DIR="$PWD/target/axbuild/images"
systemd-run --user --scope --expand-environment=no \
  -p MemoryHigh=2500M -p MemoryMax=3G -p MemorySwapMax=0 \
  cargo xtask starry test qemu --arch riscv64 -c qemu/system/test-tty-foreground-read
```

运行器会编译 StarryOS 和选中的测试程序。先确认日志中出现了 `test-tty-foreground-read`，再检查 `STARRY_SYSTEM_TEST_SUMMARY` 和最外层的退出状态。镜像缓存保留在仓库的 `target` 目录中。

## 6. 验证记录

将同一个测试程序分别放到旧内核和修改后的内核上运行。两次执行都使用 `qemu/system/test-tty-foreground-read`。这里只看每一项可重复观察的结果，读取次数用来确认线程确实参与了并发切组。

### 6.1 修复前后

测试提交 `7607bf43aa` 的旧内核执行了 4779 次读取、8000 次切组，运行器报告 1 项失败。内核提交 `fa45c37a44` 使用相同的测试源码，执行了 5121 次读取、8000 次切组，运行器报告 1 项通过、0 项失败。

| 观察点 | 旧内核 | 修改后的内核和 Linux |
| --- | --- | --- |
| 忽略或阻塞 SIGTTIN | EAGAIN | EIO，原输入仍然可读 |
| 捕获 SIGTTIN 或 SIGTTOU | 信号编号保持为 0 | 分别为 21 和 22，调用返回 EINTR |
| 同组进程的待处理信号 | 缺少两个信号 | 两个信号都在 |
| 主端收到的输出 | 5 字节，多了 x | 4 字节，依次是 d、i、b、z |
| 脱离原会话后读从端 | EAGAIN | 得到原来的 2 字节 |
| 默认处置 | 父进程观察不到两次停止 | 两次停止原因都正确，恢复后读 2 字节、写 1 字节 |
| 终端交给子进程后的孤儿组 | 子进程未停止，无法进入这个阶段 | 读写均为 EIO，忽略 SIGTTOU 时允许写入 |

d 代表关闭 `TOSTOP` 时的后台输出，i 和 b 分别代表忽略和阻塞信号时的输出，z 代表脱离会话后的输出。检查完整内容能发现错误放行和重复写入。

### 6.2 向量读写

回看系统调用分发时，发现 [preadv2 和 pwritev2](https://github.com/torvalds/linux/blob/v6.12/fs/read_write.c#L1195-L1225) 在偏移量为 -1 时也会使用当前文件位置。把这两个入口加进原来的信号捕获阶段，继续使用相同的终端和进程组。Linux 上两个调用都返回了 `EINTR`，信号编号分别为 21 和 22。

补充两项向量调用以后，提交 `a8b71b4d20` 在 RISC-V 上再次通过。日志里的 `preadv2` 和 `pwritev2` 返回值、信号编号都与 Linux 一致，切组阶段完成了 5126 次读取和 8000 次切换。

### 6.3 相关回归

将第 5.2 节命令中的用例名换成表中的名称即可分别运行。定向入口一次选择一个子用例，因此这轮共启动了 5 次 QEMU。每次都确认了运行器选中目标程序，汇总为 1 项通过、0 项失败，外层命令退出状态为 0。

| 用例 | 观察内容 | RISC-V QEMU |
| --- | --- | --- |
| `test-tty-foreground-read` | 后台访问、组信号、恢复、孤儿组和并发切组 | 通过 |
| `bugfix-bug-tty-sigint` | Ctrl+C 和 Ctrl+Z 仍向前台组发送 SIGINT 和 SIGTSTP | 通过 |
| `test-tty-termios-transaction` | 终端属性更新 | 通过 |
| `bugfix-tty-pgrp-namespace` | 在调用方 PID 命名空间里解析前台组 | 通过 |
| `bugfix-tty-open-controlling-terminal` | 打开终端时取得控制关系 | 通过 |

这组实验区分了两种信号来源。键盘控制字符发给终端的前台组，违规访问发给调用者自己的后台组。两种情况共用进程组投递机制，目标组的选择不同。

### 6.4 准备根文件系统时找不到开发包

第一次准备 RISC-V 根文件系统，构建停在 `libudev-sys` 的 `build.rs`。日志里同时出现了 `basename: missing operand` 和 `No package 'libudev' found`。我先找到了真正返回失败的命令 `pkg-config --libs --cflags libudev`。它需要从 `libudev.pc` 读出头文件和库的位置，当时日志显示 `PKG_CONFIG_PATH` 没有设置。

这一步编译的是要在 WSL 里运行的 `tg-xtask`，所以我检查的是宿主机的 x86_64 开发包。把 `libudev-dev` 解到用户目录后，我把 `libudev.pc` 中的路径改到本地安装目录，在本机的 Cargo 配置里指定 `/usr/bin/pkg-config`，并将 `PKG_CONFIG_PATH` 指向存放这个文件的目录。再查一次，输出里有了 `-I`、`-L` 和 `-ludev`。第二次构建通过了 `libudev-sys`，一直走到了链接 `tg-xtask` 的阶段。

### 6.5 开发包已找到，链接仍然失败

第二次报错变成了 `rust-lld: error: unable to find library -ludev`。上一轮已经能查到路径，这次我顺着 `-L` 指向的目录去找具体文件。开发包里的 `libudev.so` 是一条相对符号链接，指向同目录的 `libudev.so.1`。本机的运行库放在系统目录里，单独解压出来的开发包目录里缺少这个目标。

我在本地库目录里补上 `libudev.so.1`，让它指向宿主机已有的 `/usr/lib/x86_64-linux-gnu/libudev.so.1`。这样链接器从 `libudev.so` 就能一路找到实际文件。第三次构建成功生成了宿主工具，日志最后出现 `rootfs ready`，生成的 `rootfs-riscv64-alpine.img` 随后用于 QEMU 测试。两次报错都提到了同一个库，第一次要检查包描述文件，第二次则要沿着链接器拿到的路径检查文件本身。

### 6.6 WSL 中断后的内存控制

开发期间 WSL 曾经崩溃。重启后我先把编译阶段和运行阶段分开看。QEMU 配置里的 512 MiB 只分给客户机，宿主机还要运行 Cargo、编译器和链接器。现有日志还不足以确定崩溃原因，我先从能直接测量的构建进程内存入手。

这台 WSL 总内存约 7.4 GiB。我把日常调试范围缩到一个 RISC-V StarryOS 用例，保留构建缓存，设置 `CARGO_BUILD_JOBS=1` 并关闭 release 的链接时优化。接着用第 5.2 节的 `systemd-run` 命令把编译和运行放进同一个控制组，内存达到 2500 MiB 时开始回收，硬上限设为 3 GiB，组内禁用交换空间。这样即使某个编译步骤单独占用较多内存，它也受同一上限约束。

我把原版用例的内存采样和运行日志按时间对齐。这轮控制组记录的峰值约为 2.45 GiB，测试完成了 4696 次读取和 8000 次切组。后续五个用例逐个运行，等最后一个退出后再跑完整的静态检查。

### 6.7 RISC-V 测试通过后跨架构检查失败

第一次执行 `cargo xtask clippy --package starry-kernel`，运行了 3 分 34 秒就停了。日志末尾写着 `gcc -print-sysroot` 执行失败，系统错误为 `NotFound`。同一台机器刚跑过 RISC-V 测试，宿主机的 GCC 也能编译 Linux 对照程序。我回到失败摘要看目标，第一项其实是 `aarch64-unknown-none-softfloat`，还有 83 项没有执行。

我打开 `lwprintf-rs` 的 `build.rs`，从报错的第 73 行往回找。`get_sys_root()` 的报错文本把命令固定写成了 `gcc`，实际执行的是传给 `Command::new()` 的参数。上层 `build_lib()` 读取 `CARGO_CFG_TARGET_ARCH`，为裸机目标拼出 `<架构>-linux-musl-gcc`。这次缺的是 `aarch64-linux-musl-gcc`，原先装好的 RISC-V 编译器只能覆盖其中一种目标。

我按照仓库的[容器配置](../../../container/Dockerfile)补齐了 AArch64、LoongArch64 和 x86_64 的 musl 交叉编译器，放在本地用户目录。逐个运行 `-dumpmachine`，确认四个编译器返回的架构与文件名前缀一致，再用原命令重新检查。最终四种架构共 84 项全部通过，失败和跳过均为 0，耗时 32 分 50 秒。格式检查也已完成，先运行 `cargo fmt -p starry-kernel`，再用仓库指定的夜间工具链逐个检查修改过的 Rust 文件。

## 7. 实验结论

终端现在能按作业所在的进程组决定是否允许读写。实验中最能说明效果的是恢复动作。父进程在作业停止时检查主端，确认没有多余输出，再把终端交给子进程并恢复它。子进程随后读回原来的整行输入，写操作也只输出了一次。这样就把信号编号、作业状态和终端内容三个结果连在了一起。

运行验证覆盖 WSL Linux 和 RISC-V QEMU 上的伪终端。其他三种架构完成了静态检查。进程组投递已通过两个进程验证，单个多线程进程内所有线程同步停止仍受现有 `do_job_stop()` 的限制。并发切组测试覆盖读取和查询，跨多个缓冲区的大写入在中途切换前台组的行为还需单独验证。
