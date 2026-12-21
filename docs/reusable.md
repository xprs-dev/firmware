# Reusable code in the XPRS firmware

Pieces written or found to be reused across boards and bearers. Reach for
these before writing a new one; add to the list when you write something with
reuse potential.

## Memory placement (the binding constraint is internal RAM — docs/esp32.md)

- **`xprs_big_calloc(n, size)`** — `common/xprs_common/include/xprs_psram.h`.
  Allocate a large CPU-only buffer PSRAM-first, internal-heap fallback, so it
  is not `.bss`. The allocation twin of the `XPRS_PSRAM_BSS` attribute. Use for
  any buffer big enough to matter on a board whose RF sample bank (xwifi) caps
  how far static data may grow. Host arm is plain `calloc`.
- **`XPRS_PSRAM_BSS`** (same header) — one-word attribute to move a large
  static into external BSS. Inert without PSRAM / off-target, so annotated code
  still builds everywhere. NOT for anything touched by an ISR, by DMA, or while
  flash is being written.
- **Bearer state as a pointer, allocated at `*_start`** — the pattern
  `xprs_bearer_lora` always used and now `xprs_bearer_now/_lan/_ble` too:
  `static xb_t *s_x;` + `if (!s_x) s_x = xprs_big_calloc(1, sizeof *s_x);` in
  start. Every `xb_*` entry is NULL-safe, so a never-started bearer behaves as
  before. Keeps 3.4 KB per bearer out of `.bss` under the bank ceiling.
- **File-scope array → `big_calloc` pointer** — `static T s_x[N];` →
  `static T *s_x;` + `s_x = xprs_big_calloc(N, sizeof *s_x)` at a boot hook.
  Every `s_x[i]` / `&s_x[i]` use site is unchanged (a pointer indexes like the
  array). Check first for `sizeof s_x` (becomes pointer size) and bare `&s_x`;
  `sizeof s_x[0].field` is fine. Fatal-on-fail at boot = no per-use NULL guard.
  Done for the six biggest `libxprs_app` arrays and the four bearer structs.
- **`render_scratch(&slot, bytes)`** — `xprs_app.c`. The lazy PSRAM-first /
  internal allocator for a UI render buffer: first call allocates, later calls
  reuse, NULL on OOM (caller skips the draw, retries next tick). Use for a
  function-local render static so a headless board that never renders pays a
  pointer, not the buffer (`mm`, the chat panel, went this way).
- **Claim contiguous-internal-RAM tasks at the top of `xapp_run()`**, while the
  heap is whole — the event loop + `esp_netif_init()` are done there now, and
  `wifi_up()` tolerates the already-created state. The same rule the big task
  stacks, the echo buffer and httpd already follow. A FreeRTOS task stack
  cannot come from PSRAM, so on an xwifi board (banks reserved) claiming it
  late fails. The screen's UI task follows it too (`s_ui_stack`, 8 KB,
  `xTaskCreateStaticPinnedToCore`): on the T-Dongle the late 8 KB ask found a
  3.2 KB largest block, the 6 KB fallback overflowed under LVGL and corrupted
  the heap. A task whose stack size is known at boot gets it at boot.
- **Feature state is claimed when the feature is configured, not at boot.**
  A `static` scratch array in a function that only runs when `rns_hub` is set
  is `.bss` on every board that never sets it. The shape that replaced them
  (`common/xprs_rns/rns.c` `rns_scratch()`, `xprsrns.c`'s packet buffers,
  `xfw.c`'s `s_parked`): a `static T *p; if (!p) p = calloc(1, N); if (!p)
  return <the malformed-input failure>;` at the top of the function, with the
  size as an `enum` so `sizeof` has a name to become. Same cost when the
  feature runs, nothing when it does not; 16 KB back on the T-Dongle.
- **Measure task stacks before sizing them**: build once with
  `-DXPRS_TASK_REPORT` and `CONFIG_FREERTOS_USE_TRACE_FACILITY=y`
  (`tasks_report()` in xprs_app.c prints every task's high-water mark every
  30 s), then set the per-board `-DXPRS_STACK_*` build_flags from the numbers
  with about 2 KB of headroom. The UI task had 44 bytes left at 8 KB.

## Relay / wire (shared by every bearer — do not reimplement per bearer)

- **`xprs_bearer` (`xb_*`)** — the queue, the §5 dedup rings, the §13.2.1
  cancel, the hop budget, the beacon cadence, the duty ledger. A bearer is just
  a radio + a `xw_port`-style ops table; everything above the complete packet
  is here. `xprs_bearer_now/_lan/_ble/_lora` all wrap it.
- **`xb_qos` (`xq_*`, `xb_set_qos`)** — `common/xprs_bearer/xb_qos.c`, spec
  `QoS.md`; the Dart twin is core's `xprs_qos.dart`, rule for rule. What a
  constrained bearer carries and in what order: admission classes L0-L6
  (scope, repeats per author and type, reached on a cheaper bearer, a
  transaction for nobody heard here, aired in 30 min, old news), the hour's
  three tiers (third parties 90%, owner 98%, sos 100%), the six-minute pace
  and the fair share, expiry and eviction by class. Fixed memory (`xq_t`
  ~1.7 KB, caller-owned), host tests `test_xbqos_host.sh` and the replay
  harness `test_xbqos_replay_host.sh` (the bench trace, QoS.md 8). Attach it
  to any metered bearer with `xq_init` + `xb_set_qos`; the station answers
  who is heard where through `xq_hooks_t` (`nhr_qos_hooks` on nRF52,
  `xst_heard_direct` on ESP32). Do not add per-board LoRa filters: add a rule
  to QoS.md and here.
- **`xprs_codec` (`xprs_*`)** — the 250-byte text wire, the §5 identifier
  (sig/via removed), `xprs_looks_like`, `xprs_append_via`. One grammar, every
  client (firmware, hotspot page, phone app). The ONLY place a packet is built
  or read in C: build with `xprs_init` + `xprs_put`/`xprs_put_n` (a fragment a
  station composes once, like `time_field`'s "ts:..." or a result's state,
  goes in with `xprs_put_fields`) and `xprs_encode` (t first, put order, then
  m:, sig:, via:; refuses a space outside m:); read with `xprs_parse` +
  `xprs_get`/`xprs_get_str`/`xprs_type`, or, on a hot receive path with no
  room for an `xprs_t`, `xprs_is_type` / `xprs_peek` / `xprs_peek_str` /
  `xprs_scope_reach_wire`. Shed fields to fit with `xprs_index_of` + `p.n`.
  Never `snprintf("t:... k:%s")`, `strcat(" m:")` or `strstr(wire, " k:")`.

## The station's profile (docs/profiles.md)

- **`xcfg_long_range()`** (`common/xprs_config`) -- true when `profile` is
  `longrange`. Anything that behaves differently in the long-range profile
  asks this, once at start, instead of growing its own switch: ESP-NOW's
  channel and PHY (xprs_app.c), the visitor API over Reticulum
  (`xapi_rns_start`), hosted files (`h_file_post`, `xapi_wc_services`). What a
  profile turns off reaches the page as data (`page.storage`, `file.put`),
  never as a different page.

## Sharing the radio with WiFi

- **`xprs_wifi_busy(ms)` / `xprs_wifi_is_busy()`** (`xprs_common/include/xprs_wifi_busy.h`)
  -- "WiFi is serving a person now". Anything that serves somebody over WiFi
  says so (the web server per connection, the Reticulum responder per packet
  on a visitor's link); anything that shares the radio reads it and steps
  back (Bluetooth: `xprsble_step_back`; ESP-NOW's long-range visits). A new
  WiFi service calls the first; a new radio user reads the second. Never a
  direct call from one bearer into another.
- **`xprsble_step_back(bool)`** -- Bluetooth's controller down and its
  memory to WiFi, then back with the same address and advert; started only
  with `XPRSBLE_RESTART_BLOCK` contiguous (docs/esp32.md, "One radio, again").
- **`alloc_failed()`** (xprs_app) -- every failed allocation printed with
  its size and the largest free block: the first thing to read when a
  driver says only "Malloc failed".
- **Diagnostics on the C3:** `env:c3diag` prints heap per task with the
  alive line; the alive line also lists sockets with unread input.

## Time (XPRS.md 4.8, 11.10, 15.7)

- **`xst_clock_set(src, epoch, who)` / `xst_clock_src()`** — `common/xprs_station`.
  THE place a wall clock is set from anything but NTP. The ladder (none < hint
  < owner < ntp): a lower source never overrides, nothing but NTP turns a
  valid clock back (the chip keeps one across a reset: "kept"), out-of-range
  epochs are refused whoever says them, every change is logged with its
  source. `xst_clock_from_ntp()` records SNTP's own
  write. Host-tested (`test_xprs_station_host.sh`). Any new "set the time"
  path (GPS, a future command key) goes through this, never `settimeofday`.
- **`ts_epoch()` / `civil()` / `date_prefix()`** — `common/xprs_meshtastic/mt_mesh.c`.
  `ts:YYYY-MM-DD_HH:MM:SS` ↔ seconds since 1970 (Hinnant's civil algorithm,
  no libc `mktime`/`gmtime` and their locale/TZ surprises), and the "[14:26] "
  / "[10-23 14:26] " / "[14:26Z] " prefix for a text whose carrier cannot say
  when it was written. `xauth_ts_epoch` (xprs_auth) is the same parse for the
  app; worth one shared home when a third user appears. The MeshCore bridge
  (`mc_mesh.c`) has the same gate (no prefix: its frames carry the sender's
  `ts:`) — candidate to lift into a `mesh_common`.
- **A share of the hour per sender** — `sender_spent()` / `sender_note()`
  in `mt_mesh.c`: four timestamps per sender, "spent" when all four are inside
  the last hour. Sixteen bytes, no bucket array; the shape for any per-party
  cap inside a shared budget. Duplicated verbatim in `mc_mesh.c` -- the two
  bridges' gate/share/stale logic is the first thing to lift into a shared
  `mesh_common` when a third network arrives.
- **`mt_position_decode()` / `mt_telemetry_decode()` / `mt_track_deg()`** —
  `common/xprs_meshtastic/mt_wire.c`. Meshtastic Position and Telemetry
  (device + environment arms) from the public field numbers, presence bits
  per field, unknown fields/arms skipped by wire type, truncation refused.
  Any future Meshtastic reader (a status page, the app over a serial node)
  uses these, not a second decoder. `pb_u32`/`pb_float` beside them read a
  field whichever of varint/fixed32 it came as.
- **`mt_position_encode()` / `mt_pos_from_xprs()` / `mt_pos_bits()`** —
  `common/xprs_meshtastic/mt_wire.c`. The reverse of the decoder: an XPRS
  `pos:` (readable digits only, bars never read) and `acc:` as a Meshtastic
  Position no sharper than what was published, cut the way Meshtastic cuts
  (`precision_bits`, middle of the step). Any other bridge that places an
  XPRS callsign on a foreign map (MeshCore adverts carry lat/lon too) starts
  from `mt_pos_bits`' table, not a new one.
- **`MT_XPRS_VERIFIED` offer** — `index_verifier` in `xprs_app.c` hands
  every packet that verified to the bridge again; the place to hang any
  "act only on signed claims" rule for another network.
- **Observation pieces without `%f` or libm** — `mt_mesh.c`: `put_dec()`
  (a scaled integer written with N decimals, sign-correct), `round_div()`,
  `tenths()` (float in range to x10, NaN refused), `put_dist()` (`730m`,
  `8.5km`, rounded up), `put_dur()` (coarse `45min`/`26h`/`38day`),
  `apart_m()` (Chebyshev metres with a cos polynomial), `prec_dec()`
  (precision bits to the decimals a `pos:` may claim plus its `acc:`), and
  `obs_add()` (append a piece only if it still fits the 250-byte budget,
  priority = call order). The MeshCore bridge or any sensor wapp composing
  `t:observation` in C should lift these into a shared helper rather than
  copy them.
- **The mirror gate** — `mt_mesh_on_xprs`: heard traffic crosses to another
  network only under a clock and after `MT_MIRROR_SETTLE_MS`, old news
  (`MT_*_FRESH_S`) is counted and said, not silently dropped. Pattern for any
  bridge that re-airs what it heard.

## Flashing / bench (tools/)

- **`tools/flash-chunked.sh <port> <bin> <offset>`** — writes 256 KB at a time
  with per-chunk retry; the reliable way onto a native-USB S3 (T-Deck/T-Dongle)
  whose single-write flash dies partway, and the only way to recover a
  boot-looping one (the churning USB device fails a plain `pio upload`).

## Screen layout and text

- **`common/xprs_ui/radar_layout.{c,h}`** — pure placement for anything drawn
  around points on a round scope: `rl_spread_dots()` keeps dots apart (and off
  keep-out rectangles) by turning them around the centre without changing their
  radius; `rl_place_labels()` gives each label the longest of up to three forms
  that has a fully clear spot inside the circle, tries three passes so a long
  early label cannot crowd out a short later one, and HIDES a label rather than
  pushing it somewhere wrong. `rl_short_name()` is the Meshtastic short name
  (last four hex digits of an `MT` node). Host test: `test_radar_host.sh`.
  Reuse the shape for any map or scope view; keep LVGL out of the geometry so
  it stays testable.
- **`common/xprs_ui/xui_font_12.c` / `xui_font_14.c`** — Montserrat with
  Latin-1, Latin Extended-A, typographic punctuation and the euro sign, plus
  LVGL's symbol glyphs. LVGL's built-in Montserrat is ASCII only and draws a
  box for "á". Use these for any text that came from a person. Regenerate
  with LVGL's `scripts/built_in_font/built_in_font_gen.py` and lv_font_conv
  1.5.2; the range is in each file's Opts line. The big UI sets 14 on the
  screen object so everything that names no font inherits it.
- **`common/xprs_api/xapi_jesc.c`** — the JSON string escaper: valid UTF-8 is
  copied whole, any byte that is not part of a valid sequence is escaped as
  `\u00XX`, controls and DEL escaped. Host test: `test_jesc_host.sh`. Every
  JSON this firmware writes from text should go through it; two other
  escapers (`msgstore.c`, `ble_hello.c`) pass high bytes raw and would emit
  invalid JSON on a stray byte.
- **`fmt_age()` in `xprs_app.c`** — "12s" / "5m" / "3h" for a narrow column;
  the UI's Traffic table formats the same way inside `xui_flow_rows`.
- **Sizing a table column**: measure, don't guess. The advance widths are in
  the font's `.adv_w` table (1/16 px); a column needs the widest value it
  holds plus `pad_hor` on both sides.

## Answering a station

- **`reply_lanes()` / `reply_air()` in `xprs_app.c`** -- where a directed
  answer goes (XPRS.md 12.0): the bearer the ask arrived on plus the local
  bearer the asker was last heard on, or every local bearer when the asker
  is unknown. Every `t:result` and every replayed record already uses it;
  anything new that answers a particular station (a `cmd:file` grant, a
  future `cmd:who`) should call `reply_air` rather than `idx_air` with the
  arrival bearer, or a relayed ask gets its answer on the relay's radio.
- **`same_base_call(a, b)`** -- callsign equality ignoring a `-n` device
  suffix and case, for comparing an `f:` with a device-table entry.
- **The `cfg` console lines are an interface, not a debug aid.** The app's
  flasher claims a board it just wrote over the same USB cable
  (`app/lib/services/flash/station_console.dart`): it waits for the banner
  `XPRS station <call>`, sends `cfg get own1`, `cfg set own1 <npub>`,
  `cfg set own1c <call>`, `cfg del own2..own4`, and matches the answers
  `own1=<v>`, `<key>=<v> (saved)` and `<key> cleared` exactly as
  `xcfg_console` prints them. Change those words, or the owner keys
  `pol_take_owner` writes, and change the app with them.
- **`xst_dev_path(row, window, &path)` (`xprs_station`)** -- how far a
  device-table row is, in metres, with the relay legs added up: `total_m`
  (-1 while a leg is unknown), `near_m` (to the nearest relay, or the whole
  way for a neighbour), `far_m`, `floor_m` (the known legs: print `>N m`
  with it when the total is unknown), `relay`. The HTTP devices list, the radar
  and the Reachable table all draw from it; anything that prints a distance
  for a station should, rather than `xst_est_distance_m(row.rssi)`, which
  for a relayed row is the relay's distance.
- **`xst_far_note(observer, call, digit)` / `xst_far_rssi()`** -- what the
  neighbours said they hear and how loud (their `hears:` + `zhq:`), one
  (observer, callsign) pair a row. Fed from `seen_note` for every
  observation heard in person or verified. Reuse it for any "how far is X
  from Y" question (a route choice, a map) instead of parsing observations
  again.
- **`via_tail()` and `xst_dev_t.via`** -- a packet's relay chain with this
  station's own callsign left out (a gateway's translation names the
  gateway, XPRS.md 9.11.5), the nearest two kept. `xst_ingest_parsed_ex(...,
  hops_more)` adds hops the wire cannot express (a Meshtastic node's own
  relays, from the frame's hop_start - hop_limit, carried through
  `mt_mesh_ops_t.deliver`'s `rssi, hops`).
- **`heard` hook (`mt_mesh_ops_t`, `mc_mesh_ops_t`, `xprslora_mt_hooks_t`)
  -> `xst_dev_note_hops(call, "lora", rssi, hops)`** -- every decoded frame
  of the other network puts its node in the devices table at its own
  signal, not only the frames that become a translation. A new bridge (or
  any other listener that learns of a station without an XPRS wire) should
  report sightings this way rather than through a fake wire.
- **`xz_t` / `xz_item` `xz_part` `xz_num` `xz_put` / `xz_get` / `xz_page`
  (`common/xprs_diag/xz.c`)** -- the `zd:` key of the owner's station API
  (docs/station-api.md): a builder that percent-encodes each part and takes
  an item back whole when it does not fit, the reader for a command's
  arguments, and the pager that cuts an item list into frames of whole
  items. Any new answer of `name=value/value` items, and any new page of
  them, goes through these; `zanswer()` in xprs_diag.c sends a filled list
  as 206...200 frames, metered when it is more than one.
- **`xprsindex_kinds` / `xprsindex_clear_others` and `xi_kind_of`
  (`xprs_index`)** -- the store as an owner sees it: mine, mail, others,
  counted as records are written and retired (`xi_kc_note`), saved in
  kinds.txt. The kind is decided in one place (`xi_kind_of`), which
  eviction, the count and the clear all use; a new "what may go" rule
  belongs there.
- **`xi_evict_step(st, budget)` (`xprs_index`)** -- retiring a segment as
  a job, a few records per call, so the writer drains the queue in
  between. Anything new that rewrites the store (a migration, a re-key)
  should be a job like it, never a loop that holds the writer.
- **`idx_budget_now()` / `idx_budget_max()` in `xprs_app.c`** -- the
  archive's budget, with the owner's `index_kb` limit applied; every
  place that sizes or caps the archive calls it rather than
  `xprsindex_budget` directly.

## Reticulum beyond single packets

- **`common/xprs_rns/rns_link.{c,h}`** -- an RNS link, initiator side,
  wire-compatible with RNS 1.3.5 and with reticulum-dart (`rns_link.dart`):
  request, proof verification, key derivation, token encrypt and decrypt.
  Anything that needs a link to a peer (a resource, a request/response)
  starts here; never re-implement the handshake.
- **`common/xprs_rns/rns_resource.{c,h}`** -- an RNS resource RECEIVED AS A
  STREAM: parts in a bounded cache, CBC and the three digests running, the
  plaintext handed to a sink callback, so a 1.4 MB image goes into the OTA
  slot through a few kilobytes of RAM. Any large fetch over Reticulum (an
  image, a listing, a card of tiles) is this plus a sink. The part hashmap
  is a RING (`RNS_RES_RING`, 256 slots, `slot_of()` / `in_ring()` /
  `advance()`): a segment's map is never held whole, because only the
  hashes between the frontier and the known horizon are ever consulted,
  and the horizon runs at most two batches ahead. The part cache is
  `RNS_RES_CACHE_PARTS` separate 472-byte blocks taken lazily
  (`cache_slot()`), because on the C3 one 6.8 KB calloc failed with 16 KB
  free: a fragmented heap gives small blocks when it will not give one
  large one, and a slot it refuses only narrows the window. Two rules for
  any receiver on a board without PSRAM: keep the window, not the table;
  and ask the heap for many small blocks, each one optional.
- **`rns_token_encrypt/decrypt`, `rns_ed25519_verify`, the incremental
  `rns_sha256_*`, `rns_hmac_*`, `rns_cbc_decrypt_*`** in `rns.c`: the
  primitives, with host (OpenSSL) and device (mbedtls) bodies behind one
  interface, as the rest of that file already did.
- **`test_rns_link_host.sh`** -- the pattern for testing C against the Dart
  implementation without a radio: `reticulum-dart/tool/files_responder.dart`
  is the real `xprs/files` responder speaking hex lines over pipes.
- **`rns_link_respond()` / `rns_link_rtt()` / `rns_link_id_of_request()`**
  (`rns_link.c`) -- the responder side of the same handshake (reticulum-dart
  `RnsLink.responder` + `buildProof`): any destination of this station that
  accepts links starts here. `rns_ed25519_sign()` and
  `rns_aes256_cbc_encrypt()` in `rns.c` are the primitives it and a sender
  needed.
- **`common/xprs_rns/rns_serve.{c,h}`** -- RNS requests on links to one of
  our destinations, the responder (reticulum-dart `RnsRequestServer`):
  links, REQUEST in, RESPONSE out, uploads gathered through `rns_resource`,
  and a Resource SENDER that holds no copy of what it sends: a response is
  an `rns_src_t` read at any offset (RAM or a file), and each part's
  ciphertext is made again from the CBC block before it (20 bytes kept per
  part). Any new path a station answers over Reticulum is a handler on this
  (`xprsrns_serve(path, fn)`), never a second server.
- **`common/xprs_rns/rns_msgpack.{c,h}`** -- the msgpack RNS speaks, encoded
  exactly as reticulum-dart's `lxmf_msgpack.dart` does (pinned by bytes in
  `test_rns_serve_host.c`). A cursor reader and a bounded writer; no
  allocation.
- **`common/xprs_api/xapi_rns.c`** -- the HTTP API reused over another
  transport by a LOOPBACK call to the board's own httpd with
  `X-XPRS-Via: rns` (which `xapi_wc_local()` reads as "from the internet"):
  every handler answers unchanged, and the answer (status, type, headers,
  body) is wrapped for the far end. Another transport for the API is a
  caller of `loopback()`, not a copy of any handler.
- **Memory on a fragmented heap (C3 without PSRAM)** -- the pattern
  `xapi_rns.c` and `rns_serve.c` follow, for anything that runs minutes
  after boot: fixed working buffers are claimed ONCE at start and kept
  (`work_t`, the serve scratch), since within minutes the largest free
  block falls under 1 KB with 15 KB free; a variable body is a list of
  small chunks (`body_t`, 512 B each) whose ROOM is decided before the
  handler runs (what is free above a floor, between a minimum and a cap)
  and never raised, claimed at once as far as the heap is above the floor
  (while the handler runs there is no 512 B block to be had) and trimmed
  after. Read back at any offset as an `rns_src_t`. Never one large block,
  never a grow-by-realloc, never a claim that takes the heap under the
  floor (it starves the handler), and never the station's volume (the
  archive fills it).
- **`xapi_wc_room(req)`** (`xapi_wc.c`) -- the bytes an answer's body may
  have, told by the loopback caller in `X-XPRS-Room`. Any handler that
  LISTS things and may be asked over a small transport fits its rows to it
  the way `history_common()` does (the fixed head and tail made first, the
  rows counted as they go, the callback returning false at the first that
  does not fit) instead of being answered 413.
- **`rns_serve_sending()`** + `srv_pump()` (`xprsrns.c`) -- one answer held
  at a time on a board without a request task: requests wait as their packed
  bytes and the next runs when the last answer has gone. The shape for any
  responder whose answers cost RAM it has once.
- **Wi-Fi in use?** `xprsnow_hold(ms)` (`xprsnow.h`) is how anything that
  serves a visitor over Wi-Fi says so; ESP-NOW's visits to its home channel
  wait while a hold runs. A new service (another server, a transfer) calls
  it where its use starts and while it lasts, through a WEAK reference
  (`extern void xprsnow_hold(uint32_t) __attribute__((weak)); if
  (xprsnow_hold) ...`, as `xprsrns.c` and `xprs_api.c` do) so it builds
  without the bearer. Behind it `nw_watch_netifs()` / `nw_wifi_busy()` wrap
  the lwIP interface's input function and count unicast frames a second for
  traffic nobody announced. Anything else that takes the radio away from
  Wi-Fi for a while (a scan, a long flash write) should ask the same
  question first; `xprsnow_window_busy()` reads the counters.
- **A connect with an end** -- `dial()` in `rns_tcp.c`: non-blocking
  connect, `select` for `CONNECT_TIMEOUT_S`, `SO_ERROR`. lwIP's connect has
  no timeout of its own and `SO_SNDTIMEO` does not bound it; any client
  socket opened while the network may still be coming up needs this.
- **`test_rns_serve_host.sh`** -- the same pipe pattern the other way round:
  `reticulum-dart/tool/request_client.dart` is the real request client
  driving the C responder (a link, inline and Resource answers over one and
  two segments, an upload, one past the cap).

## Folders and firmware

- **`common/xprs_folder`** -- the XFL1 listing walker, folder and member
  description readers, `<board>-<version>.bin` parsing and a dotted version
  compare (`xfolder_version_cmp`). Reuse the version compare wherever a
  version string is ordered; it is numeric, not lexical.
- **`published_version(b)` in `tools/scripts/build_catalog.py`** -- the
  version a reader actually downloads: `prebuilt/manifest.json` first (a
  release rewrites it), `board.yml`'s `firmware.version` only as a
  fallback. Use it for every version the catalogue prints or exports
  (`docs/boards.json`, the cards, the install box); `board.yml` alone
  stays behind after a release and the app's flasher waits on it.
- **A shared mbedtls object is a lock, not a static (`xs_lock()` in
  `common/xprs_sig/xprssig.c`)** -- `mbedtls_ecp_group` caches its comb
  table in `grp->T` on the first multiplication, so one group used from
  two tasks (a session proof on `httpd`, an identity on `idx_task`)
  corrupts it; the same goes for any mbedtls context kept as a static.
  One recursive mutex around every public operation, a no-op under
  `XPRSSIG_HOST_TEST`. Reuse the shape (static handle, created under a
  spinlock on first use, recursive so the entry points may call each
  other) for the next shared crypto or codec context.
- **Tables allocated at init, read from other tasks (`chat_ensure()`,
  `peer_find()`, `xst_stats_load()`)** -- on the single-core C3 the archive
  and the bearers are up before `app_main` reaches `xst_init()` and
  `xprsrns_init()`, and a packet heard two seconds into the boot reaches
  their tables first. Two shapes, both already in the tree: allocate on
  first touch (`chat_ensure()`, which the stats loader now calls too), or
  make every reader answer "nothing yet" while the pointer is NULL
  (`s_peers` in xprsrns.c). A new `xprs_big_calloc`'d table takes one of
  the two; a bare `s_table[i]` from another task is the C3's boot panic.
  The HTTP API is one of those other tasks: it answers `/api/status` seven
  seconds before `xst_init()` on the C3, and `xst_devices()` read the
  device table bare until 2026-11-06 (found by the web chat conformance
  suite's first request). Every public reader in xprs_station.c now opens
  with `chat_ensure()`; a new one does too.
- **`common/xprs_fwfetch` (`xfw.c`)** -- a state machine with every outside
  effect injected (sign, send, route, sink, clock, lock), the same shape the
  Dart core uses for routing. Copy the shape for the next unattended duty.
- **`xota_push_begin_sha()`** -- an install approved by a digest the caller
  already trusts (a verified signed description), beside the `xprsfw1`
  approval line. `xota_publisher_key()` exposes the pinned `fwkey` to
  whoever verifies the publisher's packets.
- **`reply_lanes()` / `reply_air()`** -- see "Answering a station" above.
- **`fw_file_digest()` / `fw_prune()` (xprs_app.c)** -- hash a file on the
  card in 2 KB bites with a breath every 64 KB, and drop every file of a
  `<board>-` family but one. The pattern for anything that keeps a
  content-addressed copy on /idx: land it as `.part`, prove it, rename it.
- **`tools/xsign.c`** -- sign and `--verify` one packet line with the
  station's own signer, host-built. `tools/scripts/publish_folder.py`
  wraps it with `bech32_decode()` / `bech32_encode()` (nsec, npub) and the
  packet signing rule (sig over the line without `sig:`/`via:`, placed
  before `m:`); reuse those three for any tool that signs packets outside
  the app.
- **`xlease`** (`common/xprs_auth/xlease.c`) -- which key holds a callsign
  (XPRS.md 6.4.2): the first key heard, for a year after it was last heard,
  one X1/X2/X3/X4/X6 per key, X5 nobody's, hub1 (`X3N5K5`) pinned. A text
  file rewritten line by line through a `.tmp` (no RAM, asked only when an
  identity arrives): the pattern for any small persistent table on a C3
  that is read rarely. Host test `test_xlease_host.sh`. The station keeps
  the keys it uses in `s_peers` (`peer_store`, `peer_forget`); the file is
  the authority behind it and is read back into it at boot (`lease_seed`).
| `xwc` (`common/xprs_webchat`) | the web chat's station API rules in plain C (XPRS.md 10.10): sessions by a signed nonce, an administrator claimed from the network, a `t:moderate` record replayed into rosters (10.4), hosted `X5` rooms with keys the station holds (`kind` chat, forum, or a collection -- gallery, music, library, one set of rules: `forum_shape()` is the `t:blog` shape check, and `xwc_topics_begin/row/end` the topic index of a forum or gallery room, a fold fed row by row so the host keeps its own archive and the fold's tables live only for one answer), the alert policy. Host-tested (`test_xwc_host.sh`; `sh test_xwc_host.sh san` for the sanitizers, or `valgrind /tmp/test_xwc` where ASan cannot map its shadow, as on the Pi -- both clean 2026-11-06); the httpd glue is `xprs_api/xapi_wc.c`. Any board that serves the page gets the whole API by linking it; a station with another server reuses the engine behind its own handlers |
| `xapi_wc_local()` | whether an httpd request's peer is on the station's own network (private IPv4 and IPv6 ranges, v4-mapped too) |
| the `xapi_gate_fn` on `xprs_api_send_handler` | a hook between "the wire parses" and "air it": refuse (a status and a reason), handle it here, or let it go. The web chat engine is its first user; an owner policy is the next |
| `xwcf_parse()` / `xwcf_hex()` / `xwcf_type()` (`common/xprs_webchat/xwc_file.c`) | a content reference (XPRS.md 7.7: 43 base64url or 64 hex, a dot, the type) read into its digest and type, refusing anything else (a path above all); the hex name a store keeps a file under; the Content-Type for a type. Host-tested in `test_xwc_host.sh`. Anything on a board that names a file by hash (a `cmd:file` server, a firmware member) should parse with it |
| the file store: `xwcf_put_begin/add/end`, `xwcf_room`, `xwcf_open`, `xwcf_range` (`common/xprs_webchat/xwc_file.c`), the socket side in `xprs_api/xapi_wc.c` (`h_file_get`/`h_file_post`) | `/api/xprs/file/<ref>`: a body streamed to the store a socket read at a time and hashed on the way (mbedTLS on the board, OpenSSL in the host test), kept as `<dir>/<hex>`; on `/sdcard/xfiles` or the archive's card (`xprs_api_cfg_t.on_card`) a stranger gets 2 MB a file and 32 MB in all, on `/idx/xfiles` 96 kB and 192 kB, the oldest of theirs evicted to make room; a preview (`?preview=1`) in `.thumbnails/`; the staff's files (`xwc_is_uploader`) in `own/` on a card, uncapped but for a reserve of 1 MB or 1 % of the card, never evicted. `xwcf_range` reads a `Range:` header (206/416), and the GET writes its own head with `httpd_send` so a part has a Content-Length; HEAD too. A GET answer past 64 kB goes to the `xfer` task (`xfer_offer`/`xfer_task`: httpd's async request copy, a queue of two, 503 with `Retry-After` when full, the session marked through its ctx so a transfer stops when httpd closes the socket and never writes into a reused descriptor). Any other handler with a long answer can hand it over the same way; an upload cannot, on IDF 5.2.1 (the worker drains the unread body and keeps selecting on the socket). Host-tested in `test_xwc_file_host.c`. A board-side `cmd:file` server, or any handler that streams a file by parts, should use the same pieces |
| who a file is served to: `xwcf_acl_bind` / `xwcf_acl_room` / `xwcf_refs` (`common/xprs_webchat/xwc_file.c`), `bind_cb` and the check in `h_file_get` (`xprs_api/xapi_wc.c`), xwc's `bind` callback from `xwc_gate` | XPRS.md 11.2 on a board: `.acl` beside the files, one 28-byte record a file (16 bytes of digest, the room's callsign), rewritten in place when a later post moves a file (the newest wins), the records of files no longer held dropped when it fills (16384 on a card, 512 on flash); `xwcf_refs` finds every `file:` in a wire (field and text). The GET asks `xwc_may_read_room` at each request, so a room's visibility is read live. Host-tested in `test_xwc_file_host.c` and `test_xwc_host.c`. A board-side `cmd:file` server should gate with the same table |
| space on a FAT volume, counted as the volume counts it: `xi_volume_tight` (`common/xprs_index/xprsindex.c`), `on_disk` + `xwcf_store_t.cluster` (`xwc_file.c`), `on_idx` (`xprs_app.c`), gossip's bucket count by volume (`XG_BUCKETS_SMALL`, `xgossip.c`) | a file takes whole clusters (4 KB on the flash volume), so byte budgets understate disk use; the archive keeps an eighth of its volume free by evicting its oldest segment, and a store's reserve stays under that floor. Any new store on `/idx` should bill clusters with the same rounding and leave room-making to the archive, never a fixed reserve of its own. Host-tested in `test_xprsindex_host.c`, `test_xgossip_host.c`, `test_xwc_file_host.c` |
| `xprsrns_send_later` + `rns_tcp_set_idle_cb` (`common/xprs_bearer_rns/xprsrns.c`, `common/xprs_rns/rns_tcp.c`) | work that needs the uplink's stack (an Ed25519 signature) handed over from a small task: a ring of pointers to wires allocated while they wait (no standing buffer: a C3 with Bluetooth up has ~10 KB of heap), drained on the uplink's task one per pacing slot so it never sleeps. Any send from httpd or another small task onto Reticulum should go this way, never `xprsrns_send` directly |
| `api_heard()` / `web_visitor_heard()` (xprs_app.c) and `xprs_api_cfg_t.visitor_heard` | a browser visitor is a station heard on `lan` through the API: the devices row (`xst_dev_mark_api`), the parked gossip note (`s_apih`, one slot, consumed on idx_task) and the parked receipt. The pattern for any hearing that arrives on a task too small for card or curve work: RAM bookkeeping where it lands, one `volatile bool pending` slot for the rest |
| `xst_dev_mark_api()` / `xst_dev_is_api()` (`common/xprs_station`) | "the freshest hearing of this (call, bearer) row came through the API": a local flag, never a wire word; what keeps held mail from being re-aired on the LAN at a browser |
| `xprsindex_serve_note()` / `serves()` / `serve_touch()` / `served_count()` / `served_max()` (`common/xprs_index`) | the visitors a station took in as their mailbox (XPRS.md 12.8.3 step zero): a small LRU table persisted as `served.txt`, class 3 for their mail (12.11), `room:` from its fill. The shape for any per-callsign table the writer task persists: load at open, dirty flag, saved on the writer's tick and at close |
| `xprs_api_cfg_t.session_extra` / `is_owner` | the engine knows the JSON keys of `/api/session` (`holders`, `offer`, `mail`) and the mail rule; the station answers whose mailbox it is and who owns it. Add station facts to an engine reply this way rather than teaching the engine the station |
| `xprsidx_query_t.to` and `xprsindex_mail_count(st, call, cap, skip)` | mail TO a callsign (base form), never the author's own words or a `hears:` mention, minus what a `skip` callback says was acknowledged: the one honest `mail:` |
| `xprsindex_add3()` (`common/xprs_index`) | what became of a record handed to the index: `XI_ADD_STORED`, `XI_ADD_DUPLICATE` (kept already), `XI_ADD_DROPPED` (write queue full), `XI_ADD_REFUSED`. Any door that answers somebody "kept" uses it: the room gate (`file_cb` -> `XWC_FILE_BUSY` -> 503 with `Retry-After`) and a visitor's mailbox declaration or receipt (kept before it is aired, `XAPI_SEND_BUSY`). Host-tested (`test_says_what_became_of_it`, `xprsindex_host_queue_full` stands in for a slow card) |

## The public rooms' moderators (XPRS.md 10.10.3)

- **`xwc_public_*` (common/xprs_webchat/xwc.c)** is the board's half of the
  rule the Dart core has in `XprsPublicModerators`: the list handed over key
  by key (`xwc_public_mods_add`), the verdict (`xwc_public_heard`, and the
  same check inside `xwc_gate` for a visitor's act), what was removed
  (`xwc_public_removed`, kept in the engine's kv as `wc_prem`). No key is in
  the build. Failed signature checks are limited to six a minute.
- **The glue (common/xprs_api/xapi_wc.c)** reads
  `https://xprs.dev/moderators.json` when WiFi gets an address
  (`xapi_wc_net_up`), with the site's certificate checked against ISRG Root
  X1 and X2 carried in the file (the boards have no certificate bundle), and
  keeps the last list read (`wc_pmods`). What arrives on other tasks (a
  fetched list, a removal heard on a bearer through `xapi_wc_public_heard`)
  is left for the next request and taken in on the httpd task
  (`xapi_wc_public_poll`): the engine has no lock. Reuse that shape for
  anything else another task wants to tell the engine.
- **The switch** is kv `wc_pmh` (`0` for off).
- The portal's `contract/conformance.py` holds the rule for both engines.

## Opening files (common/xprs_common/xprs_fopen.c, 2026-12-20)

- **Call `fopen()` as usual; the image links it through `__wrap_fopen`**
  (`-Wl,--wrap=fopen` in xprs_common's CMakeLists.txt). A file whose
  filesystem reports `st_blksize` over 1 KB (LittleFS: its 4 KB erase block)
  gets a 512-byte stdio buffer instead of a 4 KB one. Do not add
  `setvbuf()` at a call site for that, and do not bring a 4 KB stdio buffer
  back with `setvbuf(f, NULL, _IOFBF, 4096)`: on the C3 a contiguous 4 KB block
  is often missing (docs/esp32.md, "Every open file took 4 KB").
- A read or write larger than 512 bytes bypasses the stdio buffer, so
  reading in big pieces (serving a file) is not slowed down.
- Host tests do not link the wrapper; they use the C library's `fopen()`.

## Logging on a hot path

- **Feeding the task watchdog from code that may run on any task**: check
  first, `if (esp_task_wdt_status(NULL) == ESP_OK) esp_task_wdt_reset();`.
  On IDF 5.2.1 a reset from an unsubscribed task logs
  `esp_task_wdt_reset(713): task not found` every call; `esp_task_wdt_status`
  answers the same question silently (`common/xprs_ui/xprs_ui.c`, the flush
  callback that runs before the UI task subscribes).
- **A log line per received advert**: an advertising set repeats its data
  every few hundred ms, so log a frame once per window, not per reception.
  `ble_log_fresh()` in `common/xprs_app/xprs_app.c` (FNV-1a over the frame,
  8 slots, 30 s) is the pattern; reuse it for LoRa/ESP-NOW lines if they get
  the same noise.
- **A shared time window without a protocol** (`common/xprs_bearer_now/xprsnow.c`
  `nw_phase_us`, `nw_learn_phase`, `nw_window_task`): stations meet in the
  first N ms of every wall-clock second (SNTP); one without a clock takes the
  phase from the arrival of a frame sent inside a window. No wire words. Reuse
  for any radio a station has to visit on a schedule (a working channel, a
  duty-cycled receiver).

## The meeting point (2026-11-22, XPRS.md 12.7.1)

- `XI_F_LEFT` (`xprs_index`): a sealed message left first-hand is class 3 and
  waits `XI_LEFT_KEEP_S`. `xi_left_admit` is the one place its limits live
  (per author a day, a share of the store). `xi_auth_has` / `xi_census_locked`
  keep the identity of every author of held mail through eviction. Anything
  else that must survive the spool goes through `xi_class_of`, not a second
  rule in the eviction loop.
- `one_wire_collect` (`xprs_app.c`): one record's wire out of a query, for
  "the newest X of Y" asks from the station task.
- Reading a board's console over USB-JTAG restarts it. Use `/api/diag`
  (`boot`, `heap.min_ever`, `crash`) and `/api/log` to watch a running board.

| a lock that names its long holder: `XI_LOCK`/`XI_UNLOCK` (`common/xprs_index/xprsindex.c`) keep `lock_by` (`__func__`) and `lock_at`, and log `store held N ms by <function>` on release after a second or more | the web server has one task, so a long holder of any shared lock is every page waiting; copy the two macros for any new mutex a handler can wait on, and release inside long loops the way `xi_evict_breathe` does |

## nRF52 stations (common/xprs_nrf52, shared by the P1-Pro and the T1000-E)

- **`xlc_aes_encrypt_block()`** — `common/xprs_nrf52/nrf_aes.cpp`. The
  nRF52840's ECB block as xprs_loracrypto's AES seam: through the SoftDevice
  once it is up, the ECB peripheral directly before. Encrypt direction only (all
  Meshtastic needs: CTR channels, CCM DMs). The ECB block is AES-128 only, so
  192/256-bit keys (Meshtastic DMs are AES-256-CCM) go to the software cipher
  below. Moved out of the T1000-E's main.cpp when the P1-Pro joined
  Meshtastic's channel; a third nRF52 board gets it by linking xprs_nrf52.
- **`xlc_aes_sw_encrypt_block()`** — `common/xprs_loracrypto/xlc_aes_sw.c`.
  Portable FIPS-197 AES encrypt, 128/192/256-bit keys, one S-box, no state.
  For any target whose AES hardware lacks a key length; tested against the
  FIPS-197 vectors and OpenSSL in `test_xlc_host.sh`. Not on ESP-IDF (mbedtls
  there).
- **Meshtastic on an nRF52 station** — `models/sensecap-p1-pro/firmware/src/main.cpp`,
  the "Meshtastic: the repeater and the bridge" section. The hooks mt_mesh
  needs on this chip: `mt_air` (CAD + `xb_spend` on the LoRa bearer's ledger),
  a deliver queue drained from the loop (translations by `xb_send` on BLE
  only, receipts signed and sent everywhere — the xprs_app.c mesh_out rules),
  `nst_time_field`-based stamp, and the keys/vnodes kept in one flash page
  through `nrf_flash`. The T1000-E runs the repeat-only lr_repeat instead; a
  board that wants the full bridge copies this section.
- **`nrf_hears.h`** — `common/xprs_nrf52/nrf_hears.cpp`. Who an nRF52 station
  hears directly, per link (`nhr_touch`, `nhr_on`, `nhr_render` for the
  beacon's `hears:`, `nhr_find_ble`), `nhr_to_lora()`: what may be offered to
  a shared LoRa channel at all (lr_worth and scope), and `nhr_qos_hooks()`:
  the station's answers for the LoRa bearer's QoS gate (`xb_qos`), which
  decides the rest. Lifted from the T1000-E; the P1-Pro uses it on
  Meshtastic's channel. A third nRF52 board starts here.
- **`nst_policy_wire()`** — `common/xprs_nrf52/nrf_station.cpp`. The
  unsigned `s:policy` answer (XPRS.md 25.9) an nRF52 station gives a phone's
  `q:policy`: owners from own1..own4 (ownNc, else X1 + four key characters)
  and the relay defaults. Sign with `nst_sign` and send on the asking bearer.
  Lifted from the T1000-E; the P1-Pro answers with it too, which is what makes
  the owner's phone list it and offer its firmware update.
- **`xauth_hint_note()`** — `common/xprs_auth/xauth_hint.c`, platform-free, host
  test `test_xauth_hint_host.sh`. The neighbours' clock hint (XPRS.md 11.10):
  one row per author, samples carried forward by the time since heard, the
  median once three agree within ten minutes. The nRF52 boards use it through
  `nst_clock_hint()` (`nrf_station.cpp`: keys from self-verifying identities,
  an LRU of 24, `q:identity` asked of stations heard directly, counted are
  the identities that answer within 30 s -- signed for us, so a reading of
  now -- and direct results/commands/receipts; clock in ~1 min, 2-3 s off). **Candidate:** xprs_app.c's
  `clock_hint()` on the ESP32 boards still has its own copy with a 60 s window
  and counts every verified packet; switching it to this helper (and to the
  live-packet filter) fixes the 5-minute-slow clock that carousels cause.
- **`lr_worth(wire, len, xprs_channel)`** — `common/xprs_bearer_lora/lr_worth.c`.
  What deserves LoRa airtime on a shared mesh channel. Apply it on every path
  that puts somebody else's packet on LoRa (digipeat and bridge), not only one.
- **`xw_worth(wire, len, from, to)`** — `common/xprs_bearer/xb_worth.c`
  (2026-12-10). What one short-range bearer (Bluetooth, the LAN, ESP-NOW) is
  missing of a packet heard on another: the APRS iGate's rule. A person's
  words always; addressed traffic only toward an addressee heard there and
  not here; station talk (asks, answers, file pieces) for nobody else;
  beacons once per author and type per 30 min toward a radio, 10 toward the
  LAN; old replays never. `xw_kind` sorts a packet into said / beacon /
  machine. Dart twin: core `xprs_bridge.dart` (`xprsBridgeKind`,
  `XprsBridge.worthBridging`); keep the two rule for rule.

## Opening NVS (common/xprs_common/xprs_nvs_guard.c, 2026-12-01)

- `xprs_nvs_init()` is the only way to open NVS, in `xapp_run` and in every
  `model_init`/`wifi_bsp`/`mesh_bsp`. Never `nvs_flash_init()` +
  `nvs_flash_erase()` by hand: that erase took the station identity with it,
  and a failure it did not list (NOT_ENOUGH_SPACE) aborted the T-Deck X3SEP2 at
  every boot. The guard never aborts; on any failure it erases, re-opens and
  puts back the settings mirror.
- The mirror (`xprs_nvs_mirror.c`, host-tested) is every NVS value except the
  caches and counters `xnm_wanted()` names. A new NVS key that churns (written
  more than hourly) must be added there, or the mirror is rewritten as often.
- A cache in NVS is saved on a long cadence (`MT_KEYS_SAVE_MS`, 30 min;
  `XPWR_SAVE_MIN_MS`, 10 min): a 24 KB NVS rewritten every minute runs out of
  pages to collect into.
- **`xwc_pos_set(latlon|"-", range_m)`** (xwc.c): the station's place from
  anywhere that is not its page (an owner's `cmd:set pos: acc:`), snapped to
  the nearest allowed range not finer than asked; `pol_keys()` reports it back.
- **A new owner switch is a z-command with `zd:` items** (`cmd:zbearers`,
  `zapi_bearers`): one `xdiag_cfg_t` hook, answered in the same items it was
  asked with, `409` + `force=1` for anything that cuts the asker's own link.

## Moving a firmware image to another station (docs/update-carriers.md, 2026-12-05)

- `common/xprs_blob` is ONE implementation for both lanes: GATT
  (`xblob_*_start`, unchanged wire) and LoRa (`xblob_*_start_lane(...,
  XBLOB_LANE_LORA, ...)`: 4-byte session tag, no credits, paced by the
  sender's ledger through `XBLOB_SEND_BUSY`, manifest version 2 for a delta).
  A new bulk transfer on any bearer is another lane here, not another
  protocol.
- `common/xprs_carrier` (`xcarry_*`) is pure logic with a host test: a
  station that delivers a signed update for its owner. Bind `xcarry_ops_t`
  to the bearer and storage; never put radio or file code in it.
- `xfw_errand()` (`common/xprs_fwfetch`) fetches another board's image by
  digest through the same folder, key and holders as the station's own
  update -- reuse it for anything that needs a published image without
  installing it.
- `common/xprs_detools` is vendored detools (BSD-2) with XPRS's config (no
  file I/O, no LZMA/CRLE; heatshrink 8/7). Patches are made with the Python
  `detools create_patch -c heatshrink -t sequential`.
- `xprslora_send_blob()` / `xprslora_set_blob_cb()` are the ESP32 LoRa
  bearer's door for binary frames (XPRS LoRa mode only, same ledger).
- `common/xprs_nrf52/fwz.{h,c}` + `fwz_inflate.inc` (2026-12-05): zlib
  streams with a 4 KB window, no tables in flash. `fwz_check()` inflates
  without keeping the output (Adler-32, size cap, first 8 bytes);
  `fwz_deflate()` compresses to a page sink (24 KB + a page of heap);
  `fwz_inflate.inc` is ONE decoder stamped out with your own
  `FWZ_PUT`/`FWZ_BACK` -- the nRF52 installer's RAM copy writes flash pages
  with it. Anything on a station that must store or move compressed bytes
  (logs, maps, files) should reuse these before reaching for another codec;
  the publisher side is plain `zlib.compressobj(9, zlib.DEFLATED, 12)`.
  Host test: `sh common/xprs_nrf52/test_fwz_host.sh [image]`.
- Carriers verify an approval of either word (`xprsfw1` image, `xprsfwz1`
  compressed stream): `cy_approval_ok()` in `xprs_app.c`.
- `xauth_back(id)` (`common/xprs_auth`, 2026-12-05): the reverse of a
  relayed command's `via:` as ` relay:...`, remembered by identifier by
  `xauth_check`. Every builder of a `t:result` appends it after `code:`, so
  answers retrace the road the command took (XPRS.md 11.4). A new answer
  builder must do the same. Once any copy of the command was heard straight
  from its author it is "" for good: the answer goes straight back (2026-12-07).
  Host test: `common/xprs_auth/test_xauth_relay_host.sh`.
- `xauth_note_back(p)` (`common/xprs_auth`, 2026-12-06): remembers the reverse
  route of a command that a module checks itself (not through `xauth_check`),
  so `xauth_back()` finds it later. A new gate in front of commands calls it.
- `xb_named_relay_ms()` (`xprsbearer.c`): when a route last named this
  station. Anything that should stay on while it relays (a lease, a radio
  kept awake) reads it instead of keeping its own timer.
- The lease pattern (`zapi_chan` + `lease_tick` in `xprs_app.c`, the
  nRF52's in `update.cpp`): a live change with an end time and an idle
  time, nothing written, checked once in the status task, back home by
  itself. Reuse it for any temporary radio or mode change an owner asks for.
- `XfwSender(relay:, lease:)` / `XprsFwUpdate` `via:"route"` (core): the
  image sent from the online device down a signed route; the relays only
  forward. `longestWire` refuses at the start a route whose `via:` would not
  fit 250 bytes -- reuse it for any long-running sender down a route.
- `idx_lost_space(total, free, files)` (`xprs_app.c`): the one test for a
  FAT volume full of clusters no file owns. The boot check, the ten-minute
  check and the Devices wapp (`store_damaged`) apply it the same way; an
  unreadable entry only lowers `files`, it never skips the judgement.
- `heap_mark(stage)` (`xprs_app.c`): internal free, largest block and
  minimum since boot at one named point. A new subsystem started at boot
  gets a `heap_mark("after <it>")` line.
- `xi_rank(st, rec)` (`xprsindex.c`): the owner's order for the archive,
  0 what people wrote (and identities, the owners', anything for us), 1 a
  regular's traffic (`xi_is_regular`, 3 distinct days), 2 visitors and
  station talk. A small store (`xi_small`) does not write rank 2. Reuse it
  for any "what goes first" decision in the archive (a fetch order, a
  serving order) rather than a new list of types.
- `xi_is_letter(type)`: message, receipt, reaction: what is carried as mail.
  A `d:` alone does not make a record mail.
- `xi_idset_put/has/fill` (`xprsindex.c`): a set of 32-bit hashes, open
  addressing, 0 = empty, grown by doubling to a board's bound, never
  deleted from: refilled from the source of truth instead. The shape for
  "have I seen this id anywhere" on a board, where a ring forgets too soon.
- `xi_u32_alloc(n)` (`xprsindex.c`): n zeroed uint32s, PSRAM first.
- `xi_v3_scan(st, f, size, first, tab, ids, &next)` (`xprsindex.c`): walk an
  append-only file of self-describing records (magic, own index, length,
  CRC) from the front, stopping at the first one that is not whole. The
  pattern for any store on LittleFS: append only, keep the lookup table in
  RAM, rebuild it by this walk at open, write it beside the data once when
  the file is finished. Never write near the front of a big file there.
- `xprs_vol_info(mount, &total, &free)` (`xprs_common/xprs_vol.h`): a
  volume's size and free space whether it is FAT or LittleFS. Use it instead
  of `esp_vfs_fat_info()` everywhere; `xprs_vol_mount_littlefs()` mounts and
  registers the LittleFS one.
- `idx_rescue_buf(&cap)` (`xprs_app.c`): the biggest buffer a board can
  spare right now, PSRAM first, then the largest internal block less a
  24 KB reserve, halving down to 2 KB. For anything that must carry data
  across a format.
- `xprsindex_set_volinfo(fn)`: the one way the index learns a volume's size
  and free space; a store on a non-FAT volume sets it before opening.
- The parked ask (`xprs_app.c`, `miss_pump`, `gw_pump`): a bearer or httpd
  task notes what to ask (a flag and a name, rate-limited per name), and
  `idx_task` builds, signs and sends it, because signing needs its stack.
  `gw_send(call, wire, len)` reaches a peer the catch-up's way (addressed
  Reticulum, else the lane it was heard on); a new "ask an archive for X"
  reuses both instead of a third copy. Skip a peer whose catch-up page is
  arriving (`cu_peer_t.await`): a second ask ends that replay at the peer.

- **Pick under the store lock, send after it** (`history_common` with
  `hist_pick` / `hist_row` in `xprs_api.c`): an index query collects the
  record numbers its answer is made of, and the rows are read again with
  `xprsindex_get` and sent once the lock is released, gathered into a buffer
  of a few TCP segments. Any handler that answers a network peer from the
  index uses this shape: a send waits up to the socket timeout, and nothing
  may hold the store that long.
- **`ble_back_for_visitor()`** (`xprs_app.c`): the one check that steps
  Bluetooth back while WiFi serves somebody, called on every idx_task pass.
- **`xi_fp_size(FILE *)`** (`xprsindex.c`): a file size from the open
  handle (`lseek` on its descriptor). On LittleFS `stat()` or a size by name
  is a directory lookup, 55 ms on the C3; size a file you are about to read
  through its handle, never by its path.
- **`xi_tail_win_t`** (`xprsindex.c`): a read window that starts on the
  caller's stack and grows once to a heap buffer when the first one was not
  enough (and stays small if the heap says no). Use it for any "read the
  newest N, then more if needed" loop over a flash file: each extra window
  is another open.
- **`addr_wanted()`** (`xprs_app.c`): whether this station owes a WiFi
  address (WiFi on and a network named). Health, the OTA self-test and
  anything else that judges the station by its address ask it.
