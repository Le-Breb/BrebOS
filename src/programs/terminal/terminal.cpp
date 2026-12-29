#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>
#include <errno.h>

extern char** environ;

#define MAX_CMD_LEN 4096

char cmd[MAX_CMD_LEN + 1];

bool read_cmd()
{
	size_t len = 0;
	bool too_long = false;

	while (1)
	{
		const ssize_t r = read(0, cmd + len, MAX_CMD_LEN - len);
		if (r < 0)
		{
			if (errno == EINTR)
				continue;
			perror("Read failed");
			_exit(1);
		}
		if (r == 0) // Ctrl-D
		{
			if (len || too_long)
				continue;
			putchar('\n');
			return false;
		}

		len += r;
		if (cmd[len - 1] == '\n')
			break;
		if (len == MAX_CMD_LEN) // Skip the whole line
		{
			too_long = true;
			len = 0;
		}
	}

	if (too_long)
	{
		fprintf(stderr, "Command should be less than %u characters long\n", MAX_CMD_LEN);
		return false;
	}

	cmd[len - 1] = '\0';
	return true;
}

void exec(const char** argv)
{
	pid_t child_pid = fork();
	if (child_pid == -1)
	{
		fprintf(stderr, "Fork failed\n");
		_exit(1);
	}
	if (child_pid == 0)
	{
		if (execve(argv[0], (char**)argv, environ) == -1)
		{
			fprintf(stderr, "Execve failed\n");
			_exit(1);
		}

		__builtin_unreachable();
	}
	if (waitpid(child_pid, nullptr, 0) == -1)
	{
		fprintf(stderr, "Waitpid failed\n");
		_exit(1);
	}
}

int main([[maybe_unused]] int argc, [[maybe_unused]] char** argv)
{
	while (1)
	{
		printf(">>> ");
        fflush(stdout);

		if (read_cmd())
		{
			const char* argv[4] = {"/bin/42sh", "-c", cmd, nullptr};
			exec(argv);
		}
	}

	return 0;
}
