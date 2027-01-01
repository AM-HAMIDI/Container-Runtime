#define _GNU_SOURCE
#include "cgroups.h"
#include "debug.h"
#include "device_filter.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#define CGROUP_ROOT "/sys/fs/cgroup"
#define CGROUP_DEFAULT_PARENT "/container-runtime"
#define CGROUP_PERMISSION 0755
#define CGROUP_REMOVE_ATTEMPTS 500

static BOOL write_cgroup_file(const char *directory, const char *file, const char *value)
{
    char *path = xasprintf("%s/%s", directory, file);
    BOOL ok = write_file(path, value);
    if (!ok)
        log_errno("writing '%s' to %s", value, path);
    free(path);
    return ok;
}

/* -1 means "unlimited" in the OCI config and is spelled "max" in cgroup v2 */
static BOOL write_limit(const char *directory, const char *file, int64_t value)
{
    char text[32] = "max";
    if (value >= 0)
        snprintf(text, sizeof(text), "%" PRId64, value);
    return write_cgroup_file(directory, file, text);
}

char *cgroup_path_for(const char *cgroups_path, const char *container_id)
{
    if (cgroups_path == NULL || *cgroups_path == '\0')
        return xasprintf("%s/%s", CGROUP_DEFAULT_PARENT, container_id);
    if (cgroups_path[0] == '/')
        return xstrdup(cgroups_path);
    return xasprintf("%s/%s", CGROUP_DEFAULT_PARENT, cgroups_path);
}

/* A controller's files only exist in a cgroup if its parent has enabled the controller */
static void enable_controllers(const char *directory, const oci_resources *resources)
{
    const struct
    {
        const char *name;
        BOOL needed;
    } controllers[] = {
        {"memory", resources->memory.limit.is_set || resources->memory.reservation.is_set || resources->memory.swap.is_set},
        {"cpu", resources->cpu.shares.is_set || resources->cpu.quota.is_set || resources->cpu.period.is_set},
        {"cpuset", resources->cpu.cpus != NULL || resources->cpu.mems != NULL},
        {"pids", resources->pids.limit.is_set},
        {"io", resources->block_io.weight.is_set},
    };
    char *path = xasprintf("%s/cgroup.subtree_control", directory);

    for (size_t i = 0; i < sizeof(controllers) / sizeof(controllers[0]); i++)
    {
        char value[32];
        BOOL needed = controllers[i].needed;
        for (size_t j = 0; j < resources->unified.count; j++)
        {
            size_t length = strlen(controllers[i].name);
            const char *key = resources->unified.items[j].key;
            needed |= strncmp(key, controllers[i].name, length) == 0 && key[length] == '.';
        }

        // Not fatal by itself: writing the limit reports the real problem
        snprintf(value, sizeof(value), "+%s", controllers[i].name);
        if (needed && !write_file(path, value))
            log_debug("enabling the %s controller in %s: %s", controllers[i].name, directory, strerror(errno));
    }
    free(path);
}

/* Create every missing parent; the last component itself must not exist yet */
static BOOL create_cgroup_directory(char *path, const oci_resources *resources)
{
    char *cursor = path + strlen(CGROUP_ROOT);
    enable_controllers(CGROUP_ROOT, resources);

    while (TRUE)
    {
        while (*cursor == '/')
            cursor++;
        cursor += strcspn(cursor, "/");
        BOOL last = cursor[strspn(cursor, "/")] == '\0';
        char separator = *cursor;

        *cursor = '\0';
        if (mkdir(path, CGROUP_PERMISSION) != 0 && (last || errno != EEXIST))
        {
            log_errno("creating cgroup %s", path);
            return FALSE;
        }
        if (last)
            return TRUE;
        enable_controllers(path, resources);
        *cursor = separator;
    }
}

static BOOL apply_memory(const char *path, const oci_memory *memory)
{
    if (memory->limit.is_set && !write_limit(path, "memory.max", memory->limit.value))
        return FALSE;
    if (memory->reservation.is_set && !write_limit(path, "memory.low", memory->reservation.value))
        return FALSE;
    if (memory->swap.is_set)
    {
        // OCI counts memory+swap, cgroup v2 counts swap alone
        int64_t swap = memory->swap.value < 0 ? -1 : memory->swap.value - memory->limit.value;
        if (!write_limit(path, "memory.swap.max", swap))
            return FALSE;
    }
    return TRUE;
}

static BOOL apply_cpu(const char *path, const oci_cpu *cpu)
{
    char text[64];

    if (cpu->shares.is_set && cpu->shares.value != 0)
    {
        // Map the cgroup v1 range [2, 262144] to the v2 range [1, 10000]
        uint64_t shares = cpu->shares.value < 2 ? 2 : cpu->shares.value > 262144 ? 262144 : cpu->shares.value;
        snprintf(text, sizeof(text), "%" PRIu64, 1 + ((shares - 2) * 9999) / 262142);
        if (!write_cgroup_file(path, "cpu.weight", text))
            return FALSE;
    }
    if (cpu->quota.is_set || cpu->period.is_set)
    {
        uint64_t period = cpu->period.is_set && cpu->period.value != 0 ? cpu->period.value : 100000;
        if (cpu->quota.is_set && cpu->quota.value > 0)
            snprintf(text, sizeof(text), "%" PRId64 " %" PRIu64, cpu->quota.value, period);
        else
            snprintf(text, sizeof(text), "max %" PRIu64, period);
        if (!write_cgroup_file(path, "cpu.max", text))
            return FALSE;
    }
    if (cpu->cpus != NULL && *cpu->cpus != '\0' && !write_cgroup_file(path, "cpuset.cpus", cpu->cpus))
        return FALSE;
    if (cpu->mems != NULL && *cpu->mems != '\0' && !write_cgroup_file(path, "cpuset.mems", cpu->mems))
        return FALSE;
    return TRUE;
}

static BOOL apply_resources(const char *path, int cgroup_fd, const oci_resources *resources)
{
    if (!apply_memory(path, &resources->memory) || !apply_cpu(path, &resources->cpu))
        return FALSE;
    if (resources->pids.limit.is_set && !write_limit(path, "pids.max", resources->pids.limit.value))
        return FALSE;
    if (resources->block_io.weight.is_set && resources->block_io.weight.value != 0)
    {
        // Map the cgroup v1 range [10, 1000] to the v2 range [1, 10000]
        uint64_t weight = resources->block_io.weight.value < 10 ? 10 : resources->block_io.weight.value;
        char text[32];
        snprintf(text, sizeof(text), "%" PRIu64, 1 + (weight - 10) * 9999 / 990);
        if (!write_cgroup_file(path, "io.weight", text))
            return FALSE;
    }
    for (size_t i = 0; i < resources->unified.count; i++)
    {
        if (!write_cgroup_file(path, resources->unified.items[i].key, resources->unified.items[i].value))
            return FALSE;
    }
    return resources->devices_count == 0 ||
           attach_device_filter(cgroup_fd, resources->devices, resources->devices_count);
}

int setup_cgroup(const char *cgroup_path, const oci_resources *resources)
{
    struct statfs info;
    if (statfs(CGROUP_ROOT, &info) != 0 || info.f_type != CGROUP2_SUPER_MAGIC)
    {
        log_error("%s is not a cgroup v2 mount", CGROUP_ROOT);
        return -1;
    }
    if (cgroup_path[strspn(cgroup_path, "/")] == '\0')
    {
        log_error("linux.cgroupsPath must not be the root cgroup");
        return -1;
    }

    char *path = xasprintf("%s%s", CGROUP_ROOT, cgroup_path);
    int fd = -1;
    if (create_cgroup_directory(path, resources))
    {
        fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0)
            log_errno("opening cgroup %s", path);
        if (fd < 0 || !apply_resources(path, fd, resources))
        {
            if (fd >= 0)
                close(fd);
            fd = -1;
            clean_cgroup(cgroup_path);
        }
    }
    free(path);
    return fd;
}

BOOL join_cgroup(const char *cgroup_path, pid_t pid)
{
    char *path = xasprintf("%s%s", CGROUP_ROOT, cgroup_path);
    char text[16];
    snprintf(text, sizeof(text), "%d", pid);
    BOOL ok = write_cgroup_file(path, "cgroup.procs", text);
    free(path);
    return ok;
}

/* The container may have created cgroups of its own; remove children before parents */
static BOOL remove_cgroup_tree(const char *path)
{
    char *kill_file = xasprintf("%s/cgroup.kill", path);
    write_file(kill_file, "1");
    free(kill_file);

    BOOL removed = FALSE;
    for (int attempt = 0; attempt < CGROUP_REMOVE_ATTEMPTS && !removed; attempt++)
    {
        // Killed processes take a moment to leave the cgroup
        if (attempt > 0)
            usleep(10 * 1000);
        removed = remove_directories(path);
    }
    return removed;
}

BOOL clean_cgroup(const char *cgroup_path)
{
    char *path = xasprintf("%s%s", CGROUP_ROOT, cgroup_path);
    BOOL ok = remove_cgroup_tree(path);
    if (!ok)
        log_errno("removing cgroup %s", path);
    free(path);
    // Parent cgroups stay: another container may be about to be created in them
    return ok;
}
