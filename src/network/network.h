#pragma once

#include <sys/types.h>

#include "typedefs.h"

/* Bring up "lo" in the current network namespace */
BOOL setup_loopback(void);

/*
    Connect the container to the host with a veth pair and NAT. Every container gets
    its own /30 subnet, identified by a slot number (10.88.<slot>.0/30).
    Returns the slot to pass to clean_network, or -1 on failure.
*/
int setup_network(pid_t container_pid);

/* Undo setup_network; does nothing if slot is -1 */
void clean_network(int slot);
