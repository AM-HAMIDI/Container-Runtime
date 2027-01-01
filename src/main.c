#include "cli.h"

#include <stdlib.h>

int main(int argc, char **argv)
{
    cli_arguments arguments;
    int exit_code = EXIT_FAILURE;

    if (parse_cli(argc, argv, &arguments))
        exit_code = run_cli(&arguments);
    free(arguments.env);
    return exit_code;
}
