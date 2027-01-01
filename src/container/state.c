#include "state.h"
#include "cgroups.h"
#include "debug.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STATE_FILE "state.json"

static const char *const status_names[] = {
    [STATUS_CREATING] = "creating",
    [STATUS_CREATED] = "created",
    [STATUS_RUNNING] = "running",
    [STATUS_STOPPED] = "stopped",
    [STATUS_PAUSED] = "paused",
};

const char *status_name(container_status status)
{
    return status_names[status];
}

char *state_path(const char *state_root, const char *id, const char *file)
{
    return file == NULL ? xasprintf("%s/%s", state_root, id) : xasprintf("%s/%s/%s", state_root, id, file);
}

unsigned long long process_start_time(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    char *content = read_file(path);
    if (content == NULL)
        return 0;

    // The command name (field 2) may contain anything, so parse after the last ')'
    unsigned long long start_time = 0;
    char process_state = 'Z';
    char *fields = strrchr(content, ')');
    if (fields == NULL ||
        sscanf(fields + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu",
               &process_state, &start_time) != 2 ||
        process_state == 'Z' || process_state == 'X')
        start_time = 0;

    free(content);
    return start_time;
}

int open_container_process(const container_state *state)
{
    if (state->pid <= 0)
        return -1;

    // Open first, then check: the pidfd keeps referring to the process we checked
    int pidfd = pidfd_open_pid(state->pid);
    if (pidfd >= 0 && process_start_time(state->pid) != state->start_time)
    {
        close(pidfd);
        return -1;
    }
    return pidfd;
}

static struct json_object *common_properties(const container_state *state)
{
    struct json_object *root = json_object_new_object();
    json_object_object_add(root, "ociVersion", json_object_new_string(state->oci_version));
    json_object_object_add(root, "id", json_object_new_string(state->id));
    json_object_object_add(root, "status", json_object_new_string(status_name(state->status)));
    if (state->status != STATUS_STOPPED && state->pid > 0)
        json_object_object_add(root, "pid", json_object_new_int(state->pid));
    json_object_object_add(root, "bundle", json_object_new_string(state->bundle));
    return root;
}

static char *serialize(struct json_object *root)
{
    char *text = xstrdup(json_object_to_json_string_ext(
        root, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED | JSON_C_TO_STRING_NOSLASHESCAPE));
    json_object_put(root);
    return text;
}

char *state_to_json(const container_state *state, const key_value_list *annotations)
{
    struct json_object *root = common_properties(state);
    if (annotations->count > 0)
    {
        struct json_object *map = json_object_new_object();
        for (size_t i = 0; i < annotations->count; i++)
            json_object_object_add(map, annotations->items[i].key, json_object_new_string(annotations->items[i].value));
        json_object_object_add(root, "annotations", map);
    }
    return serialize(root);
}

BOOL save_state(const char *state_root, const container_state *state)
{
    struct json_object *root = common_properties(state);
    json_object_object_add(root, "startTime", json_object_new_uint64(state->start_time));
    json_object_object_add(root, "cgroupPath", json_object_new_string(state->cgroup_path));
    json_object_object_add(root, "systemdUnit", json_object_new_string(state->systemd_unit));
    json_object_object_add(root, "networkSlot", json_object_new_int(state->network_slot));

    char *content = serialize(root);
    char *path = state_path(state_root, state->id, STATE_FILE);
    BOOL ok = write_file_atomic(path, content);
    if (!ok)
        log_errno("writing %s", path);
    free(path);
    free(content);
    return ok;
}

static char *copy_string(struct json_object *root, const char *key)
{
    struct json_object *value;
    if (!json_object_object_get_ex(root, key, &value))
        return xstrdup("");
    return xstrdup(json_object_get_string(value));
}

static int64_t copy_int(struct json_object *root, const char *key)
{
    struct json_object *value;
    return json_object_object_get_ex(root, key, &value) ? json_object_get_int64(value) : 0;
}

static void refresh_status(container_state *state)
{
    // While creating, there may legitimately be no process yet
    if (state->status == STATUS_CREATING)
        return;

    int pidfd = open_container_process(state);
    if (pidfd >= 0)
        close(pidfd);
    else
        state->status = STATUS_STOPPED;

    if (state->status == STATUS_RUNNING && is_cgroup_frozen(state->cgroup_path))
        state->status = STATUS_PAUSED;
}

container_state *load_state(const char *state_root, const char *id)
{
    char *path = state_path(state_root, id, STATE_FILE);
    char *content = read_file(path);
    struct json_object *root = content != NULL ? json_tokener_parse(content) : NULL;
    container_state *state = NULL;

    if (content == NULL && errno == ENOENT)
        log_error("container '%s' does not exist", id);
    else if (content == NULL)
        log_errno("reading %s", path);
    else if (!json_object_is_type(root, json_type_object))
        log_error("%s is corrupt", path);
    else
    {
        state = xcalloc(1, sizeof(*state));
        state->id = xstrdup(id);
        state->oci_version = copy_string(root, "ociVersion");
        state->bundle = copy_string(root, "bundle");
        state->cgroup_path = copy_string(root, "cgroupPath");
        state->systemd_unit = copy_string(root, "systemdUnit");
        state->pid = (pid_t)copy_int(root, "pid");
        state->start_time = (unsigned long long)copy_int(root, "startTime");
        state->network_slot = (int)copy_int(root, "networkSlot");

        char *status = copy_string(root, "status");
        state->status = STATUS_STOPPED;
        for (int i = STATUS_CREATING; i <= STATUS_STOPPED; i++)
        {
            if (strcmp(status, status_names[i]) == 0)
                state->status = (container_status)i;
        }
        free(status);
        refresh_status(state);
    }

    json_object_put(root);
    free(content);
    free(path);
    return state;
}

char **list_container_ids(const char *state_root, size_t *count)
{
    size_t capacity = 16;
    char **ids = xcalloc(capacity, sizeof(char *));
    DIR *directory = opendir(state_root);
    struct dirent *entry;

    *count = 0;
    while (directory != NULL && (entry = readdir(directory)) != NULL)
    {
        if (entry->d_name[0] == '.')
            continue;
        if (*count == capacity)
        {
            char **larger = xcalloc(capacity * 2, sizeof(char *));
            memcpy(larger, ids, capacity * sizeof(char *));
            free(ids);
            ids = larger;
            capacity *= 2;
        }
        ids[(*count)++] = xstrdup(entry->d_name);
    }
    if (directory != NULL)
        closedir(directory);
    return ids;
}

void free_state(container_state *state)
{
    if (state == NULL)
        return;
    free(state->id);
    free(state->oci_version);
    free(state->bundle);
    free(state->cgroup_path);
    free(state->systemd_unit);
    free(state);
}
