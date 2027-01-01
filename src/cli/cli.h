#pragma once

#include "typedefs.h"

typedef enum
{
    CLI_NONE,
    CLI_HELP,
    CLI_CREATE,
    CLI_START,
    CLI_STATE,
    CLI_KILL,
    CLI_DELETE,
    CLI_EXEC,
    CLI_RUN
} cli_command;

/* All strings point into argv */
typedef struct
{
    cli_command command;
    BOOL debug;
    const char *state_root;
    const char *id;

    /* create, run */
    const char *bundle;
    const char *console_socket;
    const char *pid_file;
    BOOL ephemeral;
    BOOL network;

    /* kill, delete */
    int signal_number;
    BOOL force;

    /* exec */
    BOOL terminal;
    const char *user;
    const char *cwd;
    char **env;                 /* NULL-terminated; allocated */
    char **args;                /* NULL-terminated */
} cli_arguments;

/* Parse the command line; prints an error and returns FALSE if it is invalid */
BOOL parse_cli(int argc, char **argv, cli_arguments *out);

/* Execute the parsed command. Returns the exit code for the process. */
int run_cli(const cli_arguments *arguments);

void print_help(void);

/* "9", "KILL" or "SIGKILL" -> 9; -1 if invalid */
int parse_signal(const char *text);
