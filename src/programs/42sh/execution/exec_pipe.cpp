#include "headers.h"

#pragma region k_adapted // Rewritten: every stage runs concurrently in its own process, as writing to a full pipe blocks
static void move_fd(int from, int to)
{
    if (from == to)
        return;
    if (dup2(from, to) == -1)
        errx(1, "dup2 failed");
    close(from);
}

/**
 * Run a pipeline stage in its own process
 * @param ast stage's command
 * @param c context
 * @param in fd to read from, -1 to keep stdin
 * @param out fd to write to, -1 to keep stdout
 * @param next_in read end of the pipe out writes to, -1 if there is none
 * @return stage's pid
 */
static pid_t spawn_stage(EXEC_PROTOTYPE, int in, int out, int next_in)
{
    pid_t pid = fork();
    if (pid < 0)
        errx(1, "fork failed");
    if (pid > 0)
        return pid;

    // child
    if (next_in != -1)
        close(next_in); // Otherwise the pipe would still have a reader once the next stage is over
    if (in != -1)
        move_fd(in, STDIN_FILENO);
    if (out != -1)
        move_fd(out, STDOUT_FILENO);
    exec_switch(ast, c);
    exit(c->last_rv);
}

void exec_pipe(EXEC_PROTOTYPE)
{
    fflush(stdout); // Otherwise pending output would be printed by children too

    int in = -1;
    size_t number_of_stages = 0;
    pid_t last_pid = -1;
    for (; ast; ast = (struct ast*)ast->p2)
    {
        int pipefd[2] = { -1, -1 };
        if (ast->p2 && pipe(pipefd) == -1)
            errx(1, "pipe failed");

        last_pid = spawn_stage((struct ast*)ast->p1, c, in, pipefd[1], pipefd[0]);
        number_of_stages++;

        // Only stages must hold pipe ends, otherwise readers would never get EOF
        if (in != -1)
            close(in);
        if (pipefd[1] != -1)
            close(pipefd[1]);
        in = pipefd[0];
    }

    // Stages are our only children. The exit status is the one of the last stage
    while (number_of_stages--)
    {
        int status;
        if (waitpid(-1, &status, 0) == last_pid)
            c->last_rv = WEXITSTATUS(status);
    }
}
#pragma endregion
