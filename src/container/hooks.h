#pragma once

#include "config_typedefs.h"

/*
    Run hooks in order, passing the container state on stdin.
    Stops at the first failure, unless keep_going is set: then failures are only warnings.
*/
BOOL run_hooks(const char *stage, const oci_hook_list *hooks, const char *state_json, BOOL keep_going);
