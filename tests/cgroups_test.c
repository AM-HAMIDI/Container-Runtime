#include "cgroups.h"
#include "systemd.h"
#include "unity.h"

#include <stdlib.h>

static char *slice, *unit;

void setUp(void)
{
    slice = unit = NULL;
}

void tearDown(void)
{
    free(slice);
    free(unit);
}

#define ASSERT_SCOPE(expected_slice, expected_unit, path) \
    do \
    { \
        TEST_ASSERT_TRUE(parse_systemd_path(path, "box", &slice, &unit)); \
        TEST_ASSERT_EQUAL_STRING(expected_slice, slice); \
        TEST_ASSERT_EQUAL_STRING(expected_unit, unit); \
        tearDown(); \
        setUp(); \
    } while (0)

static void test_systemd_paths(void)
{
    ASSERT_SCOPE("system.slice", "docker-abc.scope", "system.slice:docker:abc");
    ASSERT_SCOPE("user-a.slice", "abc.scope", "user-a.slice::abc");
    ASSERT_SCOPE("system.slice", "docker-abc.scope", ":docker:abc");
    ASSERT_SCOPE("system.slice", "container-runtime-box.scope", NULL);
    ASSERT_SCOPE("system.slice", "container-runtime-box.scope", "");

    TEST_ASSERT_FALSE(parse_systemd_path("/docker/abc", "box", &slice, &unit));
    TEST_ASSERT_FALSE(parse_systemd_path("system.slice:docker", "box", &slice, &unit));
    TEST_ASSERT_FALSE(parse_systemd_path("system.slice:docker:", "box", &slice, &unit));
    TEST_ASSERT_FALSE(parse_systemd_path("a:b:c:d", "box", &slice, &unit));
}

static void test_weights(void)
{
    TEST_ASSERT_EQUAL(1, cpu_weight_from_shares(2));
    TEST_ASSERT_EQUAL(39, cpu_weight_from_shares(1024));
    TEST_ASSERT_EQUAL(10000, cpu_weight_from_shares(262144));
    TEST_ASSERT_EQUAL(10000, cpu_weight_from_shares(UINT64_MAX));
    TEST_ASSERT_EQUAL(1, cpu_weight_from_shares(0));
    TEST_ASSERT_EQUAL(1, io_weight_from_blkio(10));
    TEST_ASSERT_EQUAL(10000, io_weight_from_blkio(1000));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_systemd_paths);
    RUN_TEST(test_weights);
    return UNITY_END();
}
