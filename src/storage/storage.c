#include "storage.h"
#include "debug.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static BOOL create_layer(const char *overlay_dir, const char *name, mode_t mode, uid_t uid, gid_t gid)
{
    char *path = *name != '\0' ? xasprintf("%s/%s", overlay_dir, name) : xstrdup(overlay_dir);
    BOOL ok = mkdir(path, mode) == 0 && chmod(path, mode) == 0 && chown(path, uid, gid) == 0;
    if (!ok)
        log_errno("creating %s", path);
    free(path);
    return ok;
}

BOOL prepare_overlay(const char *overlay_dir, const char *rootfs_path, uid_t uid, gid_t gid)
{
    struct stat info;

    // These characters are separators in the overlay mount options
    if (strpbrk(rootfs_path, ":,\\") != NULL || strpbrk(overlay_dir, ":,\\") != NULL)
    {
        log_error("--ephemeral does not support paths containing ':', ',' or '\\'");
        return FALSE;
    }
    if (stat(rootfs_path, &info) != 0)
    {
        log_errno("%s", rootfs_path);
        return FALSE;
    }

    // The container's "/" takes its mode from the upper layer
    return create_layer(overlay_dir, "", 0700, uid, gid) &&
           create_layer(overlay_dir, "upper", info.st_mode & 07777, uid, gid) &&
           create_layer(overlay_dir, "work", 0700, uid, gid) &&
           create_layer(overlay_dir, "merged", 0700, uid, gid);
}

char *mount_overlay(const char *overlay_dir, const char *rootfs_path, BOOL in_user_namespace)
{
    char *merged = xasprintf("%s/merged", overlay_dir);
    // Overlay metadata lives in trusted.* attributes, which only the host's root may write
    char *options = xasprintf("lowerdir=%s,upperdir=%s/upper,workdir=%s/work%s", rootfs_path,
                              overlay_dir, overlay_dir, in_user_namespace ? ",userxattr" : "");

    if (mount("overlay", merged, "overlay", 0, options) != 0)
    {
        log_errno("mounting the overlay on %s", merged);
        free(merged);
        merged = NULL;
    }
    free(options);
    return merged;
}
