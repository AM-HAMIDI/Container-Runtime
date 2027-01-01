#include "seccomp_filter.h"
#include "debug.h"

#include <errno.h>
#include <seccomp.h>
#include <string.h>

/* The OCI names are the libseccomp ones plus a "SCMP_ARCH_" prefix in upper case */
static BOOL add_architecture(scmp_filter_ctx filter, const char *name)
{
    const char *prefix = "SCMP_ARCH_";
    char lower[32] = "";

    if (strncmp(name, prefix, strlen(prefix)) == 0)
    {
        const char *suffix = name + strlen(prefix);
        for (size_t i = 0; suffix[i] != '\0' && i < sizeof(lower) - 1; i++)
            lower[i] = (suffix[i] >= 'A' && suffix[i] <= 'Z') ? (char)(suffix[i] + 32) : suffix[i];
    }

    uint32_t token = seccomp_arch_resolve_name(lower);
    if (token == 0)
    {
        log_error("unknown seccomp architecture '%s'", name);
        return FALSE;
    }

    int result = seccomp_arch_add(filter, token);
    if (result != 0 && result != -EEXIST)
    {
        errno = -result;
        log_errno("adding seccomp architecture '%s'", name);
        return FALSE;
    }
    return TRUE;
}

static uint32_t translate_action(oci_seccomp_action action, const opt_u64 *errno_ret)
{
    uint32_t code = errno_ret->is_set ? (uint32_t)errno_ret->value : EPERM;

    switch (action)
    {
    case OCI_SECCOMP_ACT_ALLOW:
        return SCMP_ACT_ALLOW;
    case OCI_SECCOMP_ACT_ERRNO:
        return SCMP_ACT_ERRNO(code);
    case OCI_SECCOMP_ACT_TRACE:
        return SCMP_ACT_TRACE(code);
    case OCI_SECCOMP_ACT_LOG:
        return SCMP_ACT_LOG;
    case OCI_SECCOMP_ACT_TRAP:
        return SCMP_ACT_TRAP;
    case OCI_SECCOMP_ACT_KILL_PROCESS:
        return SCMP_ACT_KILL_PROCESS;
    default:
        return SCMP_ACT_KILL_THREAD;
    }
}

static struct scmp_arg_cmp translate_arg(const oci_seccomp_arg *arg)
{
    static const enum scmp_compare operators[] = {
        [OCI_SECCOMP_CMP_NE] = SCMP_CMP_NE, [OCI_SECCOMP_CMP_LT] = SCMP_CMP_LT,
        [OCI_SECCOMP_CMP_LE] = SCMP_CMP_LE, [OCI_SECCOMP_CMP_EQ] = SCMP_CMP_EQ,
        [OCI_SECCOMP_CMP_GE] = SCMP_CMP_GE, [OCI_SECCOMP_CMP_GT] = SCMP_CMP_GT,
        [OCI_SECCOMP_CMP_MASKED_EQ] = SCMP_CMP_MASKED_EQ,
    };
    struct scmp_arg_cmp result = {
        .arg = arg->index, .op = operators[arg->op], .datum_a = arg->value, .datum_b = arg->value_two};
    return result;
}

static BOOL add_rule(scmp_filter_ctx filter, const oci_seccomp_syscall *rule, uint32_t default_action)
{
    uint32_t action = translate_action(rule->action, &rule->errno_ret);
    struct scmp_arg_cmp args[6];
    BOOL used[6] = {FALSE};
    BOOL repeated_index = FALSE;

    // libseccomp refuses rules that do not change anything
    if (action == default_action)
        return TRUE;

    for (size_t i = 0; i < rule->args_count; i++)
    {
        repeated_index |= used[rule->args[i].index];
        used[rule->args[i].index] = TRUE;
    }

    for (size_t i = 0; i < rule->names.count; i++)
    {
        const char *name = rule->names.items[i];
        int number = seccomp_syscall_resolve_name(name);
        int result = 0;

        if (number == __NR_SCMP_ERROR)
        {
            log_debug("seccomp: skipping unknown syscall '%s'", name);
            continue;
        }

        if (repeated_index)
        {
            // libseccomp cannot AND two tests of one argument; like runc, treat them as alternatives
            for (size_t j = 0; j < rule->args_count && result == 0; j++)
            {
                args[0] = translate_arg(&rule->args[j]);
                result = seccomp_rule_add_array(filter, action, number, 1, args);
            }
        }
        else
        {
            for (size_t j = 0; j < rule->args_count; j++)
                args[j] = translate_arg(&rule->args[j]);
            result = seccomp_rule_add_array(filter, action, number, (unsigned int)rule->args_count, args);
        }

        if (result != 0)
        {
            errno = -result;
            log_errno("adding seccomp rule for '%s'", name);
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL set_flag(scmp_filter_ctx filter, const char *name)
{
    enum scmp_filter_attr attribute;

    if (strcmp(name, "SECCOMP_FILTER_FLAG_TSYNC") == 0)
        attribute = SCMP_FLTATR_CTL_TSYNC;
    else if (strcmp(name, "SECCOMP_FILTER_FLAG_LOG") == 0)
        attribute = SCMP_FLTATR_CTL_LOG;
    else if (strcmp(name, "SECCOMP_FILTER_FLAG_SPEC_ALLOW") == 0)
        attribute = SCMP_FLTATR_CTL_SSB;
    else
    {
        log_error("seccomp flag '%s' is not supported", name);
        return FALSE;
    }

    int result = seccomp_attr_set(filter, attribute, 1);
    if (result != 0)
    {
        errno = -result;
        log_errno("setting seccomp flag '%s'", name);
        return FALSE;
    }
    return TRUE;
}

static BOOL build_and_load(scmp_filter_ctx filter, const oci_seccomp *config, uint32_t default_action)
{
    if (seccomp_attr_set(filter, SCMP_FLTATR_CTL_NNP, 0) != 0)
    {
        log_error("seccomp: cannot configure the filter");
        return FALSE;
    }

    for (size_t i = 0; i < config->architectures.count; i++)
    {
        if (!add_architecture(filter, config->architectures.items[i]))
            return FALSE;
    }
    for (size_t i = 0; i < config->flags.count; i++)
    {
        if (!set_flag(filter, config->flags.items[i]))
            return FALSE;
    }
    for (size_t i = 0; i < config->syscalls_count; i++)
    {
        if (!add_rule(filter, &config->syscalls[i], default_action))
            return FALSE;
    }

    int result = seccomp_load(filter);
    if (result != 0)
    {
        errno = -result;
        log_errno("loading the seccomp filter");
        return FALSE;
    }
    return TRUE;
}

BOOL setup_seccomp(const oci_seccomp *config)
{
    uint32_t default_action = translate_action(config->default_action, &config->default_errno_ret);
    scmp_filter_ctx filter = seccomp_init(default_action);
    if (filter == NULL)
    {
        log_error("seccomp: cannot create a filter");
        return FALSE;
    }

    BOOL ok = build_and_load(filter, config, default_action);
    seccomp_release(filter);
    return ok;
}
