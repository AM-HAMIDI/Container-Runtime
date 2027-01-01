#include "cli.h"
#include "unity.h"

#include <signal.h>
#include <stdlib.h>

static cli_arguments arguments;

#define PARSE(...) parse((char *[]){"runtime", __VA_ARGS__, NULL})

/* The result points into argv, so keep a copy that outlives the caller's literal */
static BOOL parse(char **source)
{
    static char *argv[32];
    int argc = 0;
    while (source[argc] != NULL)
    {
        argv[argc] = source[argc];
        argc++;
    }
    argv[argc] = NULL;
    free(arguments.env);
    return parse_cli(argc, argv, &arguments);
}

void setUp(void)
{
    arguments.env = NULL;
}

void tearDown(void)
{
    free(arguments.env);
}

static void test_create_accepts_bundle_as_option_or_argument(void)
{
    TEST_ASSERT_TRUE(PARSE("create", "-b", "/bundle", "--network", "box"));
    TEST_ASSERT_EQUAL(CLI_CREATE, arguments.command);
    TEST_ASSERT_EQUAL_STRING("box", arguments.id);
    TEST_ASSERT_EQUAL_STRING("/bundle", arguments.bundle);
    TEST_ASSERT_TRUE(arguments.network);
    TEST_ASSERT_FALSE(arguments.ephemeral);

    TEST_ASSERT_TRUE(PARSE("create", "box", "/other"));
    TEST_ASSERT_EQUAL_STRING("/other", arguments.bundle);
    TEST_ASSERT_TRUE(PARSE("create", "box"));
    TEST_ASSERT_EQUAL_STRING(".", arguments.bundle);
}

static void test_kill_parses_signals(void)
{
    TEST_ASSERT_TRUE(PARSE("kill", "box"));
    TEST_ASSERT_EQUAL(SIGTERM, arguments.signal_number);
    TEST_ASSERT_TRUE(PARSE("kill", "box", "SIGKILL"));
    TEST_ASSERT_EQUAL(SIGKILL, arguments.signal_number);
    TEST_ASSERT_FALSE(PARSE("kill", "box", "NOPE"));

    TEST_ASSERT_EQUAL(SIGHUP, parse_signal("HUP"));
    TEST_ASSERT_EQUAL(9, parse_signal("9"));
    TEST_ASSERT_EQUAL(-1, parse_signal("0"));
    TEST_ASSERT_EQUAL(-1, parse_signal("9x"));
    TEST_ASSERT_EQUAL(-1, parse_signal("1000"));
    TEST_ASSERT_EQUAL(-1, parse_signal(""));
}

static void test_exec_leaves_program_options_alone(void)
{
    TEST_ASSERT_TRUE(PARSE("--root", "/state", "exec", "-t", "-e", "A=1", "-e", "B=", "box", "ls", "-t", "--user"));
    TEST_ASSERT_EQUAL_STRING("/state", arguments.state_root);
    TEST_ASSERT_TRUE(arguments.terminal);
    TEST_ASSERT_NULL(arguments.user);
    TEST_ASSERT_EQUAL_STRING("A=1", arguments.env[0]);
    TEST_ASSERT_EQUAL_STRING("B=", arguments.env[1]);
    TEST_ASSERT_NULL(arguments.env[2]);
    TEST_ASSERT_EQUAL_STRING("ls", arguments.args[0]);
    TEST_ASSERT_EQUAL_STRING("-t", arguments.args[1]);
    TEST_ASSERT_EQUAL_STRING("--user", arguments.args[2]);
    TEST_ASSERT_NULL(arguments.args[3]);

    TEST_ASSERT_FALSE(PARSE("exec", "-e", "NOVALUE", "box", "ls"));
}

static void test_invalid_command_lines(void)
{
    TEST_ASSERT_FALSE(PARSE("frobnicate"));
    TEST_ASSERT_FALSE(PARSE("start"));
    TEST_ASSERT_FALSE(PARSE("start", "a", "b"));
    TEST_ASSERT_FALSE(PARSE("exec", "box"));
    TEST_ASSERT_FALSE(PARSE("delete", "--bogus", "box"));
    TEST_ASSERT_FALSE(PARSE("--root", "relative", "state", "box"));
    TEST_ASSERT_TRUE(PARSE("--help"));
    TEST_ASSERT_EQUAL(CLI_HELP, arguments.command);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_create_accepts_bundle_as_option_or_argument);
    RUN_TEST(test_kill_parses_signals);
    RUN_TEST(test_exec_leaves_program_options_alone);
    RUN_TEST(test_invalid_command_lines);
    return UNITY_END();
}
