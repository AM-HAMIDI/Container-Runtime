#pragma once

#include "config_typedefs.h"

/*
    Parse an OCI config.json. Relative paths in the config are resolved against
    'bundle_path'. Returns NULL after logging an error if the JSON is malformed,
    a property has the wrong type, or it asks for something this runtime cannot do.

    This only translates JSON to structs; see verifier.h for the semantic checks.
*/
oci_config *parse_config(const char *json_text, const char *bundle_path);

/*
    The same for a part of a config on its own: a "process" object (exec --process) or a
    "linux.resources" object (update). Everything else in the result is empty.
*/
oci_config *parse_process_json(const char *json_text);
oci_config *parse_resources_json(const char *json_text);

void free_config(oci_config *config);

/* Names that are valid in config.json, for index 0, 1, ...; NULL after the last one */
const char *capability_name(size_t index);
const char *seccomp_action_name(size_t index);
const char *seccomp_operator_name(size_t index);

/* "CAP_KILL" -> 5; -1 if unknown */
int capability_from_name(const char *name);

/* Namespace type name as used in config.json, e.g. "network" */
const char *namespace_name(oci_namespace_type type);

/* The entry for 'type', or NULL if the container shares it with the host */
const oci_namespace *find_namespace(const oci_config *config, oci_namespace_type type);

/* TRUE if the config asks for a new (not joined) namespace of this type */
BOOL creates_namespace(const oci_config *config, oci_namespace_type type);
