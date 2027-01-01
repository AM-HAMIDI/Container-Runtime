#pragma once

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#include "typedefs.h"

/* ====================== Runtime constants ====================== */

#define OCI_CONFIG_FILE_NAME "config.json"
#define OCI_SPEC_VERSION "1.2.1"    /* newest version of the spec that this follows */

/* ====================== Generic structs ====================== */

typedef struct
{
    BOOL is_set;
    int64_t value;
} opt_i64;

typedef struct
{
    BOOL is_set;
    uint64_t value;
} opt_u64;

typedef struct
{
    char **items;           /* NULL-terminated, so it can be passed to execve() */
    size_t count;
} string_list;

typedef struct
{
    char *key;
    char *value;
} key_value;

typedef struct
{
    key_value *items;
    size_t count;
} key_value_list;

/* ====================== process ====================== */

typedef struct
{
    uid_t uid;
    gid_t gid;
    opt_u64 umask;
    gid_t *additional_gids;
    size_t additional_gids_count;
} oci_user;

typedef struct
{
    unsigned int height;
    unsigned int width;
} oci_console_size;

typedef struct
{
    uint64_t bounding;
    uint64_t effective;
    uint64_t inheritable;
    uint64_t permitted;
    uint64_t ambient;
} oci_capabilities;

typedef struct
{
    int resource;
    uint64_t soft;
    uint64_t hard;
} oci_rlimit;

typedef struct
{
    BOOL terminal;
    oci_console_size console_size;
    oci_user user;
    string_list args;
    string_list env;
    char *cwd;
    oci_capabilities capabilities;
    oci_rlimit *rlimits;
    size_t rlimits_count;
    BOOL no_new_privileges;
    opt_i64 oom_score_adj;
    char *apparmor_profile;
    char *selinux_label;
} oci_process;

/* ====================== root, mounts ====================== */

typedef struct
{
    char *path;             /* resolved to an absolute path by the parser */
    BOOL readonly;
} oci_root;

typedef struct
{
    char *destination;
    char *type;
    char *source;
    string_list options;
} oci_mount;

/* ====================== hooks ====================== */

typedef struct
{
    char *path;
    string_list args;
    string_list env;
    opt_i64 timeout;
} oci_hook;

typedef struct
{
    oci_hook *items;
    size_t count;
} oci_hook_list;

typedef struct
{
    oci_hook_list prestart;
    oci_hook_list create_runtime;
    oci_hook_list create_container;
    oci_hook_list start_container;
    oci_hook_list poststart;
    oci_hook_list poststop;
} oci_hooks;

/* ====================== linux: namespaces, id mappings, devices ====================== */

typedef enum
{
    OCI_NS_PID,
    OCI_NS_NETWORK,
    OCI_NS_MOUNT,
    OCI_NS_IPC,
    OCI_NS_UTS,
    OCI_NS_USER,
    OCI_NS_CGROUP,
    OCI_NS_TIME
} oci_namespace_type;

typedef struct
{
    oci_namespace_type type;
    int clone_flag;
    char *path;
} oci_namespace;

typedef struct
{
    uint32_t container_id;
    uint32_t host_id;
    uint32_t size;
} oci_id_mapping;

/* A device node to create inside the container (linux.devices) */
typedef struct
{
    char *path;
    char type;              /* 'c', 'b', 'u' or 'p' */
    int64_t major;
    int64_t minor;
    opt_u64 file_mode;
    opt_u64 uid;
    opt_u64 gid;
} oci_device;

/* =========== linux.resources (cgroups) =========== */

/* A device access rule (linux.resources.devices) */
typedef struct
{
    BOOL allow;
    char type;              /* 'a', 'c' or 'b'; 'a' if absent */
    int64_t major;          /* -1 = any */
    int64_t minor;          /* -1 = any */
    char *access;           /* subset of "rwm"; NULL = "rwm" */
} oci_device_rule;

typedef struct
{
    opt_i64 limit;          /* bytes, -1 = unlimited */
    opt_i64 reservation;
    opt_i64 swap;           /* memory + swap, -1 = unlimited */
    opt_u64 swappiness;
    BOOL disable_oom_killer;
} oci_memory;

typedef struct
{
    opt_u64 shares;
    opt_i64 quota;          /* microseconds per period, -1 = unlimited */
    opt_u64 period;         /* microseconds */
    char *cpus;             /* cpuset, e.g. "0-3" */
    char *mems;
} oci_cpu;

typedef struct
{
    opt_i64 limit;          /* max number of tasks, -1 = unlimited */
} oci_pids;

typedef struct
{
    opt_u64 weight;
} oci_block_io;

typedef struct
{
    oci_device_rule *devices;
    size_t devices_count;
    oci_memory memory;
    oci_cpu cpu;
    oci_pids pids;
    oci_block_io block_io;
    key_value_list unified;    /* raw cgroup v2 files, e.g. "memory.high": "1G" */
} oci_resources;

/* =========== linux.seccomp =========== */

typedef enum
{
    OCI_SECCOMP_ACT_KILL,           /* SCMP_ACT_KILL (kill thread) */
    OCI_SECCOMP_ACT_KILL_PROCESS,
    OCI_SECCOMP_ACT_KILL_THREAD,
    OCI_SECCOMP_ACT_TRAP,
    OCI_SECCOMP_ACT_ERRNO,
    OCI_SECCOMP_ACT_TRACE,
    OCI_SECCOMP_ACT_ALLOW,
    OCI_SECCOMP_ACT_LOG,
    OCI_SECCOMP_ACT_NOTIFY
} oci_seccomp_action;

typedef enum
{
    OCI_SECCOMP_CMP_NE,
    OCI_SECCOMP_CMP_LT,
    OCI_SECCOMP_CMP_LE,
    OCI_SECCOMP_CMP_EQ,
    OCI_SECCOMP_CMP_GE,
    OCI_SECCOMP_CMP_GT,
    OCI_SECCOMP_CMP_MASKED_EQ
} oci_seccomp_operator;

typedef struct
{
    unsigned int index;     /* syscall argument number, 0-5 */
    uint64_t value;
    uint64_t value_two;     /* used by MASKED_EQ */
    oci_seccomp_operator op;
} oci_seccomp_arg;

typedef struct
{
    string_list names;
    oci_seccomp_action action;
    opt_u64 errno_ret;
    oci_seccomp_arg *args;
    size_t args_count;
} oci_seccomp_syscall;

typedef struct
{
    oci_seccomp_action default_action;
    opt_u64 default_errno_ret;
    string_list architectures;     /* e.g. "SCMP_ARCH_X86_64" */
    string_list flags;             /* e.g. "SECCOMP_FILTER_FLAG_LOG" */
    oci_seccomp_syscall *syscalls;
    size_t syscalls_count;
} oci_seccomp;

/* =========== linux =========== */

typedef struct
{
    oci_namespace *namespaces;
    size_t namespaces_count;
    oci_id_mapping *uid_mappings;
    size_t uid_mappings_count;
    oci_id_mapping *gid_mappings;
    size_t gid_mappings_count;
    oci_device *devices;
    size_t devices_count;
    key_value_list sysctl;
    BOOL has_resources;
    oci_resources resources;
    char *cgroups_path;
    BOOL has_seccomp;
    oci_seccomp seccomp;
    char *rootfs_propagation;      /* "private", "slave", "shared", "unbindable" */
    string_list masked_paths;
    string_list readonly_paths;
    char *mount_label;
} oci_linux;

/* =========== config.json (top level) =========== */

typedef struct
{
    struct config_allocation *allocations;  /* everything below is owned by this list */
    char *oci_version;
    char *bundle_path;             /* absolute path of the bundle directory */
    BOOL has_process;              /* process is optional until "start" */
    oci_process process;
    oci_root root;
    char *hostname;
    char *domainname;
    oci_mount *mounts;
    size_t mounts_count;
    oci_hooks hooks;
    key_value_list annotations;
    oci_linux linux_config;        /* "linux" is a predefined macro in GNU C */
} oci_config;
