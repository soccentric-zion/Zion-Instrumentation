# Changelog

Notable changes to this repository, newest first.

## Unreleased

- Add the proprietary license notice, contributing guide, security policy and this changelog.

## 2026-12-27

- Standardise README and add getting started guide and system diagram

## 2026-12-25

- Initialize MemoryPackage vector and simplify file permission check

## 2026-12-24

- istate: after an update a device kept the old defaults; settings nobody made now follow the release, whenever its defaults differ from those merged last, and what somebody set stays
- logmanager: the shipped journal source asked for a unit that does not exist and collected nothing; it now collects warnings and errors of the whole system
- logmanager: a journalctl was started for every journal source every two seconds; one per source now keeps following
- monitord: smartctl was started through a shell for every partition, eMMC and zram device in each sampling round; only disks that can answer are asked, once an hour, without a shell
- alarms: a power cut while saving no longer loses the alarm table or catalog, any text can be read back, an unchanged table is not written again
- transport: each end of a daemon's channel woke up ten times a second with nothing to do; sleep until there is something
- istate, ota: calls that only look waited for file operations of others, tens of seconds on a busy card; settings, HQ link, spool and update state are answered from memory, files are written outside those locks, answers of a daemon do not queue behind its events, status not behind other commands
- alarms: saving the alarm table held up everybody who asks for alarms while the disk is slow; write it outside the lock
- docgen: calls that stream both ways are bidirectional, titles are read as JSON
- logmanager: a crash report takes only a plain daemon name, it becomes a file name
- Data races: lock the faults, alarms, monitord, hardware, logmanager, telemetry and networkd cores, whose ctrl, istate channel and timer threads run at once; install listeners before the channel starts; stop timers without a missed wakeup
- logmanager: support bundles and crash captures could not be written on a device (directories nobody made, outside the unit's writable paths); keep them under /pst/state/logs
- ota: an answer of the agent is never 'unreachable'; codes 1016 to 1019 have their own error kinds
- tests: give an install by the real OTA agent up to a minute; name the reason when a restore is refused
- tsan: suppress OpenSSL below gRPC's TLS, and say that handler races are hidden
- Settings: refuse daemon names that are not daemons (an application could write outside /pst/system), and do not replace a damaged document by a partial change
- G18 G19: retire HqPeer, enrollment, key rotation, the WireGuard peer file and the old spool
- Test: make test-hq keeps going until enough events and kills have happened
- G07: GetConfig tells whether stored settings are applied; networkd waits for a slow hostnamed and a slow apply is not a hang
- Test: the download speed limit test allows for libcurl's first burst
- G15 G22: backup, restore and update accept the command ids HQ really sends
- istate: alarms found while the Alarms daemon is away reach it when it registers, and end after a clean start
- system reset clears every daemon's state: done by the root unit during a restart, reported only once done; HQ pairing and tunnel keys stay
- ota: a broken source no longer drops upload data that is still on its way
- G16 G17: make test-hq runs the daemons against the real Zion-HQ gateway: pairing, outages, config, backup, update
- G22: an HQ command resumed after a restart waits for the daemon it needs
- Repeated power cuts while saving a /pst file no longer lose both copies
- networkd: escape interface names in Wi-Fi unit names (G07)
- networkd: no temporary key in the settings list lookup (dangling-reference warnings)
- istate: lock the state that handler threads share: relay, provisioning, time policy, spoke table, config resets and deliveries, logger levels
- Test: the ten daemon binaries start, idle and recover on the tmpfiles layout; make test-device
- G38: Zion name in the files added since
- docs: regenerate interface reference
- G18 D7: identity from the SOM EEPROM or a kept generated id, no enrollment; a first boot is not an unclean shutdown
- G15: apply configuration pushed by HQ: Ed25519 verified, all documents or none, local settings kept, network changes on trial, result reported
- instr-telemetry: MemoryMax from measurement
- G38: Zion names in catalog, schemas, defaults, docs and headers; no made-up HQ address
- G14: Power restarts or switches off the device; the log stream honours its filter, carries the severity and has one writer
- G15 G16 G17 G22: istate talks to HQ over AgentLink: pairing calls, real reports, commands, update and factory reset
- Telemetry holds at most 8 MiB of unsent batches
- Polkit: istate may power the device off (Power call); load generator for the device test
- G07: make test-network
- G08: RevertChange undoes a waiting network change at once
- G07 G13: test networkd against real systemd-networkd, nftables, chrony and sshd, and fix what it found (protocol names, chrony reload, Wi-Fi quotes, half-applied settings)
- G08: lock the timeline, audit log, spool and budgets that istate threads share; istate could crash when a change was confirmed
- Contract: ConfigurationApi.Power, and what TailSpec means
- Polkit: istate may restart the device (factory reset, updates)

## 2026-12-23

- Bound the hub and spoke queues; telemetry keeps, sends and locks its batches

## 2026-12-24

- System reset keeps the HQ pairing; unused ota and backup settings are gone, stored ones still load
- 4.1: factory reset keeps the identity and clears settings, pairing, accounts and backups through a root unit at the next boot

## 2026-12-23

- G36: backups hold the configuration only, always encrypted and within the space budget; a restore checks everything and applies all or nothing
- G36: take over Zion-OTA-Agent's current contract (pst partition); test its automatic confirm and rollback
- G15 G22: AgentLink client with verified TLS, pairing, heartbeat and at-least-once delivery
- G07: networkd applies settings through generated files in /run and systemd-networkd, nftables, wpa_supplicant, hostapd, chrony and sshd, on by default on a device
- G08 G13: network changes wait for ConfirmChange and are undone on timeout, refusal, lost HQ or power cut; SetConfig delivers
- G07 G08: units that recover, working unit control, and one watchdog owner
- Device test: boot the shipped units under a real systemd
- Polkit rules for istate and networkd, evaluated in tests
- 5.1: an update ordered by HQ runs from download to confirmed or rolled back, across the reboot
- G12: SSH takes keys only, so the settings have no password option
- G17: turn telemetry, faults, alarms, events and health into AgentLink frames
- G36 G14: ota is a client of Zion-OTA-Agent; update status, upload and actions reach it through istate
- G07 G12: check the settings document and render it to systemd-networkd, nftables, Wi-Fi, chrony and sshd files
- G17: durable HQ spool with sequence numbers, acks and power-loss recovery
- docs: regenerate interface reference
- G02 G32 G33: private files, per-daemon state directories and authenticated hub sockets
- G22: istate runs HQ commands once per command_id, with HTTPS transfers for them
- G12: schema errors say what was expected; oversized strings cannot overflow the validator
- G12: config lists are replaced as a whole and strings keep their type in /pst
- G12: settings document schema and its reference for Configuration
- istate: a power cut while saving a /pst file no longer loses both copies
- G16: carry HQ's agent.proto with a drift test; record the current istate.proto golden
- build: tag the build image by Dockerfile content and add libcurl (task 2.1)
- proto: HQ pairing, confirmable changes and OS update calls for Configuration
- istate: fix socket paths under the default root and the HQ reconnect loop
- Write the company name as SOCCENTRIC
- Switch license from MIT to AGPL-3.0, with a production license option

## 2026-12-21

- docs: add generated interface reference

## 2026-12-05

- yocto: move the instrumentation recipe to meta-zion

## 2026-12-04

- build: no-sudo setup; .basecamp.yml runs make only
- ci: install docker-buildx for BuildKit builds [skip ci]
- ci: set up Basecamp pipeline for a clean runner [skip ci]

## 2026-12-03

- Add Basecamp pipeline [skip ci]

## 2026-12-02

- fix(yocto): pin the instrumentation recipe to master

## 2026-12-01

- Initial public release of Zion-Instrumentation
