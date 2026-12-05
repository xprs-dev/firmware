# XPRS HTTP API

The XPRS firmware provides an HTTP API for device status, configuration, and control. The API is available when the device is connected to WiFi.

## Base URL

When connected to WiFi as a station:
```
http://<device-ip>/
```

When in AP mode (setup):
```
http://192.168.4.1/
```

## Endpoints

### WiFi Configuration

#### `GET /`

Returns the WiFi configuration page (HTML form).

**Response:** HTML page with WiFi setup form.

Used during initial device setup when the device is in AP mode.

---

#### `POST /connect`

Submit WiFi credentials to connect to a network.

**Content-Type:** `application/x-www-form-urlencoded`

**Parameters:**
| Parameter | Type | Required | Description |
|-----------|------|----------|-------------|
| `ssid` | string | Yes | WiFi network name (max 32 chars) |
| `password` | string | No | WiFi password (max 64 chars) |

**Example:**
```bash
curl -X POST http://192.168.4.1/connect \
  -d "ssid=MyNetwork&password=secret123"
```

**Response:** HTML success page. Device will attempt to connect to the specified network.

**Side Effects:**
- Credentials are saved to NVS for auto-reconnection on reboot
- Device will disable AP mode and connect as a station

---

### Status Endpoints

#### `GET /status`

Basic status check endpoint.

**Response:**
```json
{
  "status": "ok",
  "device": "xprs"
}
```

---

#### `GET /api/status`

Full device status with station information. Only available when Station API is enabled (after WiFi connection).

**Response:**
```json
{
  "station": {
    "callsign": "ESPAB12",
    "name": "XPRS Station",
    "version": "1.0.0",
    "uptime": 3600,
    "clients": 0
  },
  "wifi": {
    "status": "connected",
    "ip": "192.168.1.50"
  },
  "sensors": {
    "temperature": 23.5,
    "humidity": 45.2
  },
  "sdcard": {
    "mounted": true,
    "capacity_gb": 7.45
  },
  "heap": {
    "free": 245632
  }
}
```

**Headers:**
- `Access-Control-Allow-Origin: *` (CORS enabled)

**Example:**
```bash
curl http://192.168.1.50/api/status
```

---

### WebSocket (Planned)

#### `WS /ws`

WebSocket endpoint for real-time communication with connected clients.

**Status:** Not currently enabled. Requires `CONFIG_HTTPD_WS_SUPPORT=y` in sdkconfig.

**Planned Message Types:**

**Client -> Server:**
```json
{"type": "HELLO", "callsign": "CLIENT1", "nickname": "User", "platform": "Android"}
```

```json
{"type": "PING"}
```

**Server -> Client:**
```json
{"type": "HELLO_ACK", "success": true, "message": "Welcome"}
```

```json
{"type": "PONG", "timestamp": 1234567890}
```

---

## Station API

The Station API provides information about the XPRS device acting as a local "station" that clients can connect to.

### Callsign

Each device has a unique callsign generated from its MAC address (e.g., `ESPAB12`). This identifies the station on the network.

### Client Management

The station can track up to 8 connected clients (via WebSocket when enabled). Each client has:
- `callsign` - Unique client identifier
- `nickname` - Display name
- `platform` - Client platform (Android, iOS, Linux, etc.)
- `connected_at` - Connection timestamp
- `last_activity` - Last message timestamp

---

## Error Responses

### HTTP 400 Bad Request

Missing or invalid parameters.

```json
{"error": "Missing SSID"}
```

### HTTP 500 Internal Server Error

Server-side error.

```json
{"error": "Failed to process request"}
```

---

## Usage Examples

### Python

```python
import requests

# Get device status
response = requests.get('http://192.168.1.50/api/status')
status = response.json()
print(f"Callsign: {status['station']['callsign']}")
print(f"Uptime: {status['station']['uptime']}s")
print(f"Temperature: {status['sensors']['temperature']}C")

# Configure WiFi (when in AP mode)
requests.post('http://192.168.4.1/connect', data={
    'ssid': 'MyNetwork',
    'password': 'secret123'
})
```

### JavaScript

```javascript
// Fetch device status
fetch('http://192.168.1.50/api/status')
  .then(response => response.json())
  .then(status => {
    console.log(`Callsign: ${status.station.callsign}`);
    console.log(`Temperature: ${status.sensors.temperature}C`);
  });
```

### curl

```bash
# Get status
curl http://192.168.1.50/api/status | jq

# Configure WiFi
curl -X POST http://192.168.4.1/connect \
  -d "ssid=MyNetwork&password=secret123"
```

---

## Device Modes

### AP Mode (Setup)

When no WiFi credentials are saved or connection fails, the device starts in Access Point mode:
- SSID: `xprs-setup`
- Password: (none - open network)
- IP: `192.168.4.1`

Connect to this network and navigate to `http://192.168.4.1/` to configure WiFi.

### Station Mode (Connected)

After successful WiFi connection, the device:
- Obtains an IP address via DHCP
- Starts the Station API server on port 80
- Exposes `/api/status` and `/ws` endpoints

---

## APRS API (KV4P only)

These endpoints are only available on the KV4P board, which has an SA818 radio module with full APRS TX/RX capability. The radio is shared — all messages are visible to all connected clients.

### `GET /api/aprs?since=<id>`

Returns APRS messages with id greater than `since`. Omit `since` or pass `""` to get all messages.

**Response:**
```json
{
  "epoch": "K",
  "latest_id": "K42",
  "count": 3,
  "messages": [
    {
      "id": "K40",
      "timestamp": 1709312400,
      "from": "N0CALL",
      "to": "APRS",
      "message": "!4903.50N/07201.75W-PHG2360",
      "raw": "N0CALL>APRS,WIDE1-1:!4903.50N/...",
      "beacon": true,
      "beacon_count": 15,
      "outgoing": false
    }
  ]
}
```

**Epoch-prefixed IDs:** Each message ID is prefixed with a random uppercase letter (A-Z) chosen at boot. This letter is the "epoch" — it changes on every reboot or reflash. When a client polls with `since=K5` but the device epoch is now `M`, the server knows the index was reset and returns all messages. The `epoch` field in the response can also be used to detect resets.

**Beacon deduplication:** Repeated position/status beacons from the same callsign with identical content are deduplicated. The `beacon_count` field shows how many times the beacon was received. The message's `id` is bumped on each repeat so it appears as "new" when polling with `since`.

**Store capacity:** 128 messages in a circular buffer. When full, the oldest message is overwritten.

**Example:**
```bash
# Get all messages
curl http://192.168.5.1/api/aprs

# Poll for new messages since ID K42
curl http://192.168.5.1/api/aprs?since=K42
```

---

### `POST /api/aprs`

Send an APRS message via the SA818 radio. Messages longer than 67 characters are automatically split into multiple APRS frames with `[1/N]` prefix.

**Content-Type:** `application/x-www-form-urlencoded`

**Parameters:**
| Parameter | Type | Required | Description |
|-----------|------|----------|-------------|
| `from` | string | Yes | Sender callsign (max 16 chars) |
| `to` | string | Yes | Destination callsign (max 16 chars) |
| `message` | string | Yes | Message text (max 500 chars) |

**Multi-part splitting:**
- Messages up to 67 chars are sent as a single APRS frame (no prefix).
- Messages longer than 67 chars are split into parts of 61 chars each, prefixed with `[1/N] `, `[2/N] `, etc. (6-char prefix + 61-char payload = 67-char APRS limit).
- Maximum 500 chars input = up to 9 parts.
- Each part is stored and transmitted independently.

**Response:**
```json
{"ok": true, "parts": 3, "queued": 3}
```

**Error Response:**
```json
{"ok": false, "error": "TX failed"}
```

**Example:**
```bash
# Short message — single part
curl -X POST http://192.168.5.1/api/aprs \
  -d "from=MYCALL&to=THEIRCALL&message=Hello"

# Long message — automatically split into multiple parts
curl -X POST http://192.168.5.1/api/aprs \
  -d "from=MYCALL&to=THEIRCALL&message=This+is+a+long+message+that+exceeds+the+67+character+APRS+limit+and+will+be+split+into+multiple+parts"
```

---

### `GET /api/aprs/status`

Returns APRS radio status.

**Response:**
```json
{
  "enabled": true,
  "frequency": 144.800,
  "tx_supported": true,
  "total_rx": 123,
  "total_tx": 5
}
```

**Fields:**
| Field | Description |
|-------|-------------|
| `enabled` | Whether the radio is powered on |
| `frequency` | Current APRS frequency in MHz |
| `tx_supported` | Whether APRS TX is supported (requires audio_out pin) |
| `total_rx` | Total received APRS frames (including deduplicated beacons) |
| `total_tx` | Total transmitted APRS messages |

**Example:**
```bash
curl http://192.168.5.1/api/aprs/status
```

---

#### `carry` in `GET /api/status` (a firmware carried for another station)

`null`, or what this station is delivering for its owner
(docs/update-carriers.md 2.2):

```json
"carry": {"to": "X3S7S8", "ver": "0.7.0-beta.2", "phase": "blob",
          "done": 312, "of": 640, "air_s": 120, "share_s": 180,
          "code": 0, "m": ""}
```

`phase`: `fetch` (getting the image from the publisher's folder), `chan`
(moving the target to XPRS LoRa), `offer` (its `cmd:update` aired), `lane`
(waiting for its START), `text`/`query` (`cmd:zfw` chunks, `cmd:zfwq`), `blob`
(XBLOB-L blocks), `done`, `failed`. `done`/`of` count chunks or blocks;
`air_s`/`share_s` are this transfer's airtime in the rolling hour and its
share of the hour's budget (half on XPRS LoRa, a quarter on someone else's
channel). `code`/`m` are the final report once it ended. The owner is told
the same with `t:result` (202 accepted, 206 progress at most once a minute,
429 waiting for airtime, 200 the target took it, 4xx/5xx why not).


## OTA Firmware Update (KV4P only)

Over-the-air firmware updates via HTTP. The device uses a dual OTA partition scheme (A/B) — new firmware is written to the inactive slot, validated, then the device reboots into it.

**Note:** The first flash after enabling OTA must be via USB (partition table change). After that, all updates can be done over HTTP.

### `GET /ota`

Firmware update web page with file picker, upload progress bar, and reboot polling.

**Response:** HTML page.

---

### `GET /api/ota/status`

Returns current firmware version and partition info.

**Response:**
```json
{
  "version": "1.0.0",
  "partition": "ota_0",
  "ota_ready": true
}
```

| Field | Description |
|-------|-------------|
| `version` | Current firmware version string |
| `partition` | Active partition label (`ota_0` or `ota_1`) |
| `ota_ready` | Whether an OTA update partition is available |

**Example:**
```bash
curl http://192.168.1.94/api/ota/status
```

---

### `POST /api/ota`

Upload a firmware binary to flash. The binary is streamed in chunks, written to the inactive OTA partition, validated, and then the device reboots.

**Content-Type:** `application/octet-stream`

**Body:** Raw firmware `.bin` file.

**Response (success):**
```json
{"ok": true}
```
Device reboots ~500ms after sending the response.

**Error Responses:**
```json
{"error": "No OTA partition available"}
{"error": "Firmware too large for partition"}
{"error": "Invalid firmware image"}
{"error": "Flash write failed"}
{"error": "Validation failed: <reason>"}
```

**Examples:**
```bash
# Upload via curl
curl -X POST http://192.168.1.94/api/ota \
  -H "Content-Type: application/octet-stream" \
  --data-binary @esp32/firmware/xprs-KV4P-HT.bin

# Upload via web browser
# Navigate to http://192.168.1.94/ota
```

**Partition size limit:** ~1.9MB (1,966,080 bytes). Current firmware is ~1.6MB.

---

## Rate Limiting

There is no rate limiting implemented. For polling `/api/status`, a reasonable interval is 1-5 seconds.

---

## Security Considerations

- The HTTP API has no authentication
- WiFi credentials are stored in NVS (non-volatile storage)
- CORS is enabled (`Access-Control-Allow-Origin: *`)
- Intended for local network use only

For production deployments, consider:
- Adding API authentication
- Using HTTPS (requires certificate configuration)
- Restricting CORS origins

---

### Sending a packet

#### `POST /api/xprs/send`

Airs one XPRS packet composed by the caller. The caller owns the packet,
including the `f:` it wrote; the station validates (XPRS.md section 4) and
transmits.

**Body:** JSON, or the packet as plain text.

```json
{"wire": "t:message f:X3GSLC d:X16JK8 ts:2026-08-30_16:00:00 m:hello",
 "bearer": "lora"}
```

| field | |
|---|---|
| `wire` | the packet, at most 250 bytes |
| `bearer` | optional. `lan`, `espnow`, `lora`, `ble` or `rns`: put the packet on **that medium and no other**. Absent: every bearer the station has. |

A GET works too, for clients that cannot POST: `?wire=<urlencoded>&bearer=lora`.

**Response:**

```json
{"ok": true, "id": "3f0a1c", "bearers": "lora", "wire": "t:message ..."}
```

`bearers` names what actually took it. A `bearer` the station does not
recognise is a `400 unknown bearer`; one it lacks, or that refused, is a
`503 that bearer did not take it`.

**Why `bearer` exists.** A station repeats what it hears from one medium onto
the others, and the only way to prove that a packet reached the LAN *by way
of* two other stations is to be certain it did not also leave on the LAN.
Before this the bench did that by switching radios off in the config, or by
rebuilding a board with a bearer compiled out -- and every such test left a
board in a state that was not the shipped one. Now:

```sh
curl -s http://192.168.178.133/api/xprs/send \
  -d '{"wire":"t:message f:X3GSLC ts:2026-08-30_16:00:00 m:chain test","bearer":"lora"}'
```

puts the packet on LoRa alone, and what arrives on the LAN carrying
`via:X54W6W,X3WWAJ` was carried there by the SenseCAP and the T-Dongle.

## GET /api/screen

What the panel is showing, as a BMP: a 54-byte header and 24-bit pixels,
top-down. `image/bmp`, so a browser opens it and `curl -o shot.bmp` keeps it.

```sh
curl -s http://192.168.178.133/api/screen -o shot.bmp
```

404 on a board with no screen. The frame is captured by the task that owns
LVGL and streamed by the HTTP task a segment at a time, so it costs the
station one row of scratch rather than a framebuffer -- but it is still a
transfer of `width x height x 3` bytes, and a board with only a few kilobytes
of free heap (the Heltec V3) will often fail to finish it. There the UART
framedump (`tools/scripts/framedump.py`) is the reliable one.

## What a station does with a packet it hears

One rule, in `bridge_out()` (`common/xprs_app/xprs_app.c`): a packet heard on
any bearer is offered to **every other bearer this station has**, and re-aired
on the one it arrived on when this station digipeats.

| switch | default | what it holds |
|---|---|---|
| `bridge_on` | yes | carrying between bearers at all |
| `igate_on` | yes | the LAN leg specifically -- the one that reaches the internet |
| `digi_on` | **yes** | re-airing on ESP-NOW and LoRa, the media that were heard on |
| `digi_ble_on` | yes | the same for Bluetooth |
| `echo_on` | yes | the carousel below |
| `echo_quiet_ms` | 12000 | how silent a bearer must be before an echo |
| `echo_gap_ms` | 20000 | how long between this station's echoes on one bearer |

### Reaching whoever was not listening

A relay only helps the stations that were in range at the time, and on
Bluetooth people walk. Each station keeps the **last ten messages** (only
`message`, `sos` and `warning` -- beacons repeat themselves) and, whenever a
bearer has heard and said nothing for `echo_quiet_ms`, airs one of them
again, verbatim: the same wire it relayed, `via:` and all, so a station that
already carried it is still in its own path and stays quiet while a new
arrival hears it for the first time.

Live traffic always goes first. An echo is only considered on a bearer that
is idle, it is refused outright when the packet is already queued, and the
re-air queue is drained before the carousel is looked at. A new packet is
relayed immediately and then joins the ring.

### The hour and the reserve

The LoRa radio accounts for its real airtime (Semtech AN1200.13) over a
rolling hour, per region. The regions depend on the station's LoRa mode
(`lora_mode`, docs/lora.md "One radio, three networks"), because each mode is a
different channel. In `meshtastic` mode Meshtastic frames the station relays
or sends spend the same ledger.

`xprs` mode (SF7, 125 kHz, a full packet about 0.4 s):

| `lora_region` | channel | budget | reserve | note |
|---|---|---|---|---|
| `eu` (default) | 869.5 MHz | 10% = 360 s/h | 6 s | ERC 70-03 band g3, up to 27 dBm e.r.p. |
| `eu-g1` | 868.2 MHz | 1% = 36 s/h | 6 s | band g1, up to 14 dBm |
| `us` / `au` | 903.9 / 917.0 MHz | none | -- | 400 ms dwell per transmission |

`meshtastic` mode (LongFast, SF11, 250 kHz, a full frame about 2.1 s):

| `lora_region` | channel | budget | reserve | note |
|---|---|---|---|---|
| `eu` (default) | 869.525 MHz | 10% = 360 s/h | 21 s | ERC 70-03 band g3, up to 27 dBm e.r.p. |
| `us` / `au` | 906.875 / 919.875 MHz | none | -- | no dwell cap: no SF11 frame fits 400 ms, and Meshtastic applies none |

When the hour is spent, everything waits -- including this station's own
traffic, which queues at the front and goes when the window rolls -- except
`t:sos`, `t:warning` and `urg:urgent`, which may spend the reserve. Priority
packets also leave the queue first and are never evicted by ordinary ones.
Relays held too long are dropped (2 min ordinary, 10 min priority): a stale
repeat is not worth two seconds of a shared band.

The mode is changed live, with no restart: `cfg lora <mode>` on the console,
the T-Deck's Settings row, or an owner's `cmd:set lora:` (XPRS.md 11.10).
So is the channel: `cfg freq 433.900` (MHz or hertz) and `cfg region
eu-433`, the T-Deck's "LoRa channel" row, or an owner's `cmd:set freq:` /
`region:`. `lora.freq_hz` in the status is what the radio is on, not what
config asked for at boot.
`cfg survey [seconds]` listens on every mode in turn and reports who is
there, transmitting nothing while it runs. `cfg detect [seconds]`
(the T-Deck's "LoRa auto-detect" row) does the same sweep but
asks: one small packet on each mesh mode, so a repeater in reach answers
by carrying it. Listening alone cannot find a quiet network -- MeshCore
advertises hourly at best -- which is why auto-detect exists. With no
figure each network waits by its own contention rule (meshcore 8 s,
xprs 10 s, meshtastic 20 s, because its rule makes the CLOSEST node wait
longest), and every mode ends the moment it has an answer, so a station
with neighbours is done in a few seconds
(docs/lora.md, "Auto-detect"). Its `survey` block gains `asked` and
`relayed` per mode.

`cfg rotate meshtastic,meshcore` makes one radio serve both mesh
networks by taking turns, `cfg rotate` says what it is doing and `cfg
rotate off` stops it where it stands (also `[lora] rotate` / `rotate_s`,
and the T-Deck's "LoRa rotation" row). There is one receiver, so a
station on one network is deaf to the other while it is there, and
neither network holds anything for a node that was not listening: read
docs/lora.md section 10 before turning it on, because what it costs is
the point of it.

`cfg lora both` is the other answer to the same question: both networks at
the same time, on ONE channel somebody had to put them both on. It needs
PSRAM and it needs that channel (`[both] frequency`, `sf`, `bw_khz`,
`sync`), refuses itself by name when either is missing, and is mutually
exclusive with `rotate` -- `cfg rotate` refuses the word and switching into
`both` stops a running rotation. `cfg lora` with no argument prints the
channel, or says it is not set. Nothing stock is on that channel until
somebody moves it there, and neither foreign firmware lets its sync word be
changed, so read docs/lora.md section 11 first: what it costs is again the
point of it.

`/api/status` also carries `"nvs":{"recovered":N,"restored":K,"mirror":M}`: how many times over its life this board found its NVS unopenable and rebuilt it (`common/xprs_common/xprs_nvs_guard.c`), how many settings it put back from the mirror on this boot (-1: no rebuild this boot), and how many settings the mirror in the `phy_init` partition holds (-1: none yet; written ten minutes after boot, then only when a mirrored value changes, at most hourly). A rebuilt board also leaves the damaged partition in `/idx/nvs-lost.bin` for an offline rescue.

`/api/status` carries the mode, the ledger, and the last survey:
`"lora":{"mode":"meshtastic","region":"eu","freq_hz":869525000,"duty_ms":360000,`
`"spent_ms":...,"free_ms":...,"reserve_ms":21000,"held":...,"deferred":...,`
`"next_free_ms":...,"mt":{...},"survey":{...}}` -- `mt` is the Meshtastic
bridge's counters (its `obs` array counts Meshtastic positions and telemetry
turned into observations: `[out, capped, mqtt, stale, no_clock, settling,
bad]`, and its `pos` array our positions aired on Meshtastic: `[out, capped,
cleared]`, docs/lora.md section 8) and `mt_nodes` the names of up to six nodes it has heard,
both present only while the running mode SERVES Meshtastic, which in `both`
mode it does alongside MeshCore, so there a reader sees two bridges at once;
`mc` and `mc_nodes` are the same for MeshCore; `both` is
`{"freq_hz":869618000,"sf":8,"bw_khz":62,"sync":"0x12","preamble":16,`
`"mt":n,"mc":n,"xprs_mt":n,"xprs_mc":n,"either":n,"neither":n}` in that mode
and absent otherwise -- the last two are frames the classifier dropped
rather than guess at, and a rising `either` means the two networks are too
alike on that channel to be told apart; `rotate` is `{"slice_s":25,"turns":11,
"in_slice_ms":...,"modes":["meshtastic","meshcore"]}` while the station is
taking turns, and absent when it is not, with `mode` still naming the
network the radio is on this moment (`rx`, `opened`, `relayed`, `text_in`,
`text_out`, `dm_acked`, `dm_not_here`, `receipts`, `adverts_in`,
`adverts_out`, `unnamed`, `dropped`, `inbox_full` -- the last being packets
the worker never got to, which should stay at zero); and `survey` is `{"running":bool,"modes":{"<mode>":{"frames":n,"heard":[...]}}}`
once a survey has run. The strip's top bar reads `held 41s`
instead of `LoRa quiet` when the budget, not the band, is what is silent.
Config, all under `[lora]` in config.ini: `lora_mode` (`xprs`, `meshtastic`,
`meshcore` or `both`; the mode the station comes up in, changed live
afterwards),
`lora_profile` (`far`: SF9, `xprs` mode
only), `lora_region`, `lora_freq_hz`, `lora_duty_ms`, `lora_resv_ms`,
`lora_pace_ms`, `lora_local`, `lora_survey_s`, `lora_detect_s` (empty
means each network's own wait), `lora_rotate` (empty, or a list of modes
to take turns over) with `lora_rotate_s` (the shortest turn, 25 s), and
`lora_sf` /
`lora_bw_khz` for following neighbours onto a channel this firmware carries
no preset for (MeshCore's are regional and they change; empty means the
mode's own, and a radio set to another modulation is deaf to everyone on
the default); the Meshtastic keys under
`[meshtastic]` (`repeat`, `bridge`, `broadcasts_per_hour`, `nodeinfo_min`)
and the MeshCore ones under `[meshcore]` (`repeat`, `bridge`,
`broadcasts_per_hour`, `advert_min`), each read when the running mode serves
its network (docs/lora.md); `lora_sync` (hex, empty is the mode's own: the
only way to ask what this chip does with a mismatched sync word, since
neither foreign firmware exposes its own); and the shared channel under
`[both]` (`frequency`, `sf`, `bw_khz`, `sync`, `preamble`), which has no
defaults because there is no shared channel to default to.

### Which station repeats

On a bearer where several stations hear the same packet, 13.2.1 leaves one
standing: they all wait a random moment and the first to speak cancels the
rest. That wait is now graded by signal -- a station that heard the packet
faintly is at the edge of the sender's reach and its repeat covers new
ground, so it goes first; one that heard it loudly is standing beside the
sender and waits. Three quarters of the span is the grade and a quarter
stays random, so two stations at the same distance still do not collide.
The hop budget is **9** for every type (13.1): three was a corridor on a
bearer that carries tens of metres.

Nothing there decides whether a packet *should* travel: `xb_offer()` refuses one
already in the bearer's heard ring, one that already carries this station in
`via:`, and one whose hop budget (13.1) is spent.

Measured on the bench, 2026-08-31, on a Heltec V3 between a T-Deck and a
SenseCAP P1-Pro:

```
xprs:    lora  -35 dBm  56B  t:message f:X3GSLC ... m:bridge lora1
xprsble: aired 67B      ... via:X3H3MZ            m:bridge lora1
```

A packet that arrived over LoRa, on Bluetooth 850 ms later with this station
appended -- the leg that did not exist before, and the one that lets a phone
out of everybody's range be reached across a valley.
