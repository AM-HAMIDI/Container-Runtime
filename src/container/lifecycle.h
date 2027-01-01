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
} create_options;

BOOL create_container(const create_options *options);
BOOL start_container(const char *state_root, const char *id);
BOOL print_container_state(const char *state_root, const char *id);
BOOL kill_container(const char *state_root, const char *id, int signal_number);
BOOL delete_container(const char *state_root, const char *id, BOOL force);

/* create + start + wait + delete. Returns the exit code of the container's process. */
int run_container(const create_options *options);
