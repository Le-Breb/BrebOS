#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

// Checks blocking pipe reads and writes, and what wakes them up: the other end being used or closed, and signals

static constexpr size_t PIPE_CAPACITY = 65536; // Pipe::BUF_SIZE in the kernel
static constexpr int CHILD_OK = 7; // Unlikely to be returned by accident

static char buf[200000]; // Larger than PIPE_CAPACITY

static volatile sig_atomic_t num_signals = 0;

static void count_signal(int)
{
    num_signals = num_signals + 1;
}

static void checked_pipe(int fds[2])
{
    if (pipe(fds))
    {
        printf("FAIL: pipe\n");
        exit(1);
    }
}

// Runs fun in a child process, which exits with CHILD_OK if fun returns true
template <typename F>
static pid_t start_child(F fun)
{
    fflush(stdout);
    const pid_t pid = fork();
    if (pid == -1)
    {
        printf("FAIL: fork\n");
        exit(1);
    }
    if (!pid)
        _exit(fun() ? CHILD_OK : 1);
    return pid;
}

static bool child_succeeded(pid_t pid)
{
    int status;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == CHILD_OK;
}

static bool child_killed_by(pid_t pid, int signal)
{
    int status;
    return waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == signal;
}

// Lets the children run until they block
static void let_children_block()
{
    sleep(1);
}

// Returns what is available instead of waiting for the whole count
static bool short_read()
{
    int fds[2];
    checked_pipe(fds);
    bool ok = write(fds[1], "hello", 5) == 5;
    ok &= read(fds[0], buf, 100) == 5 && !memcmp(buf, "hello", 5);
    ok &= read(fds[0], buf, 0) == 0; // Must not block
    close(fds[0]);
    close(fds[1]);
    return ok;
}

// Remaining data can still be read once the write end is closed
static bool end_of_file()
{
    int fds[2];
    checked_pipe(fds);
    bool ok = write(fds[1], "hello", 5) == 5;
    close(fds[1]);
    ok &= read(fds[0], buf, 100) == 5;
    ok &= read(fds[0], buf, 100) == 0;
    close(fds[0]);
    return ok;
}

static bool close_wakes_reader()
{
    int fds[2];
    checked_pipe(fds);
    const pid_t child = start_child([&]
    {
        close(fds[1]);
        return read(fds[0], buf, 10) == 0;
    });
    close(fds[0]);
    let_children_block();
    close(fds[1]);
    return child_succeeded(child);
}

static char pattern(size_t i)
{
    return (char)(i * 7 + i / 251);
}

// The writer blocks many times, but each write must be complete
static bool large_writes()
{
    static constexpr int NUM_WRITES = 5;
    int fds[2];
    checked_pipe(fds);
    const pid_t child = start_child([&]
    {
        close(fds[0]);
        for (size_t i = 0; i < sizeof(buf); i++)
            buf[i] = pattern(i);
        for (int i = 0; i < NUM_WRITES; i++)
            if (write(fds[1], buf, sizeof(buf)) != (ssize_t)sizeof(buf))
                return false;
        return true;
    });
    close(fds[1]);
    let_children_block();

    bool ok = true;
    size_t total = 0;
    ssize_t n;
    while ((n = read(fds[0], buf, 3001)) > 0) // Not a divisor of the capacity, so that reads wrap
    {
        for (ssize_t i = 0; i < n; i++)
            ok &= buf[i] == pattern((total + i) % sizeof(buf));
        total += n;
    }
    close(fds[0]);
    ok &= n == 0 && total == NUM_WRITES * sizeof(buf);
    return child_succeeded(child) && ok;
}

// Writes of up to PIPE_BUF bytes must not be interleaved, even when the pipe is almost full
static bool atomic_writes()
{
    static constexpr int NUM_WRITERS = 3, NUM_WRITES = 150;
    static constexpr size_t WRITE_SIZE = 1000;
    static_assert(WRITE_SIZE <= PIPE_BUF && NUM_WRITERS * NUM_WRITES * WRITE_SIZE > PIPE_CAPACITY);

    int fds[2];
    checked_pipe(fds);
    pid_t children[NUM_WRITERS];
    for (int writer = 0; writer < NUM_WRITERS; writer++)
        children[writer] = start_child([&]
        {
            close(fds[0]);
            memset(buf, 'a' + writer, WRITE_SIZE);
            for (int i = 0; i < NUM_WRITES; i++)
                if (write(fds[1], buf, WRITE_SIZE) != (ssize_t)WRITE_SIZE)
                    return false;
            return true;
        });
    close(fds[1]);
    let_children_block();

    bool ok = true;
    size_t total = 0;
    char expected = 0;
    ssize_t n;
    while ((n = read(fds[0], buf, 777)) > 0)
    {
        for (ssize_t i = 0; i < n; i++)
        {
            if ((total + i) % WRITE_SIZE == 0)
                expected = buf[i];
            ok &= buf[i] == expected;
        }
        total += n;
    }
    close(fds[0]);
    ok &= total == NUM_WRITERS * NUM_WRITES * WRITE_SIZE;
    for (const pid_t child : children)
        ok &= child_succeeded(child);
    return ok;
}

static bool signal_interrupts_read()
{
    int fds[2];
    checked_pipe(fds);
    const pid_t child = start_child([&]
    {
        struct sigaction action{};
        action.sa_handler = count_signal; // Without SA_RESTART
        sigaction(SIGUSR1, &action, nullptr);
        const ssize_t n = read(fds[0], buf, 10);
        return n == -1 && errno == EINTR && num_signals == 1;
    });
    let_children_block();
    kill(child, SIGUSR1);
    const bool ok = child_succeeded(child);
    close(fds[0]);
    close(fds[1]);
    return ok;
}

// The pipe must not remember the killed reader
static bool kill_reader()
{
    int fds[2];
    checked_pipe(fds);
    const pid_t child = start_child([&]
    {
        read(fds[0], buf, 10);
        return false;
    });
    let_children_block();
    kill(child, SIGKILL);
    bool ok = child_killed_by(child, SIGKILL);
    ok &= write(fds[1], "xy", 2) == 2;
    ok &= read(fds[0], buf, 10) == 2;
    close(fds[0]);
    close(fds[1]);
    return ok;
}

// Fills the pipe, then blocks in a second write until the read end gets closed
static pid_t start_blocked_writer(bool ignore_sigpipe)
{
    int fds[2];
    checked_pipe(fds);
    const pid_t child = start_child([&]
    {
        close(fds[0]);
        if (ignore_sigpipe)
            signal(SIGPIPE, SIG_IGN);
        if (write(fds[1], buf, PIPE_CAPACITY) != (ssize_t)PIPE_CAPACITY)
            return false;
        return write(fds[1], buf, 1) == -1 && errno == EPIPE;
    });
    close(fds[1]);
    let_children_block();
    close(fds[0]);
    return child;
}

static bool close_wakes_writer()
{
    return child_succeeded(start_blocked_writer(true));
}

static bool sigpipe_kills_writer()
{
    return child_killed_by(start_blocked_writer(false), SIGPIPE);
}

int main()
{
    static constexpr struct
    {
        const char* name;
        bool (*run)();
    } tests[] = {
        {"read returns available data", short_read},
        {"end of file", end_of_file},
        {"closing the write end wakes the reader up", close_wakes_reader},
        {"writes larger than the pipe", large_writes},
        {"small writes are atomic", atomic_writes},
        {"signal interrupts read", signal_interrupts_read},
        {"kill blocked reader", kill_reader},
        {"closing the read end wakes the writer up: EPIPE", close_wakes_writer},
        {"SIGPIPE kills the writer", sigpipe_kills_writer},
    };

    int num_failed = 0;
    for (const auto& test : tests)
    {
        const bool ok = test.run();
        printf("%s: %s\n", ok ? "ok  " : "FAIL", test.name);
        num_failed += !ok;
    }
    return num_failed != 0;
}
