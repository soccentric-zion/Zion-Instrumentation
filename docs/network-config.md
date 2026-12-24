# Network and host settings

The `networkd` document holds every network and host setting of the device. `istate` stores it in `/pst` and sends it to `networkd` on every boot and after every change. Nothing else writes these settings.

- Schema: [`schemas/networkd.schema.json`](../schemas/networkd.schema.json). Unknown keys are refused.
- Defaults: [`system/defaults/networkd/config.yaml`](../system/defaults/networkd/config.yaml). They describe what the image already does.

## Reading and writing

Use `GetConfig` and `SetConfig` with `daemon: "networkd"`. The `yaml` field also accepts JSON, which is the safer choice for programs: a string stays a string. In hand-written YAML, quote passphrases, ports and SSIDs.

- Keys you leave out keep their value. Send only the section you change.
- **A list is replaced as a whole.** To change one interface, send the complete `interfaces` list. An empty list clears it.
- With origin `hq` or `app`, a list that holds a `local` edit is refused as a whole and named in `rejected_paths`, unless `force` is set.
- The merged document is checked before anything is stored. On failure `ok` is false and `error` lists every problem with its path:

  ```
  configuration rejected (networkd): [/interfaces/0/ipv4/addresses/0] 10.0.0.300/24 is not an IPv4 address with prefix length; [/wifi/country] a two letter country code is needed when Wi-Fi is on;
  ```

`GetConfig` on `configuration.sock` returns secrets (`wifi.*.psk`, `wireguard[].peers[].preshared_key`) so that a list can be sent back unchanged. Do not pass them on to a browser. `application.sock` and reports to HQ show `********` instead. A document with that placeholder as a secret is refused.

## Changes that need confirmation

A change to `interfaces`, `dns`, `wifi`, `wireguard` or `firewall` can cut the connection of the person making it. `SetConfigReply` then carries `change_id` and `confirm_within_s` (`confirm_window_s`, default 60).

1. `istate` stores the change and sends it to `networkd` about one second after the reply, so the reply still gets out.
2. Call `ConfirmChange(change_id)` once the device has been reached again. Until `networkd` has applied the change the answer is `ok: false` with code `unavailable`: try again.
   `RevertChange(change_id)` undoes the change at once.
3. Without confirmation in time, or when `networkd` cannot apply the change, the previous document comes back. That also happens when `istate` or the device restarts before the confirmation, including after a power cut.

An empty `change_id` means that the change is final. Host name, time zone, time servers and SSH settings are final at once, unless another change is still waiting: then they join it, and are confirmed or reverted with it. A newer change replaces the `change_id` of a waiting one; a revert goes back to the last confirmed document.

A change from HQ or an application has nobody to confirm it. If HQ was online before the change, it is kept when HQ is online at the end of the window and reverted otherwise. If HQ was not online before, HQ is not asked and the change is kept. A confirmation by an operator is always final.

### Stored is not applied

`SetConfig` answers as soon as the document is stored. Whether it is in force is in `GetConfig`: `apply_state` is `applying`, `applied`, `failed` (with `apply_error`) or `waiting` when the daemon is not connected. Read it until it is `applied` or `failed`, and do not tell a user before that a setting is in force. After `failed` the document stays stored, the parts that worked are in force, and `networkd` tries again at the next change or boot. `hostnamed` and `timedated` start on demand; `networkd` waits up to a minute for them.

A network change that was undone is named in `undone_change_id`, with the reason in `undone_reason`.

Timeline events (`StreamEvents`): `config_change` with `"state"` `pending`, `confirmed` or `reverted`, the `change_id`, and a `reason` for a revert.

## Sections

### interfaces
| Key | Meaning |
|---|---|
| `name`, `type` | Required. `ethernet`, `wifi`, `vlan`, `bond`, `bridge` |
| `enabled` | `false` keeps the link down |
| `ipv4.method` | `dhcp`, `static`, `disabled` |
| `ipv6.method` | `auto` (router advertisements and DHCPv6), `static`, `disabled` |
| `ipv4.addresses`, `ipv4.gateway` | Only with `static`. The gateway must lie in one of the subnets; an IPv6 gateway may be link-local |
| `metric` | Preference of the default route from DHCP (IPv4) or `gateway`, lower wins |
| `routes` | Static routes through this interface |
| `mtu`, `mac_address`, `required_for_online`, `description` | Optional |
| `vlan`, `bond`, `bridge` | Required for the type of the same name, refused for others |

- A physical interface that is not listed keeps the default of the image: DHCP. To switch one off, list it with `enabled: false`.
- A `vlan`, `bond` or `bridge` exists while it is listed. To remove the VLAN of the image (`eth-vlan10`), drop its entry and keep the one of its parent `end0`.
- A member of a bond or bridge has no addresses of its own. It need not be listed; if it is, both methods must be `disabled`.
- While the access point is on, the entry of its interface is not used; `wifi.access_point.address` sets the address.

### dns
Used on every listed interface that has an IP configuration, next to the servers from DHCP. `override_dhcp: true` ignores the latter.

### wifi
`country` is required when `client` or `access_point` is enabled. The two need different interfaces. The IP settings of the client come from its entry in `interfaces`, or DHCP without one. `access_point.share_uplink` turns on NAT for its clients.

### wireguard
The device makes the private key itself and keeps it in `/pst/state/networkd`. The public key is in the `status` output. The interface name must not appear in `interfaces`. A route is added for every entry of `allowed_ips`; `0.0.0.0/0` and `::/0` are refused because they would take over the default route.

### firewall
Order of the input filter, first match wins:

1. Always allowed: loopback, replies, ICMP, DHCP, web on 8443 and 80, WireGuard ports that are set, DHCP on the access point.
2. `rules`
3. SSH, while it is enabled. A `deny` rule for port 22 can therefore narrow it.
4. Everything else is dropped.

Forwarded traffic is dropped unless it belongs to `masquerade`, `port_forwards` or `share_uplink`. `enabled: false` removes the filter and leaves NAT. Only the nftables table `inet zion` is touched.

### Host settings
| Key | Meaning |
|---|---|
| `hostname` | Static host name; empty keeps the current one |
| `timezone` | IANA name; empty keeps the current one |
| `ntp.servers` | chrony servers preferred over those of the image |
| `ssh.enabled` | Default off |
| `ssh.authorized_keys` | List of `{user, keys}`; `root` is refused |

## State

`RelayCommand` to `networkd` with `op: "status"` returns the live interfaces, the result of the last apply, WireGuard public keys and open SSH windows. It never holds a secret.

## Generated files

All in `/run`, so they are gone after a reboot and written again from the document:

- `/run/systemd/network/00-zion-<name>.network` and `.netdev`
- `/run/zion-net/nftables.nft`, `chrony/zion.sources`, `authorized_keys/<user>`, `wpa_supplicant-<if>.conf`, `hostapd-<if>.conf`

A file of the image that already says the same is left in charge and no file is written. A file that does not change is not written again, and only services whose files changed are reloaded.

`make test-network` applies documents to a real `systemd-networkd`, `nftables`, `chronyd` and `sshd` in a container and checks the kernel state, a DHCP server on the other end, the rollback and a power cut.
