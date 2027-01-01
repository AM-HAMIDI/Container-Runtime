#!/bin/bash
# Build and run all tests, including the ones that need root, in a disposable container.
# Extra arguments go to ctest, e.g. "-R hooks".
# --privileged is needed to create containers; the source tree is mounted read-only.
set -e
cd "$(dirname "$0")/../.."

docker build -q -t container-runtime-tests - < tests/docker/runtime.Dockerfile > /dev/null
docker run --rm --init --privileged --cgroupns=private --tmpfs /run --tmpfs /tmp:exec \
    -v "$PWD":/src:ro container-runtime-tests bash -ec '
        # Limits can only be delegated from a cgroup without processes
        mkdir /sys/fs/cgroup/init
        for pid in $(cat /sys/fs/cgroup/cgroup.procs); do
            echo "$pid" > /sys/fs/cgroup/init/cgroup.procs 2>/dev/null || true
        done
        cmake -S /src -B /tmp/build > /dev/null
        make -C /tmp/build -j"$(nproc)" > /tmp/build.log 2>&1 || { cat /tmp/build.log; exit 1; }
        cd /tmp/build && ctest -j"$(nproc)" --output-on-failure "$@"' -- "$@"
