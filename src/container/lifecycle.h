#pragma once

#include "typedefs.h"

/* The operations of the OCI runtime spec. All of them log their own errors. */

typedef struct
{
    const char *state_root;
    const char *id;
    const char *bundle;
    const char *console_socket; /* NULL if not given */
    const char *pid_file;       /* NULL if not given */
    BOOL ephemeral;
    BOOL network;
    BOOL systemd_cgroup;        /* create the cgroup through systemd */
    BOOL keep_keyring;          /* do not create a new session keyring */
    unsigned int preserve_fds;  /* descriptors 3, 4, ... to pass to the program */
} create_options;

BOOL create_container(const create_options *options);
BOOL start_container(const char *state_root, const char *id);
BOOL print_container_state(const char *state_root, const char *id);

/* With 'all', signal every process of the container, even if the first one is gone */
BOOL kill_container(const char *state_root, const char *id, int signal_number, BOOL all);
BOOL delete_container(const char *state_root, const char *id, BOOL force);

/* create + start + wait + delete. Returns the exit code of the container's process.
   'detach' returns after start instead of waiting; 'keep' leaves out the delete. */
int run_container(const create_options *options, BOOL detach, BOOL keep);

/* ====================== Not in the spec, but used by Docker ====================== */

BOOL pause_container(const char *state_root, const char *id);
BOOL resume_container(const char *state_root, const char *id);

/* Change limits. 'resources_file' has a linux.resources object; "-" is stdin. */
BOOL update_container(const char *state_root, const char *id, const char *resources_file);

/* Print the host PIDs of all processes in the container */
BOOL print_container_processes(const char *state_root, const char *id, BOOL json);
BOOL print_container_list(const char *state_root, BOOL json);
