/*
 * test-tty-foreground-read
 *
 * A terminal lets only its foreground process group read it, and the check
 * uses the reader's group at the time of the read. A member of the session
 * reads its controlling terminal while in the foreground group, is refused
 * while in a group of its own, and reads the same pending line once back.
 * Check signal delivery, TOSTOP and resuming a stopped job as well.
 * It then keeps reading and polling the terminal from two threads while two
 * other threads move the process between the two groups; the terminal must
 * keep answering and still deliver a line typed afterwards.
 */
#define _GNU_SOURCE
#include "test_framework.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define PTS_DIR "/tmp/tty-fg-read-pts"
#define READERS 2
#define MOVERS 2
#define MOVES_PER_MOVER 2000

static char slave_name[64];
static int master = -1;
static pid_t foreground_pgid;

static atomic_int movers_left;
static atomic_ulong reads, unexpected_reads, move_errors;

/*
 * The shared /dev/pts table holds sixteen indices for the whole suite, so this
 * case allocates from an instance of its own.
 */
static int open_private_master(const char *mountpoint, char *slave, size_t len)
{
    if (mkdir(mountpoint, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    if (mount("none", mountpoint, "devpts", 0, "newinstance,mode=0620,gid=5,ptmxmode=0666") != 0) {
        return -1;
    }

    char ptmx[96];
    snprintf(ptmx, sizeof(ptmx), "%s/ptmx", mountpoint);
    int fd = open(ptmx, O_RDWR | O_NOCTTY);
    if (fd < 0) {
        return -1;
    }
    unsigned int number = 0;
    int unlock = 0;
    if (ioctl(fd, TIOCGPTN, &number) != 0 || ioctl(fd, TIOCSPTLCK, &unlock) != 0) {
        close(fd);
        return -1;
    }
    snprintf(slave, len, "%s/%u", mountpoint, number);
    return fd;
}

/* The group can change between poll and read on an empty terminal. */
static int read_refused(int err)
{
    return err == EIO || err == EAGAIN;
}

static void *reader(void *arg)
{
    int tty = *(int *)arg;
    char buf[16];
    struct pollfd pfd = {.fd = tty, .events = POLLIN};
    while (atomic_load(&movers_left) > 0) {
        poll(&pfd, 1, 0);
        /* Nothing is typed during this phase, so every read must fail. */
        ssize_t n = read(tty, buf, sizeof(buf));
        if (n >= 0 || !read_refused(errno)) {
            atomic_fetch_add(&unexpected_reads, 1);
        }
        atomic_fetch_add(&reads, 1);
    }
    return NULL;
}

static void *mover(void *arg)
{
    (void)arg;
    for (int i = 0; i < MOVES_PER_MOVER; i++) {
        if (setpgid(0, 0) != 0 || setpgid(0, foreground_pgid) != 0) {
            atomic_fetch_add(&move_errors, 1);
        }
    }
    atomic_fetch_sub(&movers_left, 1);
    return NULL;
}

static void type_line(const char *line)
{
    size_t len = strlen(line);
    CHECK_RET(write(master, line, len), (long)len, "type a line on the master");
}

static void read_line(int tty, const char *line, const char *msg)
{
    struct pollfd pfd = {.fd = tty, .events = POLLIN};
    CHECK_RET(poll(&pfd, 1, 5000), 1, "the pending line is readable");
    char buf[16] = {0};
    CHECK_RET(read(tty, buf, sizeof(buf) - 1), (long)strlen(line), msg);
    CHECK(strcmp(buf, line) == 0, "the line arrives unchanged");
}

static volatile sig_atomic_t caught;

static void record_signal(int signo)
{
    caught = signo;
}

static void background_io(int tty)
{
    char buf[16];
    struct iovec iov = {.iov_base = buf, .iov_len = sizeof(buf)};
    CHECK_ERR(syscall(SYS_read, tty, buf, sizeof(buf)), EIO, "ignored SIGTTIN refuses a read");
    CHECK_RET(syscall(SYS_write, tty, "i", 1), 1, "ignored SIGTTOU allows a write");

    struct sigaction action = {.sa_handler = record_signal};
    sigemptyset(&action.sa_mask);
    CHECK_RET(sigaction(SIGTTIN, &action, NULL), 0, "catch SIGTTIN without SA_RESTART");
    CHECK_RET(sigaction(SIGTTOU, &action, NULL), 0, "catch SIGTTOU without SA_RESTART");
    sigset_t mask, pending;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTTIN);
    sigaddset(&mask, SIGTTOU);
    CHECK_RET(sigprocmask(SIG_BLOCK, &mask, NULL), 0, "block both job control signals");
    CHECK_ERR(syscall(SYS_readv, tty, &iov, 1), EIO, "blocked SIGTTIN refuses readv");
    CHECK_RET(syscall(SYS_write, tty, "b", 1), 1, "blocked SIGTTOU allows a write");
    CHECK_RET(sigpending(&pending), 0, "inspect pending signals");
    CHECK(!sigismember(&pending, SIGTTIN) && !sigismember(&pending, SIGTTOU),
          "blocked operations did not queue a signal");
    /* A second member inherits the mask and observes both group signals. */
    int done[2];
    if (pipe(done) != 0) {
        CHECK(0, "create a completion pipe");
        return;
    }
    pid_t peer = fork();
    if (peer == 0) {
        close(done[1]);
        char c;
        _exit(read(done[0], &c, 1) != 0 || sigpending(&pending) != 0 ||
              !sigismember(&pending, SIGTTIN) || !sigismember(&pending, SIGTTOU));
    }
    close(done[0]);
    CHECK_RET(sigprocmask(SIG_UNBLOCK, &mask, NULL), 0, "unblock job control signals");

    struct pollfd pfd = {.fd = tty, .events = POLLIN | POLLOUT};
    CHECK(poll(&pfd, 1, 0) >= 0 && caught == 0, "poll does not signal the group");
    CHECK_ERR(syscall(SYS_readv, tty, &iov, 1), EINTR, "a caught signal interrupts readv");
    CHECK_RET(caught, SIGTTIN, "readv delivers SIGTTIN");
    caught = 0;
    CHECK_ERR(syscall(SYS_preadv2, tty, &iov, 1, -1L, -1L, 0), EINTR,
              "preadv2 at the current position follows readv");
    CHECK_RET(caught, SIGTTIN, "preadv2 delivers SIGTTIN");
    caught = 0;
    iov.iov_base = (void *)"x";
    iov.iov_len = 1;
    CHECK_ERR(syscall(SYS_writev, tty, &iov, 1), EINTR, "a caught signal interrupts writev");
    CHECK_RET(caught, SIGTTOU, "writev delivers SIGTTOU");
    caught = 0;
    CHECK_ERR(syscall(SYS_pwritev2, tty, &iov, 1, -1L, -1L, 0), EINTR,
              "pwritev2 at the current position follows writev");
    CHECK_RET(caught, SIGTTOU, "pwritev2 delivers SIGTTOU");
    close(done[1]);
    int status;
    CHECK(peer > 0 && waitpid(peer, &status, 0) == peer && WIFEXITED(status) &&
          WEXITSTATUS(status) == 0, "both signals reached the other group member");
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
}

static void member_reads_terminal(void)
{
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    int tty = open(slave_name, O_RDWR | O_NONBLOCK | O_NOCTTY);
    CHECK(tty >= 0, "the member opens its controlling terminal");
    CHECK_RET(tcgetpgrp(tty), foreground_pgid, "the member starts in the foreground group");

    struct termios term;
    CHECK_RET(tcgetattr(tty, &term), 0, "get initial settings");
    term.c_lflag &= ~(ECHO | TOSTOP);
    CHECK_RET(tcsetattr(tty, TCSANOW, &term), 0, "disable TOSTOP and echo");
    CHECK_RET(setpgid(0, 0), 0, "enter the background with TOSTOP off");
    signal(SIGTTOU, SIG_DFL);
    CHECK_RET(write(tty, "d", 1), 1, "background write succeeds with TOSTOP off");
    signal(SIGTTOU, SIG_IGN);
    CHECK_RET(setpgid(0, foreground_pgid), 0, "return to configure TOSTOP");
    term.c_lflag |= TOSTOP;
    CHECK_RET(tcsetattr(tty, TCSANOW, &term), 0, "enable TOSTOP");
    CHECK_RET(tcgetattr(tty, &term), 0, "read back settings");
    CHECK(term.c_lflag & TOSTOP, "TOSTOP is set");
    type_line("a\n");
    read_line(tty, "a\n", "the foreground group reads the line");

    CHECK_RET(setpgid(0, 0), 0, "the member moves to a group of its own");
    type_line("b\n");
    background_io(tty);
    CHECK_RET(setpgid(0, foreground_pgid), 0, "the member returns to the foreground group");
    read_line(tty, "b\n", "the refused line is still there for the foreground group");

    pthread_t readers[READERS];
    pthread_t movers[MOVERS];
    atomic_store(&movers_left, MOVERS);
    for (int i = 0; i < READERS; i++) {
        CHECK_RET(pthread_create(&readers[i], NULL, reader, &tty), 0, "start a reader");
    }
    for (int i = 0; i < MOVERS; i++) {
        CHECK_RET(pthread_create(&movers[i], NULL, mover, NULL), 0, "start a mover");
    }
    for (int i = 0; i < MOVERS; i++) {
        pthread_join(movers[i], NULL);
    }
    for (int i = 0; i < READERS; i++) {
        pthread_join(readers[i], NULL);
    }
    printf("  reads=%lu moves=%d\n", atomic_load(&reads), MOVERS * MOVES_PER_MOVER * 2);
    CHECK(atomic_load(&move_errors) == 0, "every group move succeeds");
    CHECK(atomic_load(&reads) > 0, "the readers ran while the groups changed");
    CHECK(atomic_load(&unexpected_reads) == 0, "reads during the moves only report an empty or refused terminal");

    CHECK_RET(getpgrp(), foreground_pgid, "the member ends in the foreground group");
    type_line("c\n");
    read_line(tty, "c\n", "the terminal still delivers a line after the moves");
    CHECK(setsid() > 0, "detach from the controlling terminal");
    type_line("z\n");
    char buf[2] = {0};
    CHECK_RET(read(tty, buf, sizeof(buf)), 2, "read a non-controlling tty");
    CHECK(memcmp(buf, "z\n", 2) == 0, "detached reader got the line");
    CHECK_RET(write(tty, "z", 1), 1, "write a non-controlling tty");
    close(tty);
}

static void expect_output(const char *expected)
{
    char buf[16] = {0};
    struct pollfd pfd = {.fd = master, .events = POLLIN};
    if (*expected) {
        CHECK_RET(poll(&pfd, 1, 3000), 1, "master receives output");
        CHECK_RET(read(master, buf, sizeof(buf)), strlen(expected), "exact output length");
        CHECK(memcmp(buf, expected, strlen(expected)) == 0, "only allowed bytes reached master");
    }
    CHECK_RET(poll(&pfd, 1, 0), 0, "no extra output on master");
}

/* The session leader's parent lives outside the session. */
static void orphan_io(int tty)
{
    char c;
    struct sigaction action = {.sa_handler = record_signal};
    sigemptyset(&action.sa_mask);
    CHECK_RET(sigaction(SIGTTIN, &action, NULL), 0, "watch orphan reads");
    CHECK_RET(sigaction(SIGTTOU, &action, NULL), 0, "watch orphan writes");
    caught = 0;
    CHECK_ERR(read(tty, &c, 1), EIO, "orphan read fails");
    CHECK_ERR(write(tty, "x", 1), EIO, "orphan write fails with TOSTOP");
    CHECK_RET(caught, 0, "orphan group received no stop signals");
    signal(SIGTTOU, SIG_IGN);
    CHECK_RET(write(tty, "o", 1), 1, "ignored SIGTTOU takes priority over orphan check");
    expect_output("o");
}

static void stop_and_resume(int tty, int signo)
{
    if (signo == SIGTTIN)
        type_line("r\n");
    fflush(stdout);
    int failed_before = __fail;
    pid_t job = fork();
    if (job < 0) {
        CHECK(0, "fork a background job");
        return;
    }
    if (job == 0) {
        signal(signo, SIG_DFL);
        CHECK_RET(setpgid(0, 0), 0, "start a background group");
        if (signo == SIGTTIN) {
            char buf[2] = {0};
            CHECK_RET(syscall(SYS_read, tty, buf, sizeof(buf)), 2, "resume the original read");
            CHECK(memcmp(buf, "r\n", 2) == 0, "resume with the original input");
        } else {
            CHECK_RET(syscall(SYS_write, tty, "w", 1), 1, "resume the original write");
        }
        fflush(stdout);
        _exit(__fail > failed_before);
    }

    int status = 0;
    CHECK_RET(waitpid(job, &status, WUNTRACED), job, "wait for a job stop");
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == signo, "job stopped for the expected signal");
    if (!WIFSTOPPED(status))
        return;
    expect_output("");
    CHECK_RET(tcsetpgrp(tty, job), 0, "give the terminal to the stopped job");
    if (signo == SIGTTIN)
        orphan_io(tty);
    CHECK_RET(kill(job, SIGCONT), 0, "resume the foreground job");
    CHECK_RET(waitpid(job, &status, WUNTRACED), job, "wait for the resumed job");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "job completed the interrupted call");
    if (WIFSTOPPED(status)) {
        kill(job, SIGKILL);
        waitpid(job, NULL, 0);
    }
    CHECK_RET(tcsetpgrp(tty, foreground_pgid), 0, "reclaim the terminal");
    if (signo == SIGTTOU)
        expect_output("w");
}

static void session_with_terminal(void)
{
    CHECK(setsid() > 0, "start a session");
    int tty = open(slave_name, O_RDWR | O_NOCTTY);
    CHECK(tty >= 0, "open the slave");
    CHECK_RET(ioctl(tty, TIOCSCTTY, 0), 0, "make it the controlling terminal");
    foreground_pgid = getpgrp();
    CHECK_RET(fcntl(master, F_SETFL, O_NONBLOCK), 0, "use nonblocking output checks");
    CHECK_RET(fcntl(tty, F_SETFL, O_NONBLOCK), 0, "avoid waiting on missing input");
    fflush(stdout);
    int failed_before = __fail;
    pid_t member = fork();
    if (member < 0) {
        CHECK(0, "fork the session member");
        return;
    }
    if (member == 0) {
        member_reads_terminal();
        fflush(stdout);
        _exit(__fail > failed_before);
    }
    int status = 0;
    CHECK_RET(waitpid(member, &status, WUNTRACED), member, "the member runs to the end");
    if (WIFSTOPPED(status)) {
        kill(member, SIGKILL);
        waitpid(member, NULL, 0);
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the member's checks all passed");
    expect_output("dibz");
    signal(SIGTTOU, SIG_IGN);
    stop_and_resume(tty, SIGTTIN);
    stop_and_resume(tty, SIGTTOU);
    close(tty);
}

int main(void)
{
    TEST_START("tty reads follow the reader's current process group");

    master = open_private_master(PTS_DIR, slave_name, sizeof(slave_name));
    CHECK(master >= 0, "allocate a pty from a private devpts instance");
    if (master < 0) {
        TEST_DONE();
    }

    fflush(stdout);
    int failed_before = __fail;
    pid_t leader = fork();
    if (leader < 0) {
        CHECK(0, "fork the session leader");
        TEST_DONE();
    }
    if (leader == 0) {
        session_with_terminal();
        fflush(stdout);
        _exit(__fail > failed_before);
    }
    int status = 0;
    CHECK_RET(waitpid(leader, &status, 0), leader, "the session runs to the end");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the session's checks all passed");
    close(master);

    TEST_DONE();
}
