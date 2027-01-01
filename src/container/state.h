#pragma once

#include <sys/types.h>

#include "config_typedefs.h"

#define DEFAULT_STATE_ROOT "/run/container-runtime"

typedef enum
{
    STATUS_CREATING,
    STATUS_CREATED,
    STATUS_RUNNING,
    STATUS_STOPPED
} container_status;

/* Everything later commands need to know about a container; stored as state.json */
typedef struct
{
    char *id;
    char *oci_version;
    char *bundle;
    char *cgroup_path;
    container_status status;
    pid_t pid;
    unsigned long long start_time;  /* of pid, to detect that the PID was reused */
    int network_slot;               /* -1 if the runtime did not set up networking */
} container_state;

const char *status_name(container_status status);

/* <state_root>/<id>[/<file>]; 'file' may be NULL. Caller frees. */
char *state_path(const char *state_root, const char *id, const char *file);

BOOL save_state(const char *state_root, const container_state *state);

/*
    Load a container's state. The status is refreshed: a container whose process is
    gone is reported as stopped. Logs an error and returns NULL if it does not exist.
*/
container_state *load_state(const char *state_root, const char *id);
void free_state(container_state *state);

/* The state document defined by the OCI spec. Caller frees. */
char *state_to_json(const container_state *state, const key_value_list *annotations);

/* Start time of a live process, or 0 if it does not exist or is a zombie */
unsigned long long process_start_time(pid_t pid);

/* A pidfd for the container process, or -1 if it is no longer running */
int open_container_process(const container_state *state);
