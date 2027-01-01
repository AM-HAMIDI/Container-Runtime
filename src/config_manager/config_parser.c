#define _GNU_SOURCE
#include "config_parser.h"
#include "debug.h"
#include "util.h"

#include <json-c/json.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

typedef struct json_object json;

typedef struct
{
    const char *name;
    int value;
} name_value;

/* ====================== Memory ====================== */

struct config_allocation
{
    struct config_allocation *next;
    max_align_t data[];
};

static void *config_alloc(oci_config *config, size_t count, size_t size)
{
    struct config_allocation *node = xcalloc(1, sizeof(*node) + count * size);
    node->next = config->allocations;
    config->allocations = node;
    return node->data;
}

static char *config_strdup(oci_config *config, const char *text)
{
    size_t size = strlen(text) + 1;
    return memcpy(config_alloc(config, 1, size), text, size);
}

void free_config(oci_config *config)
{
    if (config == NULL)
        return;

    struct config_allocation *node = config->allocations;
    while (node != NULL)
    {
        struct config_allocation *next = node->next;
        free(node);
        node = next;
    }
    free(config);
}

/* ====================== Typed getters ======================

   All of them treat a missing key and an explicit null the same way: the output
   keeps its zero value and the getter succeeds. 'where' is the JSON path of the
   parent object, used in error messages. */

static BOOL type_error(const char *where, const char *key, const char *expected)
{
    log_error("config.json: %s%s%s must be %s", where, *where ? "." : "", key, expected);
    return FALSE;
}

static BOOL missing_error(const char *where, const char *key)
{
    log_error("config.json: %s%s%s is required", where, *where ? "." : "", key);
    return FALSE;
}

static json *get(json *object, const char *key)
{
    json *value = NULL;
    json_object_object_get_ex(object, key, &value);
    return value;
}

static BOOL get_typed(json *object, const char *where, const char *key, json_type type,
                      const char *expected, json **out)
{
    *out = get(object, key);
    if (*out != NULL && !json_object_is_type(*out, type))
        return type_error(where, key, expected);
    return TRUE;
}

static BOOL get_object(json *object, const char *where, const char *key, json **out)
{
    return get_typed(object, where, key, json_type_object, "an object", out);
}

/* An array whose elements all have type 'element_type' */
static BOOL get_array(json *object, const char *where, const char *key, json_type element_type,
                      json **out, size_t *count)
{
    *count = 0;
    if (!get_typed(object, where, key, json_type_array, "an array", out))
        return FALSE;
    if (*out == NULL)
        return TRUE;

    *count = json_object_array_length(*out);
    for (size_t i = 0; i < *count; i++)
    {
        if (!json_object_is_type(json_object_array_get_idx(*out, i), element_type))
        {
            char expected[64];
            snprintf(expected, sizeof(expected), "an array of %ss", json_type_to_name(element_type));
            return type_error(where, key, expected);
        }
    }
    return TRUE;
}

static BOOL get_string(oci_config *config, json *object, const char *where, const char *key, char **out)
{
    json *value;
    if (!get_typed(object, where, key, json_type_string, "a string", &value))
        return FALSE;
    if (value == NULL)
        return TRUE;

    const char *text = json_object_get_string(value);
    if (strlen(text) != (size_t)json_object_get_string_len(value))
        return type_error(where, key, "a string without NUL characters");
    *out = config_strdup(config, text);
    return TRUE;
}

static BOOL get_required_string(oci_config *config, json *object, const char *where, const char *key, char **out)
{
    if (!get_string(config, object, where, key, out))
        return FALSE;
    return *out != NULL && **out != '\0' ? TRUE : missing_error(where, key);
}

static BOOL get_bool(json *object, const char *where, const char *key, BOOL *out)
{
    json *value;
    if (!get_typed(object, where, key, json_type_boolean, "a boolean", &value))
        return FALSE;
    if (value != NULL)
        *out = json_object_get_boolean(value) ? TRUE : FALSE;
    return TRUE;
}

static BOOL get_i64(json *object, const char *where, const char *key, opt_i64 *out)
{
    json *value;
    if (!get_typed(object, where, key, json_type_int, "an integer", &value))
        return FALSE;
    if (value != NULL)
    {
        out->is_set = TRUE;
        out->value = json_object_get_int64(value);
    }
    return TRUE;
}

static BOOL get_u64(json *object, const char *where, const char *key, uint64_t maximum, opt_u64 *out)
{
    json *value;
    if (!get_typed(object, where, key, json_type_int, "an integer", &value))
        return FALSE;
    if (value == NULL)
        return TRUE;
    if (json_object_get_int64(value) < 0 || json_object_get_uint64(value) > maximum)
        return type_error(where, key, "a non-negative integer in range");

    out->is_set = TRUE;
    out->value = json_object_get_uint64(value);
    return TRUE;
}

static BOOL get_required_u32(json *object, const char *where, const char *key, uint32_t *out)
{
    opt_u64 value = {0};
    if (!get_u64(object, where, key, UINT32_MAX, &value))
        return FALSE;
    if (!value.is_set)
        return missing_error(where, key);
    *out = (uint32_t)value.value;
    return TRUE;
}

static BOOL get_string_list(oci_config *config, json *object, const char *where, const char *key, string_list *out)
{
    json *array;
    size_t count;
    if (!get_array(object, where, key, json_type_string, &array, &count))
        return FALSE;

    out->items = config_alloc(config, count + 1, sizeof(char *));
    out->count = count;
    for (size_t i = 0; i < count; i++)
        out->items[i] = config_strdup(config, json_object_get_string(json_object_array_get_idx(array, i)));
    return TRUE;
}

static BOOL get_key_values(oci_config *config, json *object, const char *where, const char *key, key_value_list *out)
{
    json *map;
    if (!get_object(object, where, key, &map))
        return FALSE;
    if (map == NULL)
        return TRUE;

    out->items = config_alloc(config, (size_t)json_object_object_length(map), sizeof(key_value));
    json_object_object_foreach(map, name, value)
    {
        if (*name == '\0' || !json_object_is_type(value, json_type_string))
            return type_error(where, key, "an object with non-empty keys and string values");
        out->items[out->count].key = config_strdup(config, name);
        out->items[out->count].value = config_strdup(config, json_object_get_string(value));
        out->count++;
    }
    return TRUE;
}

static BOOL lookup(const name_value *table, size_t count, const char *name, int *out)
{
    for (size_t i = 0; i < count; i++)
    {
        if (strcmp(table[i].name, name) == 0)
        {
            *out = table[i].value;
            return TRUE;
        }
    }
    return FALSE;
}
#define LOOKUP(table, name, out) lookup(table, sizeof(table) / sizeof(table[0]), name, out)

/*
    The spec requires an error when a requested property cannot be applied, so
    known-but-unimplemented properties are refused instead of silently ignored.
    Empty/zero values request nothing and are accepted.
*/
static BOOL is_empty_value(json *value)
{
    switch (json_object_get_type(value))
    {
    case json_type_null:
        return TRUE;
    case json_type_boolean:
        return !json_object_get_boolean(value);
    case json_type_int:
        return json_object_get_int64(value) == 0;
    case json_type_string:
        return json_object_get_string_len(value) == 0;
    case json_type_array:
        return json_object_array_length(value) == 0;
    case json_type_object:
        return json_object_object_length(value) == 0;
    default:
        return FALSE;
    }
}

static BOOL reject_unsupported(json *object, const char *where, ...)
{
    BOOL ok = TRUE;
    va_list keys;
    va_start(keys, where);
    for (const char *key = va_arg(keys, const char *); key != NULL && ok; key = va_arg(keys, const char *))
    {
        if (!is_empty_value(get(object, key)))
        {
            log_error("config.json: %s.%s is not supported by this runtime", where, key);
            ok = FALSE;
        }
    }
    va_end(keys);
    return ok;
}

/* ====================== process ====================== */

static const char *const capability_names[] = {
    "CAP_CHOWN", "CAP_DAC_OVERRIDE", "CAP_DAC_READ_SEARCH", "CAP_FOWNER", "CAP_FSETID", "CAP_KILL",
    "CAP_SETGID", "CAP_SETUID", "CAP_SETPCAP", "CAP_LINUX_IMMUTABLE", "CAP_NET_BIND_SERVICE",
    "CAP_NET_BROADCAST", "CAP_NET_ADMIN", "CAP_NET_RAW", "CAP_IPC_LOCK", "CAP_IPC_OWNER",
    "CAP_SYS_MODULE", "CAP_SYS_RAWIO", "CAP_SYS_CHROOT", "CAP_SYS_PTRACE", "CAP_SYS_PACCT",
    "CAP_SYS_ADMIN", "CAP_SYS_BOOT", "CAP_SYS_NICE", "CAP_SYS_RESOURCE", "CAP_SYS_TIME",
    "CAP_SYS_TTY_CONFIG", "CAP_MKNOD", "CAP_LEASE", "CAP_AUDIT_WRITE", "CAP_AUDIT_CONTROL",
    "CAP_SETFCAP", "CAP_MAC_OVERRIDE", "CAP_MAC_ADMIN", "CAP_SYSLOG", "CAP_WAKE_ALARM",
    "CAP_BLOCK_SUSPEND", "CAP_AUDIT_READ", "CAP_PERFMON", "CAP_BPF", "CAP_CHECKPOINT_RESTORE",
};

int capability_from_name(const char *name)
{
    for (size_t i = 0; i < sizeof(capability_names) / sizeof(capability_names[0]); i++)
    {
        if (strcmp(capability_names[i], name) == 0)
            return (int)i;
    }
    return -1;
}

const char *capability_name(size_t index)
{
    return index < sizeof(capability_names) / sizeof(capability_names[0]) ? capability_names[index] : NULL;
}

static BOOL get_capability_set(json *object, const char *key, uint64_t *out)
{
    json *array;
    size_t count;
    if (!get_array(object, "process.capabilities", key, json_type_string, &array, &count))
        return FALSE;

    for (size_t i = 0; i < count; i++)
    {
        const char *name = json_object_get_string(json_object_array_get_idx(array, i));
        int capability = capability_from_name(name);
        if (capability < 0)
            log_warn("ignoring unknown capability '%s' in process.capabilities.%s", name, key);
        else
            *out |= UINT64_C(1) << capability;
    }
    return TRUE;
}

static BOOL parse_capabilities(json *process, oci_capabilities *out)
{
    json *object;
    if (!get_object(process, "process", "capabilities", &object))
        return FALSE;
    if (object == NULL)
        return TRUE;

    return get_capability_set(object, "bounding", &out->bounding) &&
           get_capability_set(object, "effective", &out->effective) &&
           get_capability_set(object, "inheritable", &out->inheritable) &&
           get_capability_set(object, "permitted", &out->permitted) &&
           get_capability_set(object, "ambient", &out->ambient);
}

static const name_value rlimit_names[] = {
    {"RLIMIT_AS", RLIMIT_AS}, {"RLIMIT_CORE", RLIMIT_CORE}, {"RLIMIT_CPU", RLIMIT_CPU},
    {"RLIMIT_DATA", RLIMIT_DATA}, {"RLIMIT_FSIZE", RLIMIT_FSIZE}, {"RLIMIT_LOCKS", RLIMIT_LOCKS},
    {"RLIMIT_MEMLOCK", RLIMIT_MEMLOCK}, {"RLIMIT_MSGQUEUE", RLIMIT_MSGQUEUE}, {"RLIMIT_NICE", RLIMIT_NICE},
    {"RLIMIT_NOFILE", RLIMIT_NOFILE}, {"RLIMIT_NPROC", RLIMIT_NPROC}, {"RLIMIT_RSS", RLIMIT_RSS},
    {"RLIMIT_RTPRIO", RLIMIT_RTPRIO}, {"RLIMIT_RTTIME", RLIMIT_RTTIME},
    {"RLIMIT_SIGPENDING", RLIMIT_SIGPENDING}, {"RLIMIT_STACK", RLIMIT_STACK},
};

static BOOL parse_rlimits(oci_config *config, json *process, oci_process *out)
{
    json *array;
    size_t count;
    if (!get_array(process, "process", "rlimits", json_type_object, &array, &count))
        return FALSE;

    out->rlimits = config_alloc(config, count, sizeof(oci_rlimit));
    out->rlimits_count = count;
    for (size_t i = 0; i < count; i++)
    {
        const char *where = "process.rlimits[]";
        json *item = json_object_array_get_idx(array, i);
        oci_rlimit *rlimit = &out->rlimits[i];
        char *type = NULL;
        opt_u64 soft = {0}, hard = {0};

        if (!get_required_string(config, item, where, "type", &type) ||
            !get_u64(item, where, "soft", UINT64_MAX, &soft) ||
            !get_u64(item, where, "hard", UINT64_MAX, &hard))
            return FALSE;
        if (!soft.is_set || !hard.is_set)
            return missing_error(where, soft.is_set ? "hard" : "soft");
        if (!LOOKUP(rlimit_names, type, &rlimit->resource))
        {
            log_error("config.json: unknown rlimit type '%s'", type);
            return FALSE;
        }
        rlimit->soft = soft.value;
        rlimit->hard = hard.value;
    }
    return TRUE;
}

static BOOL parse_user(oci_config *config, json *process, oci_user *out)
{
    const char *where = "process.user";
    json *object, *gids;
    size_t count;
    opt_u64 uid = {0}, gid = {0};

    if (!get_object(process, "process", "user", &object))
        return FALSE;
    if (object == NULL)
        return TRUE;

    // (uid_t)-1 means "leave unchanged" to the kernel, so it is not a valid ID
    if (!get_u64(object, where, "uid", UINT32_MAX - 1, &uid) ||
        !get_u64(object, where, "gid", UINT32_MAX - 1, &gid) ||
        !get_u64(object, where, "umask", 0777, &out->umask) ||
        !get_array(object, where, "additionalGids", json_type_int, &gids, &count))
        return FALSE;

    out->uid = (uid_t)uid.value;
    out->gid = (gid_t)gid.value;
    out->additional_gids = config_alloc(config, count, sizeof(gid_t));
    out->additional_gids_count = count;
    for (size_t i = 0; i < count; i++)
    {
        int64_t value = json_object_get_int64(json_object_array_get_idx(gids, i));
        if (value < 0 || value >= UINT32_MAX)
            return type_error(where, "additionalGids", "an array of valid group IDs");
        out->additional_gids[i] = (gid_t)value;
    }
    return TRUE;
}

static BOOL parse_process(oci_config *config, json *object)
{
    oci_process *out = &config->process;
    json *console;
    config->has_process = TRUE;

    if (!get_bool(object, "process", "terminal", &out->terminal) ||
        !get_object(object, "process", "consoleSize", &console) ||
        !parse_user(config, object, &out->user) ||
        !get_string_list(config, object, "process", "args", &out->args) ||
        !get_string_list(config, object, "process", "env", &out->env) ||
        !get_required_string(config, object, "process", "cwd", &out->cwd) ||
        !parse_capabilities(object, &out->capabilities) ||
        !parse_rlimits(config, object, out) ||
        !get_bool(object, "process", "noNewPrivileges", &out->no_new_privileges) ||
        !get_i64(object, "process", "oomScoreAdj", &out->oom_score_adj) ||
        !get_string(config, object, "process", "apparmorProfile", &out->apparmor_profile) ||
        !get_string(config, object, "process", "selinuxLabel", &out->selinux_label) ||
        !reject_unsupported(object, "process", "scheduler", "ioPriority", "execCPUAffinity", NULL))
        return FALSE;

    if (console != NULL && out->terminal)
    {
        opt_u64 height = {0}, width = {0};
        if (!get_u64(console, "process.consoleSize", "height", UINT16_MAX, &height) ||
            !get_u64(console, "process.consoleSize", "width", UINT16_MAX, &width))
            return FALSE;
        out->console_size.height = (unsigned int)height.value;
        out->console_size.width = (unsigned int)width.value;
    }
    return TRUE;
}

/* ====================== root, mounts, hooks ====================== */

static char *resolve_in_bundle(oci_config *config, const char *path)
{
    if (path[0] == '/')
        return config_strdup(config, path);

    size_t size = strlen(config->bundle_path) + strlen(path) + 2;
    char *resolved = config_alloc(config, 1, size);
    snprintf(resolved, size, "%s/%s", config->bundle_path, path);
    return resolved;
}

static BOOL parse_root(oci_config *config, json *root)
{
    json *object;
    char *path = NULL;

    if (!get_object(root, "", "root", &object))
        return FALSE;
    if (object == NULL)
        return missing_error("", "root");
    if (!get_required_string(config, object, "root", "path", &path) ||
        !get_bool(object, "root", "readonly", &config->root.readonly))
        return FALSE;

    config->root.path = resolve_in_bundle(config, path);
    return TRUE;
}

static BOOL parse_mounts(oci_config *config, json *root)
{
    json *array;
    size_t count;
    if (!get_array(root, "", "mounts", json_type_object, &array, &count))
        return FALSE;

    config->mounts = config_alloc(config, count, sizeof(oci_mount));
    config->mounts_count = count;
    for (size_t i = 0; i < count; i++)
    {
        json *item = json_object_array_get_idx(array, i);
        oci_mount *mount = &config->mounts[i];
        if (!get_required_string(config, item, "mounts[]", "destination", &mount->destination) ||
            !get_string(config, item, "mounts[]", "type", &mount->type) ||
            !get_string(config, item, "mounts[]", "source", &mount->source) ||
            !get_string_list(config, item, "mounts[]", "options", &mount->options) ||
            !reject_unsupported(item, "mounts[]", "uidMappings", "gidMappings", NULL))
            return FALSE;
    }
    return TRUE;
}

static BOOL parse_hook_list(oci_config *config, json *hooks, const char *key, oci_hook_list *out)
{
    json *array;
    size_t count;
    char where[64];

    if (!get_array(hooks, "hooks", key, json_type_object, &array, &count))
        return FALSE;

    snprintf(where, sizeof(where), "hooks.%s[]", key);
    out->items = config_alloc(config, count, sizeof(oci_hook));
    out->count = count;
    for (size_t i = 0; i < count; i++)
    {
        json *item = json_object_array_get_idx(array, i);
        oci_hook *hook = &out->items[i];
        if (!get_required_string(config, item, where, "path", &hook->path) ||
            !get_string_list(config, item, where, "args", &hook->args) ||
            !get_string_list(config, item, where, "env", &hook->env) ||
            !get_i64(item, where, "timeout", &hook->timeout))
            return FALSE;
    }
    return TRUE;
}

static BOOL parse_hooks(oci_config *config, json *root)
{
    json *object;
    if (!get_object(root, "", "hooks", &object))
        return FALSE;
    if (object == NULL)
        return TRUE;

    return parse_hook_list(config, object, "prestart", &config->hooks.prestart) &&
           parse_hook_list(config, object, "createRuntime", &config->hooks.create_runtime) &&
           parse_hook_list(config, object, "createContainer", &config->hooks.create_container) &&
           parse_hook_list(config, object, "startContainer", &config->hooks.start_container) &&
           parse_hook_list(config, object, "poststart", &config->hooks.poststart) &&
           parse_hook_list(config, object, "poststop", &config->hooks.poststop);
}

/* ====================== linux ====================== */

static const struct
{
    const char *name;
    oci_namespace_type type;
    int clone_flag;
} namespace_types[] = {
    {"pid", OCI_NS_PID, CLONE_NEWPID},
    {"network", OCI_NS_NETWORK, CLONE_NEWNET},
    {"mount", OCI_NS_MOUNT, CLONE_NEWNS},
    {"ipc", OCI_NS_IPC, CLONE_NEWIPC},
    {"uts", OCI_NS_UTS, CLONE_NEWUTS},
    {"user", OCI_NS_USER, CLONE_NEWUSER},
    {"cgroup", OCI_NS_CGROUP, CLONE_NEWCGROUP},
    {"time", OCI_NS_TIME, CLONE_NEWTIME},
};
static const size_t namespace_types_count = sizeof(namespace_types) / sizeof(namespace_types[0]);

const char *namespace_name(oci_namespace_type type)
{
    for (size_t i = 0; i < namespace_types_count; i++)
    {
        if (namespace_types[i].type == type)
            return namespace_types[i].name;
    }
    return "unknown";
}

const oci_namespace *find_namespace(const oci_config *config, oci_namespace_type type)
{
    for (size_t i = 0; i < config->linux_config.namespaces_count; i++)
    {
        if (config->linux_config.namespaces[i].type == type)
            return &config->linux_config.namespaces[i];
    }
    return NULL;
}

BOOL creates_namespace(const oci_config *config, oci_namespace_type type)
{
    const oci_namespace *ns = find_namespace(config, type);
    return ns != NULL && ns->path == NULL;
}

static BOOL parse_namespaces(oci_config *config, json *object)
{
    oci_linux *out = &config->linux_config;
    json *array;
    size_t count;
    if (!get_array(object, "linux", "namespaces", json_type_object, &array, &count))
        return FALSE;

    out->namespaces = config_alloc(config, count, sizeof(oci_namespace));
    out->namespaces_count = count;
    for (size_t i = 0; i < count; i++)
    {
        json *item = json_object_array_get_idx(array, i);
        oci_namespace *ns = &out->namespaces[i];
        char *type = NULL;
        size_t known = 0;

        if (!get_required_string(config, item, "linux.namespaces[]", "type", &type) ||
            !get_string(config, item, "linux.namespaces[]", "path", &ns->path))
            return FALSE;
        if (ns->path != NULL && *ns->path == '\0')
            ns->path = NULL;

        while (known < namespace_types_count && strcmp(namespace_types[known].name, type) != 0)
            known++;
        if (known == namespace_types_count)
        {
            log_error("config.json: unknown namespace type '%s'", type);
            return FALSE;
        }
        ns->type = namespace_types[known].type;
        ns->clone_flag = namespace_types[known].clone_flag;
    }
    return TRUE;
}

static BOOL parse_id_mappings(oci_config *config, json *object, const char *key,
                              oci_id_mapping **out, size_t *out_count)
{
    json *array;
    if (!get_array(object, "linux", key, json_type_object, &array, out_count))
        return FALSE;

    char where[64];
    snprintf(where, sizeof(where), "linux.%s[]", key);
    *out = config_alloc(config, *out_count, sizeof(oci_id_mapping));
    for (size_t i = 0; i < *out_count; i++)
    {
        json *item = json_object_array_get_idx(array, i);
        if (!get_required_u32(item, where, "containerID", &(*out)[i].container_id) ||
            !get_required_u32(item, where, "hostID", &(*out)[i].host_id) ||
            !get_required_u32(item, where, "size", &(*out)[i].size))
            return FALSE;
    }
    return TRUE;
}

static BOOL parse_devices(oci_config *config, json *object)
{
    const char *where = "linux.devices[]";
    oci_linux *out = &config->linux_config;
    json *array;
    size_t count;
    if (!get_array(object, "linux", "devices", json_type_object, &array, &count))
        return FALSE;

    out->devices = config_alloc(config, count, sizeof(oci_device));
    out->devices_count = count;
    for (size_t i = 0; i < count; i++)
    {
        json *item = json_object_array_get_idx(array, i);
        oci_device *device = &out->devices[i];
        char *type = NULL;
        opt_i64 major = {0}, minor = {0};

        if (!get_required_string(config, item, where, "path", &device->path) ||
            !get_required_string(config, item, where, "type", &type) ||
            !get_i64(item, where, "major", &major) || !get_i64(item, where, "minor", &minor) ||
            !get_u64(item, where, "fileMode", 07777 | 0170000, &device->file_mode) ||
            !get_u64(item, where, "uid", UINT32_MAX - 1, &device->uid) ||
            !get_u64(item, where, "gid", UINT32_MAX - 1, &device->gid))
            return FALSE;

        if (strlen(type) != 1 || strchr("cbup", type[0]) == NULL)
            return type_error(where, "type", "one of c, b, u, p");
        if (type[0] != 'p' && (!major.is_set || !minor.is_set))
            return missing_error(where, major.is_set ? "minor" : "major");
        device->type = type[0];
        device->major = major.value;
        device->minor = minor.value;
    }
    return TRUE;
}

static BOOL parse_device_rules(oci_config *config, json *resources, oci_resources *out)
{
    const char *where = "linux.resources.devices[]";
    json *array;
    size_t count;
    if (!get_array(resources, "linux.resources", "devices", json_type_object, &array, &count))
        return FALSE;

    out->devices = config_alloc(config, count, sizeof(oci_device_rule));
    out->devices_count = count;
    for (size_t i = 0; i < count; i++)
    {
        json *item = json_object_array_get_idx(array, i);
        oci_device_rule *rule = &out->devices[i];
        char *type = NULL;
        opt_i64 major = {FALSE, -1}, minor = {FALSE, -1};

        if (get(item, "allow") == NULL)
            return missing_error(where, "allow");
        if (!get_bool(item, where, "allow", &rule->allow) ||
            !get_string(config, item, where, "type", &type) ||
            !get_string(config, item, where, "access", &rule->access) ||
            !get_i64(item, where, "major", &major) || !get_i64(item, where, "minor", &minor))
            return FALSE;

        if (type != NULL && *type != '\0' && (strlen(type) != 1 || strchr("acb", type[0]) == NULL))
            return type_error(where, "type", "one of a, c, b");
        if (rule->access != NULL && rule->access[strspn(rule->access, "rwm")] != '\0')
            return type_error(where, "access", "composed of r, w and m");
        if (major.value < -1 || major.value > UINT32_MAX || minor.value < -1 || minor.value > UINT32_MAX)
            return type_error(where, "major/minor", "a device number or -1");

        rule->type = type != NULL && *type != '\0' ? type[0] : 'a';
        rule->major = major.value;
        rule->minor = minor.value;
        if (rule->access != NULL && *rule->access == '\0')
            rule->access = NULL;
    }
    return TRUE;
}

static BOOL parse_resources(oci_config *config, json *resources)
{
    oci_resources *out = &config->linux_config.resources;
    json *memory, *cpu, *pids, *block_io;
    config->linux_config.has_resources = TRUE;

    if (!parse_device_rules(config, resources, out) ||
        !get_key_values(config, resources, "linux.resources", "unified", &out->unified) ||
        !get_object(resources, "linux.resources", "memory", &memory) ||
        !get_object(resources, "linux.resources", "cpu", &cpu) ||
        !get_object(resources, "linux.resources", "pids", &pids) ||
        !get_object(resources, "linux.resources", "blockIO", &block_io) ||
        !reject_unsupported(resources, "linux.resources", "hugepageLimits", "network", "rdma", NULL))
        return FALSE;

    if (memory != NULL)
    {
        const char *where = "linux.resources.memory";
        if (!get_i64(memory, where, "limit", &out->memory.limit) ||
            !get_i64(memory, where, "reservation", &out->memory.reservation) ||
            !get_i64(memory, where, "swap", &out->memory.swap) ||
            !get_u64(memory, where, "swappiness", 100, &out->memory.swappiness) ||
            !get_bool(memory, where, "disableOOMKiller", &out->memory.disable_oom_killer) ||
            !reject_unsupported(memory, where, "kernel", "kernelTCP", NULL))
            return FALSE;
    }
    if (cpu != NULL)
    {
        const char *where = "linux.resources.cpu";
        if (!get_u64(cpu, where, "shares", UINT64_MAX, &out->cpu.shares) ||
            !get_i64(cpu, where, "quota", &out->cpu.quota) ||
            !get_u64(cpu, where, "period", UINT64_MAX, &out->cpu.period) ||
            !get_string(config, cpu, where, "cpus", &out->cpu.cpus) ||
            !get_string(config, cpu, where, "mems", &out->cpu.mems) ||
            !reject_unsupported(cpu, where, "burst", "idle", "realtimeRuntime", "realtimePeriod", NULL))
            return FALSE;
    }
    if (pids != NULL && !get_i64(pids, "linux.resources.pids", "limit", &out->pids.limit))
        return FALSE;
    if (block_io != NULL)
    {
        const char *where = "linux.resources.blockIO";
        if (!get_u64(block_io, where, "weight", 1000, &out->block_io.weight) ||
            !reject_unsupported(block_io, where, "leafWeight", "weightDevice",
                                "throttleReadBpsDevice", "throttleWriteBpsDevice",
                                "throttleReadIOPSDevice", "throttleWriteIOPSDevice", NULL))
            return FALSE;
    }
    return TRUE;
}

/* =========== linux.seccomp =========== */

static const name_value seccomp_actions[] = {
    {"SCMP_ACT_KILL", OCI_SECCOMP_ACT_KILL},
    {"SCMP_ACT_KILL_PROCESS", OCI_SECCOMP_ACT_KILL_PROCESS},
    {"SCMP_ACT_KILL_THREAD", OCI_SECCOMP_ACT_KILL_THREAD},
    {"SCMP_ACT_TRAP", OCI_SECCOMP_ACT_TRAP},
    {"SCMP_ACT_ERRNO", OCI_SECCOMP_ACT_ERRNO},
    {"SCMP_ACT_TRACE", OCI_SECCOMP_ACT_TRACE},
    {"SCMP_ACT_ALLOW", OCI_SECCOMP_ACT_ALLOW},
    {"SCMP_ACT_LOG", OCI_SECCOMP_ACT_LOG},
    {"SCMP_ACT_NOTIFY", OCI_SECCOMP_ACT_NOTIFY},
};

static const name_value seccomp_operators[] = {
    {"SCMP_CMP_NE", OCI_SECCOMP_CMP_NE}, {"SCMP_CMP_LT", OCI_SECCOMP_CMP_LT},
    {"SCMP_CMP_LE", OCI_SECCOMP_CMP_LE}, {"SCMP_CMP_EQ", OCI_SECCOMP_CMP_EQ},
    {"SCMP_CMP_GE", OCI_SECCOMP_CMP_GE}, {"SCMP_CMP_GT", OCI_SECCOMP_CMP_GT},
    {"SCMP_CMP_MASKED_EQ", OCI_SECCOMP_CMP_MASKED_EQ},
};

const char *seccomp_action_name(size_t index)
{
    // The last one is SCMP_ACT_NOTIFY, which is known but refused
    return index < sizeof(seccomp_actions) / sizeof(seccomp_actions[0]) - 1 ? seccomp_actions[index].name : NULL;
}

const char *seccomp_operator_name(size_t index)
{
    return index < sizeof(seccomp_operators) / sizeof(seccomp_operators[0]) ? seccomp_operators[index].name : NULL;
}

static BOOL get_seccomp_action(oci_config *config, json *object, const char *where, const char *key,
                               const char *errno_key, oci_seccomp_action *action, opt_u64 *errno_ret)
{
    char *name = NULL;
    int value;
    if (!get_required_string(config, object, where, key, &name) ||
        !get_u64(object, where, errno_key, UINT16_MAX, errno_ret))
        return FALSE;
    if (!LOOKUP(seccomp_actions, name, &value))
    {
        log_error("config.json: unknown seccomp action '%s'", name);
        return FALSE;
    }

    *action = (oci_seccomp_action)value;
    if (*action == OCI_SECCOMP_ACT_NOTIFY)
    {
        log_error("config.json: SCMP_ACT_NOTIFY is not supported by this runtime");
        return FALSE;
    }
    if (errno_ret->is_set && *action != OCI_SECCOMP_ACT_ERRNO && *action != OCI_SECCOMP_ACT_TRACE)
    {
        log_error("config.json: %s.%s cannot be used with %s", where, errno_key, name);
        return FALSE;
    }
    return TRUE;
}

static BOOL parse_seccomp_args(oci_config *config, json *syscall, oci_seccomp_syscall *out)
{
    const char *where = "linux.seccomp.syscalls[].args[]";
    json *array;
    size_t count;
    if (!get_array(syscall, "linux.seccomp.syscalls[]", "args", json_type_object, &array, &count))
        return FALSE;

    out->args = config_alloc(config, count, sizeof(oci_seccomp_arg));
    out->args_count = count;
    for (size_t i = 0; i < count; i++)
    {
        json *item = json_object_array_get_idx(array, i);
        opt_u64 index = {0}, value = {0}, value_two = {0};
        char *op = NULL;
        int op_value;

        if (!get_u64(item, where, "index", 5, &index) ||
            !get_u64(item, where, "value", UINT64_MAX, &value) ||
            !get_u64(item, where, "valueTwo", UINT64_MAX, &value_two) ||
            !get_required_string(config, item, where, "op", &op))
            return FALSE;
        if (!index.is_set || !value.is_set)
            return missing_error(where, index.is_set ? "value" : "index");
        if (!LOOKUP(seccomp_operators, op, &op_value))
        {
            log_error("config.json: unknown seccomp operator '%s'", op);
            return FALSE;
        }
        out->args[i].index = (unsigned int)index.value;
        out->args[i].value = value.value;
        out->args[i].value_two = value_two.value;
        out->args[i].op = (oci_seccomp_operator)op_value;
    }
    return TRUE;
}

static BOOL parse_seccomp(oci_config *config, json *object)
{
    oci_seccomp *out = &config->linux_config.seccomp;
    json *seccomp, *array;
    size_t count;

    if (!get_object(object, "linux", "seccomp", &seccomp))
        return FALSE;
    if (seccomp == NULL)
        return TRUE;
    config->linux_config.has_seccomp = TRUE;

    if (!get_seccomp_action(config, seccomp, "linux.seccomp", "defaultAction", "defaultErrnoRet",
                            &out->default_action, &out->default_errno_ret) ||
        !get_string_list(config, seccomp, "linux.seccomp", "architectures", &out->architectures) ||
        !get_string_list(config, seccomp, "linux.seccomp", "flags", &out->flags) ||
        !get_array(seccomp, "linux.seccomp", "syscalls", json_type_object, &array, &count) ||
        !reject_unsupported(seccomp, "linux.seccomp", "listenerPath", "listenerMetadata", NULL))
        return FALSE;

    out->syscalls = config_alloc(config, count, sizeof(oci_seccomp_syscall));
    out->syscalls_count = count;
    for (size_t i = 0; i < count; i++)
    {
        const char *where = "linux.seccomp.syscalls[]";
        json *item = json_object_array_get_idx(array, i);
        oci_seccomp_syscall *rule = &out->syscalls[i];
        if (!get_string_list(config, item, where, "names", &rule->names) ||
            !get_seccomp_action(config, item, where, "action", "errnoRet", &rule->action, &rule->errno_ret) ||
            !parse_seccomp_args(config, item, rule))
            return FALSE;
        if (rule->names.count == 0)
            return missing_error(where, "names");
    }
    return TRUE;
}

static BOOL parse_linux(oci_config *config, json *root)
{
    oci_linux *out = &config->linux_config;
    json *object, *resources;
    if (!get_object(root, "", "linux", &object))
        return FALSE;
    if (object == NULL)
        return TRUE;
    if (!get_object(object, "linux", "resources", &resources))
        return FALSE;

    return parse_namespaces(config, object) &&
           parse_id_mappings(config, object, "uidMappings", &out->uid_mappings, &out->uid_mappings_count) &&
           parse_id_mappings(config, object, "gidMappings", &out->gid_mappings, &out->gid_mappings_count) &&
           parse_devices(config, object) &&
           get_key_values(config, object, "linux", "sysctl", &out->sysctl) &&
           (resources == NULL || parse_resources(config, resources)) &&
           get_string(config, object, "linux", "cgroupsPath", &out->cgroups_path) &&
           parse_seccomp(config, object) &&
           get_string(config, object, "linux", "rootfsPropagation", &out->rootfs_propagation) &&
           get_string_list(config, object, "linux", "maskedPaths", &out->masked_paths) &&
           get_string_list(config, object, "linux", "readonlyPaths", &out->readonly_paths) &&
           get_string(config, object, "linux", "mountLabel", &out->mount_label) &&
           reject_unsupported(object, "linux", "netDevices", "intelRdt", "memoryPolicy",
                              "personality", "timeOffsets", NULL);
}

/* ====================== entry point ====================== */

static BOOL parse_root_object(oci_config *config, json *root)
{
    json *process;
    return get_required_string(config, root, "", "ociVersion", &config->oci_version) &&
           get_object(root, "", "process", &process) &&
           (process == NULL || parse_process(config, process)) &&
           parse_root(config, root) &&
           get_string(config, root, "", "hostname", &config->hostname) &&
           get_string(config, root, "", "domainname", &config->domainname) &&
           parse_mounts(config, root) &&
           parse_hooks(config, root) &&
           get_key_values(config, root, "", "annotations", &config->annotations) &&
           parse_linux(config, root);
}

static oci_config *parse_json(const char *json_text, const char *bundle_path,
                              BOOL (*parse)(oci_config *config, json *root))
{
    enum json_tokener_error error;
    json *root = json_tokener_parse_verbose(json_text, &error);
    if (root == NULL || !json_object_is_type(root, json_type_object))
    {
        log_error("config.json: %s", root == NULL && error != json_tokener_success
                                         ? json_tokener_error_desc(error)
                                         : "top level must be an object");
        json_object_put(root);
        return NULL;
    }

    oci_config *config = xcalloc(1, sizeof(*config));
    config->bundle_path = config_strdup(config, bundle_path);

    BOOL ok = parse(config, root);
    json_object_put(root);
    if (!ok)
    {
        free_config(config);
        return NULL;
    }
    return config;
}

oci_config *parse_config(const char *json_text, const char *bundle_path)
{
    return parse_json(json_text, bundle_path, parse_root_object);
}

oci_config *parse_process_json(const char *json_text)
{
    return parse_json(json_text, "/", parse_process);
}

oci_config *parse_resources_json(const char *json_text)
{
    return parse_json(json_text, "/", parse_resources);
}
