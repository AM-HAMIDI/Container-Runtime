#pragma once

#include "config_typedefs.h"

/*
    Enforce linux.resources.devices. cgroup v2 has no device files: access is decided
    by an eBPF program attached to the cgroup.
*/
BOOL attach_device_filter(int cgroup_fd, const oci_device_rule *rules, size_t count);
