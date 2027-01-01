#define _GNU_SOURCE
#include "process.h"
#include "debug.h"
#include "seccomp_filter.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/keyctl.h>
#include <linux/sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static unsigned int preserved_descriptors = 0;

BOOL preserve_descriptors(unsigned int count)
{
    // One that is not open yet could later be taken by a descriptor of the runtime itself
    for (unsigned int i = 0; i < count; i++)
    {
        int fd = STDERR_FILENO + 1 + (int)i;
        if (fcntl(fd, F_GETFD) < 0)
        {
            log_error("cannot pass descriptor %d to the container: it is not open", fd);
            return FALSE;
        }
    }
    preserved_descriptors = count;
    return TRUE;
}

BOOL create_session_keyring(void)
{
    if (syscall(SYS_keyctl, KEYCTL_JOIN_SESSION_KEYRING, NULL) >= 0 || errno == ENOSYS)
        return TRUE;
    log_errno("creating a session keyring");
    return FALSE;
}

void close_descriptors_except(const int *keep, size_t count)
{
    unsigned int first = STDERR_FILENO + 1 + preserved_descriptors;

    // Close the gaps between the kept descriptors, in increasing order
    while (TRUE)
    {
        int next = -1;
        for (size_t i = 0; i < count; i++)
        {
            if (keep[i] >= (int)first && (next < 0 || keep[i] < next))
                next = keep[i];
        }
        if (next < 0)
            break;
        if ((unsigned int)next > first)
            syscall(SYS_close_range, first, (unsigned int)next - 1, 0);
        first = (unsigned int)next + 1;
    }
    syscall(SYS_close_range, first, ~0U, 0);
}

pid_t fork_with_flags(uint64_t flags, int cgroup_fd)
{
    struct clone_args arguments = {
        .flags = flags,
        // With CLONE_PARENT the signal is inherited and must not be given
        .exit_signal = flags & CLONE_PARENT ? 0 : SIGCHLD,
    };
    if (cgroup_fd >= 0)
    {
        arguments.flags |= CLONE_INTO_CGROUP;
        arguments.cgroup = (uint64_t)cgroup_fd;
    }
    return (pid_t)syscall(SYS_clone3, &arguments, sizeof(arguments));
}

/* The kernel applies the security label at the next execve */
static BOOL write_exec_label(int proc_fd, const char *const files[], size_t count, const char *label)
{
    for (size_t i = 0; i < count; i++)
    {
        int fd = openat(proc_fd, files[i], O_WRONLY | O_CLOEXEC);
        if (fd < 0 && errno == ENOENT)
            continue;
        BOOL ok = fd >= 0 && write(fd, label, strlen(label)) == (ssize_t)strlen(label);
        int saved_errno = errno;
        if (fd >= 0)
            close(fd);
        errno = saved_errno;
        return ok;
    }
    return FALSE;
}

static BOOL set_security_labels(const oci_process *process, int proc_fd)
{
    static const char *const apparmor_files[] = {"self/attr/apparmor/exec", "self/attr/exec"};
    static const char *const selinux_files[] = {"self/attr/exec"};

    if (process->apparmor_profile != NULL && *process->apparmor_profile != '\0')
    {
        char *command = xasprintf("exec %s", process->apparmor_profile);
        BOOL ok = write_exec_label(proc_fd, apparmor_files, 2, command);
        free(command);
        if (!ok)
        {
            log_errno("applying AppArmor profile '%s'", process->apparmor_profile);
            return FALSE;
        }
    }
    if (process->selinux_label != NULL && *process->selinux_label != '\0' &&
        !write_exec_label(proc_fd, selinux_files, 1, process->selinux_label))
    {
        log_errno("applying SELinux label '%s'", process->selinux_label);
        return FALSE;
    }
    return TRUE;
}

static BOOL set_rlimits(const oci_process *process)
{
    for (size_t i = 0; i < process->rlimits_count; i++)
    {
        struct rlimit limit = {.rlim_cur = process->rlimits[i].soft, .rlim_max = process->rlimits[i].hard};
        if (setrlimit((__rlimit_resource_t)process->rlimits[i].resource, &limit) != 0)
        {
            log_errno("setting rlimit %d", process->rlimits[i].resource);
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL drop_bounding_set(uint64_t keep)
{
    for (int capability = 0; prctl(PR_CAPBSET_READ, capability, 0, 0, 0) >= 0; capability++)
    {
        if (capability < 64 && keep & (UINT64_C(1) << capability))
            continue;
        if (prctl(PR_CAPBSET_DROP, capability, 0, 0, 0) != 0)
        {
            log_errno("dropping capability %d", capability);
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL set_capabilities(const oci_capabilities *capabilities)
{
    struct __user_cap_header_struct header = {.version = _LINUX_CAPABILITY_VERSION_3};
    struct __user_cap_data_struct data[2];
    for (int i = 0; i < 2; i++)
    {
        data[i].effective = (uint32_t)(capabilities->effective >> (32 * i));
        data[i].permitted = (uint32_t)(capabilities->permitted >> (32 * i));
        data[i].inheritable = (uint32_t)(capabilities->inheritable >> (32 * i));
    }
    if (syscall(SYS_capset, &header, data) != 0)
    {
        log_errno("setting capabilities");
        return FALSE;
    }

    prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
    for (int capability = 0; capability < 64; capability++)
    {
        if (capabilities->ambient & (UINT64_C(1) << capability) &&
            prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, capability, 0, 0) != 0)
        {
            log_errno("raising ambient capability %d", capability);
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL set_credentials(const oci_process *process)
{
    const oci_user *user = &process->user;

    if (!drop_bounding_set(process->capabilities.bounding))
        return FALSE;

    // Keep the permitted set across setuid so that capset can choose from it
    if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0 ||
        setgroups(user->additional_gids_count, user->additional_gids) != 0 ||
        setresgid(user->gid, user->gid, user->gid) != 0 ||
        setresuid(user->uid, user->uid, user->uid) != 0 ||
        prctl(PR_SET_KEEPCAPS, 0, 0, 0, 0) != 0)
    {
        log_errno("switching to user %u:%u", user->uid, user->gid);
        return FALSE;
    }
    umask(user->umask.is_set ? (mode_t)user->umask.value : 0022);
    return set_capabilities(&process->capabilities);
}

static BOOL enter_working_directory(const char *cwd, BOOL already_there)
{
    if (!already_there && chdir(cwd) != 0)
    {
        log_errno("changing to process.cwd '%s'", cwd);
        return FALSE;
    }

    // Fails if the directory is outside of our root, e.g. reached through /proc/<pid>/fd
    char *current = getcwd(NULL, 0);
    if (current == NULL || current[0] != '/')
    {
        log_error("process.cwd '%s' is outside of the container", cwd);
        free(current);
        return FALSE;
    }
    free(current);
    return TRUE;
}

static BOOL is_executable(const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0)
        return FALSE;
    if (!S_ISREG(info.st_mode))
    {
        errno = EACCES;
        return FALSE;
    }
    return access(path, X_OK) == 0;
}

/* Look the program up before seccomp is active, so that failures can still be reported */
static char *find_executable(const oci_process *process)
{
    const char *name = process->args.items[0];
    const char *search = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

    if (strchr(name, '/') != NULL)
    {
        if (is_executable(name))
            return xstrdup(name);
        log_errno("cannot execute '%s'", name);
        return NULL;
    }

    for (size_t i = 0; i < process->env.count; i++)
    {
        if (strncmp(process->env.items[i], "PATH=", 5) == 0)
            search = process->env.items[i] + 5;
    }
    while (*name != '\0' && *search != '\0')
    {
        int length = (int)strcspn(search, ":");
        char *candidate = xasprintf("%.*s/%s", length, search, name);
        if (length > 0 && is_executable(candidate))
            return candidate;
        free(candidate);
        search += length;
        search += *search == ':';
    }
    log_error("cannot execute '%s': executable file not found in $PATH", name);
    return NULL;
}

void execute_process(const oci_process *process, const oci_seccomp *seccomp, int proc_fd, int error_fd)
{
    sigset_t no_signals;

    if (!set_security_labels(process, proc_fd))
        return;
    close_log_file();
    close_descriptors_except(&error_fd, 1);

    if (!set_rlimits(process))
        return;
    // Root may enter directories that the user cannot, and the other way round on e.g. NFS
    BOOL in_cwd = chdir(process->cwd) == 0;

    // Without no_new_privs, loading a filter needs the privileges we are about to drop
    if (seccomp != NULL && !process->no_new_privileges && !setup_seccomp(seccomp))
        return;
    if (!set_credentials(process) || !enter_working_directory(process->cwd, in_cwd))
        return;

    char *executable = find_executable(process);
    if (executable == NULL)
        return;
    if (process->no_new_privileges && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
    {
        log_errno("setting no_new_privs");
        return;
    }

    sigemptyset(&no_signals);
    sigprocmask(SIG_SETMASK, &no_signals, NULL);
    if (seccomp != NULL && process->no_new_privileges && !setup_seccomp(seccomp))
        return;

    execve(executable, process->args.items, process->env.items);
    log_errno("executing '%s'", executable);
}
