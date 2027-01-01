#define _GNU_SOURCE
#include "cli.h"
#include "debug.h"
#include "exec.h"
#include "lifecycle.h"
#include "state.h"
#include "util.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum
{
    OPTION_ROOT = 256,
    OPTION_DEBUG,
    OPTION_CONSOLE_SOCKET,
    OPTION_PID_FILE,
    OPTION_EPHEMERAL,
    OPTION_NETWORK,
    OPTION_CWD
};

static const struct option global_options[] = {
    {"root", required_argument, NULL, OPTION_ROOT},
    {"debug", no_argument, NULL, OPTION_DEBUG},
    {"help", no_argument, NULL, 'h'},
    {0},
};
static const struct option create_options_table[] = {
    {"bundle", required_argument, NULL, 'b'},
    {"console-socket", required_argument, NULL, OPTION_CONSOLE_SOCKET},
    {"pid-file", required_argument, NULL, OPTION_PID_FILE},
    {"ephemeral", no_argument, NULL, OPTION_EPHEMERAL},
    {"network", no_argument, NULL, OPTION_NETWORK},
    {0},
};
static const struct option delete_options[] = {{"force", no_argument, NULL, 'f'}, {0}};
static const struct option exec_options_table[] = {
    {"tty", no_argument, NULL, 't'},
    {"user", required_argument, NULL, 'u'},
    {"env", required_argument, NULL, 'e'},
    {"cwd", required_argument, NULL, OPTION_CWD},
    {0},
};
static const struct option no_options[] = {{0}};

/* A leading '+' stops at the first positional argument: what follows belongs to the program */
static const struct
{
    const char *name;
    cli_command command;
    const char *short_options;
    const struct option *long_options;
    int min_positional, max_positional;     /* -1 = unlimited */
} commands[] = {
    {"create", CLI_CREATE, "b:", create_options_table, 1, 2},
    {"run", CLI_RUN, "b:", create_options_table, 1, 2},
    {"start", CLI_START, "", no_options, 1, 1},
    {"state", CLI_STATE, "", no_options, 1, 1},
    {"kill", CLI_KILL, "", no_options, 1, 2},
    {"delete", CLI_DELETE, "f", delete_options, 1, 1},
    {"exec", CLI_EXEC, "+tu:e:", exec_options_table, 2, -1},
};

int parse_signal(const char *text)
{
    char *end;
    long number = strtol(text, &end, 10);
    if (*text != '\0' && *end == '\0')
        return number > 0 && number < NSIG ? (int)number : -1;

    if (strncmp(text, "SIG", 3) == 0)
        text += 3;
    for (int i = 1; i < NSIG; i++)
    {
        const char *name = sigabbrev_np(i);
        if (name != NULL && strcmp(name, text) == 0)
            return i;
    }
    return -1;
}

static BOOL apply_option(int option, size_t *env_count, cli_arguments *out)
{
    switch (option)
    {
    case 'h':
        out->command = CLI_HELP;
        return TRUE;
    case OPTION_ROOT:
        out->state_root = optarg;
        return TRUE;
    case OPTION_DEBUG:
        out->debug = TRUE;
        return TRUE;
    case 'b':
        out->bundle = optarg;
        return TRUE;
    case OPTION_CONSOLE_SOCKET:
        out->console_socket = optarg;
        return TRUE;
    case OPTION_PID_FILE:
        out->pid_file = optarg;
        return TRUE;
    case OPTION_EPHEMERAL:
        out->ephemeral = TRUE;
        return TRUE;
    case OPTION_NETWORK:
        out->network = TRUE;
        return TRUE;
    case 'f':
        out->force = TRUE;
        return TRUE;
    case 't':
        out->terminal = TRUE;
        return TRUE;
    case 'u':
        out->user = optarg;
        return TRUE;
    case OPTION_CWD:
        out->cwd = optarg;
        return TRUE;
    case 'e':
        if (strchr(optarg, '=') == NULL || optarg[0] == '=')
        {
            log_error("invalid variable '%s' (expected NAME=VALUE)", optarg);
            return FALSE;
        }
        out->env[(*env_count)++] = optarg;
        return TRUE;
    default:
        return FALSE;       // getopt has printed a message
    }
}

BOOL parse_cli(int argc, char **argv, cli_arguments *out)
{
    int option;
    size_t env_count = 0;

    memset(out, 0, sizeof(*out));
    out->state_root = DEFAULT_STATE_ROOT;
    out->bundle = ".";
    out->signal_number = SIGTERM;
    out->env = xcalloc((size_t)argc + 1, sizeof(char *));

    optind = 0;     // restart getopt: it keeps state between calls
    while ((option = getopt_long(argc, argv, "+h", global_options, NULL)) != -1)
    {
        if (!apply_option(option, &env_count, out))
            return FALSE;
        if (out->command == CLI_HELP)
            return TRUE;
    }
    if (out->state_root[0] != '/')
    {
        log_error("--root must be an absolute path");
        return FALSE;
    }
    if (optind >= argc)
    {
        log_error("no command given (see --help)");
        return FALSE;
    }
    argc -= optind;
    argv += optind;

    size_t index = 0, commands_count = sizeof(commands) / sizeof(commands[0]);
    while (index < commands_count && strcmp(commands[index].name, argv[0]) != 0)
        index++;
    if (index == commands_count)
    {
        log_error("unknown command '%s' (see --help)", argv[0]);
        return FALSE;
    }
    out->command = commands[index].command;

    optind = 0;
    while ((option = getopt_long(argc, argv, commands[index].short_options, commands[index].long_options, NULL)) != -1)
    {
        if (!apply_option(option, &env_count, out))
            return FALSE;
    }

    int positional = argc - optind;
    argv += optind;
    if (positional < commands[index].min_positional ||
        (commands[index].max_positional >= 0 && positional > commands[index].max_positional))
    {
        log_error("wrong number of arguments for '%s' (see --help)", commands[index].name);
        return FALSE;
    }

    out->id = argv[0];
    if (out->command == CLI_EXEC)
        out->args = argv + 1;
    else if (out->command == CLI_KILL && positional == 2)
    {
        out->signal_number = parse_signal(argv[1]);
        if (out->signal_number < 0)
        {
            log_error("invalid signal '%s'", argv[1]);
            return FALSE;
        }
    }
    else if (positional == 2)
        out->bundle = argv[1];      // the form used by the spec: create <id> <bundle>
    return TRUE;
}

int run_cli(const cli_arguments *arguments)
{
    const char *root = arguments->state_root;
    create_options creation = {
        .state_root = root,
        .id = arguments->id,
        .bundle = arguments->bundle,
        .console_socket = arguments->console_socket,
        .pid_file = arguments->pid_file,
        .ephemeral = arguments->ephemeral,
        .network = arguments->network,
    };
    exec_options execution = {
        .state_root = root,
        .id = arguments->id,
        .args = arguments->args,
        .env = arguments->env,
        .cwd = arguments->cwd,
        .user = arguments->user,
        .terminal = arguments->terminal,
    };
    BOOL ok = FALSE;

    if (arguments->debug)
        set_log_level(LOG_LEVEL_DEBUG);
    if (arguments->command == CLI_HELP)
    {
        print_help();
        return EXIT_SUCCESS;
    }
    if (geteuid() != 0)
    {
        log_error("this command must be run as root");
        return EXIT_FAILURE;
    }

    switch (arguments->command)
    {
    case CLI_CREATE:
        ok = create_container(&creation);
        break;
    case CLI_START:
        ok = start_container(root, arguments->id);
        break;
    case CLI_STATE:
        ok = print_container_state(root, arguments->id);
        break;
    case CLI_KILL:
        ok = kill_container(root, arguments->id, arguments->signal_number);
        break;
    case CLI_DELETE:
        ok = delete_container(root, arguments->id, arguments->force);
        break;
    case CLI_EXEC:
        return exec_in_container(&execution);
    case CLI_RUN:
        return run_container(&creation);
    default:
        break;
    }
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

void print_help(void)
{
    printf("Usage: ContainerRuntime_C [--root DIR] [--debug] COMMAND [OPTIONS] ARGS\n"
           "\n"
           "Commands:\n"
           "  create [OPTIONS] ID [BUNDLE]    create a container without running its program\n"
           "  start ID                        run the program of a created container\n"
           "  state ID                        print the container's state as JSON\n"
           "  kill ID [SIGNAL]                send a signal (default: TERM)\n"
           "  delete [--force] ID             delete a container; --force kills it first\n"
           "  run [OPTIONS] ID [BUNDLE]       create, start, wait for and delete a container\n"
           "  exec [OPTIONS] ID PROGRAM...    run another program in a running container\n"
           "\n"
           "Options of create and run:\n"
           "  -b, --bundle DIR                directory with config.json (default: .)\n"
           "      --console-socket PATH       unix socket that receives the terminal\n"
           "      --pid-file PATH             write the process ID to this file\n"
           "      --ephemeral                 discard changes to the root filesystem\n"
           "      --network                   connect the container to the host with NAT\n"
           "\n"
           "Options of exec:\n"
           "  -t, --tty                       allocate a terminal\n"
           "  -u, --user UID[:GID]            user to run as\n"
           "  -e, --env NAME=VALUE            set a variable (repeatable)\n"
           "      --cwd DIR                   working directory\n"
           "\n"
           "Global options:\n"
           "      --root DIR                  where container state is kept (default: %s)\n"
           "      --debug                     print debug messages\n"
           "  -h, --help                      show this help\n",
           DEFAULT_STATE_ROOT);
}
