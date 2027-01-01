#include "device_filter.h"
#include "debug.h"
#include "util.h"

#include <errno.h>
#include <linux/bpf.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAX_INSTRUCTIONS_PER_RULE 9

/* Devices every container may use, whatever the config says (same list as runc) */
static const oci_device_rule default_rules[] = {
    {TRUE, 'c', -1, -1, "m"},   {TRUE, 'b', -1, -1, "m"},   /* mknod only */
    {TRUE, 'c', 1, 3, NULL},    {TRUE, 'c', 1, 5, NULL},    /* null, zero */
    {TRUE, 'c', 1, 7, NULL},    {TRUE, 'c', 1, 8, NULL},    /* full, random */
    {TRUE, 'c', 1, 9, NULL},    {TRUE, 'c', 5, 0, NULL},    /* urandom, tty */
    {TRUE, 'c', 5, 1, NULL},    {TRUE, 'c', 5, 2, NULL},    /* console, ptmx */
    {TRUE, 'c', 136, -1, NULL},                             /* pts */
};
#define DEFAULT_RULES_COUNT (sizeof(default_rules) / sizeof(default_rules[0]))

typedef struct
{
    struct bpf_insn *instructions;
    size_t count;
} program;

static void emit(program *out, uint8_t code, uint8_t dst, uint8_t src, int16_t offset, int32_t immediate)
{
    struct bpf_insn *instruction = &out->instructions[out->count++];
    instruction->code = code;
    instruction->dst_reg = dst;
    instruction->src_reg = src;
    instruction->off = offset;
    instruction->imm = immediate;
}

static void emit_return(program *out, BOOL allow)
{
    emit(out, BPF_ALU64 | BPF_MOV | BPF_K, BPF_REG_0, 0, 0, allow);
    emit(out, BPF_JMP | BPF_EXIT, 0, 0, 0, 0);
}

static int32_t access_mask(const char *access)
{
    if (access == NULL)
        return BPF_DEVCG_ACC_READ | BPF_DEVCG_ACC_WRITE | BPF_DEVCG_ACC_MKNOD;
    return (strchr(access, 'r') ? BPF_DEVCG_ACC_READ : 0) |
           (strchr(access, 'w') ? BPF_DEVCG_ACC_WRITE : 0) |
           (strchr(access, 'm') ? BPF_DEVCG_ACC_MKNOD : 0);
}

/*
    R2 = device type, R3 = requested access, R4 = major, R5 = minor, R1 = scratch.
    Returns TRUE if the rule matches everything, i.e. nothing after it is reachable.
*/
static BOOL emit_rule(program *out, const oci_device_rule *rule)
{
    int32_t mask = access_mask(rule->access);
    BOOL any_access = mask == access_mask(NULL);
    size_t jumps[4];
    size_t jump_count = 0;

    if (rule->type != 'a')
    {
        jumps[jump_count++] = out->count;
        emit(out, BPF_JMP32 | BPF_JNE | BPF_K, BPF_REG_2, 0, 0,
             rule->type == 'b' ? BPF_DEVCG_DEV_BLOCK : BPF_DEVCG_DEV_CHAR);
    }
    if (!any_access)
    {
        emit(out, BPF_ALU | BPF_MOV | BPF_X, BPF_REG_1, BPF_REG_3, 0, 0);
        // Allow: every requested bit must be covered. Deny: one forbidden bit is enough.
        emit(out, BPF_ALU | BPF_AND | BPF_K, BPF_REG_1, 0, 0, rule->allow ? ~mask : mask);
        jumps[jump_count++] = out->count;
        emit(out, BPF_JMP32 | (rule->allow ? BPF_JNE : BPF_JEQ) | BPF_K, BPF_REG_1, 0, 0, 0);
    }
    if (rule->major >= 0)
    {
        jumps[jump_count++] = out->count;
        emit(out, BPF_JMP32 | BPF_JNE | BPF_K, BPF_REG_4, 0, 0, (int32_t)rule->major);
    }
    if (rule->minor >= 0)
    {
        jumps[jump_count++] = out->count;
        emit(out, BPF_JMP32 | BPF_JNE | BPF_K, BPF_REG_5, 0, 0, (int32_t)rule->minor);
    }
    emit_return(out, rule->allow);

    // Mismatches continue with the next rule
    for (size_t i = 0; i < jump_count; i++)
        out->instructions[jumps[i]].off = (int16_t)(out->count - jumps[i] - 1);
    return jump_count == 0;
}

/* The last matching rule wins, so rules are tested from last to first */
static void build_program(program *out, const oci_device_rule *rules, size_t count)
{
    emit(out, BPF_LDX | BPF_MEM | BPF_W, BPF_REG_2, BPF_REG_1, offsetof(struct bpf_cgroup_dev_ctx, access_type), 0);
    emit(out, BPF_ALU | BPF_MOV | BPF_X, BPF_REG_3, BPF_REG_2, 0, 0);
    emit(out, BPF_ALU | BPF_AND | BPF_K, BPF_REG_2, 0, 0, 0xffff);
    emit(out, BPF_ALU | BPF_RSH | BPF_K, BPF_REG_3, 0, 0, 16);
    emit(out, BPF_LDX | BPF_MEM | BPF_W, BPF_REG_4, BPF_REG_1, offsetof(struct bpf_cgroup_dev_ctx, major), 0);
    emit(out, BPF_LDX | BPF_MEM | BPF_W, BPF_REG_5, BPF_REG_1, offsetof(struct bpf_cgroup_dev_ctx, minor), 0);

    for (size_t i = DEFAULT_RULES_COUNT; i-- > 0;)
        emit_rule(out, &default_rules[i]);
    for (size_t i = count; i-- > 0;)
    {
        // The verifier rejects unreachable code, so stop at a catch-all rule
        if (emit_rule(out, &rules[i]))
            return;
    }
    emit_return(out, FALSE);
}

static int load_program(const program *code, char *log, size_t log_size)
{
    union bpf_attr attributes;
    memset(&attributes, 0, sizeof(attributes));
    attributes.prog_type = BPF_PROG_TYPE_CGROUP_DEVICE;
    attributes.insns = (uintptr_t)code->instructions;
    attributes.insn_cnt = (uint32_t)code->count;
    attributes.license = (uintptr_t) "GPL";
    if (log != NULL)
    {
        attributes.log_buf = (uintptr_t)log;
        attributes.log_size = (uint32_t)log_size;
        attributes.log_level = 1;
    }
    return (int)syscall(SYS_bpf, BPF_PROG_LOAD, &attributes, sizeof(attributes));
}

BOOL attach_device_filter(int cgroup_fd, const oci_device_rule *rules, size_t count)
{
    // Six instructions of setup and two for the final return
    size_t capacity = 8 + (count + DEFAULT_RULES_COUNT) * MAX_INSTRUCTIONS_PER_RULE;
    program code = {.instructions = xcalloc(capacity, sizeof(struct bpf_insn))};
    build_program(&code, rules, count);

    int program_fd = load_program(&code, NULL, 0);
    if (program_fd < 0)
    {
        int saved_errno = errno;
        char log[4096] = "";
        load_program(&code, log, sizeof(log));
        log_debug("BPF verifier: %s", log);
        errno = saved_errno;
        log_errno("loading the device filter");
    }
    free(code.instructions);
    if (program_fd < 0)
        return FALSE;

    union bpf_attr attributes;
    memset(&attributes, 0, sizeof(attributes));
    attributes.target_fd = (uint32_t)cgroup_fd;
    attributes.attach_bpf_fd = (uint32_t)program_fd;
    attributes.attach_type = BPF_CGROUP_DEVICE;
    attributes.attach_flags = BPF_F_ALLOW_MULTI;
    BOOL ok = syscall(SYS_bpf, BPF_PROG_ATTACH, &attributes, sizeof(attributes)) == 0;
    if (!ok)
        log_errno("attaching the device filter");

    close(program_fd);      // the cgroup keeps its own reference
    return ok;
}
