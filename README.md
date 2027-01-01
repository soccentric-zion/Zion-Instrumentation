# Zion-Instrumentation

On-device management and monitoring daemons for the Zion platform (AMD Kria KV260 and KR260).

Zion-Instrumentation is a C++17 suite of ten daemons. `istate` is the hub: it stores the configuration and device state, supervises the other daemons and offers the local APIs. Nine more daemons each own one area, such as networking, alarms or backup, and talk only to `istate`, using gRPC over Unix sockets. Every daemon has a command-line tool. Local applications use the same hub to raise alarms and report metrics.

## Daemons

| Daemon | Tool | Owns |
|---|---|---|
| `istate` | `istate_ctrl` | Hub: configuration, persistent state in `/pst`, supervision, link to Zion-HQ |
| `networkd` | `network_ctrl` | Interfaces, Wi-Fi, firewall, SSH, WireGuard and time services |
| `monitord` | `monitor_ctrl` | CPU, memory, disk and thermal sampling, storage wear |
| `hardware` | `hardware_ctrl` | Board devices: GPIO, LED and CAN, as listed in the board descriptor |
| `faults` | `fault_ctrl` | Finds faults in the kernel log; read-only |
| `alarms` | `alarm_ctrl` | Alarm state; applications raise and clear alarms |
| `logmanager` | `log_ctrl` | Journal and application logs, rotation, support bundles |
| `telemetry` | `telemetry_ctrl` | Metrics and health score |
| `ota` | `ota_ctrl` | Client of Zion-OTA-Agent: install, confirm and roll back updates |
| `backup` | `backup_ctrl` | Encrypted backup and restore of the configuration |

On a device the programs are installed as `instr-<daemon>`, with a systemd unit of the same name.

## Features

- Every setting records where it came from: default, application, local user or HQ
- Settings files, alarm catalog and fault rules are described by JSON Schema (`schemas/`)
- Hardware differences live in YAML board descriptors, not in the code
- A simulated platform runs the full set of daemons on a PC, without a board
- Each daemon runs as its own unprivileged user with a restricted systemd unit
- Network changes that could cut you off are undone unless they are confirmed in time
- HQ link over TLS, with reports kept on disk until HQ has stored them

## Status

The repository has unit, contract, integration and fault-injection tests, plus container tests with real systemd, a real network stack and the real Zion-HQ gateway. No result from a physical board is recorded here.

Known gaps:

- **Formatting and static analysis need host tools.** The build image has no clang tools, so `make check-format`, `make format` and `make tidy` fail in Docker. Use `BUILD_IN_DOCKER=0` with clang-format and clang-tidy installed.
- The container in `test/sim-device/` cannot be built: its Dockerfile does not install the required libcurl.

## Supported boards

| Board | Descriptor set |
|---|---|
| Kria KV260 and KR260 | `zynq-ultrascale` |

The recipe in meta-zion accepts only these two boards. `descriptors/` also holds sets for NXP i.MX 8M Plus, NVIDIA Jetson AGX Orin, NVIDIA Jetson Orin Nano, Raspberry Pi 4B, Raspberry Pi 5, TI Sitara AM62, x86-64, AMD Zynq-7000; the Zion image does not use them.

Each set has three files: `devices-`, `capabilities-` and `resource-profile-<set>.yaml`.

## Quick start

You need Linux, Git, GNU Make and Docker, usable without `sudo`. The first build creates a Docker image with the compiler and libraries.

```bash
git clone https://github.com/soccentric-zion/Zion-Instrumentation.git
cd Zion-Instrumentation
make setup    # check Docker and add the buildx plugin
make build    # build into build-host-debug/
make test
```

To build without Docker, install a C++17 compiler, CMake, protobuf, gRPC, yaml-cpp, OpenSSL, libcurl, Duktape and GoogleTest, then add `BUILD_IN_DOCKER=0`. `docker/Dockerfile` lists the Ubuntu packages.

There is no run target. The Zion image installs the daemons and systemd starts them.

## Usage

Run the tools on the device as root. Each has `--help`.

```bash
istate_ctrl status
istate_ctrl spokes
istate_ctrl config-get --daemon monitord
monitor_ctrl sample-once
alarm_ctrl list
log_ctrl tail
```

Changes made with these tools last until the restart. Only `istate` stores settings.

| Path on the device | Purpose |
|---|---|
| `/run/instrumentation/configuration.sock` | API for the local configuration service |
| `/run/instrumentation/application.sock` | API for local applications |
| `/run/instrumentation/<daemon>-ctrl.sock` | Used by the tools; root only |
| `/etc/instrumentation/` | Board descriptors |
| `/usr/share/instrumentation/defaults/` | Default settings, used on first start |
| `/pst` | Stored settings and state |
| `/var/log/instrumentation/app.log` | Log file for applications |

An application needs to be in the group `instr-apps`. It can then raise and clear alarms, report metrics and read settings with `ApplicationApi` from [`proto/istate.proto`](proto/istate.proto). See [`docs/example-client/`](docs/example-client/) for a small client.

| Variable | Purpose |
|---|---|
| `INSTR_PLATFORM` | `native` or `simulated`; same as `--platform` |
| `INSTR_APPLY_NETWORK` | `1` lets a daemon change the system's network; otherwise it does not |
| `INSTR_UNIT_CONTROL` | `1` lets `istate` start and stop units |
| `INSTR_OTA_AGENT_TARGET` | Another address for Zion-OTA-Agent, for development |

## Commands

| Command | Purpose |
|---|---|
| `make setup` | Check Docker and add the buildx plugin |
| `make build` | Build into `build-<preset>/` |
| `make test` | Build and run the tests |
| `make test-device` | Start all units under systemd in a container |
| `make test-network` | Apply settings to real systemd-networkd and nftables in a container |
| `make test-hq ZION_HQ=<path>` | Run against the Zion-HQ gateway; needs a checkout of it |
| `make check-format` | Check the formatting |
| `make format` | Apply the formatting |
| `make tidy` | Run clang-tidy |
| `make ci` | Run the pipeline stages; needs Python 3 |
| `make clean` | Remove the build folder |
| `make help` | List the main targets |

Add `PRESET=` for another preset from `CMakePresets.json`, for example `host-release`, `asan`, `tsan` or `coverage`. `make lint` only prints a notice.

## Testing

`make test` needs no hardware. It covers the libraries and each daemon, the protocol files, the hub with all nine daemons on the simulated platform, and failures such as a full disk or a damaged `/pst`. It also checks that the protocol files match those of Zion-HQ and Zion-OTA-Agent.

To run only the full set of daemons after a build:

```bash
./build-host-debug/test/integration_harness
```

A program built in Docker may need libraries that your host does not have. `make test-network` needs a host kernel with nf_tables, bonding and WireGuard. `Jenkinsfile` adds a coverage gate, sanitizers and static analysis.

## Repository layout

| Path | Contents |
|---|---|
| `daemons/` | The ten daemons |
| `tools/` | Command-line tools and CI helpers |
| `lib/` | Shared code: common, platform, control sockets, transport |
| `proto/` | gRPC interfaces |
| `schemas/` | JSON Schemas for the YAML files |
| `catalog/` | Alarm catalog, fault rules and code generator |
| `descriptors/` | Board descriptors |
| `system/` | systemd units, users, udev rules and default settings |
| `test/` | Unit, contract, integration and fault tests |
| `docs/` | Documentation and example client |

## How it fits

![How Zion-Instrumentation fits in](docs/diagrams/system.drawio.svg)

- [meta-zion](https://github.com/soccentric-zion/meta-zion) has the recipe and installs the package in the production and validation images
- [Zion-Configuration](https://github.com/soccentric-zion/Zion-Configuration) is a client of `istate` over a Unix socket
- The `ota` daemon controls [Zion-OTA-Agent](https://github.com/soccentric-zion/Zion-OTA-Agent) over a Unix socket
- `istate` connects to [Zion-HQ](https://github.com/soccentric-zion/Zion-HQ) over gRPC with TLS

## Documentation

- [Getting started](docs/getting-started.md)
- [Design and reference](docs/overview.md) (partly outdated: the build now uses Docker)
- [Network and host settings](docs/network-config.md)
- [Backup, restore and factory reset](docs/backup-and-reset.md)
- [Interface reference](docs/interface.md)
- [Changelog](CHANGELOG.md)

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md). Report security problems as described in [SECURITY.md](SECURITY.md), not in a public issue.

## License

Dual licensed: AGPL-3.0-only ([LICENSE](LICENSE)) or a [proprietary license](LICENSE-PROPRIETARY.md). Third-party code keeps its own license.
