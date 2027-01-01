#pragma once

#include <sys/types.h>

#include "typedefs.h"

/*
    Ephemeral storage: an overlay whose writable layer lives in the container's state
    directory, so the bundle's rootfs is never modified (--ephemeral option).
*/

/* Create the directories on the host side, owned by the container's root user */
BOOL prepare_overlay(const char *overlay_dir, const char *rootfs_path, uid_t uid, gid_t gid);

/* Mount it, from inside the container's mount namespace. Returns the merged path; caller frees. */
char *mount_overlay(const char *overlay_dir, const char *rootfs_path, BOOL in_user_namespace);
