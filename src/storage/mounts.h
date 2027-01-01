#pragma once

#include "config_typedefs.h"

/*
    Build the container's filesystem below rootfs_path: config mounts, devices, masked
    and read-only paths. Runs in the container's namespaces, before pivot_root, while the
    host's /proc is still visible. 'cgroup_path' is the container's cgroup on the host.
*/
BOOL prepare_rootfs(const oci_config *config, const char *rootfs_path, const char *cgroup_path);

/*
    Allocate the container's terminal and bind it to /dev/console.
    Must run after prepare_rootfs.
*/
BOOL setup_console(const oci_config *config, const char *rootfs_path, int *master_fd, int *slave_fd);

/* Make rootfs_path the root of this mount namespace and detach the host's filesystem */
BOOL enter_rootfs(const oci_config *config, const char *rootfs_path);

/* Mount options with a meaning of their own, for index 0, 1, ...; NULL after the last one */
const char *mount_option_name(size_t index);
