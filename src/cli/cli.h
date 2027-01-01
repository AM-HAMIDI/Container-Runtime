#pragma once

#include "typedefs.h"

typedef enum
{
    CLI_NONE,
    CLI_HELP,
    CLI_VERSION,
    CLI_FEATURES,
    CLI_CREATE,
    CLI_START,
    CLI_STATE,
    CLI_KILL,
    CLI_DELETE,
    CLI_EXEC,
    CLI_RUN,
    CLI_PAUSE,
    CLI_RESUME,
    CLI_UPDATE,
    CLI_PS,
    CLI_LIST
} cli_command;

/* All strings point into argv */
typedef struct
{
    cli_command command;
    BOOL debug;
    const char *log_file;
    BOOL log_json;
    BOOL systemd_cgroup;
    const char *state_root;
    const char *id;

    /* create, run, exec */
    const char *console_socket;
    const char *pid_file;
    unsigned int preserve_fds;
    BOOL detach;                /* not create */

    /* create, run */
    const char *bundle;
    BOOL keep;
    BOOL keep_keyring;
    BOOL ephemeral;
    BOOL network;

    /* kill, delete */
    int signal_number;
    BOOL force;
    BOOL all;

    /* exec */
    BOOL terminal;
    const char *user;
    const char *cwd;
    char **env;                 /* NULL-terminated; allocated */
    char **args;                /* NULL-terminated */
    const char *process_file;

    /* update */
    const char *resources_file;

    /* ps, list */
    BOOL json;
} cli_arguments;

/* Parse the command line; prints an error and returns FALSE if it is invalid */
BOOL parse_cli(int argc, char **argv, cli_arguments *out);

/* Execute the parsed command. Returns the exit code for the process. */
int run_cli(const cli_arguments *arguments);

void print_help(void);

/* "9", "KILL" or "SIGKILL" -> 9; -1 if invalid */
int parse_signal(const char *text);
