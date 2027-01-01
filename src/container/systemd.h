#pragma once

#include <sys/types.h>

#include "config_typedefs.h"

/*
    The systemd cgroup driver (--systemd-cgroup). On a host managed by systemd, only systemd
    may create cgroups at the top of the hierarchy, so the runtime asks it over D-Bus for a
    transient "scope" unit. Docker uses this driver by default on such hosts.
*/

/*
    Split a cgroupsPath of the form "slice:prefix:name" into the slice and the unit name
    "prefix-name.scope". NULL or "" selects a default. Caller frees both strings.
*/
BOOL parse_systemd_path(const char *cgroups_path, const char *id, char **slice, char **unit);

/* Create the scope with 'pid' in it. *cgroup_path receives its cgroup; caller frees. */
BOOL start_scope(const char *slice, const char *unit, pid_t pid, const oci_resources *resources,
                 char **cgroup_path);

/* Tell systemd about new limits; otherwise a "systemctl daemon-reload" would undo them */
BOOL update_scope(const char *unit, const oci_resources *resources);

/* Stop the scope and wait until it is gone. Not an error if it already is. */
void stop_scope(const char *unit);
