#include "network.h"
#include "debug.h"
#include "util.h"

#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define NETWORK_SLOTS 256
#define RUN(pid, ...) run_command((const char *const[]){__VA_ARGS__, NULL}, pid, FALSE)
#define RUN_QUIET(pid, ...) run_command((const char *const[]){__VA_ARGS__, NULL}, pid, TRUE)

typedef struct
{
    char host_interface[IFNAMSIZ];
    char peer_interface[IFNAMSIZ];
    char host_address[32];
    char container_address[32];
    char subnet[32];
    char gateway[32];
} network_names;

static network_names names_for_slot(int slot)
{
    network_names names;
    snprintf(names.host_interface, sizeof(names.host_interface), "crt%dh", slot);
    snprintf(names.peer_interface, sizeof(names.peer_interface), "crt%dc", slot);
    snprintf(names.host_address, sizeof(names.host_address), "10.88.%d.1/30", slot);
    snprintf(names.container_address, sizeof(names.container_address), "10.88.%d.2/30", slot);
    snprintf(names.subnet, sizeof(names.subnet), "10.88.%d.0/30", slot);
    snprintf(names.gateway, sizeof(names.gateway), "10.88.%d.1", slot);
    return names;
}

BOOL setup_loopback(void)
{
    struct ifreq request = {0};
    strcpy(request.ifr_name, "lo");

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    BOOL ok = fd >= 0 && ioctl(fd, SIOCGIFFLAGS, &request) == 0;
    if (ok)
    {
        request.ifr_flags |= IFF_UP;
        ok = ioctl(fd, SIOCSIFFLAGS, &request) == 0;
    }
    if (!ok)
        log_errno("bringing up the loopback interface");
    if (fd >= 0)
        close(fd);
    return ok;
}

/* The kernel refuses duplicate interface names, so creating the pair claims the slot */
static int claim_slot(void)
{
    for (int slot = 0; slot < NETWORK_SLOTS; slot++)
    {
        network_names names = names_for_slot(slot);
        if (if_nametoindex(names.host_interface) != 0)
            continue;
        if (RUN_QUIET(0, "ip", "link", "add", names.host_interface, "type", "veth",
                      "peer", "name", names.peer_interface))
            return slot;
        // Lost a race for this slot, or the command cannot work at all
        if (if_nametoindex(names.host_interface) == 0)
            break;
    }
    log_error("cannot create a veth pair (is 'ip' from iproute2 installed?)");
    return -1;
}

int setup_network(pid_t container_pid)
{
    int slot = claim_slot();
    if (slot < 0)
        return -1;

    network_names names = names_for_slot(slot);
    char pid_text[16];
    snprintf(pid_text, sizeof(pid_text), "%d", container_pid);

    BOOL ok =
        // Host side
        RUN(0, "ip", "addr", "add", names.host_address, "dev", names.host_interface) &&
        RUN(0, "ip", "link", "set", names.host_interface, "up") &&
        // Container side
        RUN(0, "ip", "link", "set", names.peer_interface, "netns", pid_text) &&
        RUN(container_pid, "ip", "link", "set", names.peer_interface, "name", "eth0") &&
        RUN(container_pid, "ip", "addr", "add", names.container_address, "dev", "eth0") &&
        RUN(container_pid, "ip", "link", "set", "eth0", "up") &&
        RUN(container_pid, "ip", "route", "add", "default", "via", names.gateway) &&
        // Access to the outside. FORWARD rules are needed where its policy is DROP (e.g. Docker hosts).
        write_file("/proc/sys/net/ipv4/ip_forward", "1") &&
        RUN(0, "iptables", "-w", "-t", "nat", "-A", "POSTROUTING", "-s", names.subnet, "-j", "MASQUERADE") &&
        RUN(0, "iptables", "-w", "-I", "FORWARD", "-i", names.host_interface, "-j", "ACCEPT") &&
        RUN(0, "iptables", "-w", "-I", "FORWARD", "-o", names.host_interface, "-j", "ACCEPT");

    if (!ok)
    {
        log_error("setting up the container network failed");
        RUN_QUIET(0, "ip", "link", "del", names.host_interface);
        clean_network(slot);
        return -1;
    }
    return slot;
}

void clean_network(int slot)
{
    if (slot < 0)
        return;

    // The interfaces vanish with the container's namespace, and another container may
    // already have claimed the slot again, so only the firewall rules are removed here.
    network_names names = names_for_slot(slot);
    RUN_QUIET(0, "iptables", "-w", "-t", "nat", "-D", "POSTROUTING", "-s", names.subnet, "-j", "MASQUERADE");
    RUN_QUIET(0, "iptables", "-w", "-D", "FORWARD", "-i", names.host_interface, "-j", "ACCEPT");
    RUN_QUIET(0, "iptables", "-w", "-D", "FORWARD", "-o", names.host_interface, "-j", "ACCEPT");
}
