# Environment for running all tests as root without touching the host; see run_in_docker.sh
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake pkg-config libjson-c-dev libseccomp-dev \
        busybox-static iproute2 iptables \
    && rm -rf /var/lib/apt/lists/*
