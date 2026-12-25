# Zion Instrumentation

Complete C++17 on-device software management and observability suite for the
Zion platform on AMD Zynq UltraScale+ (Kria KV260 and KR260), plus its Yocto
integration and test suite. Descriptors for other boards are included.

**Ten daemons, one external face.** `istate` is the hub: system state,
provisioning, persistent configuration, orchestration, and the only process
with an external interface (local gRPC-over-UDS for Configuration, gRPC over
TLS to HQ). The nine spokes — `networkd`, `monitord`,
`hardware`, `faults`, `alarms`, `logmanager`, `telemetry`, `ota`, `backup` —
talk to istate and to nothing else (R1). `Configuration` (the local web UI)
is architecturally identical to a spoke: a gRPC-over-UDS client of istate.

```
instrumentation/
  proto/        one .proto per daemon + common.proto (R3: one wire format)
  lib/
    common/     config+origins, JSON+schema validation, logging, timestamps,
                rate limiter, atomic writes, crypto (SHA-256,
                HMAC, X25519, ChaCha20, HKDF), command tables, tar, ctrl
                framing, daemon skeleton
    platform/   abstraction layer + complete simulated implementation +
                native sysfs/procfs implementation + declarative descriptors
    ctrl/       raw-UDS control server/client + shared _ctrl tool main
    transport/  gRPC-over-UDS plumbing shared by all ten daemons
  daemons/      istate + nine spokes (domain logic separate from transport)
  tools/        one _ctrl per daemon with full operation coverage
  schemas/      JSON Schema for every YAML format (validated at load)
  catalog/      master alarm catalog + code generator; default fault rules
  descriptors/  per-board device descriptors, resource profiles, capabilities
  system/       systemd units, sysusers.d, tmpfiles.d, udev, default YAML set
  test/         unit, contract, integration harness, fault injection,
                secret-leak
  docs/         generated interface reference (docgen.py, cannot drift)
```

## Topology

Everything below the `device` line runs on-box; HQ lives off-device.
istate is the hub and the only process with an external face (R2); the nine spokes, Configuration and colocated applications are all
gRPC-over-UDS clients of istate and of nothing else (R1).

```
                                      ┌─────────────────────────────────────────────────────────────────────┐
                                      │                        HQ — cloud fleet plane                       │
                                      │fleet management · configuration · monitoring                        │
                                      │pairs a device by one-time token, gives it a credential              │
                                      │stores every report exactly once, by its number                      │
                                      │signs config pushes · serves update artifacts                        │
                                      │ingests telemetry · faults · alarms · events · health · backups      │
                                      │staged canary rollout · auto-halt on regression                      │
                                      │config-drift compare                                                 │
                                      │devices report effective config vs intent                            │
                                      └──────────────────────────────────┬──────────────────────────────────┘
        gRPC over TLS · zionhq.agent AgentLink — ONE stream dialled by   │ ▲ north · numbered reports: telemetry, events,
        istate, server certificate always verified · device identity =   │ │  faults, alarms, health, update progress,
        the credential HQ issued at pairing, kept in                     │ │  config and command results
        /pst/system/istate/hq-link.yaml (0600)                           │ ▼ south · acks of stored reports
                                                                         │ │  signed config pushes · commands: backup,
                                                                         │ │  restore, factory reset, apply update
                                                                         │
 ════════ device ════════════════════════════════════════════════════════════════════════════════════════════════════
                                                                         │
┌───────────────────────────────┐   ┌────────────────────────────────────┴────────────────────────────────────┐
│     colocated applications    │   │       istate · the hub — R1 hub-and-spoke · R2 sole external face       │
│ApplicationApi (gRPC/UDS) on   │   │peers: nine spokes + Configuration + colocated applications (R1)         │
│/run/.../application.sock      │──►│gRPC-over-UDS server — one socket per peer:                              │
│0660 · group instr-apps        │   │  /run/instrumentation/<daemon>.sock · 0660 · instr:<daemon>             │
│RaiseAlarm / ClearAlarm —      │   │  handshake: name · build ver · proto schema ver · capability list       │
│R5: only apps declare alarms;  │   │  schema mismatch → refuse the registration + raise an alarm             │
│CRITICAL → needs_snapshot      │   │  streams: samples · fault events · telemetry batches ·                  │
│Register / ReportMetrics (§7.8)│   │           OTA progress · log tail → fan-out to HQ AND Configuration     │
│GetConfig / SetAppConfig —     │   │gRPC client → HQ: AgentLink over TLS (R3: one                            │
│lands origin=app, never        │   │  wire format — gRPC/UDS on-box · gRPC/TLS to HQ)                        │
│overwrites operator 'local'    │   │northbound spool: disk-backed · bounded · drains on reconnect ·          │
│GetSystemInfo                  │   │  jittered backoff · drop policy:                                        │
│logs → app.log → logmanager    │   │  oldest telemetry first — NEVER alarms or faults                        │
└───────────────────────────────┘   │config service: per-key origin — default / app / local / hq              │
                                    │  HQ pushes signed + verified on device · resets consult origin          │
┌───────────────────────────────┐   │  → operator 'local' edits survive · config change needs NO OTA          │
│  Configuration — local web UI │   │orchestrator: liveness-checks spokes, restarts hung · spokes             │
│Rust · on-box · stateless      │   │  survive istate crash and re-attach · timeline/event fan-out ·          │
│NO device state of its own:    │   │  budgets · audit trail                                                  │
│every read/write is an istate  │──►│time: CLOCK_MONOTONIC + boot id on every record · re-stamp on            │
│call — never touches systemd,  │   │  time-source lock — history never reorders                              │
│network stack, update system   │   │startup: faults/monitord/hw → alarms/logmgr/telemetry →                  │
│or /pst directly (§3.3)        │   │  networkd → ota/backup → HQ session LAST (R10)                          │
│pairing with HQ lives in       │   │/pst: SOLE writer (R4) · atomic temp→fsync→rename · redundant            │
│istate; Config renders it      │   │  copy · both corrupt → boot unprovisioned + report                      │
├───────────────────────────────┤   └─────┬───────────────────────────────────────────────────────────────────┘
│ConfigurationApi (gRPC/UDS):   │         │
│GetSystemInfo · GetConfig ·    │ ┐───────┘
│SetConfig (origin-tracked)     │ ├─────────────────────┬────────────────────────────────────────┬
│ListSpokes · SpokeControl      │ │                     │                                        │
│Reset · StreamEvents/Logs      │ │   ┌─────────────────┴──────────────────┐   ┌─────────────────┴──────────────────┐
│GetHealthScore · Budgets       │ │   │           networkd — R8            │   │              monitord              │
│PairHq · UnpairHq ·            │ │   │owns ALL network-adjacent (R8):     │   │periodic resource sampling:         │
│GetHqLink · RelayCommand       │ │   │interfaces, wireless, routing, DNS, │   │cpu, memory, disk, thermal, power   │
└───────────────────────────────┘ │   │firewall, SSH, port forwarding      │   │sources                             │
                                  │   │WireGuard tunnel bring-up; killing  │   │storage wear: eMMC lifetime, SD     │
┌───────────────────────────────┐ │   │changes auto-revert if HQ is not    │   │health, SMART                       │
│  _ctrl tools — one per daemon │ │   │reachable within the timeout        │   │samples stream to istate at a       │
│istate_ctrl · alarm_ctrl ·     │ │   │time servers of chrony              │   │configured interval → batches       │
│ota_ctrl · backup_ctrl ·       │ │   │                                    │   │northbound via istate               │
│network_ctrl · monitor_ctrl ·  │ │   └────────────────────────────────────┘   └────────────────────────────────────┘
│hardware_ctrl · fault_ctrl ·   │ │
│log_ctrl · telemetry_ctrl      │ ├─────────────────────┬────────────────────────────────────────┬
│raw-UDS (not gRPC) · 0600,     │ │                     │                                        │
│root-only, runtime-only —      │ │   ┌─────────────────┴──────────────────┐   ┌─────────────────┴──────────────────┐
│NEVER persists to /pst (§3.2)  │ │   │           hardware — R7            │   │            faults — R6             │
│one shared command table:      │ │   │ONLY hardware writer (R7): full     │   │kernel log observer, READ-ONLY:     │
│gRPC + ctrl both dispatch →    │ │   │control of board devices            │   │never configures hardware, never    │
│full coverage · --help ·       │ │   │GPIO, LED, USB, CAN, display        │   │raises alarms (R6)                  │
│--json · completion            │ │   │hardware watchdog · boot slot       │   │fault IDs share the 32-bit alarm    │
└───────────────────────────────┘ │   │control, rollback, golden boot      │   │scheme → HQ correlates kernel       │
                                  │   │thermal zones · power sources       │   │fault ↔ app-raised alarm            │
┌───────────────────────────────┐ │   │driven by declarative per-board     │   │rate-limited: token bucket,         │
│  notes — the non-negotiables  │ │   │descriptors — no #ifdefs (R9)       │   │'suppressed N events' summary       │
│R1 hub-and-spoke: nine spokes  │ │   └────────────────────────────────────┘   └────────────────────────────────────┘
│talk to istate, to nothing else│ │
│R2 istate = only external face;│ ├─────────────────────┬────────────────────────────────────────┬
│no other daemon knows HQ exists│ │                     │                                        │
│R3 gRPC everywhere: UDS on-box,│ │   ┌─────────────────┴──────────────────┐   ┌─────────────────┴──────────────────┐
│TLS to HQ · one IDL            │ │   │            alarms — R5             │   │             logmanager             │
│R4 istate alone writes /pst    │ │   │alarm state machine · declared by   │   │collects journal + app.log          │
│R5 alarms declared, never      │ │   │apps ONLY, never inferred (R5)      │   │(instr-apps group, setgid)          │
│inferred · R6 faults read-only │ │   │X.733 fields: probable cause,       │   │rotation · retention · level        │
│R7 hardware only writer · R8   │ │   │specific problem, correlated        │   │control · storage budgets           │
│networkd owns network-adjacent │ │   │notifications — HQ groups across    │   │bundles: tar on demand, fetched     │
│R9 no #ifdefs outside platform │ │   │the fleet                           │   │via handle                          │
│R10 degrade, don't block:      │ │   │escalation = config (HQ or local)   │   │live tail: filtered, rate-limited,  │
│HQ, spoke or clock loss        │ │   │· auto-clear policy                 │   │auto-stop on timeout                │
│never stops the device         │ │   └────────────────────────────────────┘   └────────────────────────────────────┘
└───────────────────────────────┘ │
                                  ├─────────────────────┬────────────────────────────────────────┬
                                  │                     │                                        │
                                  │   ┌─────────────────┴──────────────────┐   ┌─────────────────┴──────────────────┐
                                  │   │             telemetry              │   │                ota                 │
                                  │   │metric registry: gauge/counter,     │   │apply-artifact · confirm ·          │
                                  │   │app-registered (§7.8)               │   │rollback — unconfirmed update       │
                                  │   │health score                        │   │auto-rolls back                     │
                                  │   │collects per YAML config at a       │   │artifact streamed down via          │
                                  │   │configured interval → batches       │   │istate · lands on disk before       │
                                  │   │→ istate → spool → HQ + Config      │   │apply                               │
                                  │   │spool-full: drop oldest telemetry   │   │canary: fault rate, health,         │
                                  │   │first, report the drop              │   │version → HQ staged rollout         │
                                  │   └────────────────────────────────────┘   └────────────────────────────────────┘
                                  │
                                  ├─────────────────────┬────────────────────────────────────────┬
                                                        │                                        │
                                      ┌─────────────────┴──────────────────┐   ┌─────────────────┴──────────────────┐
                                      │               backup               │   │      /pst — persistent store       │
                                      │tar snapshot of /pst; restore =     │   │istate is the SOLE writer (R4);     │
                                      │untar under istate direction (R4)   │   │all others via istate's API         │
                                      │snapshot → HQ + Config via istate   │   │atomic: temp → fsync → rename,      │
                                      │excludes factory/, WG keys —        │   │checksum · redundant copy           │
                                      │device identity is NOT portable     │   │both copies corrupt → boot          │
                                      │encrypted: local key derived from   │   │unprovisioned + report alarm        │
                                      │device identity; to HQ encrypted    │   │config lives here → HQ can          │
                                      │to HQ's public key                  │   │reconfigure any daemon w/o OTA      │
                                      └────────────────────────────────────┘   └────────────────────────────────────┘


        nine spokes — gRPC-over-UDS to istate and to nothing else (R1) · no daemon-to-daemon links
        startup: istate → faults, monitord, hardware → alarms, logmanager, telemetry → networkd →
        ota, backup → HQ session LAST — never a precondition for local operation (R10)
```

istate is the server on every spoke socket
(`/run/instrumentation/<daemon>.sock`, 0660, owned `instr:<daemon>`). A
spoke dials in on start and registers with its name, build version, proto
schema version and capability list; on a schema mismatch istate refuses the
registration and raises an alarm — it never silently degrades a mismatched
peer. Streaming where the data is a stream (monitord samples, fault events,
telemetry batches, OTA progress, log tail), unary otherwise.

| Spoke | Owns |
|---|---|
| `networkd` | interfaces, wireless, routing, DNS, firewall, SSH, WireGuard tunnels, time daemons (R8) |
| `monitord` | resource sampling, storage wear |
| `hardware` | the only hardware writer — GPIO, LED, USB, CAN, display (R7) |
| `faults` | kernel log observation, read-only (R6) |
| `alarms` | alarm state, escalation, X.733 fields; declared by applications, never inferred (R5) |
| `logmanager` | journal and `app.log` collection, bundles, live tail |
| `telemetry` | metrics, health score, northbound batches |
| `ota` | client of Zion-OTA-Agent: status, upload, install, reboot, confirm, rollback |
| `backup` | encrypted archives of the configuration (no keys, no HQ pairing, no accounts); all-or-nothing restore |

### istate ↔ Configuration

Configuration — the local Rust web UI running on the same box — is a
gRPC-over-UDS client of istate, architecturally identical to a spoke (§3.3):

- It holds no device state. Every read and write is an istate call; it never
  touches systemd, the network stack, the update system, or /pst directly.
- Pairing with HQ lives in istate; Configuration renders the flow.
- Its surface is `ConfigurationApi` (`proto/istate.proto`): config read/write
  with origin tracking, spoke status and control, reset, event and log
  streaming, health score, pairing with HQ, relayed commands and storage
  budgets.

### istate ↔ HQ

istate dials HQ over TLS and keeps one bidirectional stream, `AgentLink`
(`proto/zionhq/agent.proto`, owned by Zion-HQ; the copy here is byte-identical
and `make test` checks it). There is no plaintext mode. The certificate is
checked against the system's trust store, or a private CA given at pairing.

- **Pairing.** An operator enters HQ's address and a one-time token
  (`PairHq`). HQ answers with the device's credential, kept with the address in
  `/pst/system/istate/hq-link.yaml` (0600). `GetHqLink` reports the state:
  unpaired, connecting, online, offline or rejected (pair again). `UnpairHq`
  forgets HQ and works without it. Pairing survives a system reset, not a
  factory reset.
- **Reports.** Telemetry, events, faults, alarms, health, update progress,
  command and configuration results are numbered and written to
  `/pst/state/istate/hq-spool` before they are sent, and removed once HQ
  confirms that it stored them. Outages and restarts neither lose nor repeat a
  report. A full spool drops the oldest telemetry first, faults, alarms and
  events only when nothing else is left, and says so.
- **Commands.** Take a backup, restore one, factory reset, apply an update.
  Each runs once per `command_id`, also across restarts, is refused after its
  expiry and is always answered. Files travel over HTTPS; updates are checked
  against size and SHA-256, and `bandwidth_limit_bytes_per_s` of the ota
  daemon's configuration limits their download.
- **Config from HQ.** A push is signed (Ed25519), names its device and carries
  a revision. All its documents are valid or none is applied; keys an operator
  set (`local`) stay and are named in the report. No OTA is needed to
  reconfigure any daemon.
- **Reconnecting.** Jittered exponential backoff, so a site of hundreds of
  devices powering up together does not stampede HQ.
- **Degrade, don't block (R10).** Losing HQ leaves the device fully
  operational.

**Startup order:** istate → Faults, monitord, Hardware → Alarms, LogManager,
Telemetry → networkd → OTA, Backup → HQ session. The HQ session
is last and is never a precondition for local operation (R10); observation
daemons start early so boot-window anomalies are captured.

## Build

**Host-native is the only build you need day to day.** It needs nothing but
a C++17 toolchain, CMake, and protoc/grpc on the host — no Docker, no
cross-compiler, no emulation. It's what `.claude/validate.sh` runs, and it's
fast enough to run on every change:

```bash
make build   # cmake --preset host-debug && cmake --build --preset host-debug
make test    # ctest --preset host-debug --output-on-failure
make test-hq ZION_HQ=../Zion-HQ   # the daemons against the real HQ gateway, in containers
```

`make check-format` and `make format` run clang-format the same way (CI
enforces `.clang-format`, Microsoft-based, effectively unwrapped — see the
rationale in that file); `make tidy` runs clang-tidy. All four use the
`host-debug` preset by default — pass `PRESET=host-release` (or any other
preset in `CMakePresets.json`, e.g. `asan`, `tsan`, `coverage`) to use a
different one.

That's the whole workflow: there is no cross-compilation or container build in this repo.

## Deploy

The repo ships everything the image needs; the Yocto recipe only builds and
installs:

```bash
# in your Yocto layer's bblayers.conf:
BBLAYERS += "/path/to/instrumentation/yocto"
# in your image recipe:
IMAGE_INSTALL:append = " instrumentation"
```

Units, sysusers, tmpfiles, udev rules and the default YAML set are installed
from the repo (`system/`); the device boots into `instr-istate.service`,
which orchestrates the spokes (observation daemons first, HQ
session last, never a precondition for local operation).

## Operate

Every daemon exposes a raw-UDS control socket `/run/instrumentation/<daemon>-ctrl.sock`
(0600, root-only) driven by one command table shared with its gRPC surface —
full coverage, help and shell completion for free:

```bash
istate_ctrl status | spokes | config-get --daemon monitord | timeline | budgets | audit
alarm_ctrl list | raise id=0x1_04_1_0007 owner=app
ota_ctrl status | inspect | install | cancel | reboot | confirm | rollback | discard
backup_ctrl create | list | verify --name <archive> | preview --name <archive> | restore --name <archive>
network_ctrl status | ssh-open operator=alice ttl_s=600 | tunnel-status
monitor_ctrl status | sample-once | wear
hardware_ctrl list-devices | check-all | gpio-set device=gpio-1 value=true
fault_ctrl rules-list | test-line line="Out of memory: Killed process 4321 (myapp)"
log_ctrl tail | bundle-create | bundle-fetch --handle <handle>
telemetry_ctrl health-score | flush | register-metric name=app.metric unit=ms type=gauge app=myapp
```

All `_ctrl` changes are runtime-only and never persist to `/pst`; only
istate writes persistent configuration, every key carrying its origin
(default / app / local / hq). After an update, keys that nobody set follow the
new defaults ([docs](docs/backup-and-reset.md#new-defaults-after-an-update)).

## Colocated applications

The `_ctrl` sockets above are 0600 root-only (§3.2), so they are not the
surface an application uses. Applications get their own face on istate —
architecturally identical to the Configuration peer of §3.3 — at
`/run/instrumentation/application.sock`, mode 0660, owned
`instr-istate:instr-apps`. Add your application's user to the `instr-apps`
group and it can call `ApplicationApi` (see `proto/istate.proto`):

| RPC | Why |
|---|---|
| `RaiseAlarm` / `ClearAlarm` | R5: an alarm is declared by an application and by nothing else. `owner` is required and is recorded as the alarm's owner. A CRITICAL alarm comes back with `needs_snapshot` set (§7.6). |
| `RegisterMetric` / `ReportMetrics` | §7.8 application metric registration and reporting. |
| `GetConfig` / `SetAppConfig` | §6.2: applications override values as they see fit, with origin recorded. Writes always land with origin `app` and never overwrite an operator's `local` edit. |
| `GetSystemInfo` | serial, hardware revision, firmware and schema versions for the app's own records. |

R1/R2/R4 are unaffected: an application talks to istate and to nothing else,
istate relays to the alarms and telemetry spokes, and every `/pst` write is
still istate's alone.

For logs, append to `/var/log/instrumentation/app.log` (group `instr-apps`,
setgid). LogManager collects it alongside the journal, subject to the same
rotation, retention, level control and storage budget as every other source.

## Failure behaviour (contract, §11)

HQ unreachable → spool northbound, device fully operational, drain on
reconnect. Spool full → drop oldest telemetry first, never alarms/faults,
report the drop. Spoke hang → istate liveness check detects and restarts.
istate crash → spokes keep running, re-attach. /pst corrupt → redundant copy;
if both fail, boot unprovisioned and report. Unconfirmed update → automatic
rollback. Clock unavailable → monotonic operation, re-stamp on lock.
Firewall change kills tunnel → auto-revert within the timeout. Every one of
these is implemented and covered by the fault-injection suite.

## Tests

```bash
ctest --preset host-debug                 # unit + contract + integration + fault injection
./build-host-debug/test/integration_harness   # full topology on a build host
```

The integration harness runs the hub, all nine spokes and the simulated
platform — the complete topology on a laptop, no hardware. Coverage gate,
sanitizers and the secret-leak test are enforced in CI (Jenkinsfile).

`integration_application` covers the colocated-application path end to end:
a real gRPC client on a real socket against a live hub with the alarms and
telemetry spokes attached.

## License

Dual licensed.

- **AGPL-3.0-only:** free for personal use, education, research and prototyping. You can also ship it if you publish your source as the [AGPL](LICENSE) requires.
- **Production license:** for products that keep their source closed, contact info@soccentric.com.

Third-party code in this repository keeps its own license.
