#include "userns.h"
#include "debug.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>

static BOOL write_mappings(pid_t pid, const char *file, const oci_id_mapping *mappings, size_t count)
{
    // Three 32-bit numbers, separators and newline take at most 33 characters
    size_t capacity = count * 34 + 1, length = 0;
    char *content = xcalloc(1, capacity);
    char path[64];

    for (size_t i = 0; i < count; i++)
        length += (size_t)snprintf(content + length, capacity - length, "%u %u %u\n",
                                   mappings[i].container_id, mappings[i].host_id, mappings[i].size);

    // The kernel accepts exactly one write to these files
    snprintf(path, sizeof(path), "/proc/%d/%s", pid, file);
    BOOL ok = write_file(path, content);
    if (!ok)
        log_errno("writing %s", path);
    free(content);
    return ok;
}

BOOL setup_user_mapping(pid_t pid, const oci_linux *config)
{
    return write_mappings(pid, "uid_map", config->uid_mappings, config->uid_mappings_count) &&
           write_mappings(pid, "gid_map", config->gid_mappings, config->gid_mappings_count);
}

BOOL map_to_host(const oci_id_mapping *mappings, size_t count, uint32_t id, uint32_t *host_id)
{
    for (size_t i = 0; i < count; i++)
    {
        if (id >= mappings[i].container_id && id - mappings[i].container_id < mappings[i].size)
        {
            *host_id = mappings[i].host_id + (id - mappings[i].container_id);
            return TRUE;
        }
    }
    return FALSE;
}
