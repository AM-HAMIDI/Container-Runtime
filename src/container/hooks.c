#define _GNU_SOURCE
#include "hooks.h"
#include "debug.h"
#include "util.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

/* A file instead of a pipe: a hook that never reads its stdin cannot block us */
static int state_as_file(const char *state_json)
{
    size_t length = strlen(state_json);
    int fd = memfd_create("container-state", MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    if (write(fd, state_json, length) != (ssize_t)length || lseek(fd, 0, SEEK_SET) != 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

static BOOL run_hook(const oci_hook *hook, const char *state_json, char *error, size_t error_size)
{
    int state_fd = state_as_file(state_json);
    pid_t pid = state_fd >= 0 ? fork() : -1;
    if (pid < 0)
    {
        snprintf(error, error_size, "%s", strerror(errno));
        if (state_fd >= 0)
            close(state_fd);
        return FALSE;
    }

    if (pid == 0)
    {
        char *default_args[] = {hook->path, NULL};
        setpgid(0, 0);
        dup2(state_fd, STDIN_FILENO);
        execve(hook->path, hook->args.count > 0 ? hook->args.items : default_args, hook->env.items);
        _exit(127);
    }
    close(state_fd);

    BOOL timed_out = FALSE;
    if (hook->timeout.is_set)
    {
        struct pollfd process = {.fd = pidfd_open_pid(pid), .events = POLLIN};
        int64_t milliseconds = hook->timeout.value > INT32_MAX / 1000 ? INT32_MAX : hook->timeout.value * 1000;
        timed_out = poll(&process, 1, (int)milliseconds) == 0;
        if (timed_out)
        {
            setpgid(pid, pid);      // in case the child has not done it yet
            kill(-pid, SIGKILL);
        }
        if (process.fd >= 0)
            close(process.fd);
    }

    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;

    if (timed_out)
        snprintf(error, error_size, "timed out after %lld s", (long long)hook->timeout.value);
    else if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
        snprintf(error, error_size, "could not be executed (exit code 127)");
    else
        snprintf(error, error_size, "failed with exit code %d", exit_code_from_status(status));
    return !timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

BOOL run_hooks(const char *stage, const oci_hook_list *hooks, const char *state_json, BOOL keep_going)
{
    for (size_t i = 0; i < hooks->count; i++)
    {
        char error[128];
        log_debug("running %s hook %s", stage, hooks->items[i].path);
        if (run_hook(&hooks->items[i], state_json, error, sizeof(error)))
            continue;

        if (!keep_going)
        {
            log_error("%s hook '%s' %s", stage, hooks->items[i].path, error);
            return FALSE;
        }
        log_warn("%s hook '%s' %s", stage, hooks->items[i].path, error);
    }
    return TRUE;
}
