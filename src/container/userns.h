#pragma once

#include <sys/types.h>

#include "config_typedefs.h"

/* Write linux.uidMappings / gidMappings for a process in a new user namespace */
BOOL setup_user_mapping(pid_t pid, const oci_linux *config);

/* Translate a container ID to the host ID it is mapped to; FALSE if unmapped */
BOOL map_to_host(const oci_id_mapping *mappings, size_t count, uint32_t id, uint32_t *host_id);
