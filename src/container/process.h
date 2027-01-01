#pragma once

#include <sys/types.h>

#include "config_typedefs.h"

/* Close every descriptor above stderr except the given ones (-1 entries are ignored) */
void close_descriptors_except(const int *keep, size_t count);

/* fork() with extra clone flags; cgroup_fd >= 0 starts the child in that cgroup */
pid_t fork_with_flags(uint64_t flags, int cgroup_fd);

/*
    Turn the calling process into the user's program: limits, credentials, capabilities,
    seccomp, then execve. Only returns on failure, after logging an error.

    proc_fd is a descriptor of the host's /proc; error_fd (the error socket) stays open
    until execve succeeds. All other descriptors above stderr are closed.
*/
void execute_process(const oci_process *process, const oci_seccomp *seccomp, int proc_fd, int error_fd);
