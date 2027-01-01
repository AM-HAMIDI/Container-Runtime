#define _GNU_SOURCE
#include "mounts.h"
#include "config_parser.h"
#include "console.h"
#include "debug.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* ====================== Path handling ======================

   The image may contain symlinks that point outside of the rootfs. Every path in
   the container is therefore opened with RESOLVE_IN_ROOT, and mounts go to the
   resulting descriptor (through /proc/self/fd) instead of to a path. */

typedef struct
{
    char path[32];
} fd_path;

static fd_path path_of_fd(int fd)
{
    fd_path result;
    snprintf(result.path, sizeof(result.path), "/proc/self/fd/%d", fd);
    return result;
}

static int open_in_root(int root_fd, const char *path, uint64_t flags)
{
    struct open_how how = {.flags = flags | O_CLOEXEC, .resolve = RESOLVE_IN_ROOT};
    int fd;
    do
        fd = (int)syscall(SYS_openat2, root_fd, *path != '\0' ? path : ".", &how, sizeof(how));
    while (fd < 0 && (errno == EAGAIN || errno == EINTR));
    return fd;
}

static int open_rootfs(const char *rootfs_path)
{
    int fd = open(rootfs_path, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        log_errno("opening the rootfs %s", rootfs_path);
    return fd;
}

/* Open 'path' inside the rootfs, creating missing directories (and the file, unless is_directory) */
static int open_or_create(int root_fd, const char *path, BOOL is_directory)
{
    char *copy = xstrdup(path);
    char *cursor = copy;
    int current = open_in_root(root_fd, ".", O_PATH);

    while (current >= 0)
    {
        cursor += strspn(cursor, "/");
        if (*cursor == '\0')
            break;
        char *component = cursor;
        cursor += strcspn(cursor, "/");
        BOOL last = cursor[strspn(cursor, "/")] == '\0';
        char separator = *cursor;
        *cursor = '\0';

        int next = open_in_root(root_fd, copy, O_PATH);
        if (next < 0 && errno == ENOENT)
        {
            int result;
            if (last && !is_directory)
                result = mknodat(current, component, S_IFREG | 0644, 0);
            else
                result = mkdirat(current, component, 0755);
            if (result == 0 || errno == EEXIST)
                next = open_in_root(root_fd, copy, O_PATH);
        }

        int saved_errno = errno;
        close(current);
        errno = saved_errno;
        current = next;
        *cursor = separator;
    }

    if (current < 0)
        log_errno("opening %s in the container", path);
    free(copy);
    return current;
}

/* Flags a mount already has. In a user namespace the kernel refuses to drop some of them. */
static unsigned long current_mount_flags(int fd)
{
    static const struct
    {
        unsigned long statfs_flag, mount_flag;
    } table[] = {
        {ST_RDONLY, MS_RDONLY}, {ST_NOSUID, MS_NOSUID}, {ST_NODEV, MS_NODEV}, {ST_NOEXEC, MS_NOEXEC},
        {ST_NOATIME, MS_NOATIME}, {ST_NODIRATIME, MS_NODIRATIME}, {ST_RELATIME, MS_RELATIME},
    };
    struct statfs info;
    unsigned long flags = 0;

    if (fstatfs(fd, &info) != 0)
        return 0;
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
    {
        if ((unsigned long)info.f_flags & table[i].statfs_flag)
            flags |= table[i].mount_flag;
    }
    return flags;
}

static BOOL make_read_only(const char *path)
{
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0)
        return FALSE;
    unsigned long flags = current_mount_flags(fd) | MS_RDONLY;
    close(fd);
    return mount(NULL, path, NULL, MS_BIND | MS_REMOUNT | flags, NULL) == 0;
}

/* ====================== config.mounts ====================== */

typedef struct
{
    unsigned long flags;
    unsigned long propagation;
    BOOL has_bind_flags;    /* a bind mount needs a second call to apply its flags */
    uint64_t recursive_set, recursive_clear;    /* for mount_setattr(2) */
    char *data;             /* filesystem specific options */
} mount_options;

static const struct
{
    const char *name;
    unsigned long set, clear;
} flag_options[] = {
    {"defaults", 0, 0},
    {"ro", MS_RDONLY, 0}, {"rw", 0, MS_RDONLY},
    {"nosuid", MS_NOSUID, 0}, {"suid", 0, MS_NOSUID},
    {"nodev", MS_NODEV, 0}, {"dev", 0, MS_NODEV},
    {"noexec", MS_NOEXEC, 0}, {"exec", 0, MS_NOEXEC},
    {"sync", MS_SYNCHRONOUS, 0}, {"async", 0, MS_SYNCHRONOUS},
    {"dirsync", MS_DIRSYNC, 0},
    {"noatime", MS_NOATIME, 0}, {"atime", 0, MS_NOATIME},
    {"nodiratime", MS_NODIRATIME, 0}, {"diratime", 0, MS_NODIRATIME},
    {"relatime", MS_RELATIME, 0}, {"norelatime", 0, MS_RELATIME},
    {"strictatime", MS_STRICTATIME, 0}, {"nostrictatime", 0, MS_STRICTATIME},
    {"iversion", MS_I_VERSION, 0}, {"noiversion", 0, MS_I_VERSION},
    {"lazytime", MS_LAZYTIME, 0}, {"nolazytime", 0, MS_LAZYTIME},
    {"silent", MS_SILENT, 0}, {"loud", 0, MS_SILENT},
    {"nosymfollow", MS_NOSYMFOLLOW, 0}, {"symfollow", 0, MS_NOSYMFOLLOW},
    {"remount", MS_REMOUNT, 0},
    {"bind", MS_BIND, 0}, {"rbind", MS_BIND | MS_REC, 0},
};
static const struct
{
    const char *name;
    unsigned long flags;
} propagation_options[] = {
    {"private", MS_PRIVATE}, {"rprivate", MS_PRIVATE | MS_REC},
    {"shared", MS_SHARED}, {"rshared", MS_SHARED | MS_REC},
    {"slave", MS_SLAVE}, {"rslave", MS_SLAVE | MS_REC},
    {"unbindable", MS_UNBINDABLE}, {"runbindable", MS_UNBINDABLE | MS_REC},
};
/* Unlike the others, these also apply to the mounts below a recursive bind mount */
static const struct
{
    const char *name;
    uint64_t set, clear;
} recursive_options[] = {
    {"rro", MOUNT_ATTR_RDONLY, 0}, {"rrw", 0, MOUNT_ATTR_RDONLY},
    {"rnosuid", MOUNT_ATTR_NOSUID, 0}, {"rsuid", 0, MOUNT_ATTR_NOSUID},
    {"rnodev", MOUNT_ATTR_NODEV, 0}, {"rdev", 0, MOUNT_ATTR_NODEV},
    {"rnoexec", MOUNT_ATTR_NOEXEC, 0}, {"rexec", 0, MOUNT_ATTR_NOEXEC},
    {"rnodiratime", MOUNT_ATTR_NODIRATIME, 0}, {"rdiratime", 0, MOUNT_ATTR_NODIRATIME},
    {"rnosymfollow", MOUNT_ATTR_NOSYMFOLLOW, 0}, {"rsymfollow", 0, MOUNT_ATTR_NOSYMFOLLOW},
};
#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

const char *mount_option_name(size_t index)
{
    if (index < COUNT(flag_options))
        return flag_options[index].name;
    index -= COUNT(flag_options);
    if (index < COUNT(propagation_options))
        return propagation_options[index].name;
    index -= COUNT(propagation_options);
    return index < COUNT(recursive_options) ? recursive_options[index].name : NULL;
}

static BOOL parse_mount_options(const oci_mount *mount, mount_options *out)
{
    static const char *const unsupported[] = {
        "idmap", "ridmap", "tmpcopyup", "rnoatime", "ratime", "rrelatime", "rnorelatime",
        "rstrictatime", "rnostrictatime",
    };

    memset(out, 0, sizeof(*out));
    out->data = xstrdup("");
    if (mount->type != NULL && strcmp(mount->type, "bind") == 0)
        out->flags |= MS_BIND;

    for (size_t i = 0; i < mount->options.count; i++)
    {
        const char *option = mount->options.items[i];
        BOOL known = FALSE;

        for (size_t j = 0; j < sizeof(unsupported) / sizeof(unsupported[0]); j++)
        {
            if (strcmp(option, unsupported[j]) == 0)
            {
                log_error("mount option '%s' (on %s) is not supported", option, mount->destination);
                return FALSE;
            }
        }
        for (size_t j = 0; j < COUNT(flag_options) && !known; j++)
        {
            if (strcmp(option, flag_options[j].name) != 0)
                continue;
            known = TRUE;
            out->flags = (out->flags & ~flag_options[j].clear) | flag_options[j].set;
            out->has_bind_flags |= ((flag_options[j].set | flag_options[j].clear) & ~(MS_BIND | MS_REC | MS_REMOUNT)) != 0;
        }
        for (size_t j = 0; j < COUNT(propagation_options) && !known; j++)
        {
            if (strcmp(option, propagation_options[j].name) != 0)
                continue;
            known = TRUE;
            out->propagation = propagation_options[j].flags;
        }
        for (size_t j = 0; j < COUNT(recursive_options) && !known; j++)
        {
            if (strcmp(option, recursive_options[j].name) != 0)
                continue;
            known = TRUE;
            out->recursive_set = (out->recursive_set & ~recursive_options[j].clear) | recursive_options[j].set;
            out->recursive_clear = (out->recursive_clear & ~recursive_options[j].set) | recursive_options[j].clear;
        }
        if (!known)
        {
            char *data = *out->data != '\0' ? xasprintf("%s,%s", out->data, option) : xstrdup(option);
            free(out->data);
            out->data = data;
        }
    }
    return TRUE;
}

static BOOL is_directory(const char *path, BOOL *result)
{
    struct stat info;
    if (stat(path, &info) != 0)
        return FALSE;
    *result = S_ISDIR(info.st_mode);
    return TRUE;
}

static BOOL bind_flags_remount(const char *target, int target_fd, unsigned long flags)
{
    flags = MS_BIND | MS_REMOUNT | (flags & ~MS_REC);
    if (mount(NULL, target, NULL, flags, NULL) == 0)
        return TRUE;
    return errno == EPERM && mount(NULL, target, NULL, flags | current_mount_flags(target_fd), NULL) == 0;
}

static BOOL apply_recursive_options(int target_fd, const mount_options *options)
{
    struct mount_attr attributes = {.attr_set = options->recursive_set, .attr_clr = options->recursive_clear};
    return (options->recursive_set | options->recursive_clear) == 0 ||
           mount_setattr(target_fd, "", AT_EMPTY_PATH | AT_RECURSIVE, &attributes, sizeof(attributes)) == 0;
}

static BOOL perform_mount(const oci_mount *entry, const mount_options *options, int root_fd,
                          const char *source, const char *type, unsigned long flags)
{
    BOOL directory = TRUE;
    if (flags & MS_BIND && !(flags & MS_REMOUNT) && !is_directory(source, &directory))
    {
        log_errno("bind mount source %s", source);
        return FALSE;
    }

    int target_fd = open_or_create(root_fd, entry->destination, directory);
    if (target_fd < 0)
        return FALSE;

    unsigned long first_flags = flags & MS_BIND && !(flags & MS_REMOUNT) ? flags & (MS_BIND | MS_REC) : flags;
    BOOL ok = mount(source, path_of_fd(target_fd).path, type, first_flags, options->data) == 0;
    close(target_fd);
    if (!ok)
    {
        log_errno("mounting %s on %s", type != NULL ? type : source, entry->destination);
        return FALSE;
    }

    BOOL needs_remount = first_flags != flags && options->has_bind_flags;
    if (!needs_remount && options->propagation == 0 && (options->recursive_set | options->recursive_clear) == 0)
        return TRUE;

    // Look the path up again to reach the new mount instead of what it covers
    target_fd = open_in_root(root_fd, entry->destination, O_PATH);
    fd_path target = path_of_fd(target_fd);
    ok = target_fd >= 0 &&
         (!needs_remount || bind_flags_remount(target.path, target_fd, flags)) &&
         apply_recursive_options(target_fd, options) &&
         (options->propagation == 0 || mount(NULL, target.path, NULL, options->propagation, NULL) == 0);
    if (!ok)
        log_errno("applying the options of mount %s", entry->destination);
    if (target_fd >= 0)
        close(target_fd);
    return ok;
}

/* Returns FALSE if the mount failed. Read-only on /dev is delayed until the devices exist. */
static BOOL mount_entry(const oci_config *config, const oci_mount *entry, int root_fd,
                        const char *cgroup_path, BOOL *read_only_dev)
{
    mount_options options;
    char *source = NULL;
    const char *type = entry->type;
    BOOL ok = FALSE;

    if (!parse_mount_options(entry, &options))
        goto out;

    unsigned long flags = options.flags;
    if (flags & MS_BIND)
    {
        if (entry->source == NULL && !(flags & MS_REMOUNT))
        {
            log_error("bind mount on %s has no source", entry->destination);
            goto out;
        }
        if (entry->source != NULL)
            source = entry->source[0] == '/' ? xstrdup(entry->source)
                                             : xasprintf("%s/%s", config->bundle_path, entry->source);
        type = NULL;
    }
    else if (type != NULL && strcmp(type, "cgroup") == 0)
    {
        // The runtime only supports cgroup v2, whatever version the config was written for
        type = "cgroup2";
        source = xstrdup("cgroup2");
        if (find_namespace(config, OCI_NS_CGROUP) == NULL)
        {
            // A new cgroup2 mount would show the whole host hierarchy
            free(source);
            source = xasprintf("/sys/fs/cgroup%s", cgroup_path);
            flags |= MS_BIND;
            options.has_bind_flags = TRUE;
            type = NULL;
        }
    }
    else
        source = xstrdup(entry->source != NULL ? entry->source : type != NULL ? type : "none");

    if (!(flags & (MS_BIND | MS_REMOUNT)) && type == NULL)
    {
        log_error("mount on %s has no type", entry->destination);
        goto out;
    }

    if (strcmp(entry->destination, "/dev") == 0 && flags & MS_RDONLY && !(flags & MS_BIND))
    {
        *read_only_dev = TRUE;
        flags &= ~(unsigned long)MS_RDONLY;
    }
    ok = perform_mount(entry, &options, root_fd, source, type, flags);

out:
    free(source);
    free(options.data);
    return ok;
}

/* ====================== devices ====================== */

static mode_t device_mode(char type)
{
    return type == 'b' ? S_IFBLK : type == 'p' ? S_IFIFO : S_IFCHR;
}

/* Device nodes cannot be created in a user namespace; use the host's instead */
static BOOL bind_host_device(int root_fd, const oci_device *device)
{
    int fd = open_or_create(root_fd, device->path, FALSE);
    if (fd < 0)
        return FALSE;
    BOOL ok = mount(device->path, path_of_fd(fd).path, NULL, MS_BIND, NULL) == 0;
    if (!ok)
        log_errno("binding host device %s", device->path);
    close(fd);
    return ok;
}

static BOOL create_device(int root_fd, const oci_device *device)
{
    struct stat info;
    mode_t type = device_mode(device->type);
    dev_t number = device->type == 'p' ? 0 : makedev((unsigned)device->major, (unsigned)device->minor);

    const char *name = strrchr(device->path, '/') + 1;
    char *parent = strndup(device->path, (size_t)(name - device->path));
    int parent_fd = open_or_create(root_fd, parent != NULL ? parent : "/", TRUE);
    free(parent);
    if (parent_fd < 0)
        return FALSE;

    BOOL ok = TRUE;
    if (fstatat(parent_fd, name, &info, AT_SYMLINK_NOFOLLOW) == 0)
    {
        if ((info.st_mode & S_IFMT) != type || (device->type != 'p' && info.st_rdev != number))
        {
            log_error("%s already exists in the container and is not the requested device", device->path);
            ok = FALSE;
        }
    }
    else if (mknodat(parent_fd, name, type | 0600, number) != 0)
    {
        if (errno == EPERM)
            ok = bind_host_device(root_fd, device);
        else
        {
            log_errno("creating device %s", device->path);
            ok = FALSE;
        }
    }
    else
    {
        mode_t mode = device->file_mode.is_set ? (mode_t)(device->file_mode.value & 07777) : 0666;
        uid_t uid = device->uid.is_set ? (uid_t)device->uid.value : 0;
        gid_t gid = device->gid.is_set ? (gid_t)device->gid.value : 0;
        ok = fchownat(parent_fd, name, uid, gid, AT_SYMLINK_NOFOLLOW) == 0 && fchmodat(parent_fd, name, mode, 0) == 0;
        if (!ok)
            log_errno("setting the owner and mode of %s", device->path);
    }
    close(parent_fd);
    return ok;
}

static BOOL is_configured_device(const oci_config *config, const char *path)
{
    for (size_t i = 0; i < config->linux_config.devices_count; i++)
    {
        if (strcmp(config->linux_config.devices[i].path, path) == 0)
            return TRUE;
    }
    return FALSE;
}

static BOOL is_mounted(const oci_config *config, const char *path)
{
    for (size_t i = 0; i < config->mounts_count; i++)
    {
        if (strcmp(config->mounts[i].destination, path) == 0)
            return TRUE;
    }
    return FALSE;
}

/* A bind-mounted /dev belongs to the host and must not be changed */
static BOOL has_host_dev(const oci_config *config)
{
    for (size_t i = 0; i < config->mounts_count; i++)
    {
        const oci_mount *mount = &config->mounts[i];
        if (strcmp(mount->destination, "/dev") != 0)
            continue;
        if (mount->type != NULL && strcmp(mount->type, "bind") == 0)
            return TRUE;
        for (size_t j = 0; j < mount->options.count; j++)
        {
            if (strcmp(mount->options.items[j], "bind") == 0 || strcmp(mount->options.items[j], "rbind") == 0)
                return TRUE;
        }
    }
    return FALSE;
}

/* The devices and links that the spec requires in every container */
static BOOL create_default_devices(const oci_config *config, int root_fd)
{
    static const oci_device devices[] = {
        {.path = "/dev/null", .type = 'c', .major = 1, .minor = 3},
        {.path = "/dev/zero", .type = 'c', .major = 1, .minor = 5},
        {.path = "/dev/full", .type = 'c', .major = 1, .minor = 7},
        {.path = "/dev/random", .type = 'c', .major = 1, .minor = 8},
        {.path = "/dev/urandom", .type = 'c', .major = 1, .minor = 9},
        {.path = "/dev/tty", .type = 'c', .major = 5, .minor = 0},
    };
    static const char *const links[][2] = {
        {"/proc/self/fd", "fd"}, {"/proc/self/fd/0", "stdin"}, {"/proc/self/fd/1", "stdout"},
        {"/proc/self/fd/2", "stderr"}, {"pts/ptmx", "ptmx"},
    };

    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
    {
        if (!is_configured_device(config, devices[i].path) && !is_mounted(config, devices[i].path) &&
            !create_device(root_fd, &devices[i]))
            return FALSE;
    }

    int dev_fd = open_or_create(root_fd, "/dev", TRUE);
    if (dev_fd < 0)
        return FALSE;
    BOOL ok = TRUE;
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]) && ok; i++)
    {
        if (symlinkat(links[i][0], dev_fd, links[i][1]) != 0 && errno != EEXIST)
        {
            log_errno("creating /dev/%s", links[i][1]);
            ok = FALSE;
        }
    }
    close(dev_fd);
    return ok;
}

/* ====================== masked and read-only paths ====================== */

/* Opens a path to restrict. Paths that do not exist in the container need no restriction. */
static BOOL open_restricted(int root_fd, const char *path, int *fd)
{
    *fd = open_in_root(root_fd, path, O_PATH);
    if (*fd >= 0 || errno == ENOENT || errno == ENOTDIR)
        return TRUE;
    log_errno("opening %s in the container", path);
    return FALSE;
}

static BOOL mask_path(int root_fd, const char *path)
{
    struct stat info;
    int fd;
    if (!open_restricted(root_fd, path, &fd))
        return FALSE;
    if (fd < 0)
        return TRUE;

    // /dev/null is the host's: this runs before pivot_root
    fd_path target = path_of_fd(fd);
    BOOL ok = fstat(fd, &info) == 0 &&
              (S_ISDIR(info.st_mode) ? mount("tmpfs", target.path, "tmpfs", MS_RDONLY, "mode=0555")
                                     : mount("/dev/null", target.path, NULL, MS_BIND, NULL)) == 0;
    if (!ok)
        log_errno("masking %s", path);
    close(fd);
    return ok;
}

static BOOL protect_path(int root_fd, const char *path)
{
    int fd;
    if (!open_restricted(root_fd, path, &fd))
        return FALSE;
    if (fd < 0)
        return TRUE;

    fd_path target = path_of_fd(fd);
    BOOL ok = mount(target.path, target.path, NULL, MS_BIND | MS_REC, NULL) == 0;
    close(fd);
    if (ok)
    {
        // Look the path up again to reach the new bind mount
        fd = open_in_root(root_fd, path, O_PATH);
        ok = fd >= 0 && make_read_only(path_of_fd(fd).path);
        if (fd >= 0)
            close(fd);
    }
    if (!ok)
        log_errno("making %s read-only", path);
    return ok;
}

/* ====================== public functions ====================== */

static BOOL populate_rootfs(const oci_config *config, int root_fd, const char *cgroup_path)
{
    const oci_linux *linux_config = &config->linux_config;
    BOOL read_only_dev = FALSE;

    for (size_t i = 0; i < config->mounts_count; i++)
    {
        if (!mount_entry(config, &config->mounts[i], root_fd, cgroup_path, &read_only_dev))
            return FALSE;
    }

    if (!has_host_dev(config) && !create_default_devices(config, root_fd))
        return FALSE;
    for (size_t i = 0; i < linux_config->devices_count; i++)
    {
        // Always the link to the container's own devpts, never the host's device. Docker lists
        // it for privileged containers if the host has a device there.
        if (strcmp(linux_config->devices[i].path, "/dev/ptmx") == 0 && !has_host_dev(config))
            continue;
        if (!create_device(root_fd, &linux_config->devices[i]))
            return FALSE;
    }
    if (config->process.terminal)
    {
        // Mount point for setup_console, while /dev is still writable
        int console_fd = open_or_create(root_fd, "/dev/console", FALSE);
        if (console_fd < 0)
            return FALSE;
        close(console_fd);
    }
    if (read_only_dev)
    {
        int dev_fd = open_in_root(root_fd, "/dev", O_PATH);
        BOOL ok = dev_fd >= 0 && make_read_only(path_of_fd(dev_fd).path);
        if (!ok)
            log_errno("making /dev read-only");
        if (dev_fd >= 0)
            close(dev_fd);
        if (!ok)
            return FALSE;
    }

    for (size_t i = 0; i < linux_config->readonly_paths.count; i++)
    {
        if (!protect_path(root_fd, linux_config->readonly_paths.items[i]))
            return FALSE;
    }
    for (size_t i = 0; i < linux_config->masked_paths.count; i++)
    {
        if (!mask_path(root_fd, linux_config->masked_paths.items[i]))
            return FALSE;
    }
    return TRUE;
}

BOOL prepare_rootfs(const oci_config *config, const char *rootfs_path, const char *cgroup_path)
{
    // pivot_root needs the new root to be a mount point
    if (mount(rootfs_path, rootfs_path, NULL, MS_BIND | MS_REC, NULL) != 0)
    {
        log_errno("bind mounting the rootfs %s", rootfs_path);
        return FALSE;
    }

    int root_fd = open_rootfs(rootfs_path);
    if (root_fd < 0)
        return FALSE;
    BOOL ok = populate_rootfs(config, root_fd, cgroup_path);
    close(root_fd);
    return ok;
}

BOOL setup_console(const oci_config *config, const char *rootfs_path, int *master_fd, int *slave_fd)
{
    char slave_path[32];
    int root_fd = open_rootfs(rootfs_path);
    if (root_fd < 0)
        return FALSE;

    *slave_fd = -1;
    *master_fd = open_in_root(root_fd, "/dev/pts/ptmx", O_RDWR | O_NOCTTY);
    if (*master_fd < 0)
        log_errno("process.terminal needs a devpts mount on /dev/pts");
    BOOL ok = *master_fd >= 0 && open_terminal(*master_fd, &config->process.console_size, slave_fd);

    if (ok)
    {
        int number = -1;
        ioctl(*master_fd, TIOCGPTN, &number);
        snprintf(slave_path, sizeof(slave_path), "/dev/pts/%d", number);
        int source_fd = open_in_root(root_fd, slave_path, O_PATH);
        int target_fd = open_in_root(root_fd, "/dev/console", O_PATH);

        ok = source_fd >= 0 && target_fd >= 0 &&
             fchown(*slave_fd, config->process.user.uid, (gid_t)-1) == 0 &&
             mount(path_of_fd(source_fd).path, path_of_fd(target_fd).path, NULL, MS_BIND, NULL) == 0;
        if (!ok)
            log_errno("setting up /dev/console");
        if (source_fd >= 0)
            close(source_fd);
        if (target_fd >= 0)
            close(target_fd);
    }
    close(root_fd);
    return ok;
}

BOOL enter_rootfs(const oci_config *config, const char *rootfs_path)
{
    const char *propagation = config->linux_config.rootfs_propagation;
    unsigned long flags = 0;

    // pivot_root(".", ".") stacks the old root on top of the new one, where it can be detached
    if (chdir(rootfs_path) != 0 || syscall(SYS_pivot_root, ".", ".") != 0 ||
        umount2(".", MNT_DETACH) != 0 || chdir("/") != 0)
    {
        log_errno("switching to the container's root filesystem");
        return FALSE;
    }

    if (config->root.readonly && !make_read_only("/"))
    {
        log_errno("making the root filesystem read-only");
        return FALSE;
    }

    if (propagation != NULL)
        flags = strcmp(propagation, "private") == 0   ? MS_PRIVATE
              : strcmp(propagation, "shared") == 0     ? MS_SHARED
              : strcmp(propagation, "unbindable") == 0 ? MS_UNBINDABLE
                                                       : 0;    // "slave" is what we already have
    if (flags != 0 && mount(NULL, "/", NULL, flags | MS_REC, NULL) != 0)
    {
        log_errno("setting linux.rootfsPropagation");
        return FALSE;
    }
    return TRUE;
}
