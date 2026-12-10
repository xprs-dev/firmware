# The owner's station API

What an owner asks a station, and what it answers, beyond what XPRS.md
already defines. Every kind of station answers the same commands the same
way: a board (this firmware), a phone or desktop, and a Linux server (the
core's `XprsStationApi`). The Devices wapp is the client.

Nothing here is in XPRS.md and nothing here is added to it. XPRS.md 11 makes
`cmd:` an operator's word ("what the words mean is agreed between the two
stations and is not this document's business") and reserves every key and
word beginning with `z` for private use (XPRS.md 8, 34). So the commands are
`z` words, and the one key that carries their data is a `z` key. What a
station's settings are (name, WiFi, time zone, hotspot, LoRa, key) is
already XPRS.md 11.10's `cmd:set`; this API does not repeat it.

The older diagnostics asks, `cmd:zdiag`, `cmd:zcore` and `cmd:zlog`, are
part of this API too and keep their own answers (see `device.md` 6).

## 1. Shape

```
t:command f:X1WATT d:X3PTZM ts:2026-11-29_21:04:00 cmd:znet sig:<60 characters>
t:result  f:X3PTZM d:X1WATT ts:2026-11-29_21:04:01 r:3fa2c1 code:206 zd:ip=cable/eth0/192.168.1.148/24,ip=wifi/wlan0/192.168.1.148/24 sig:<60 characters>
t:result  f:X3PTZM d:X1WATT ts:2026-11-29_21:04:01 r:3fa2c1 code:200 zd:port=web/8510,port=rns/4242,pub=178.202.105.29/8510,name=x3ptzm.xprs.dev sig:<60 characters>
```

- **`zd:`** carries the data, on a command (its arguments) and on a result
  (its answer): items separated by `,`, each `name=value`, a value's parts
  separated by `/`. A name may repeat (one `ip=` per address). A value is
  percent-encoded where it would break this: `%`, `,`, `/`, `=`, a space,
  and any byte outside printable ASCII (`wifi=Casa%20do%20Mar`). A reader
  skips an item whose name it does not know, so a station may say more
  than a client understands.
- **Pages.** An answer that does not fit one packet goes out as several,
  each holding whole items: `code:206` on every one but the last, `code:200`
  on the last, all naming the command by `r:`. A client keeps the items of
  every page until the `200`. An action that takes time answers `code:202`
  first (taken), then its result.
- **Codes.** `200` done, `202` taken, `206` a page, `400` an argument that
  cannot be (the reason in `m:`), `403` not an owner, `429` too many asks,
  `500` it failed (the reason in `m:`), `501` this station cannot do that
  (a phone cannot restart itself). A station that does not know the
  command at all (firmware older than the API) may say nothing; the
  client then says the station needs an update.
- **Who may ask.** An owner (XPRS.md 11.9), signed, direct (no `via:`),
  inside a 300-second window around the station's own clock: the gate
  `cmd:zdiag` already uses (`xauth_check` on a board, `XprsDeviceAdmin` in
  the core). A command that sat in a mailbox overnight is refused rather
  than acted on, because a restart or a clear that arrives tomorrow is
  worse than none. A repeat of a command already answered gets the same
  answer again and is acted on once.
- **Secrets never come back.** No WiFi password, no key, ever.
- **Cost.** Over LoRa a page is ~400 ms of a 1 % band, so the client asks
  only while the page that shows the answer is open, and shows the last
  answer with its age meanwhile. Pages are paced like `cmd:zlog`'s.

## 2. `cmd:zcaps`: what this station answers

```
zd:cmd=znet,cmd=zstore,cmd=zrestart,store=limit,store=clear,api=1
```

| item | meaning |
|---|---|
| `cmd=<word>` | a command of this API it answers |
| `store=limit` / `store=clear` | `cmd:zstore` may set the limit / clear other people's messages here |
| `store=repair` | `cmd:zstore` may repair the station's own flash here (a board) |
| `api=<n>` | the version of this document it follows (1) |

A client asks once per station and shows only the buttons that will work.

## 3. `cmd:znet`: where it is on the network

Every address it has, every way in, and what it can be reached by from
outside. A machine may have several of each.

| item | meaning |
|---|---|
| `ip=<kind>/<iface>/<address>/<prefix>` | one address. `kind`: `cable` (ethernet), `wifi` (joined to a network), `hotspot` (its own access point), `usb` (tethering), `vpn` (Tailscale, WireGuard, a tunnel), `cell` (mobile data), `other`. IPv6 addresses are written as usual (`fe80::1`); a link-local one (`fe80::/10`, `169.254/16`) only works on the same network, and a client says so |
| `wifi=<ssid>` | the network it joined |
| `ap=<ssid>` | its own hotspot's name, when on |
| `port=<service>/<port>` | what answers where: `web` (its page and API), `rns` (Reticulum TCP), `ssh`, `ftp`, `telnet` |
| `pub=<address>/<port>` | its public address and the port mapped to it (UPnP), when it has one |
| `name=<host>` | a name it is reachable by (`x3ptzm.xprs.dev`, a nip.io name) |
| `nat=cgnat` | it is behind a carrier's NAT: nothing outside can open a connection to it |
| `none=1` | it is on no IP network at all |

Virtual bridges nobody connects to (docker, veth, libvirt) and the loopback
are left out. A board names its interfaces as ESP-IDF does (`st1` joined to
a network, `ap3` its hotspot); the kind says what each is.

## 4. `cmd:zstore`: its disk, and what it keeps

Asked with no `zd:`, it answers how the space is used:

| item | meaning |
|---|---|
| `vol=<name>/<total>/<free>` | one place it stores, in bytes: `data` (a server's or desktop's data directory), `phone` (a phone's own storage, shared with its other apps), `flash` (a board's internal filesystem), `sd` (a board's card) |
| `limit=<bytes>` | the most it keeps of other people's messages (the strangers' quota of XPRS.md 12, 30.3) |
| `files=<bytes>` | the most it keeps of files for others, when it hosts any |
| `mine=<rows>/<bytes>` | its owners' own messages |
| `followed=<rows>/<bytes>` | the people and groups its owners follow |
| `others=<rows>/<bytes>` | other people's messages it keeps for the network |
| `mail=<rows>/<bytes>` | messages it holds for people who are away |
| `fit=<n>` | about how many more messages fit (free space within the limit, at 400 bytes a message) |

Asked with `zd:limit=<MB>` (decimals allowed: a board's whole store can be
under 1 MB), it sets the limit and answers the same items.
A limit above what the disk can give is refused with `code:400
m:at most <n> MB`. A limit below what other people's messages already use
removes the oldest of them until they fit.

Asked with `zd:clear=others`, it deletes the other people's messages it
keeps for the network, answers `202` at once and the items above when done.
**Never deleted**, by a clear or by a lower limit: its owners' own messages,
what they follow, identities, and mail held for somebody away: a message
left with a station must get through.

Asked with `zd:repair=1` (a board that says `store=repair`), it answers
`202 m:restarting to repair its storage`, restarts four seconds later and
formats its flash, keeping the mail it holds for people who are away; the
rest of its archive and its log go. It is what the board does by itself at
start when its volume is full of space no file owns (a restart between
the erase and the write of a sector); the owner asks for it when a page
shows the volume nearly full while its items account for little of it.
Without the word in `zcaps` it is refused with `code:400`.

A station that needs time to count (a board reads its flash) answers `202`
first and the items when it has them.

**On a board** the store is one archive with one budget, not a strangers'
quota beside the owners' shelf: `limit=` is that budget, what fills it is
let go first, and its owners' own records are carried forward. It follows
nobody, so there is no `followed=`, and it hosts no files (`files=`).
Its limits are fractions of a MB (a C3 can give at most 0.6). A limit
below what its held mail and its owners' records need is refused with
`code:400 m:at least <n> MB`. It answers a plain `cmd:zstore` from a
running count, in one frame; only after a firmware change, while it
recounts its flash, does it answer `202` first. A clear on flash takes
minutes; meanwhile other asks get `429`. A board never sends `followed=`,
`files=`, `pub=`, `name=`, `nat=` or `port=rns`.

## 5. `cmd:zrestart`

Answers `202`, then restarts. A board reboots, a server exits for its
service manager to start it again. A phone or desktop answers `501`: it
cannot restart itself.

## 5a. `cmd:zbearers`: which radios it keeps on

Its usage profile. A plain ask answers one item per bearer it has:

```
zd:ble=on,espnow=off,wifi=on,ap=on,lora=meshtastic,rns=up
```

`ble`, `espnow`, `wifi`, `ap` are `on`/`off` and switch with
`zd:ble=off,espnow=on...`: ESP-NOW, WiFi and the hotspot at once, Bluetooth
from the next start (answered `on/restart` or `off/restart` until then).
`lora` names the mode (`cmd:set lora:` changes it, 14.8) and `rns` says
`up`/`down`; neither switches here. Switching off the bearer the ask came on
(Bluetooth, ESP-NOW, or WiFi/hotspot for a LAN or Reticulum ask) is refused
with `409` unless the ask adds `force=1`: the owner would lose the station.
A phone or server does not answer it (`zcaps` leaves it out).

**In `cmd:set`** (XPRS.md 11.4), beside the policy keys, an owner sets:

- `pos:<lat,lon> acc:<m>` the station's place, kept as the point and
  announced as the square of that range (15.1, 15.2), or `pos:-` to stop
  announcing it. The policy (`s:policy`, the result) then says `pos:`/`acc:`
  as everybody hears it. The Devices page sends this phone's own shared
  position, never finer than the phone shares.
- `source: backup: uplink: plan:` what keeps it going (13.0.4), setup keys
  in the clear, `-` takes one back; aired on the station's observation.

## 6. Other ways in

The same commands, with the same `zd:` answers, are meant to be reachable
over the USB cable (the console) and the station's own local HTTP API, so
the Devices page is the same whether a board is plugged in, on the LAN or
far away. Over the air comes first; the other two follow.
