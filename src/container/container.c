#define _GNU_SOURCE
#include "container.h"
#include "cgroups.h"
#include "config_parser.h"
#include "console.h"
#include "debug.h"
#include "hooks.h"
#include "mounts.h"
#include "network.h"
#include "process.h"
#include "state.h"
#include "storage.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static BOOL wait_for_runtime(int socket_fd, char expected)
{
    char message = 0;
    return receive_message(socket_fd, &message, 1, NULL) == 1 && message == expected;
}

static BOOL become_container_root(const oci_config *config)
{
    // Needed in a user namespace, where our host ID has no mapping
    if (creates_namespace(config, OCI_NS_USER) &&
        (setgroups(0, NULL) != 0 || setresgid(0, 0, 0) != 0 || setresuid(0, 0, 0) != 0))
    {
        log_errno("becoming root in the user namespace (is ID 0 mapped?)");
        return FALSE;
    }

    // Until execve, keep processes in the container from inspecting us and our host descriptors
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    setsid();
    umask(0);
    return TRUE;
}

/* New namespaces were created together with this process; PID was joined by the runtime */
static BOOL join_namespaces(const oci_config *config)
{
    const oci_linux *linux_config = &config->linux_config;
    for (size_t i = 0; i < linux_config->namespaces_count; i++)
    {
        const oci_namespace *ns = &linux_config->namespaces[i];
        if (ns->path == NULL || ns->type == OCI_NS_PID)
            continue;

        int fd = open(ns->path, O_RDONLY | O_CLOEXEC);
        BOOL ok = fd >= 0 && setns(fd, ns->clone_flag) == 0;
        if (!ok)
            log_errno("joining %s namespace %s", namespace_name(ns->type), ns->path);
        if (fd >= 0)
            close(fd);
        if (!ok)
            return FALSE;
    }

    // Created here because its root is the cgroup of the process that creates it
    if (creates_namespace(config, OCI_NS_CGROUP) && unshare(CLONE_NEWCGROUP) != 0)
    {
        log_errno("creating the cgroup namespace");
        return FALSE;
    }
    return TRUE;
}

static BOOL write_sysctls(const key_value_list *sysctls)
{
    for (size_t i = 0; i < sysctls->count; i++)
    {
        char *path = xasprintf("/proc/sys/%s", sysctls->items[i].key);
        for (char *c = path + strlen("/proc/sys/"); *c != '\0'; c++)
        {
            // Dots separate components; a slash stands for a dot inside one (net/ipv4/conf/eth0.1)
            if (*c == '.')
                *c = '/';
            else if (*c == '/')
                *c = '.';
        }
        BOOL ok = write_file(path, sysctls->items[i].value);
        if (!ok)
            log_errno("setting sysctl %s", sysctls->items[i].key);
        free(path);
        if (!ok)
            return FALSE;
    }
    return TRUE;
}

static BOOL configure_namespaces(const oci_config *config)
{
    if (creates_namespace(config, OCI_NS_NETWORK) && !setup_loopback())
        return FALSE;
    if (config->hostname != NULL && sethostname(config->hostname, strlen(config->hostname)) != 0)
    {
        log_errno("setting the hostname");
        return FALSE;
    }
    if (config->domainname != NULL && setdomainname(config->domainname, strlen(config->domainname)) != 0)
    {
        log_errno("setting the domain name");
        return FALSE;
    }
    return write_sysctls(&config->linux_config.sysctl);
}

static BOOL run_container_hooks(const container_arguments *arguments, const char *stage,
                                const oci_hook_list *hooks, container_status status)
{
    container_state state = {
        .id = (char *)arguments->id,
        .oci_version = arguments->config->oci_version,
        .bundle = arguments->config->bundle_path,
        .status = status,
        .pid = getpid(),
    };
    char *json = state_to_json(&state, &arguments->config->annotations);
    BOOL ok = run_hooks(stage, hooks, json, FALSE);
    free(json);
    return ok;
}

static BOOL setup_environment(const container_arguments *arguments, int *slave_fd)
{
    const oci_config *config = arguments->config;
    int sync = arguments->sync_socket;
    const char *rootfs = config->root.path;

    if (!wait_for_runtime(sync, MESSAGE_MAPPED) || !become_container_root(config) ||
        (!arguments->keep_keyring && !create_session_keyring()))
        return FALSE;
    // The runtime has moved us there by now; a new cgroup namespace would hide the path
    char *cgroup_path = cgroup_path_of(0);
    if (cgroup_path == NULL)
    {
        log_error("cannot determine the container's cgroup");
        return FALSE;
    }
    if (!join_namespaces(config) || !configure_namespaces(config))
        return FALSE;

    // From here on, mounts must not propagate back to the host
    if (mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) != 0)
    {
        log_errno("isolating the mount namespace");
        return FALSE;
    }
    if (arguments->overlay_dir != NULL &&
        (rootfs = mount_overlay(arguments->overlay_dir, rootfs, creates_namespace(config, OCI_NS_USER))) == NULL)
        return FALSE;
    if (!prepare_rootfs(config, rootfs, cgroup_path))
        return FALSE;
    free(cgroup_path);

    if (config->process.terminal)
    {
        int master_fd;
        char message = MESSAGE_TERMINAL;
        if (!setup_console(config, rootfs, &master_fd, slave_fd) ||
            !send_message(sync, &message, 1, master_fd))
            return FALSE;
        close(master_fd);
    }

    char prepared = MESSAGE_PREPARED;
    return send_message(sync, &prepared, 1, -1) &&
           wait_for_runtime(sync, MESSAGE_CONTINUE) &&
           run_container_hooks(arguments, "createContainer", &config->hooks.create_container, STATUS_CREATING) &&
           enter_rootfs(config, rootfs) &&
           // Not left until "start": a caller that collects the output of "create" through a
           // pipe, as containerd does, waits until nobody has the pipe open any more
           (!config->process.terminal || attach_terminal(*slave_fd));
}

_Noreturn void container_main(const container_arguments *arguments)
{
    const oci_config *config = arguments->config;
    const int keep[] = {arguments->sync_socket, arguments->start_socket, log_file_descriptor()};
    int slave_fd = -1;

    // Above all the lock on the state directory, which would otherwise never be released
    close_descriptors_except(keep, 3);
    set_error_socket(arguments->sync_socket, MESSAGE_ERROR);

    int proc_fd = open("/proc", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (!setup_environment(arguments, &slave_fd))
        _exit(EXIT_FAILURE);

    char created = MESSAGE_CREATED;
    send_message(arguments->sync_socket, &created, 1, -1);
    close(arguments->sync_socket);

    // Created. "start" connects, and learns from the closed connection that execve succeeded.
    int connection;
    do
        connection = accept4(arguments->start_socket, NULL, NULL, SOCK_CLOEXEC);
    while (connection < 0 && (errno == EINTR || errno == ECONNABORTED));
    if (connection < 0)
        _exit(EXIT_FAILURE);

    set_error_socket(connection, MESSAGE_HOOK_ERROR);
    if (!run_container_hooks(arguments, "startContainer", &config->hooks.start_container, STATUS_CREATED))
        _exit(EXIT_FAILURE);

    set_error_socket(connection, MESSAGE_ERROR);
    execute_process(&config->process, config->linux_config.has_seccomp ? &config->linux_config.seccomp : NULL,
                    proc_fd, connection);
    _exit(EXIT_FAILURE);
}
