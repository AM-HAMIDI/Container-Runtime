# Using the runtime below Docker

Docker does not start containers itself:

```
docker  ->  dockerd  ->  containerd  ->  containerd-shim-runc-v2  ->  runc, or this runtime
```

There is no single specification for the last arrow. What a replacement for runc has to do is the
sum of three things:

1. the [OCI runtime spec](../OCI_spec/) for `config.json` and the life of a container,
2. the OCI [command line interface](command-line-interface.md) and the features structure
   ([general](features.md), [Linux](features-linux.md)), copied here,
3. everything else that containerd and dockerd do with runc, described below. It was collected from
   the source of containerd 2.2 (`cmd/containerd-shim-runc-v2`), its library
   [go-runc](https://github.com/containerd/go-runc), and Docker 29 (`daemon/`).

Where the OCI command line document and runc differ, containerd expects what runc does. In particular,
`--console-socket` is a path and gets a plain message without a reply, and `kill` takes the signal as
an argument.

## Commands that are used

All of them start with `--root DIR --log FILE --log-format json`, and `--systemd-cgroup` if Docker
uses that driver.

| Docker | Command |
|---|---|
| `run`, `create`, `start` | `create --bundle DIR --pid-file FILE [--console-socket PATH] [--no-new-keyring] ID`, then `start ID` |
| `exec`, health checks | `exec --process FILE --detach --pid-file FILE [--console-socket PATH] ID` |
| `stop`, `kill` | `kill ID SIGNAL`, and `kill --all ID 9` for what is left without a PID namespace |
| `rm`, or the end of a container | `delete [--force] ID` |
| `pause`, `unpause` | `pause ID`, `resume ID` |
| `update` | `update --resources=- ID`, with `linux.resources` as JSON on stdin |
| `top` | `ps --format json ID`: an array of host PIDs |
| start of dockerd, `docker info` | `features`, `--version` |

`docker stats` reads the cgroup directly, so all controllers must be enabled even without limits.

## Behaviour that is relied on

- **The container must outlive the command.** After `create` and `exec --detach`, its process becomes a
  child of the shim, which is a subreaper and collects the exit code. `--pid-file` tells it the PID.
- **Standard streams are passed through untouched.** With a terminal, the process must let go of the
  streams of `create` at once, not at `start`: the shim waits for the end of that output.
- **Errors are read from the log file**: the last line with `"level": "error"`. Its `msg` is what the
  user sees.
- **Some texts have a meaning.** The `docker` command exits with 127 for `executable file not found` and
  `no such file or directory`, and with 126 for `permission denied`, all in lower case. The shim looks for
  `container not running` and `does not exist`.
- **The systemd cgroup driver** is the default on hosts with systemd. `linux.cgroupsPath` then has the form
  `system.slice:docker:ID`, and the runtime asks systemd over D-Bus for the scope `docker-ID.scope`.
- **Docker adapts to `features`.** For example, it only asks for recursively read-only mounts (`rro`) if the
  runtime lists them.

## Installation

```bash
./compile.sh
sudo scripts/install_docker_runtime.sh            # needs jq
docker run --rm -it --runtime container-runtime alpine
```

The script copies the program to `/usr/local/bin/container-runtime` and adds this to
`/etc/docker/daemon.json`:

```json
{ "runtimes": { "container-runtime": { "path": "/usr/local/bin/container-runtime" } } }
```

With `--default` it also sets `"default-runtime"`, so that `--runtime` is not needed. To undo it, remove the
entries and run `sudo systemctl reload docker`.

## Not supported

- `docker checkpoint` (`checkpoint` and `restore`), and the `events` and `spec` commands of runc
- `--device-read-bps` and the other I/O throttling options, `--blkio-weight-device`, `--cpu-rt-runtime`
- rootless Docker, and hosts with cgroup v1
- `DOCKER_RAMDISK` (`--no-pivot`)

These fail with an error message. BuildKit (`docker buildx`, and `docker build` where it is the default)
brings its own way of calling runc and does not use the runtimes registered with Docker.

## Tests

`tests/docker/engine_test.sh` uses a Docker engine the way a user does. CI runs it on a machine whose engine
has this runtime as its default, once per cgroup driver. To run it locally without touching your own engine:

```bash
tests/docker/run_docker_engine.sh systemd         # or cgroupfs
tests/docker/run_docker_engine.sh systemd runc    # the same checks with the original, for comparison
```
