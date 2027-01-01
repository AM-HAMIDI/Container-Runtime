#include "runtime_features.h"
#include "config_parser.h"
#include "mounts.h"

#include <json-c/json.h>
#include <seccomp.h>
#include <stdio.h>

typedef struct json_object json;

/* The lists come from the tables that the parser uses, so that they cannot disagree */
static json *list_names(const char *(*name)(size_t index))
{
    json *array = json_object_new_array();
    for (size_t i = 0; name(i) != NULL; i++)
        json_object_array_add(array, json_object_new_string(name(i)));
    return array;
}

static json *list_strings(const char *const *strings)
{
    json *array = json_object_new_array();
    for (; *strings != NULL; strings++)
        json_object_array_add(array, json_object_new_string(*strings));
    return array;
}

static json *enabled(BOOL value)
{
    json *object = json_object_new_object();
    json_object_object_add(object, "enabled", json_object_new_boolean(value));
    return object;
}

static json *cgroup_features(void)
{
    json *object = json_object_new_object();
    json_object_object_add(object, "v1", json_object_new_boolean(FALSE));
    json_object_object_add(object, "v2", json_object_new_boolean(TRUE));
    json_object_object_add(object, "systemd", json_object_new_boolean(TRUE));
    json_object_object_add(object, "systemdUser", json_object_new_boolean(FALSE));
    json_object_object_add(object, "rdma", json_object_new_boolean(FALSE));
    return object;
}

static json *seccomp_features(void)
{
    static const char *const architectures[] = {"SCMP_ARCH_X86", "SCMP_ARCH_X86_64", "SCMP_ARCH_X32", NULL};
    static const char *const flags[] = {"SECCOMP_FILTER_FLAG_TSYNC", "SECCOMP_FILTER_FLAG_SPEC_ALLOW",
                                        "SECCOMP_FILTER_FLAG_LOG", NULL};
    json *object = enabled(TRUE);
    json_object_object_add(object, "actions", list_names(seccomp_action_name));
    json_object_object_add(object, "operators", list_names(seccomp_operator_name));
    json_object_object_add(object, "archs", list_strings(architectures));
    json_object_object_add(object, "knownFlags", list_strings(flags));
    json_object_object_add(object, "supportedFlags", list_strings(flags));
    return object;
}

static json *linux_features(void)
{
    json *namespaces = json_object_new_array();
    for (int type = OCI_NS_PID; type <= OCI_NS_TIME; type++)
        json_object_array_add(namespaces, json_object_new_string(namespace_name((oci_namespace_type)type)));

    json *extensions = json_object_new_object();
    json_object_object_add(extensions, "idmap", enabled(FALSE));

    json *object = json_object_new_object();
    json_object_object_add(object, "namespaces", namespaces);
    json_object_object_add(object, "capabilities", list_names(capability_name));
    json_object_object_add(object, "cgroup", cgroup_features());
    json_object_object_add(object, "seccomp", seccomp_features());
    json_object_object_add(object, "apparmor", enabled(TRUE));
    json_object_object_add(object, "selinux", enabled(TRUE));
    json_object_object_add(object, "intelRdt", enabled(FALSE));
    json_object_object_add(object, "mountExtensions", extensions);
    return object;
}

void print_features(void)
{
    static const char *const hooks[] = {"prestart", "createRuntime", "createContainer",
                                        "startContainer", "poststart", "poststop", NULL};
    const struct scmp_version *seccomp = seccomp_version();
    char version[32];
    snprintf(version, sizeof(version), "%u.%u.%u", seccomp->major, seccomp->minor, seccomp->micro);

    json *annotations = json_object_new_object();
    json_object_object_add(annotations, "io.github.am-hamidi.container-runtime.version",
                           json_object_new_string(RUNTIME_VERSION));
    json_object_object_add(annotations, "io.github.seccomp.libseccomp.version", json_object_new_string(version));

    json *root = json_object_new_object();
    json_object_object_add(root, "ociVersionMin", json_object_new_string("1.0.0"));
    json_object_object_add(root, "ociVersionMax", json_object_new_string(OCI_SPEC_VERSION));
    json_object_object_add(root, "hooks", list_strings(hooks));
    json_object_object_add(root, "mountOptions", list_names(mount_option_name));
    json_object_object_add(root, "linux", linux_features());
    json_object_object_add(root, "annotations", annotations);
    puts(json_object_to_json_string_ext(root, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED));
    json_object_put(root);
}
