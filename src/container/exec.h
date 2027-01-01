#pragma once

#include "config_typedefs.h"

typedef struct
{
    const char *state_root;
    const char *id;
    char **args;                /* NULL-terminated */
    char **env;                 /* extra KEY=VALUE entries, NULL-terminated */
    const char *cwd;            /* NULL: same as the container's process */
    const char *user;           /* "uid[:gid]"; NULL: same as the container's process */
    BOOL terminal;
    const char *process_file;   /* "process" object that replaces all of the above; may be NULL */
    const char *console_socket; /* receives the terminal; NULL: relay it */
    const char *pid_file;       /* NULL if not given */
    BOOL detach;                /* return as soon as the program runs */
    unsigned int preserve_fds;
} exec_options;

/* Run an additional program in an existing container. Returns its exit code (0 with 'detach'). */
int exec_in_container(const exec_options *options);
