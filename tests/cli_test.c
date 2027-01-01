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

/* The command lines that containerd's go-runc library builds */
static void test_containerd_command_lines(void)
{
    TEST_ASSERT_TRUE(PARSE("--root", "/r", "--log", "/b/log.json", "--log-format", "json", "--systemd-cgroup",
                           "create", "--bundle", "/b", "--pid-file", "/b/init.pid", "--console-socket", "/s",
                           "--no-new-keyring", "box"));
    TEST_ASSERT_EQUAL_STRING("/b/log.json", arguments.log_file);
    TEST_ASSERT_TRUE(arguments.log_json);
    TEST_ASSERT_TRUE(arguments.systemd_cgroup);
    TEST_ASSERT_TRUE(arguments.keep_keyring);
    TEST_ASSERT_EQUAL_STRING("/s", arguments.console_socket);

    TEST_ASSERT_TRUE(PARSE("exec", "--process", "/p.json", "--console-socket", "/s", "--detach", "--pid-file", "/p", "box"));
    TEST_ASSERT_EQUAL_STRING("/p.json", arguments.process_file);
    TEST_ASSERT_EQUAL_STRING("box", arguments.id);
    TEST_ASSERT_TRUE(arguments.detach);

    TEST_ASSERT_TRUE(PARSE("kill", "--all", "box", "9"));
    TEST_ASSERT_TRUE(arguments.all);
    TEST_ASSERT_EQUAL(9, arguments.signal_number);

    TEST_ASSERT_TRUE(PARSE("update", "--resources=-", "box"));
    TEST_ASSERT_EQUAL_STRING("-", arguments.resources_file);
    TEST_ASSERT_TRUE(PARSE("ps", "--format", "json", "box"));
    TEST_ASSERT_TRUE(arguments.json);
    TEST_ASSERT_TRUE(PARSE("run", "--bundle", "/b", "--keep", "box"));
    TEST_ASSERT_TRUE(arguments.keep);
    TEST_ASSERT_TRUE(PARSE("--rootless=false", "features"));
    TEST_ASSERT_EQUAL(CLI_FEATURES, arguments.command);
    TEST_ASSERT_TRUE(PARSE("--version"));
    TEST_ASSERT_EQUAL(CLI_VERSION, arguments.command);
}

static void test_invalid_command_lines(void)
{
    TEST_ASSERT_FALSE(PARSE("--log-format", "xml", "list"));
    TEST_ASSERT_FALSE(PARSE("--rootless=true", "list"));
    TEST_ASSERT_FALSE(PARSE("create", "--no-pivot", "box"));
    TEST_ASSERT_FALSE(PARSE("create", "--preserve-fds", "-1", "box"));
    TEST_ASSERT_FALSE(PARSE("update", "box"));
    TEST_ASSERT_FALSE(PARSE("exec", "--process", "/p", "box", "ls"));
    TEST_ASSERT_FALSE(PARSE("exec", "--tty", "--detach", "box", "ls"));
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
    RUN_TEST(test_containerd_command_lines);
    RUN_TEST(test_invalid_command_lines);
    return UNITY_END();
}
