#pragma once

#include "config_typedefs.h"

/*
    Build the filter described by linux.seccomp and attach it to the calling process.
    This does not set no_new_privs: that is controlled by process.noNewPrivileges.
*/
BOOL setup_seccomp(const oci_seccomp *config);
