#pragma once

#include <sys/types.h>

#include "config_typedefs.h"

/* Open a new pseudo-terminal from an open ptmx device; FALSE on failure */
BOOL open_terminal(int ptmx_fd, const oci_console_size *size, int *slave_fd);

/* Make the terminal the controlling terminal and stdin/stdout/stderr of this process */
BOOL attach_terminal(int slave_fd);

/* Send the terminal master to the unix socket at 'path' (the --console-socket option) */
BOOL send_terminal(const char *path, int master_fd);

/*
    Wait for a child process while forwarding signals to it and, if master_fd >= 0,
    relaying the terminal. Takes ownership of master_fd. Returns its exit code.
*/
int supervise(pid_t pid, int master_fd);
