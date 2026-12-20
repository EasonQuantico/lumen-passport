<p align="right">
  <a href="protocol-v1.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# Back-screen wire protocol, version 1

Normative specification for streaming a 240×320 RGB565 image from a phone to an AI Passport
over Wi-Fi, with a control plane over the same WebSocket. `protocol/schema/wire.json` is the
machine-readable source of truth; if this document and that file ever disagree, the file wins
and this document is the bug.

## 1. Scope

* **Data plane**: binary frames carrying horizontal bands of RGB565 pixels.
* **Control plane**: JSON text frames (`hello`, `state`, `ack`, `bye`).
* **Out of scope in v1**: video codecs (`h264` was dropped — decoding 720p30 is ~36× the
  C3's pixel budget, see `docs/m0-clarifications.md` §1), per-frame acknowledgements, multi-client
  sessions, audio, and anything the device renders on its own.

The device is a *sink*: it never originates pixels. The phone decides what the picture is and
which bands are dirty; the device validates, copies, and flushes.

## 2. Transport

| Tier | Transport | Status |
| --- | --- | --- |
| Primary | Wi-Fi, WebSocket (RFC 6455) over TLS: `wss://<device-ip>:443/ws` | v1 |
| Accessory | BLE (control plane only; 20–60 KB/s is far too slow for pixels) | v2 |
| Bring-up | USB Serial/JTAG loopback, used to replay fixtures on a dev board | M2 |

The SoftAP serves the single-page app at `https://<device-ip>/` (captive portal, also reachable
as `https://lut.passport/` through the AP's DNS) from the same TLS server that carries the
WebSocket, so the browser needs exactly one origin. The certificate is generated on the device
and is self-signed; the page is therefore reached by scanning the AP QR code, and the browser
shows a one-time certificate warning that the user accepts. Token authentication — not TLS —
is what protects the control plane, which is why the token is required even on this link.

Two device-side consequences of running TLS on a C3 are worth stating here because they are
protocol-visible:

* **One TLS record is 16 KB.** `CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN` must be at least 16384, or a
  browser write split across records desynchronises the WebSocket framing.
* **A TLS session costs ~20 KB of heap.** Clients must not hold extra TLS connections while
  streaming: the page response therefore carries `Connection: close`, and `hello` is accepted
  from one session at a time.

One session per device. The device accepts the first `hello` that carries the correct token and
rejects the rest with `ERR_BUSY`.

## 3. Frame layout

Little-endian, 24-byte header, payload immediately after it. `magic` = ASCII `FP`.

| Offset | Size | Field | Type | Rule |
| --- | --- | --- | --- | --- |
| 0 | 2 | `magic` | bytes | `0x46 0x50` (`"FP"`) |
| 2 | 1 | `ver` | u8 | must be `1` |
| 3 | 1 | `type` | u8 | `1`=frame, `2`=ctrl, `3`=ack, `4`=hello |
| 4 | 1 | `flags` | u8 | bit0 = 1 marks an RLE565 payload; must be 0 when `fmt`=1 (`fmt` is authoritative) |
| 5 | 1 | `fmt` | u8 | `1`=RGB565LE raw, `2`=RLE565 |
| 6 | 2 | `w` | u16 | 1…240 |
| 8 | 2 | `h` | u16 | 1…320 (panel height; usually 320) |
| 10 | 2 | `y0` | u16 | 0…319, first row of the band |
| 12 | 2 | `rows` | u16 | 1…320, number of rows in the band |
| 14 | 2 | `payload_len` | u16 | 0…16384, must equal the bytes actually following the header |
| 16 | 4 | `seq` | u32 | monotonic per session, gap-tolerant |
| 20 | 4 | `ts_ms` | u32 | sender-side monotonic milliseconds (wraps after 49.7 days) |

### 3.1 Band geometry

* Panel: 240 × 320 px, RGB565 little-endian, 2 bytes per pixel.
* Default band height 20 rows → 9,600 bytes of raw payload, 16 bands per full frame.
* Hard payload cap 16,384 bytes → at most **34 raw rows** per band (34 × 240 × 2 = 16,320 B).
  A taller band is not "bigger is better": it blows the cap and the receive buffer.
* `y0 + rows <= h` always. Bands may overlap and may be reordered within the sequence window;
  the renderer paints whatever it receives.

## 4. Validation order

The device validates in exactly this order and reports the first failure; the order is part of
the contract because it decides *which* error code a malformed frame gets.

| # | Check | Failure |
| --- | --- | --- |
| 1 | `magic` equals `FP` | `ERR_MAGIC` |
| 2 | `ver == 1` | `ERR_VER` |
| 3 | `type` is a known value | `ERR_TYPE` |
| 4 | header fits the buffer, `payload_len <= 16384`, declared length equals actual | `ERR_LEN` |
| 5 | `fmt` is a known value | `ERR_FMT` |
| 6 | `1 <= w <= 240`, `1 <= h <= 320`, `1 <= rows <= 320`, `0 <= y0 <= 319`, `y0 + rows <= h` | `ERR_BOUNDS` |
| 7 | `fmt=1` requires `payload_len == w * rows * 2` and `flags` bit0 clear | `ERR_OVERSIZE` |
| 8 | `seq` not a duplicate and not older than `highest - 31` | `ERR_SEQ` |

Runtime conditions are checked before the payload is copied:

| Condition | Error |
| --- | --- |
| No `hello` yet | `ERR_NO_SESSION` |
| Previous band still flushing to the panel | `ERR_BUSY` |
| Requested rate above the cap (5 fps below 20 % battery, else `caps.fps_max`) | `ERR_LOW_BATTERY` |
| Anything the device cannot classify | `ERR_INTERNAL` |

## 5. Error codes

| Code | Name | Meaning |
| --- | --- | --- |
| 0 | `OK` | accepted |
| 1 | `ERR_MAGIC` | bad magic |
| 2 | `ERR_VER` | unsupported version |
| 3 | `ERR_TYPE` | unknown frame type |
| 4 | `ERR_FMT` | unknown pixel format |
| 5 | `ERR_LEN` | short header, cap exceeded, or declared ≠ actual length |
| 6 | `ERR_BOUNDS` | geometry out of range or band exceeds the panel |
| 7 | `ERR_SEQ` | duplicate or too-old sequence number |
| 8 | `ERR_BUSY` | previous band still in flight |
| 9 | `ERR_NO_SESSION` | frames before `hello` |
| 10 | `ERR_LOW_BATTERY` | rate cap exceeded on low battery |
| 11 | `ERR_OVERSIZE` | raw RGB565 band size mismatch |
| 12 | `ERR_INTERNAL` | unclassified failure |

Codes are stable forever. New codes are appended; a code is never reused for a different
meaning, and `ERR_*` names are never renamed (the C, Dart and Python sides all match on them).

## 6. Sequence window and dropped frames

`seq` starts at any value and increases; the receiver keeps a 32-entry sliding bitmap:

* `seq > highest`: accept, shift the bitmap by the gap, set `highest`.
* `highest - 31 <= seq <= highest` and not yet seen: accept (in-flight reordering is normal).
* Otherwise (duplicate, or `highest - seq >= 32`): drop with `ERR_SEQ`, increment `dropped`.

There is no per-frame acknowledgement. `seq` plus the drop counter is the loss signal, and it
travels in the `state` message.

## 7. Session lifecycle

```
phone                                device
  │ ── hello (text, token) ─────────► │  validates token, caps → session open
  │ ◄─ state (after each band + 1 Hz idle) ─┤
  │ ── binary frame ────────────────► │  validate → copy → flush band
  │ ◄─ ack (optional, on error) ────  │  only when a frame is rejected
  │ ◄─ bye (reason) ────────────────  │  shutdown / reboot / fatal / user
```

* `hello` must be the first text frame; anything else is `ERR_NO_SESSION`.
* `state` is pushed after every accepted band while frames are flowing, and once per second
  while the session is open but idle. The push-per-band exists so the phone can see `fps`,
  `dropped` and `seq_last` move while a picture is being transferred; the 1 Hz floor is what
  makes silence meaningful. Three consecutive seconds without any `state` (and without data)
  mean the stream is dead: the phone closes and reconnects, the device returns to its idle
  screen.
* `ack` is **not** sent per frame. It carries `{t, seq, code}` and is emitted only when a frame
  is rejected, so the phone can resynchronise without flooding the link.
* `bye.reason` is a fixed enum (`shutdown`, `reboot`, `fatal`, `user`); free text is forbidden
  so a device can never leak a stack trace.

### 6.1 Rate and bandwidth budget

The device does **not** limit frames to `fps_max` bands per second — that reading existed in an
early revision and throttled real streams to one band per second. What is enforced is the
per-frame budget: a valid frame is at most `240 × rows × 2` bytes (`rows` ≤ 320 via the band
geometry, 16384 refused as oversize), and `fps_max` is a *frame-rate* ceiling for the panel's
refresh, applied as `burst + sustained` tokens with `burst` covering one whole picture.

Measured on the reference board, over TLS on the C3, with the default 240×320 desktop:
**480–575 KB/s sustained, i.e. 3–4 pictures per second.** One picture is 14 bands of 20 rows
(≈134 KB), so a band takes ≈17 ms on the wire and ≈0.25–0.3 s per picture. This is the number
to design against: the sender must be able to *skip* pictures (`state.fps` and the local
`bufferedAmount` are the signals) instead of queueing them, otherwise latency grows without
bound while `dropped` stays at zero.

### 7.1 Reconnect backoff

`250, 500, 1000, 2000, 4000, 5000` ms, saturating at 5,000 ms. The phone resets the counter
after a session stays up for 10 s. The device simply keeps accepting `hello` while idle.

## 8. Control-plane messages

Full JSON Schema: `protocol/schema/ctrl.schema.json`. Unknown fields are tolerated (forward
compatibility); unknown `t` values and unknown enum members are rejected.

* `hello` (phone → device): `t`, `v`=1, `proto`="passport-backscreen/1", `device_id`,
  `fw_ver`, `token` (16–128 chars of `[A-Za-z0-9._~-]`), `caps`=`{w:240, h:320,
  formats:[rgb565|rle565], max_payload:16384, fps_max:1…60}`.
* `state` (device → phone, after each band + 1 Hz idle): `t`, `id`, `n` (monotonic state counter,
  u32; lets the phone ignore an out-of-order or duplicated snapshot), `fw_ver`, `online`,
  `battery_pct` (0…100), `fps`, `dropped`, `seq_last`, `uptime_ms`, `rssi_dbm` (−127…0), optional
  `last_error`.
* `ack` (device → phone): `t`, `seq`, `code`.
* `bye` (either side): `t`, `code`, `reason` ∈ {shutdown, reboot, fatal, user}.

## 9. Security posture

* TLS on every path: the SPA and the WebSocket share one `wss://` server on port 443, and plain
  HTTP is answered only by the captive-portal redirect. The certificate is self-signed and
  generated on the device, so the transport protects against passive sniffing and off-path
  injection but does **not** prove the device's identity to a browser that has not seen it
  before; that is what the AP QR code and the one-time certificate exception are for.
* The control plane is token-authorised, not certificate-authorised: anyone who reaches the AP
  and knows the token can drive the screen. The AP password plus the 128-bit token are the
  access boundary; the device only renders what it receives, so the blast radius is the screen.
* Bearer token: 16–128 characters, provisioned with the device (QR/provisioning flow), checked
  on `hello` only. A wrong token is answered with `bye{code:9,reason:user}` and the session is
  never opened.
* No secrets, tokens, or device identifiers are committed to the repository; fixtures use a
  dummy token.
* A second TLS session is refused by running out of heap, not by protocol: the page response
  carries `Connection: close`, and the device keeps one session at a time. Clients must not
  open a second TLS connection (for example a fetch alongside the socket) while streaming.

## 10. Compatibility rules

* `ver` bump for any change to the header layout or to an existing field's meaning.
* Adding a control message or an optional field is **not** a version bump.
* New error codes are appended to the table; existing numbers never change.
* Unknown fields ignored, unknown enum members rejected: that asymmetry is intentional.

## 11. Fixtures and conformance

`protocol/fixtures/` holds the golden corpus; `protocol/tools/cases.py` generates it and
`protocol/tools/gen_fixtures.py --check` proves the disk matches. A conforming implementation
must:

1. accept every fixture whose `expect` is `OK`,
2. reject every fixture whose `expect` names an error, with exactly that code,
3. reproduce the `err_seq` scenario: `seq_first` OK, `seq_replay` `ERR_SEQ`, `seq_too_old` `ERR_SEQ`,
4. validate the control-plane fixtures exactly as `ctrl.schema.json` does.

Python: `python -m pytest protocol/tests -q` (117 tests). C and Dart consumers are checked by
`tests/test_consumers.py` as soon as they exist.
