# Backup, restore and factory reset

## What a backup holds

`config.yaml` and `origins.yaml` of every daemon, plus a manifest (serial,
hardware revision, configuration schema version, suite version, SHA-256 of each
file). Nothing else is ever added:

| Not in a backup | Why |
|---|---|
| HQ pairing (`/pst/system/istate/hq-link.yaml`) | a credential; pair again instead |
| Private keys (WireGuard, SSH host keys) | they identify this device and stay on it |
| Web accounts (`/pst/webconfig`) | owned by Zion-Configuration |
| `/pst/factory` (`device-id`, written by istate from the SOM EEPROM), `/pst/machine-id` | identity; survives every reset |

Settings can contain secrets such as a Wi-Fi passphrase, so an archive is always
encrypted (ChaCha20 with HMAC-SHA256); without a key no archive is written. The key is
`/pst/factory/backup.key`, made on first use. It never leaves the device, so an
archive can be restored **only on the device that made it**. A copy at HQ
protects against a lost configuration, not against a lost device.

## Who does what

`backup` cannot read `/pst/system`. istate hands it the configuration and the
key over the hub socket (`Snapshot`) and puts a checked archive back
(`CommitRestore`). Archives are `/pst/backup/backup-<time>.abk`, mode 0600.
`retain_archives` and istate's space budget bound them; the newest always stays.

## Restore

1. `backup` checks the authentication tag, the manifest, every checksum, the
   hardware revision and the schema version (older is fine, newer is refused).
2. istate brings an archive of another release up to the defaults of this one (see
   [below](#new-defaults-after-an-update)), then checks every file name and every
   document against its JSON schema.
3. istate writes the whole change to `/pst/system/.restore`, applies it and
   deletes the journal. A power cut before the journal is in place changes
   nothing; after it, the next start completes the restore. A write that fails
   while running puts the old configuration back.

Network settings that can cut the connection are on trial, exactly like a change
from HQ (see [network-config.md](network-config.md)): if networkd cannot apply
them, or HQ was reachable before and is not afterwards, only the network settings
go back. While a network change waits for its confirmation, a restore is refused.

A daemon that is not in the archive keeps its configuration.

## New defaults after an update

`/pst/system/.defaults` holds a hash of the shipped defaults that were merged
last. When a start finds other ones, after an update or back in the other slot,
istate merges them before any daemon gets its settings. No version number has to
be raised for it.

| Setting in `/pst` | What happens |
|---|---|
| origin `default` | takes the new value; dropped when the release does not have it |
| a list of which every entry has origin `default` | replaced as a whole |
| origin `app`, `local` or `hq`, and a list with one such entry | stays |
| origin not recorded or unreadable | stays |
| missing | added |

Nobody but a release sets origin `default`: a `SetConfig` that names it, or no
origin at all, counts as `local`.

All documents change together through the journal that a restore uses, and the
hash is written last, so a power cut only repeats the merge. A document that would
not satisfy its schema afterwards stays as it was; istate logs an error and tries
again at the next start. The merge is recorded in the audit log
(`config_migration`) with the names of the settings. It does not change the
revision of HQ's configuration.

## System reset

Puts every setting back to the image defaults and clears what the daemons have
stored. The device restarts for it.

| Cleared | Kept |
|---|---|
| `/pst/system` (settings) | the pairing with HQ (`hq-link.yaml`) and the record of its commands |
| `/pst/state/*` (logs, history, alarms, spools, audit log) | WireGuard private keys (`/pst/state/networkd/wireguard-*.key`) |
| | `/pst/webconfig` (web accounts), `/pst/backup` |
| | everything a factory reset keeps |

It is ordered and carried out like a factory reset, with `/pst/system/.system-reset`
as the order. The unit renames that to `.system-reset-done` when, and only when,
everything is cleared; istate then writes the reset to the new audit log and the
event stream. If anything could not be cleared the order stays, istate logs a
critical line and an event with `"ok":false`, and the next start tries again.
HQ sends its configuration again afterwards.

## Factory reset

| Cleared | Kept |
|---|---|
| `/pst/system` (settings, HQ pairing) | `/pst/factory` (identity, backup key) |
| `/pst/webconfig` (web accounts, setup code) | `/pst/machine-id`, `/pst/ssh` |
| `/pst/state/*` (logs, spools, audit log) | the running OS, `/home` |
| `/pst/backup` | |

`/pst/webconfig` belongs to Zion-Configuration and most state directories to
other daemons, so istate does not delete them. It stores the order as
`/pst/system/.factory-reset` and restarts the device three seconds later.
`instr-factory-reset.service` (root, only when the order exists) then runs
`/usr/libexec/instr-factory-reset` before any daemon and before
`zion-setup-code.service`, which makes a new setup code. The order is deleted
last: after a power cut the reset simply runs again. istate raises a critical log
line if the order is still there when it starts. A reset is refused during an
update. If the restart is refused, the reset happens at the next one.
