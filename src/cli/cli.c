#define _GNU_SOURCE
#include "cli.h"
#include "debug.h"
#include "exec.h"
#include "runtime_features.h"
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
    OPTION_CWD,
    OPTION_LOG,
    OPTION_LOG_FORMAT,
    OPTION_SYSTEMD_CGROUP,
    OPTION_ROOTLESS,
    OPTION_NO_NEW_KEYRING,
    OPTION_PRESERVE_FDS,
    OPTION_KEEP
};

static const struct option global_options[] = {
    {"root", required_argument, NULL, OPTION_ROOT},
    {"debug", no_argument, NULL, OPTION_DEBUG},
    {"log", required_argument, NULL, OPTION_LOG},
    {"log-format", required_argument, NULL, OPTION_LOG_FORMAT},
    {"systemd-cgroup", no_argument, NULL, OPTION_SYSTEMD_CGROUP},
    {"rootless", required_argument, NULL, OPTION_ROOTLESS},
    {"version", no_argument, NULL, 'v'},
    {"help", no_argument, NULL, 'h'},
    {0},
};
#define CREATE_OPTIONS \
    {"bundle", required_argument, NULL, 'b'}, \
    {"console-socket", required_argument, NULL, OPTION_CONSOLE_SOCKET}, \
    {"pid-file", required_argument, NULL, OPTION_PID_FILE}, \
    {"no-new-keyring", no_argument, NULL, OPTION_NO_NEW_KEYRING}, \
    {"preserve-fds", required_argument, NULL, OPTION_PRESERVE_FDS}, \
    {"ephemeral", no_argument, NULL, OPTION_EPHEMERAL}, \
    {"network", no_argument, NULL, OPTION_NETWORK}
static const struct option create_options_table[] = {CREATE_OPTIONS, {0}};
static const struct option run_options_table[] = {
    CREATE_OPTIONS,
    {"detach", no_argument, NULL, 'd'},
    {"keep", no_argument, NULL, OPTION_KEEP},
    {0},
};
static const struct option kill_options[] = {{"all", no_argument, NULL, 'a'}, {0}};
static const struct option delete_options[] = {{"force", no_argument, NULL, 'f'}, {0}};
static const struct option update_options[] = {{"resources", required_argument, NULL, 'r'}, {0}};
static const struct option format_options[] = {{"format", required_argument, NULL, 'F'}, {0}};
static const struct option exec_options_table[] = {
    {"tty", no_argument, NULL, 't'},
    {"user", required_argument, NULL, 'u'},
    {"env", required_argument, NULL, 'e'},
    {"cwd", required_argument, NULL, OPTION_CWD},
    {"process", required_argument, NULL, 'p'},
    {"detach", no_argument, NULL, 'd'},
    {"console-socket", required_argument, NULL, OPTION_CONSOLE_SOCKET},
    {"pid-file", required_argument, NULL, OPTION_PID_FILE},
    {"preserve-fds", required_argument, NULL, OPTION_PRESERVE_FDS},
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
    {"run", CLI_RUN, "b:d", run_options_table, 1, 2},
    {"start", CLI_START, "", no_options, 1, 1},
    {"state", CLI_STATE, "", no_options, 1, 1},
    {"kill", CLI_KILL, "a", kill_options, 1, 2},
    {"delete", CLI_DELETE, "f", delete_options, 1, 1},
    {"exec", CLI_EXEC, "+tu:e:p:d", exec_options_table, 1, -1},
    {"pause", CLI_PAUSE, "", no_options, 1, 1},
    {"resume", CLI_RESUME, "", no_options, 1, 1},
    {"update", CLI_UPDATE, "r:", update_options, 1, 1},
    {"ps", CLI_PS, "F:", format_options, 1, 1},
    {"list", CLI_LIST, "F:", format_options, 0, 0},
    {"features", CLI_FEATURES, "", no_options, 0, 0},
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

static BOOL parse_choice(const char *option, const char *text, const char *off, const char *on, BOOL *out)
{
    *out = strcmp(text, on) == 0;
    if (*out || strcmp(text, off) == 0)
        return TRUE;
    log_error("invalid value '%s' for %s (expected %s or %s)", text, option, off, on);
    return FALSE;
}

static BOOL parse_count(const char *text, unsigned int *out)
{
    char *end;
    unsigned long value = strtoul(text, &end, 10);
    if (*text < '0' || *text > '9' || *end != '\0' || value > 1024)
    {
        log_error("invalid number of descriptors '%s'", text);
        return FALSE;
    }
    *out = (unsigned int)value;
    return TRUE;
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
    case 'v':
        out->command = CLI_VERSION;
        return TRUE;
    case OPTION_LOG:
        out->log_file = optarg;
        return TRUE;
    case OPTION_LOG_FORMAT:
        return parse_choice("--log-format", optarg, "text", "json", &out->log_json);
    case OPTION_SYSTEMD_CGROUP:
        out->systemd_cgroup = TRUE;
        return TRUE;
    case OPTION_ROOTLESS:
        if (strcmp(optarg, "false") == 0 || strcmp(optarg, "auto") == 0)
            return TRUE;
        log_error("rootless mode is not supported");
        return FALSE;
    case OPTION_NO_NEW_KEYRING:
        out->keep_keyring = TRUE;
        return TRUE;
    case OPTION_PRESERVE_FDS:
        return parse_count(optarg, &out->preserve_fds);
    case OPTION_KEEP:
        out->keep = TRUE;
        return TRUE;
    case 'd':
        out->detach = TRUE;
        return TRUE;
    case 'a':
        out->all = TRUE;
        return TRUE;
    case 'p':
        out->process_file = optarg;
        return TRUE;
    case 'r':
        out->resources_file = optarg;
        return TRUE;
    case 'F':
        return parse_choice("--format", optarg, "table", "json", &out->json);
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
    while ((option = getopt_long(argc, argv, "+hv", global_options, NULL)) != -1)
    {
        if (!apply_option(option, &env_count, out))
            return FALSE;
        if (out->command != CLI_NONE)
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
    {
        // The program comes either from the command line or from --process
        if ((out->process_file != NULL) != (positional == 1))
        {
            log_error("exec needs either a program or --process FILE");
            return FALSE;
        }
        if (out->process_file == NULL && (out->console_socket != NULL) != (out->terminal && out->detach))
        {
            log_error("--console-socket is needed with both --tty and --detach, and only then");
            return FALSE;
        }
        out->args = argv + 1;
    }
    else if (out->command == CLI_UPDATE && out->resources_file == NULL)
    {
        log_error("update needs --resources FILE");
        return FALSE;
    }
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
        .systemd_cgroup = arguments->systemd_cgroup,
        .keep_keyring = arguments->keep_keyring,
        .preserve_fds = arguments->preserve_fds,
    };
    exec_options execution = {
        .state_root = root,
        .id = arguments->id,
        .args = arguments->args,
        .env = arguments->env,
        .cwd = arguments->cwd,
        .user = arguments->user,
        .terminal = arguments->terminal,
        .process_file = arguments->process_file,
        .console_socket = arguments->console_socket,
        .pid_file = arguments->pid_file,
        .detach = arguments->detach,
        .preserve_fds = arguments->preserve_fds,
    };
    BOOL ok = FALSE;

    if (arguments->debug)
        set_log_level(LOG_LEVEL_DEBUG);
    if (arguments->command == CLI_HELP)
    {
        print_help();
        return EXIT_SUCCESS;
    }
    if (arguments->command == CLI_VERSION)
    {
        // Docker and containerd read the version after the word "version"
        printf("ContainerRuntime_C version %s\nspec: %s\n", RUNTIME_VERSION, OCI_SPEC_VERSION);
        return EXIT_SUCCESS;
    }
    if (arguments->command == CLI_FEATURES)
    {
        print_features();
        return EXIT_SUCCESS;
    }
    if (arguments->log_file != NULL && !open_log_file(arguments->log_file, arguments->log_json))
    {
        log_errno("opening the log file %s", arguments->log_file);
        return EXIT_FAILURE;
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
        ok = kill_container(root, arguments->id, arguments->signal_number, arguments->all);
        break;
    case CLI_DELETE:
        ok = delete_container(root, arguments->id, arguments->force);
        break;
    case CLI_EXEC:
        return exec_in_container(&execution);
    case CLI_RUN:
        return run_container(&creation, arguments->detach, arguments->keep);
    case CLI_PAUSE:
        ok = pause_container(root, arguments->id);
        break;
    case CLI_RESUME:
        ok = resume_container(root, arguments->id);
        break;
    case CLI_UPDATE:
        ok = update_container(root, arguments->id, arguments->resources_file);
        break;
    case CLI_PS:
        ok = print_container_processes(root, arguments->id, arguments->json);
        break;
    case CLI_LIST:
        ok = print_container_list(root, arguments->json);
        break;
    default:
        break;
    }
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

void print_help(void)
{
    printf("Usage: ContainerRuntime_C [GLOBAL OPTIONS] COMMAND [OPTIONS] ARGS\n"
           "\n"
           "Commands:\n"
           "  create [OPTIONS] ID [BUNDLE]    create a container without running its program\n"
           "  start ID                        run the program of a created container\n"
           "  state ID                        print the container's state as JSON\n"
           "  kill [--all] ID [SIGNAL]        send a signal (default: TERM) to the first or to all processes\n"
           "  delete [--force] ID             delete a container; --force kills it first\n"
           "  run [OPTIONS] ID [BUNDLE]       create, start, wait for and delete a container\n"
           "  exec [OPTIONS] ID PROGRAM...    run another program in a running container\n"
           "  pause ID, resume ID             suspend and continue all processes\n"
           "  update --resources FILE ID      change limits (linux.resources as JSON; '-' is stdin)\n"
           "  ps [--format json] ID           list the processes of a container\n"
           "  list [--format json]            list all containers\n"
           "  features                        print the supported features as JSON\n"
           "\n"
           "Options of create and run:\n"
           "  -b, --bundle DIR                directory with config.json (default: .)\n"
           "      --console-socket PATH       unix socket that receives the terminal\n"
           "      --pid-file PATH             write the process ID to this file\n"
           "      --no-new-keyring            stay in the caller's session keyring\n"
           "      --preserve-fds N            pass N descriptors, starting with 3, to the program\n"
           "      --ephemeral                 discard changes to the root filesystem\n"
           "      --network                   connect the container to the host with NAT\n"
           "  -d, --detach                    only run: return once the program is running\n"
           "      --keep                      only run: do not delete the container at the end\n"
           "\n"
           "Options of exec:\n"
           "  -t, --tty                       allocate a terminal\n"
           "  -u, --user UID[:GID]            user to run as\n"
           "  -e, --env NAME=VALUE            set a variable (repeatable)\n"
           "      --cwd DIR                   working directory\n"
           "  -p, --process FILE              take everything from an OCI process object instead\n"
           "  -d, --detach                    return once the program is running\n"
           "      --console-socket, --pid-file, --preserve-fds as above\n"
           "\n"
           "Global options:\n"
           "      --root DIR                  where container state is kept (default: %s)\n"
           "      --log FILE                  also write messages to this file\n"
           "      --log-format text|json      format of that file (default: text)\n"
           "      --systemd-cgroup            create cgroups through systemd\n"
           "      --debug                     print debug messages\n"
           "  -v, --version                   show the version\n"
           "  -h, --help                      show this help\n",
           DEFAULT_STATE_ROOT);
}
