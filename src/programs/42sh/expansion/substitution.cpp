#include "../headers.h"

char *read_output(const int pipefd[])
{
    const size_t read_step = 1024;
#pragma region k_adapted // Keep room for a whole read and the null terminator, reads can be partial
    size_t buffer_size = read_step + 1;
#pragma endregion
    char *substitution = (char*)malloc(buffer_size);
    size_t total_read = 0;

    ssize_t nread;
    while ((nread = read(pipefd[0], substitution + total_read, read_step)) > 0)
    {
        total_read += nread;
#pragma region k_adapted // Same as above
        if (buffer_size - total_read < read_step + 1)
        {
            buffer_size = 2 * buffer_size + read_step;
            substitution = (char*)realloc(substitution, buffer_size);
        }
#pragma endregion
    }

    if (nread == -1)
        errx(1, "read failed");

    close(pipefd[0]);
    substitution[total_read] = '\0'; // Null-terminate
    size_t p = total_read - 1;
    while (p < total_read && substitution[p] == '\n')
        substitution[p--] = '\0';
    return substitution;
}

char *substitute(const char *input, const char *argv0)
{
    int pipefd[2];
    if (-1 == pipe(pipefd))
        errx(1, "pipe failed");

    pid_t pid = fork();
    if (pid < 0)
        errx(1, "fork failed");

    if (pid == 0)
    { // child
        char *const argv[] = { (char *)argv0, (char*)"-c", (char *)input, NULL };
        close(pipefd[0]);
        if (-1 == dup2(pipefd[1], STDOUT_FILENO))
            errx(1, "dup2 failed");
        close(pipefd[1]);
        if (-1 == execvp(argv0, argv))
            errx(1, "execvp failed");
    }

#pragma region k_adapted // Read before waiting, otherwise the child would block forever once the pipe is full
    close(pipefd[1]);
    char *output = read_output(pipefd);

    int status;
    waitpid(pid, &status, 0);

    return output;
#pragma endregion
}