#include "config_parser.h"
#include "unity.h"
#include "util.h"
#include "verifier.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char rootfs[] = "/tmp/verifier-test-XXXXXX";

void setUp(void)
{
}

void tearDown(void)
{
}

/* Verify a valid config after adding to it: top level properties, namespaces, "linux" properties */
static BOOL verify_root(const char *root, const char *top, const char *namespaces, const char *linux_properties)
{
    char *json = xasprintf("{\"ociVersion\":\"1.2.0\",\"root\":{\"path\":\"%s\"}%s,"
                           "\"linux\":{\"namespaces\":[{\"type\":\"mount\"}%s]%s}}",
                           root, top, namespaces, linux_properties);
    oci_config *config = parse_config(json, "/");
    TEST_ASSERT_NOT_NULL_MESSAGE(config, json);
    BOOL ok = verify_config(config);
    free_config(config);
    free(json);
    return ok;
}
#define VERIFY(top, namespaces, linux_properties) verify_root(rootfs, top, namespaces, linux_properties)

static void test_container_ids(void)
{
    char too_long[200];
    memset(too_long, 'a', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';

    TEST_ASSERT_TRUE(verify_container_id("web-1_a.b+c"));
    TEST_ASSERT_FALSE(verify_container_id(""));
    TEST_ASSERT_FALSE(verify_container_id(".."));
    TEST_ASSERT_FALSE(verify_container_id("-x"));
    TEST_ASSERT_FALSE(verify_container_id("a/b"));
    TEST_ASSERT_FALSE(verify_container_id("a b"));
    TEST_ASSERT_FALSE(verify_container_id(too_long));
}

static void test_rootfs(void)
{
    TEST_ASSERT_TRUE(VERIFY("", "", ""));
    TEST_ASSERT_FALSE(verify_root("/", "", "", ""));
    TEST_ASSERT_FALSE(verify_root("/usr/../etc", "", "", ""));
    TEST_ASSERT_FALSE(verify_root("/does/not/exist", "", "", ""));
    TEST_ASSERT_FALSE(verify_root("/dev/null", "", "", ""));
}

static void test_process(void)
{
    TEST_ASSERT_TRUE(VERIFY(",\"process\":{\"cwd\":\"/\",\"args\":[\"sh\"]}", "", ""));
    TEST_ASSERT_FALSE(VERIFY(",\"process\":{\"cwd\":\"/\"}", "", ""));
    TEST_ASSERT_FALSE(VERIFY(",\"process\":{\"cwd\":\"tmp\",\"args\":[\"sh\"]}", "", ""));
    TEST_ASSERT_FALSE(VERIFY(",\"process\":{\"cwd\":\"/\",\"args\":[\"sh\"],\"rlimits\":["
                             "{\"type\":\"RLIMIT_CPU\",\"soft\":1,\"hard\":1},"
                             "{\"type\":\"RLIMIT_CPU\",\"soft\":1,\"hard\":1}]}", "", ""));
}

static void test_namespaces(void)
{
    const char *mappings = ",\"uidMappings\":[{\"containerID\":0,\"hostID\":1000,\"size\":1}],"
                           "\"gidMappings\":[{\"containerID\":0,\"hostID\":1000,\"size\":1}]";

    TEST_ASSERT_FALSE(VERIFY("", ",{\"type\":\"mount\"}", ""));                 // duplicate
    TEST_ASSERT_FALSE(VERIFY("", ",{\"type\":\"user\"}", ""));                  // no mappings
    TEST_ASSERT_FALSE(VERIFY("", "", mappings));                                // mappings alone
    TEST_ASSERT_TRUE(VERIFY("", ",{\"type\":\"user\"}", mappings));
    TEST_ASSERT_FALSE(VERIFY("", ",{\"type\":\"network\",\"path\":\"ns\"}", ""));
    TEST_ASSERT_FALSE(VERIFY(",\"hostname\":\"box\"", "", ""));
    TEST_ASSERT_TRUE(VERIFY(",\"hostname\":\"box\"", ",{\"type\":\"uts\"}", ""));
}

static void test_sysctls(void)
{
    TEST_ASSERT_TRUE(VERIFY("", ",{\"type\":\"network\"}", ",\"sysctl\":{\"net.ipv4.ip_forward\":\"1\"}"));
    TEST_ASSERT_FALSE(VERIFY("", "", ",\"sysctl\":{\"net.ipv4.ip_forward\":\"1\"}"));
    TEST_ASSERT_FALSE(VERIFY("", ",{\"type\":\"ipc\"}", ",\"sysctl\":{\"kernel.core_pattern\":\"x\"}"));
    TEST_ASSERT_FALSE(VERIFY("", ",{\"type\":\"network\"}", ",\"sysctl\":{\"net./../kernel/core_pattern\":\"x\"}"));
}

static void test_linux(void)
{
    TEST_ASSERT_FALSE(VERIFY("", "", ",\"cgroupsPath\":\"/a/../../b\""));
    TEST_ASSERT_TRUE(VERIFY("", "", ",\"cgroupsPath\":\"/a/b..c\""));
    TEST_ASSERT_FALSE(VERIFY("", "", ",\"maskedPaths\":[\"proc\"]"));
    TEST_ASSERT_FALSE(VERIFY("", "", ",\"rootfsPropagation\":\"bogus\""));
    TEST_ASSERT_FALSE(VERIFY("", "", ",\"resources\":{\"unified\":{\"../cgroup.procs\":\"1\"}}"));
    TEST_ASSERT_FALSE(VERIFY("", "", ",\"resources\":{\"memory\":{\"swap\":100}}"));
    TEST_ASSERT_TRUE(VERIFY("", "", ",\"resources\":{\"memory\":{\"limit\":50,\"swap\":100}}"));
}

static void test_mounts_and_hooks(void)
{
    TEST_ASSERT_FALSE(VERIFY(",\"mounts\":[{\"destination\":\"proc\",\"type\":\"proc\"}]", "", ""));
    TEST_ASSERT_FALSE(VERIFY(",\"hooks\":{\"poststop\":[{\"path\":\"bin/x\"}]}", "", ""));
    TEST_ASSERT_FALSE(VERIFY(",\"hooks\":{\"poststop\":[{\"path\":\"/bin/x\",\"timeout\":0}]}", "", ""));
}

int main(void)
{
    if (mkdtemp(rootfs) == NULL)
        return EXIT_FAILURE;

    UNITY_BEGIN();
    RUN_TEST(test_container_ids);
    RUN_TEST(test_rootfs);
    RUN_TEST(test_process);
    RUN_TEST(test_namespaces);
    RUN_TEST(test_sysctls);
    RUN_TEST(test_linux);
    RUN_TEST(test_mounts_and_hooks);
    int result = UNITY_END();
    rmdir(rootfs);
    return result;
}
