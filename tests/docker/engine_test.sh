#!/bin/bash
# Uses a real Docker engine with the given runtime, the way a user would.
# Usage: engine_test.sh [RUNTIME] [GROUP...]
# RUNTIME must be registered with the engine (default: container-runtime). With "runc" the
# same checks run against the original, which shows whether a failure is the test's fault.
# The groups run at the same time; each one prints its output when it is done.
set -u

RUNTIME=${1:-container-runtime}
[ $# -eq 0 ] || shift
IMAGE=${IMAGE:-alpine:3.20}
ALL_GROUPS="run failures terminal exec lifecycle restart resources security devices volumes network namespaces default"

# ---------------------------------------------------------------- one group per process
if [ -z "${ENGINE_TEST_GROUP:-}" ]; then
    docker info --format '{{range $name, $_ := .Runtimes}}{{println $name}}{{end}}' | grep -qx "$RUNTIME" ||
        { echo "the Docker engine does not know the runtime '$RUNTIME'"; exit 1; }
    docker image inspect "$IMAGE" > /dev/null 2>&1 || docker pull -q "$IMAGE" || exit 1
    LOGS=$(mktemp -d)
    trap 'rm -rf "$LOGS"' EXIT
    [ $# -gt 0 ] || set -- $ALL_GROUPS
    for group in "$@"; do
        ENGINE_TEST_GROUP=$group timeout 90 "$0" "$RUNTIME" > "$LOGS/$group" 2>&1 &
        pids+=($!)
    done
    failed=""
    for group in "$@"; do
        wait "${pids[0]}" || failed+=" $group"
        pids=("${pids[@]:1}")
        cat "$LOGS/$group"
    done
    echo
    echo "$(cat "$LOGS"/* | grep -c '^ok ') checks passed, $(cat "$LOGS"/* | grep -c '^FAIL ') failed (runtime: $RUNTIME," \
         "cgroup driver: $(docker info --format '{{.CgroupDriver}}'))"
    [ -z "$failed" ] || { echo "failed groups:$failed"; exit 1; }
    exit 0
fi

GROUP=$ENGINE_TEST_GROUP
NAME=engine-test-$GROUP-$$
FAILURES=0
WORK=$(mktemp -d)
cleanup() {
    docker ps -aq --filter "label=$NAME" | xargs -r docker rm -f > /dev/null 2>&1
    docker network rm "$NAME" > /dev/null 2>&1
    docker volume rm "$NAME" > /dev/null 2>&1
    rm -rf "$WORK"
}
trap cleanup EXIT

# check NAME EXPECTED ACTUAL (EXPECTED is a glob)
check() {
    # shellcheck disable=SC2053
    if [[ $3 == $2 ]]; then
        echo "ok   $GROUP: $1"
    else
        printf 'FAIL %s: %s\n     expected: %s\n     actual:   %s\n' "$GROUP" "$1" "$2" "$3"
        FAILURES=$((FAILURES + 1))
    fi
}
create() { docker run --runtime "$RUNTIME" --label "$NAME" "$@"; }
# Run a command to its end, and print its output and exit code
run() { create --rm "$@" 2>&1 < /dev/null; echo "exit=$?"; }
inspect() { docker inspect --format "{{$2}}" "$1" 2>&1; }
# wait_for EXPECTED COMMAND...: repeat the command until its output matches; print the last output
wait_for() {
    local expected=$1 output="" i
    shift
    for i in $(seq 60); do
        output=$("$@" 2>&1)
        # shellcheck disable=SC2053
        [[ $output == $expected ]] && break
        sleep 0.25
    done
    echo "$output"
}

group_run() {
check "output and exit code" "hello*exit=7" "$(run $IMAGE sh -c 'echo hello; exit 7')"
check "stdout and stderr are separate" "out" "$(create --rm $IMAGE sh -c 'echo out; echo err >&2' 2>/dev/null)"
check "stdin" "from stdin" "$(echo 'from stdin' | create --rm -i $IMAGE cat 2>&1)"
check "large output is complete" "3000000" "$(create --rm $IMAGE head -c 3000000 /dev/zero 2>/dev/null | wc -c)"
check "environment, directory and user" "v /tmp 1000:1001*exit=0" \
    "$(run -e X=v -w /tmp -u 1000:1001 $IMAGE sh -c 'echo $X $(pwd) $(id -u):$(id -g)')"
check "hostname" "box*" "$(run -h box $IMAGE hostname)"
check "--init" "*docker-init*exit=0" "$(run --init $IMAGE cat /proc/1/cmdline | tr '\0' ' ')"
check "--read-only with --tmpfs" "*Read-only file system*fine*exit=0" \
    "$(run --read-only --tmpfs /scratch $IMAGE sh -c 'exec 2>&1; touch /x; echo fine > /scratch/x; cat /scratch/x')"
check "--shm-size" "*16384*" "$(run --shm-size 16m $IMAGE df -k /dev/shm)"
check "--sysctl" "1024*" "$(run --sysctl net.core.somaxconn=1024 $IMAGE cat /proc/sys/net/core/somaxconn)"
check "--ulimit" "100*200*" "$(run --ulimit nofile=100:200 $IMAGE sh -c 'ulimit -Sn; ulimit -Hn')"
check "no descriptors leak" "0 1 2 3 exit=0" "$(run $IMAGE sh -c 'ls /proc/self/fd | tr "\n" " "')"
}

group_failures() {
check "program not found" "*exec*not found*exit=127" "$(run $IMAGE does-not-exist)"
check "absolute path not found" "*exit=127" "$(run $IMAGE /does/not/exist)"
check "program is not executable" "*ermission denied*exit=126" "$(run $IMAGE /etc/passwd)"
check "program is a directory" "*exit=126" "$(run $IMAGE /etc)"
check "bad mount" "*exit=12[57]" "$(run -v /etc/passwd:/etc $IMAGE true)"
check "nothing is left" "" "$(docker ps -aq --filter "label=$NAME")"
}

group_terminal() {
check "-t allocates a terminal" "/dev/pts/0*exit=0" "$(run -t $IMAGE tty)"
check "-t works for a non-root user" "*hello*exit=0" "$(run -t -u 1000 $IMAGE sh -c 'echo hello > /dev/tty')"
check "-t with a failing program" "*exit=127" "$(run -t $IMAGE does-not-exist)"
check "interactive shell" "*answer=42*" \
    "$( (sleep 1; echo 'echo answer=$((6*7))'; echo exit; sleep 1) | timeout 30 script -qec "docker run --runtime $RUNTIME --label $NAME --rm -it $IMAGE sh" /dev/null)"
create -d --name "$NAME" -t $IMAGE sleep 300 > /dev/null
check "exec -t" "/dev/pts/*" "$(docker exec -t "$NAME" tty 2>&1)"
check "exec -t with a failing program" "*not found*" "$(docker exec -t "$NAME" does-not-exist 2>&1)"
}

group_exec() {
create -d --name "$NAME" -e FROM=container $IMAGE sleep 300 > /dev/null
check "output" "container" "$(docker exec "$NAME" sh -c 'echo $FROM' 2>&1)"
docker exec "$NAME" sh -c 'exit 9'; check "exit code" 9 $?
check "stdin" "piped" "$(echo piped | docker exec -i "$NAME" cat 2>&1)"
check "user, directory and environment" "1000 /tmp v" \
    "$(docker exec -u 1000 -w /tmp -e X=v "$NAME" sh -c 'echo $(id -u) $(pwd) $X' 2>&1)"
docker exec "$NAME" does-not-exist > "$WORK/out" 2>&1; check "program not found" 127 $?
docker exec "$NAME" /etc/passwd > "$WORK/out" 2>&1; check "program is not executable" 126 $?
docker exec -d "$NAME" sh -c 'echo done > /tmp/detached'
check "-d" "done" "$(wait_for done docker exec "$NAME" cat /tmp/detached)"
check "has the container's capabilities" "$(docker exec "$NAME" grep CapEff /proc/1/status)" \
    "$(docker exec "$NAME" grep CapEff /proc/self/status)"
check "--privileged" "*CapEff:?000001ffffffffff*" "$(docker exec --privileged "$NAME" grep CapEff /proc/self/status)"
check "many at the same time" "20" \
    "$(for i in $(seq 20); do docker exec "$NAME" echo done & done 2>&1 | grep -c '^done$')"
create -d --name "$NAME-nested" --privileged $IMAGE sh -c 'cd /sys/fs/cgroup; mkdir init; echo 1 > init/cgroup.procs
    echo +pids > cgroup.subtree_control; touch /ready; sleep 300' > /dev/null
check "container that manages its own cgroups (Docker in Docker)" "pids" \
    "$(wait_for pids docker exec "$NAME-nested" sh -c 'test -e /ready && cat /sys/fs/cgroup/cgroup.subtree_control')"
docker stop -t 0 "$NAME" > /dev/null
check "refused when stopped" "*is not running*" "$(docker exec "$NAME" true 2>&1)"
}

group_lifecycle() {
create -d --name "$NAME" $IMAGE sh -c 'trap "exit 3" TERM; trap "exit 4" USR1; echo started; while :; do sleep 0.1; done' > /dev/null
check "runs with the tested runtime" "$RUNTIME running" "$(inspect "$NAME" '.HostConfig.Runtime}} {{.State.Status')"
check "logs" "started" "$(wait_for started docker logs "$NAME")"
check "top" "*sleep 0.1*" "$(wait_for '*sleep 0.1*' docker top "$NAME")"
check "stats" "* [1-9]*[KM]iB / [1-9]*" "$(docker stats --no-stream "$NAME" 2>&1)"
docker cp "$NAME:/etc/alpine-release" "$WORK/release" > /dev/null 2>&1
check "cp" "3.*" "$(cat "$WORK/release" 2>&1)"

docker pause "$NAME" > /dev/null
check "pause" "paused" "$(inspect "$NAME" .State.Status)"
check "no exec while paused" "*is paused*" "$(docker exec "$NAME" true 2>&1)"
docker unpause "$NAME" > /dev/null
check "unpause" "running works" "$(inspect "$NAME" .State.Status) $(docker exec "$NAME" echo works 2>&1)"

docker stop "$NAME" > /dev/null
check "stop lets the program exit" "exited 3" "$(inspect "$NAME" '.State.Status}} {{.State.ExitCode')"
docker start "$NAME" > /dev/null
check "start again" "running" "$(inspect "$NAME" .State.Status)"
docker restart -t 0 "$NAME" > /dev/null
check "restart" "running" "$(inspect "$NAME" .State.Status)"
docker kill "$NAME" > /dev/null
check "kill" "137" "$(docker wait "$NAME")"
docker start "$NAME" > /dev/null
# Until the trap is set, the kernel ignores the signal for PID 1
sleep 1
docker kill -s USR1 "$NAME" > /dev/null
check "kill -s with another signal" "4" "$(docker wait "$NAME")"
docker start "$NAME" > /dev/null
docker rm -f "$NAME" > /dev/null
check "rm -f" "*o such *" "$(inspect "$NAME" .State.Status)"

create -d --name "$NAME" $IMAGE sleep 300 > /dev/null
docker pause "$NAME" > /dev/null
docker rm -f "$NAME" > /dev/null
check "rm -f while paused" "*o such *" "$(inspect "$NAME" .State.Status)"
}

group_restart() {
create -d --name "$NAME" --restart on-failure:2 $IMAGE false > /dev/null
check "--restart on-failure" "2 exited" "$(wait_for "2 exited" inspect "$NAME" '.RestartCount}} {{.State.Status')"
docker rm -f "$NAME" > /dev/null
create -d --name "$NAME" --health-cmd 'test -e /healthy' --health-interval 1s --health-retries 1 \
    $IMAGE sh -c 'sleep 2; touch /healthy; sleep 300' > /dev/null
check "health check" "healthy" "$(wait_for healthy inspect "$NAME" .State.Health.Status)"
check "20 containers at the same time" "20" \
    "$(for i in $(seq 20); do create --rm $IMAGE echo done & done 2>&1 | grep -c '^done$')"
}

group_resources() {
local files='cd /sys/fs/cgroup; echo $(cat memory.max memory.swap.max cpu.max cpu.weight pids.max cpuset.cpus)'
create -d --name "$NAME" -m 64m --memory-swap 96m --cpus 0.5 --cpu-shares 1024 --pids-limit 50 --cpuset-cpus 0 \
    $IMAGE sleep 300 > /dev/null
check "limits" "67108864 33554432 50000 100000 * 50 0" "$(docker exec "$NAME" sh -c "$files" 2>&1)"
docker update -m 128m --memory-swap 128m --cpus 0.25 --pids-limit 60 "$NAME" > /dev/null
check "update" "134217728 0 25000 100000 * 60 0" "$(docker exec "$NAME" sh -c "$files" 2>&1)"
docker update --cpu-shares 2048 "$NAME" > /dev/null
check "update keeps the other limits" "134217728 0 25000 100000 * 60 0" "$(docker exec "$NAME" sh -c "$files" 2>&1)"
if [ "$(docker info --format '{{.CgroupDriver}}')" = systemd ] && [ "$(id -u)" = 0 ]; then
    systemctl daemon-reload
    check "limits survive a systemd reload" "134217728 0 25000 100000 * 60 0" "$(docker exec "$NAME" sh -c "$files" 2>&1)"
fi
# Killing is up to the kernel and the runtime. The OOMKilled flag comes from containerd, which reads
# the cgroup's counters in the background and can miss them if the cgroup is removed first. So it has
# to appear, but not every time; the same number for runc shows what is normal on this machine.
out_of_memory() {
    local i killed=0 reported=0
    for i in $(seq 10); do
        docker run --name "$NAME-$1-$i" --label "$NAME" --runtime "$1" -m 16m $IMAGE tail /dev/zero > /dev/null 2>&1 &
    done
    wait
    for i in $(seq 10); do
        [ "$(inspect "$NAME-$1-$i" .State.ExitCode)" = 137 ] && killed=$((killed + 1))
        [ "$(inspect "$NAME-$1-$i" .State.OOMKilled)" = true ] && reported=$((reported + 1))
    done
    echo "killed $killed of 10, reported $reported"
}
check "out of memory" "killed 10 of 10, reported [1-9]*" "$(out_of_memory "$RUNTIME" | tee "$WORK/oom")"
echo "     out of memory with $RUNTIME: $(cat "$WORK/oom"); with runc: $(out_of_memory runc)"
if [ "$(docker info --format '{{.CgroupDriver}}')" = systemd ]; then
    check "no failed scopes are left in systemd" "" \
        "$(systemctl list-units --all --plain --no-legend --state=failed 'docker-*.scope' 2>&1)"
fi
check "pids limit is enforced" "*can't fork*" \
    "$(run --pids-limit 10 $IMAGE sh -c 'i=0; while [ $i -lt 20 ]; do sleep 1 & i=$((i+1)); done')"
}

group_security() {
local status='grep -E "CapEff|NoNewPrivs|Seccomp:" /proc/self/status | tr -s "\t\n" " "'
check "default capabilities and seccomp" "*CapEff: 00000000a80425fb NoNewPrivs: 0 Seccomp: 2*" "$(run $IMAGE sh -c "$status")"
check "--cap-drop and --cap-add" "*CapEff: 0000000000000400*" "$(run --cap-drop ALL --cap-add NET_BIND_SERVICE $IMAGE sh -c "$status")"
check "no-new-privileges" "*NoNewPrivs: 1 Seccomp: 2*" "$(run --security-opt no-new-privileges $IMAGE sh -c "$status")"
check "seccomp=unconfined" "*Seccomp: 0*" "$(run --security-opt seccomp=unconfined $IMAGE sh -c "$status")"
check "--privileged" "*CapEff: 000001ffffffffff*Seccomp: 0*" "$(run --privileged $IMAGE sh -c "$status")"
check "seccomp blocks unshare" "*not permitted*" "$(run $IMAGE unshare -U true)"
check "masked and read-only paths" "0*Read-only file system*" "$(run $IMAGE sh -c 'head -c 1 /proc/kcore 2>/dev/null | wc -c; exec 2>&1; echo 1 > /proc/sys/kernel/shmmax')"
if docker info --format '{{.SecurityOptions}}' | grep -q apparmor; then
    check "AppArmor profile" "docker-default (enforce)*" "$(run $IMAGE cat /proc/self/attr/current)"
    create -d --name "$NAME" $IMAGE sleep 300 > /dev/null
    check "AppArmor profile of exec" "docker-default (enforce)" "$(docker exec "$NAME" cat /proc/self/attr/current 2>&1)"
fi
}

group_devices() {
check "default devices" "fine*exit=0" "$(run $IMAGE sh -c 'echo x > /dev/null && head -c 1 /dev/urandom > /dev/null && echo fine')"
check "others are blocked" "*not permitted*" "$(run $IMAGE sh -c 'mknod /kmsg c 1 11; head -c 1 /kmsg')"
check "--device" "3*exit=0" "$(run --device /dev/zero:/dev/other:r $IMAGE sh -c 'head -c 3 /dev/other | wc -c')"
check "--privileged sees the host's" "*exit=0" "$(run --privileged $IMAGE test -c /dev/kmsg)"
}

group_volumes() {
echo data > "$WORK/file"
chmod 755 "$WORK"
check "bind mount" "data*exit=0" "$(run -v "$WORK:/mnt" $IMAGE sh -c 'cat /mnt/file; echo new > /mnt/new')"
check "changes reach the host" "new" "$(cat "$WORK/new" 2>&1)"
check "read-only bind mount" "data*Read-only file system*" "$(run -v "$WORK:/mnt:ro" $IMAGE sh -c 'exec 2>&1; cat /mnt/file; touch /mnt/x')"
check "single file" "data*exit=0" "$(run -v "$WORK/file:/etc/motd" $IMAGE cat /etc/motd)"
run -v "$NAME:/data" $IMAGE sh -c 'echo kept > /data/file' > /dev/null
check "named volume" "kept*" "$(run -v "$NAME:/data" $IMAGE cat /data/file)"
check "--mount type=tmpfs" "tmpfs*" "$(run --mount type=tmpfs,destination=/t $IMAGE sh -c 'grep " /t " /proc/mounts')"
rm -rf "$WORK/new" 2>/dev/null || run -v "$WORK:/mnt" $IMAGE rm /mnt/new > /dev/null
}

group_network() {
docker network create "$NAME" > /dev/null
create -d --name "$NAME-web" --network "$NAME" -p 127.0.0.1::80 $IMAGE \
    sh -c 'while :; do printf "HTTP/1.0 200 OK\r\n\r\nhello from web\n" | nc -l -p 80 > /dev/null; done' > /dev/null
check "containers find each other by name" "hello from web" \
    "$(wait_for "hello from web" create --rm --network "$NAME" $IMAGE wget -T 3 -qO- "http://$NAME-web/")"
check "published port" "hello from web" "$(wait_for "hello from web" curl -s -m 3 "http://$(docker port "$NAME-web" 80)/")"
check "default bridge" "*eth0*exit=0" "$(run $IMAGE ip addr show eth0)"
check "internet access" "*exit=0" "$(run $IMAGE nc -z -w 10 1.1.1.1 443)"
check "--network none" "lo*exit=0" "$(run --network none $IMAGE ls /sys/class/net)"
check "--network host" "*$(readlink /proc/self/ns/net | tr -dc 0-9)*" "$(run --network host $IMAGE readlink /proc/self/ns/net)"
check "--network container" "*$(docker exec "$NAME-web" readlink /proc/self/ns/net | tr -dc 0-9)*" \
    "$(run --network "container:$NAME-web" $IMAGE readlink /proc/self/ns/net)"
}

group_namespaces() {
create -d --name "$NAME" --ipc shareable $IMAGE sleep 300 > /dev/null
check "--pid container" "*sleep 300*" "$(run --pid "container:$NAME" $IMAGE ps)"
check "--ipc container" "*$(docker exec "$NAME" readlink /proc/self/ns/ipc | tr -dc 0-9)*" \
    "$(run --ipc "container:$NAME" $IMAGE readlink /proc/self/ns/ipc)"
check "--pid host" "*$(readlink /proc/self/ns/pid | tr -dc 0-9)*" "$(run --pid host $IMAGE readlink /proc/self/ns/pid)"
check "--uts host" "$(hostname)*" "$(run --uts host $IMAGE hostname)"
check "private cgroup namespace" "0::/?exit=0" "$(run $IMAGE cat /proc/self/cgroup)"
check "--cgroupns host" "0::/*docker*" "$(run --cgroupns host $IMAGE cat /proc/self/cgroup)"
# Without a PID namespace, the other processes survive the first one unless the runtime kills them
create --rm --pid host $IMAGE sh -c 'sleep 98765 & sleep 0.5' > /dev/null 2>&1
check "--pid host leaves no processes behind" "" "$(wait_for "" pgrep -f 'sleep 98765')"
}

# Only if the engine uses the runtime for everything, not just for "docker run --runtime"
group_default() {
if [ "$(docker info --format '{{.DefaultRuntime}}')" != "$RUNTIME" ]; then
    echo "     $RUNTIME is not the default runtime: skipped"
    return
fi
check "used without --runtime" "$RUNTIME" \
    "$(docker run -d --label "$NAME" --name "$NAME" $IMAGE true > /dev/null; inspect "$NAME" .HostConfig.Runtime)"
printf 'FROM %s\nRUN echo built > /built && adduser -D user\nUSER user\nCMD ["cat", "/built"]\n' "$IMAGE" > "$WORK/Dockerfile"
docker build -q -t "$NAME" "$WORK" > "$WORK/build.log" 2>&1
check "docker build, and run the result" "built*exit=0" "$(run "$NAME")"
docker rmi -f "$NAME" > /dev/null 2>&1
if docker compose version > /dev/null 2>&1; then
    printf 'services:\n  web: {image: %s, command: sleep 300}\n  job: {image: %s, command: ping -c 1 web, depends_on: [web]}\n' \
        "$IMAGE" "$IMAGE" > "$WORK/compose.yaml"
    check "docker compose" "*1 packets received*" \
        "$(docker compose -p "$NAME" -f "$WORK/compose.yaml" run --rm job 2>&1)"
    docker compose -p "$NAME" -f "$WORK/compose.yaml" down -t 0 > /dev/null 2>&1
fi
}

"group_$GROUP"
echo "     $GROUP took $SECONDS s"
[ "$FAILURES" -eq 0 ]
