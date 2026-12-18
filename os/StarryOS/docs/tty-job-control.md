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

## 3. 先用测试复现差异

沿用原用例的私有 devpts、会话和并发切组场景。每次测试仍然只启动一次 QEMU，新增检查共用原来的终端和测试程序。

### 3.1 Linux 对照环境

最初使用 `unshare --map-root-user` 创建隔离环境，挂载 devpts 时返回了 `EINVAL`。顺着 `open_private_master()` 查看参数，发现它指定了 `gid=5`，而只映射 root 时这个组号在新命名空间中不可用。改成 `--map-user=0 --map-group=5` 后就可以按原参数挂载。单独挂载临时目录还能避免给宿主机留下测试设备。

### 3.2 信号处置

`background_io()` 在进程组固定、输入队列里已有一行数据时直接调用系统调用。忽略和阻塞时分别检查读写结果，阻塞期间用 `sigpending()` 排查多发的信号。随后装入不带 `SA_RESTART` 的处理函数，检查向量读写是否返回 `EINTR`，再核对信号编号。并发阶段仍接受前台空读的 `EAGAIN` 和后台拒读的 `EIO`。Linux 上这几项检查都通过了。
