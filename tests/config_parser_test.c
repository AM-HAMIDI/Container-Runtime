#define _GNU_SOURCE
#include "config_parser.h"
#include "unity.h"
#include "util.h"

#include <sched.h>
#include <stdlib.h>
#include <sys/resource.h>

static oci_config *config;

void setUp(void)
{
    config = NULL;
}

void tearDown(void)
{
    free_config(config);
}

static BOOL parse(const char *json)
{
    free_config(config);
    config = parse_config(json, "/bundle");
    return config != NULL;
}

/* Parse a minimal config with extra properties in "process" or "linux" */
static BOOL parse_with(const char *section, const char *properties)
{
    char *json = xasprintf("{\"ociVersion\":\"1.2.0\",\"root\":{\"path\":\"rootfs\"},\"%s\":{%s}}", section, properties);
    BOOL ok = parse(json);
    free(json);
    return ok;
}

static void test_example_config(void)
{
    char *json = read_file(EXAMPLE_CONFIG);
    TEST_ASSERT_NOT_NULL(json);
    TEST_ASSERT_TRUE(parse(json));
    free(json);

    TEST_ASSERT_EQUAL_STRING("/bundle/rootfs", config->root.path);
    TEST_ASSERT_TRUE(config->has_process);
    TEST_ASSERT_NULL(config->process.args.items[config->process.args.count]);
    TEST_ASSERT_TRUE(creates_namespace(config, OCI_NS_MOUNT));
    TEST_ASSERT_TRUE(config->linux_config.has_resources);
}

static void test_minimal_config(void)
{
    TEST_ASSERT_TRUE(parse("{\"ociVersion\":\"1.0.0\",\"root\":{\"path\":\"/abs\"}}"));
    TEST_ASSERT_EQUAL_STRING("/abs", config->root.path);
    TEST_ASSERT_FALSE(config->has_process);
    TEST_ASSERT_NULL(config->hostname);
    TEST_ASSERT_EQUAL(0, config->mounts_count);
}

static void test_malformed_configs(void)
{
    TEST_ASSERT_FALSE(parse(""));
    TEST_ASSERT_FALSE(parse("{"));
    TEST_ASSERT_FALSE(parse("[]"));
    TEST_ASSERT_FALSE(parse("{}"));
    TEST_ASSERT_FALSE(parse("{\"ociVersion\":\"1.0.0\"}"));
    TEST_ASSERT_FALSE(parse("{\"ociVersion\":1,\"root\":{\"path\":\"r\"}}"));
    TEST_ASSERT_FALSE(parse("{\"ociVersion\":\"1.0.0\",\"root\":{\"path\":\"r\",\"readonly\":\"yes\"}}"));
    TEST_ASSERT_FALSE(parse("{\"ociVersion\":\"1.0.0\",\"root\":{\"path\":\"r\"},\"mounts\":[1]}"));
}

static void test_process(void)
{
    TEST_ASSERT_TRUE(parse_with("process",
        "\"cwd\":\"/\",\"args\":[\"a\",\"b\"],\"user\":{\"uid\":5,\"gid\":6,\"umask\":18,\"additionalGids\":[7,8]},"
        "\"capabilities\":{\"bounding\":[\"CAP_CHOWN\",\"CAP_KILL\",\"CAP_UNKNOWN\"]},"
        "\"rlimits\":[{\"type\":\"RLIMIT_CORE\",\"soft\":0,\"hard\":18446744073709551615}]"));
    TEST_ASSERT_EQUAL(5, config->process.user.uid);
    TEST_ASSERT_EQUAL(6, config->process.user.gid);
    TEST_ASSERT_EQUAL(022, config->process.user.umask.value);
    TEST_ASSERT_EQUAL(2, config->process.user.additional_gids_count);
    TEST_ASSERT_EQUAL_HEX64(0x21, config->process.capabilities.bounding);
    TEST_ASSERT_EQUAL(RLIMIT_CORE, config->process.rlimits[0].resource);
    TEST_ASSERT_TRUE(config->process.rlimits[0].hard == RLIM_INFINITY);

    TEST_ASSERT_FALSE(parse_with("process", "\"args\":[\"a\"]"));   // no cwd
    TEST_ASSERT_FALSE(parse_with("process", "\"cwd\":\"/\",\"user\":{\"uid\":-1}"));
    TEST_ASSERT_FALSE(parse_with("process", "\"cwd\":\"/\",\"user\":{\"uid\":4294967295}"));
    TEST_ASSERT_FALSE(parse_with("process", "\"cwd\":\"/\",\"rlimits\":[{\"type\":\"RLIMIT_X\",\"soft\":1,\"hard\":1}]"));
}

static void test_namespaces(void)
{
    TEST_ASSERT_TRUE(parse_with("linux",
        "\"namespaces\":[{\"type\":\"mount\"},{\"type\":\"network\",\"path\":\"/proc/1/ns/net\"}]"));
    TEST_ASSERT_TRUE(creates_namespace(config, OCI_NS_MOUNT));
    TEST_ASSERT_FALSE(creates_namespace(config, OCI_NS_NETWORK));
    TEST_ASSERT_EQUAL(CLONE_NEWNET, find_namespace(config, OCI_NS_NETWORK)->clone_flag);
    TEST_ASSERT_NULL(find_namespace(config, OCI_NS_PID));
    TEST_ASSERT_FALSE(parse_with("linux", "\"namespaces\":[{\"type\":\"bogus\"}]"));
}

static void test_resources(void)
{
    TEST_ASSERT_TRUE(parse_with("linux",
        "\"resources\":{\"memory\":{\"limit\":-1},\"pids\":{\"limit\":0},"
        "\"devices\":[{\"allow\":false},{\"allow\":true,\"type\":\"c\",\"major\":1,\"access\":\"r\"}]}"));
    const oci_resources *resources = &config->linux_config.resources;
    TEST_ASSERT_TRUE(resources->memory.limit.is_set);
    TEST_ASSERT_TRUE(resources->memory.limit.value == -1);
    TEST_ASSERT_TRUE(resources->pids.limit.is_set);
    TEST_ASSERT_FALSE(resources->memory.swap.is_set);
    TEST_ASSERT_EQUAL('a', resources->devices[0].type);
    TEST_ASSERT_TRUE(resources->devices[0].major == -1);
    TEST_ASSERT_TRUE(resources->devices[1].major == 1);
    TEST_ASSERT_TRUE(resources->devices[1].minor == -1);

    TEST_ASSERT_FALSE(parse_with("linux", "\"resources\":{\"devices\":[{\"type\":\"c\"}]}"));
    TEST_ASSERT_FALSE(parse_with("linux", "\"resources\":{\"devices\":[{\"allow\":true,\"access\":\"rx\"}]}"));
}

static void test_seccomp(void)
{
    TEST_ASSERT_TRUE(parse_with("linux",
        "\"seccomp\":{\"defaultAction\":\"SCMP_ACT_ALLOW\",\"syscalls\":[{\"names\":[\"chmod\"],"
        "\"action\":\"SCMP_ACT_ERRNO\",\"errnoRet\":38,\"args\":[{\"index\":1,\"value\":2,\"op\":\"SCMP_CMP_EQ\"}]}]}"));
    const oci_seccomp_syscall *rule = &config->linux_config.seccomp.syscalls[0];
    TEST_ASSERT_EQUAL(OCI_SECCOMP_ACT_ERRNO, rule->action);
    TEST_ASSERT_EQUAL(38, rule->errno_ret.value);
    TEST_ASSERT_EQUAL(OCI_SECCOMP_CMP_EQ, rule->args[0].op);

    TEST_ASSERT_FALSE(parse_with("linux", "\"seccomp\":{\"defaultAction\":\"SCMP_ACT_NOTIFY\"}"));
    TEST_ASSERT_FALSE(parse_with("linux", "\"seccomp\":{\"defaultAction\":\"SCMP_ACT_ALLOW\",\"defaultErrnoRet\":1}"));
    TEST_ASSERT_FALSE(parse_with("linux",
        "\"seccomp\":{\"defaultAction\":\"SCMP_ACT_ALLOW\",\"syscalls\":[{\"names\":[],\"action\":\"SCMP_ACT_KILL\"}]}"));
}

static void test_parts_of_a_config(void)
{
    config = parse_process_json("{\"args\":[\"ls\"],\"cwd\":\"/\",\"user\":{\"uid\":5},\"terminal\":true}");
    TEST_ASSERT_NOT_NULL(config);
    TEST_ASSERT_TRUE(config->has_process);
    TEST_ASSERT_EQUAL(5, config->process.user.uid);
    TEST_ASSERT_TRUE(config->process.terminal);
    free_config(config);

    config = parse_resources_json("{\"memory\":{\"limit\":1024},\"blockIO\":{\"weight\":0},\"devices\":null}");
    TEST_ASSERT_NOT_NULL(config);
    TEST_ASSERT_EQUAL(1024, config->linux_config.resources.memory.limit.value);
    TEST_ASSERT_FALSE(config->linux_config.resources.pids.limit.is_set);
    free_config(config);

    config = NULL;
    TEST_ASSERT_NULL(parse_process_json("{\"args\":[\"ls\"]}"));
    TEST_ASSERT_NULL(parse_resources_json("[]"));
}

static void test_unsupported_properties_are_refused(void)
{
    TEST_ASSERT_FALSE(parse_with("linux", "\"intelRdt\":{\"closID\":\"x\"}"));
    TEST_ASSERT_FALSE(parse_with("linux", "\"resources\":{\"hugepageLimits\":[{\"pageSize\":\"2MB\",\"limit\":1}]}"));
    // Empty values ask for nothing, and unknown properties must be ignored
    TEST_ASSERT_TRUE(parse_with("linux", "\"intelRdt\":{},\"resources\":{\"hugepageLimits\":[]},\"madeUp\":1"));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_example_config);
    RUN_TEST(test_minimal_config);
    RUN_TEST(test_malformed_configs);
    RUN_TEST(test_process);
    RUN_TEST(test_namespaces);
    RUN_TEST(test_resources);
    RUN_TEST(test_seccomp);
    RUN_TEST(test_parts_of_a_config);
    RUN_TEST(test_unsupported_properties_are_refused);
    return UNITY_END();
}
