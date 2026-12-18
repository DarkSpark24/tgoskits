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

## 4. 内核实现

程序从 [sys_read 和 sys_readv](../kernel/src/syscall/fs/io.rs) 进入[文件层](../kernel/src/file/fs.rs)，再由 VFS 调用终端设备。写入也经过同一个设备。利用这个共同入口，普通缓冲区和向量缓冲区可以共享访问规则。

### 4.1 后台读

原先 `WouldBlock` 会让文件层把后台拒读当作暂时没有输入。非阻塞读因此返回 `EAGAIN`，阻塞读还可能继续等输入。现在 `read_at()` 先调用 `check_job_control(SIGTTIN)`。进程在前台时直接进原来的行规程，后台时再比较 `BoundTty` 保存的设备和当前设备。这一步借用了 `TIOCNOTTY` 判断控制关系的方法，解决了调用 `setsid()` 后仍然被旧终端限制的问题。

`ProcessGroup::is_orphaned()` 复用 `processes()` 的成员快照。拿到快照后组成员锁已经释放，再检查成员是否存活、父进程在哪个组、两个组是否共享同一会话。全局 init 通过根命名空间的进程号判断。只有后台访问、信号也能送达时，才需要遍历进程组。

若线程阻塞了 `SIGTTIN`、进程忽略了它，或进程组已成为孤儿组，读取在进入行规程前就返回 `EIO`。正常后台组通过 `send_signal_to_process_group_ref()` 收到信号。前台判断和投递沿用同一个组引用，避免在两步之间重新查询调用方的组。

### 4.2 后台写

`TCSETS` 已经能保存本地标志，`TCGETS` 也能读回。旧内核的测试里，标志已设置，`writev()` 依然写出了字符。顺着 `write_at()` 往下看，原来取得终端配置后只用它处理输出格式。

现在 `write_at()` 从同一份配置里检查 `TOSTOP`，开启时在 `write_output_bytes()` 前调用 `check_job_control(SIGTTOU)`。主端写入仍然模拟键盘输入。最容易写错的是忽略信号时的分支，读要返回 `EIO`，写却要放行。测试里让后台孤儿组先正常尝试写入，再忽略 `SIGTTOU` 写字符 o，主端应当只收到 o。

### 4.3 作业调回前台

发出信号后，设备层要把当前读写交还给信号处理路径。如果直接让用户程序看到 `EINTR`，默认停止的作业恢复后就得自己再调用一次。对照 Linux v6.12 的 [RISC-V 信号返回路径](https://github.com/torvalds/linux/blob/v6.12/arch/riscv/kernel/signal.c#L420-L458)，默认停止后应重试，有用户处理函数时则要看 `SA_RESTART`。

排查时从 [handle_syscall()](../kernel/src/syscall/mod.rs) 往回找，发现等待子进程时已经用到了 `RestartableInterruption`。但终端读写经过文件层时，`VfsError::Interrupted` 会转换成 `IoError::Interrupted`。因此要在读写返回这个错误时核对对应的待处理信号。已成功传输字节的返回值保留原样。现有的 [用户态返回循环](../kernel/src/task/user.rs) 会在停止期间保留重启信息，用户处理函数仍按自己的设定决定是否重启。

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
```

父进程要先交出终端再恢复作业。顺序颠倒时，子进程可能在后台重新发起同一次读写，接着再次停止。测试用 `WUNTRACED` 等待恢复后的结果，能区分再次停止和正常退出。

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

### 6.4 构建环境

WSL 中最初只配置了 RISC-V 工具链。运行 `cargo xtask clippy --package starry-kernel` 时，第一项 AArch64 检查在 `lwprintf-rs` 的构建脚本里报错，提示无法运行 `gcc -print-sysroot`。查看该脚本的 `build_lib()` 后发现，它实际执行的命令带有目标架构前缀。根据仓库的 [容器配置](../../../container/Dockerfile) 补齐 AArch64、x86_64 和 LoongArch64 的 musl 交叉编译器，分别用 `-dumpmachine` 确认目标后重新运行。工具链安装在本地用户目录，保留仓库原来的依赖版本。

最终 `cargo xtask clippy --package starry-kernel` 检查了 AArch64、LoongArch64、RISC-V 和 x86_64 的 84 种组合，耗时 32 分 50 秒，84 项通过，失败和跳过均为 0。使用 `cargo fmt -p starry-kernel` 后，又用仓库指定的 Rust 2024 夜间工具链逐个检查了修改过的 Rust 文件。

## 7. 实验结论

终端现在能按作业所在的进程组决定是否允许读写。实验中最能说明效果的是恢复动作。父进程在作业停止时检查主端，确认没有多余输出，再把终端交给子进程并恢复它。子进程随后读回原来的整行输入，写操作也只输出了一次。这样就把信号编号、作业状态和终端内容三个结果连在了一起。

运行验证覆盖 WSL Linux 和 RISC-V QEMU 上的伪终端。其他三种架构完成了静态检查。进程组投递已通过两个进程验证，单个多线程进程内所有线程同步停止仍受现有 `do_job_stop()` 的限制。并发切组测试覆盖读取和查询，跨多个缓冲区的大写入在中途切换前台组的行为还需单独验证。
