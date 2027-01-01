#include "verifier.h"
#include "config_parser.h"
#include "debug.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_CONTAINER_ID_LENGTH 128

static const char *const protected_paths[] = {
    "/", "/bin", "/boot", "/dev", "/etc", "/home", "/lib", "/lib64",
    "/proc", "/root", "/run", "/sbin", "/sys", "/usr", "/var",
};

static BOOL is_absolute(const char *path)
{
    return path != NULL && path[0] == '/';
}

static BOOL has_parent_component(const char *path)
{
    for (const char *match = strstr(path, ".."); match != NULL; match = strstr(match + 2, ".."))
    {
        BOOL starts = match == path || match[-1] == '/';
        BOOL ends = match[2] == '\0' || match[2] == '/';
        if (starts && ends)
            return TRUE;
    }
    return FALSE;
}

BOOL verify_container_id(const char *id)
{
    const char *allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+.-";
    size_t length = strlen(id);

    if (length == 0 || length > MAX_CONTAINER_ID_LENGTH || strspn(id, allowed) != length ||
        id[0] == '.' || id[0] == '-')
    {
        log_error("invalid container ID '%s': use 1-%d of [A-Za-z0-9_+.-], not starting with '.' or '-'",
                  id, MAX_CONTAINER_ID_LENGTH);
        return FALSE;
    }
    return TRUE;
}

static BOOL verify_version(const char *version)
{
    unsigned int major, minor, patch;
    if (sscanf(version, "%u.%u.%u", &major, &minor, &patch) != 3)
    {
        log_error("ociVersion '%s' is not a semantic version", version);
        return FALSE;
    }
    if (major != 1)
    {
        log_error("ociVersion '%s' is not supported (expected 1.x.y)", version);
        return FALSE;
    }
    return TRUE;
}

static BOOL verify_rootfs(const char *path)
{
    struct stat info;
    char resolved[PATH_MAX];

    if (realpath(path, resolved) == NULL || stat(resolved, &info) != 0)
    {
        log_errno("root.path '%s'", path);
        return FALSE;
    }
    if (!S_ISDIR(info.st_mode))
    {
        log_error("root.path '%s' is not a directory", path);
        return FALSE;
    }

    for (size_t i = 0; i < sizeof(protected_paths) / sizeof(protected_paths[0]); i++)
    {
        if (strcmp(resolved, protected_paths[i]) == 0)
        {
            log_error("root.path '%s' is a protected host directory", resolved);
            return FALSE;
        }
    }
    return TRUE;
}

BOOL verify_process(const oci_process *process)
{
    if (process->args.count == 0)
    {
        log_error("process.args must contain at least one entry");
        return FALSE;
    }
    if (!is_absolute(process->cwd))
    {
        log_error("process.cwd '%s' must be an absolute path", process->cwd);
        return FALSE;
    }

    for (size_t i = 0; i < process->rlimits_count; i++)
    {
        if (process->rlimits[i].soft > process->rlimits[i].hard)
        {
            log_error("process.rlimits: soft limit is above the hard limit");
            return FALSE;
        }
        for (size_t j = 0; j < i; j++)
        {
            if (process->rlimits[i].resource == process->rlimits[j].resource)
            {
                log_error("process.rlimits contains duplicate entries");
                return FALSE;
            }
        }
    }
    return TRUE;
}

static BOOL verify_hooks(const oci_hooks *hooks)
{
    const oci_hook_list *const lists[] = {
        &hooks->prestart, &hooks->create_runtime, &hooks->create_container,
        &hooks->start_container, &hooks->poststart, &hooks->poststop,
    };

    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++)
    {
        for (size_t j = 0; j < lists[i]->count; j++)
        {
            const oci_hook *hook = &lists[i]->items[j];
            if (!is_absolute(hook->path))
            {
                log_error("hook path '%s' must be absolute", hook->path);
                return FALSE;
            }
            if (hook->timeout.is_set && hook->timeout.value <= 0)
            {
                log_error("timeout of hook '%s' must be greater than zero", hook->path);
                return FALSE;
            }
        }
    }
    return TRUE;
}

static BOOL verify_namespaces(const oci_config *config)
{
    const oci_linux *linux_config = &config->linux_config;

    for (size_t i = 0; i < linux_config->namespaces_count; i++)
    {
        const oci_namespace *ns = &linux_config->namespaces[i];
        if (find_namespace(config, ns->type) != ns)
        {
            log_error("linux.namespaces contains '%s' twice", namespace_name(ns->type));
            return FALSE;
        }
        if (ns->path != NULL && !is_absolute(ns->path))
        {
            log_error("linux.namespaces: path '%s' must be absolute", ns->path);
            return FALSE;
        }
        if (ns->path != NULL && (ns->type == OCI_NS_USER || ns->type == OCI_NS_MOUNT))
        {
            log_error("joining an existing %s namespace is not supported", namespace_name(ns->type));
            return FALSE;
        }
    }

    // Without its own mount namespace, setting up the rootfs would modify the host
    if (!creates_namespace(config, OCI_NS_MOUNT))
    {
        log_error("linux.namespaces must contain a new 'mount' namespace");
        return FALSE;
    }

    BOOL has_mappings = linux_config->uid_mappings_count > 0 && linux_config->gid_mappings_count > 0;
    BOOL has_any_mapping = linux_config->uid_mappings_count > 0 || linux_config->gid_mappings_count > 0;
    BOOL has_userns = creates_namespace(config, OCI_NS_USER);
    if (has_userns && !has_mappings)
    {
        log_error("a 'user' namespace needs both linux.uidMappings and linux.gidMappings");
        return FALSE;
    }
    if (!has_userns && has_any_mapping)
    {
        log_error("linux.uidMappings/gidMappings need a 'user' namespace");
        return FALSE;
    }

    if ((config->hostname != NULL || config->domainname != NULL) && find_namespace(config, OCI_NS_UTS) == NULL)
    {
        log_error("hostname/domainname need a 'uts' namespace");
        return FALSE;
    }
    return TRUE;
}

/* Only sysctls that are private to one of the container's namespaces are allowed */
static BOOL verify_sysctls(const oci_config *config)
{
    static const char *const ipc_sysctls[] = {
        "kernel.msgmax", "kernel.msgmnb", "kernel.msgmni", "kernel.sem", "kernel.shmall",
        "kernel.shmmax", "kernel.shmmni", "kernel.shm_rmid_forced",
    };

    for (size_t i = 0; i < config->linux_config.sysctl.count; i++)
    {
        const char *key = config->linux_config.sysctl.items[i].key;
        BOOL allowed = FALSE;

        if (strncmp(key, "net.", 4) == 0)
            allowed = find_namespace(config, OCI_NS_NETWORK) != NULL;
        else if (strcmp(key, "kernel.domainname") == 0)
            allowed = find_namespace(config, OCI_NS_UTS) != NULL;
        else if (strncmp(key, "fs.mqueue.", 10) == 0)
            allowed = find_namespace(config, OCI_NS_IPC) != NULL;
        else
        {
            for (size_t j = 0; j < sizeof(ipc_sysctls) / sizeof(ipc_sysctls[0]); j++)
                allowed |= strcmp(key, ipc_sysctls[j]) == 0 && find_namespace(config, OCI_NS_IPC) != NULL;
        }

        if (!allowed || strstr(key, "..") != NULL || strstr(key, "//") != NULL)
        {
            log_error("linux.sysctl '%s' is not private to a namespace of the container", key);
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL verify_path_list(const char *name, const string_list *paths)
{
    for (size_t i = 0; i < paths->count; i++)
    {
        if (!is_absolute(paths->items[i]))
        {
            log_error("%s: '%s' must be an absolute path", name, paths->items[i]);
            return FALSE;
        }
    }
    return TRUE;
}

BOOL verify_resources(const oci_resources *resources)
{
    for (size_t i = 0; i < resources->unified.count; i++)
    {
        const char *key = resources->unified.items[i].key;
        // "cgroup.*" files control the cgroup itself, not a resource
        if (strchr(key, '/') != NULL || strchr(key, '.') == NULL || key[0] == '.' ||
            strncmp(key, "cgroup.", 7) == 0)
        {
            log_error("linux.resources.unified: invalid cgroup file '%s'", key);
            return FALSE;
        }
    }
    if (resources->memory.swappiness.is_set || resources->memory.disable_oom_killer)
    {
        log_error("memory.swappiness and memory.disableOOMKiller do not exist in cgroup v2");
        return FALSE;
    }
    if (resources->memory.swap.value > 0 && resources->memory.limit.is_set &&
        resources->memory.swap.value < resources->memory.limit.value)
    {
        log_error("memory.swap is memory+swap, so it must not be less than memory.limit");
        return FALSE;
    }
    return TRUE;
}

static BOOL verify_linux(const oci_config *config)
{
    const oci_linux *linux_config = &config->linux_config;
    const oci_resources *resources = &linux_config->resources;

    for (size_t i = 0; i < linux_config->devices_count; i++)
    {
        if (!is_absolute(linux_config->devices[i].path))
        {
            log_error("linux.devices: '%s' must be an absolute path", linux_config->devices[i].path);
            return FALSE;
        }
    }
    if (!verify_resources(resources))
        return FALSE;
    if (resources->memory.swap.value > 0 && resources->memory.limit.value <= 0)
    {
        log_error("memory.swap is memory+swap, so it needs a memory.limit");
        return FALSE;
    }
    if (linux_config->cgroups_path != NULL && has_parent_component(linux_config->cgroups_path))
    {
        log_error("linux.cgroupsPath must not contain '..'");
        return FALSE;
    }
    if (linux_config->mount_label != NULL && *linux_config->mount_label != '\0')
    {
        log_error("linux.mountLabel is not supported by this runtime");
        return FALSE;
    }

    const char *propagation = linux_config->rootfs_propagation;
    if (propagation != NULL && *propagation != '\0' && strcmp(propagation, "private") != 0 &&
        strcmp(propagation, "slave") != 0 && strcmp(propagation, "shared") != 0 &&
        strcmp(propagation, "unbindable") != 0)
    {
        log_error("linux.rootfsPropagation '%s' is invalid", propagation);
        return FALSE;
    }

    return verify_path_list("linux.maskedPaths", &linux_config->masked_paths) &&
           verify_path_list("linux.readonlyPaths", &linux_config->readonly_paths);
}

BOOL verify_config(const oci_config *config)
{
    for (size_t i = 0; i < config->mounts_count; i++)
    {
        if (!is_absolute(config->mounts[i].destination))
        {
            log_error("mount destination '%s' must be an absolute path", config->mounts[i].destination);
            return FALSE;
        }
    }

    return verify_version(config->oci_version) &&
           (!config->has_process || verify_process(&config->process)) &&
           verify_hooks(&config->hooks) &&
           verify_namespaces(config) &&
           verify_sysctls(config) &&
           verify_linux(config) &&
           verify_rootfs(config->root.path);
}
