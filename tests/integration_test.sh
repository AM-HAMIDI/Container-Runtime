#!/bin/bash
# Runs real containers. Needs root, cgroup v2 and a static busybox.
# Usage: integration_test.sh <path to ContainerRuntime_C> [GROUP...]
# The groups are independent of each other and can run at the same time.
set -u

[ "$(id -u)" -eq 0 ] || { echo "skipped: needs root"; exit 77; }
BUSYBOX=${BUSYBOX:-$(command -v busybox)}
[ -n "$BUSYBOX" ] || { echo "skipped: needs busybox-static"; exit 77; }

RUNTIME=$(realpath "$1")
shift
WORK=$(mktemp -d)
STATE=$WORK/state
BUNDLE=$WORK/bundle
BOX=box-$$              # IDs must be unique across groups that run in parallel
LIFE=life-$$
FAILURES=0
COUNT=0
chmod 755 "$WORK"

rt() { "$RUNTIME" --root "$STATE" "$@"; }

cleanup() {
    for directory in "$STATE"/*/; do
        [ -d "$directory" ] && rt delete --force "$(basename "$directory")"
    done
    rm -rf "$WORK"
}
trap cleanup EXIT

# check NAME EXPECTED ACTUAL (EXPECTED is a glob)
check() {
    COUNT=$((COUNT + 1))
    # shellcheck disable=SC2053
    if [[ $3 == $2 ]]; then
        echo "ok   $1"
    else
        echo "FAIL $1"
        echo "     expected: $2"
        echo "     actual:   $3"
        FAILURES=$((FAILURES + 1))
    fi
}

NAMESPACES='{"type":"pid"},{"type":"network"},{"type":"ipc"},{"type":"uts"},{"type":"mount"},{"type":"cgroup"}'
ALL_CAPS='"CAP_CHOWN","CAP_DAC_OVERRIDE","CAP_KILL","CAP_MKNOD","CAP_NET_RAW","CAP_SYS_ADMIN"'

# config COMMAND: write config.json for "sh -c COMMAND". Adjusted through the variables below.
reset() {
    TERMINAL=false READONLY=false PROCESS='' TOP='' LINUX='' NS=$NAMESPACES MOUNTS=''
    CAPS='"CAP_KILL"' USER_JSON='{"uid":0,"gid":0}'
}
config() {
    local command=${1//\\/\\\\}
    command=${command//\"/\\\"}
    cat > "$BUNDLE/config.json" <<JSON
{
  "ociVersion": "1.2.0",
  "process": {
    "terminal": $TERMINAL, "user": $USER_JSON, "args": ["sh", "-c", "$command"],
    "env": ["PATH=/bin", "GREETING=hello"], "cwd": "/",
    "capabilities": {"bounding": [$CAPS], "effective": [$CAPS], "permitted": [$CAPS]},
    "rlimits": [{"type": "RLIMIT_NOFILE", "soft": 512, "hard": 1024}]
    $PROCESS
  },
  "root": {"path": "rootfs", "readonly": $READONLY},
  "hostname": "testbox",
  "mounts": [
    {"destination": "/proc", "type": "proc", "source": "proc"},
    {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755"]},
    {"destination": "/dev/pts", "type": "devpts", "source": "devpts",
     "options": ["nosuid", "noexec", "newinstance", "ptmxmode=0666", "mode=0620"]},
    {"destination": "/sys", "type": "sysfs", "source": "sysfs", "options": ["nosuid", "noexec", "nodev", "ro"]},
    {"destination": "/sys/fs/cgroup", "type": "cgroup", "source": "cgroup", "options": ["nosuid", "ro"]}
    $MOUNTS
  ],
  "linux": {
    "namespaces": [$NS],
    "maskedPaths": ["/proc/kcore", "/proc/acpi", "/does/not/exist"],
    "readonlyPaths": ["/proc/sys", "/proc/sysrq-trigger"]
    $LINUX
  }
  $TOP
}
JSON
}
# run COMMAND: run it in a fresh container and print its output and exit code
run() {
    config "$1"
    rt run -b "$BUNDLE" "$BOX" 2>&1 </dev/null
    echo "exit=$?"
}
status() { rt state "$1" 2>&1 | sed -n 's/.*"status": "\(.*\)".*/\1/p'; }

mkdir -p "$BUNDLE"/rootfs/{bin,dev,etc,proc,sys,tmp}
cp "$BUSYBOX" "$BUNDLE/rootfs/bin/busybox"
chroot "$BUNDLE/rootfs" /bin/busybox --install -s /bin
chmod 1777 "$BUNDLE/rootfs/tmp"
reset

group_isolation() {
echo "# isolation"
check "exit code is passed on" "exit=7" "$(run 'exit 7')"
check "signal becomes 128+n" "exit=137" "$( (sleep 0.5; rt kill "$BOX" KILL) & run 'sleep 20')"
check "is PID 1" "1*exit=0" "$(run 'echo $$')"
check "hostname" "testbox*" "$(run hostname)"
check "environment" "hello*" "$(run 'echo $GREETING')"
check "only loopback exists and is up" "lo:UP*exit=0" \
    "$(run 'for i in /sys/class/net/*; do n=${i##*/}; ip link show $n | grep -q "[<,]UP" && echo $n:UP; done')"
check "host files are invisible" "no*" "$(run "test -e $WORK && echo yes || echo no")"
check "only container mounts are left" "0*" "$(run "grep -c ' $WORK' /proc/self/mounts")"
check "cgroup namespace hides the host path" "0::/*exit=0" "$(run 'cat /proc/self/cgroup')"
check "no descriptors leak into the container" "0 1 2 3 exit=0" "$(run 'ls /proc/self/fd | tr "\n" " "')"
check "rlimit" "512*1024*" "$(run 'ulimit -Sn; ulimit -Hn')"
}

group_filesystem() {
echo "# devices and filesystem"
check "/dev/null and /dev/zero work" "4*exit=0" "$(run 'echo x >/dev/null && head -c 4 /dev/zero | wc -c')"
check "/dev/fd links exist" "/proc/self/fd*" "$(run 'readlink /dev/fd')"
check "masked file is empty" "0*" "$(run 'wc -c < /proc/kcore')"
check "readonlyPaths" "*Read-only file system*" "$(run 'echo 1 > /proc/sys/kernel/shmmax')"
READONLY=true
check "read-only root" "*Read-only file system*" "$(run 'touch /file')"
check "other mounts stay writable" "exit=0" "$(run 'touch /dev/file')"
reset
mkdir "$BUNDLE/shared"; echo data > "$BUNDLE/shared/file"
MOUNTS=',{"destination":"/mnt/deep","source":"shared","options":["rbind","ro"]}'
check "read-only bind mount" "data*Read-only file system*" "$(run 'cat /mnt/deep/file; touch /mnt/deep/x')"
ln -s / "$BUNDLE/rootfs/escape"
MOUNTS=',{"destination":"/escape'$WORK'/pwned","type":"tmpfs","source":"tmpfs"}'
run true > /dev/null
check "symlinks cannot redirect mounts to the host" "no" "$([ -e "$WORK/pwned" ] && echo yes || echo no)"
reset
LINUX=',"devices":[{"path":"/dev/my/null","type":"c","major":1,"minor":3,"fileMode":384,"uid":5}]'
LINUX=',"devices":[{"path":"/dev/ptmx","type":"c","major":5,"minor":2}]'
check "/dev/ptmx stays the link to the container's own" "pts/ptmx*exit=0" "$(run 'readlink /dev/ptmx')"
LINUX=',"devices":[{"path":"/dev/my/null","type":"c","major":1,"minor":3,"fileMode":384,"uid":5}]'
check "linux.devices" "crw------- 1:3 5*" "$(run 'stat -c "%A %t:%T %u" /dev/my/null')"
reset

echo "# ephemeral storage"
config 'echo changed > /etc/new; cat /etc/new'
check "overlay is writable" "changed" "$(rt run --ephemeral -b "$BUNDLE" "$BOX" 2>&1)"
check "bundle is untouched" "no" "$([ -e "$BUNDLE/rootfs/etc/new" ] && echo yes || echo no)"
}

group_process() {
echo "# process credentials"
check "only the configured capabilities" "*CapPrm:?0000000000000020*CapBnd:?0000000000000020*" \
    "$(run 'grep Cap /proc/self/status')"
USER_JSON='{"uid":1000,"gid":1001,"additionalGids":[5,6],"umask":63}'
check "user and groups" "uid=1000 gid=1001 groups=5,6*0077*" "$(run 'id; umask')"
check "non-root user has no capabilities by default" "*CapEff:?0000000000000000*" "$(run 'grep Cap /proc/self/status')"
reset
PROCESS=',"noNewPrivileges":true,"oomScoreAdj":123'
check "no_new_privs and oom_score_adj" "1 123*" \
    "$(run 'echo $(sed -n "s/NoNewPrivs:.//p" /proc/self/status) $(cat /proc/self/oom_score_adj)')"
reset

echo "# seccomp"
FILTER='"seccomp":{"defaultAction":"SCMP_ACT_ALLOW","architectures":["SCMP_ARCH_X86_64"],"syscalls":[{"names":["chmod","fchmodat","fchmodat2","no_such_call"],"action":"SCMP_ACT_ERRNO","errnoRet":1}]}'
LINUX=",$FILTER"
check "filter without no_new_privs" "*not permitted*" "$(run 'chmod 700 /tmp')"
PROCESS=',"noNewPrivileges":true'
check "filter with no_new_privs" "*not permitted*" "$(run 'chmod 700 /tmp')"
reset
}

group_cgroups() {
echo "# cgroups"
LINUX=',"resources":{"memory":{"limit":33554432,"swap":33554432},"cpu":{"quota":50000,"period":100000,"shares":1024},"pids":{"limit":20},"unified":{"memory.oom.group":"1"}}'
check "limits are written" "33554432 0 50000 100000 39 20 1*" \
    "$(run 'cd /sys/fs/cgroup; echo $(cat memory.max memory.swap.max cpu.max cpu.weight pids.max memory.oom.group)')"
check "memory limit is enforced" "*exit=137" "$(run 'exec tail /dev/zero')"
check "pids limit is enforced" "*can't fork*" "$(run 'i=0; while [ $i -lt 40 ]; do sleep 1 & i=$((i+1)); done')"
LINUX=',"resources":{"devices":[{"allow":false,"access":"rwm"}]}'
CAPS=$ALL_CAPS
check "device filter denies others, allows defaults" "*not permitted*fine*" \
    "$(run 'mknod /dev/kmsg2 c 1 11; cat /dev/kmsg2 2>&1 | head -c 200; echo x > /dev/null && echo fine')"
LINUX=',"resources":{"devices":[{"allow":false,"access":"rwm"},{"allow":true,"type":"c","major":1,"minor":11,"access":"w"}]}'
check "device filter checks the access mode" "written*not permitted*" \
    "$(run 'mknod /dev/k c 1 11; : > /dev/k && echo written; head -c 1 /dev/k')"
LINUX=',"cgroupsPath":"/rt-test/nested"'
NS=${NAMESPACES/,\{\"type\":\"cgroup\"\}/}
check "cgroupsPath" "*/rt-test/nested*" "$(run 'cat /proc/self/cgroup')"
rmdir /sys/fs/cgroup/rt-test
reset
}

group_userns() {
echo "# user namespace"
NS="$NAMESPACES,{\"type\":\"user\"}"
LINUX=',"uidMappings":[{"containerID":0,"hostID":100000,"size":65536}],"gidMappings":[{"containerID":0,"hostID":100000,"size":65536}]'
check "root is mapped" "0 *0*100000*65536*exit=0" "$(run 'echo $(id -u) $(cat /proc/self/uid_map)')"
check "devices work" "fine*" "$(run 'echo x > /dev/null && echo fine')"
config 'echo x > /file && rm -r /etc && mkdir /etc && stat -c %u /file'
check "with overlay" "0" "$(rt run --ephemeral -b "$BUNDLE" "$BOX" 2>&1)"
TERMINAL=true
check "with terminal" "*/dev/pts/0*exit=0" "$(run tty)"
reset
}

group_lifecycle() {
echo "# lifecycle"
config 'trap "exit 3" TERM; echo started > /tmp/started; while :; do sleep 0.1; done'
rm -f "$BUNDLE/rootfs/tmp/started"
rt create --pid-file "$WORK/pid" -b "$BUNDLE" "$LIFE"
check "status after create" "created" "$(status "$LIFE")"
check "program has not run yet" "no" "$([ -e "$BUNDLE/rootfs/tmp/started" ] && echo yes || echo no)"
check "pid file" "$(rt state "$LIFE" | sed -n 's/.*"pid": \(.*\),/\1/p')" "$(cat "$WORK/pid")"
check "IDs are unique" "*already exists*" "$(rt create -b "$BUNDLE" "$LIFE" 2>&1)"
check "no exec before start" "*not running*" "$(rt exec "$LIFE" true 2>&1)"
echo garbage > "$BUNDLE/config.json"    # must have no effect any more
rt start "$LIFE"
sleep 0.5
check "status after start" "running" "$(status "$LIFE")"
check "program runs" "yes" "$([ -e "$BUNDLE/rootfs/tmp/started" ] && echo yes || echo no)"
check "cannot start twice" "*it is running*" "$(rt start "$LIFE" 2>&1)"
check "cannot delete while running" "*it is running*" "$(rt delete "$LIFE" 2>&1)"

echo "# exec"
check "joins the container" "testbox 0::/" "$(rt exec "$LIFE" sh -c 'echo $(hostname) $(cat /proc/self/cgroup)' 2>&1)"
check "sees its processes" "*started*" "$(rt exec "$LIFE" ps 2>&1)"
check "inherits confinement" "*CapBnd:?0000000000000020*" "$(rt exec "$LIFE" grep Cap /proc/self/status 2>&1)"
check "user, env and cwd" "5:6 v /tmp" \
    "$(rt exec -u 5:6 -e X=v --cwd /tmp "$LIFE" sh -c 'echo $(id -u):$(id -g) $X $(pwd)' 2>&1)"
rt exec "$LIFE" sh -c 'exit 9'; check "exit code" 9 $?
check "reports missing programs" "*executable file not found in*" "$(rt exec "$LIFE" nope 2>&1)"
check "terminal" "*/dev/pts/*" "$(rt exec -t "$LIFE" tty 2>&1 </dev/null)"

rt kill "$LIFE" TERM
sleep 0.5
check "status after kill" "stopped" "$(status "$LIFE")"
check "cannot kill when stopped" "*it is stopped*" "$(rt kill "$LIFE" 2>&1)"
rt delete "$LIFE"
check "deleted" "*does not exist*" "$(rt state "$LIFE" 2>&1)"
check "cgroup is removed" "no" "$(ls /sys/fs/cgroup/container-runtime | grep -q -e "-$$\$" && echo yes || echo no)"

config 'sleep 100'
rt create -b "$BUNDLE" "$LIFE" </dev/null >/dev/null 2>&1
rt delete "$LIFE"
check "created containers can be deleted" "*does not exist*" "$(rt state "$LIFE" 2>&1)"
}

group_terminal() {
echo "# example config"
cp "$(dirname "$0")/../examples/config.json" "$BUNDLE/config.json"
check "examples/config.json works" "*container 0::/*exit=5" \
    "$( (sleep 0.3; echo 'echo $(hostname) $(cat /proc/self/cgroup); exit 5'; sleep 0.3) | rt run -b "$BUNDLE" "$BOX" 2>&1; echo "exit=$?")"

echo "# terminal"
TERMINAL=true PROCESS=',"consoleSize":{"height":33,"width":77}'
check "run allocates one" "*/dev/pts/0*33 77*exit=0" "$(run 'tty; stty size; test -c /dev/console')"
check "input is relayed" "*got:abc*" \
    "$(config 'read x; echo got:$x'; (sleep 0.3; echo abc; sleep 0.3) | rt run -b "$BUNDLE" "$BOX" 2>&1)"
check "create needs a console socket" "*--console-socket*" "$(config true; rt create -b "$BUNDLE" x 2>&1)"
reset
}

group_concurrency() {
echo "# concurrency"
LINUX=',"resources":{"pids":{"limit":20}}'
config 'sleep 0.2; echo done'
check "many containers at the same time" "20" \
    "$(for i in $(seq 20); do rt run --ephemeral -b "$BUNDLE" "$BOX-$i" 2>&1 </dev/null & done | grep -c '^done$')"
config 'sleep 20'
rt create -b "$BUNDLE" "$LIFE" </dev/null >/dev/null 2>&1
check "only one start succeeds" "1" \
    "$(for i in $(seq 8); do (rt start "$LIFE" 2>/dev/null && echo started) & done | grep -c started)"
rt delete --force "$LIFE"
check "no state" "" "$(ls "$STATE")"
}

group_hooks() {
echo "# hooks"
cat > "$BUNDLE/hook.sh" <<HOOK
#!/bin/sh
echo "\$1 \$(hostname) \$(sed -n 's/.*"status": "\(.*\)".*/\1/p')" >> $WORK/hooks.log
HOOK
chmod +x "$BUNDLE/hook.sh"
cp "$BUNDLE/hook.sh" "$BUNDLE/rootfs/bin/hook.sh"
sed -i "s|$WORK/hooks.log|/tmp/hooks.log|" "$BUNDLE/rootfs/bin/hook.sh"
hook() { echo "\"$1\":[{\"path\":\"${2:-$BUNDLE/hook.sh}\",\"args\":[\"hook\",\"$1\"],\"env\":[\"PATH=/usr/sbin:/usr/bin:/sbin:/bin\"]}]"; }
TOP=",\"hooks\":{$(hook prestart),$(hook createRuntime),$(hook createContainer),$(hook startContainer /bin/hook.sh),$(hook poststart),$(hook poststop)}"
run 'sleep 0.3' > /dev/null
HOST=$(hostname)
check "run in order, in the right namespaces, with the right status" \
    "prestart $HOST creating createRuntime $HOST creating createContainer testbox creating poststart $HOST running poststop $HOST stopped " \
    "$(tr '\n' ' ' < "$WORK/hooks.log")"
check "startContainer runs inside" "startContainer testbox created" "$(cat "$BUNDLE/rootfs/tmp/hooks.log")"
for stage in prestart createContainer startContainer poststart; do
    TOP=",\"hooks\":{\"$stage\":[{\"path\":\"/bin/false\"}]}"
    check "failing $stage hook aborts" "error: $stage hook '/bin/false' failed*exit=1" "$(run 'sleep 5')"
    check "... and nothing is left" "*does not exist*" "$(rt state "$BOX" 2>&1)"
done
TOP=',"hooks":{"createRuntime":[{"path":"/bin/sleep","args":["sleep","60"],"timeout":1}]}'
check "hook timeout" "*timed out*exit=1" "$(run true)"
reset
}

group_errors() {
echo "# errors leave nothing behind"
check "program not found" "*'nope': executable file not found in*" \
    "$(config x; sed -i 's/"sh", "-c", "x"/"nope"/' "$BUNDLE/config.json"; rt run -b "$BUNDLE" "$BOX" 2>&1)"
MOUNTS=',{"destination":"/x","type":"nosuchfs","source":"none"}'
check "bad mount" "*nosuchfs*exit=1" "$(run true)"
reset
LINUX=',"resources":{"unified":{"memory.nonsense":"1"}}'
check "bad cgroup setting" "*memory.nonsense*exit=1" "$(run true)"
reset
check "no cgroups" "no" "$(ls /sys/fs/cgroup/container-runtime | grep -q -e "-$$\$" && echo yes || echo no)"
check "no state" "" "$(ls "$STATE")"

echo "# namespaces by path"
unshare -n sleep 30 &
NS_PID=$!
sleep 0.3
NS=${NAMESPACES/\"type\":\"network\"/\"type\":\"network\",\"path\":\"/proc/$NS_PID/ns/net\"}
check "joins an existing one" "*$(readlink /proc/$NS_PID/ns/net | tr -dc 0-9)*" "$(run 'readlink /proc/self/ns/net')"
NS=${NAMESPACES/\"type\":\"network\"/\"type\":\"network\",\"path\":\"/proc/$NS_PID/ns/ipc\"}
check "refuses one of the wrong type" "*joining network namespace*exit=1" "$(run true)"
kill $NS_PID
reset
}

group_manager() {
echo "# what containerd does"
LOG=$WORK/log.json
crt() { rt --log "$LOG" --log-format json "$@"; }
CAPS='"CAP_KILL","CAP_CHOWN"'
config 'echo $LISTEN_FDS > /tmp/fds; while :; do sleep 0.1; done'
check "state directory without containers" "[]" "$(rt list --format=json)"
crt create --bundle "$BUNDLE" --pid-file "$WORK/pid" --no-new-keyring "$LIFE" </dev/null >/dev/null
crt start "$LIFE"
check "nothing is logged on success" "" "$(cat "$LOG")"
crt start "$LIFE" 2>/dev/null
check "errors are logged as JSON" '{"level":"error","msg":"cannot start container*","time":"20*Z"}' "$(cat "$LOG")"
check "list" "*$LIFE*running*" "$(rt list)"
check "ps as JSON" "[[]$(cat "$WORK/pid")*]" "$(rt ps --format json "$LIFE")"
check "ps as a table" "PID*$(cat "$WORK/pid")*sh*" "$(rt ps "$LIFE")"

cat > "$WORK/process.json" <<JSON
{"args":["sh","-c","echo \$X \$(id -u) > /tmp/exec; sleep 50"],"cwd":"/","env":["PATH=/bin","X=value"],
 "user":{"uid":0,"gid":0},"capabilities":{"bounding":["CAP_CHOWN"],"effective":["CAP_CHOWN"],"permitted":["CAP_CHOWN"]}}
JSON
crt exec --process "$WORK/process.json" --detach --pid-file "$WORK/exec-pid" "$LIFE" </dev/null >/dev/null
check "exec --process --detach returns" "0" "$?"
sleep 0.3
check "its process is used" "value 0" "$(cat "$BUNDLE/rootfs/tmp/exec")"
check "its capabilities are used" "*CapEff:?0000000000000001*" "$(cat /proc/"$(cat "$WORK/exec-pid")"/status)"
check "exec needs exactly one program" "*either a program or*" "$(rt exec --process "$WORK/process.json" "$LIFE" true 2>&1)"

rt pause "$LIFE"
check "pause" "paused" "$(status "$LIFE")"
check "no exec while paused" "*it is paused*" "$(rt exec "$LIFE" true 2>&1)"
check "no delete while paused" "*it is paused*" "$(rt delete "$LIFE" 2>&1)"
rt resume "$LIFE"
check "resume" "running" "$(status "$LIFE")"
check "cannot resume twice" "*it is running*" "$(rt resume "$LIFE" 2>&1)"

limits() { rt exec "$LIFE" sh -c 'cd /sys/fs/cgroup; echo $(cat memory.max memory.swap.max pids.max cpu.max)'; }
echo '{"memory":{"limit":67108864,"swap":100663296},"pids":{"limit":30},"cpu":{"quota":20000,"period":100000}}' |
    rt update --resources=- "$LIFE"
check "update" "67108864 33554432 30 20000 100000" "$(limits)"
echo '{"memory":{"swap":67108864},"cpu":{"shares":512}}' | rt update -r - "$LIFE"
check "update changes only what is given" "67108864 0 30 20000 100000" "$(limits)"
check "update refuses swap below memory" "*memory.limit*" "$(echo '{"memory":{"swap":1000}}' | rt update -r - "$LIFE" 2>&1)"

kill -KILL "$(cat "$WORK/pid")"
sleep 0.3
check "kill reports a dead container" "*container not running*" "$(rt kill "$LIFE" 9 2>&1)"
rt kill --all "$LIFE" 9
check "kill --all works on it" "0" "$?"
rt delete "$LIFE"

config 'echo $LISTEN_FDS $LISTEN_PID; cat <&3; cat <&4'
echo first > "$WORK/3"; echo second > "$WORK/4"
check "LISTEN_FDS and --preserve-fds" "1 1*first*second*" \
    "$(LISTEN_FDS=1 rt run --preserve-fds 1 -b "$BUNDLE" "$BOX" 3<"$WORK/3" 4<"$WORK/4" 2>&1)"
check "descriptors must be open" "*descriptor 3*not open*" "$(rt run --preserve-fds 1 -b "$BUNDLE" "$BOX" 2>&1 3<&-)"
check "run --keep" "stopped" "$(config true; rt run --keep -b "$BUNDLE" "$LIFE"; status "$LIFE")"
rt delete "$LIFE"
config 'sleep 50'
rt run --detach -b "$BUNDLE" "$LIFE" </dev/null >/dev/null 2>&1
check "run --detach" "running" "$(status "$LIFE")"
rt delete --force "$LIFE"

mkdir -p "$BUNDLE/shared/sub"
mount -t tmpfs tmpfs "$BUNDLE/shared/sub"
MOUNTS=',{"destination":"/mnt/deep","source":"shared","options":["rbind","ro","rro"]}'
check "recursive read-only" "*Read-only file system*" "$(run 'touch /mnt/deep/sub/x')"
umount "$BUNDLE/shared/sub"
reset
check "features lists only valid JSON names" "*\"rro\"*\"systemd\": true*" "$(rt features)"
check "version" "ContainerRuntime_C version *spec: 1.*" "$(rt --version)"
}

group_network() {
if command -v ip > /dev/null && command -v iptables > /dev/null; then
    echo "# network"
    RULES=$(iptables-save | grep '^-A')
    config 'sleep 100'
    rt create --network -b "$BUNDLE" "$LIFE-1" </dev/null >/dev/null 2>&1; rt start "$LIFE-1"
    rt create --network -b "$BUNDLE" "$LIFE-2" </dev/null >/dev/null 2>&1; rt start "$LIFE-2"
    check "first container reaches the host" "*1 packets received*" "$(nsenter -t "$(rt state "$LIFE-1" | sed -n 's/.*"pid": \(.*\),/\1/p')" -n busybox ping -c1 -W2 10.88.0.1 2>&1)"
    check "two containers reach each other" "*1 packets received*" "$(nsenter -t "$(rt state "$LIFE-2" | sed -n 's/.*"pid": \(.*\),/\1/p')" -n busybox ping -c1 -W2 10.88.0.2 2>&1)"
    rt delete --force "$LIFE-1"; rt delete --force "$LIFE-2"
    sleep 0.5
    check "interfaces are removed" "" "$(ip -o link | grep crt)"
    check "firewall rules are removed" "$RULES" "$(iptables-save | grep '^-A')"
fi
}

[ $# -gt 0 ] || set -- isolation filesystem process cgroups userns lifecycle terminal concurrency hooks errors manager network
for group in "$@"; do
    reset
    "group_$group"
done

echo
echo "$COUNT checks, $FAILURES failures"
[ "$FAILURES" -eq 0 ]
