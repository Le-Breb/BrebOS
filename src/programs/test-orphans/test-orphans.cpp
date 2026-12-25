#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

// Checks that init adopts and reaps orphans. A process which is never reaped keeps its PID, so forks end up failing.
// Usage: test-orphans [scenario]

#define NUM_BATCHES 3
#define BATCH_SIZE 10 // NUM_BATCHES * BATCH_SIZE must be close to the maximum number of processes

static pid_t checked_fork()
{
    fflush(stdout);
    const pid_t pid = fork();
    if (pid == -1)
    {
        printf("FAIL: fork, processes were not reaped\n");
        exit(1);
    }
    return pid;
}

static void wait_eof(int fd)
{
    char c;
    while (read(fd, &c, 1) > 0) {}
}

// The parent terminates before its child
static bool running_orphan(bool wait_first)
{
    int release[2], parent_alive[2], result[2];
    if (pipe(release) || pipe(parent_alive) || pipe(result))
        return false;

    const pid_t parent = checked_fork();
    if (!parent)
    {
        if (!checked_fork())
        {
            // Orphan: outlives its parent, then proves that it still runs
            close(release[1]);
            close(parent_alive[1]);
            wait_eof(release[0]);
            _exit(write(result[1], "x", 1) != 1);
        }
        _exit(0);
    }

    close(release[0]);
    close(parent_alive[1]);
    close(result[1]);

    if (!wait_first)
        wait_eof(parent_alive[0]); // Nobody waits for the parent when it terminates
    const bool waited = waitpid(parent, nullptr, 0) == parent;

    close(release[1]);
    char c;
    const bool orphan_ran = read(result[0], &c, 1) == 1;
    close(parent_alive[0]);
    close(result[0]);
    return waited && orphan_ran;
}

static bool parent_waited()
{
    return running_orphan(true);
}

static bool parent_not_waited()
{
    return running_orphan(false);
}

// The child terminates first, but its parent never waits for it
static bool zombie_orphan()
{
    const pid_t parent = checked_fork();
    if (!parent)
    {
        int alive[2];
        if (pipe(alive))
            _exit(1);
        if (!checked_fork())
            _exit(0);
        close(alive[1]);
        wait_eof(alive[0]);
        _exit(0);
    }
    int status;
    return waitpid(parent, &status, 0) == parent && status == 0;
}

int main(int argc, char* argv[])
{
    static constexpr struct
    {
        const char* name;
        bool (*run)();
    } scenarios[] = {
        {"running orphan, parent waited for", parent_waited},
        {"running orphan, parent not waited for yet", parent_not_waited},
        {"zombie orphan", zombie_orphan},
    };

    const int only = argc > 1 ? atoi(argv[1]) : 0;
    int num_failed = 0;
    for (int i = 0; i < 3; i++)
    {
        if (only && only != i + 1)
            continue;
        bool ok = true;
        for (int batch = 0; batch < NUM_BATCHES; batch++)
        {
            for (int j = 0; j < BATCH_SIZE; j++)
                ok &= scenarios[i].run();
            sleep(2); // Init wakes up every second
        }
        printf("%s: %s\n", ok ? "ok  " : "FAIL", scenarios[i].name);
        num_failed += !ok;
    }
    return num_failed != 0;
}
