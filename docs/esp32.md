# ESP32 firmware -- map & special characteristics

**Looking for what a device supports rather than how the firmware is built?**
[device-tdongle.md](device-tdongle.md) is the T-Dongle-S3's own page: its
bearers, what of XPRS it implements, what it deliberately does not, and how to
ask it questions.

Read this before touching `esp32/` -- it saves re-reading the tree. Covers the
project layout, which firmware is which, the BLE protocol state, the traps, and
the three constraints this board keeps punishing people for: **which processor
the work runs on**, **when the SD card is allowed to run**, and **how little
memory is left**.

## Three projects, one component library

| | Main multi-board project (`esp32/`) | `esp32/rns_ble5/` | `esp32/m5stack/` |
|---|---|---|---|
| Build | PlatformIO, `platformio.ini` with 6 envs (`pio run -e <env>`) | Own PlatformIO project, single env (`pio run` inside the dir) | same, `pio run` inside `esp32/m5stack/` |
| Framework | ESP-IDF **5.2.1** (espressif32@6.7.0) -- pinned, see memory note about needing a real framework dir | same | same |
| App | `src/main.cpp` (one binary, `HAS_*`/`FEATURE_*` gates per board) | `src/main.c` + `tweetnacl.c` | `src/main.c`, ~200 lines |
| BLE | **Legacy advertising only** (31 B) -- `xprs_ble_hello` | **BLE5 extended advertising** (`CONFIG_BT_NIMBLE_EXT_ADV=y`) | **none** -- this chip has no ext-adv |
| Boards | epaper-S3 (default env!), generic, C3, KV4P, Heltec v3, tdongle_s3 (the Heltec v1/v2 envs were removed 2026-09-11) | T-Dongle-S3 (board id `esp32s3-devkitc-1`) | M5Stack Core, original ESP32-D0WDQ6, CP2104 at `/dev/ttyUSB0` |

`esp32/m5stack/` exists to be a **second voice on the air**: testing a bearer
with one device only proves that its loopback works. It shares the
communication components by symlink (`xprs_codec`, `xprs_bearer`,
`xprs_bearer_now`, `xprs_bearer_lan`) and runs XPRS over ESP-NOW and the LAN.
Its WiFi credentials live in a gitignored `src/wifi_secrets.h`, and they matter
for one reason: **ESP-NOW rides the channel the station is on**, so associating
to the same access point as the dongle is what puts both on the same channel
without anybody guessing one.

**The mesh/BLE5-capable dongle firmware is `rns_ble5`** -- the main project's
T-Dongle env is the older legacy-BLE APRS firmware. They cannot be merged
casually: NimBLE's legacy GAP API changes/goes away when `EXT_ADV` is enabled,
which is exactly why they are separate binaries.

Components live in `esp32/components/` (50+, prefix `xprs_*`); `rns_ble5`
reuses them via **symlinks in `rns_ble5/components/`** (PlatformIO fails on
`EXTRA_COMPONENT_DIRS` outside the project dir -- always symlink instead).
Component CMake gates by **IDF_TARGET, not CONFIG_** (early-expansion gotcha,
see `xprs_msgstore/CMakeLists.txt`).

**Each board under `models/` is a PlatformIO project, and `idf.py` does not
build it.** There is no `main` component -- PlatformIO registers `src/` as the
app -- so an `idf.py build` compiles every file, links, and dies on
`undefined reference to app_main` with nothing wrong in the tree. Build with
`~/.platformio/penv/bin/pio run` from the board's `firmware/` directory, and
flash with `pio run -t upload`, which knows the by-id port. `idf.py` is still
useful for one thing: compiling a single translation unit
(`ninja -C build .../file.c.obj`) to check a change without a full link.

**Two IDF versions are in play, so API drift has to be guarded.** PlatformIO
pins espressif32@6.7.0 (IDF 5.2) for the boards; a workstation's own
`~/esp/esp-idf` is newer. IDF 5.5 changed the ESP-NOW send callback's first
argument from the peer MAC to an `esp_now_send_info_t`, so a full image built
against a current IDF stopped compiling while every object still built alone.
`#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)` around the two
signatures keeps both toolchains working -- see `xprsnow.c`.

## Radio capability per chip (mesh implications)

- **Original ESP32** (M5Stack Core, generic devkits, KV4P): **no BLE5 extended advertising** --
  those boards can never join the extended-advert mesh plane; legacy 31 B only.
- **S3 / C3 class** (T-Dongle-S3, Heltec v3, C3-mini): extended advertising OK,
  one AD structure <= **254 B** (`EXT_ADV_MAX_SIZE=1650` is the chain cap; we
  keep every frame in a single AD <=254 B so phones with ~247 B controller caps
  hear it).
- The dongle runs **one ext-adv instance**; `relay_task` rotates what's on air
  every 1.5 s: queued relayed frames first, else (idle) alternating our signed
  RNS announce and the mesh route beacon every 8 s.

## BLE wire protocols (all under company id 0xFFFF, marker 0x3E)

| Subtype | Meaning | Who |
|---|---|---|
| `0x55` | Reticulum packet (announces relayed blind, HEADER_2 hops+1) | rns_ble5 |
| `0x41` | APRS broadcast parcel, compact `from\x1F to\x1F text` | both projects + phones |
| `0x4D` | **street-mesh route beacon** (docs/mesh.md section 3) | rns_ble5 (`xprs_blemesh`) + phones |
| `0x47` | phone GATT presence beacon | phones only (not implemented on ESP32) |
| `0x50/0x51/0x52` | legacy broadcast-parcel chunks + NACK (13-17 B payloads) | legacy firmware + legacy-phone path |
| `0x42` | legacy SCAN_RSP continuation | legacy firmware |

Legacy firmware advert caps are compile-time (`ADV_MFG_CAP=20`,
`APRS_MFG_MAX=44` with SCAN_RSP); the phones' extended frames are simply
invisible to it.

## xprs_blemesh (the reusable mesh core)

`components/xprs_blemesh/` -- pure C, deps mbedtls+log only, **no radio/
storage/UI** (firmware wires those), so it ports to any ESP32 target:

- `blemesh_beacon.c` -- 0x4D codec, wire-compatible with
  `aurora/lib/services/mesh/mesh_beacon.dart` (ver 1, class byte, cond byte,
  3-byte SHA-256 callsign hash + cost DV entries, bloom slot reserved).
- `blemesh_table.c` -- neighbors (24) + DV routes (64), bidirectional-confirmed
  next-hops, cost cap 6, 300 s aging, DV export (neighbors at cost 1 first).
- `blemesh_scf.c` -- store-and-forward custody: parks heard 1:1 `0x41` frames
  keyed by their `am:` receipt id, purges on overheard `?ACK <am>`, re-airs
  when the target's beacon/frame is heard again (60 s per-sighting rate
  limit), 7-day TTL, optional stdio persistence (`/sdcard/mesh/pending.bin`).

Firmware glue lives in `rns_ble5/src/main.c`: scan demux -> `handle_mesh`,
`mesh_beacon_air` (class `esp32`, powered, stationary, storage bucket from SD),
SCF hooks inside `handle_aprs`, init in `app_main` after `igate_start` (the
mesh identity is the iGate callsign from NVS, fallback `TDONGLE`).

## Current-protocol rules the firmware honours (don't regress)

- **1:1 receipts**: messages carry a prepended `am:<6hex> ` token; receipts are
  `?ACK <am> d|r` frames. The dongle parks 1:1 frames by `am` and purges on
  `?ACK`. It never generates receipts (it is a carrier, not an endpoint).
- **Control frames never reach APRS-IS**: any text starting `?` (`?ACK`,
  `?PING`, `?MAIL`...) is not uplinked.
- **ENC1 ciphertext never reaches APRS-IS**: the phones deliberately keep
  encrypted 1:1 off the 7-bit APRS-IS air (it arrives as undecryptable
  garbage). The dongle checks the text after the optional `am:` token.
- Everything else is **relayed blind** (content-dedup ring 32/600 s), extending
  BLE coverage one hop -- including `?ACK` frames and ENC1 payloads over BLE.
- **A Reticulum announce needs a set clock.** The last five bytes of an
  announce's random hash are its emission time, and a reference transport
  replaces a path only with an announce emitted later than the one it holds.
  An announce dated 1970 is dropped by every transport that ever heard this
  station, so nothing addressed to it arrives: a QEMU station with no clock
  was reached over a stale three-hop route that went nowhere, and the same
  build was reached at once after its clock was set. `xprsrns` holds the
  connect-time hello until the clock is set and refuses wires before then
  (`rns.addressed.no_clock` in `/api/xprs/peers` counts them).
- **A public hub rations announces per destination.** A reference transport
  with an announce rate target counts every announce that comes sooner than
  the target as a violation, and past its grace stops re-broadcasting that
  destination for target plus penalty; the path is still learned. On
  rns.wisco.network a client announcing every 10 s was passed six times and
  then never again, and this station, announcing every wire, was heard by
  nobody. So on a hub at a public address the station announces its hello
  (its signed `t:identity`) on connect and then once an hour, and nothing
  else; its wires go on the directed lane. A hub at a private address is an
  XPRS node of its own and keeps every wire. `rns_ann_s` (`[rns]
  announce_s`) overrides the gap; held wires count in `rns.paced`.
- **`lx:` is where to write to a station.** Its beacons carry its xprs.wapp
  destination as `lx:` (XPRS.md 3.1.1), which is how a phone learns it: a
  path request for it is answered by the hub with the station's announce,
  key included. The other way, a phone's `lx:` is its LXMF destination, the
  same identity as its xprs.wapp one, so the station asks for that path and
  derives the phone's xprs.wapp destination from the key in the answer
  (`rns.addressed.lx_learned`). Measured 2026-10-15, a C3 under QEMU and the
  desktop app on rns.wisco.network: the ask arrived, and the answer came
  back through the hub (HEADER_2), with no announce crossing it either way.

## Ops / hardware traps

- T-Dongle-S3 flashes over native USB-JTAG (`/dev/ttyACM0`); after flashing it
  needs `--after hard_reset` (default) -- the port re-enumerates.
- LCD is ST7735 160x80 via LVGL 8.3.11 (`xprs_tdongle_ui`); LVGL is
  single-task -- UI updates only via the queue -> `ui_task`.
- SD is the T-Dongle's hidden microSD slot (under the USB-A cap); mounted at
  `/sdcard` via `xprs_sdcard` (SDMMC). Absent card must degrade gracefully.
- WiFi + BLE coexist: the ext scan runs at 60% duty (0x60 itvl / 0x50 window)
  deliberately, so WiFi (iGate) still gets airtime. That duty is about the
  handshake, not about throughput -- when WiFi collapses later, the cause is
  almost certainly the processor, not the antenna. See "The two processors".
- Secrets (`igate_secrets.h`) are gitignored; provisioning writes them to NVS
  on first boot and NVS is the source of truth afterwards.
- `build.sh` menu does NOT list tdongle_s3 or rns_ble5 -- build those directly
  (`pio run -e tdongle_s3` at the root, or `pio run` inside `rns_ble5/`).
- A full cold build takes >10 min (IDF from scratch); incremental is fast.
- **Three boards are on this bench and two of them answer to "the M5Stack" if
  you are careless.** `/dev/ttyACM0` is the T-Dongle (X3WWAJ, 192.168.178.102);
  `/dev/ttyUSB0` is the M5Stack Core (X3LTSH, 192.168.178.119); `/dev/ttyACM1`
  is X3R8XX, has an sx1262, and is neither -- though it logs under the same
  `xprs:` tag and is indistinguishable in a capture. An hour once went into
  instrumenting a code path that was never reached, because the command under
  test had been addressed to the board that did not have the firmware, while
  the console being read belonged to a third one. **Compare `uptime_s` between
  the serial `alive` line and `/api/status` before believing a capture belongs
  to the board you just flashed**, and address stations by the callsign the
  station itself reports.
- The M5Stack is a CP2104. `monitor-capture.sh -r` drives DTR/RTS in the
  combination that puts it into `DOWNLOAD_BOOT` and leaves it there; recover
  with `esptool --after hard_reset chip_id`, or reset it with RTS alone while
  holding DTR low.
- `version.txt` is read at CMake configure time. Editing it and running
  `pio run -t upload` flashes a NEW binary carrying the OLD version string,
  which then looks exactly like an upload that did not take.
- **And the build timestamp does not settle it either.** This file used to say
  "check the build timestamp in `/api/diag`, not the version". That advice is
  wrong and cost a session: `built` comes from `esp_app_desc`, which an
  INCREMENTAL build does not recompile, so a board flashed minutes ago happily
  reports a stamp from hours earlier. 2026-08-25 a T-Deck reported
  `built "Aug 25 2026 09:39:39"` right after an upload, and the `firmware.bin`
  on disk -- written at 14:54, containing every change since -- carried the
  same 09:39:39 inside it. Nothing was wrong; the field simply does not mean
  what it looks like.

  What actually tells you a flash landed: `uptime_s` in `/api/diag`, which
  resets, and a BEHAVIOUR only the new binary has (an endpoint it adds, a log
  line it prints). To make the stamp mean something, force the relink --
  `rm -rf .pio/build/<env>` -- and expect a full rebuild's worth of time.

## The two processors -- the rule that matters most

This chip has two cores and this firmware puts everything that matters on one
of them:

| Core 0 | Core 1 |
|---|---|
| BLE controller (`CONFIG_BT_CTRL_PINNED_TO_CORE 0`) | `xprsidx_wr` -- the index's writer |
| NimBLE host (`CONFIG_BT_NIMBLE_PINNED_TO_CORE 0`) | `rns_relay` -- signing, and the `cmd:history` replay |
| WiFi task (IDF default) | `rns_tcp`, `heartbeat`, the httpd worker |
| `app_main` and everything it calls (`CONFIG_ESP_MAIN_TASK_AFFINITY 0x0`) | |

`xTaskCreate()` leaves a task with no affinity, which is not the same as putting
it on core 1. **Anything that blocks for milliseconds at a time -- SD, FATFS,
crypto over big buffers -- must be pinned to core 1**:

```c
xTaskCreatePinnedToCore(task, "name", stack, arg, prio, NULL, 1);
```

### It came back, wearing a different hat

Writing this page down did not stop it happening again. `cmd:history` -- an
archive answering "what have you heard" -- was written to answer inline, on
whatever task heard the ask. That put a FatFs query on the **NimBLE host task**
(priority 21, core 0) for a Bluetooth ask and on the LAN bearer's task for a UDP
one, and it put the replay's record reads on `rns_relay`, which was created with
a bare `xTaskCreate` and therefore had no affinity at all.

It did not look like this section. It looked like heap: `wifi:m f null`, the
station associating and dropping a minute later, `ext_adv_set_data rc=519` from
the controller, and a low-water mark of **756 bytes**. It was diagnosed as heap
and "fixed" as heap, twice, before anyone re-read this page.

What it actually needed was the split this section already prescribes -- the
receive task decides *whether* to answer (parse, dedupe, budget: all RAM), and a
core-1 task does the query, the signature and every reply -- plus one line
turning `xTaskCreate` into `xTaskCreatePinnedToCore(..., 1)`.

| | Before | After |
|---|---|---|
| Reachability, idle | -- | 120 of 120 |
| Reachability, during a replay | station dropped off | **120 of 120** |
| Free heap | 8,320 | 26,828 |
| Low-water mark | **756** | 19,996 |
| Largest free block | 7,680 | 14,336 |

The heap half of that came from `CONFIG_LV_MEM_SIZE_KILOBYTES` 32 -> 16: LVGL's
pool was the largest single buffer in the build and this display is a 160x80
text dashboard. Two things are worth taking from it. **A file handle is not
free** -- `CONFIG_FATFS_SECTOR_4096` with `CONFIG_FATFS_PER_FILE_CACHE` means
every open `FILE` holds a 4 KB sector cache, and a store that keeps three open
and a query that opens two more wants 16-20 KB it has to borrow from WiFi. And
**a task that fails to start says nothing**: `xTaskCreate`'s result was ignored,
so three kilobytes of new static silently meant no relay task at all -- no
beacons, no announcements, no replay, and a board that looked healthy from
every other angle. Check the result and log it.

### What this looked like when it was wrong

The XPRS index wrote a 320-byte record to microSD for every packet heard, from
the receive path. The WiFi station stayed associated and could not transmit:
`wifi:m f null` repeating, DNS timing out, the device unreachable. Measured by
pinging once a second:

| Configuration | Reachable |
|---|---|
| BLE on, SD on, writes on core 0 | **1 of 96** |
| BLE on, SD off | 159 of 162 |
| BLE on, SD on, writes on **core 1** | **178 of 182** |

### What did not work, so nobody repeats it

The symptom reads exactly like a radio problem, and the firmware's own comment
about the SDMMC bus desensitising the 2.4 GHz radio encourages that reading. All
four of these were tried against the 1-of-96 baseline and **none of them changed
anything**:

- `esp_wifi_set_ps(WIFI_PS_MIN_MODEM)` -- what ESP-IDF's own coexistence example
  marks "must call this"
- the BLE scan cut from 60% to 10% duty (20 ms window / 200 ms interval)
- `esp_coex_preference_set(ESP_COEX_PREFER_WIFI)` instead of `BALANCE`
- stopping BLE entirely (advertising, scanning and any open connection) for the
  duration of the WPA2 handshake

They are all defensible; none of them is the bug. The bug was the processor.

### The web server belongs there too

`config.core_id = 1` on the **httpd** task, for the same reason: every handler
on this board reads the SD card, and httpd has **one worker task**, so whatever
that task waits for takes down every endpoint rather than just its own.

Two consequences worth building around:

- a handler must never queue behind a batch of SD writes. `xprs_index`
  therefore takes its lock **per record**, and offers `xprsindex_pause_writes()`
  so a reader can hold the writer off the card for the length of a request and
  give it straight back. Records keep arriving into RAM meanwhile.
- an endpoint that stops answering is **not** evidence of a wedged server. On
  this board it is usually the station having dropped off the WiFi: `curl`
  reports a timeout, and `ping` -- checked in the same breath -- reports "no route
  to host". Check reachability before you debug the server. That confusion cost
  a day here.

## The SD card

- The T-Dongle's microSD is under the USB-A cap, SDMMC, mounted at `/sdcard`.
  An absent card must degrade gracefully -- several components run without one.
- **Never write from a receive path.** Decide on the caller's thread (parse,
  identify, deduplicate -- all cheap) and hand the finished record to a queue
  that a core-1 task drains.
- **Drain in bursts, not as a trickle.** A writer waking ten times a second
  keeps the FATFS layer busy and every other reader of the card queues behind
  it -- including unrelated endpoints like `/api/beacons`. Two seconds between
  bursts is enough to keep the card free the rest of the time.
- **FatFs is not thread-safe and this is not theoretical.** Two tasks adding
  records while two servers read them, through one `FILE*`, returns records that
  are half another task's seek. Stores need their own mutex.
- **A file's size lives in its directory entry, and FatFs writes that on sync or
  close.** Two consequences, both cost a day to find:
  - a second `fopen()` of the segment currently being appended sees the size
    from the last sync -- usually zero -- so records just written read back empty.
    Read the active file through the handle that is writing it.
  - nothing closes that handle when the power goes, so without an `fsync()` the
    whole active file is invisible after a reboot. 2000 records were lost to a
    reset exactly this way.
- **`ftell()` after `SEEK_END` returns -1 on this mount. Use `stat()`.** The
  index sized its segments with `fseek(f,0,SEEK_END); end = ftell(f);` and then
  `end / 320`. With `end` at -1 that is 0, so the newest segment scanned as
  empty on every board with a card, `next_index` fell back to the segment's
  base number, and the station rewrote that segment from the front on every
  reboot -- over records already in it. A T-Deck holding 739 records reported
  `open /idx/xprs: 0 records, 1 segments` and started again at slot 0. `stat()`
  on the same file, same boot, reported 236,480 bytes. Nothing warns you: -1 is
  a valid `long`, and the division hides it.
- **Do not probe for the end by reading past it.** The obvious repair for the
  above -- bisect for the highest readable slot -- is worse. Once a read fails,
  this VFS keeps the handle in error, `clearerr()` does not bring it back, and
  every later read through that handle fails too. The scan that followed the
  probe then found nothing at all, which looks exactly like the bug being
  fixed. Ask the filesystem for the size; do not interrogate the stream.
- **A slot that was never written is not zeroes.** Seeking past the end and
  writing extends the file, and the skipped bytes are whatever the newly
  allocated cluster held before it was freed -- on a station that rotates its
  log into the same directory, that is old log text. So `len != 0` is not a
  test for "this slot holds a record": `W (241788) health: station up:` passes
  it. Records that state their own index can be asked whether they are the one
  being read (`xi_rec_is`), and that is the test that holds.
- **But do not use the strict test to find the END of a file.** A slot that
  fails validation was still written into, and treating it as end-of-file puts
  `next_index` back over live records, which the next packet then overwrites.
  Finding the end takes the weak test (`xi_slot_used`: a length in range);
  reading a record takes the strict one. Getting this backwards cost 739
  archived records on the bench T-Deck, in the commit that was meant to protect
  them.
- **Never spend an index before the record is accepted.** The store numbered a
  record, then handed it to the write queue, which drops the newest when the
  card is slower than the air. The number was gone either way, so the next
  write seeked past a slot nothing ever filled -- and made exactly the hole the
  reader then had to survive. Queue first, number after.
- **`CONFIG_FATFS_LFN` defaults to OFF, and 8.3 is smaller than you think.**
  The index names its segments `seg_<10 digits>.bin` -- fourteen characters --
  so on a build without long-filename support every segment `fopen()` fails.
  Nothing said so: the store's counter increments when a record is ACCEPTED
  into RAM, not when it is written, so the station reported "9 packets held"
  over a store with zero bytes on it and answered 404 to every history ask.
  Two lessons in one bug: `CONFIG_FATFS_LFN_HEAP=y` belongs in every board's
  `sdkconfig.defaults` that mounts a store, and when "held" and "served"
  disagree, read ONE record back (`xprsindex_get(st, 0, ...)`) before
  trusting either number.
  **And it happened again, to the board with the card.** 2026-08-25, the
  T-Dongle: `xprsidx: open /sdcard/xprs: 0 records, 0 segments` on a 29.28 GB
  card, announcing `serve:archive -- 19 record(s) held, 0 callsign(s)` in the
  same boot. LFN lived in `models/tdongle-s3/sdkconfig.tdongle_s3` -- which is
  the SHARED (multiboard) build's config for this board, not this one's; the
  env the firmware actually builds from,
  `firmware/sdkconfig.rns_ble5`, said `CONFIG_FATFS_LFN_NONE=y`, and
  `firmware/sdkconfig.defaults` said nothing at all. 17,715 records were
  sitting in five segments the firmware could not open. Check the generated
  config of the env you BUILD (`grep FATFS_LFN sdkconfig.<env>`), not the
  first sdkconfig with the board's name on it.
- **A board's sdkconfig fixes travel by hand.** The dongle had LFN on; the
  M5Stack regenerated its `sdkconfig` from its own `defaults` and silently
  did not. Anything a store or a driver needs (`LFN`, LVGL fonts, flash
  size) must be in THAT board's `sdkconfig.defaults`, because deleting the
  generated file to pick up a new default also discards every setting that
  only ever lived in the generated file.
- **The store does not need an SD card.** The M5Stack Core has 16 MB of
  flash and an app that uses 1.6 MB: a `storage, data, fat` partition after
  `factory` plus `esp_vfs_fat_spiflash_mount_rw_wl()` gives the index 14 MB
  of wear-levelled FAT and keeps NVS and the app at their old offsets, so
  a reflash loses nothing. Same FatFs, same traps as above.

  **The T-Deck is on that route on purpose.** It has a microSD slot, but it
  is on SPI behind `TDECK_SD_CS` (39), sharing the bus with the SX1262 at
  `TDECK_RADIO_CS` (9) and the panel -- while `xprs_sdcard` is SDMMC-only
  (`sdmmc_host_t`, 1-bit, `SDMMC_SLOT_FLAG_INTERNAL_PULLUP`). Using it means
  an `sdspi` driver AND arbitrating a bus the radio is on, which is the kind
  of coupling that turns "the archive is busy" into "the station missed a
  packet". Its `storage, data, fat` partition is 11.38 MB and its archive
  budget 10 MB. So the T-Deck can serve an always-on archive's ROLE but not
  its DEPTH -- 28k records against the dongle's card -- and the
  board with the card is the one to put beside a router.

## The station's own flash is LittleFS (2026-12-10)

`/idx` on the board's own flash (the `storage` partition) is LittleFS, mounted
by `xapp_mount_flash()` for every board; an SD card is still FAT. It was FAT
over wear levelling, and that is not safe against a reset during a write: the
FAT, a directory entry and the data are separate sectors, and wear levelling
erases a sector before it programs it. Every reflash over the cable, power
cut and crash that landed in a write could leave clusters no file owns or a
directory sector of 0xFF, and the boot check then retired a segment for want
of room or formatted the volume. Measured on the C3 X3SQS6: three resets
during a burst of posts, and the third boot found 756 KB of 792 used with
528 KB in files and formatted (1,536 records down to 23); on the T-Deck
X3SEP2 one reflash took a whole group's posts. LittleFS commits a write or
loses it whole and does its own wear levelling.

- **Moving over.** A board that still has FAT mounts it once more, the store
  opens, its mail and mailbox declarations are taken into memory
  (`idx_rescue_buf`: PSRAM, or the largest piece of heap the board can
  spare), the partition is formatted as LittleFS and the mail put back. The
  spool and the log start again. The partition table is not changed, so an
  over-the-air update does it.
- **Sizes.** `xprs_vol_info()` (`xprs_common`) answers for both file
  systems; `esp_vfs_fat_info()` answers only for FAT and is not called on
  `/idx` any more.
- **What it costs.** About 30 KB of code. The C3's 1.5 MB slot was full, so
  its build drops what it never uses: the TLS server side, renegotiation,
  static ECDH, PEM writing, CSR parsing, and the text of failed asserts (the
  backtrace still names the line).
- **What a write looks like there.** Nothing near the front of a big file:
  LittleFS rewrites every block after the one changed. The segments are
  append-only for that reason (below).


**A store that is opening still has to keep what it hears (2027-01-01).**
A T-Deck with 38,000 records opened its store two minutes after a start and
took nothing until then: a letter left with it in that time was heard and
lost. The waiting ring exists before the store does, so it now takes what
people wrote (not keys, not station talk) from the first moment, each packet
once, and idx_task files it when the store is there (`idx_takes`). And the
longest part of the opening, the count of the letters held, is a job of the
writer's after it, in slices (`xi_census_step`); evictions wait for it, as
they always did. New work at the opening: ask whether the station needs it
before it may hear, and if not, give it to the writer.

**The type tails were the file that was still written in the middle
(2026-12-31).** After an eviction `t/NN.idx` lost its dead entries by being
compacted in place, 64 entries at a time. On LittleFS each of those writes
copied the rest of the file, all of it under the store's lock: a T-Deck with
41,000 records held the store until the task watchdog restarted it. The live
entries now go once, front to back, into `t/NN.new`, which then takes the
tail's name, and a slice at a time like the eviction itself (`xi_trim_step`).
A power cut between the two leaves either the tail or its whole copy, and
`open()` sorts it out (`xi_tails_adopt`). Any other file that shrinks does it
the same way.

**A crash report is checked before it is read (2026-12-31).**
`esp_core_dump_get_summary()` trusts the lengths in the partition. A dump that
was cut off crashed a T-Dongle at every start, which wrote no new dump, so it
never ended. `esp_core_dump_image_check()` comes first, in both places that
read it.

## What a station can actually hold

A record is a **56-byte header plus the packet's own bytes** (at most 250),
so 306 bytes at the very most and typically 150 to 200. A segment
(`seg_<first>.v3`) is an 8-byte header and then the records, and nothing in
it is ever written but at its end. Where each slot's record starts is a
table of one 4-byte offset per slot: in RAM while the segment is written
(rebuilt from the records themselves when the store opens, each naming its
index and carrying a CRC, so whatever a power cut left half-written at the
end is cut off), and in `seg_<first>.t3` beside it, written whole once when
the segment is sealed. That is what LittleFS needs (2026-12-10): it keeps a
file as a chain of blocks that point back at the ones before, so the v2
layout -- the same table at the FRONT of the segment, rewritten for every
record -- would have rewritten the whole segment per packet. `.v2` segments
(table at the front) are still read and never written again; a store that
finds one starts its records in a `.v3` at the next boundary, and a newest
`.v2` cut off before its header was down is dropped.

The store refuses a record whose identifier it already holds, however long
ago it was stored (2026-12-11). The two dedup rings (32 ids, 128 for mail
and chat) forget within minutes, and a history answer replays messages held
for days: X3SEP2's LISBOA read back 189 rows for 97 messages, byte-identical
copies, after a few catch-ups. So the store keeps a set of the 32-bit id
hashes of everything it holds (open addressing, at most 70% full): a sealed
segment's `.t3` carries its records' hashes after the offsets (behind the
word `XIDS`; a `.t3` from before is walked once and written again), the
active segment's come from the walk at open, and a retirement fills the set
again from what is left, so a copy that comes back after its segment went is
new again. Without PSRAM the set is at most 1,024 slots (4 KB, the newest
~716 records: at 12 KB a full C3 had 9.5 KB of heap after boot instead of
25 KB, and 780 bytes under history answers); with PSRAM 131,072 (512 KB). When it is full the writer
fills it again from the newest records; `.v2` and `.bin` segments are not
read for it, and the rings stand in for them as before. The first copy is
kept, verified or not; a refused replay is counted as `again=` in the
`index queue:` line (`held_again`).

The slot count follows the budget
(`xprsindex_seg_records`): the most, up to 4096, for which a segment of
full-size packets is at most an eighth of the budget, and never under 256.
That is 256 on the 832 KB boards (C3 mini, generic) and the e-paper's 704 KB
without a card, 1024 on the Heltec V3, 2048 on the 16 MB boards and 4096 for an
always-on archive on a card. A store already on a volume keeps the slot
count it was made with, and one holding old-format segments stays at 4096.

Until 2026-10 every record was a fixed **320-byte** slot whatever the
packet's length, in `seg_<first>.bin`. Those segments are still read; a
store that finds one starts its new records in a new-format segment at the
next boundary, and the old ones go when eviction reaches them. Nothing is
converted, so an update loses nothing and costs no boot time.

The archive budget is a hardcoded **10 MiB** base (`xprs_app.c`,
`xprsindex_budget`). Eviction is billed on the bytes the segment files
really occupy, so what fits depends on the traffic: about 55,000 records of
a 120-byte average in 10 MiB, against ~28-32k when every record was 320.
Eviction retires a whole segment at a time, so occupancy swings by up to one
segment. The per-type tail files are trimmed at each eviction to what the
store still holds; before that they grew four bytes per record forever.

The 832 KB boards (C3 mini, generic) keep a **384 KB** archive
(`XAPP_ARCHIVE_832K`), the e-paper without its card 256 KB on 704 KB
(`XAPP_ARCHIVE_704K`),
in 256-record segments, beside the log (128 KB) and gossip (256 KB cap):
about 2,100 messages of 120 bytes, never fewer than ~1,050 at the maximum
size (host simulation; see `models/esp32c3-mini/README.md` for the board).

**A card when there is one, the flash when there is not** (2026-10). A
board with a microSD slot mounts the card at `/idx` and gives the archive
64 MB of it (`XAPP_ARCHIVE_CARD`); with no card, or one that will not mount,
it falls back to its own flash partition and the variable-length archive
above. `xapp_mount_card_sdmmc()`, `xapp_mount_card_sdspi()` and
`xapp_mount_flash()` in `xprs_app.c` are the three doors; a card is never
formatted, and the damaged-volume repair below runs on the flash only.

| Board | Card | `storage` partition | Note |
|---|---|---|---|
| T-Dongle-S3 | SDMMC 1-bit | 11.375 MiB | the card was dropped at 0.4.0 because an empty slot kept nothing; with the flash behind it, it is back. Heap with the card is **unmeasured** on this board, which has no PSRAM and the least room in the fleet: the old SDMMC mount cost ~32 KB here |
| T-Deck | SPI, on SPI2 with the panel and the SX1262 | 11.375 MiB | the card driver takes the bus per command, as the radio does. Tested 2026-10-12 with an empty slot only: 0.1 s probe, flash fallback, panel and LoRa up. Radio reception with a busy card is **unmeasured** |
| e-paper 1.54 | SDMMC 1-bit | 704 KB | the first board to do this |
| M5Stack Core | SPI, shared with the LCD | 11.625 MiB | not wired: its card pins are not in this repo |
| Heltec V3 | none | **3.81 MiB** | the budget is held under four fifths of the volume |
| C3 mini, generic | none | 832 KB | `XAPP_ARCHIVE_832K` |

**Always-on budgets need 64 MiB** (`ALWAYS_ON_MIN_BYTES`), so no ESP32 board
here can honestly spend them, and `idx_is_always_on()` declines out loud. That
is a statement about these boards, not about the role.

**And what it gates is local, because there is no word for it on the air.**
This used to decide whether the beacon said `serve:archive,super` -- a word
XPRS.md 13's vocabulary does not contain, so only this project's own receivers
could read it, and a genuinely deep archive from any other implementation was
rated ordinary however much it held. Since 2026-09 the beacon says `archive`
and nothing else; the depth it wants judged is `count:` on the same packet, the
wakefulness is `uptime:`, and the lane it arrived on says whether it can be
reached from anywhere but this room (12.9.4). The board reads its peers the
same way (`ALWAYS_ON_MIN_RECORDS`, `ALWAYS_ON_MIN_UPTIME_S` in `xprs_app.c`),
and an old station's `archive,super` is heard, correctly, as `archive`.
Config: `[archiver] always_on` and `archivers` -- `super` and `supers` are still
read so a configured board keeps its settings.

Eviction follows XPRS.md 12.11 and nothing else: class first (declared mail,
then other mail, then the spool), age second, and no packet outlives its
`until:`. It used to filter the spool by `urg:` as well, which read section
13.5 -- what a CARRIER drops -- as if it governed what an ARCHIVER keeps.

Two counters that do not mean what their names suggest:

- `xprsidx_stats_t.count` is the record numbers from the oldest segment on,
  less the slots the newest old-format segment never filled: records held,
  give or take one whose number was taken and whose write failed. It used
  to be cumulative (records ever accepted, never decremented by eviction);
  since 2026-10 eviction lowers it, so "held" on the API means held.
- `mail:` on the service beacon and in `q:mail` is a **bounded** count (99):
  the field is a hint by 10.6.5, and counting further costs card reads.

### A full volume that is not full of records

Eviction frees space that records hold, so it cannot help a volume whose
FAT has lost track of its clusters. A T-Deck, 2026-10-12, read off over
esptool: 2,799 of 2,880 clusters marked used, 57 of them owned by a file
(the one archive segment left, 641 records), the first sector of `/xprs`
all 0xFF. Every new segment failed with `errno 28` (ENOSPC). Evicting all
641 records would have given back 57 clusters.

At boot, before the store opens (a directory walk must not race its writer,
see the SD card section), `idx_volume_damaged()` compares what the FAT says
is used with what the files under `/idx` occupy. Under a sixteenth free and
more than a quarter of the volume owned by nothing is damage, and on a
board's own flash partition (never a card; `xapp_storage_own_flash()`)
`idx_rescue_and_format()` keeps what XPRS.md 12.11 keeps longest: the
mailbox declarations, then declared mail, then other mail, copied out with
`xprsindex_rescue_mail()`, formatted, and put back with
`xprsindex_restore_mail()`. The spool and the log go, which is what the
section drops first anyway. The mail waits in 1 MB of PSRAM where there is
some, else 8 KB (or 2 KB) of internal heap, about 30 records of 250 bytes;
what does not fit is dropped declared-mail-last and the boot log says how
many were kept. This replaces the older check, which formatted only a
volume with no segment at all and therefore missed this one.


### What filled a C3's volume, found by its own report (2026-11-11)

The C3 X3VGAZ had 0 KB free on its 792 KB volume and its archive failed to
roll a segment (`could not lay down its table`, errno 28) several times a
minute. The station now logs what its volume holds (`storage /idx: ...` a
minute after start and every ten minutes, with the archive's directory by
kind of file), and that line found it at once: segments 363 KB (inside the
384 KB budget), gossip 3 KB, and the per-type tails (`t/NN.idx`) 202 KB --
51,000 entries for 6,400 records. Three faults, each now fixed:

- The tails were trimmed after eviction by writing a copy beside them, which
  needs free space, so on the volume that filled it failed every time. They
  are trimmed in place now (live entries moved down, the file cut short),
  also when the archive opens.
- The trim dropped only a dead prefix, the tails being meant to be
  ascending; these were not, and the prefix was empty. Every entry outside
  the live range goes now, wherever it is; a tail that cannot be read whole
  (one was: the full volume had damaged it) is removed, being derived.
- Gossip's 256 KB budget was logged and never applied (the buckets' own cap
  allowed 512 KB), and beside a 384 KB archive it could not have fitted a
  792 KB volume anyway. It is enforced per bucket now, an ordinary station's
  gossip takes at most a fifth of its volume (158 KB on a C3), oversized
  buckets are trimmed at open, and the trim runs BEFORE gossip's write probe:
  on a full volume the probe fails ("Permission denied") and the store never
  opened to make room.

Removing the damaged tail exposed the lost clusters behind it, and the
existing rescue (above) did the rest on the next boot: 44 mail records kept,
`/idx` formatted, 676 KB free.

### Filled again, by clusters (2026-11-14)

Three days later X3VGAZ was at 0 KB free again, with the archive at 382 KB of
its 633 KB budget and the files adding up to 531 KB: 260 KB of the volume was
in no file's byte size. A FAT file takes whole 4 KB clusters, and gossip's 64
bucket files held 9 KB of rows in 256 KB of clusters. Every budget counted
bytes, so none of them saw it. Fixed in four places:

- **Gossip** uses 8 buckets on a volume under 4 MB (64 KB at most, rows and
  clusters alike). 8 divides 64, so rows in buckets 0-7 keep their place;
  buckets 8-63 are dropped at open (soft state, relearned).
- **The archive** keeps an eighth of its volume free (64 KB to 4 MB), dropping
  its oldest segment as it would over budget, carrying only declared mail
  (`volume short of room` in the log). Whatever else fills the volume, the
  archive gives the room back, so a segment can always roll.
- **The file store** bills strangers' files in clusters on `/idx`, and holds
  its reserve to a sixteenth of the volume, under the archive's floor: with
  128 KB on a 792 KB volume no file ever fitted.
- **The `storage /idx` report** counts clusters, so its parts add up to what
  the volume says is used.

The log was already bounded: `cur.txt` rotates to `prev.txt` at 64 KB.

### Lost clusters found at run time, not only at boot (2026-11-14)

Flashing X3VGAZ while the old image wrote to its full volume left the
archive's segments out of the directory with their clusters still taken. That
boot ran on: the report said `0K free` with 204 KB in files, and only the next
reset's check formatted it (`792 KB of 792 used, files hold 220 KB`). The
missed boot's own check left no trace (it logged only when it acted, and the
capture began 0.6 s in), so:

- **The boot check logs its numbers every boot**, `storage: N KB of M free`
  or `storage: U KB of M used, files hold F KB`.
- **The 10-minute `storage /idx` report runs the same test**
  (`idx_lost_space`: free under 1/16, used more than files + 1/4). Seen on two
  reports running, `idx_task` closes the archive, sets an RTC mark and
  restarts; the next boot formats on the mark whatever its own check says,
  keeping the mail. Twice, because a file being written holds clusters before
  its size reaches the disk. Not a format at run time: gossip, the file store
  and the log hold files open on `/idx`.

Not yet seen on a board. The test planned: a crafted image (the partition
read off the board, wear levelling stripped, segments' entries deleted and
free clusters marked end-of-chain, re-wrapped) with 56 KB free at boot, so
the boot check passes and the station's own writes take it under.

### httpd's stack and the Reticulum announce (2026-11-14)

With room on the volume again, the conformance suite ran past file storage on
X3VGAZ for the first time and the board rebooted: `Stack protection fault`
in `httpd`, in tweetnacl's Ed25519 `scalarmult`. Every wire a page sends goes
out on every bearer from `api_send_wire`, on httpd's task (6 KB on a C3), and
the Reticulum copy is a signed announce: the signature did not fit on top of
the web chat's frames. `xprsrns_send` also slept there for its pacing slot
(1.1 s a wire). It now goes through `xprsrns_send_later`: the wire is copied
into an 8-slot ring (allocated per wire while it waits; a standing 2 KB ring took the heap under its floor with Bluetooth up) and the uplink's own task (8 KB) signs and sends one per
pacing slot, from `rns_tcp`'s idle hook (after every read, at least once a
second). A wire with no free slot is counted as `paced`. A burst of five sends
from a page aired all five; the suite ran through with no reset.

The same runs found the Bluetooth step-back's restart guard short: a 9 KB
block was free, the controller took it, failed a 272 B allocation with 1.5 KB
left in pieces and asserted in ROM (interrupt watchdog reset). The controller
takes about 28 KB in all (41,888 B free before, 13,912 after), so a restart
now also needs 36 KB free (`XPRSBLE_RESTART_FREE`), and both numbers are
logged on the way up.

## The internet WiFi: anyone may add a network, only the station's own screen may remove one

The hotspot page's menu (top right) opens **Settings**, with the internet
WiFi: the network, the remembered ones, a **Search** for networks in range
(`POST`/`GET /api/wifi/scan`: asked on the HTTP task, run on `idx_task` as a
non-blocking scan, 12 strongest kept) and a join form (`GET` and
`POST /api/wifi`, `xprs_api.c`; the state in `xprs_app.c`, "Remembered
networks"). Stats and Station moved into the same menu; the tab row is Chat,
Traffic and Devices. A search left the station on its LAN: 60 of 60 pings
answered across one. Anybody who can open the page may ask the station to join a
network. This is deliberately not owner-only: a station whose router
changed is fixed by whoever is standing next to it.

- **A network is remembered by working, and only by working.** Every
  network that gives the station an address goes on a list in NVS
  (`xprswifi`/`known`, up to ten, most recently working first). A join
  that fails is not written anywhere, from the page, from an owner's
  `cmd:set` or from the screen: the handlers set `s_ssid`/`s_pass` and arm
  the join, and only `wk_tick`, on the address, writes the `ssid`/`pass`
  settings and the list. The station goes back to the network it was on
  (the `s_wjoin` revert, shared with `cmd:set`); with none to go back to it
  drops the failed name and walks the remembered ones. The WiFi driver's
  own copy is off (`WIFI_STORAGE_RAM`), or every `set_config`, a wrong
  password included, would sit in `nvs.net80211`. An owner's `ssid:` sent
  on its own (the two-packet case) waits in `s_wset_ssid` for its `pass:`
  and the station stays on its network meanwhile.
- **Nobody removes a network from afar.** There is no delete on the page or
  over the air, so a visitor or a distant owner can add a way out but
  cannot take one away. The one exception is the person holding the
  station: the T-Deck's WiFi screen has **Forget** (`wk_forget`, on
  `idx_task`). When the list is full the network that worked longest ago
  makes room.
- **Reused when reachable.** Three failed tries on the current network and
  the next remembered one is tried; once every one has had its turn, the
  round starts again five minutes later, because each try is a scan that
  pulls the hotspot off its channel (see "Reconnecting is a scan").
- **Internet beats no internet, but a LAN is not a fault.** A network that
  has reached 1.1.1.1 (`inet_probe_task`) is marked. Up for ten minutes
  with no internet on a network that never had any, the station moves to a
  remembered one that did. A network that has had internet keeps its place
  through an outage, and with nothing better known the station stays where
  it is: a LAN with no way out is the whole job in some places.
- **The handler only parks.** `POST /api/wifi` checks the name and password
  (`xsetup_check`) and leaves them for `idx_task`, which owns `s_ssid`,
  `s_pass` and the join; the page polls `GET /api/wifi` for the verdict.
  Passwords are never sent back.
- The page keeps the form out of the ten-second Station redraw: rebuilding
  it closed a phone's keyboard and moved the fields under the finger.

### The WiFi screen on a board with a keyboard

On the T-Deck (any board with `raw_key`) the Settings row **WiFi / LAN**
shows the network it is on and opens a WiFi screen instead of toggling:
the on/off switch, **Search for networks**, the remembered networks with
**Connect** and **Forget**, and for a network found in range a password
entry (masked, the last character shown). Boards without a keyboard keep
the toggle and use the hotspot page.

- **The UI task decides nothing about the radio.** Join, connect-by-name and
  forget go through `wifi_park()`, the hotspot page's own slot, taken under
  `s_wweb_mux` and drained by `wk_tick` on `idx_task`. The verdict comes
  back in `s_wweb_state`/`s_wweb_why`, which the screen and the page both
  read. The screen's state is one heap block, PSRAM first, taken the first
  time it opens: 8 bytes of internal `.bss` in all.
- **The typed password does not linger.** It is wiped on Join, Back, Esc,
  leaving the panel and the screen going to sleep. While it is being typed
  every key is the password's, capitals and digits included; Ctrl-S
  (0x13) still takes a screenshot from the console.
- **Pressing the screen from a script.** The console line `tap X Y` drives
  one touch through `xui_touch_inject()`: the pointer reads pressed for two
  polls and released on the third, and LVGL's hit test and the event ring
  do the rest, exactly as for a finger. Serial only; a tap over HTTP would
  let anybody on the LAN drive the station.

Tested on the T-Deck X3HW9U, 2026-10-14, by `tap`, keys and screenshots:
search found 9 networks; Forget took the only remembered network off the
list and the station off the LAN; a wrong password answered "Failed: wrong
password. Nothing was saved." with `cfg get ssid` empty; the right one
answered "Connected, saved", and after a restart the station was back on
it 5 s into the boot with LoRa still in `both`. A hotspot-page join to a
name that does not exist answered "no network by that name", and the
station stayed on its network with nothing added.

The owner's path over Bluetooth, the same day: with the T-Deck's only network
forgotten on its screen (so off the LAN, and BLE the one way in), the C61's
Firmwares app found it as the owner's station without a claim (it had been
given its owner by cable), and sent the network sealed over a BLE5 advert
("cmd:set parked from ble"). A wrong password answered 500 `wrong password`
and left `ssid` and `pass` empty; the right one answered `200 wifi:up`, and
the network was back on the station's list and screen.

Tested on the T-Deck from the C61's browser, 2026-10-12: a name that does not
exist answered "Could not join: no network by that name" in about 18 s and
the station was back on its network; with `cfg set ssid` pointed at a
missing network and a restart, three tries, then the remembered network,
up 26 s after boot.

### The chat page must not starve the archive's writer

The page polls the archive every three seconds, and a query holds the
store's lock for its whole length. Asked for "the newest 200 of message,
reaction and status" it fell back to the range walk, which read every one of
~1,000 records to find 55; meanwhile the writer woke, found writes paused,
and skipped its turn. Its 32-entry queue filled, 8 of 10 test messages were
dropped, and what was still queued was lost at the next reset (2026-10-12,
T-Deck: "held" 1,014 before a reset, 999 after, and the chat that was there
was gone). Three changes, each measured on the device:

- a newest-first query over up to four types reads their tail files and
  merges them (`xi_query_recent_types`), the cost of the single-type query;
- the writer waits out a pause instead of skipping two seconds, and ending a
  pause wakes it;
- the page asks for 200 once and the newest 40 after.

After: 10 of 10 and 3 of 3 stored with the page open, and all of them still
there after a hard reset a minute later.

**Who the page is.** A visitor's callsign is `X1` (a person, XPRS.md
section 3); the page used to make it `X3`, the class of the station serving
it. The firmware's key check (`xauth_call_matches_npub`) never read the
class digit, so nothing else changed.

## Standing alerts (XPRS.md 25.3)

An alert is a warning or a notice that a station keeps giving to whoever
arrives. On the wire it is nothing new: a `t:warning` or `t:info` with
`scope:local` and `until:`, withdrawn by naming it with the same `until:`.
The owner posts it from the Alerts wapp standing next to the station; the
station hears it like any packet and archives it like any packet.

**No store of its own.** The first design kept up to four alerts in an NVS
blob. That duplicated the archive, which already keeps every warning and
notice heard, with a tail index per type so "the newest warnings" is one
short read. What the station keeps beside the archive is only what the
archive cannot answer:

- `s_alrt`: the ids standing now, at most four. Rebuilt on idx_task when a
  warning or notice has just been archived, when the policy changes, and
  every ten minutes (which is how an alert past its `until:` is dropped
  without a timer).
- `s_alrt_given`: which callsigns have had which, as a hash and four ids.
  16 rows without PSRAM, 128 in PSRAM. RAM only: after a restart everybody
  is given each alert once more, which 25.3 allows.

**On a sighting.** `seen_note` checks, for a packet heard directly (no
`via:`) on a local bearer, whether that callsign has had every id in
`s_alrt`; that is a hash and a few compares. If not, it parks the callsign
in one slot. idx_task then re-reads the archive (the newest 12 local
warnings and notices), drops the withdrawn ones and the ones past `until:`
(only when the clock is trusted), checks each signature (an owner's key, or
under `alerts:open` the key learned from the author's `t:identity`), and
re-airs what the caller has not had, with `via:` naming the station, 1.5 s
apart, on the bearer it was heard on. LoRa and Reticulum sightings give
nothing: they are not the room the alert is about.

**Three things the bench showed** (X3HW9U, 2026-10-14):

- The index numbers a record when it is accepted and its writer task puts
  it on the volume seconds later. A rescan run straight after the add found
  nothing, and the alert sat archived and verified with `standing=0`. The
  rescan now waits 10 s after the last warning or notice archived.
- A copy of the alert came back over LAN with `via:` naming this station.
  The archive keeps it beside the original under the same section 5 id, so
  one alert counted as two, and then the copy (newest) stood in for the
  original, its re-air was refused as a loop and nobody was given anything.
  The scan reads only rows without `via:`, which are what was said to the
  station directly, and an id is picked once.
- Under `alerts:open` a visitor is verified with the key from their
  `t:identity`. A desktop that announces a licensed callsign (KO6JZI) and
  posts under its key-derived one (X16JK8) had no key under that name; a
  derived callsign is now matched against every key held, by arithmetic.

**Kept past the spool.** Eviction used to carry mail only, so on internal
flash (about 28k records) a six-month alert would have gone with the next
segment. `xi_is_alert` makes a local warning or notice with `until:` class
2, carried like custody mail, and its withdrawal too, since a withdrawal
lost before its alert would bring the alert back. Expiry stays the existing
`until && now && now > until`, so a station with no clock keeps both until
they are withdrawn. Host test: `test_standing_alerts_are_carried`.

**Policy.** `alerts:owner|open` is the fifth 11.9 key: in the `q:policy`
answer, settable by the owner with `cmd:set alerts:open`, and by cable with
`cfg set alerts open`. `cfg alerts` lists what stands.

Static RAM: T-Deck +152 B internal, C3 +496 B (the 16-row ring and the
config slot).

## Heap is the binding constraint -- check it first

Every mysterious failure on this board so far has been heap. The symptoms do not
look like memory:

| What you see | What it actually is |
|---|---|
| `wifi:m f null` repeating | the driver cannot allocate its keepalive frame |
| ping fails while the log says the station is associated | lwip has no buffers |
| HTTP accepts TCP and never answers | the handler's 2-3 KB response `malloc` fails |
| `APRS-IS iGate init failed: ESP_FAIL` at boot | nothing left to start it with |
| a reboot every ~14 s | a task stack overflowed |
| `esp_now_send` returns `ESP_ERR_ESPNOW_NO_MEM` for every packet | the driver cannot get a send buffer |
| `BLE_INIT: Malloc failed` + `ext_adv_set_data rc=519` | the same, on the other radio |
| the station beacons never, answers nothing, and otherwise looks fine | a task never started -- see below |
| a debug/rare path silently does nothing (a screenshot dump emitting zero slices) | its one-shot `malloc` outgrew the heap and the `if (buf)` skips the whole feature |

**Create the big task stacks first.** `relay_task` asks for 8 KB in one piece.
It used to be created from `on_sync()`, which runs after WiFi, NimBLE, the SD
card, the HTTP server and the Reticulum hub have each taken their share: 15,308
bytes free but the largest block only **7,680**, so `xTaskCreatePinnedToCore`
returned `pdFAIL` and the station ran on with no beacons, no service
announcements, no `cmd:history` replay and no section 23.7 clock, while every other
task carried on and the heartbeat looked healthy. One `ESP_LOGE` at boot was the
entire evidence, and it scrolled past.

It is now claimed at the top of `app_main()`, where the heap is untouched
(172 KB in one block), and blocks on a flag until `on_sync()` releases it. The
heartbeat prints `relay=<loops>` so a task that stops is visible without
reading a boot log. **Check the return of every `xTaskCreate`, and prefer
claiming a large stack early over hoping it fits later.**

Measured heap by boot stage on the T-Dongle-S3 (`heap_mark()` in `main.c`), which
is how the above was found and the first thing to re-run when it recurs.

**Numbers in this file drift with the feature set, so they carry a date and a
configuration.** A table with no provenance is what let a whole `sdkconfig`
block go missing unnoticed for months -- see below.

*2026-08-21, LVGL pool 16 KB, hub link off, `CONFIG_SDCARD_MAX_FILES=3`:*

| after | free | largest block |
|---|---|---|
| boot | 208,208 | 139,264 |
| `nimble_port_init` | 141,724 | 77,824 |
| `igate_start` (WiFi STA + lwip) | 135,564 | 73,728 |
| `api_start` (httpd) | 73,140 -> 68,844 | 31,744 |
| BLE host + `gatt_mesh` | 62,804 | 31,744 |
| `sdcard_init` | 23,968 | 9,728 |
| the three XPRS bearers | ~8,200 | 3,584 |
| steady state, associated | **14,304** | 4,096 |

*Superseded (kept because the deltas are still the lesson): an earlier build
booted with 234,244 free and reached `api_start` with 39,792. The costs, not the
totals, are what carries over.*

WiFi (62 KB), NimBLE (47 KB) and the SD card (32 KB) are the three that matter;
everything else is noise beside them. Steady state after association is around
14 KB, so **there is no room for a new 8 KB anything** -- take it at boot or
reclaim first (`sdkconfig` buffer counts) and measure again.

Note the order in that table. `api_start` and the BLE host now come BEFORE the
card and the bearers, and that is not tidiness -- see "The boot order is the
allocator" below.

The whole cycle repeated on the M5Stack Core the day it grew an archive, and
the same medicine worked: `xprsidx_wr`'s 8 KB start became a coin toss at
~29 KB free, so the index task moved to the top of `app_main` (heap still one
172 KB block) with its create checked and logged; LVGL's pool was sized from
`lv_mem_monitor()` (~20 KB used on a 320x240 table-and-chart dashboard, pool
36 KB) instead of guessed; the draw buffer went from a fifth to an eighth of
the screen; and `max_files` came back DOWN after being raised "to be safe" --
each open `FILE` is a 4 KB sector cache, so raising it to 12 had offered the
heap a 48 KB hole. Steady-state free heap went 29 KB -> 57 KB. A rarely-used
debug path (the serial frame dump) had also grown a 41 KB `malloc` nobody
re-measured; it failed silently the day the archive moved in. Anything that
must not die quietly encodes in small static chunks instead of allocating
the whole answer.

A queue is heap too. `XPRSNOW_RX_QUEUE` was widened from 4 to 16 to stop
drops -- 264 bytes an entry, so four kilobytes out of the eight the board had --
and ESP-NOW then refused every transmission for want of a buffer while the drop
counter it was widened to protect sat at zero throughout.

BLE is the reason there is nothing left. Measured on the T-Dongle:

```
heap after nostr init:   164,516
heap after WiFi AP/STA:  120,848
heap after httpd start:  103,928
heap after BLE init:      11,432   <- NimBLE and the controller take ~90 KB
```

Eleven kilobytes is what the whole rest of the firmware had to live in, and any
task stack added to it took the station off the air -- 117 of 117 pings answered
became 1 of 86 by adding two background tasks.

**Where the 90 KB was hiding.** The defaults are sized for a busy central, not
for a station that advertises, scans and holds at most one connection:

| Setting | Was | Now | Frees |
|---|---|---|---|
| `BT_NIMBLE_MSYS_2_BLOCK_COUNT` | 24 x 320 B | 8 | ~5 KB |
| `BT_NIMBLE_TRANSPORT_ACL_FROM_LL_COUNT` | 24 x 255 B | 8 | ~4 KB |
| `BT_NIMBLE_HOST_TASK_STACK_SIZE` | 8192 | 5120 | 3 KB |
| `BT_CTRL_BLE_MAX_ACT` | 6 | 3 | |
| `BT_CTRL_SCAN_DUPL_CACHE_SIZE` | 100 | 20 | |
| `BT_NIMBLE_ROLE_CENTRAL` | on | off (we never dial out) | |

Free heap after BLE init went **11,432 -> 29,408**, largest block 7,680 -> 21,504.
With that, reachability is 137/137, the iGate connects for the first time, and
every HTTP endpoint answers including the SD-backed ones.

### The reclaim went missing, and nothing said so

Two years of this page had the table above, and the day the dongle grew an
updater the board would not answer HTTP at all. The updater was blamed first
(it had put a signature check on the receive task, which was a real bug and
is fixed), but the numbers did not add up: the pre-updater build was only
2,912 bytes of static RAM better off, and that cannot be the difference
between a working HTTP server and none.

`sdkconfig.defaults` was missing every line of the reclaim. The host task
stack was 8192 -- the "was" column. `MSYS_2_BLOCK_COUNT` and
`TRANSPORT_ACL_FROM_LL_COUNT` were absent, so the build had 24 of each. The
settings were lost somewhere in a repo move, no test covers a Kconfig value,
and the board ran for months on the margin they used to provide, which is
why 2,912 bytes was enough to end it.

What that looked like, and why it is worth recognising on sight: the station
kept gossiping perfectly over ESP-NOW and BLE while being completely
unreachable on the LAN. From the air it looked healthy. WiFi associated and
dropped every few seconds (`reason: 15`, the four-way handshake timing out),
`xprslan` logged `sendto failed: errno 12`, and the minimum-ever free heap
sat at **64 bytes**.

Measured on the T-Dongle-S3, boot to steady state:

| | before | after |
|---|---|---|
| free heap, steady | 2,788 | 11,116 |
| minimum ever | 64 | 1,264 |
| largest block | 960 | 3,584 |
| `/api/diag` | accepts TCP, never answers | answers |

Four changes got that back, in order of how much they returned:

1. **The reclaim table above, restored.** It was measured on this board and
   it still holds.
2. **`api_start()` moved ahead of BLE mesh, the SD card and the bearers.**
   Its 5 KB task stack is heap like any other. Asked for last it saw 5,312
   bytes free and a 2,816-byte largest block and `httpd_start()` failed;
   asked for before the three hogs it sees one 31 KB block. Nothing can
   arrive in the gap -- WiFi has no address for another second.
3. **One response buffer, claimed at boot and shared.** Every handler used
   to `malloc` its own 2 KB per request, at the exact moment in the board's
   life when 2 KB contiguous does not exist. `esp_http_server` runs handlers
   on a single task, so one buffer is enough, and if it cannot be had the
   server does not start -- an honestly missing server beats one that
   accepts connections and says nothing.
4. **lwip's TCP windows, 5,744 -> 2,880 each.** `rns_tcp_start()` opens one
   socket to one hub with a 4 KB task stack and cost 12,676 bytes; the other
   8.7 KB was that socket's two windows.

And the LVGL pool went 32 KB -> 16 KB, but only after `lv_mem_monitor()` was
added to `xprs_ui_mini` and reported 26% of 32 KB used, steady across all
three views. The M5Stack's 320x240 dashboard uses ~20 KB and a trim to 24 KB
there caused a 70-second reboot loop. Per board, per screen, measured every
time -- the number is not portable and neither is the confidence.

**The lesson that generalises:** a heap this tight has no alarm. It has a
minimum-ever counter, and nothing reads it until something breaks. The
`alive` line prints `min=` for exactly this reason; a board whose minimum
has three digits is already broken and has not noticed.

**The file that matters is `esp32/sdkconfig.tdongle_s3`**, not
`boards/sdkconfig.tdongle_s3`. The board fragment is a defaults seed; PlatformIO
maintains the generated one at the project root and that is what the build uses.
The fragment had asked for `MSYS_1=6` and no central role for who knows how
long, and the build had 12 and central enabled.

### Nothing here fails loudly

Four times now the station has been taken off the air by something that
returned an error nobody read, and every time it kept running and kept looking
healthy:

| what failed | how it presented |
|---|---|
| `xTaskCreate` could not get 8 KB | no beacons, no announcements, no clock -- everything else fine |
| `st7789_flush`'s return was discarded by the board's `display_flush` | a panel that never received a byte looked identical to one that did: LVGL renders, the flush callback runs, the UART framedump is **perfect**, and the glass stays dark with nothing in the log |
| `esp_get_free_heap_size()` on a board with PSRAM | the heap-floor alarm can never fire again, because free is permanently ~8 MB -- see "PSRAM does not mean more memory" |
| `httpd_start` could not get 5,120 in one piece | served nothing on the LAN while gossiping happily over ESP-NOW and BLE |
| `nimble_port_freertos_init` could not get 5,120 either | BLE never came up, so `relay_task` (which waits on `on_sync()`) stayed parked forever, taking the OTA self-test and the `cmd:update` answer with it |
| a block of `sdkconfig.defaults` vanished in a repo move | nothing at all, for months, until 2,912 bytes of new static RAM ended it |

The rule generalises past `xTaskCreate`: **anything that allocates can fail
here, and eventually will. Check it, and keep checking after boot** -- three of
those four were still true an hour later, and only one of them was visible in a
boot log anybody was reading.

The evidence for the BLE one had been printing all along. The heartbeat says
`relay=<loops>` precisely so a parked task is visible, and it had been sitting
at `relay=0` for a long time. **A number in a log line is not an alarm.**

So `common/xprs_health/` keeps a register of what a board is supposed to have,
declared *before* anything starts -- a part registered only when it succeeds can
never be reported missing -- and names whatever is absent at `ESP_LOGE`, at the
end of boot and from the heartbeat thereafter. `xh_all_ok()` is also the
verdict the OTA rollback self-test consumes, so "healthy enough to keep this
firmware" and "healthy enough to stop complaining" are one function and cannot
drift apart.

It also turns the tables in this file into a check. `xh_heap_floor()` shouts
when free heap is under what the board is documented to boot with -- the thing
that would have caught the missing `sdkconfig` block on the first boot instead
of months later. It is edge-triggered and runs periodically, because **a
subsystem that stops working does not stop existing**: proved on the bench with
a deliberately over-committed build, where the roster still read `http api+`
while every request went unanswered, and the floor check was the only thing
that said anything (`free=2412 largest=1728, expected at least 4000`). The
handle was valid the whole time. The handlers just could not allocate.

### Register a callback before you start the thing that fires it

`ble_hs_cfg.sync_cb` was assigned at the end of `app_main`, which was harmless
only because the host was started at the end too. Moving the host earlier meant
it synced against an unset callback: BLE came up and `on_sync` never ran. The
controller is ready immediately, so this race always loses -- there is no window
in which "start it, then wire it up" works on this chip.

### A directive asked for is not a directive taken

A line in `sdkconfig.defaults` is a REQUEST. Kconfig may refuse it, and when
it does **nothing says so**: the generated `sdkconfig.<env>` is what builds,
and it simply does not contain what was asked for. This page already records
one instance ("a new line in a board's sdkconfig.defaults is ignored while
`sdkconfig.<env>` exists"). On 2026-10-03 a sweep found five more, across
every board, and two of them had been live for months.

| what was asked | what was built | why Kconfig refused |
|---|---|---|
| `ESP_TASK_WDT_TIMEOUT_S=90`, on **every board** | **5** | `range 1 60` in `esp_system/Kconfig`. Out of range values are discarded, and the companion `ESP_TASK_WDT_PANIC=y` DID apply |
| `# CONFIG_BT_NIMBLE_ENABLED is not set` (T-Deck) | `y` | a member of the `BT_HOST` **choice**; a choice member cannot be negated from a defaults file |
| `CONFIG_XPRS_BEARER_RNS=n` (Heltec V3) | `y` | nothing refused it -- the generated file was simply older than the request, which is the original trap |
| `CONFIG_SDCARD_MAX_FILES=3`, `BT_CTRL_BLE_MAX_ACT=2` (Heltec) | 5, 3 | the same staleness |
| `SPIRAM_IGNORE_NOTFOUND=y` | absent | `depends on !SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`, which the same file sets. The two are mutually exclusive and this page used to prescribe both |
| `ESP_WIFI_STA_DISCONNECTED_PM_ENABLE=n` | `y` | `select`ed by `ESP_COEX_SW_COEXIST_ENABLE`; a `select` cannot be refused from a defaults file |

**The two that mattered.** A panicking five-second task watchdog on boards
whose config said ninety, which is close enough to an Ed25519 verify plus an
NVS commit, or a four-second SF11 frame, to be a real hazard. And a Heltec V3
running the Reticulum bearer that this page had already decided to give up on
that board, with the measurement to justify it -- the feature was given up in
the defaults and never given up in the build. Restoring it returned **9.7 KB
of static RAM** on the board with the least room in the fleet:

| Heltec V3 | before | after |
|---|---|---|
| static RAM (link) | 144,272 | **134,576** |
| free heap, steady | 6,884 | **28,496** |
| largest free block | 4,288 | **25,740** |

That board had been 120 bytes from losing its UI task. It is not any more, and
nothing was traded for it: it is what its own configuration always said.

**So the rule.** `tools/scripts/check_sdkconfig_drift.py` compares every
directive a board asks for against what was built, per board or over all of
them, and exits non-zero on a divergence. A divergence that has been
understood and accepted is recorded next to the request, so the knowledge
lives in the file that makes the request:

```
# drift-ok: CONFIG_SPIRAM_IGNORE_NOTFOUND mutually exclusive with ALLOW_BSS_SEG_EXTERNAL_MEMORY
```

Run it after touching any `sdkconfig.defaults`, and treat a new divergence as
a build failure. Deleting the generated `sdkconfig.<env>` is how a stale one
is fixed, and it is worth doing deliberately now and then: two of the five
above were nothing but staleness.

### The boot order is the allocator

Whoever starts last gets the fragments. This file already says to claim big task
stacks early; extend it, because the two worst cases were not `xTaskCreate` calls
anyone can see in this repo:

- `httpd_start` wants 5,120 bytes in one piece and found 2,816
- `nimble_port_freertos_init` wants 5,120 and found 3,584

Both are library calls that create a task internally with a fixed stack. **If a
component starts a task, its position in `app_main` is a memory decision**, and
the fix in both cases was to move the call ahead of WiFi, the card and the
bearers rather than to trim anything.

**It happened a third time, on the T-Deck, and this time by exactly zero
bytes.** `xprs_api_start()` was the last call in `xapp_run()` -- after WiFi, the
LAN and ESP-NOW bearers, the SX1262 and the index. httpd asks for a 6,144-byte
task stack. Measured internal heap across that boot:

| after | internal free | largest block |
|---|---|---|
| before wifi | 174,824 | 110,592 |
| after wifi | 101,180 | 38,912 |
| at the old call site | **6,459** | **6,144** |

Asked for 6,144 against a largest block of 6,144 and lost, every boot, and the
station served nothing on the LAN while gossiping happily over ESP-NOW -- the
same presentation as the `httpd_start` row above. Hoisted to immediately after
`wifi_up()` it sees a 40,960-byte block. This affects **every board that uses
the shared `xapp_run()`**, not just the one it was found on.

Starting httpd before the interface has an address is safe and deliberate: it
binds a socket, it does not need a route, and `xprs_api_start()` keeps a
POINTER to its config, so the index handle `idx_task` fills in later is picked
up live and a request that beats it gets an honest 404.

### Freeing memory does not fix an over-committed board -- it moves the victim

Halving the LVGL pool handed back 16 KB and made the end-of-boot free number
*worse*. That is not a paradox: `rns_tcp` and `gatt_mesh` had been failing
quietly, and with room to succeed they took theirs. Every reclaim was absorbed
by whatever had been losing before it, and three rounds of this bought nothing.

**Judge by min-ever, and by whether every subsystem actually started -- never by
"free heap went up".**

What ended it was writing the budget down and subtracting:

*T-Dongle-S3, 2026-08-21, everything running:*

| subsystem | cost |
|---|---|
| WiFi + APRS-IS iGate | 55.7 KB |
| NimBLE + controller | 59.3 KB |
| SD card (3 open files) | 32.0 KB |
| Reticulum hub link | 12.7 KB |
| LAN + ESP-NOW bearers | 10.5 KB |
| HTTP server + its response buffer | 11.0 KB |
| LVGL pool | 16.0 KB |

against about 208 KB at boot -- roughly 12 KB more than exists. The answer was
not another reshuffle, it was **giving a feature up**: the hub link is off on
this board (`-DRNS_HUB_LINK` to restore it, and expect to lose something else).
When the arithmetic does not close, stop moving memory and decide what the board
is for.

### The arithmetic that did not close: MeshCore on a board without PSRAM

Written down the way this page asks, and it is the fourth time the answer
was to give a feature up rather than move memory around.

*Heltec V3, 2026-09-20, `lora_mode meshcore`:*

| piece | cost | where it can live |
|---|---|---|
| the bridge's state (`lr_mc_state_t`, small tables) | 7,092 B | PSRAM, if the board has any |
| the `mcwork` task's stack | 6,144 B | internal only: FreeRTOS stacks cannot go in PSRAM |
| what the board had free with the Meshtastic bridge running | ~11.8 KB | |

Thirteen kilobytes against eleven-point-eight. Taken anyway, because the
first version checked the free heap AT CLAIM TIME -- 48 KB, early in the
boot, long before the screen's 8 KB task and the index and the web server
take theirs -- and passed. The board ended the boot with **1,920 bytes
free, largest block 1,536**, the UI task could not start, and it
reboot-looped. A reading of the free heap early in `app_main` cannot
answer "will this fit": whoever starts last gets the fragments, and this
allocation starts early and is charged to everyone after it.

So `meshcore` mode asks the board, not the heap: **no PSRAM, no MeshCore.**
The station says so with the numbers and comes up in its default mode
rather than not at all, and the setting is left alone so a board with room
takes it next time. The T-Deck, which has 8 MB of PSRAM, carries the state
there and only the 6 KB stack internally.

### And the same answer, twice over: both bridges at once

`both` mode (docs/lora.md section 11) serves Meshtastic and MeshCore on one
channel, which means holding both bridges at the same time:

| piece | cost | where it can live |
|---|---|---|
| MeshCore's state (`lr_mc_state_t`) | 7,092 B small / 10,064 B large tables | PSRAM |
| Meshtastic's state (`lr_state_t`) | 6.7 KB small / 9.2 KB large tables | PSRAM |
| the `mcwork` task's stack | 6,144 B | internal only |
| the classifier's decrypt buffer | 255 B | `.bss` |

Nineteen kilobytes and change, against a Heltec V3 that has about 11.8 KB of
internal heap free with ONE bridge running. There is nothing to reshuffle,
so the rule is the board's again and it is the same rule: **no PSRAM, no
`both`.**

**And the gate itself was the bug.** The worker's stack used to be asked for
at the moment a mode was entered -- which on a station switched hours into a
run is 6 KB of contiguous internal heap from a heap that is no longer whole.
A fully loaded T-Deck refused `cfg lora meshcore` for exactly that reason on
2026-10-03, before `both` mode existed. It is claimed in `xprslora_start`
now, from a whole heap and before the UI task takes its eight kilobytes, and
the task parks on a semaphore instead of being created and deleted; entering
a mode costs nothing. That is this page's own rule ("Create the big task
stacks first", "prefer claiming a large stack early over hoping it fits
later") applied to the one task that was breaking it.

With that and the configuration restored above, a fully loaded T-Deck with
Bluetooth up runs `both` mode: min-ever **14,872** against the 4,000 floor,
where plain `meshcore` mode used to sit at 3,728 and `both` could not start
at all.

**And the one number nobody was measuring.** `mcwork` had no
`uxTaskGetStackHighWaterMark` line while the bearer task and `idx_task` both
had one, and two documents disagreed about what it costs -- 3.9 KB here, 3.3
KB in `mc_mesh.h`. It now prints the same line the bearer does, and the
bench says **904 bytes of its 6,144 were never used**: real usage is about
5,240 bytes, MORE than either figure. Nobody should trim that stack, and
anyone who had trusted `mc_mesh.h`'s 3.3 KB would have overflowed it. Both
figures say 3.9 now.

*Measured on the bench, 2026-10-03, and the reason this subsection has
numbers at all:* the first version of `both` mode cost the Heltec V3 **920
bytes** of static DRAM. Its UI task asked for 8 KB, found a largest block of
7,680, fell back to 6 KB and panicked in a loop (`zc:panic,ui`). The thing to
take from it is that the broken build **reported more free heap than the
working one** -- 9,052 bytes against 6,884 -- because the 8 KB task it failed
to create is bigger than the 2 KB it saved by not creating it. This page's rule
is what catches that: judge by min-ever and by whether every subsystem started.

Where the 920 went, and what each fix was worth:

| bytes | what | fix |
|---|---|---|
| 528 | six cached config keys at 88 each | one packed `[both] channel` key, and none at all without PSRAM |
| 255 | the classifier's decrypt scratch | moved into the PSRAM block that only exists when the mode can run |
| 148 | a fourth row in `k_modes` and `s_survey` | `XPRSLORA_MODE_TABLE`: no row on a board that cannot run it |
| 40 | the shared channel and the counters | left alone; measured as affordable |

The Heltec runs at **+120 bytes** over baseline now: 43 minutes up, no UI
warning, no panic, heap flat at 6,884 free. Not `XPRS_PSRAM_BSS` for the
scratch, incidentally -- that attribute "is inert unless
CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY is set", so on the board that
cannot afford the buffer it would still be there. A member of a block that is
never allocated costs nothing.

**And the T-Deck, which did not close either.** A fully loaded T-Deck
(Bluetooth up) has about 22.0 KB of free internal heap against the 22,528
`lr_claim_for` wants for MeshCore's worker, and refuses the mode -- it refuses
plain `meshcore` too on that build, which is how the margin was found. The
A/B: baseline firmware enters `meshcore` with roughly **92 bytes** to spare,
and this feature's remaining 312 bytes is more than that. Per this page, the
answer is not to shave the feature to 92 bytes nor to quietly lower the
reserve: it is to decide what the board is for. Validated with `ble_on = no`
and written down as a gap.

Two details that are this page's rules rather than that mode's:

- **The budget is taken before the radio moves, and it counts BOTH blocks**
  even though only MeshCore's is claimed there. Claiming the Meshtastic
  block early would hand `xprslora_mt_start` a zeroed struct and make its
  "already up" shortcut return a bridge that was never initialised, so the
  cost is budgeted in one place and the block is claimed in the other. A
  station that cannot afford both refuses before the retune rather than
  arriving on a shared channel with one bridge working and one silent.
- **Nothing is freed on the way out.** Both blocks are kept, as
  `meshcore` mode's already was, because a board that can hold them holds
  them and "freeing memory does not fix an over-committed board -- it moves
  the victim".

### A boot-trace delta says what a subsystem cost, not what stopping it returns

The trace shows `heap after hotspot: 30,448`, down from 139,440, so the SoftAP
and its DHCP server and netif look like ~109 KB of recoverable memory. Dropping
to `WIFI_MODE_STA` returns **3,312 bytes** of it (7,628 -> 10,940, measured).
The rest was claimed when the interface was created and a mode change does not
give it back; that would mean tearing the netif down. Do not budget for memory
you have only seen disappear.

### Reconnecting is a scan, and the hotspot pays for it

The station used to answer every `WIFI_EVENT_STA_DISCONNECTED` by sleeping
two seconds and calling `esp_wifi_connect()` again, forever. Two things were
wrong with that, both found on the e-paper board (2026-09-11) when it was
asked to keep its hotspot usable with no LAN in range:

- **Each connect is a scan across all channels**, and this is one radio. With
  the configured network absent the station scanned more or less
  continuously, and the SoftAP kept being pulled off its own channel: the
  heartbeat caught `ch=8` on a board whose AP lives on 1. The hotspot was
  least usable exactly when it was the only way in. Now the first five
  retries are two seconds apart and, while the hotspot is up, the rest are a
  minute apart (five while a phone is on it). Without a hotspot the old
  cadence stays.
- **The two-second wait was a `vTaskDelay` inside the event handler**, which
  runs on the default event loop, so every other WiFi and IP event waited
  behind it. It is an `esp_timer` now. Never sleep in an event handler.

The same change clears the stored address on a real disconnect, so the
screen and `/api/status` stop showing an address the station no longer has.

### The time zone is plain HTTP, and it costs a kilobyte of stack

`common/xprs_tz` asks worldtimeapi.org, then ip-api.com, which zone the
station is in (2026-09-11). It is a GET on a raw lwip socket, not
`esp_http_client`: the client registers its TLS transport whenever HTTPS is
configured, and these boards trimmed TLS out on purpose (see the mbedTLS
blocks in the sdkconfig files). It runs on the `inet` task, which already
holds the internet probe, so there is no new task. The answer is read into
one static 1 KB buffer, never the stack and never a malloc.

Measured, not guessed: at 3 KB the `inet` task had **320 bytes** left after
the first lookup (`getaddrinfo` and the socket calls). It is 4 KB now, with
1,344 left.

### A new REQUIRES needs the project reconfigured by hand

The same applies to a new file in a component's SRCS (`xprs_setup.c`,
`xprsseal.c`, 2026-09-11): the cached graph does not know the object, and the
incremental build fails at the link with `undefined reference to
xsetup_lines` rather than at the compile with a missing header. Same cure.

Adding a component to a shared component's REQUIRES (`xprs_tz` to
`xprs_app`, `xprs_station` to `xprs_ui_paper`) broke every incremental build
with `fatal error: xprs_tz.h: No such file or directory`, although the
symlinks were in place: PlatformIO kept the component graph from its last
CMake run. `touch CMakeLists.txt` in the project, then build. A fresh
checkout is not affected, which is exactly why this surprises the one person
who changed the REQUIRES.

### Defaults are sized for a JSON request, not for bulk over flash

`httpd_config_t.recv_wait_timeout` is five seconds. A firmware push is over a
megabyte arriving while the same task erases flash -- and an erase stops the
cache for **both** cores. Two pushes died mid-transfer with `recv=-3` at 44 KB
and 403 KB while every `esp_ota_write` returned `ESP_OK`, which reads as a
storage fault and is a socket one. Both boards now use 30 s.

The same shape appears wherever a default assumes a small, quick transaction:
check it before blaming the thing that looks broken.

### "Quiesce" means hand resources back, not pause writes

The first version of `ota_quiesce()` paused the index writer and nothing else,
so a 1.4 MB transfer competed with the hub link, ESP-NOW and the bearers for
lwip buffers; the window shut and never reopened. Standing the station down --
`rns_tcp_pause()` giving up its socket and both TCP windows, `xprsnow_stop()`
its queues -- is what made the transfer complete, in 34 seconds. Resume on the
failure path too: a refused image must not cost the station its radios.

### A component that spawns a task must be asked before it dies

`xprsindex_open()` creates the store's writer task and hands it the store
pointer. `xprsindex_close()` freed that pointer -- and for months nothing
noticed, because nothing ever closed a store on a running board. The day the
M5Stack gained "Wipe archive" (close, delete the files, reopen), the first
wipe was a PANIC: the writer woke on its 2 s drain timer and walked freed
memory.

The rule: **any close/deinit of a struct that a task holds needs a shutdown
handshake, not a free.** The store now does it in three lines each side --
`close()` raises `st->closing` and waits; the writer task checks the flag at
the top of every drain cycle, marks `st->writer_gone`, and `vTaskDelete(NULL)`s
itself; only then does `close()` free. The wait is bounded (three drain
periods) so a wedged writer cannot hang the caller forever.

Two things made this cheap to find instead of a mystery:

- **The rotating log said PANIC in its first line.** `/log.txt` (and
  `/api/log`) begin every boot with the reset reason, and the heartbeat
  showed the exact second the wipe ran. One curl, no serial, no guessing --
  this is what the log was built for, and it paid for itself on its third
  day.
- The wipe runs on `idx_task`, the one task allowed near the storage, so the
  failure was a clean use-after-free rather than the FatFs cross-task
  corruption of the section above -- one bug, not two.

And an operator's note for the scripted kind: the serial debug keys
(`U`/`D`/`K` on the Settings panel) keep their focus and selection between
test sessions. Two "identical" key sequences an hour apart landed on
different rows -- one of them on Restart. Back out to a known state (send
more `U`s than the list has rows) before navigating by count, or use the
purpose-made key (`W` = wipe) instead of driving the menu.

### The T-Deck at its floor again (X3SEP2, 2026-12-02)

`heap_mark()` at each step of `xapp_run` showed the internal heap at **1,088 bytes**
after boot (largest 832), BLE failing `Malloc failed` and the archive writer never
starting. Three things were taking it, none of them needed:

| what | internal | now |
|---|---|---|
| the script host spike (`xs_start` in `models/tdeck/.../main.c`) | 12 KB stack | built only with `-DTDECK_SCRIPT_SPIKE=1` |
| MeshCore's parked worker in `meshtastic` mode | 6 KB stack | claimed only when the mode bridges MeshCore |
| `s_lora` / `s_qos` (`xb_t`, `xq_t`) | 9.4 KB | `xprs_big_calloc`, PSRAM (the ISR only sets a flag) |

After: 30,392 free after boot, about 25,000 steady with min-ever 6,744 and the largest
block 16,384; the archive writer's 8 KB stack is reserved in `.bss` (`xprsindex.c`).
Still open: one 16,717-byte internal `calloc` a few seconds after WiFi joins fails
(the size of an mbedTLS record buffer).

### Task stacks are heap, and these are the measured floors

Every stack on this board comes out of the same ~15 KB, so they get trimmed --
and trimming them past what the task actually does turns a memory problem into a
reboot. Measured by overflowing them:

| Task | Floor | What costs the stack |
|---|---|---|
| `xprsidx_wr` | 4096 | FATFS and the SDMMC driver; 3072 overflowed under a burst |
| `xprslan` | 5120 | two SHA-256 derivations per datagram, a BLE re-air and a log line; 4096 overflowed |
| `aprsis` | 6144 | line parsing, DNS, socket; 4096 overflowed |
| `rns_tcp` | 8192 | the Reticulum hub socket, and since the station fetches its own firmware (`common/xprs_fwfetch`) the streamed resource receiver, the OTA write and a log line on the same stack. The C3 ran it at 6144 before that; the 8192 is the default every other board uses |
| `heartbeat` | 3072 | `ESP_LOG` with ten arguments is almost all of it; 2048 overflowed |
| `mcwork` | 6144 | one Ed25519 verification. `-fstack-usage` put the verify frame at 3.9 KB (2.7 KB for the verify, 0.7 KB for the point addition under it, the rest SHA-512 and the bridge); the RUNTIME high-water on the bench, 2026-10-03, says only **904 bytes of the 6,144 are ever spare**, so the whole pass costs about 5,240. Do not trim it |

**A task's stack is the reason a bridge has a task at all.** MeshCore signs
its adverts, so reading one is an Ed25519 verification, and verifying it
where it arrives would put 3.9 KB on `xprslan` -- which has about two
kilobytes spare over the 5120 above. The bridge is therefore split in two
(`mc_mesh.h`): `mc_mesh_tick` on the bearer task does queueing and airing
and no arithmetic at all, `mc_mesh_work` on `mcwork` (core 1) does every
signature, key exchange and derived key, and the receive path parks a
payload rather than opening it. Measure before choosing a task:

```sh
xtensa-esp32s3-elf-gcc -c -Os -fstack-usage -I... file.c -o /tmp/f.o
sort -t$'\t' -k2 -rn /tmp/f.su | head
```

The same measurement is what says a Meshtastic DM is fine where it is: its
X25519 is 960 bytes and `mt_pki_decrypt` 112, so 1.4 KB on a task with two
to spare, which is why that bridge never needed a task of its own.

**`ESP_LOG` is the most stack-hungry thing a small task does.** A diagnostic
that crashes the board is worse than no diagnostic, and this one did, twice.

A stack overflow here presents as a **reboot loop of a few tens of seconds** --
which from the network looks exactly like a station that answers, then stops,
then answers again. Check the console for `***ERROR*** A stack overflow in task`
before believing anything about the network.

## PSRAM does not mean more memory

*T-Deck (N16R8, 8 MB octal PSRAM), measured 2026-08-21 on X3R8XX. Read this
before turning `CONFIG_SPIRAM` on anywhere.*

PSRAM adds eight megabytes of memory that **a task stack, a DMA buffer, or
anything touched while the flash cache is disabled can never live in**. Turning
it on also costs internal RAM. The first attempt on this board found 8 MB, passed
its memory test, and left the station **worse**:

```
esp_psram: Found 8MB PSRAM device / Speed: 80MHz / SPI SRAM memory test OK
xprs: heap before wifi: 8,495,712
E xprs_ui: draw buffer: 4480 bytes refused (free 8348892, largest DMA 64)
           -- the panel stays dark
E xprs:    display init failed - running headless
E xprs_api: API failed to start: ESP_ERR_HTTPD_TASK
```

Eight megabytes free and the panel could not have four kilobytes of it. This is
"freeing memory does not fix an over-committed board" arriving from a new
direction: what matters is not how much memory is free, it is whether the right
**kind** is free, and whether every subsystem actually started.

### The controlled A/B, which is the only honest way to judge this

Same commit, `CONFIG_SPIRAM` the only variable. Internal free heap by stage:

| | PSRAM off | on, cache 32 | on, cache 16 |
|---|---|---|---|
| before wifi | 180,528 | 174,824 | 174,824 |
| after wifi | 133,952 | 73,916 | **101,180** |
| after api | 122,316 | 62,396 | **89,712** |
| after hotspot | 31,116 | 4,272 | **25,580** |
| largest block | 21,504 | 1,920 | **17,408** |
| heap floor | silent | **FIRING** | silent |
| subsystems | all up | **UI + DNS tasks died** | all up |

Final cost: **5,536 bytes of internal RAM for 8,357,432 bytes of external.**
Worth it -- but only with both settings below, and the middle column is what
happens if you miss the second one.

### Two settings that are not optional, and are not obvious

**1. `SPIRAM_USE_CAPS_ALLOC`, not `SPIRAM_USE_MALLOC`.** Buried in
`esp_wifi/Kconfig`:

```
config ESP_WIFI_DYNAMIC_TX_BUFFER
    depends on !SPIRAM_USE_MALLOC
```

Backing ordinary `malloc()` with PSRAM therefore **forces WiFi onto static TX
buffers** -- 16 of them, ~1.6 KB each, claimed up front in internal RAM and never
released. WiFi's internal cost went 46,576 -> 123,804 bytes. `CAPS_ALLOC` makes
PSRAM reachable only through `heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`, which
also means nothing lands there by accident, and
`CONFIG_FATFS_ALLOC_PREFER_EXTRAM` still applies (it depends on either mode), so
the FatFs 4 KB-per-open-file sector caches still move out -- which was the actual
"we had to turn the SD card off for the OTA to fit" complaint.

**2. `ESP_WIFI_CACHE_TX_BUFFER_NUM=16`.** This queue only exists when PSRAM does
(`depends on SPIRAM`) and defaults to **32**, each entry copying an uplayer
packet. That default alone is ~27 KB of internal RAM nobody asked for, and it is
the difference between the middle and right columns above -- at 32 this board
loses its screen. 16 is the Kconfig floor.

Also: `SPIRAM_IGNORE_NOTFOUND=y` *would be* the boot-loop insurance -- without
it, "PSRAM configured but not detected" is a startup panic indistinguishable
from a bad flash -- except that **it cannot be had alongside the `.bss`
migration below**: Kconfig has it `depends on
!SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`. This page prescribed both for months
and no board ever had the first (see "A directive asked for is not a directive
taken"). Moving `.bss` out of DRAM is worth more here than insurance against a
soldered-on chip, so the request is left in the defaults as a record, with a
`drift-ok` line beside it. Keep `SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY` off; this firmware writes flash
(OTA, coredump), which disables the cache on **both** cores. And 80 MHz, not
120: IDF's own help calls octal-at-120 experimental and warns it "will crash
randomly" after a ~20 degree swing.

`models/tdeck/firmware/sdkconfig.defaults` carries every one of these with its
measurement written next to it. Copy that block, not a blog post.

### PSRAM silently disables the heap alarm -- fix the instrument first

`esp_get_free_heap_size()` counts PSRAM. On a board that has it:

- `xh_heap_floor()` can never fire again, because free is permanently ~8 MB.
  That is the check this file calls "the thing that would have caught the
  missing sdkconfig block on the first boot instead of months later".
- the `alive` heartbeat reported `heap=8367348` while the HTTP server and the
  index writer were **both** failing to get a task stack.
- `/api/diag` reported `free` and `min_ever` as totals while `largest` was
  internal -- three numbers about two different memories in one JSON object.

All three now measure `MALLOC_CAP_INTERNAL`, with PSRAM reported separately and
labelled (`heap_mark()` in `xprs_app.c`, `xh_heap_floor()`, the API handlers).
Identical output on a board without PSRAM. **Nothing about the configuration
above was diagnosable until this was fixed** -- every round before it was
guesswork. If you add PSRAM to another board, check its instruments before you
tune anything.

### Recovery, so a bad PSRAM config is not a brick

Octal PSRAM claims GPIO 33-37; check the board's pin map before enabling it (the
T-Deck uses 0,1,2,3,8-13,15-18,38-42,45 -- clear). If the config is wrong the
symptom is a boot loop that looks exactly like a bad flash. On the T-Deck GPIO 0
is the trackball click **and** the boot strapping pin, so holding the trackball
down through a reset drops into ROM download mode, and `platformio.ini` already
pins `--no-stub`, which is what that mode needs.

### The one thing PSRAM is genuinely good for: moving `.bss` out of DRAM

Once PSRAM is on and behaving, its real payoff is not "eight more megabytes of
heap" -- almost nothing may live there. It is that **large CPU-only static
buffers can stop costing internal DRAM.** Measured on X3R8XX, 2026-08-21, this
moved 103,496 bytes and took the internal heap at the tightest point of the
boot from 3,492 bytes (largest block 1,600) to 70,940 (largest 31,744):

1. **LVGL's pool.** LVGL's TLSF heap is a plain array in `.bss`, sized by
   `CONFIG_LV_MEM_SIZE_KILOBYTES` and spent whether the UI uses it or not --
   50,249 B on this board. `CONFIG_LV_MEM_CUSTOM=y` plus
   `common/tinylv_mem/`, a PSRAM-preferring allocator, moves it. The board
   `CMakeLists.txt` `-D`s `LV_MEM_CUSTOM_INCLUDE` / `_ALLOC` / `_FREE` /
   `_REALLOC` at the LVGL component; they are `#ifndef`-guarded in
   `lv_conf_internal.h`, so the managed component is never patched.
2. **Our own big statics.** `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`
   plus `XPRS_PSRAM_BSS` (`common/xprs_common/include/xprs_psram.h`) on
   chat rings, device tables, statistics buckets and table-row scratch.

**What may NOT carry the attribute**, because PSRAM is reached through the
cache and is unreachable whenever the cache is off:

- anything touched from an ISR;
- anything touched by DMA -- the LVGL draw buffer and SPI TX buffers stay
  internal, allocated with `MALLOC_CAP_DMA`;
- anything read or written while flash is being written (NVS, OTA).

The log ring is the judgement call in this tree: it is filled from a `vprintf`
hook, so it was left internal. Six kilobytes is not worth a rare crash.

### Trimming flash does not help a board that is short of DRAM

This is worth stating plainly because it cost a day to learn twice. On the
T-Deck, 171,308 bytes of flash were removed in one session -- LVGL widgets,
the mbedTLS/WPA3 tail, a gzipped hotspot page -- and **the board could not
feel any of it.** Flash sat at 63 %, and had sat at 71 % before. Nothing about
the station changed until the DRAM moved.

Worse, one of those flash trims *crashed the board*. Applied on its own, the
mbedTLS config trim produced, on every boot:

```
W wifi: alloc eb len=752 type=4 fail
Guru Meditation Error: Core 0 panic'ed (LoadProhibited)
  ieee80211_hostap_attach <- wifi_softap_start <- _do_wifi_start
```

Nothing was wrong with the crypto -- secp256k1 still derived the right npub.
The station was living on 3,492 bytes of internal heap with a largest block of
1,600, and any change to the layout was a coin toss on the softAP's 752-byte
beacon allocation. **The same config, re-applied after the DRAM had been
freed, boots clean every time.**

The rule: when a board is that close to the floor, a build that succeeds
proves nothing and a build that crashes is not evidence the change was wrong.
Fix the floor first, then re-run the experiment.

### The FAT descriptor pool: count handles, not subsystems

`CONFIG_SDCARD_MAX_FILES` was 3 on the T-Deck, chosen against a model of "one
handle per subsystem -- its index, its message store and its log". That model is
wrong. **The index alone holds three open by construction:**

| handle | closed only on |
|---|---|
| `xprsindex` `st->active_fp` -- the current `seg_NNN` | a segment roll |
| `xprsindex` `st->tail_fp` -- the current type tail | a type change, or a query |
| `xprs_app` `s_logfile` -- `/idx/log/cur.txt` | 64 KB rotation |

So the pool was full at rest, and every transient open failed. What that looked
like:

```
E (17716) vfs_fat: open: no free file descriptors     <- twice, same millisecond
E (600477) vfs_fat: open: no free file descriptors    <- again, ten minutes in
```

Two at one timestamp is the signature of a single site doing an `r+b` then
`w+b` fallback -- `xi_zone_write`, reached from `xi_sync_card` **while both index
handles are still held**. The 600 s one is `xst_stats_save` on its timer
(`last_stats_save_s` starts at 0, so it first fires at exactly `now_s == 600`).

**The damage was invisible.** `xi_zone_write`, `xst_stats_save`, `xi_decl_save`,
`xi_reg_save` and the eviction carry-forward all return `void` and logged
nothing of their own, so the zone map, the statistics rings, the declared
mailboxes, the regulars list and §36.11 mail retention had *all* stopped
persisting with `vfs_fat`'s line as the only trace. They now log on a failed
open (`XI_LOGE`). If you add a writer to this store, give it a failure line --
a `void` save function that cannot report is how this hid.

Two lessons, and the second is the general one:

1. Size the pool by **counting resident handles**, then add one per concurrent
   transient (`xi_zone_write`, a query's `read_fp`, an HTTP `/api/log` reader).
   Six on the T-Deck.
2. **Price it by measuring, not by reasoning.** Three extra ~4 KB `FIL`s reads
   like 12 KB of internal DRAM, and it is not: `CONFIG_FATFS_ALLOC_PREFER_EXTRAM=y`
   puts them in PSRAM. Measured on X3R8XX, `heap after hotspot` went 70,940 to
   71,100 (unchanged) while PSRAM went 8,263,228 to 8,252,152. On a board with
   no PSRAM the 4 KB is real and internal.
3. **Where the 4 KB is real, give a handle back instead of buying one.** The
   T-Dongle cannot afford a bigger pool -- `CONFIG_SDCARD_MAX_FILES=3` is what
   fits beside WiFi -- and with LFN fixed it hit the same wall the moment its
   opens began to succeed: `zone map /sdcard/xprs/zone.idx not written: Too
   many open files in system`. Two of the store's three handles are only
   CACHES: `read_fp` saves a re-open on the next query and `tail_fp` is
   reopened on the next append of that type. `xi_fopen_pressed()` retries an
   auxiliary open after closing them, so the write that matters wins the
   descriptor and pays one `fopen` later. A cache that cannot be dropped under
   pressure is not a cache.

### Flashing the T-Deck: split the write

The T-Deck talks over the ESP32-S3's native USB-serial-JTAG, and a single
write of a ~1.4 MB image dies part-way through often enough to be a real
hazard:

```
A serial exception error occurred: Could not configure port: (5, 'Input/output error')
```

That leaves an **invalid image**, and with a single `factory` partition there
is nothing to fall back to: the board reboot-loops in the bootloader, which
makes the USB device churn and the next attempt harder. Recovery is
`erase_region` followed by a chunked write.

Use `tools/flash-chunked.sh <port> <image.bin> <offset>`, which writes 256 KB
at a time, each piece its own esptool invocation with its own reset and up to
four retries. The offset is required and comes from the board's
`partitions.csv` (the T-Deck app now starts at `0x20000`, `ota_0`). The script
accepts `0x0` (bootloader) and `0x8000` (partition table) so a board can be
moved to a new layout over the same link, and refuses anything else below
`0x10000`, which is nvs/otadata. Moving a board from the single-`factory`
layout to OTA slots needs all three writes -- bootloader, table, app -- and
an `erase_region 0xF000 0x2000` so stale otadata does not point at a slot
that is not there. A board that did not get the table write keeps its old
layout and reports `"running":"factory"` in `/api/diag`; it cannot take an
OTA until this is done by cable. Also: do not raise the baud on this link -- at 460800 esptool's
`Changing baud rate` step is itself a common failure point.

### A board without Bluetooth must still compile

`CONFIG_BT_ENABLED=n` does not merely disable the radio: ESP-IDF's `bt`
component then registers with an **empty `INCLUDE_DIRS`**, so *no* BLE header
resolves -- not `nimble/nimble_port.h`, and not `esp_bt.h` either, which is why
selecting the tinynimble backend does not rescue it.

XPRS treats BLE as optional at runtime via the board descriptor's `bool ble`
(`xprs_app.h`), but a runtime flag cannot save a build. The guard belongs in
`xprs_bearer_ble/xprsble.c`, which is now `#if CONFIG_BT_ENABLED` with a stub
arm returning `ESP_ERR_NOT_SUPPORTED` / `false` / `0` / `-1`. `xprsble.h`
includes only `<stdint.h>`, `<stdbool.h>` and `"esp_err.h"`, so callers need no
`#ifdef` at all -- `xprsble_is_active()` answering false is already the path they
take. `tinynimble` drops `tn_port_esp.c` under the same condition and keeps the
IDF-free `tn_hci.c`. Cost on the M5Stack: `libxprs_bearer_ble.a` links as
**27 bytes**.

The M5Stack is not merely unconfigured, it is incapable -- the original ESP32
defines `SOC_BLE_SUPPORTED` but **not** `SOC_BLE_50_SUPPORTED`, so it has only
legacy 31-byte advertising and an XPRS frame does not fit.

**None of `models/*/firmware` is in `tools/build.sh`** -- it covers only the
seven `multiboard` targets. That is why m5stack-core stayed broken for ten
hours after a shared component gained a new REQUIRES. Adding the three board
projects to that script is outstanding.

### A board without LoRa need not carry it (2026-11-11)

The Reticulum responder pushed the e-paper image 15.7 KB past its 1.5 MB
OTA slot, and the board has no LoRa radio, yet it linked the SX1262 bearer,
Meshtastic and MeshCore (about 44 KB; `idf_size.py --archives`, printed by
CI's build.yml for every board). `CONFIG_XPRS_LORA=n` builds
`xprslora_stub.c` instead: every function of `xprslora.h`, generated from
its prototypes, doing nothing (never active, nothing available, a start is
`ESP_ERR_NOT_SUPPORTED`). Nothing in `xprs_app` changed: its calls land on
the stubs, and nothing references the mesh code, so the linker leaves it
out. Set in the defaults of every board with `.lora = NULL` (e-paper, C3,
T-Dongle, M5Stack, generic). Growing the OTA slots instead was not an
option: a partition table does not travel over the air.

### Touch, and the three rules it arrived with

The T-Deck's GT911 is polled -- no interrupt -- by LVGL's own indev timer,
which runs inside `xui_update()` on the UI task. That is the same task that
reads the keyboard, so the shared I2C bus, which has no mutex, still has one
reader. Keep it that way: never read the panel or the keys from anywhere else.

What a tap MEANS is decided by the app, not by LVGL. Clickable objects push a
small event (`XUI_EV_ROW 3`, `XUI_EV_BAR 2`, a swipe) into a ring and the app
drains it every tick, translating bar taps and swipes into the same
`XAPP_KEY_*` the trackball produces. No LVGL groups, no focus tree: the app's
`s_panel` / `s_sel[]` / `s_set_focus` stay the single source of truth, and a
board without a panel sees none of it.

Three rules that came out of building it:

1. **The bar is capability-driven, byte-for-byte.** `touch_read == NULL`
   means the M5Stack's legends are emitted by the exact code they always
   were. A touch board's slots name what a tap does. Diff the M5 framedump
   against its baseline after touching the bar code.
2. **Waking is all a sleeping screen's first input does.** Key, trackball or
   touch: it brings the panel back and is then dropped. A blind keypress
   cannot type into the composer or toggle a setting.
3. **"On battery" is a trend, not a voltage.** Six samples a minute apart;
   ≤ −15 mV is discharging, ≥ +15 charging. The screen blanks only when
   discharging, so a bench station never goes dark, and a station fresh off
   the charger keeps its screen for the first minute. That is the
   conservative error, and it is deliberate.

A table row tap never reached the app until 2026-10-14: `table_click_cb`
listened for `LV_EVENT_CLICKED`, and `lv_table` forgets the pressed cell on
`LV_EVENT_RELEASED`, which LVGL sends first, so the handler always read "no
cell". It listens for `LV_EVENT_VALUE_CHANGED` now, which the table sends on
the release while the cell is still known and only when the press was not a
scroll. Found with the console's `tap`; bar taps had always worked.

And the settings bug that every board carried: `ui_render()` excluded panel 6
from the one block that calls `xui_table_select()`, so the highlight never
moved, the table never scrolled, and the selection grew unbounded into
`settings_ok()`'s `default:`. One condition; all boards.

### Bring the panel up early, and give it something to say

The screen used to be the last thing `xapp_run()` started, on the reasoning
that everything it reads already exists by then. That is true and it was
still wrong: `st7789_init` raises the backlight over GRAM it never clears, so
the user got several seconds of undefined pixels and then a finished
dashboard, with nothing in between to say the station was working.

Moving `display_init` + `xui_init` to just before `wifi_up()` costs nothing
and pays twice. Measured on X3R8XX:

| | display last | display before WiFi |
|---|---|---|
| draw buffer | 15 rows (9,600 B) | **30 rows (19,200 B)** |
| splash on screen at | 3,417 ms | **2,437 ms** |

The draw buffer is adaptive -- it takes an eighth of the screen when it can
get one contiguous DMA block and halves down to a floor of eight rows when it
cannot. Early in the boot the heap is still whole, so it gets the full
eighth and every later frame flushes in half as many SPI slices. **Do not
move it ahead of BLE**: the controller wants contiguous internal DRAM, and
the note above about `BLE_INIT: Malloc failed` is what taking it away looks
like.

Three rules that came out of doing it:

1. **A splash that arrives after the boot is decoration; one that arrives
   during it is information.** Give it the real step names -- the sequence
   already has them -- and drain `stdin` for `'S'` while it is up, because
   `ui_task` is what normally answers a framedump request and it does not
   exist yet. Without that there is no way to photograph the splash *during*
   boot, and therefore no way to prove it was ever on screen.
2. **Vectors, not a bitmap.** Ten stroked shapes are 212 bytes of `.rodata`
   and fit any panel; the same mark as 320x240 RGB565 is 153,600 bytes and
   fits exactly one. `lv_line` does not copy its points -- the array has to
   outlive the objects and be freed with them.
3. **Only log what you can measure.** LVGL's pool is a fixed array on a board
   without PSRAM (`lv_mem_monitor` reports it exactly) and PSRAM on a board
   with it (`lv_mem_monitor` is inert). Free PSRAM across the splash's
   lifetime is not a measure of the splash -- the rest of the boot allocates
   tens of kilobytes in that window. Report the real figure where there is
   one and say nothing where there is not.

## Memory budget -- the T-Dongle-S3, which has no PSRAM

`CONFIG_SPIRAM` is **not** set on the T-Dongle, so everything comes out of
internal SRAM, and the app partition is nearly full. (The T-Deck does have it
now -- see the section above, and do not read the numbers here as that board's.)

*Measured 2026-08-21, hub link off:*

| | |
|---|---|
| App slot (`ota_0`/`ota_1`, two of them) | 2,097,152 B each |
| Current app | ~1,446,000 B |
| Free heap when httpd starts | 73,140, largest block 31,744 |
| Free heap at steady state | **14,304**, largest 4,096, min-ever 4,724 |

The two app slots are the OTA layout (XPRS.md 25.8); there is no `factory`
partition. The old single-slot figure of 1,966,080 B with ~105 KB spare no
longer applies, and neither does "~104 KB free after httpd" -- that was
measured when httpd started last, before the boot order changed.

Consequences that have already bitten:

- an 8 KB request-time `malloc()` in an HTTP handler fails outright -- 2-3 KB is
  the realistic ceiling
- the httpd task stack is trimmed to **5120 B** on this board, so a handler that
  puts a couple of 600-byte buffers on the stack can take the server down; build
  responses straight into the response buffer
- SQLite does not fit, which is why `xprs_index` is what it is

### One response buffer, and the day this page was ignored

The rule three sections up -- *one response buffer, claimed at boot and
shared* -- was written for the T-Dongle's own server and never applied to
`common/xprs_api`, which every other board uses. That file had grown eight
private statics: 4,592 bytes of internal DRAM held whether or not anything
ever called the endpoint, plus a `malloc` per request in `/api/coredump`
and two 600-byte buffers on the httpd stack. Then, "fixing" a per-request
`malloc` in `/api/diag`, another 1,112 bytes of private static went in --
on the M5Stack, the board with no PSRAM, while the stated goal was to
*reduce* its fragmentation.

Worse, the T-Dongle was made to `REQUIRE` the whole component so it could
reuse one handler. A linker takes objects, not functions, so that board --
the one this page records at 14,304 bytes free -- inherited every static
in the file for a function it could have been handed.

*Measured 2026-08-23, all three boards, same commit either side:*

| component `.bss`/`.data` | T-Deck | M5Stack | T-Dongle |
|---|---|---|---|
| `xprs_api`, before | 4,592 | 4,592 | 3,480 |
| `xprs_api`, after | 8 | 8 | **0** |
| `xprs_diag` internal, before | 2,537 | 2,537 | 2,537 |
| `xprs_diag` internal, after | 1,141 | 1,141 | 1,141 |
| net internal DRAM | **-3,932** | **-3,932** | **-4,876** |

The app boards' net includes the one 2,048-byte buffer now claimed at
boot; the dongle's is a straight saving because it already had one.

Three things did it, and they are the general shape of this mistake:

1. **The shared door became its own translation unit** (`xapi_send.c`),
   holding no statics and taking the caller's buffer. The dongle now pulls
   that object and nothing else -- check with
   `grep -o 'libxprs_api\.a([a-z_]*\.c\.o)' <map> | sort -u`.
2. **Every handler in `xprs_api.c` builds into the one buffer**, claimed
   before `httpd_start` and fatal to the server if it cannot be had. The
   history rows and log lines came off the httpd stack at the same time.
3. **Compose in place, never slice-to-slice.** `snprintf`ing one slice of
   a buffer into another is what `-Wrestrict` refuses, and the fix is not
   a second buffer: write the prefix, escape straight into the answer
   after it, close the string. That deleted three slices on its own.

### xprs_diag, on every board

`common/xprs_diag` costs **1,141 bytes** of internal `.bss` (one parked
ask, one wire, a 384-byte file block) plus 2,024 bytes of `.rtc_noinit` --
RTC slow memory, 8 KB on the S3 and on the classic ESP32, and nothing else
in this firmware uses any of it. Two generations live there so the words of
a boot that crashed stay readable while this boot writes; the first version
froze them into a kilobyte of DRAM instead, which is a duplicate of memory
the chip was already holding for free. The dongle, which keeps no log on
flash, adds a 1.8 KB RAM tail so `cmd:zlog` has something to serve. No
malloc on the hot path; the coredump summary (~220 B) is read on the init
stack once. The pump runs on idx_task / relay_task, the tasks that already
pay for `xauth_check`'s secp256k1.

### A board with no PSRAM must survive its own updates

The M5Stack could not be updated over the air. Every push died the same
way -- `curl: (52) Empty reply from server` -- and the board's own log,
once it could say why, named it:

```
xprssig: ecp muladd failed: -0x0010 OUT OF MEMORY (heap free 2756, largest 1088)
xauth:   command claiming X38364 does not verify -- discarded
xota_http: update refused: unsigned
```

A good signature, refused as unsigned. The WiFi driver takes its dynamic
buffers from the same internal heap everything else lives in, and the
defaults -- 32 receive and 32 transmit, about 1.6 KB each -- are sized for
a board with room to spare. This one has about 33 KB free once the hotspot
is up. A 1.4 MB push at full speed let the driver swallow the heap while
the update handler was still checking the signature, so the curve maths
had nothing to allocate.

Capped at 12 and 16, with the TCP window down from 5,760 to 2,880 so the
sender cannot outrun the board (`sdkconfig.defaults`). A push now takes
about forty seconds instead of thirty, and it finishes. The T-Deck keeps
the defaults: it has PSRAM.

**Two traps on the way.** The option is `CONFIG_ESP_WIFI_*` in ESP-IDF 5 --
`CONFIG_ESP32_WIFI_*` is a compatibility alias and setting *that* in
`sdkconfig.defaults` changes nothing. And the generated `sdkconfig.<env>`
is checked in, so it wins over `sdkconfig.defaults` for a board that has
been built before; change both, or delete the generated file.

And the refusal itself was a lie. "Does not verify" and "could not be
verified" are different facts, and the second one is worth asking again
about. `xprssig_last_result()` now reports which, `xauth_check` answers
`XAUTH_429` when the maths ran out of memory rather than the silence a
forgery gets, and the door replies `503 ... push again` instead of `403
this station takes updates only from its owner`. `tools/push_firmware.sh`
retries three times on that and on a dead socket.

## What the T-Dongle stores and speaks

- `xprs_msgstore` -- the APRS archives (`/sdcard/aprs/msg`, `.../beacon`),
  192-byte records, served by `/api/aprs` and `/api/beacons`.
- `xprs_index` -- every XPRS packet heard, verbatim, variable-length records
  in segments, with a zone map for time ranges and a tail index per type. Serves
  `/api/xprs` and the GATT `xprs_query`. Section 36 of `XPRS.md` is enforced in
  the store: a packet with `d:` is held and never handed to a third party.
- `xprs_bearer_lan` -- XPRS as UDP broadcast on the LAN, port 4242, the same
  number XPRS answers on over TCP (`XPRS.md` section 24.4). See [lan.md](lan.md). Not
  Reticulum (that is UDP 42671, `xprs_lanwatch`, listen only) and not the
  internet.

## Rooms by range (XPRS.md 9.11) on a station

The hotspot chat, and the LCD's Chat panel, group traffic into three rooms by
SCOPE, not by which bearer happened to carry a packet: Local is
`scope:local`, Regional is `scope:regional`, Global is the unmarked default
(a country scope files there too), and a `d:`-addressed message is a 1:1
room. Sending in a room writes its scope; Global writes none.

Every bearer has a class (`xprs_reach_t` in `xprs_codec`, the table in 9.11):
ESP-NOW, the LAN and BLE are local, LoRa is regional (local too with
`[lora] local = yes`), Reticulum is global. One rule decides every send, relay
and replay, `xprs_reach_admits(scope, class)`, and it binds at both ends:

- **Out:** `bridge_out`, the echo carousel, `api_send_wire`, `mesh_out` and
  the Meshtastic/MeshCore bridges put a packet only on bearers its scope
  admits.
- **In:** a packet heard on a bearer wider than its scope (`scope:local` off
  Reticulum) is out of range. `bridge_out` drops it, the archive marks the
  record `XI_F_OUTRANGE` when it accepts it, `cmd:history` and the 36.8.1
  re-air never serve it (`hist_collect`, which also checks the bearer the
  answer goes out on), `/api/xprs/history` rows say `"out":true`, and the
  page and the LCD file it in no room.
- **An unknown scope word** (`scope:valley`) is read and never relayed.

The rule and the archive flag read `[lora] local` live (`idx_task` copies it
to `xst_set_lora_local` and `xprsindex_set_lora_local` each pass).

Where the bearer DOES matter it is now recorded: `xprs_index` keeps a
one-byte bearer code per record (`xprsidx_bearer_t`, written into what was an
explicit pad byte of the old fixed record, and kept in the variable-length
header that replaced it; records written before the field read "unknown"). `xprsindex_add2()` takes the
code; the plain `add()` writes unknown. The HTTP API's `bearer` row field
comes from it.

The approved wires, verbatim from a live run (a Chat-wapp local message
archived on the M5Stack across the LAN):

```
t:message f:X16JK8 ts:2026-08-19_14:37:08 scope:local sig:<60> m:hello from the Chat wapp, locally
t:message f:X9WEB ts:2026-08-19_14:58:01 m:round two global
```

Three clients, one grammar: the Flutter Chat wapp writes them through
`hal_xprs_send` (host-validated, host-signed, scope rules per bearer), the
hotspot web page through `POST /api/xprs/send`, and the LCD's Chat panel
reads them out of the same archive with a house/pin/envelope icon for
local/global/direct.

**LoRa is the operator's call.** The spec (13.11.1) leaves whether a LoRa
link counts as a local bearer to the station owner -- a building mesh is
local, a forty-kilometre shot is not -- with NOT-local as the default. When a
LoRa-equipped board lands here, that choice belongs in config.ini
(`[lora] local = yes/no`, default no) next to the other switches, and the
relay/room logic reads it rather than hard-coding either answer.

## Scripts (Wrench) -- what to put in them, and what never to

`common/xprs_wrench/` is the vendored Wrench VM (7.2.2, MIT, two files, do
not edit them -- every choice is a `-D` in its CMakeLists). `common/xprs_script/`
is the station-facing host: the task, its PSRAM pool, its natives, and the
signed-bundle loader. `common/xprs_script/xs_bundle.h` documents the container.

### Be clear about what this buys, because it is not space

Measured on the T-Deck, linked into the real image:

| | |
|---|---|
| flash added | **+20,956 B** (`libxprs_wrench.a` 18,148, `libxprs_script.a` 1,955) |
| internal `.bss`+`.data` added | +456 B |
| internal RAM added | **-12 KB**, permanently, for the script task's stack |
| external RAM | -256 KB of 8 MB (the capped pool) |
| a whole script bundle | **458 bytes** |

**Scripting makes the image BIGGER, not smaller.** The panel surface it could
replace measures ~12.6 KB of `.text`; the VM costs 21 KB. Anyone reaching for
Wrench to fix a flash or heap problem is about to make it worse, and this file
has a whole section on why that mistake keeps happening.

What it does buy, and it is worth having:

- **a change ships as a signed bundle of a few hundred bytes instead of a
  1.37 MB image and a reboot.** That is the whole case.
- per-deployment policy without per-deployment firmware branches.
- a third party can add behaviour without a fork.

So: **use a script when the thing changes more often than the firmware
does.** Use C when it does not.

### What belongs in a script

Rare-firing, small-data, policy-shaped work: UI panel content, relay and
digipeat rules, iGate filters, alert triggers, beacon composition, reactions to
a new XPRS packet type.

### What must never be a script

Bearers, the XPRS wire codec, crypto, OTA, and **anything on a receive path or
with a deadline**. Reticulum in particular: `libxprs_rns.a` links at 951
bytes and its real cost is ~12.7 KB of *heap* (a socket and two lwIP windows)
that a script version would pay identically. There is nothing to win there.

### The rules the host already enforces, which must not be relaxed

- **The VM runs on ONE core-1 task and is reached only through a queue.** Never
  call it from a bearer, a receive path or the NimBLE host task -- that is the
  bug the top of this file is about. Extend the existing
  `seen_note()` -> `idx_task` parking pattern instead.
- **All script memory is a capped PSRAM pool** via `wr_setGlobalAllocator()`, so
  a leaking script takes itself down and not the WiFi driver's keepalive frame.
  There is deliberately **no fallback to the internal heap**: with no PSRAM the
  host refuses to start and says so.
- **Signed bytecode only, verified before the VM sees a byte.** Wrench's own
  check is a CRC -- trivially forged -- and the VM does not bounds-check
  bytecode, so malformed bytecode is a memory-safety problem, not a script
  error. The scheme mirrors `xprs_ota`: `xprsscr1 <board> <id> <version> <len>
  <sha256>`, bound to the board so a bundle cannot travel and an old approval
  cannot be replayed.
- **A separate publisher key.** Config `scriptkey`, falling back to `fwkey`. Two
  keys so "may publish panels for this station" can be delegated without also
  delegating "may reflash the roof". With neither set nothing verifies -- a
  station that has not been told whom to trust runs nobody's code.
- **`xh_expect("scripts", false)` -- the `false` is load-bearing.**
  `xh_all_ok()` is the OTA rollback verdict. If a script's failure could make it
  false, anyone who can publish a script could roll back the firmware. A refused
  bundle must leave the roster reading `station up: scripts- ...`, not
  `STATION DEGRADED`.
- **Wrench is not a sandbox.** A script cannot reach anything it has not been
  handed a native for, so **the native list IS the attack surface** and is the
  only thing worth arguing about. No signing keys, no raw filesystem, no
  sockets, no GPIO/SPI/I2C, no LVGL object handles, no `esp_restart`, and config
  access namespaced away from `nsec`/`pass`/`fwkey`/`own*`.

### Measured behaviour, so nobody re-derives it

- **Script recursion does NOT consume C stack.** 8,728 bytes left at depths 1,
  8, 32, 64, 128 and 200 alike, and unchanged after two minutes of an infinite
  loop. Wrench recurses on its own value stack, in the pool. Upstream issue #54
  (an instruction fetch from `0x80` on ESP32-C3) did not reproduce.
- **`WRENCH_PROTECT_STACK_FROM_OVERFLOW` works.** A 48-entry value stack
  overflowed at depth 32 and returned `WR_ERR_stack_overflow` cleanly -- error
  returned, task alive, station still answering. Pass the size explicitly to
  `wr_newState()`; a build-time define silently failed to propagate once
  (CMakeLists said 256, the compile used 48, stale CMake cache).
- **An infinite script does not take the station off the air**: 90 of 90 pings,
  0% loss, while `while(1){}` ran on core 1. The script task is priority 2,
  below `ui` (4) and `idx` (3), yields on a time slice and feeds the watchdog.
- Slice timings measured with `esp_timer` are **wall clock, not CPU time** --
  they span preemption by higher-priority tasks on the same core. A 55 ms "slice"
  is mostly the script being descheduled, which is the design working.

### The toolchain

Scripts are compiled **on a desk**, never on the station
(`WRENCH_WITHOUT_COMPILER` -- upstream's own header calls this required on
embedded). `tools/build_wrenchc.sh` builds `tools/wrenchc` from the same
vendored source the firmware runs, so the compiler and the VM cannot be
different versions. `tools/mkbundle.py build` packs and prints the line to sign;
sign it with `tools/sign_firmware.dart` (production) and stamp it back with
`mkbundle.py stamp`. Bundles live in the `script_a`/`script_b` partitions, A/B
so a bad one can be reverted.

Two host tests keep the format honest and must stay green:
`common/xprs_script/test/test_bundle_host.sh` (the packer and the device parser
agree; malformed containers are refused) and its verification half (a signed
bundle verifies; unsigned, tampered, replayed, cross-board and wrong-key ones do
not), both using the firmware's own signing and hashing code.

### The refusal path is the ordinary path -- make it as solid as the happy one

An erased partition, no key configured, a signature that does not check: these
are what a station sees most days, not forgeries. The first bench build
reboot-looped on `LoadProhibited` because with no bundle loaded the VM context
is NULL and nothing guarded it. Two more of the same shape followed: the loader
read `scriptkey` before `xcfg_init()` had run (fixed with a weak
`xs_app_ready()` hook called once the key is seeded -- the same
claim-the-stack-early-then-block-on-a-flag shape as `relay_task`), and
`scriptkey` was added to `xprs_config`'s INI-name map but not to the `s_cfg[]`
known-key array that `xcfg_get`/`xcfg_set` actually use, so it could never be
read or written. **`xprs_config` has two tables; a new key needs both.**

## What the HTTP API prints

The API is read by browsers and by `JSON.parse`, which rejects a whole reply
over one byte. Two rules, both learned from replies that a page silently threw
away:

- **Escape the bytes, all of them.** Control characters below 0x20 AND anything
  above 0x7e: JSON is UTF-8, and a lone 0xb7 out of a record makes the reply
  undecodable. `xapi_jesc()` does both. A wire is text by XPRS.md section 4, but
  a record recovered from a card need not be, and neither need a callsign field
  that a corrupt packet filled.
- **Never print a fixed-size field with a bare `%s`.** `rec->from` is
  `char[16]`; if a record is damaged the field has no terminator and `%s` walks
  into whatever follows it -- a history reply once carried a fragment of an ESP
  log line as a callsign. Escape it, bounded by its own array size.
- **A page that parses inside a `try/catch` hides all of this.** The chat page
  did, so a single bad record emptied the whole view with no error anywhere,
  and it read as "the station has no messages". When a page shows nothing,
  `curl` the endpoint and pipe it through `python3 -m json.tool` before
  believing the page.

## The ESP32-C3: one core, one SRAM, one radio

*ESP32-C3 v0.4, 4 MB flash, no PSRAM, native USB, measured 2026-09-11 on the
bench board (X30Y64). `models/esp32c3-mini/` has the full tables.*

The first single-core board on `xprs_app`. Everything below was found by
running it; none of it showed up in a build.

### Core 1 does not exist, and asking for it is an abort

This whole document says "pin blocking work to core 1". On a C3,
`xTaskCreatePinnedToCore(..., 1)` fails `taskVALID_CORE_ID()` inside
FreeRTOS, and with the assertion level every Gen-2 build uses, that is an
`abort()` at task creation: a boot loop before the station says a word.
httpd goes through the same check with `httpd_config_t.core_id`. Six sites
did it (the storage task, the UI task, httpd in `xprs_api` and in
`xprs_config`'s share, the index writer, `rns_tcp`), and nothing in the tree
checked the core count.

They all use `XPRS_WORK_CORE` now (`common/xprs_common/include/xprs_core.h`):
1 where there is a second core, `tskNO_AFFINITY` where there is not. **Use it
for any new blocking task.** On one core the isolation this document is
built around does not exist; only task priorities stand between the radios
and the storage.

### The crash record names the task that was running, not the one that starved

`esp_core_dump_summary_t.exc_task` -- which is what `zc:`, `/api/diag`'s
`crash.task` and the boot log all print -- comes from
`xTaskGetCurrentTaskHandleForCore()`. It is **whatever was on the CPU when the
panic fired.** On a task-watchdog trigger that is almost never the task you
want: the abort runs on the failing task's core, and the task reported is the
highest-priority one resident there at that instant.

On the T-Deck both watched tasks are pinned to core 1 and `ui` is priority 4
against `idx`'s 3, so **`exc_task == "ui"` is the expected answer for any
core-1 watchdog trigger**, including one caused by `idx`. Two days of 2026-10-04
went into diagnoses built on reading it as the culprit. It is not evidence of
one.

The watchdog's own ISR does know. It prints "The following tasks/users did not
reset the watchdog in time: <name>" -- with `ESP_EARLY_LOGE`, which **does not
go through `esp_log_set_vprintf`**, so it misses the log hook, the RTC ring,
`/api/log` and the flash log alike. It reaches a live console and nothing
else, and a board that dies unattended takes it with it.

Two public hooks fix that, and `xprs_diag` uses both:

```c
void __attribute__((weak)) esp_task_wdt_isr_user_handler(void);
esp_err_t esp_task_wdt_print_triggered_tasks(task_wdt_msg_handler, void *,
                                             int *cpus_fail);
```

Implement the weak symbol, call the print function from it with a message
handler of your own, and write the names into memory that survives a reboot.
The handler runs in **interrupt context** -- the header says "the same
limitations as the interrupt function. Do not use ESP_LOGx functions inside"
-- so it uses `portENTER_CRITICAL_ISR`, no allocation and no stack buffer.
`xdiag_log_line()` is NOT usable there as it stands, for exactly those
reasons, which is why `xprs_diag` grew a separate ISR-safe slot writer.

It is reported as `zw:` on the beacon and `starved` in `/api/diag`, beside
`crash.task` rather than instead of it, **and the pair is the diagnosis
because the two are usually different ends of the same fault.**

Rehearsed on the bench 2026-10-04 with a deliberate spin on the `ui` task
(`cfg zstarve` under `-DXDIAG_TEST_HOOKS`, which is the TASK watchdog's shape
where `cfg zhang` is the interrupt watchdog's):

```
reason  : 6                                  ESP_RST_TASK_WDT
crash   : {"task": "ui", "pc": "0x420af7b3"}  who was ON the CPU
starved : {"who": "script (CPU 1)", ...}      who was DENIED it
```

The task that was made to spin is named by `crash.task`. The task the
watchdog reports is a **different, lower-priority one that was starved of
CPU by it** -- so `starved` can name a victim rather than a culprit, and
`crash.task` can name the culprit rather than a victim, which is the exact
reverse of how both fields read. Take them together: the runner is the
suspect, the starved one is the evidence that it would not yield.

Three tasks subscribe on these boards, all pinned to core 1: `ui` at priority
4 (`xprs_app.c`), `idx` at 3, and `script` at 2 (`xprs_script.cpp`). A spin
anywhere in that ladder starves everything below it, and the watchdog fires
on whichever of those has gone longest unfed.

**Also worth knowing before reading a watchdog panic on these boards:** the
sdkconfig's `CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0/_CPU1=y` is revoked at
runtime. `xprs_app` reconfigures the watchdog with `idle_core_mask = 0` and a
90 s timeout, so the watched set is the two tasks that subscribe explicitly,
`ui` and `idx`. A trigger means one iteration of one of those took longer than
ninety seconds -- not that a core was starved.

### Polling SPI does not yield, and you cannot bound it

`spi_device_polling_transmit()` is `spi_device_polling_start(portMAX_DELAY)`
followed by `spi_device_polling_end(portMAX_DELAY)`. The second is a **bare
CPU spin**:

```c
while (!spi_hal_usr_is_done(&host->hal)) {
    TickType_t end = xTaskGetTickCount();
    if (end - start > ticks_to_wait) return ESP_ERR_TIMEOUT;
}
```

At `portMAX_DELAY` that test can never be true, so a peripheral that never
raises "done" hangs the calling task for ever, without yielding. On the T-Deck
the caller is the `ui` task, which is watchdog-subscribed, so for ever means a
panic and a reboot with no explanation in it.

So the obvious move is to pass a real ceiling instead. **Do not.** That was
tried on 2026-10-04, shipped to two T-Decks, and it cost one of them its
radio:

```
E (425728) spi_master: spi_device_polling_start(1097): Cannot send polling
    transaction while the previous polling transaction is not terminated.
```

Two reasons, both in the driver's own source:

1. **`ticks_to_wait` is wall clock, not transfer time.** `start` comes from
   `xTaskGetTickCount()` and the spin above is pre-emptible, so the clock
   keeps running while the task is off the CPU. The panel slice is about
   31 ms of SPI at 40 MHz, but `ui` runs at priority 4 and anything above it
   on core 1 can hold it off for longer than any ceiling worth setting. The
   timeout fires on a busy board, not on a broken one.
2. **A timeout leaves the transaction live and there is no cancel.** Look at
   where the `return ESP_ERR_TIMEOUT` sits: before `spi_post_trans()`, before
   `host->polling = false`, before `spi_bus_lock_acquire_end()`. So the device
   stays marked as polling, which is the error above on every later flush, and
   the **bus lock is never released**. Once that happens the panel is the
   least of it: SPI2 also carries the SX1262, and the radio's next
   `polling_start` waits on a lock nobody will ever release. Measured, with
   the other T-Deck on the same channel as the control:

   | | X3HW9U (timeout fired) | X3DCK0 (control) |
   |---|---|---|
   | LoRa frames received, 383 s | **0** | 42 |
   | airtime spent | 1,181 ms | 36,077 ms |
   | reachable on the LAN at the end | no | yes |

   The classifier counters were all zero, which reads exactly like a `both`
   mode bug and was not one.

This is the coupling the page already reasoned about for the **card** ("the
kind of coupling that turns 'the archive is busy' into 'the station missed a
packet'"), and the pair actually wired up and running is the **panel and the
radio**. A display error path that keeps a shared bus is not an error path, it
is a radio outage.

So `st7789_flush` uses `spi_device_polling_transmit` and the watchdog risk is
answered where it belongs: feed the watchdog inside any long display
operation. `common/xprs_lvgl/lvgl_port.c` already did it mid-flush for the
e-paper board; `common/xprs_ui/xprs_ui.c`, which is the T-Deck's path, did
not, so a thirty-slice repaint was one unfed window. A genuinely dead panel
still hangs that task, and that is a known gap, not a solved one: the price of
closing it with this API is the radio.

`esp_task_wdt_reset()` is safe to call from a task that never subscribed. It
takes the `ESP_GOTO_ON_FALSE_ISR` path and returns `ESP_ERR_NOT_FOUND`
**without logging**, which is what makes thirty calls a frame acceptable. Only
the "TWDT was never initialized" branch logs, and `xprs_app` configures the
watchdog at boot on every board.

### RISC-V has no backtrace in the crash summary

`esp_core_dump_summary_t.exc_bt_info` is `{bt[], depth}` on Xtensa and a raw
stack dump on RISC-V, so `xprs_diag` did not compile for the C3. It reports
the return address (`ex_info.ra`) there instead. And coredump-to-flash ELF is
not optional on any board: `xprs_app` and `xprs_api` call
`esp_core_dump_get_summary()` unguarded, and it only exists with it.

### No screen is a board shape

`display_init = NULL` used to jump to address zero. It is a supported shape
now, with `common/xprs_ui_none` (every `xui_*` a no-op, no LVGL). And the
UI task still starts on a headless board, without rendering, because it is
also the serial console: before that, a board with no screen had no `cfg`
over the cable, which is the documented way to rotate a key.

### On a C3, code in IRAM is heap you do not have

The C3 has one SRAM. Static data, the heap and every function placed in IRAM
all come out of it. The first boot:

| after | internal free |
|---|---|
| boot | 114,652 |
| BLE | 75,584 |
| WiFi, API | 18,564 |
| hotspot | **1,612**, then `wifi:alloc eb len=752 fail` and a panic |

ESP-IDF's "minimizing RAM" switches moved 38.5 KB of code from IRAM to flash
(95,374 to 56,802 bytes): `ESP_WIFI_IRAM_OPT=n`, `ESP_WIFI_RX_IRAM_OPT=n`,
`FREERTOS_PLACE_FUNCTIONS_INTO_FLASH`, `RINGBUF_...` and
`HEAP_PLACE_FUNCTION_INTO_FLASH`. Here it is all heap.

This page said for two months that the same switches "would buy nothing on an
S3". The T-Dongle's link map says otherwise: on the ESP32-S3 under IDF 5.2
`_iram_end` (0x4038d400) is the alias of `_data_start` (0x3fc9d400) -- one
SRAM, split where the IRAM code ends -- so the 36 KB the switches took out of
IRAM arrived in the heap byte for byte (9,368 free after boot became 46,304,
2026-11-07). The full run is in docs/footprint.md, "A board without PSRAM".

The other 27 KB was shared code: four 3.5 KB table-row buffers and two 6.5 KB
chat copies, `static` in `.bss`, used only by a screen's render path. They
are allocated on first use now, and the four tables share one, since one
panel is drawn at a time. A headless board never allocates them, and the
screen boards without PSRAM (T-Dongle, M5Stack, Heltec V3) came out 27 KB
lighter in static RAM too.

End result on the C3: 180,484 free before BLE, 55,344 after the hotspot,
about 58,000 running, 35,808 at the lowest point after serving pages.

Two build traps, both seen here: **`-Os` turns `-Wformat-truncation` into
seven errors in `xprs_app.c`** (the analysis is stricter at that level), so
Gen-2 builds stay at the default optimisation; and **a new line in
`sdkconfig.defaults` does nothing while `sdkconfig.<env>` exists**, because a
default only fills keys the generated file lacks. Delete the generated file
when adding a default, and check the key in it afterwards.

### Every open file took 4 KB (2026-12-20)

newlib gives a FILE its buffer on the first read or write, sized from
`fstat()`'s `st_blksize`, and esp_littlefs reports its erase block there:
4096 bytes. The index keeps two segments open (8 KB held all the time), and
every query and housekeeping pass opened more, each one a fresh 4 KB
malloc. On the router-linked C3 X3K9Y4, with WiFi, Bluetooth and the index
all up, a contiguous 4 KB block was often missing: 110 of 118 failed
allocations in one run were exactly 4096 bytes, the lowest free heap was
1.4 KB, and two attempts to keep Bluetooth's restart block failed because
of them.

`common/xprs_common/xprs_fopen.c` wraps `fopen()` at link time
(`-Wl,--wrap=fopen`) and gives a file a 512-byte buffer when the filesystem
asks for more than 1 KB. LittleFS caches underneath already, and reads
larger than the buffer bypass it. The same board, the same LAN, 35 minutes:

| | failed allocations | lowest free | Bluetooth stepped back |
|---|---|---|---|
| before (diagnostic run 1) | 426 (55 of them 4 KB) | 676 | -- |
| before (run 3, with the Bluetooth valve) | 118 (110 of them 4 KB) | 1,408 | 3 |
| with the wrapper | 0 | 3,924 | 0 |

Free heap stayed between 24 and 35 KB, except during the
`xprsindex_mail_count` pass (8 s with the store held). For the next allocation
failure, read the size first: `alloc failed: N B` in the console names it,
and a round number is usually a buffer somebody sized from a constant.

### One radio: BLE starves a weak WiFi link, and small segments fix it

The bench C3 hears the router at -84 to -92 dBm (the e-paper board beside
it, -62). With BLE up, pings mostly answered and `/api/diag` (375 bytes)
came back in 0.3 s, but the 22 KB chat page stalled after its headers every
time. With BLE off it came in 0.16 s. Heap was ruled out: after the
`.bss` work there were 58 KB free and it still stalled.

The mechanism: at a weak signal WiFi drops to its lowest rates, where a
1,500-byte frame is about 12 ms on the air, longer than the gaps BLE's scan
windows and adverts leave on the shared radio. Small frames fit, full ones
never do. `CONFIG_LWIP_TCP_MSS=536` (about 4 ms a frame) fixed it.
Measured, one ping a second for three minutes:

| configuration | pings of 180 | chat page |
|---|---|---|
| BLE scan 83% | 108 to 115 | never completes |
| BLE off | 164 | 0.16 s |
| BLE scan 21% (`ble_scan_light`) | 133 | never completes |
| scan 21% + MSS 536 | 172, 174 | 0.2 to 5 s |
| scan 83% + MSS 536 | 170 | 1.2 to 7.4 s |
| WiFi transmit power capped at 8.5 dBm | 54 | |

Preferring WiFi in the coexistence scheduler (`ESP_COEX_PREFER_WIFI`)
improved pings and still delivered no page. Capping transmit power, the fix
usually given for SuperMini boards, is for boards close to the router where
full power distorts; this one is far from it, and a weaker uplink made it far
worse. So `xapp_board_t.ble_scan_light` asks for the short scan from boot,
and the small MSS lives in the board's `sdkconfig.defaults`.

With the configured network missing and the hotspot up, ESP-NOW was still
received with BLE running (15 packets in 15 s). docs/espnow.md recorded that
a running BLE controller takes the radio from an *unassociated* station; a
SoftAP, which sends its own beacons, keeps the WiFi side scheduled the way
association does.

### One radio, again: a visitor over WiFi with Bluetooth on (2026-11-11)

A C3 on a router (X3VGAZ) answering a browser over Reticulum
(`xprs.dev/in/<callsign>`, about 25 API calls per portal load, answers of
2 to 6 KB) went deaf for minutes at a time: 70 to 100 % ping loss, its hub
socket timing out, the portal never loading, while still associated and
with Bluetooth receiving throughout. Eight portal loads 2.5 minutes apart:

| | Bluetooth on | Bluetooth off | on, scan paused while WiFi serves | on, controller stepped back while WiFi serves |
|---|---|---|---|---|
| free heap | 4 to 20 KB, stuck at 4 to 8 KB for minutes | 35 to 61 KB | 6 to 12 KB | 10 to 50 KB, mostly 35 to 50 |
| ping loss | 0 to 100 % | 0 to 5 % | 30 to 100 % | 0 % (one run 20 %) |
| hub socket redials | 3 to 7 | 0 | 9 | 0 to 2 |
| portal loaded | 4 of 8 | 8 of 8, 3 to 5 s | 3 of 8, then never | 13 of 13, 4.6 to 17 s |

**What it was, found by heap per task, not by guessing.** `env:c3diag`
(`sdkconfig.diag`, `CONFIG_HEAP_TASK_TRACKING`) prints, with every alive
line, the internal heap each task holds, and lists one task's blocks once.
Quiet, the WiFi driver held 20.7 KB and lwIP's task (`tiT`) 3 to 8 KB. In a
deaf phase the driver held 25 to 34 KB and `tiT` 10 to 15 KB, for minutes:
frames waiting for air time. On one radio Bluetooth's scan windows leave
WiFi too little of it on a weak link (the section above); what cannot go out
waits in the driver and in lwIP, takes the heap, and with the heap gone the
driver cannot allocate a receive buffer (`wifi:m f null`), so the ACKs that
would free it never arrive. Nothing leaked: the archive's 43 KB (`idx`) is
its state, its writer's stack, the log ring, the record queue, the replay
page and the gossip state, the same at boot and an hour later. Bluetooth's
own share is about 34 KB (the boot allocations fell from 144.6 to 110.4 KB
with `ble_on no`).

What did not help, so nobody repeats it: fewer dynamic WiFi TX buffers (16 to
8) with AMPDU off in both directions -- the median free heap fell from about
17 to 8.7 KB; a socket-by-socket check for unread input -- none ever held
any; and the lwIP task was alive throughout (a job posted to it ran at once).

**What did.** Bluetooth cannot simply be off: nearby stations sync over it
without sharing a LAN. Pausing its scan was not enough (the table): on this
board the trouble is the controller's ~34 KB, not only its air time. So it
steps back while WiFi serves a person and comes back after:
`xprs_wifi_busy(ms)` (xprs_common) is said by the web server on every
connection and by the Reticulum responder on every packet of a visitor's
link; `ble_duty_apply()` then calls `xprsble_step_back(true)`, which takes
the tinynimble controller down (`tn_stop`) and gives its memory to WiFi, and
`xprsble_step_back(false)` a minute after WiFi went quiet, which brings it
up with the same static address (from the MAC) and the advert it had. A tab
left open (an idle link) does not hold it; a visit is one step back, not one
per poll.

The restart is the risky half. `esp_bt_controller_init()` does not return an
error when an allocation fails: it prints `BLE_INIT: Malloc failed` and
asserts in ROM (`emi.c`), and the interrupt watchdog resets the board; that
happened once in 31 unguarded cycles, with 37 KB free. Free memory is not
the measure, the largest block is: after a visit WiFi leaves the freed space
in pieces (40 KB free, 9 to 17 KB the largest). The controller came back
every time with a largest block of 9.2 to 11.8 KB, so it is started only
with 9 KB to spare (`XPRSBLE_RESTART_BLOCK`) and otherwise tried again every
30 s. `alloc_failed()` in xprs_app prints the size of every failed
allocation (`heap_caps_register_failed_alloc_callback`), which is how the
driver's silent failures got a number: the WiFi driver's receive buffers are
1,700 bytes, and with Bluetooth back and 4 KB free they failed 1,398 times in
twenty minutes between visits. A C3 that keeps Bluetooth, the Reticulum
uplink and an archive runs at that edge whenever nobody visits too; it needs
more permanent headroom, not only this.

**And a dead connection is aborted, not closed.** A socket closed with
unsent bytes leaves them with lwIP, retransmitted for minutes (12 tries with
backoff). Seven hub redials held about 15 KB in `tiT` that way, which on
this heap is the difference between receiving and not. `rns_tcp.c` and the
loopback in `xapi_rns.c` set `SO_LINGER` to 0 on a failed connection
(`CONFIG_LWIP_SO_LINGER=y` in the C3's defaults; without it the option is
refused and nothing changes).

**ESP-NOW visiting another channel drops a station off its router.** A
station on a router that leaves its channel 80 ms every second (the
long-range home channel) missed the router's group-key renewal, every 10
minutes on a FRITZ!Box, and was dropped each time (the driver's `run -> init`
line carries reason 16, group key update timeout, as `0x10c0`). No drop in
20 minutes without the visits. That is why only the long-range profile has
a channel of its own (docs/profiles.md).

**Flashing: `pio run -t upload` is not how a C3 station is flashed.** It
writes the application at 0x10000, over otadata and phy_init, and the
board boot-loops ("No bootable app partitions"). The application goes to
its OTA slot, `esptool.py write_flash 0x20000 firmware.bin`; recovery is
`erase_region 0xf000 0x3000` and the same write. NVS and the station's
volume are not touched by either.

### This board's receiver is thirty decibels down, and the trace that proved it (2026-09-12)

The C3 listed a phone from its own Bluetooth adverts and never took the
phone's claim. Three days of plausible theories (range, the scan duty, the
phone's Bluetooth stack, chained reports) ended with one table:

```
tnrx 22bfd862f8f8 sid=0 evt=0000 n=109 ok=62 more=44 trunc=3 rssi=-97 maxlen=229
tnrx 68664d77c9d6 sid=4 evt=0000 n=8   ok=5  more=2  trunc=1 rssi=-100 maxlen=229
tnrx 0fdb9a3eea01 sid=255 evt=0013 n=139 ok=139 ...            rssi=-100 maxlen=27
```

`-DXPRSBLE_RX_TRACE` (tinynimble, `tn_hci_trace_dump()` every 30 s from
idx_task) counts every advertising report the controller delivers, by
advertiser, before the bearer sees it. Every one of them, from every
device in the room, arrived at -96 to -103 dBm: the e-paper station whose
ESP-NOW the T-Dongle hears at -56, the phone whose adverts the dongle hears
at -49, legacy adverts from whatever else was on. The loss is symmetric
(the dongle hears this board's ESP-NOW at -83, this board hears the
dongle's at -80), so it is the antenna, not the firmware, and neither
erasing the PHY calibration data nor a full recalibration moved a number.
Two consequences:

- **A bench C3 SuperMini cannot be claimed over Bluetooth** by a phone
  that is not touching it: a 248-byte advert is two pieces that both have
  to land at the floor. Its transmit side is fine (the phone hears it at
  -46), so it lists and beacons like any station. It is set up over its
  hotspot, which was measured working end to end: the phone joined
  `XPRS-X30Y64`, the chat page loaded in a few seconds, a message posted
  from it was signed by the page's key, aired on the hotspot's subnet and
  reached the phone's app as a Local room notification, and the Station and
  Stats tabs rendered.
- **Read the RSSI column before the protocol.** A receiver that reports
  everything at the floor is a receiver problem, and the trace is a few
  hundred bytes of `.bss` under a define that is off in every build.

The hotspot chat is what the short scan window exists for, and the window
now follows who WiFi is serving: a link to the router, or a phone on the
hotspot (`ble_duty_apply()`, `pwr_ap_clients()`), and otherwise Bluetooth
listens the whole time. Seen on the console: `window 80/96` at boot,
`window 20/96` the moment the phone joined.

### `ble_on` was a key nobody read

`config.ini [ble] enabled` (key `ble_on`) was declared, rendered and
described as "the one thing a router-side station turns off", and nothing
read it: `cfg set ble_on 0` changed nothing on any board. Found while trying
to measure the C3 with BLE off. `xprs_app` reads it now. The config table's
own comment warns about the opposite fault (a key read but not declared);
this is the same bug from the other side.

## The C3 under QEMU: measuring a board that is not on the desk

The C3 has one SRAM for static data, IRAM code, every task stack and the
heap, so "does Reticulum fit beside the hotspot" is a question about bytes,
and it was asked with the board away. `tools/qemu_c3.sh` answers it under
Espressif's QEMU (machine `esp32c3`, `qemu-riscv32` from `idf_tools.py`),
with the `c3qemu` environment: the C3 build plus `sdkconfig.qemu`.

**What the emulator has and does not.** CPU, SRAM, flash, timers and the
OpenCores Ethernet, which stands in for WiFi (`qemu_eth_up` in xprs_app.c,
behind `XPRS_QEMU`), so the API and the hotspot page are loaded from the
host on `127.0.0.1:18080` and the Reticulum hub link reaches the real
internet. No WiFi, BLE or ESP-NOW: those are skipped under `XPRS_QEMU`, and
their memory comes from the board tables above. Static figures from this
build are lower than the board's because the linker drops the radio code;
compare heap, not `RAM:`.

**What had to be told about QEMU**, all in the QEMU build only:

- ADC2 self-calibration (a global constructor) polls for an event QEMU never
  raises: `adc_hal_self_calibration` is wrapped (`src/qemu_stubs.c`).
- Frequency scaling's ISR hook re-enters itself until the interrupt
  watchdog fires: `CONFIG_PM_ENABLE=n`.
- Under host load the emulated clock lags, and the interrupt watchdog fired
  in the idle task waiting for an interrupt: `CONFIG_ESP_INT_WDT=n`.
- The console is UART0 (QEMU has no USB-JTAG), and
  `CONFIG_FREERTOS_USE_TRACE_FACILITY` feeds `cfg tasks`.
- QEMU does not keep what is written to the RTC store registers, which is
  where the default time source keeps the boot time. `settimeofday()` was
  lost, NTP never set the clock (`/api/status` said `synced:false` for good)
  and the station announced on Reticulum with a 1970 date: see "A
  Reticulum announce needs a set clock" below. The QEMU build keeps time on
  the high-resolution timer alone (`CONFIG_NEWLIB_TIME_SYSCALL_USE_HRT`).
- **Two things found by the web chat conformance suite
  (`tools/qemu_c3.sh conformance`), one of them the emulator's.** About
  one run in two ended in `assert failed: xQueueGiveFromISR queue.c:1367`,
  the others wedged or reset silently (`TG0WDT_SYS_RST`, nothing printed)
  at a session proof or a history read right after something was written.
  The stack of the assert, read in order: `acts_take` (xwc.c) -> `fclose`
  -> `f_sync` -> `ff_disk_write` -> `wl_erase_range` -> the flash erase
  -> the assert. The assert is newlib's `lock_release_generic` choosing
  `xSemaphoreGiveFromISR` for the file's mutex because `xPortInIsrContext()`
  said so inside a task: after a flash erase under QEMU the interrupt
  nesting count is wrong. The `getchar()` abort in the UI task ("lock
  acquire with the CPU reporting interrupt context") is the same fault
  from the other side. That is the emulator: every real board writes its
  acts, its chat and its state the same way all day. Not solved here;
  ruled out on the way, each with three full runs: the emulated bignum
  accelerator (off, and in polling mode), the API task's stack (10 KB),
  the console chardev (file, socket, none), the flash image's host cache
  (`cache=unsafe` stays, it costs nothing), the task watchdog (ten minutes
  under `XPRS_QEMU` stays: a wedge still reboots, an emulator stall does
  not), and heap poisoning (comprehensive stays; it found nothing). The
  engine itself passed the whole suite, 62 of 62 in 85 s, on the runs the
  fault did not strike (two of eleven), and passes it on the Dart server
  and in the host test every time.
- **Collections under QEMU (2026-11-10).** The emulator has no card, so the
  `XPRS_QEMU` build lets its 832 KB flash volume stand in for one
  (`s_card()` in `xapi_wc.c`: a stranger's files 64 kB, 128 kB in all; the
  staff's reserve 64 KB instead of 1 MB, `XWCF_OWN_RESERVE_MIN`), so gallery,
  music and library rooms can be driven over HTTP:
  `tools/qemu_collections_test.py`. It meets the wedge above as everything
  does (tick count frozen, `INTERRUPT_CORE0_CPU_INT_THRESH` left at 4 with no
  critical section open, every task stuck in `vPortYield`'s wait for its own
  software interrupt), so its keys are fixed and it takes the kinds to run
  and `--keep`: a rerun on the same image carries on where the wedge
  stopped it. Never on a real board.
- **Files by reference under QEMU (2026-11-07).** `/api/xprs/file/<ref>`
  (`xapi_wc.c`) passed the suite's six file checks on every run, five of
  five: the size it keeps, 404, a wrong hash refused, a non-reference
  refused, the bytes kept and served back with their type. The runs then
  ended where the fault above ends them, at the next flash write, with the
  file checks skipped as often as with them. The first version made the
  store's directory on the first upload, and that `mkdir` was the erase the
  assert came out of (`h_file_post` -> `f_mkdir` -> `wl_erase_range`); the
  directory is now made when the engine starts, so an upload writes only its
  own file.
- **The one that was ours, found looking:** `xs_group()` in `xprssig.c`
  hands every task the same `mbedtls_ecp_group`, and mbedtls caches the
  comb table in `grp->T` on the first multiplication and frees it on the
  next load, so a session proof verifying on `httpd` while `idx_task`
  verifies an identity corrupts the table. A few milliseconds' window on
  the board. Every public `xprssig_*` operation now runs under one
  recursive mutex (`xs_lock()`, a no-op in the host test).
- `console_getc()` returns EOF under `XPRS_QEMU`: the HTTP API is the
  emulated board's whole keyboard, and the emulated UART's `getchar()`
  was the first place the interrupt-context fault showed.
- `CONFIG_HEAP_POISONING_COMPREHENSIVE=y`: an overflow aborts at the next
  allocation with the block named, instead of looking like the above.
- **A change to `sdkconfig.qemu` (or `sdkconfig.defaults`) does nothing
  until the generated `sdkconfig.c3qemu` is deleted**: PlatformIO
  regenerates it from the defaults only when it is absent. Three builds
  ran here with the old configuration before that was noticed; check
  `.pio/build/c3qemu/config/sdkconfig.h` after the build. On the shared
  Pi, `xbuild --no-share` as well, or the queue replays the last result
  for "unchanged sources" (the deleted file is not a source to it).
- The emulated clock runs at about half speed under load; give runs a wall
  clock limit of minutes, not seconds, or the emulator is killed mid-test
  and the failures look like the station's.

**How it was measured.** `cfg tasks` (every 30 s in this build) prints each
task's `stack_unused` (its lowest free point since it started) and the
internal heap's free, minimum and largest block. The load: twenty rounds of
six parallel GETs of the 25 KB hotspot page plus `/api/status` and
`/api/xprs/history`, with the station on the desktop app's Reticulum hub
(`rns_hub 10.0.2.2:4242`), which delivers XPRS announces: 1,440 frames,
15 XPRS announces verified, five peers learned.

| | heap settled | heap lowest | page loads |
|---|---|---|---|
| no Reticulum | 126.7 KB | 114.8 KB | 119 / 120 |
| Reticulum | 107.1 KB | 92.6 KB | 117 / 120 |
| Reticulum, after the changes below | **126.0 KB** | **110.0 to 114.6 KB** | 116-117 / 120 |

So Reticulum cost 19 KB settled and 24 KB at the low point, and this got
19 to 22 KB back without switching anything off, the hotspot included:

- **Stacks sized to use** (`XPRS_STACK_*`, default unchanged on every other
  board, the C3's in `platformio.ini` with about a quarter left over): index
  writer 8 to 5 KB (3.1 used), headless UI 4 to 3 KB (1.7 used with console
  work), internet probe 4 to 3 KB (2.3 used), API server 6 to 5 KB (3.5
  used), Reticulum 8 to 6 KB (4.7 used, signature checks included). The
  Reticulum checks stay on its task: the cheap filters before them already
  throw away 99.7% of what a hub delivers, and moving the rest to idx_task
  would cost a queue of 500-byte frames to save what the stack size saves.
- **TCP buffers** at five 536-byte segments each way (`2680`; lwIP refuses
  less than 2,440 and keeps its 5,760 default without a word).
- **The statistics blob borrowed**, not two static copies (5.6 KB).
- **Config values in blocks their own size** instead of 80 bytes per key
  (about 5 KB; xprs_config.c says why a block is never freed).

Built for the board, the C3 with Reticulum holds 112,824 bytes of static
RAM, less than the 113,864 it held without it. What is still to measure on
the board itself: the BLE receive task (8 KB), and WiFi's and the BLE
controller's own memory beside the hub link.

### A directed answer goes where the asker can hear (2026-10-25)

A phone at home asked the T-Deck for the rooms' history over Bluetooth. The
C3 beside it relayed the ask over ESP-NOW, that copy arrived first, and the
whole answer -- `202`, twelve packets, `206` -- went out on ESP-NOW, a radio
no phone has. The Bluetooth copies of the same ask arrived a second later and
were dropped as repeats (one answer per command id), so the station's log
read as a complete, correct replay while the phone heard nothing. The symptom
on the phone: only what arrived live, never what was said while away.

XPRS.md 12.0 already rules it: the arrival bearer is a default, not a
constraint, and a station that cannot tell which path reaches the asker
answers on every bearer. `reply_lanes()` is that rule: the arrival bearer,
plus the local bearer the device table last heard the asker on, or every
local bearer when the asker is unknown; LoRa and Reticulum keep their own
lane. Every `t:result` (`idx_result_m`, `ota_answer`) and every replayed page
goes through `reply_air()`. Checking it: `/api/log` shows `replay on ble:`
beside `replay on espnow:` for a phone's ask; before, only the second.

### Firmware from the publisher's folder, over Reticulum (2026-10-25)

`common/xprs_fwfetch` makes a station update itself from the folder the
project publishes (`docs/plan-firmware-folders.md`, XPRS.md 7.7.3, 11.2,
11.8): every six hours it asks an archive `cmd:history kind:file
only:X1WATT` (the callsign the publisher's key derives), believes a `t:file`
only when it verifies against the pinned `fwkey`, takes the newest
`<board>-<version>.bin` tagged with its channel, asks the archive for it
with `cmd:file`, opens a link to that station's `xprs/files` destination and
streams the resource into the OTA slot, then installs under 11.8's rollback.

Nothing is configured: a published image pins the project's publisher key
(`common/xprs_ota/fw_publisher.h`) on first boot, `fwauto` defaults to on and
`fwchan` to `stable`. An operator may pin another key (`cfg set fwkey`), pick
`beta`, or switch it off. The holders are the XPRS apps and servers around
the station, which keep every release automatically (the core's
FirmwareMirrorService, run by the app and the server alike) and deposit the
publisher's descriptions with their archives. A holder re-airs a
description with its own name in `via:`, and the fetcher asks, in order,
the publisher, up to three stations from that `via:`, the archive that
replayed it and any archive (`holder_at`, `XFW_HOLDERS`).

Two things that kept a C3 from updating on 2026-12-19, both worth knowing
when a board says `nobody addressable yet` or `nobody else to fetch`:

- **The hub must pass unstamped traffic.** A board stamps neither its
  announces nor its path requests. rns.wisco.network runs Python RNS 1.6.2,
  which drops both, so a board whose only hubs were wisco and sydney was
  connected and never findable: xprs.dev/in/<call> said no archive could be
  reached and fwfetch found nobody. `XRNS_DEFAULT_HUBS` has hub1.xprs.dev
  first since 0.7.14; boards on older images need `cfg set rns_hub` or a
  local update.
- **Holding the description is not holding the image.** The archives kept
  the publisher's `t:file` lines and answered `404 m:try X1WATT`, which the
  fetcher does not follow; the phone that held the bytes re-aired without
  `via:`, so nothing named it.

Watching it: `/api/status` carries `fwfetch` (publisher, channel, the best
image seen, the state of a fetch, counters) and `/api/log` shows `fwfetch:`
lines. A station built on the bench without `fw_secrets.h` pins the project
key as well; the T-Deck at home showed `publisher=X1WATT` after this landed.

## Validating on the device

### Screenshots of a screen board, and walking its panels (2026-10-24)

`curl -s http://<ip>/api/screen -o shot.bmp` is the screenshot (docs/API.md).
Two things to know before trusting one:

- **A full frame takes seconds, not microseconds.** On the T-Deck a 320x240
  capture measured 8.2 s: every row is a hand-off between the UI task and the
  HTTP task plus a TCP chunk on a WiFi shared with BLE and ESP-NOW. The whole
  capture used to have a 5 s deadline, so every capture past five seconds came
  back as a clean HTTP reply cut off at a different row -- it looked like the
  network. The ceiling is 30 s now, and what stops a capture early is the first
  row nobody takes within 2 s, after which every remaining slice returns at
  once (`cap_slice` in `xprs_app.c`). A truncated BMP is a bug; report it.
- **Walk panels with the console keys, and mind the composer.** `1`..`7` jump
  to a panel over the USB console. On a board with a keyboard, the Chat panel
  sends printable keys into the composer -- a script that steps 1..7 types its
  own digits into a draft. Press Escape (0x1b) to drop the draft and go home,
  then jump straight to the next panel. `U`/`D` (uppercase, kept out of the
  composer) move table selections; the chat room rail answers only the
  trackball and touch.
- **A capture can land between two halves of a render.** The table is filled
  before the title flag is read, so a capture taken right after a panel change
  can show the new rows under the old title. On the glass the title follows on
  the next UI tick; wait a few seconds before judging a title.


- **Opening `/dev/ttyACM0` reboots the board.** `monitor-capture.sh` asserts DTR
  whether or not `-r` is passed, and the board needs ~28 s afterwards before it
  is on the network again. A probe sent during a capture hits a rebooting
  device, and the result means nothing. The M5Stack's CP2104 (`/dev/ttyUSB0`)
  does the same on every `open()` regardless of pyserial's pre-open DTR/RTS
  settings -- open once, ride out the boot (~45 s to WiFi), keep the port open
  for the whole session, and drive everything else over the network.
- So **measure over the network** -- ping, curl, UDP -- with no serial open. Use
  serial only for facts that are only visible at boot: heap sizes, "HTTP server
  started", WiFi disconnect reasons.
- Reachability is the honest metric for anything touching the radio. One ping a
  second for three minutes, reported as *n* of *m*, is what turned a week of
  plausible theories into the table above.
- Change one thing at a time and keep the baseline. Four radio settings were
  changed on a wrong hypothesis before an A/B against `FEATURE_SDCARD=0` showed
  where the problem actually was.
- **A screenshot proves the FRAMEBUFFER, not the panel.** `xui_framedump()` (the
  `S` serial key, decoded by `tools/scripts/framedump.py`) emits its base64
  *inside* `lcd_flush_cb`, immediately before `st7789_flush()`. So a perfect
  320x240 image off the UART says LVGL rendered and the flush callback ran; it
  says nothing about what the glass received. When a panel is dark and the
  screenshot is fine, the fault is below that line -- SPI, chip select,
  backlight, or panel power. `TDECK_PANEL_SELFTEST` in
  `models/tdeck/firmware/src/board.h` (default 0) paints red then green straight
  from `st7789_fill_color()`, below LVGL, which is the bisect that separates the
  two in one boot.
- **"Every subsystem is up" does not include the screen.** `xprs_health`'s
  roster covers what has been `xh_expect()`ed, and the UI task is not in it, so
  `station up: ...` is silent about a dark panel. Do not read it as one.
- **The e-paper board's controller was filtering scan duplicates by address**
  (`CONFIG_BT_CTRL_BLE_SCAN_DUPL=y`, `SCAN_DUPL_TYPE_DEVICE`, in its
  generated sdkconfig and nowhere in its defaults): a fixed-address phone
  reported once per boot, then never. Off now, like every other board, and
  the default is written down in `sdkconfig.defaults` where a regenerated
  file cannot lose it.
- **A tinynimble board that hears every station and no phone is not out of
  range.** 2026-09-05: X3DCK0 sat next to X1VCVM at -42 dBm for a day and
  never listed it, while the M5Stack across the room did. An HCI LE Extended
  Advertising Report carries at most 229 bytes of data; a phone's beacon is
  248, so the controller delivers it as a CHAIN of reports with Data_Status
  "incomplete, more to come" then "complete". NimBLE's host joins them;
  `tn_hci_feed_evt` handed each piece to the bearer as a report of its own,
  the AD walk found a length its piece could not satisfy, and dropped it with
  no counter. Station beacons are ~135 bytes and never chain, which is why the
  fault looked like a phone problem. Joined in tinynimble now; the alive line
  says `chain=<joined>/<lost>`, and `lost` climbing is the controller giving
  up, not the join. Read Data_Status before trusting any report decoder.
- **A dark T-Deck that enumerates on USB and prints nothing to `cat` may be
  running somebody else's firmware.** 2026-09-04: the bench T-Deck was found
  dark -- no splash, no way to tell on from off -- and the reflex was to bisect
  the display code. The boot log settled it in one line: `Project name:
  tinynimble_probe`. It had been flashed as the GATT peer for the P1-Pro
  bring-up (TODO: "remember to reflash the T-Deck back to the station
  afterwards") and never flashed back; the probe has no display code and its
  own single-`factory` table. Read `Project name` / `App version` in the boot
  log BEFORE touching anything. Note `cat /dev/ttyACM0` showed 0 bytes: the
  native USB-serial-JTAG console needs the port opened with DTR/RTS driven
  (pyserial, `pio device monitor`), not a bare `cat`. Restoring the station
  is the three-write move above -- bootloader, table, app -- plus
  `erase_region 0xF000 0x2000`, and NVS keeps the callsign.
- **A failed upload can leave a board that looks broken.** A `pio run -t upload`
  that dies partway (the S3's native USB-JTAG re-enumerates, and the port can
  come back as a DIFFERENT `/dev/ttyACM*` than it left on) leaves a half-written
  image: dark screen, or no USB device at all. Reflash before diagnosing
  anything. Confirm the board by MAC (`esptool.py chip_id`) rather than by port
  number, and remember `platformio.ini` pins ONE T-Deck's `upload_port` by id --
  the second T-Deck on the bench needs `--upload-port` given explicitly.

### Open

- SD-backed HTTP endpoints (`/api/xprs`, and the pre-existing `/api/beacons`)
  time out in longer runs even though httpd starts cleanly with ~104 KB free.
  Not diagnosed.
- Reachability has been measured at 178/182 and, an hour later on the same
  firmware, 0/70 with the STA failing to associate (reasons 202/205). Whether
  that is the access point or a late regression is unresolved -- re-measure
  before trusting a single run.

### Setting a station up over the air: what the receive path may do (2026-09-12)

A `cmd:set` is a secp256k1 verify before it is anything else, and the
verify runs on idx_task. Three rules, each from a fault:

- **The receive path parks; it never verifies.** `identity_heard()` used to
  run `xprsid_verify` on the bearer callback that heard the `t:identity`,
  which on Bluetooth is the NimBLE host task with its 5 KB stack. It parks
  one identity now (`s_ident`) and `identity_apply()` checks it on idx_task.
- **A sender whose commands do not verify stops being parked.** Anyone can
  air `t:command d:<us> cmd:set` and make idx_task do a curve operation per
  packet; six unverifiable ones from one callsign in ten minutes and the
  next is dropped on the receive path (`s_setbad`). An owner's commands
  verify and cost no strike, however often the phone re-airs them.
- **Measure the stack you added to.** `cmdset_apply` is the deepest frame
  idx_task has (parse, open the sealed body, verify, sign, answer). The
  high-water mark is read after each one and printed on the `alive` line as
  `idx=`: 2,400 bytes of 8,192 never used after a claim on the T-Dongle.
  Its 592-byte field table is a static owned by the task, not a local.

**Every beacon carries the stability account.** `t:observation` on every
bearer now says `uptime:` and `lifetime:` (and `mail:` when any is held),
the way XPRS.md 15.5's own example does, so a phone's station screen has
them from the first beacon rather than from a `cmd:zdiag` only its owner may
send. `lifetime:` is service time across restarts, kept in NVS (`xprskey`,
`life_s`) and written every ten minutes, and the first `t:service` (firmware,
records) goes out twenty seconds after boot instead of ten minutes in. One
rendering for both, `xdiag_qty_word()`: `45m`, `26h`, `9d`.

And the one that is about the owner rather than the attacker: **keep the
network that worked until the new one joins.** A wrong password sent over
the LAN replaced the working credentials, and the `500` left by a link the
board no longer had. `s_wjoin` keeps the previous ssid and password while a
join runs, goes back to them after three failures or thirty seconds, and
answers from there.

### Diagnostics over the air, rehearsed

With the dongle as gateway and a deck on ESP-NOW, consoles unread:
`tools/xprs_cmd.sh ... --cmd zdiag` answers in one frame; `--cmd zlog
zq=health` pages newest-first and closes with `200`; the seventh page in
an hour is `429`; the same signed wire twice re-airs the first code. A
`-DXDIAG_TEST_HOOKS` build's `cfg zpanic` reboots into a beacon carrying
`zc:`, and `--cmd zcore` plus `tools/xprs_bt.sh` names the line. `cfg
zhang` is the interrupt-watchdog shape: if a board does not come back from
it, the panic path itself is the bug, and that is what to chase.

## A browser visitor is a station (2026-11-08)

A person chatting through the hotspot page used to be invisible to the
archive: `api_send_wire()` aired their packets and filed them, and nothing
else happened. Nobody could leave them a private message for later, and no
other archive could route to them. What changed, and where the RAM went:

- **Heard on `lan`, through the API.** `api_heard()` runs on the httpd task
  with RAM-only work: the devices row (`xst_dev_mark_api`: the freshest
  hearing came through the API, a local flag, never a wire word), the
  receipt park, and a one-slot park `s_apih` that idx_task turns into the
  gossip note (our LAN is its own witness, 12.9.4) and a touch of the served
  table. `/api/session` proving a key is the same hearing
  (`xprs_api_cfg_t.visitor_heard`). The `link:lan` observation deposited with
  the archives lists the visitor in `hears:`. The held-mail release trigger
  (`s_rel`) skips a callsign whose freshest `lan` row is the API: the page
  pulls, a LAN re-air would reach every station but them.
- **Mail over HTTP belongs to its two parties.** `history_common()` sets
  `asker` from the session and `trusted` only for the owner (`owner` policy
  key) or the web chat's administrator; `/api/xprs/mail` wants a session for
  that callsign. The old "whoever reaches the API owns the station" was
  written for the operator's LAN, not for a hotspot full of strangers.
- **The honest `mail:`.** `xprsindex_mail_count()` counts mail TO a callsign
  (`xprsidx_query_t.to`), never the author's own words or a `hears:` mention,
  minus what `acked_has` says was acknowledged. A T-Deck used to beacon
  `mail:99`.
- **Whom the station serves.** `/api/session` answers `holders`, `offer` and
  `mail` (`api_session_extra`); offering records the visitor in the index's
  served table (`served.txt`, 16 rows without PSRAM, 64 with, LRU) so their
  mail is class 3 from that moment while the page signs the `t:mailbox`
  that other archives learn from. `xprsindex_holders_for()` answers "who
  holds for X" from the verified declarations (narrowest active window,
  9.12.1) with this station first when it serves X.
- **Declarations after the verifier.** `xi_decl_note_rec()` runs on the task
  that judged the record and only when the signature held; it keeps the
  identifier (for `remove:mailbox r:`), the `hold:` list, this station's
  place in it and the window. `decl.txt` is v2 (`from id pos since until ts
  hold`); v1 lines (a bare declarer) still load as naming us.
- **The deposit.** A served visitor's directed message, receipt or file
  description sits in `s_vdep` (four slots, ~1 KB, claimed with the archive
  buffers) and goes verbatim to the configured `archivers` over Reticulum
  after 30 s unacknowledged (12.8.3 step 1): the browser is the station that
  leaves.
- **`via:` on a re-aired visitor packet.** The station's own radios transmit
  somebody else's packet: that is custody, and `xprs_append_via()` adds the
  station's callsign (the page leaves the room). Without it every neighbour
  wrote the visitor into its gossip as directly heard. A packet with no room
  goes out bare and `s_via_nofit` counts it.
- **Federation.** `GET /api/xprs/dir` renders the XDIR1 listing (the
  announcement carries no `file:`: no `cmd:file` on the radio, 12.9.4). Every
  six hours a deep catch-up peer is asked `cmd:history kind:mailbox` for the
  day's declarations (12.9.5), outside the watermark chain. A miss names
  holders before hearers in `m:try`.
- **Peer keys.** `s_peers` is 64 with PSRAM, 32 without, and when full the
  key least recently asked about goes (not an archive we lean on, a served
  visitor, or the owner): the 33rd hotspot visitor used to get a 409 for as
  long as the station stayed up.

Cost on the T-Dongle: about 4 KB of heap (the two index tables and the
deposit ring), nothing new on a radio task's stack.

## Known gaps / next steps

- Legacy T-Dongle firmware (`xprs_ble_hello`) knows nothing of `am:`/`?ACK`/
  `ENC1:`/0x4D -- fine as long as it's used for legacy-only deployments.
- GATT multi-parcel RX is unimplemented in the legacy firmware (single parcel
  only). rns_ble5 HAS a full MSP GATT server since M2 (`src/gatt_mesh.c`):
  FFE0/FFF1/FFF2, legacy connectable advert on ext-adv instance 1
  (NIMBLE_ROLE_PERIPHERAL=y, MAX_EXT_ADV_INSTANCES=2, MAX_CONNECTIONS=1),
  notify TX ring paced by NOTIFY_TX + 5 s in-flight watchdog, idle-central
  reaper, SD bulk spool at /sdcard/mesh/bulk with a RAM-FIRST index (the FAT
  VFS readdir deadlocks against concurrent SD writers -- never walk the dir
  outside boot), console `sendfile <to> <path>` / `transfers` / `recv`
  (base64 file upload over USB) / `advon|advoff` / `scankick` / `wifioff`.
  TRAPS: CONFIG_BT_CTRL_BLE_SCAN_DUPL must be n (the controller dedups scan
  reports BY ADDRESS -- fixed-address phones are reported once per boot and
  then never again); NimBLE may fail to route connection GAP events to the
  adv-instance callback -- register a ble_gap_event_listener instead; an ESP
  reset does NOT power-cycle a wedged SD card (physical replug only).
- Beacon carries the [pending_msgs][pending_bulk] trailer since M2; the
  have-digest bloom stays empty on the dongle (a carrier receives no 1:1s).
- Duplicate-delivery edge: SCF re-air more than ~60 min after the receiver
  already got the message can re-show it (phone content-dedup window) -- the
  `?ACK` purge covers the normal case.
- The old `xprs_mesh` component is the DISABLED ESP-WIFI-MESH bridge
  (`FEATURE_MESH=0`), unrelated to the BLE street mesh -- don't confuse the two.

### A C3 that answered a page in 47 seconds: three causes, one after another (2026-11-23)

Seen from a browser as every request failing for the first half minute of a
visit, and from a prompt as two pings in five lost. Each cause hid the next.

1. **Bluetooth stepped back late, and came back during the visit.** With the
   controller up the board had 9 to 21 KB free (largest block 5.6 KB) and
   lost 20 to 42 % of pings; stepped back it had 48 KB and lost none. The
   step back was evaluated below the drain of the heard-packet queue in
   `idx_task`, and on a busy bench that queue never empties: it came 45 s
   after the visitor. And the hold was taken per CONNECTION
   (`api_session_open`), while the page polls on one connection it keeps
   open, so Bluetooth returned a minute into the visit. Now looked at inside
   the drain, once a second, and `history_common` renews the hold.
2. **Retiring a segment held the store for 48 s.** `store held 48003 ms by
   xi_writer_task`, every fifty seconds: the web server has one task, and a
   history request waited for the whole carry-forward. `xi_evict_breathe`
   lets the store go every other record.
3. **The store never shrank.** 250 of a segment's 256 records were mail for
   strangers (anything with a `d:`, and a bench full of stations asking each
   other for history is mostly that), all carried forward, so the next
   segment went fifty seconds later, for ever. Class 2 is now carried only
   up to half a segment, counting what class 3 needed, the newest first.

Measured after, same bench, a page-style poll every three seconds for three
minutes: mean 0.39 s, worst 4.5 s, 2 of 51 over two seconds, 3 % of pings
lost (before: 34 to 47 s for the first request, 20 to 42 % lost).

How it was found, which is the reusable part: `XI_LOCK`/`XI_UNLOCK` now
remember who holds the store and log `store held N ms by <function>` for a
second or more. The board's log ring is too small under load to keep that
line; read it from the serial port (`cat` on the USB-JTAG port did not
reset this board).

Also found on the way: one packet stamped 2106 became the store's "newest",
and every catch-up asked for history since 2106 (`xi_ts_future`).
