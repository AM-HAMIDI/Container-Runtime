#define _GNU_SOURCE
#include "systemd.h"
#include "cgroups.h"
#include "debug.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>

#define SYSTEMD_NAME "org.freedesktop.systemd1"
#define SYSTEMD_PATH "/org/freedesktop/systemd1"
#define MANAGER_INTERFACE SYSTEMD_NAME ".Manager"
#define DEFAULT_SLICE "system.slice"
#define DEFAULT_PREFIX "container-runtime"
#define JOB_TIMEOUT_SECONDS 30
#define CPUSET_BYTES 1024

BOOL parse_systemd_path(const char *cgroups_path, const char *id, char **slice, char **unit)
{
    if (cgroups_path == NULL || *cgroups_path == '\0')
    {
        *slice = xstrdup(DEFAULT_SLICE);
        *unit = xasprintf("%s-%s.scope", DEFAULT_PREFIX, id);
        return TRUE;
    }

    const char *prefix = strchr(cgroups_path, ':');
    const char *name = prefix != NULL ? strchr(prefix + 1, ':') : NULL;
    if (name == NULL || name[1] == '\0' || strchr(name + 1, ':') != NULL || strchr(cgroups_path, '/') != NULL)
    {
        log_error("linux.cgroupsPath '%s' must have the form 'slice:prefix:name' with --systemd-cgroup",
                  cgroups_path);
        return FALSE;
    }

    int slice_length = (int)(prefix - cgroups_path);
    int prefix_length = (int)(name - prefix - 1);
    *slice = slice_length > 0 ? xasprintf("%.*s", slice_length, cgroups_path) : xstrdup(DEFAULT_SLICE);
    *unit = prefix_length > 0 ? xasprintf("%.*s-%s.scope", prefix_length, prefix + 1, name + 1)
                              : xasprintf("%s.scope", name + 1);
    return TRUE;
}

/* ====================== D-Bus helpers ====================== */

static sd_bus *connect_to_systemd(void)
{
    sd_bus *bus = NULL;
    int result = sd_bus_open_system(&bus);
    // systemd only emits signals, such as JobRemoved, once somebody has subscribed
    if (result >= 0)
        result = sd_bus_call_method(bus, SYSTEMD_NAME, SYSTEMD_PATH, MANAGER_INTERFACE, "Subscribe", NULL, NULL, "");
    if (result < 0)
    {
        errno = -result;
        log_errno("connecting to systemd (needed for --systemd-cgroup)");
        return sd_bus_flush_close_unref(bus);
    }
    return bus;
}

typedef struct
{
    const char *path;       /* NULL until the method call has returned it */
    char finished[256];     /* last finished job */
    char result[32];
} job_watch;

static int on_job_removed(sd_bus_message *message, void *data, sd_bus_error *error)
{
    job_watch *watch = data;
    uint32_t id;
    const char *path, *unit, *result;
    (void)error;

    if (sd_bus_message_read(message, "uoss", &id, &path, &unit, &result) < 0)
        return 0;
    // Other jobs finish as well; do not let them overwrite ours
    if (watch->path != NULL && strcmp(watch->path, path) != 0)
        return 0;
    snprintf(watch->finished, sizeof(watch->finished), "%s", path);
    snprintf(watch->result, sizeof(watch->result), "%s", result);
    return 0;
}

/* Call a method that starts a job, and wait for the job. Takes ownership of 'call'. */
static BOOL run_job(sd_bus *bus, sd_bus_message *call, const char *unit, sd_bus_error *error)
{
    job_watch watch = {0};
    sd_bus_message *reply = NULL;
    sd_bus_slot *slot = NULL;
    BOOL done = FALSE;

    int result = sd_bus_match_signal(bus, &slot, SYSTEMD_NAME, SYSTEMD_PATH, MANAGER_INTERFACE, "JobRemoved",
                                     on_job_removed, &watch);
    if (result >= 0)
        result = sd_bus_call(bus, call, 0, error, &reply);
    if (result >= 0)
        result = sd_bus_message_read(reply, "o", &watch.path);

    time_t deadline = time(NULL) + JOB_TIMEOUT_SECONDS;
    while (result >= 0 && !done)
    {
        // Signals that arrived during the call are queued, so process before waiting
        result = sd_bus_process(bus, NULL);
        done = strcmp(watch.finished, watch.path) == 0;
        if (result == 0 && !done)
        {
            result = sd_bus_wait(bus, 1000000);
            if (result == -EINTR)
                result = 0;
            if (time(NULL) > deadline)
                result = -ETIMEDOUT;
        }
    }

    if (result < 0 && !sd_bus_error_is_set(error))
        sd_bus_error_set_errno(error, result);
    else if (done && strcmp(watch.result, "done") != 0)
    {
        sd_bus_error_setf(error, SD_BUS_ERROR_FAILED, "the job for %s ended with '%s'", unit, watch.result);
        done = FALSE;
    }
    sd_bus_slot_unref(slot);
    sd_bus_message_unref(reply);
    sd_bus_message_unref(call);
    return done;
}

/* ====================== resources ====================== */

static int append_u64(sd_bus_message *message, const char *name, uint64_t value)
{
    return sd_bus_message_append(message, "(sv)", name, "t", value);
}

/* -1 means "unlimited" in the OCI config; systemd spells it as the largest number */
static int append_limit(sd_bus_message *message, const char *name, int64_t value)
{
    return append_u64(message, name, value < 0 ? UINT64_MAX : (uint64_t)value);
}

/* "0-2,5" as a bit mask, which is how systemd represents it */
static int append_cpuset(sd_bus_message *message, const char *name, const char *list)
{
    uint8_t mask[CPUSET_BYTES] = {0};
    size_t size = 0;

    while (*list != '\0')
    {
        char *end;
        unsigned long first = strtoul(list, &end, 10), last = first;
        if (end != list && *end == '-')
        {
            list = end + 1;
            last = strtoul(list, &end, 10);
        }
        if (end == list || (*end != ',' && *end != '\0') || last < first || last >= CPUSET_BYTES * 8)
            return -EINVAL;
        for (unsigned long cpu = first; cpu <= last; cpu++)
            mask[cpu / 8] |= (uint8_t)(1 << cpu % 8);
        if (last / 8 + 1 > size)
            size = last / 8 + 1;
        list = end + (*end == ',');
    }

    int result = sd_bus_message_open_container(message, 'r', "sv");
    if (result >= 0)
        result = sd_bus_message_append(message, "s", name);
    if (result >= 0)
        result = sd_bus_message_open_container(message, 'v', "ay");
    if (result >= 0)
        result = sd_bus_message_append_array(message, 'y', mask, size);
    if (result >= 0)
        result = sd_bus_message_close_container(message);
    return result >= 0 ? sd_bus_message_close_container(message) : result;
}

/*
    The runtime also writes the limits to the cgroup files itself, which is exact where
    systemd rounds. systemd has to know them too, because it rewrites the files at times.
*/
static int append_resources(sd_bus_message *message, const oci_resources *resources)
{
    const oci_memory *memory = &resources->memory;
    const oci_cpu *cpu = &resources->cpu;
    int result = 0;

    if (memory->limit.value != 0)
        result = append_limit(message, "MemoryMax", memory->limit.value);
    if (result >= 0 && memory->reservation.value != 0)
        result = append_limit(message, "MemoryLow", memory->reservation.value);
    if (result >= 0 && memory->swap.value != 0 && (memory->swap.value < 0 || memory->limit.value > 0))
        result = append_limit(message, "MemorySwapMax",
                              memory->swap.value < 0 ? -1 : memory->swap.value - memory->limit.value);
    if (result >= 0 && cpu->shares.value != 0)
        result = append_u64(message, "CPUWeight", cpu_weight_from_shares(cpu->shares.value));
    if (result >= 0 && (cpu->quota.value != 0 || cpu->period.value != 0))
    {
        uint64_t period = cpu->period.value != 0 ? cpu->period.value : 100000;
        uint64_t per_second = UINT64_MAX;
        // systemd only knows multiples of 1% of a CPU; round up, as runc does
        if (cpu->quota.value > 0)
            per_second = ((uint64_t)cpu->quota.value * 1000000 / period + 9999) / 10000 * 10000;
        result = append_u64(message, "CPUQuotaPeriodUSec", period);
        if (result >= 0)
            result = append_u64(message, "CPUQuotaPerSecUSec", per_second);
    }
    if (result >= 0 && cpu->cpus != NULL && *cpu->cpus != '\0')
        result = append_cpuset(message, "AllowedCPUs", cpu->cpus);
    if (result >= 0 && cpu->mems != NULL && *cpu->mems != '\0')
        result = append_cpuset(message, "AllowedMemoryNodes", cpu->mems);
    if (result >= 0 && resources->pids.limit.value != 0)
        result = append_limit(message, "TasksMax", resources->pids.limit.value);
    if (result >= 0 && resources->block_io.weight.value != 0)
        result = append_u64(message, "IOWeight", io_weight_from_blkio(resources->block_io.weight.value));
    return result;
}

/* ====================== scopes ====================== */

static BOOL request_scope(sd_bus *bus, const char *slice, const char *unit, pid_t pid,
                          const oci_resources *resources, sd_bus_error *error)
{
    sd_bus_message *call = NULL;
    int result = sd_bus_message_new_method_call(bus, &call, SYSTEMD_NAME, SYSTEMD_PATH, MANAGER_INTERFACE,
                                                "StartTransientUnit");
    if (result >= 0)
        result = sd_bus_message_append(call, "ss", unit, "replace");
    if (result >= 0)
        result = sd_bus_message_open_container(call, 'a', "(sv)");
    if (result >= 0)
        result = sd_bus_message_append(
            call, "(sv)(sv)(sv)(sv)(sv)",
            "Description", "s", "container of container-runtime",
            "Slice", "s", slice,
            "PIDs", "au", 1, (uint32_t)pid,
            "Delegate", "b", 1,                 // the runtime and the container manage what is below
            "DefaultDependencies", "b", 0);     // containers are stopped by their manager, not at shutdown
    for (size_t i = 0; i < 4 && result >= 0; i++)
    {
        static const char *const accounting[] = {"MemoryAccounting", "CPUAccounting", "IOAccounting", "TasksAccounting"};
        result = sd_bus_message_append(call, "(sv)", accounting[i], "b", 1);
    }
    if (result >= 0)
        result = append_resources(call, resources);
    if (result >= 0)
        result = sd_bus_message_close_container(call);
    if (result >= 0)
        result = sd_bus_message_append(call, "a(sa(sv))", 0);
    if (result < 0)
    {
        sd_bus_error_set_errno(error, result);
        sd_bus_message_unref(call);
        return FALSE;
    }
    return run_job(bus, call, unit, error);
}

static BOOL stop_unit(sd_bus *bus, const char *unit, sd_bus_error *error)
{
    sd_bus_message *call = NULL;
    int result = sd_bus_message_new_method_call(bus, &call, SYSTEMD_NAME, SYSTEMD_PATH, MANAGER_INTERFACE, "StopUnit");
    if (result >= 0)
        result = sd_bus_message_append(call, "ss", unit, "replace");
    if (result < 0)
    {
        sd_bus_error_set_errno(error, result);
        sd_bus_message_unref(call);
        return FALSE;
    }
    return run_job(bus, call, unit, error);
}

static char *query_cgroup(sd_bus *bus, const char *unit, sd_bus_error *error)
{
    sd_bus_message *reply = NULL;
    const char *object;
    char *value = NULL;
    char *result = NULL;

    if (sd_bus_call_method(bus, SYSTEMD_NAME, SYSTEMD_PATH, MANAGER_INTERFACE, "GetUnit", error, &reply, "s", unit) >= 0 &&
        sd_bus_message_read(reply, "o", &object) >= 0 &&
        sd_bus_get_property_string(bus, SYSTEMD_NAME, object, SYSTEMD_NAME ".Scope", "ControlGroup", error, &value) >= 0 &&
        *value == '/')
        result = xstrdup(value);
    free(value);
    sd_bus_message_unref(reply);
    return result;
}

BOOL start_scope(const char *slice, const char *unit, pid_t pid, const oci_resources *resources,
                 char **cgroup_path)
{
    sd_bus *bus = connect_to_systemd();
    if (bus == NULL)
        return FALSE;

    sd_bus_error error = SD_BUS_ERROR_NULL;
    BOOL ok = request_scope(bus, slice, unit, pid, resources, &error);
    if (!ok && sd_bus_error_has_name(&error, SYSTEMD_NAME ".UnitExists"))
    {
        // A failed unit keeps its name until it is reset. One that is running is never touched:
        // it may belong to a container with the same ID below another --root.
        sd_bus_error_free(&error);
        sd_bus_call_method(bus, SYSTEMD_NAME, SYSTEMD_PATH, MANAGER_INTERFACE, "ResetFailedUnit", NULL, NULL,
                           "s", unit);
        ok = request_scope(bus, slice, unit, pid, resources, &error);
    }
    if (ok)
        ok = (*cgroup_path = query_cgroup(bus, unit, &error)) != NULL;
    if (!ok)
        log_error("creating the systemd scope %s: %s", unit, error.message != NULL ? error.message : "no cgroup");
    sd_bus_error_free(&error);
    sd_bus_flush_close_unref(bus);
    return ok;
}

BOOL update_scope(const char *unit, const oci_resources *resources)
{
    sd_bus *bus = connect_to_systemd();
    if (bus == NULL)
        return FALSE;

    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message *call = NULL;
    int result = sd_bus_message_new_method_call(bus, &call, SYSTEMD_NAME, SYSTEMD_PATH, MANAGER_INTERFACE,
                                                "SetUnitProperties");
    if (result >= 0)
        result = sd_bus_message_append(call, "sb", unit, 1);
    if (result >= 0)
        result = sd_bus_message_open_container(call, 'a', "(sv)");
    if (result >= 0)
        result = append_resources(call, resources);
    if (result >= 0)
        result = sd_bus_message_close_container(call);
    if (result >= 0)
        result = sd_bus_call(bus, call, 0, &error, NULL);
    if (result < 0)
        log_error("updating the systemd scope %s: %s", unit,
                  error.message != NULL ? error.message : strerror(-result));
    sd_bus_error_free(&error);
    sd_bus_message_unref(call);
    sd_bus_flush_close_unref(bus);
    return result >= 0;
}

void stop_scope(const char *unit)
{
    sd_bus *bus = connect_to_systemd();
    if (bus == NULL)
        return;
    // Usually the scope is gone already, because systemd removes it with its last process
    sd_bus_error error = SD_BUS_ERROR_NULL;
    if (!stop_unit(bus, unit, &error))
        log_debug("stopping %s: %s", unit, error.message != NULL ? error.message : "failed");
    sd_bus_error_free(&error);
    // After an out-of-memory kill the scope has failed, and systemd keeps it until it is reset. It
    // could be told not to (CollectMode), but then the cgroup may be gone before containerd has
    // read from it that memory ran out.
    sd_bus_call_method(bus, SYSTEMD_NAME, SYSTEMD_PATH, MANAGER_INTERFACE, "ResetFailedUnit", NULL, NULL, "s", unit);
    sd_bus_flush_close_unref(bus);
}
