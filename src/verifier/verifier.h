#pragma once

#include "config_typedefs.h"

/*
    Semantic checks on a parsed config: everything that can be refused before any
    kernel resource is created. Logs an error and returns FALSE on the first problem.
*/
BOOL verify_config(const oci_config *config);

/* The checks for an "update": only some of the limits may be given */
BOOL verify_resources(const oci_resources *resources);
BOOL verify_process(const oci_process *process);

/* Container IDs become file, cgroup and directory names, so they are restricted */
BOOL verify_container_id(const char *id);
