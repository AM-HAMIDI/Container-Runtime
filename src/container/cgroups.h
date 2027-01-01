#pragma once

#include <sys/types.h>

#include "config_typedefs.h"

/* All paths are relative to /sys/fs/cgroup */

/* Path for a container, from linux.cgroupsPath or the default. Caller frees. */
char *cgroup_path_for(const char *cgroups_path, const char *container_id);

/*
    Create the cgroup and apply linux.resources. Returns an O_DIRECTORY descriptor of
    the cgroup, or -1 (leaving nothing behind) on failure.
*/
int setup_cgroup(const char *cgroup_path, const oci_resources *resources);

/*
    The spec's swap limit includes memory, so it cannot be applied on its own. If an update
    gives no memory limit, fill in the one in effect.
*/
BOOL complete_swap_limit(const char *cgroup_path, oci_memory *memory);

/* Apply linux.resources to an existing cgroup, except for the device rules */
BOOL update_cgroup(const char *cgroup_path, const oci_resources *resources);

/* Same for a cgroup that systemd has just created; includes the device rules */
BOOL configure_cgroup(const char *cgroup_path, const oci_resources *resources);

/* The cgroup of a process (0 = the caller); NULL if it cannot be determined. Caller frees. */
char *cgroup_path_of(pid_t pid);

/* Move the calling process into a container's cgroup. init_pid is the container's process. */
BOOL join_cgroup(const char *cgroup_path, pid_t init_pid);

/* Suspend or resume all processes and wait until that has happened */
BOOL freeze_cgroup(const char *cgroup_path, BOOL frozen);
BOOL is_cgroup_frozen(const char *cgroup_path);

/* The processes in the cgroup and those below it. Caller frees *pids. */
BOOL list_cgroup_processes(const char *cgroup_path, pid_t **pids, size_t *count);

/* Send a signal to all processes in the cgroup and those below it */
BOOL signal_cgroup(const char *cgroup_path, int signal_number);

/* Conversions from the cgroup v1 ranges used by the spec */
uint64_t cpu_weight_from_shares(uint64_t shares);
uint64_t io_weight_from_blkio(uint64_t weight);

/* Kill whatever still runs in the cgroup and remove it */
BOOL clean_cgroup(const char *cgroup_path);
