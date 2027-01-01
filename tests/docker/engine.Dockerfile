# A machine with systemd and its own Docker engine; see run_docker_engine.sh
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake pkg-config libjson-c-dev libseccomp-dev libsystemd-dev \
        systemd systemd-sysv dbus docker.io iptables jq curl ca-certificates \
    && rm -rf /var/lib/apt/lists/* \
    && systemctl disable docker.service docker.socket containerd.service
VOLUME /var/lib/docker /var/lib/containerd
STOPSIGNAL SIGRTMIN+3
CMD ["/sbin/init"]
