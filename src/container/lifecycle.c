#define _GNU_SOURCE
#include "lifecycle.h"
#include "cgroups.h"
#include "config_parser.h"
#include "console.h"
#include "container.h"
#include "debug.h"
#include "hooks.h"
#include "network.h"
#include "process.h"
#include "state.h"
#include "storage.h"
#include "systemd.h"
#include "userns.h"
#include "util.h"
#include "verifier.h"

#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define START_SOCKET "start.sock"
#define KILL_TIMEOUT_MS 10000

/* ====================== helpers ====================== */

/* Lock a container against concurrent operations. Closing the descriptor unlocks it. */
static int lock_container(const char *state_root, const char *id)
{
    if (!verify_container_id(id))
        return -1;

    char *path = state_path(state_root, id, NULL);
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT)
        log_error("container '%s' does not exist", id);
    else if (fd < 0)
        log_errno("opening %s", path);
    else if (flock(fd, LOCK_EX | LOCK_NB) != 0)
    {
        log_error("container '%s' is busy with another operation", id);
        close(fd);
        fd = -1;
    }
    free(path);
    return fd;
}

/* The config as it was at creation: later changes in the bundle must have no effect */
static oci_config *load_saved_config(const char *state_root, const container_state *state)
{
    char *path = state_path(state_root, state->id, OCI_CONFIG_FILE_NAME);
    char *content = read_file(path);
    oci_config *config = content != NULL ? parse_config(content, state->bundle) : NULL;
    if (content == NULL)
        log_errno("reading %s", path);
    free(content);
    free(path);
    return config;
}

static BOOL run_runtime_hooks(const char *stage, const oci_hook_list *hooks, const container_state *state,
                              const oci_config *config, BOOL keep_going)
{
    if (hooks->count == 0)
        return TRUE;
    char *json = state_to_json(state, &config->annotations);
    BOOL ok = run_hooks(stage, hooks, json, keep_going);
    free(json);
    return ok;
}

static BOOL kill_process(const container_state *state)
{
    int pidfd = open_container_process(state);
    if (pidfd < 0)
        return TRUE;

    struct pollfd process = {.fd = pidfd, .events = POLLIN};
    syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, NULL, 0);
    BOOL ok = poll(&process, 1, KILL_TIMEOUT_MS) == 1;
    if (!ok)
        log_error("process %d of container '%s' does not exit", state->pid, state->id);
    close(pidfd);
    return ok;
}

/*
    Undo everything that create did, whether or not it got to the end. Keeps the state
    directory if something is left over, so that delete can be tried again.
*/
static BOOL destroy_container(const char *state_root, container_state *state, const oci_config *config)
{
    if (!kill_process(state))
        return FALSE;
    if (state->pid > 0)
        waitpid(state->pid, NULL, WNOHANG);     // only our child during create and run
    state->status = STATUS_STOPPED;

    if (*state->cgroup_path != '\0' && !clean_cgroup(state->cgroup_path))
        return FALSE;
    if (*state->systemd_unit != '\0')
        stop_scope(state->systemd_unit);
    clean_network(state->network_slot);

    char *directory = state_path(state_root, state->id, NULL);
    BOOL ok = remove_tree(directory);
    if (!ok)
        log_errno("removing %s", directory);
    free(directory);

    if (config != NULL)
        run_runtime_hooks("poststop", &config->hooks.poststop, state, config, TRUE);
    return ok;
}

/* ====================== create ====================== */

typedef struct
{
    const create_options *options;
    const oci_config *config;
    container_state *state;
    char *overlay_dir;
    int cgroup_fd;
    int start_socket;
    int sync_socket;            /* our end */
    int master_fd;
} creation;

static BOOL check_options(const create_options *options, const oci_config *config, BOOL is_run)
{
    BOOL terminal = config->has_process && config->process.terminal;
    if (!is_run && terminal && options->console_socket == NULL)
    {
        log_error("process.terminal is set, so create needs --console-socket");
        return FALSE;
    }
    if (!terminal && options->console_socket != NULL)
    {
        log_error("--console-socket needs process.terminal to be set");
        return FALSE;
    }
    if (is_run && !config->has_process)
    {
        log_error("config.json has no process to run");
        return FALSE;
    }
    if (options->network && !creates_namespace(config, OCI_NS_NETWORK))
    {
        log_error("--network needs a new 'network' namespace in the config");
        return FALSE;
    }
    return TRUE;
}

static BOOL create_overlay_directories(creation *context)
{
    const oci_linux *linux_config = &context->config->linux_config;
    uint32_t uid = 0, gid = 0;
    if (linux_config->uid_mappings_count > 0 &&
        (!map_to_host(linux_config->uid_mappings, linux_config->uid_mappings_count, 0, &uid) ||
         !map_to_host(linux_config->gid_mappings, linux_config->gid_mappings_count, 0, &gid)))
    {
        log_error("container ID 0 is not mapped in linux.uidMappings/gidMappings");
        return FALSE;
    }
    context->overlay_dir = state_path(context->options->state_root, context->state->id, "overlay");
    return prepare_overlay(context->overlay_dir, context->config->root.path, uid, gid);
}

static BOOL listen_for_start(creation *context, int state_dir_fd)
{
    struct sockaddr_un address;
    socket_address_at(&address, state_dir_fd, START_SOCKET);

    context->start_socket = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (context->start_socket < 0 ||
        bind(context->start_socket, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(context->start_socket, 1) != 0)
    {
        log_errno("creating the start socket");
        return FALSE;
    }
    return TRUE;
}

/* A process cannot enter a PID namespace itself, only have its next children created in it */
static BOOL set_child_pid_namespace(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    BOOL ok = fd >= 0 && setns(fd, CLONE_NEWPID) == 0;
    if (!ok)
        log_errno("joining pid namespace %s", path);
    if (fd >= 0)
        close(fd);
    return ok;
}

static BOOL spawn_container(creation *context)
{
    const oci_config *config = context->config;
    const oci_namespace *pid_ns = find_namespace(config, OCI_NS_PID);
    BOOL joins_pid_ns = pid_ns != NULL && pid_ns->path != NULL;
    uint64_t flags = 0;
    int sockets[2];

    for (size_t i = 0; i < config->linux_config.namespaces_count; i++)
    {
        const oci_namespace *ns = &config->linux_config.namespaces[i];
        if (ns->path == NULL && ns->type != OCI_NS_CGROUP)
            flags |= (uint64_t)ns->clone_flag;
    }

    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) != 0)
    {
        log_errno("socketpair");
        return FALSE;
    }
    context->sync_socket = sockets[0];
    if (joins_pid_ns && !set_child_pid_namespace(pid_ns->path))
    {
        close(sockets[1]);
        return FALSE;
    }

    pid_t pid = fork_with_flags(flags, context->cgroup_fd);
    if (pid == 0)
    {
        container_arguments arguments = {
            .config = config,
            .id = context->state->id,
            .overlay_dir = context->overlay_dir,
            .keep_keyring = context->options->keep_keyring,
            .sync_socket = sockets[1],
            .start_socket = context->start_socket,
        };
        container_main(&arguments);
    }

    int saved_errno = errno;
    close(sockets[1]);
    if (joins_pid_ns && !set_child_pid_namespace("/proc/self/ns/pid"))
        return FALSE;
    if (pid < 0)
    {
        errno = saved_errno;
        log_errno("creating the container process");
        return FALSE;
    }
    context->state->pid = pid;
    context->state->start_time = process_start_time(pid);
    return TRUE;
}

static BOOL configure_process_from_host(const creation *context)
{
    const oci_config *config = context->config;
    pid_t pid = context->state->pid;

    if (creates_namespace(config, OCI_NS_USER) && !setup_user_mapping(pid, &config->linux_config))
        return FALSE;
    if (config->process.oom_score_adj.is_set)
    {
        char path[64], value[32];
        snprintf(path, sizeof(path), "/proc/%d/oom_score_adj", pid);
        snprintf(value, sizeof(value), "%lld", (long long)config->process.oom_score_adj.value);
        if (!write_file(path, value))
        {
            log_errno("setting process.oomScoreAdj to %s", value);
            return FALSE;
        }
    }
    return TRUE;
}

/* Wait for a message from init; reports the error if it failed instead */
static BOOL wait_for_container(creation *context, char expected)
{
    while (TRUE)
    {
        char message[2304];
        int fd;
        ssize_t length = receive_message(context->sync_socket, message, sizeof(message) - 1, &fd);
        if (length <= 0)
        {
            log_error("the container process died during setup");
            return FALSE;
        }
        message[length] = '\0';

        if (message[0] == MESSAGE_TERMINAL && fd >= 0 && context->master_fd < 0)
            context->master_fd = fd;
        else if (message[0] == expected)
            return TRUE;
        else
        {
            log_error("%s", message + 1);
            return FALSE;
        }
    }
}

static BOOL notify_container(const creation *context, char message)
{
    if (send_message(context->sync_socket, &message, 1, -1))
        return TRUE;
    log_errno("the container process died during setup");
    return FALSE;
}

static BOOL write_pid_file(const char *path, pid_t pid)
{
    char text[16];
    snprintf(text, sizeof(text), "%d", pid);
    if (write_file_atomic(path, text))
        return TRUE;
    log_errno("writing %s", path);
    return FALSE;
}

/* Only record the cgroup once it is ours to remove */
static BOOL create_cgroup(creation *context)
{
    const oci_linux *linux_config = &context->config->linux_config;
    char *path = cgroup_path_for(linux_config->cgroups_path, context->state->id);

    context->cgroup_fd = setup_cgroup(path, &linux_config->resources);
    if (context->cgroup_fd < 0)
    {
        free(path);
        return FALSE;
    }
    free(context->state->cgroup_path);
    context->state->cgroup_path = path;
    return TRUE;
}

static BOOL create_scope(creation *context)
{
    const oci_linux *linux_config = &context->config->linux_config;
    container_state *state = context->state;
    char *slice = NULL, *unit = NULL, *path = NULL;

    if (!parse_systemd_path(linux_config->cgroups_path, state->id, &slice, &unit))
        return FALSE;
    BOOL ok = start_scope(slice, unit, state->pid, &linux_config->resources, &path);
    free(slice);
    if (!ok)
    {
        free(unit);
        return FALSE;
    }
    free(state->systemd_unit);
    free(state->cgroup_path);
    state->systemd_unit = unit;
    state->cgroup_path = path;
    return save_state(context->options->state_root, state) &&
           configure_cgroup(path, &linux_config->resources);
}

/* Each step is undone by destroy_container if a later one fails */
static BOOL perform_creation(creation *context, int state_dir_fd)
{
    const create_options *options = context->options;
    const oci_config *config = context->config;
    container_state *state = context->state;

    if (options->ephemeral && !create_overlay_directories(context))
        return FALSE;
    if (!listen_for_start(context, state_dir_fd))
        return FALSE;

    // systemd creates a scope around an existing process; otherwise the process starts in its cgroup
    if (!options->systemd_cgroup && !create_cgroup(context))
        return FALSE;
    if (!spawn_container(context) || !save_state(options->state_root, state))
        return FALSE;
    if (options->systemd_cgroup && !create_scope(context))
        return FALSE;
    if (!configure_process_from_host(context) ||
        !notify_container(context, MESSAGE_MAPPED) || !wait_for_container(context, MESSAGE_PREPARED))
        return FALSE;

    if (options->network)
    {
        state->network_slot = setup_network(state->pid);
        if (state->network_slot < 0 || !save_state(options->state_root, state))
            return FALSE;
    }

    if (!run_runtime_hooks("prestart", &config->hooks.prestart, state, config, FALSE) ||
        !run_runtime_hooks("createRuntime", &config->hooks.create_runtime, state, config, FALSE) ||
        !notify_container(context, MESSAGE_CONTINUE) || !wait_for_container(context, MESSAGE_CREATED))
        return FALSE;

    if (options->console_socket != NULL && !send_terminal(options->console_socket, context->master_fd))
        return FALSE;
    if (options->pid_file != NULL && !write_pid_file(options->pid_file, state->pid))
        return FALSE;

    state->status = STATUS_CREATED;
    return save_state(options->state_root, state);
}

static void close_if_open(int fd)
{
    if (fd >= 0)
        close(fd);
}

/* Claim the ID by creating its state directory; returns the locked directory */
static int create_state_directory(const create_options *options, const container_state *state, const char *config_text)
{
    if (!make_directories(options->state_root, 0711))
    {
        log_errno("creating %s", options->state_root);
        return -1;
    }

    char *directory = state_path(options->state_root, options->id, NULL);
    int fd = -1;
    if (mkdir(directory, 0711) != 0)
    {
        if (errno == EEXIST)
            log_error("container '%s' already exists", options->id);
        else
            log_errno("creating %s", directory);
    }
    else
    {
        char *config_path = state_path(options->state_root, options->id, OCI_CONFIG_FILE_NAME);
        fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0 || flock(fd, LOCK_EX) != 0 || !write_file_atomic(config_path, config_text) ||
            !save_state(options->state_root, state))
        {
            log_errno("initializing %s", directory);
            close_if_open(fd);
            fd = -1;
            remove_tree(directory);
        }
        free(config_path);
    }
    free(directory);
    return fd;
}

/*
    Socket activation: descriptors that the caller announces in LISTEN_FDS are passed on,
    followed by those of --preserve-fds. Returns FALSE if one of them is not open.
*/
static BOOL pass_descriptors(oci_process *process, unsigned int preserve_fds)
{
    static char count_variable[32], pid_variable[] = "LISTEN_PID=1";
    const char *count_text = getenv("LISTEN_FDS"), *pid_text = getenv("LISTEN_PID");
    int count = count_text != NULL ? atoi(count_text) : 0;

    // LISTEN_PID names the intended receiver; the variables may be inherited by accident
    if (count <= 0 || count > 1024 || (pid_text != NULL && atoi(pid_text) != getpid()))
        return preserve_descriptors(preserve_fds);

    snprintf(count_variable, sizeof(count_variable), "LISTEN_FDS=%d", count);
    char **env = xcalloc(process->env.count + 3, sizeof(char *));
    if (process->env.count > 0)
        memcpy(env, process->env.items, process->env.count * sizeof(char *));
    env[process->env.count++] = count_variable;
    env[process->env.count++] = pid_variable;
    process->env.items = env;       // needed until the process exits
    return preserve_descriptors((unsigned int)count + preserve_fds);
}

/* If created_pid/master_fd are given (by run), the terminal is returned instead of sent */
static BOOL create(const create_options *options, pid_t *created_pid, int *master_fd)
{
    BOOL is_run = created_pid != NULL;
    BOOL ok = FALSE;

    if (!verify_container_id(options->id))
        return FALSE;
    char *bundle = realpath(options->bundle, NULL);
    if (bundle == NULL)
    {
        log_errno("bundle %s", options->bundle);
        return FALSE;
    }

    char *config_path = xasprintf("%s/%s", bundle, OCI_CONFIG_FILE_NAME);
    char *config_text = read_file(config_path);
    if (config_text == NULL)
        log_errno("reading %s", config_path);
    oci_config *config = config_text != NULL ? parse_config(config_text, bundle) : NULL;

    if (config != NULL && verify_config(config) && check_options(options, config, is_run) &&
        pass_descriptors(&config->process, options->preserve_fds))
    {
        container_state *state = xcalloc(1, sizeof(*state));
        state->id = xstrdup(options->id);
        state->oci_version = xstrdup(config->oci_version);
        state->bundle = xstrdup(bundle);
        state->cgroup_path = xstrdup("");
        state->systemd_unit = xstrdup("");
        state->status = STATUS_CREATING;
        state->network_slot = -1;

        creation context = {.options = options, .config = config, .state = state,
                            .cgroup_fd = -1, .start_socket = -1, .sync_socket = -1, .master_fd = -1};
        int state_dir_fd = create_state_directory(options, state, config_text);
        if (state_dir_fd >= 0)
        {
            ok = perform_creation(&context, state_dir_fd);
            if (!ok)
                destroy_container(options->state_root, state, config);
            else if (is_run)
            {
                *created_pid = state->pid;
                // With --console-socket, somebody else is relaying the terminal
                if (options->console_socket == NULL)
                {
                    *master_fd = context.master_fd;
                    context.master_fd = -1;
                }
            }
        }

        close_if_open(context.master_fd);
        close_if_open(context.sync_socket);
        close_if_open(context.start_socket);
        close_if_open(context.cgroup_fd);
        close_if_open(state_dir_fd);
        free(context.overlay_dir);
        free_state(state);
    }

    free_config(config);
    free(config_text);
    free(config_path);
    free(bundle);
    return ok;
}

BOOL create_container(const create_options *options)
{
    return create(options, NULL, NULL);
}

/* ====================== start ====================== */

/* Returns 0 if the program was executed, otherwise the kind of error that init reported */
static char trigger_start(int state_dir_fd)
{
    struct sockaddr_un address;
    socket_address_at(&address, state_dir_fd, START_SOCKET);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0)
    {
        log_errno("contacting the container process");
        close_if_open(fd);
        return MESSAGE_ERROR;
    }

    char message[4096];
    size_t length = 0;
    while (length < sizeof(message) - 1)
    {
        ssize_t count = read(fd, message + length, sizeof(message) - 1 - length);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        length += (size_t)count;
    }
    close(fd);
    message[length] = '\0';
    if (length == 0)
        return 0;
    log_error("%s", message + 1);
    return message[0];
}

static BOOL start_locked(const char *state_root, container_state *state, const oci_config *config, int state_dir_fd)
{
    if (state->status != STATUS_CREATED)
    {
        log_error("cannot start container '%s': it is %s", state->id, status_name(state->status));
        return FALSE;
    }
    if (!config->has_process)
    {
        log_error("cannot start container '%s': its config has no process", state->id);
        return FALSE;
    }

    char failure = trigger_start(state_dir_fd);
    if (failure == MESSAGE_HOOK_ERROR)
        destroy_container(state_root, state, config);
    if (failure != 0)
        return FALSE;

    state->status = STATUS_RUNNING;
    if (!save_state(state_root, state) ||
        !run_runtime_hooks("poststart", &config->hooks.poststart, state, config, FALSE))
    {
        destroy_container(state_root, state, config);
        return FALSE;
    }
    return TRUE;
}

BOOL start_container(const char *state_root, const char *id)
{
    int lock = lock_container(state_root, id);
    if (lock < 0)
        return FALSE;

    container_state *state = load_state(state_root, id);
    oci_config *config = state != NULL ? load_saved_config(state_root, state) : NULL;
    BOOL ok = config != NULL && start_locked(state_root, state, config, lock);

    free_config(config);
    free_state(state);
    close(lock);
    return ok;
}

/* ====================== state, kill, delete ====================== */

BOOL print_container_state(const char *state_root, const char *id)
{
    container_state *state = verify_container_id(id) ? load_state(state_root, id) : NULL;
    oci_config *config = state != NULL ? load_saved_config(state_root, state) : NULL;
    if (config != NULL)
    {
        char *json = state_to_json(state, &config->annotations);
        puts(json);
        free(json);
    }
    BOOL ok = config != NULL;
    free_config(config);
    free_state(state);
    return ok;
}

BOOL kill_container(const char *state_root, const char *id, int signal_number, BOOL all)
{
    container_state *state = verify_container_id(id) ? load_state(state_root, id) : NULL;
    if (state == NULL)
        return FALSE;

    BOOL ok = FALSE;
    int pidfd = open_container_process(state);
    if (all && state->status != STATUS_CREATING)
        ok = signal_cgroup(state->cgroup_path, signal_number);
    else if (state->status == STATUS_CREATING || state->status == STATUS_STOPPED || pidfd < 0)
        // containerd recognizes the words "container not running"
        log_error("cannot kill container '%s': container not running (it is %s)", id,
                  status_name(state->status == STATUS_CREATING ? STATUS_CREATING : STATUS_STOPPED));
    else
    {
        ok = syscall(SYS_pidfd_send_signal, pidfd, signal_number, NULL, 0) == 0;
        if (!ok)
            log_errno("sending signal %d to container '%s'", signal_number, id);
    }
    close_if_open(pidfd);
    free_state(state);
    return ok;
}

BOOL delete_container(const char *state_root, const char *id, BOOL force)
{
    int lock = lock_container(state_root, id);
    if (lock < 0)
        return FALSE;

    BOOL ok = FALSE;
    container_state *state = load_state(state_root, id);
    if (state != NULL && (state->status == STATUS_RUNNING || state->status == STATUS_PAUSED) && !force)
        log_error("cannot delete container '%s': it is %s (use --force to kill it)", id, status_name(state->status));
    else if (state != NULL)
    {
        // "creating" can only mean that create crashed, because we hold the lock
        oci_config *config = load_saved_config(state_root, state);
        ok = destroy_container(state_root, state, config);
        free_config(config);
    }
    free_state(state);
    close(lock);
    return ok;
}

/* ====================== pause, resume, update ====================== */

static BOOL set_frozen(const char *state_root, const char *id, BOOL frozen)
{
    int lock = lock_container(state_root, id);
    if (lock < 0)
        return FALSE;

    BOOL ok = FALSE;
    container_state *state = load_state(state_root, id);
    container_status needed = frozen ? STATUS_RUNNING : STATUS_PAUSED;
    if (state != NULL && state->status != needed)
        log_error("cannot %s container '%s': it is %s", frozen ? "pause" : "resume", id, status_name(state->status));
    else if (state != NULL)
    {
        ok = freeze_cgroup(state->cgroup_path, frozen);
        if (!ok && frozen)
            freeze_cgroup(state->cgroup_path, FALSE);   // do not leave it half frozen
    }
    free_state(state);
    close(lock);
    return ok;
}

BOOL pause_container(const char *state_root, const char *id)
{
    return set_frozen(state_root, id, TRUE);
}

BOOL resume_container(const char *state_root, const char *id)
{
    return set_frozen(state_root, id, FALSE);
}

BOOL update_container(const char *state_root, const char *id, const char *resources_file)
{
    int lock = lock_container(state_root, id);
    if (lock < 0)
        return FALSE;

    const char *path = strcmp(resources_file, "-") == 0 ? "/proc/self/fd/0" : resources_file;
    char *text = read_file(path);
    if (text == NULL)
        log_errno("reading %s", path);
    oci_config *config = text != NULL ? parse_resources_json(text) : NULL;
    container_state *state = config != NULL ? load_state(state_root, id) : NULL;
    BOOL ok = FALSE;

    if (state != NULL && (state->status == STATUS_STOPPED || state->status == STATUS_CREATING))
        log_error("cannot update container '%s': container not running (it is %s)", id, status_name(state->status));
    else if (state != NULL)
    {
        oci_resources *resources = &config->linux_config.resources;
        // systemd first: it writes rounded values, which the exact ones then replace
        ok = verify_resources(resources) && complete_swap_limit(state->cgroup_path, &resources->memory) &&
             (*state->systemd_unit == '\0' || update_scope(state->systemd_unit, resources)) &&
             update_cgroup(state->cgroup_path, resources);
    }
    free_state(state);
    free_config(config);
    free(text);
    close(lock);
    return ok;
}

/* ====================== ps, list ====================== */

static void print_json(struct json_object *value)
{
    puts(json_object_to_json_string_ext(value, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE));
    json_object_put(value);
}

BOOL print_container_processes(const char *state_root, const char *id, BOOL json)
{
    container_state *state = verify_container_id(id) ? load_state(state_root, id) : NULL;
    if (state == NULL)
        return FALSE;

    pid_t *pids;
    size_t count;
    BOOL ok = list_cgroup_processes(state->cgroup_path, &pids, &count);
    struct json_object *array = json_object_new_array();
    if (!ok)
        log_error("container '%s' has no cgroup", id);
    if (ok && !json)
        printf("%-10s %s\n", "PID", "COMMAND");
    for (size_t i = 0; i < count; i++)
    {
        json_object_array_add(array, json_object_new_int(pids[i]));
        if (json)
            continue;
        char *file = xasprintf("/proc/%d/comm", pids[i]);
        char *name = read_file(file);
        if (name != NULL)
            printf("%-10d %s", pids[i], name);
        free(name);
        free(file);
    }
    if (ok && json)
        print_json(array);
    else
        json_object_put(array);
    free(pids);
    free_state(state);
    return ok;
}

BOOL print_container_list(const char *state_root, BOOL json)
{
    size_t count;
    char **ids = list_container_ids(state_root, &count);
    struct json_object *array = json_object_new_array();

    if (!json)
        printf("%-30s %-10s %-10s %s\n", "ID", "PID", "STATUS", "BUNDLE");
    for (size_t i = 0; i < count; i++)
    {
        container_state *state = load_state(state_root, ids[i]);
        free(ids[i]);
        if (state == NULL)
            continue;
        static const key_value_list no_annotations = {0};
        char *text = state_to_json(state, &no_annotations);
        json_object_array_add(array, json_tokener_parse(text));
        free(text);
        if (!json)
            printf("%-30s %-10d %-10s %s\n", state->id, state->status == STATUS_STOPPED ? 0 : state->pid,
                   status_name(state->status), state->bundle);
        free_state(state);
    }
    free(ids);
    if (json)
        print_json(array);
    else
        json_object_put(array);
    return TRUE;
}

/* ====================== run ====================== */

/* A failed hook or a concurrent "delete --force" may already have removed the container */
static void delete_if_present(const char *state_root, const char *id)
{
    char *directory = state_path(state_root, id, NULL);
    if (access(directory, F_OK) == 0)
        delete_container(state_root, id, TRUE);
    free(directory);
}

int run_container(const create_options *options, BOOL detach, BOOL keep)
{
    pid_t pid;
    int master_fd = -1;
    int exit_code = EXIT_FAILURE;

    // Detached, nobody would relay the terminal, so the rules of create apply
    if (!(detach ? create(options, NULL, NULL) : create(options, &pid, &master_fd)))
        return EXIT_FAILURE;

    BOOL started = start_container(options->state_root, options->id);
    if (started && detach)
        return EXIT_SUCCESS;
    if (started)
        exit_code = supervise(pid, master_fd);
    else
        close_if_open(master_fd);

    if (!started || !keep)
        delete_if_present(options->state_root, options->id);
    return exit_code;
}
