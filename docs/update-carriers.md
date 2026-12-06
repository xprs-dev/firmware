# Firmware updates that reach a station nobody can visit

A station on a tower is updated over the air or not at all. Today that works
for an ESP32 station with a network (it fetches its own image, `xprs_fwfetch`,
spec 11.8) and, from a desktop script only, for the nRF52 stations
(`tools/push_firmware_p1.py`). This page is the plan and the protocol that
make it work for every XPRS station, from the owner's phone:

- **over XPRS LoRa, through another of the owner's stations** (a *carrier*),
  for a station out of Bluetooth range;
- **over Bluetooth, from the phone**, for a station within reach;
- **over a USB cable, from the app**, for an nRF52 board on the desk
  (SenseCAP P1-Pro, SenseCAP T1000-E), which the app's flasher cannot do
  today (it speaks only the ESP32 ROM protocol).

Decisions taken with the owner (2026-12-05): transfers ride **XPRS's own LoRa
channel**, not Meshtastic's LongFast (we update our own stations, we do not
need anybody else's network for it); a **remote LoRa update through a carrier
is required**; Bluetooth from the phone and the nRF52 cable are both wanted;
the rooftop P1-Pro (X3S7S8) comes down to the desk for the first tests.

Spec: XPRS.md 11.8 ("Who brings the bytes", "A station that delivers for its
owner"). Everything below that is not in the spec is an owner z-command or a
binary lane outside XPRS text, by the rule that admin commands stay out of
XPRS.md.

---

## 1. The plan

1. **Publish signed nRF52 images.** `sensecap-p1-pro` and `sensecap-t1000e`
   join `.github/workflows/build.yml` and `tools/build-published.sh`. Each
   release folder carries, per board: `firmware.bin` (the image),
   `firmware.fwz` (the same image as a zlib stream: what the radio path
   sends and the approval covers, section 2.1), `firmware.zip` (the Adafruit
   serial-DFU package for the cable), `firmware.uf2` (drag-and-drop
   fallback), and the publisher's approval signature over
   `xprsfwz1 <board> <ver> <size> <sha256>` of the stream (11.8). Beta and stable as for
   the ESP32 boards. `docs/boards.json` gets `flash_port: nrf52-dfu` and the
   board's USB IDs.
2. **A carrier station.** The owner's phone signs one `cmd:update` for the
   target and one `cmd:zcarry` for a station of theirs that reaches it. The
   carrier gets the image (from the publisher's folder, or handed over by the
   phone), verifies it, delivers the target's `cmd:update` on the owner's
   behalf, sends the image within its airtime budget, answers the target's
   requests for what is missing, and reports progress to the owner. ESP32
   stations are carriers (the T-Deck X3SEP2 first); the receiving side is
   the nRF52 `update.cpp` today and an ESP32 receiver next (section 2.6).
3. **Spend less air.** A binary lane on LoRa (XBLOB-L, section 2.4) instead
   of base85 text; a **delta against the image the target runs**, compressed
   (section 2.5). A full image becomes the first-update worst case.
4. **Transfers on XPRS LoRa, with a lease.** Carrier and target move to the
   XPRS LoRa mode for the transfer and the target goes back to its
   configured mode by itself when the lease runs out (section 2.3). A target
   too old to know the lease is updated on the channel it is on, or first
   by cable when it can come to a desk.
5. **The phone as sender over Bluetooth** (section 2.7): the same signed
   command, the image over XBLOB on the 1:1 GATT link, delta included.
6. **The nRF52 cable in the app** (section 2.8): the Adafruit bootloader's
   serial DFU, on Linux, Windows and Android; the `.uf2` drag-and-drop as
   the desktop fallback.
7. **The Devices page.** For a station behind on firmware, *Update* offers
   what can reach it: "it fetches it itself" (ESP32 with a network), "from
   this phone (Bluetooth)", "through <carrier> (LoRa)", "by cable"; with
   blocks received, airtime spent and left in the hour, an expected end, and
   resume. The target's own `t:result` (202, then 200 from the new firmware
   or 500 "rolled back" from the old one, 11.8) closes it.
8. **Bench first, then the roof** (section 3).

---

## 2. The protocol

### 2.1 The receiver as it is today (`common/xprs_nrf52/update.cpp`)

Documented exactly; every carrier and the phone must speak this to a target
that has not been updated yet.

**Flash map** (nRF52840, Adafruit bootloader, firmware 0.7.3 on):
`APP 0x27000` (what runs, at most `0x4C000`, 304 KB), `STAGE 0x73000` (what
arrives, **compressed**, `0x3D000`, 244 KB), `BACKUP 0xB0000` (what ran before
the last install, **compressed**, 244 KB); LittleFS at `0xED000`; bootloader
`0xF4000`, its settings page `0xFF000`.

**What arrives is a zlib stream** (RFC 1950, deflate, window at most 4 KB:
CMF `0x48`), the publisher's `firmware.fwz`: `zlib.compressobj(9,
zlib.DEFLATED, 12)` of `firmware.bin`, about 0.70 of the image. `size:` and
`sha:` are the stream's, and so is the approval, over **`xprsfwz1`**
`<board> <ver> <size> <sha256>` — its own word, so that a station from
before the compressed slots (which would copy the stream in as code)
answers 403 instead. The decoder, the station's own deflate and their host
test are `common/xprs_nrf52/fwz.{h,c}`, `fwz_inflate.inc`,
`test_fwz_host.sh`. Firmware up to 0.7.2 has the old map (three raw 256 KB
slots, `xprsfw1`); it takes no compressed image and is updated by cable.

**Open the session** — signed, through `xauth_check` (owner allow-list,
300 s window, repeat detection). From 0.7.5 a command that arrived relayed,
with `via:`, is checked and acted on exactly like a direct one (XPRS.md
11.4), and every answer to it carries the reverse path as `relay:`
(`xauth_back()`), so an owner can reach a station through other stations by
naming them in the command's `relay:` (11.8). Earlier firmware drops a
command with `via:` silently:

```
t:command f:<owner> d:<target> ts:<now> cmd:update ver:<v> size:<bytes> sha:<64 hex> sig:<60>
```

Answers (`t:result f:<target> d:<owner> r:<id> code:…`, signed):

| code | m: | meaning |
|---|---|---|
| 202 | `send <n> zfw chunks of 128, then zfwsig` | session open (or re-opened for the same `ver:`) |
| 200 | `already running <v>` | nothing to do |
| 400 | `need ver: size: sha:` | |
| 403 | `no firmware key pinned` | `fwkey` set by cable to something that is not a key (unset, the project's publisher key from `common/xprs_ota/fw_publisher.h` applies, from 0.7.4) |
| 413 | `<n> bytes does not fit a 249856 slot` | the stream is larger than STAGE |
| 409 | `<v> predates the compressed slots; by cable only` | an image before 0.7.3 could not come back from a compressed BACKUP |
| 507 | `this image overlaps the staging slot; update by cable` | the running image is over 304 KB |
| 403 / 408 / 429 / repeat | from `xauth_check` | not allowed / stale / busy / same command again |

**The chunks** — unsigned, acted on only inside an open session:

```
t:command f:<owner> d:<target> cmd:zfw n:<index> m:<base85 of 128 bytes>
```

128 bytes per chunk (the last padded with `0xFF` to a word), base85 with the
alphabet `0-9a-z A-Z .-+=^!/*?&<>()[]%$#@,;_`, big-endian 4-byte groups,
160 characters. Index `n` from 0; a chunk already held is ignored. Each
staging page is erased the first time a chunk needs it.

```
t:command f:<owner> d:<target> cmd:zfwsig m:<the 60-character approval>
```

```
t:command f:<owner> d:<target> cmd:zfwq
```

`zfwq` is answered at most once every 3 s: `206 m:3,7,20-41` (missing
indexes, as many as fit), `200 m:complete, send zfwsig`, or `202 m:complete,
installing`. When every chunk and the approval are in, the receiver hashes
STAGE, checks the `xprsfwz1` approval with the pinned `fwkey`, inflates the
whole stream without keeping it (it must end in a matching Adler-32, fit
304 KB and open with a bootable vector table), answers `202 m:installing --
back in a minute, on probation` (or `500 m:image does not hash to sha: --
resend with zfwq`, which resets the session's blocks, `403 m:approval does
not verify for this image (xprsfwz1: the compressed one)`, `415 m:not a
compressed image this station can boot`, `507 m:no memory to keep the
running image`). Then, with the SoftDevice off: it compresses the running
image into BACKUP (its own deflate, fixed codes, ~0.78) and inflates that
back to check it — if either fails it resets into the same image, nothing
erased; writes the probation note; and from RAM inflates STAGE over APP a
page at a time (should that fail half way, BACKUP instead), rewrites the
bootloader settings page (bank 0 valid, CRC 0 = not checked, the new size;
erased, the P1-Pro's Adafruit bootloader stays in DFU) and resets.

**Probation.** The new image is kept once it has run 120 s with a working
radio (`GPREGRET2 = 0x50`); three boots without that and BACKUP is
inflated back, after the same whole-stream check (`/xprs/rolledback`
records it for `cmd:zdiag`; a BACKUP that does not check leaves the image
as it is). The console `U` runs the whole install with the running image
as the payload, compressed by the station itself: a non-destructive test
of the path. `S` prints the bootloader settings, `R` restarts (a boot that
has not proved itself: three of them test the rollback). **Idle:** a session with no
traffic for 30 min is dropped. **Fast lane:** over a 1:1 GATT link the same
session is filled by XBLOB (`docs/ble5-gatt.md`), gated on the session's sha.

### 2.2 The carrier

**What the owner sends to the carrier** (an owner z-command; signed; 11.4 in
full: allow-list, 300 s window; direct, over Reticulum, or relayed through
stations the owner names in `relay:`, section 4):

```
t:command f:<owner> d:<carrier> ts:<now> cmd:zcarry to:<target> r:<id of the target's cmd:update> bearer:lora|ble src:folder|held apv:<60> sig:<60>
```

`apv:` is the publisher's approval of the image, the 60-character signature
over `xprsfw1 <board> <ver> <size> <sha256>` that the target checks before it
installs (2.1). The release publishes it beside each image
(`docs/firmware.json`, `members[].approval`, made by
`tools/scripts/publish_folder.py`); the phone copies it into the z-command.
The folder's own `t:file` descriptions are signed by the same key but sign a
different line, and the nRF52 receiver checks this one. The carrier verifies
`apv:` with its pinned `fwkey` against the board and version the folder's
description names, before it airs a byte. (`stop:1` with `to:` ends a
transfer; the carrier answers 200 `stopped`.)

followed, on the same lane, by the target's own signed `cmd:update`
(section 2.1), **verbatim**. `r:` names it by its section-5 identifier, so the
carrier takes exactly that packet and no other. `src:folder`: the carrier
fetches `<board>/<ver>` from the publisher folder it already follows for its
own updates (`xprs_fwfetch`, the same approval key). `src:held`: the phone
hands the image over first, by XBLOB on the link (section 2.7, the carrier
as receiver, `START(sha)` naming the image the `cmd:update` names).

**The carrier checks** before it puts a byte on the air: `cmd:zcarry` passes
its own `xauth_check`; the held `cmd:update` verifies as signed by the same
owner, is addressed to `to:`, is inside its 300 s window, and its derived id
is `r:`; the image hashes to its `sha:` and is `size:` bytes; the approval
verifies with the carrier's own pinned `fwkey` for the **target's** board
and `ver:`. A carrier never sends an image it could not install itself by
the same rule (11.8, "a station accepts an image, never a source").

**Which lane.** A target that speaks XBLOB-L says so: right after its 202 to
the `cmd:update` it sends XBLOB `START` with the session tag on XPRS LoRa.
A carrier that hears it serves XBLOB-L (manifest version 2); one that hears
nothing within **30 s** sends `cmd:zfw` text. No new word in the 202 is
needed, and an old target is never offered a lane it cannot read.

**It delivers the command now or never.** The carrier airs the target's
`cmd:update` unchanged, without `via:`, as its own transmission, within the
command's window, and does not park it (11.4: a command that changes
something is never carried in 9.4's sense). The target verifies the owner's
signature, the window and its own allow-list exactly as for a command from
the owner's hand. This is delivery on the owner's signed instruction, not a
relay of something heard, which is why it carries no `via:`. It opens no new
door: the owner signed both packets, and anybody who recorded a command can
already re-air it inside its five minutes.

**Then the bytes.** On a target that answered 202:

- a target that knows XBLOB-L (section 2.4) is sent XBLOB-L, delta when the
  manifest allows (section 2.5);
- otherwise `cmd:zfw` text chunks (section 2.1), carrying `f:<owner>`
  exactly as `push_firmware_p1.py` does, then `cmd:zfwsig`, then `cmd:zfwq`
  rounds until 200/202. The chunk packets are unsigned and gated by the
  owner-opened session, as today.

**Pacing.** Every frame goes through the bearer's airtime ledger
(`xb_duty_t`, `common/xprs_bearer_lora`): the carrier spends at most **half**
the hour's budget on a transfer, so its own beacons, mail and answers keep
the other half. Never faster than the ledger; never a frame the ledger
refuses. ERC 70-03: **869.40–869.65 MHz (g3) 10 %**, which is where XPRS LoRa
sits (869.5 MHz, SF7, 125 kHz, CR 4/5); **868.0–868.6 MHz (g1) 1 %**. Other
regions: the station's configured region's rules, unchanged.

At SF7/125 kHz a 248-byte XBLOB-L frame is ~0.39 s on air: a 150 KB full
image is ~640 blocks, ~250 s of airtime, ~45 min of clock at 10 % and ~85 min
at half of it. The same image as `zfw` text is ~1,200 packets of ~0.33 s.
These are physics, the reason for section 2.5.

**Reports to the owner** (`t:result f:<carrier> d:<owner> r:<zcarry id>`,
signed, on the lane the owner reached it on, never more than one a minute):

| code | m: | |
|---|---|---|
| 202 | `fetching <board> <ver>` / `delivering to <target>` | accepted, working |
| 206 | `<done>/<total> blocks, missing <n>, air <s>/<budget>s this hour, end ~<hh:mm>` | progress |
| 200 | `<target> took <ver>: <its answer>` | the target answered 202 "installing"; its own 200/500 follows from the target |
| 400 | `need to: r: bearer:` / `no cmd:update for r:` | |
| 403 | `approval does not verify` / `not this owner's command` | |
| 404 | `<board> <ver> not in the folder` | `src:folder` found nothing |
| 408 | `the update command expired before it could be aired` | send a fresh pair |
| 409 | `already carrying <ver> to <target>` | one transfer at a time |
| 413 | `image too big for <target>` | |
| 429 | `airtime: next block at <hh:mm>` | waiting for the ledger, not failed |
| 502 | `<target> did not answer cmd:update` | not reached on that bearer |
| 504 | `<target> stopped answering after <done>/<total>` | after 12 silent rounds |

**Resume.** The carrier keeps the image and its sent/missing map in its
storage until the target answers 202 "installing" or the owner sends
`cmd:zcarry to:<target> stop:1`. After a carrier reboot it asks the target
what is missing (`cmd:zfwq`, or XBLOB-L `NEED`) and goes on. The target keeps
its session 30 min idle today; firmware with XBLOB-L keeps a LoRa session
**6 hours** idle and stores its block bitmap in LittleFS every 64 blocks, so
a target reboot resumes too.

### 2.3 The XPRS LoRa transfer channel and its lease

Transfers ride `xprs` LoRa mode (869.5 MHz, SF7, 125 kHz, CR 4/5, sync 0x12,
preamble 8), never Meshtastic's or MeshCore's channels.

**New firmware (target knows the lease):**

```
t:command f:<owner> d:<target> ts:<now> cmd:zchan lora:xprs until:<ts> sig:<60>
```

The target answers 200 on its current channel, switches live (no reboot,
nothing written to its configuration), and returns to its configured mode at
`until:` (at most 2 h ahead), or after **10 minutes without a transfer frame
for its session** (30 minutes before the session opens: down a route the
relays are leased after the target, update-carriers.md 4), or at any reboot — whichever comes first. A renewed
`cmd:zchan` extends it. The carrier sends the `cmd:zchan` together with the
`cmd:update` (the owner signs both), switches itself to `xprs` the same way,
and goes back to its own configured mode when the transfer ends or stalls.
While a carrier is on `xprs`, its Meshtastic bridge pauses; that is said in
its `/api/status` and on its page.

**A target too old for `cmd:zchan`.** The nRF52 firmware in the field
(0.6.x) acts on exactly two signed commands, `cmd:update` and `cmd:zdiag`
(`update.cpp`); its LoRa mode changes only from its serial console (`cfg set
lora_mode`, which reboots). Such a target is updated **on the channel it is
on**: the carrier moves to that channel (a P1-Pro since 2026-11-25 sits on
Meshtastic's LongFast with XPRS wrapped inside, `mt_xprs_wrap`), sends `zfw`
text at a quarter of the hour's budget, and the transfer takes most of a
night. Where the board can be brought to a desk — the P1-Pro will be — its
first new firmware goes on by cable (section 2.8) and every later update
uses `xprs` with the lease. A station on `xprs` is never stranded: any XPRS
station can switch to `xprs` and reach it.

### 2.4 XBLOB-L: the binary lane on LoRa

XBLOB (`common/xprs_blob`, `docs/ble5-gatt.md`) on a broadcast radio. LoRa
frames carry bytes; a frame whose byte 0 is `0x42` is XBLOB, never XPRS text
(`t:` = 0x74). Differences from the GATT lane:

- **Addressing:** after the type byte, a 4-byte **session tag** = the first
  4 bytes of the image's sha256 (the one the signed `cmd:update` named). A
  receiver drops every frame whose tag is not its open session's; a carrier
  drops `NEED`/`OK`/`FAIL` not for its transfer.
- **Sizes:** at most 255 bytes a frame: header `0x42, type, tag[4]`
  (+ `idx u16` on `BLOCK`), so **block size 240** as on GATT.
- **No credit ACKs, no blast:** the carrier sends blocks at the ledger's pace;
  the receiver sends `NEED` (bitmap) on `DONE`, and on its own after
  **60 s** of silence, **doubling to 10 min** while nothing new arrives;
  the sender retries `DONE` or its manifest pass every **20 s**, up to 12
  rounds, any answer from the receiver resetting the count.
- **The receiver does not give up by rounds on LoRa.** A carrier waits out its
  airtime share for most of an hour, which from the target looks exactly like
  loss; the target keeps the session open for **6 hours** of silence instead
  (`update.cpp`), and any progress resets its back-off. (Measured in
  `test_xcarry_host`: a 150 KB image at half of the 10 % hour takes about an
  hour of clock, most of it waiting.)
- **A NEED too big for one frame** (more than ~1,950 blocks' worth of bitmap)
  carries the first blocks only; the sender takes what it could not carry as
  still needed.
- **A repeated manifest** (a carrier that restarted) is answered with `NEED`
  by a receiver that already holds blocks, so a resumed transfer goes on
  where it stopped.
- **Manifest version 2:** `ver u8 = 2` adds `kind u8` (0 full, 1 delta),
  `base_sha[8]` (first 8 bytes of the sha256 of the image the delta was made
  against) and `payload_size u32` (bytes actually sent). `sha256` and `size`
  stay the **output** image's, the ones the signed `cmd:update` names.

Everything else — per-block 4-byte hash, `HASHES`, `READY`, `NEED` bitmap,
`OK`, `FAIL` reasons, 12-round limit — is XBLOB as on GATT, one
implementation shared by both lanes (`xprs_blob.c` gains a transport with a
pacing callback and the tag).

### 2.5 Delta and compression

**Format: detools sequential patch, heatshrink-compressed** (detools' C
library, vendored as `common/xprs_detools`: streaming, no `malloc`, 720 bytes
of state; heatshrink **window 8, lookahead 7**, detools' own defaults and the
decoder's static configuration: `detools create_patch -c heatshrink -t
sequential from.bin to.bin patch`). Chosen over bsdiff (needs the whole new image in
RAM) and in-place patches (no rollback copy left).

**nRF52 target:** takes no delta since the compressed slots (0.7.3): the
patch would rebuild a raw image, and STAGE holds the publisher's compressed
stream, which the approval covers. A manifest with any kind but full is
answered `FAIL reason=base` and the carrier sends the full image. The
compressed member already makes the full image ~30% shorter on air.

**ESP32 target:** patch into a file in its storage, source = the running OTA
partition, output = the other OTA partition through `esp_ota_write`.

The publisher builds deltas only between published versions of the same
board (`<board>/<from_ver>-<to_ver>.patch` beside the image); a carrier with
no matching patch sends the full image. Full images may also be
heatshrink-compressed (`kind 2`).

### 2.6 ESP32 targets over LoRa

ESP32 stations today update only by fetching their own image over a network.
A tower station with only LoRa needs the receiver too: the same signed
`cmd:update ver: size: sha:` opens a session that XBLOB-L fills straight into
the inactive OTA partition (`esp_ota_begin/write/end`), the approval is
checked as `xprs_ota` checks it, and the existing rollback (the ESP-IDF
pending-verify state) does what probation does on the nRF52. No `zfw` text
lane on ESP32: no old ESP32 firmware has a LoRa receiver to be compatible
with.

### 2.7 The phone as sender over Bluetooth

On a 1:1 GATT link to a station in reach:

1. the phone sends the signed `cmd:update` (and `cmd:zchan` is not needed);
2. the target answers 202 and sends XBLOB `START(sha)`; the phone serves
   `MANIFEST` (version 2 when it holds a delta for the target's running
   version, which `fw:` on the target's announcement names), `HASHES`,
   the blast with credits, `NEED` rounds, until `OK`;
3. the approval rides the manifest (`sig[]`), as on the GATT lane today;
4. on `FAIL`, or a target without XBLOB, the phone falls back to `zfw` text
   frames on the same link.

The same code makes the phone hand an image to a carrier (`src:held`), with
the carrier as the receiver. The phone never relays an owner command for
someone else's station: it signs and sends only its own.

### 2.8 The nRF52 cable

**Detection:** Adafruit (`0x239A`) and Seeed (`0x2886`) USB vendor IDs in
the app's USB filter (`android/.../device_filter.xml`, `UsbSerial.kt`) and
the Linux/Windows scan; the product IDs of each board, application and
bootloader, are read at the bench and recorded in `docs/boards.json`.
An nRF52 port is never probed with the ESP32 ROM protocol.

**Flash:** a 1200-baud touch (open the application's CDC port at 1200 baud,
close it) puts the board in its bootloader; the bootloader's CDC port
(new product ID) speaks **Adafruit serial DFU** (the legacy Nordic
`nrfutil` protocol over SLIP at 115200: start packet, init packet from the
`.zip`'s `.dat`, then the image in packets, then validate/activate). The
app verifies the publisher's approval for the image before it starts, as it
does for ESP32. LittleFS (identity, configuration, probation note) is not
touched: the callsign and keys survive, as the 2026-09-05 cable flash showed.

**Fallback (desktop):** double-tap reset shows the UF2 drive; the page offers
the `.uf2` to drag onto it.

### 2.8.1 What the phone reads from the publisher's folder

The app (core `XprsFwUpdate`, `xfwParseFolder`) reads `docs/firmware.json`,
the same signed folder the stations follow, and picks the member for the
board and channel. Each member already carries `board`, `version`,
`sha256`, `size`, `url`. For a board that checks the `xprsfw1` approval
itself (the nRF52 stations: `update.cpp`, `cmd:zfwsig` / the XBLOB manifest)
the release must add, per member:

| field | what |
|---|---|
| `approval` | the publisher's 60-character signature over `xprsfwz1 <board> <version> <size> <sha256>` of the member's bytes, the compressed stream (11.8, section 2.1); the phone sends it as `cmd:zfwsig` or in the manifest and cannot make it itself |
| `image_size` | the image's size once inflated, for people; `size`/`sha256`/`url` are the stream's (`firmware.fwz`) |
| `zip` | URL of the Adafruit serial-DFU package (`firmware.zip`) |
| `uf2` | URL of the `.uf2` drag-and-drop fallback |

Without `approval` the phone refuses to send to an nRF52 board ("the folder
carries no approval for <board> <version> yet"); a carrier with
`src:folder` checks the approval itself. The cable path fetches
`models/<board>/prebuilt/firmware.zip` beside the board's `manifest.json`
(`FlashCatalog`), with `flash_port: nrf52-dfu` in `docs/boards.json`.

**Done in the firmware tree (2026-12-05):** `tools/scripts/publish_folder.py`
writes `approval`, and `zip`/`uf2` when the release built them
(`collect_prebuilt.py` makes `firmware.bin`, `.hex`, `.uf2`, `.zip` and a
`manifest.json` for the nRF52 boards); `board.yml` says `flash_port:
nrf52-dfu` with `usb: {vid, pid_app, pid_bootloader, vids_also}`, copied
into `docs/boards.json` as plain integers (0x2886 = 10374, 0x239A = 9114).
The P1-Pro's product ids (app 0x8045, bootloader 0x0045) are the XIAO
nRF52840's and are to be confirmed with `lsusb` when it is on the desk; the
T1000-E's are still `null`. The first release with the nRF52 boards in it
fills the folder; until then `docs/firmware.json` has no nRF52 member. The
receiver still takes a full image over GATT with a version-1 manifest,
byte for byte as before.

**The order on the carrier's lane** (core `XfwCarry`): the signed
`cmd:zcarry` first, then the target's signed `cmd:update` verbatim (the
packet whose identifier is `r:`), then — only when the owner says the target
knows the lease — the signed `cmd:zchan` for the target, also verbatim. The
carrier keeps the `cmd:zchan` addressed to `to:` and airs it before the
transfer as section 2.3 says.

**The app's verbs** (`apps/hal/xprs_wasm_hal.h`): `hal_fwup_start`
(`{"target","board","ver","channel","via":"ble"|"carrier","carrier",
"bearer","lease","resume"}`), `hal_fwup_cancel`, `hal_fwup_state`, event
`core.fwup`. The Devices wapp's Firmware page (1.5.0) offers the roads.

### 2.9 Failure, rollback, resume — the whole picture

| what fails | who notices | what happens |
|---|---|---|
| a block is lost or corrupt | the target (per-block hash, missing bit) | it stays missing; `NEED`/`zfwq` asks again |
| the whole image hashes wrong | the target | `500`, the session's blocks reset, the carrier resends |
| the approval does not verify | target or carrier, before anything is aired | `403`, nothing installs |
| a delta reaches an nRF52 target | the target | `FAIL base`, the carrier sends the full image |
| the running image cannot be kept in BACKUP | the target, after its 202 | it resets into the same image; nothing was erased |
| the carrier reboots | the carrier | resumes from storage: asks what is missing |
| the target reboots mid-transfer | the target | XBLOB-L firmware resumes from its stored bitmap; older firmware starts the session again |
| the link goes quiet | both | target: back to its configured channel after the lease; carrier: `504` to the owner after 12 rounds |
| the new firmware does not come up | the target's next boots | after 3 boots without 120 s of working radio, BACKUP goes back; the old firmware airs `500 fw:<old> m:rolled back` |
| the stream fails half way while it is inflated over APP | the RAM installer | it inflates BACKUP instead, then resets |
| airtime runs out | the carrier's ledger | `429` with the time of the next block; the transfer continues |

---

## 2.10 What is built (firmware, 2026-12-05)

| piece | where | state |
|---|---|---|
| XBLOB-L lane (tag, no credits, v2 manifest, back-off) | `common/xprs_blob` | done, `test_xblob_host.sh` |
| detools + heatshrink apply | `common/xprs_detools` | done, `test_detools_host.sh` (a real patch from Python detools, applied in 240-byte pieces) |
| carrier state machine (zchan, offer, lane, text, blob, pacing, 502/504/408/429, FAIL base → full, resume) | `common/xprs_carrier` | done, `test_xcarry_host.sh` |
| folder errand: another board's image by digest | `common/xprs_fwfetch` (`xfw_errand`) | done, `test_xfw_host.sh` |
| ESP32 carrier (`cmd:zcarry`, held commands, `/idx/carry.bin`, resume, `/api/status` `carry`) | `common/xprs_app` | built; `bearer:lora`, `src:folder` only |
| raw XBLOB-L on the ESP32 LoRa bearer | `common/xprs_bearer_lora` (`xprslora_send_blob`, `xprslora_set_blob_cb`) | built, `xprs` mode only |
| nRF52 receiver: XBLOB-L after a LoRa 202, `cmd:zchan` lease, 6 h LoRa idle | `common/xprs_nrf52/update.cpp`, P1-Pro `main.cpp` | built on CI; T1000-E keeps the text lane (no lease, no XBLOB-L wiring yet) |
| nRF52 compressed slots (2.1): zlib STAGE and BACKUP, RAM inflater, `xprsfwz1`, the folder's `firmware.fwz` | `common/xprs_nrf52/fwz.*`, `update.cpp`, `publish_folder.py`, `release.yml`; carriers accept both words (`xprs_app.c` `cy_approval_ok`) | host-tested (`test_fwz_host.sh`); on the P1 from 0.7.3 |
| nRF52 images in CI and releases (`firmware.bin` `.hex` `.uf2` `.zip`, approval) | `build.yml`, `release.yml`, `collect_prebuilt.py`, `publish_folder.py` | done |

**Not yet:** `src:held` and `bearer:ble` on an ESP32 carrier (it needs a GATT
XBLOB receiver of its own); the ESP32 *target* over LoRa (2.6); the nRF52
block bitmap kept across a target reboot (LittleFS cannot be written from the
update path while the SoftDevice runs, see `update.cpp`; a rebooted target
starts the session again); deltas published by the release, for ESP32
targets (the folder holds full images; a carrier sends `kind 0`). Compressed
full images need no `kind 2` for the nRF52: the member is already the
stream.
A result heard from the target is taken unverified by the carrier: a forged
one can only end a transfer early, never install anything.

## 3. Tests, on the bench, before the roof

Before any of these: a **full flash backup** of every board involved
(`read_flash 0 <size>`, see the 2026-12-02 T-Deck loss), and the P1-Pro on
the desk on USB with its console logged.

1. **Cable:** the app flashes the P1-Pro and the T1000-E by serial DFU from
   Linux and from Android; callsign, keys and owner survive; the `.uf2`
   fallback on the desktop.
2. **Bluetooth from the phone:** full image and delta; `cmd:zdiag` before
   and after; the target's 200 from the new firmware.
3. **LoRa through the T-Deck:** first the old-firmware path (`zfw` text on
   the channel the P1-Pro is on), then, with the new firmware on it,
   XBLOB-L on `xprs` with `cmd:zchan`, full and delta; the carrier's 206
   progress and its airtime ledger staying under its share of the hour's
   10 %.
4. **Interrupted:** power-cycle the carrier mid-transfer (resume); take the
   target out of range (lease returns it to its channel; carrier 504);
   reboot the target mid-transfer (resume on XBLOB-L firmware).
5. **Bad images:** a wrong sha (`500`), a wrong approval (`403`, nothing
   written to APP), a delta against the wrong base (`FAIL base`, full image
   follows), and an image that never proves itself (built with
   `XFW_TEST_ROLLBACK`: three boots, BACKUP restored, `500 m:rolled back`).
6. **Then the roof:** X3S7S8 back on its pole, updated through X3SEP2.

---

## 4. More than one hop (decided 2026-12-06)

XPRS.md 11.4 and 11.8: relaying is not carrying. A command that arrived
through other stations, with `via:`, is checked and acted on exactly like a
direct one, and its answers carry the reverse path as `relay:` (firmware
0.7.5, `xauth_back()`; core `xprsBackRelay`). Only the first claim of an
unowned station must come unrelayed (11.9).

**The relays only forward.** The image comes from the device that is online
-- the owner's phone, or a desktop -- and goes to the target as ordinary
packets down a signed route: `cmd:update`, the `cmd:zfw` chunks, `cmd:zfwsig`
and the `cmd:zfwq` rounds of section 2.1, each with the same `relay:A,B`
(9.2.2). Each station on the way relays a packet when it is the next name not
yet in `via:`. Nothing in between stores the image, fetches it or needs the
internet; a carrier (2.2) is a different thing, for a station with its own
internet.

What makes that work, and where:

- **The route's leases first** (`cmd:zchan lora:xprs until:`, 2.3): the
  target's, then each LoRa relay's from the target's end back, each down its
  own part of the route -- moving a relay cuts off whoever is beyond it. An
  ESP32 relay takes the lease like a target does (`xprs_diag` `zchan`,
  `xprs_app` `zapi_chan`): live, nothing written, home at `until:`, after ten
  minutes with no route naming it, or at a restart.
- **LoRa QoS honours the route.** A transaction for a destination not heard
  directly on LoRa is normally a guess and is not aired (`NOT_HERE`), and a
  packet is not aired twice in half an hour (`AIRED`). When `relay:` names
  this station next, the author chose the route: neither applies (the
  bearer's one-minute ring still stops a storm). A station on Meshtastic's
  channel keeps its presence off LoRa, so without this a route to it could
  never be crossed.
- **Answers go back down the route.** The session's own lane (`zfwq`, the
  install verdict) is unsigned and never passes `xauth_check`; the nRF52
  session keeps the way its `cmd:update` came and answers down it.
- **Every `zfwq` has its own `ts:`**, so each round is a new identifier that
  the relays pass.
- **Pacing.** A chunk with its route is ~245 bytes, 0.42 s on `xprs` (SF7);
  the relay's 360 s an hour sets the rate (`xfwRouteChunksPerSecond`, one
  every five seconds): a 200 KB image is about two hours. What is lost,
  `zfwq` asks again.

Core: `XfwSender(relay:, lease:)`, `XprsFwUpdate.start({via: "route",
relay:, leaseVia:, lease:})`.

Bench route (2026-12-06): the Pi's owner key (LAN) -> the C61 (phone,
relays LAN -> Bluetooth as X1X270) -> the Heltec V3 X333SM (Bluetooth ->
LoRa) -> the P1-Pro X3S7S8 (`ble_on no`, LoRa only).

### 4.1 The sender with no web (2026-12-06)

The phone that sends need not reach the web either. The folder is the
publisher's signed `t:file` descriptions (7.7.3), and anybody may carry a
signed original (12.9.1): every XPRS app mirrors the released images and
keeps the descriptions in its own archive, so the phone beside it -- on
Bluetooth only -- learns the folder and gets the bytes from it.

- **The folder from the archivers.** `XprsFwUpdate.start` reads
  `docs/firmware.json` over HTTPS; when it cannot, it asks the archivers
  `cmd:history kind:file only:X1WATT` (core `XprsFetch.requestFiles`) and
  picks the member from the descriptions that verify against the pinned
  key (`XprsFileCatalog`, `xfwMeshMember`). A station that is no public
  archiver answers too, with the descriptions of files it holds the bytes
  of (`XprsHistoryServer`): a mirror is the natural answerer.
- **The bytes by digest** from whoever holds them (`cmd:file`, the bulk
  lane): the archiver that answered, the holders the file index knows, the
  chosen archivers, every `m:try`. On the bench, 201 KB from the C61 to the
  TANK2 over Bluetooth took 102 s.
- **The approvals are a file of the folder.** A description with `apv:`
  would be 264-273 bytes, so the release writes `approvals-<channel>.txt`
  (`<member name> <approval>` per line, `docs/` beside `firmware.json`) and
  describes it like an image. It is fetched by digest; each line is the
  publisher's own signature, so it needs no trust of its own. Readers that
  pick an image skip it (no `board`, not `.bin`).

Nothing here is firmware's own: `XprsFileCatalog` serves any publisher's
files (maps, app updates, wapps) the same way.
