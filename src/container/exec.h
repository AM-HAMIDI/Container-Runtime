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
} exec_options;

/* Run an additional program in an existing container. Returns its exit code. */
int exec_in_container(const exec_options *options);
