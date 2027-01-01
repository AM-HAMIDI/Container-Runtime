#pragma once

#include "config_typedefs.h"

/* Messages between the runtime and the container's init process during create */
#define MESSAGE_MAPPED 'M'      /* runtime -> init: ID mappings are written */
#define MESSAGE_TERMINAL 'T'    /* init -> runtime: carries the terminal master */
#define MESSAGE_PREPARED 'P'    /* init -> runtime: environment ready, run the hooks */
#define MESSAGE_CONTINUE 'C'    /* runtime -> init: hooks succeeded */
#define MESSAGE_CREATED 'D'     /* init -> runtime: waiting for start */

/* Error messages (see set_error_socket) */
#define MESSAGE_ERROR 'E'
#define MESSAGE_HOOK_ERROR 'H'

typedef struct
{
    const oci_config *config;
    const char *id;
    const char *overlay_dir;    /* NULL without --ephemeral */
    BOOL keep_keyring;          /* stay in the caller's session keyring */
    int sync_socket;            /* to the runtime, until the container is created */
    int start_socket;           /* listening; "start" connects to it */
} container_arguments;

/*
    Main function of the container's first process, running in its new namespaces.
    Sets everything up, waits for "start", then becomes the user's program.
*/
_Noreturn void container_main(const container_arguments *arguments);
