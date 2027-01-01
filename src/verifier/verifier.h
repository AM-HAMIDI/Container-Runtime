#pragma once

#include "config_typedefs.h"

/*
    Semantic checks on a parsed config: everything that can be refused before any
    kernel resource is created. Logs an error and returns FALSE on the first problem.
*/
BOOL verify_config(const oci_config *config);

/* Container IDs become file, cgroup and directory names, so they are restricted */
BOOL verify_container_id(const char *id);
