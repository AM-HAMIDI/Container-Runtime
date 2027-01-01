#pragma once

#include <sys/types.h>

#include "config_typedefs.h"

/* Path below /sys/fs/cgroup for a container, from linux.cgroupsPath or the default. Caller frees. */
char *cgroup_path_for(const char *cgroups_path, const char *container_id);

/*
    Create the cgroup and apply linux.resources. Returns an O_DIRECTORY descriptor of
    the cgroup, or -1 (leaving nothing behind) on failure.
*/
int setup_cgroup(const char *cgroup_path, const oci_resources *resources);

/* Move an existing process into the cgroup */
BOOL join_cgroup(const char *cgroup_path, pid_t pid);

/* Kill whatever still runs in the cgroup and remove it */
BOOL clean_cgroup(const char *cgroup_path);
