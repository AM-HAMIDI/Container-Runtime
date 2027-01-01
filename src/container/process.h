#pragma once

#include <sys/types.h>

#include "config_typedefs.h"

/*
    Pass 'count' extra descriptors, starting with 3, on to the program (--preserve-fds and
    LISTEN_FDS). Returns FALSE after logging an error if one of them is not open.
*/
BOOL preserve_descriptors(unsigned int count);

/* Leave the caller's session keyring, so that the container cannot use its keys */
BOOL create_session_keyring(void);

/* Close every descriptor above stderr except preserved and the given ones (-1 entries are ignored) */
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
