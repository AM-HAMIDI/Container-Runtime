#!/bin/bash
# Test the runtime with a real Docker engine, without touching the one on this machine: a
# privileged container runs systemd and an engine of its own, with this runtime installed.
# Usage: run_docker_engine.sh [systemd|cgroupfs] [RUNTIME] [GROUP...]
set -e
cd "$(dirname "$0")/../.."

DRIVER=${1:-systemd}
[ $# -eq 0 ] || shift
docker build -q -t container-runtime-engine - < tests/docker/engine.Dockerfile > /dev/null
MACHINE=$(docker run -d --rm --privileged --cgroupns=private --tmpfs /run --tmpfs /tmp:exec \
    -v "$PWD":/src:ro container-runtime-engine)
trap 'docker rm -fv "$MACHINE" > /dev/null' EXIT

docker exec "$MACHINE" bash -ec '
    # systemd can only enable cgroup controllers while no process is in the root cgroup, which is
    # where "docker exec" puts us
    echo $$ > /sys/fs/cgroup/init.scope/cgroup.procs
    for i in $(seq 50); do [ -S /run/dbus/system_bus_socket ] && break; sleep 0.2; done
    cmake -S /src -B /root/build -DBUILD_TESTING=OFF > /dev/null
    cmake --build /root/build --parallel > /root/build.log 2>&1 || { cat /root/build.log; exit 1; }
    mkdir -p /etc/docker
    jq -n --arg driver "native.cgroupdriver=$1" "{\"exec-opts\": [\$driver], \"storage-driver\": \"overlay2\"}" \
        > /etc/docker/daemon.json
    default=$([ "$2" = runc ] || echo --default)
    /src/scripts/install_docker_runtime.sh $default /root/build/ContainerRuntime_C
    systemctl start docker || { journalctl -u docker --no-pager | tail -30; exit 1; }' -- "$DRIVER" "${1:-container-runtime}"

# Tests use the image of this machine if there is one, to spare the registry
IMAGE=${IMAGE:-alpine:3.20}
if docker image inspect "$IMAGE" > /dev/null 2>&1; then
    docker save "$IMAGE" | docker exec -i "$MACHINE" docker load -q > /dev/null
fi
docker exec -e IMAGE="$IMAGE" "$MACHINE" bash -c 'echo $$ > /sys/fs/cgroup/init.scope/cgroup.procs
    exec /src/tests/docker/engine_test.sh "$@"' -- "$@"
