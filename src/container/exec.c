#define _GNU_SOURCE
#include "exec.h"
#include "cgroups.h"
#include "config_parser.h"
#include "console.h"
#include "container.h"
#include "debug.h"
#include "process.h"
#include "state.h"
#include "util.h"
#include "verifier.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MESSAGE_PID 'P'

static BOOL parse_user(const char *text, oci_user *user)
{
    unsigned int uid, gid;
    char rest;
    int fields = sscanf(text, "%u:%u%c", &uid, &gid, &rest);
    if (strspn(text, "0123456789:") != strlen(text) || (fields != 2 && (fields != 1 || strchr(text, ':') != NULL)))
    {
        log_error("invalid user '%s' (expected uid[:gid])", text);
        return FALSE;
    }
    user->uid = uid;
    if (fields == 2)
        user->gid = gid;
    user->additional_gids_count = 0;
    return TRUE;
}

/* Add the extra variables, replacing those that already exist */
static string_list merge_environment(const string_list *base, char **extra)
{
    size_t extra_count = 0;
    while (extra[extra_count] != NULL)
        extra_count++;

    string_list result = {.items = xcalloc(base->count + extra_count + 1, sizeof(char *)), .count = base->count};
    if (base->count > 0)
        memcpy(result.items, base->items, base->count * sizeof(char *));
    for (size_t i = 0; i < extra_count; i++)
    {
        size_t name_length = strcspn(extra[i], "=") + 1;
        size_t position = 0;
        while (position < result.count && strncmp(result.items[position], extra[i], name_length) != 0)
            position++;
        result.items[position] = extra[i];
        if (position == result.count)
            result.count++;
    }
    return result;
}

/* The namespaces that the container does not share with us */
static int different_namespaces(pid_t pid)
{
    static const struct
    {
        const char *name;
        int flag;
    } namespaces[] = {
        {"user", CLONE_NEWUSER}, {"mnt", CLONE_NEWNS}, {"pid", CLONE_NEWPID}, {"net", CLONE_NEWNET},
        {"ipc", CLONE_NEWIPC}, {"uts", CLONE_NEWUTS}, {"cgroup", CLONE_NEWCGROUP}, {"time", CLONE_NEWTIME},
    };
    int flags = 0;
    for (size_t i = 0; i < sizeof(namespaces) / sizeof(namespaces[0]); i++)
    {
        char own_path[64], other_path[64];
        struct stat own, other;
        snprintf(own_path, sizeof(own_path), "/proc/self/ns/%s", namespaces[i].name);
        snprintf(other_path, sizeof(other_path), "/proc/%d/ns/%s", pid, namespaces[i].name);
        if (stat(own_path, &own) == 0 && stat(other_path, &other) == 0 && own.st_ino != other.st_ino)
            flags |= namespaces[i].flag;
    }
    return flags;
}

static BOOL open_exec_terminal(const oci_process *process, int socket_fd)
{
    char message = MESSAGE_TERMINAL;
    int slave_fd = -1;
    int master_fd = open("/dev/pts/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master_fd < 0)
    {
        log_errno("opening /dev/pts/ptmx in the container");
        return FALSE;
    }
    BOOL ok = open_terminal(master_fd, &process->console_size, &slave_fd) &&
              fchown(slave_fd, process->user.uid, (gid_t)-1) == 0 &&
              send_message(socket_fd, &message, 1, master_fd) && attach_terminal(slave_fd);
    close(master_fd);
    return ok;
}

/*
    First child: enters the container, then creates the process that runs the program.
    The detour is needed because joining a PID namespace only affects children.
*/
static _Noreturn void enter_container(const container_state *state, int pidfd, const oci_process *process,
                                      const oci_config *config, int socket_fd)
{
    set_error_socket(socket_fd, MESSAGE_ERROR);

    if (process->oom_score_adj.is_set)
    {
        char value[32];
        snprintf(value, sizeof(value), "%lld", (long long)process->oom_score_adj.value);
        if (!write_file("/proc/self/oom_score_adj", value))
        {
            log_errno("setting process.oomScoreAdj to %s", value);
            _exit(EXIT_FAILURE);
        }
    }

    int flags = different_namespaces(state->pid);
    int proc_fd = open("/proc", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (!join_cgroup(state->cgroup_path, state->pid))
        _exit(EXIT_FAILURE);

    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    if (flags != 0 && setns(pidfd, flags) != 0)
    {
        log_errno("joining the container's namespaces");
        _exit(EXIT_FAILURE);
    }
    if (flags & CLONE_NEWUSER && (setgroups(0, NULL) != 0 || setresgid(0, 0, 0) != 0 || setresuid(0, 0, 0) != 0))
    {
        log_errno("becoming root in the user namespace");
        _exit(EXIT_FAILURE);
    }
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    if (!create_session_keyring())
        _exit(EXIT_FAILURE);

    // CLONE_PARENT: make it a child of the runtime, which waits for it directly
    pid_t pid = fork_with_flags(CLONE_PARENT, -1);
    if (pid != 0)
    {
        char message[32];
        if (pid < 0)
            log_errno("creating the process");
        else
        {
            int length = snprintf(message, sizeof(message), "%c%d", MESSAGE_PID, pid);
            send_message(socket_fd, message, (size_t)length, -1);
        }
        _exit(pid < 0);
    }

    setsid();
    if (process->terminal && !open_exec_terminal(process, socket_fd))
        _exit(EXIT_FAILURE);
    execute_process(process, config->linux_config.has_seccomp ? &config->linux_config.seccomp : NULL,
                    proc_fd, socket_fd);
    _exit(EXIT_FAILURE);
}

/* What the caller wants to know about the new process, before it is left alone or waited for */
static BOOL report_process(const exec_options *options, pid_t pid, int master_fd)
{
    if (options->console_socket != NULL && !send_terminal(options->console_socket, master_fd))
        return FALSE;
    if (options->pid_file == NULL)
        return TRUE;

    char text[16];
    snprintf(text, sizeof(text), "%d", pid);
    BOOL ok = write_file_atomic(options->pid_file, text);
    if (!ok)
        log_errno("writing %s", options->pid_file);
    return ok;
}

static int spawn_and_wait(const container_state *state, int pidfd, const oci_process *process,
                          const oci_config *config, const exec_options *options)
{
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) != 0)
    {
        log_errno("socketpair");
        return EXIT_FAILURE;
    }

    pid_t helper = fork();
    if (helper == 0)
    {
        close(sockets[0]);
        enter_container(state, pidfd, process, config, sockets[1]);
    }
    close(sockets[1]);

    // The socket is closed by a successful execve, or after an error message
    pid_t pid = -1;
    int master_fd = -1;
    BOOL failed = helper < 0;
    while (helper > 0)
    {
        char message[2304];
        int fd;
        ssize_t length = receive_message(sockets[0], message, sizeof(message) - 1, &fd);
        if (length <= 0)
            break;
        message[length] = '\0';
        if (message[0] == MESSAGE_PID)
            pid = atoi(message + 1);
        else if (message[0] == MESSAGE_TERMINAL && fd >= 0)
            master_fd = fd;
        else
        {
            log_error("%s", message + 1);
            failed = TRUE;
        }
    }
    close(sockets[0]);
    if (helper > 0)
        waitpid(helper, NULL, 0);

    if (pid > 0 && !failed)
    {
        if (!report_process(options, pid, master_fd))
        {
            kill(pid, SIGKILL);
            failed = TRUE;
        }
        else
        {
            if (options->console_socket != NULL)
            {
                close(master_fd);
                master_fd = -1;
            }
            return options->detach ? EXIT_SUCCESS : supervise(pid, master_fd);
        }
    }
    if (master_fd >= 0)
        close(master_fd);
    // Left as a zombie, it would keep the container's PID namespace from shutting down
    if (pid > 0)
        waitpid(pid, NULL, 0);
    if (!failed)
        log_error("the process died before it could be executed");
    return EXIT_FAILURE;
}

/* Everything that is not overridden is inherited from the container's own process */
static int exec_from_options(const container_state *state, int pidfd, const oci_config *config,
                             const exec_options *options)
{
    int exit_code = EXIT_FAILURE;
    oci_process process = config->process;
    process.terminal = options->terminal;
    memset(&process.console_size, 0, sizeof(process.console_size));
    process.args.items = options->args;
    process.args.count = 1;
    process.env = merge_environment(&config->process.env, options->env);
    if (options->cwd != NULL)
        process.cwd = (char *)options->cwd;

    if (process.cwd[0] != '/')
        log_error("the working directory must be an absolute path");
    else if (options->user == NULL || parse_user(options->user, &process.user))
        exit_code = spawn_and_wait(state, pidfd, &process, config, options);
    free(process.env.items);
    return exit_code;
}

static int exec_from_file(const container_state *state, int pidfd, const oci_config *config,
                          const exec_options *options)
{
    int exit_code = EXIT_FAILURE;
    char *text = read_file(options->process_file);
    if (text == NULL)
        log_errno("reading %s", options->process_file);
    oci_config *parsed = text != NULL ? parse_process_json(text) : NULL;
    if (parsed != NULL && verify_process(&parsed->process))
    {
        parsed->process.terminal |= options->terminal;
        if (parsed->process.terminal && options->detach && options->console_socket == NULL)
            log_error("a detached process with a terminal needs --console-socket");
        else if (!parsed->process.terminal && options->console_socket != NULL)
            log_error("--console-socket needs a process with a terminal");
        else
            exit_code = spawn_and_wait(state, pidfd, &parsed->process, config, options);
    }
    free_config(parsed);
    free(text);
    return exit_code;
}

int exec_in_container(const exec_options *options)
{
    int exit_code = EXIT_FAILURE;
    container_state *state = verify_container_id(options->id) ? load_state(options->state_root, options->id) : NULL;
    if (state == NULL)
        return EXIT_FAILURE;

    char *config_path = state_path(options->state_root, options->id, OCI_CONFIG_FILE_NAME);
    char *config_text = read_file(config_path);
    oci_config *config = config_text != NULL ? parse_config(config_text, state->bundle) : NULL;
    int pidfd = open_container_process(state);

    if (config == NULL)
        log_error("cannot load %s", config_path);
    else if (state->status != STATUS_RUNNING || pidfd < 0)
        log_error("cannot exec in container '%s': it is not running (it is %s)", options->id, status_name(state->status));
    else if (preserve_descriptors(options->preserve_fds))
        exit_code = options->process_file != NULL ? exec_from_file(state, pidfd, config, options)
                                                  : exec_from_options(state, pidfd, config, options);

    if (pidfd >= 0)
        close(pidfd);
    free_config(config);
    free(config_text);
    free(config_path);
    free_state(state);
    return exit_code;
}
