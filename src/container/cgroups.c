#define _GNU_SOURCE
#include "cgroups.h"
#include "debug.h"
#include "device_filter.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/magic.h>
#include <signal.h>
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
#define CGROUP_FREEZE_ATTEMPTS 1000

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

/*
    A controller's files only exist in a cgroup if its parent has enabled the controller.
    Enable all of them, even without a limit: "docker stats" reads the files, and
    "update" may set a limit later.
*/
static void enable_controllers(const char *directory)
{
    char *available_path = xasprintf("%s/cgroup.controllers", directory);
    char *control_path = xasprintf("%s/cgroup.subtree_control", directory);
    char *available = read_file(available_path);
    char *position = NULL;

    for (char *name = available != NULL ? strtok_r(available, " \n", &position) : NULL; name != NULL;
         name = strtok_r(NULL, " \n", &position))
    {
        // Not fatal by itself: writing a limit reports the real problem
        char *value = xasprintf("+%s", name);
        if (!write_file(control_path, value))
            log_debug("enabling the %s controller in %s: %s", name, directory, strerror(errno));
        free(value);
    }
    free(available);
    free(control_path);
    free(available_path);
}

/* Create every missing parent; the last component itself must not exist yet */
static BOOL create_cgroup_directory(char *path)
{
    char *cursor = path + strlen(CGROUP_ROOT);
    enable_controllers(CGROUP_ROOT);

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
        enable_controllers(path);
        *cursor = separator;
    }
}

uint64_t cpu_weight_from_shares(uint64_t shares)
{
    // Map the cgroup v1 range [2, 262144] to the v2 range [1, 10000]
    shares = shares < 2 ? 2 : shares > 262144 ? 262144 : shares;
    return 1 + ((shares - 2) * 9999) / 262142;
}

uint64_t io_weight_from_blkio(uint64_t weight)
{
    // Map the cgroup v1 range [10, 1000] to the v2 range [1, 10000]
    return 1 + ((weight < 10 ? 10 : weight) - 10) * 9999 / 990;
}

/* Like runc, this treats 0 as "not set": Docker uses it that way */
static BOOL apply_memory(const char *path, const oci_memory *memory)
{
    if (memory->limit.value != 0 && !write_limit(path, "memory.max", memory->limit.value))
        return FALSE;
    if (memory->reservation.value != 0 && !write_limit(path, "memory.low", memory->reservation.value))
        return FALSE;
    if (memory->swap.value != 0)
    {
        // OCI counts memory+swap, cgroup v2 counts swap alone
        int64_t swap = memory->swap.value < 0 ? -1 : memory->swap.value - memory->limit.value;
        char *swap_file = xasprintf("%s/memory.swap.max", path);
        // Without swap accounting in the kernel, there is no swap to limit or to allow
        BOOL skip = swap <= 0 && access(swap_file, F_OK) != 0;
        free(swap_file);
        if (!skip && !write_limit(path, "memory.swap.max", swap))
            return FALSE;
    }
    return TRUE;
}

static BOOL apply_cpu(const char *path, const oci_cpu *cpu)
{
    char text[64];

    if (cpu->shares.is_set && cpu->shares.value != 0)
    {
        snprintf(text, sizeof(text), "%" PRIu64, cpu_weight_from_shares(cpu->shares.value));
        if (!write_cgroup_file(path, "cpu.weight", text))
            return FALSE;
    }
    if (cpu->quota.value != 0 || cpu->period.value != 0)
    {
        uint64_t period = cpu->period.value != 0 ? cpu->period.value : 100000;
        if (cpu->quota.value > 0)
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

static BOOL apply_limits(const char *path, const oci_resources *resources)
{
    if (!apply_memory(path, &resources->memory) || !apply_cpu(path, &resources->cpu))
        return FALSE;
    if (resources->pids.limit.value != 0 && !write_limit(path, "pids.max", resources->pids.limit.value))
        return FALSE;
    if (resources->block_io.weight.is_set && resources->block_io.weight.value != 0)
    {
        char text[32];
        snprintf(text, sizeof(text), "%" PRIu64, io_weight_from_blkio(resources->block_io.weight.value));
        if (!write_cgroup_file(path, "io.weight", text))
            return FALSE;
    }
    for (size_t i = 0; i < resources->unified.count; i++)
    {
        if (!write_cgroup_file(path, resources->unified.items[i].key, resources->unified.items[i].value))
            return FALSE;
    }
    return TRUE;
}

static BOOL apply_resources(const char *path, int cgroup_fd, const oci_resources *resources)
{
    return apply_limits(path, resources) &&
           (resources->devices_count == 0 ||
            attach_device_filter(cgroup_fd, resources->devices, resources->devices_count));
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
    if (create_cgroup_directory(path))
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

BOOL configure_cgroup(const char *cgroup_path, const oci_resources *resources)
{
    char *path = xasprintf("%s%s", CGROUP_ROOT, cgroup_path);
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    BOOL ok = fd >= 0;
    if (!ok)
        log_errno("opening cgroup %s", path);
    ok = ok && apply_resources(path, fd, resources);
    if (fd >= 0)
        close(fd);
    free(path);
    return ok;
}

BOOL complete_swap_limit(const char *cgroup_path, oci_memory *memory)
{
    if (memory->swap.value <= 0)
        return TRUE;
    if (memory->limit.value == 0)
    {
        char *file = xasprintf("%s%s/memory.max", CGROUP_ROOT, cgroup_path);
        char *current = read_file(file);
        memory->limit.value = current != NULL ? strtoll(current, NULL, 10) : 0;     // "max" -> 0
        free(current);
        free(file);
    }
    if (memory->limit.value > 0 && memory->swap.value >= memory->limit.value)
        return TRUE;
    log_error("memory.swap is memory+swap, so it needs a memory.limit that is not larger");
    return FALSE;
}

BOOL update_cgroup(const char *cgroup_path, const oci_resources *resources)
{
    char *path = xasprintf("%s%s", CGROUP_ROOT, cgroup_path);
    BOOL ok = apply_limits(path, resources);
    free(path);
    return ok;
}

char *cgroup_path_of(pid_t pid)
{
    char file[64] = "/proc/self/cgroup";
    if (pid > 0)
        snprintf(file, sizeof(file), "/proc/%d/cgroup", pid);
    char *content = read_file(file);
    char *line = content;
    char *result = NULL;

    // The cgroup v2 entry is "0::<path>"; others exist if v1 controllers are mounted too
    while (line != NULL && strncmp(line, "0::", 3) != 0)
    {
        line = strchr(line, '\n');
        if (line != NULL)
            line++;
    }
    if (line != NULL)
        result = xasprintf("%.*s", (int)strcspn(line + 3, "\n"), line + 3);
    free(content);
    return result;
}

BOOL join_cgroup(const char *cgroup_path, pid_t init_pid)
{
    char *file = xasprintf("%s%s/cgroup.procs", CGROUP_ROOT, cgroup_path);
    BOOL ok = write_file(file, "0");

    // EBUSY: a container that manages cgroups itself (such as Docker in Docker) has moved
    // its processes into child cgroups, and the parent may not have any. Join init there.
    char *init_cgroup = !ok && errno == EBUSY ? cgroup_path_of(init_pid) : NULL;
    if (init_cgroup != NULL)
    {
        free(file);
        file = xasprintf("%s%s/cgroup.procs", CGROUP_ROOT, init_cgroup);
        ok = write_file(file, "0");
        free(init_cgroup);
    }
    if (!ok)
        log_errno("joining cgroup %s", file);
    free(file);
    return ok;
}

/* ====================== freezing and signalling ====================== */

BOOL is_cgroup_frozen(const char *cgroup_path)
{
    char *file = xasprintf("%s%s/cgroup.events", CGROUP_ROOT, cgroup_path);
    char *content = read_file(file);
    BOOL frozen = content != NULL && strstr(content, "frozen 1") != NULL;
    free(content);
    free(file);
    return frozen;
}

BOOL freeze_cgroup(const char *cgroup_path, BOOL frozen)
{
    char *path = xasprintf("%s%s", CGROUP_ROOT, cgroup_path);
    BOOL ok = write_cgroup_file(path, "cgroup.freeze", frozen ? "1" : "0");
    free(path);
    if (!ok)
        return FALSE;

    for (int attempt = 0; attempt < CGROUP_FREEZE_ATTEMPTS; attempt++)
    {
        if (is_cgroup_frozen(cgroup_path) == frozen)
            return TRUE;
        usleep(10 * 1000);
    }
    log_error("cgroup %s does not %s", cgroup_path, frozen ? "freeze" : "thaw");
    return FALSE;
}

typedef struct
{
    pid_t *pids;
    size_t count, capacity;
} pid_list;

static void collect_processes(const char *path, pid_list *list)
{
    char *file = xasprintf("%s/cgroup.procs", path);
    char *content = read_file(file);
    char *position = NULL;
    for (char *line = content != NULL ? strtok_r(content, "\n", &position) : NULL; line != NULL;
         line = strtok_r(NULL, "\n", &position))
    {
        if (list->count == list->capacity)
        {
            pid_t *larger = xcalloc(list->capacity * 2 + 16, sizeof(pid_t));
            if (list->count > 0)
                memcpy(larger, list->pids, list->count * sizeof(pid_t));
            free(list->pids);
            list->pids = larger;
            list->capacity = list->capacity * 2 + 16;
        }
        list->pids[list->count++] = atoi(line);
    }
    free(content);
    free(file);

    DIR *directory = opendir(path);
    struct dirent *entry;
    while (directory != NULL && (entry = readdir(directory)) != NULL)
    {
        if (entry->d_type != DT_DIR || strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char *child = xasprintf("%s/%s", path, entry->d_name);
        collect_processes(child, list);
        free(child);
    }
    if (directory != NULL)
        closedir(directory);
}

BOOL list_cgroup_processes(const char *cgroup_path, pid_t **pids, size_t *count)
{
    char *path = xasprintf("%s%s", CGROUP_ROOT, cgroup_path);
    pid_list list = {0};
    BOOL ok = *cgroup_path != '\0' && access(path, F_OK) == 0;
    if (ok)
        collect_processes(path, &list);
    free(path);
    *pids = list.pids;
    *count = list.count;
    return ok;
}

BOOL signal_cgroup(const char *cgroup_path, int signal_number)
{
    if (signal_number == SIGKILL && *cgroup_path != '\0')
    {
        // Atomic, unlike a loop that new processes can escape from
        char *file = xasprintf("%s%s/cgroup.kill", CGROUP_ROOT, cgroup_path);
        BOOL ok = write_file(file, "1") || errno == ENOENT;
        if (!ok)
            log_errno("writing %s", file);
        free(file);
        return ok;
    }

    pid_t *pids;
    size_t count;
    list_cgroup_processes(cgroup_path, &pids, &count);
    BOOL ok = TRUE;
    for (size_t i = 0; i < count; i++)
    {
        if (kill(pids[i], signal_number) != 0 && errno != ESRCH)
        {
            log_errno("sending signal %d to process %d", signal_number, pids[i]);
            ok = FALSE;
        }
    }
    free(pids);
    return ok;
}

/* ====================== removal ====================== */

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
