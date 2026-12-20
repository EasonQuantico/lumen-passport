<p align="right">
  <a href="phone-backscreen.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# LUMEN PASSPORT on the Phone Back-screen

LUMEN PASSPORT turns the FoloToy AI Passport into a small, live photo monitor with a
color-grade workflow. The phone joins the device's SoftAP by scanning a QR code, opens the
HTTPS page, loads a `.cube` LUT or one of the built-in looks, and frames a shot with the
camera or a local photo. Automatic framing follows the viewport: portrait uses 3:4 and
landscape uses 4:3. The Web preview and export keep that framed composition upright.

For the hardware preview, the renderer produces an upright 180 × 240 RGB565 image.
The framed composition is contained inside that fixed portrait output: differing aspect
ratios leave margins at the sides or ends rather than rotating or cropping the composition
again. The phone packs the image into six 40-row bands, each with a 24-byte header and
14,400 bytes of RGB565 pixels, and sends them in sequence over WSS. The device validates each
band and writes it straight to the panel. While Hardware Settings is open, the Web page
stops rendering and sending pixels but keeps the WebSocket connected; closing the settings
view resumes the stream.
Everything outside that viewfinder belongs to the device: a status bar on top, a
lens-barrel column on the right holding the current look and its strength, and a film edge code
along the bottom, so the phone never has to draw the device UI. Pressing OK on the device while
the camera is live sends a remote-shutter request to the phone; the captured still then becomes
a normal LUT preview.

The normative wire format is [`protocol-v1.md`](../../../protocol/docs/protocol-v1.md);
`protocol/schema/wire.json` is the source of truth.

## What it is

- The phone owns every preview pixel and performs all preview LUT math; the device is a sink
  and never generates preview image content. It does own the physical shutter click and its
  persisted on/off preference.
- The app is a single embedded HTML page. It imports 3D `.cube` files, imports photos,
  captures the current camera frame, and exports the graded result at full resolution.
- The device live area remains a fixed upright logical `180 × 240` RGB565 little-endian sink,
  with a 6 fps cap and 230 ms phone pacing (about 4.3 pictures/s). It is always sent as six
  40-row bands, origin `y=20`; raw pixels are never rotated on the wire or in the panel. Auto
  framing uses the loaded video/image dimensions (or the viewport only before a source exists);
  a tall phone camera therefore stays tall in a wide browser. The 3:4 portrait and 4:3 landscape
  buttons explicitly crop to that frame. The preview canvas, export, film framing and develop
  preview follow the resulting renderer aspect and stay upright. The hardware-preview branch
  fits that composition proportionally inside the upright 180 × 240 sink: when the aspects
  differ, margins appear at the sides or ends instead of another rotation or crop. The Web
  preview and export show the same upright composition. Optional thirds, centre and Mi-diagonal guides are drawn over the phone preview,
  never exported, and their mask is synchronized with the device, which can draw its own guides
  on the live view. Only guides are shared prefs here; legacy orientation fields are ignored.
- When hardware settings opens, the device announces the pause and the phone stops its render
  loop, uploads and sends without closing WSS. Leaving settings resumes with fresh timing and
  upload state. A successful live-mode `OK` on the device plays its own synthesized shutter
  click through the BSP audio codec (default on, persisted in NVS). The phone separately offers
  a WebAudio click, enabled by default and adjustable from 0 to 100; it plays only for an actual
  camera capture, not every preview frame or an import.
- Hardware settings has Filters, Guides, Shutter sound, System information and Back entries.
  Filters contains five read-only look metadata rows (Original, Smoke Ember, Warm Sand, Cyan
  Mist and Silver Salt), every locally stored LUT, and Back. The metadata does not duplicate
  the phone's built-in cubes in flash and does not take part in preview rendering. Guides
  toggles thirds, centre and Mi-diagonal overlays on the device's own live view; System
  information is read-only.
  Both imported `.cube` files and filters extracted from a photo are saved automatically to the
  phone's durable library and queued for upload to the device after authentication and catalog
  synchronization. An import is normalized to at most 17³; a smaller source retains its grid.
  The local copy and its queued intent survive reloads and disconnects. A rejected or timed-out
  operation stays local and queued for a later connection instead of being retried in a loop on
  the same connection. Built-in looks remain read-only and are not uploaded.
- One client at a time. The current page connects to `https://lut.passport/ws` without asking
  for or sending a token; the device allows one active session and rejects a second controller
  while that session is open. Supplied legacy tokens are still validated when present.
- Wi-Fi SoftAP with HTTPS/WSS is the real path. The page uses a locally generated self-signed
  ECDSA certificate, so the phone shows the normal certificate warning once. BLE is disabled
  at runtime to leave RAM for TLS; USB Serial/JTAG is an offline loopback for bring-up.
- Boot and waiting pages show one Wi-Fi join QR code, plus the AP name, password, stable page
  domain `https://lut.passport/`, and `ID: PSP-xxxxxx`. Joining the AP and opening the domain
  is sufficient for the page to connect and reconnect automatically.
  The device also renders its own filter bar; the phone only sends a small JSON state message.

## Architecture and why there is no LVGL

| Layer | Path | Responsibility |
| --- | --- | --- |
| Transport and session | `components/link` | SoftAP, HTTPS page, WSS, optional BLE control plane, USB loopback; frame validation, sequence window, rate gate, `hello`, app control forwarding |
| Renderer | `components/render` | 20-row band scratch buffer, direct panel writes, corner mask, backlight, generated CJK glyphs |
| Power guard | `components/power` | CW2017 polling, fps cap and charge-hint policy |
| Application | `main/app_backscreen.c`, `main/app_screen.c` | Lifecycle, tick, status bar, filter bar, pages, buttons |

The picture arrives from the network, while LVGL is a widget toolkit for pictures the device
composes itself. Its BSP layer keeps a ~24 KB static pool for a full-screen framebuffer plus a
refresh task, and every update must hold `bsp_lvgl_lock()`. A full `240 × 320` RGB565 frame is
153,600 bytes and this board has no PSRAM, so it can never be buffered whole. Bands go
straight to `esp_lcd_panel_draw_bitmap()` through `render_panel_push_band()`, which needs one
reusable 9,600-byte scratch buffer. The BSP is untouched: `bsp_display_init()` owns the panel
and backlight, and the renderer uses `bsp_display_panel()`. Pin and power facts follow the
[hardware guide](../../hardware-design/AI_HARDWARE_DEVELOPMENT_GUIDE.md) and
`components/bsp/include/bsp_pins.h`.

The phone parses `.cube` data, uploads it as a 3D texture, applies it in a WebGL2 shader, and
sends the already-graded RGB565 preview. The device never keeps a LUT in RAM: 17³ filters
(14,739 B each) are streamed to the `lutfs` flash store and fetched back chunk by chunk, while
the pixel pipeline stays entirely on the phone. A Web import is normalized and resampled to a
grid no larger than 17³ before it joins that upload queue; a photo-extracted procedural filter
uses the same 17³ upload path and is queued automatically as well. Custom names are UTF-8 limited to 40 bytes. The five
hardware settings look rows are fixed display metadata rather than copies of the phone's R/G/B
3D textures, so a 33³ built-in consumes no device slot and the 17³ store still holds up to 56
records. Web edits reconcile from the device's authoritative renamed/deleted event and a fresh
catalog read. Long names ticker in the selected device row.

## Screen layout and band protocol

| Region | Owner | Content |
| --- | --- | --- |
| `y=0..19` | device | status bar: link lamp + `BLE`, `LUMEN` wordmark, `REC`/`STBY`, fps, battery |
| `x=0..179`, `y=20..259` | phone | fixed upright logical live preview, 180 × 240 pixels (3:4 canvas), 6 bands of 40 rows; the framed composition is proportionally contained, with margins when the aspects differ, and is never rotated or cover-cropped again; the Web preview and export stay upright and complete |
| `x=180..239`, `y=20..259` | device | look column: vertical LUT name, `NN/NN`, strength bar, mode, key hints |
| `y=260..279` | device | film edge code: `LUMEN`, `LIVE`/`STIL`/`IDLE`/`STBY`, film stock, `3:4`, frame counter, sprockets |
| `y=280..319` | device | two 20-row hint bands: key actions and the current state's follow-up |

The layout is a camera, not a dashboard: the phone's picture sits inside a viewfinder frame,
the look column is the lens barrel (name, index, strength, mode, the two key hints), and the
bottom 60 rows are the film edge code plus the two hint bands — perforations on both ends and a status word that
distinguishes live, still, idle and standby. Every region paints only its own rectangle
through `render_panel_push_scratch_rect()`; the phone's bands are the one exception and are
clipped by the device to the preview rectangle.

A band is a 24-byte header plus payload: magic `FP`, version, type, flags, format, panel
`w`/`h`, band origin `y0`, `rows`, `payload_len`, `seq`, and a sender timestamp. Raw bands use
`fmt=1` (RGB565 little-endian) and must carry exactly `w × rows × 2` bytes; `fmt=2` (RLE565) is
defined but nothing decodes it yet, so send raw. Payloads are capped at 16,384 bytes, which
limits a raw band to 45 rows at 180 px (16,384 / 2 / 180); the page sends 40 rows (14,400 bytes)
and six bands per picture, so one picture costs six TLS records instead of twenty-four. Cutting the
record count is what moved the device from 2–3 to 4–5 pictures per second; a 24-row band per frame
is still accepted, so older
pages keep working. `render_panel_push_view()` splits any `rows` up to the full view height into
20-row chunks internally because the panel scratch buffer is one 240 × 20 band.

The device never reflows or scales. It paints the band where `y0` says and drops one whose
`w` is not its own preview width, whose `y0`/`rows` leave the preview area (`y=20..259`), or
whose payload is short. Everything outside `x=0..179` may be written by the device at any time,
so the phone must never paint there.
The packed RGB565 preview is never rotated before banding: geometry is always 180 × 240 and the
firmware never rotates the composed panel view. The phone's adaptive frame is a
presentation/export choice, not a device rotation request. Its hardware preview uses
proportional containment, so a landscape frame has margins rather than a second crop. The guide mask is persisted on both
sides and exchanged in `lut` state/prefs messages; a local pending choice wins until the device
acknowledges it. Legacy orientation prefs sent by older peers are ignored. Guides are a preview
overlay, not part of any exported or uploaded frame.
Sequence numbers run in a 32-bit window; duplicates and stale bands are dropped, and the drop
counter appears in the 1 Hz `state` message. Frames are never acknowledged individually. See
the [protocol specification](../../../protocol/docs/protocol-v1.md) for validation order, error
codes, and fixtures rather than re-implementing this summary.

Two housekeeping rules keep the single TLS slot usable on a 300 KB of free heap device. First,
the page announces its own version in `hello` (`page: 4`, a top-level integer, because the device
parser only scans top-level keys); when a cached older page connects, the device still serves it
but the 1 Hz log and the standby hint tell you to reload —
`link_client_page_stale()` in `components/link/src/link.c`. Second, a 1 Hz reaper
(`ws_reap_tick()` in `components/link/src/link_ws.c`) closes any socket that has finished its TLS
handshake but has not entered a `/ws` session after 15 s. Without it a page that is killed
mid-handshake leaves an orphaned `httpd` session holding a 16 KB receive buffer plus a 16 KB
record, the remaining slot fails its handshake, and the device looks "connected but frozen"
until a reboot. `lru_purge_enable` is also on as a second line of defence.

### One row belongs to exactly one band

Every draw call for panel row `y` must bail out unless
`render_band_start_of(y, BAND_ROWS) == band`. Without that guard the clamps inside
`put_text()` (a lift for CJK baselines, `dy = rows - h` for ASCII) drag rows that sit
in a neighbouring band back into the current one, so every band repaints the same
caption: on the panel that reads as one line of text repeated a dozen times, and the
same bug clips the first and last glyph of a row. The rule is enforced in
`main/app_screen.c` and covered by `tests/backscreen/test_band_ownership.py`.

## Streaming pace and latency budget

The link is sized by the 3:4 preview, not by the panel: 180 × 240 pixels is 86 KB per picture
(6 bands of 14.4 KB), and the device sustains roughly 480 KB/s of TLS payload, so four to five
pictures per second (~370 KB/s) is the design point; six would need ~516 KB/s and does not fit.
The phone sends a picture and then waits `MIN_INTERVAL_MS` (230 ms); the device admits one picture
at a time under its own ceiling of 6 pictures per second (`LINK_FPS_CEILING` in
`components/link/src/link.c`, mirrored by `FPS_MAX` in `main/app_backscreen.c`, which the battery
guard lowers on low charge).

The 230 ms floor keeps a 64 ms margin over the device's 166 ms per-picture window. The ceiling is
judged per whole picture, so a client that paces at the window itself sits on the threshold: any
jitter turns into "this picture is too fast" and drops all six bands of it. Measured on device:
55 s at 230 ms reports 4-5 fps on both ends, `dropped` 0 and an empty send backlog; the same page
at 170 ms with a 6 fps window rejected 33 pictures in 70 s, which is why the pace is not set to
the ceiling. End-to-end latency stays at 230-500 ms.

Faster rates do not fit either: a full 240 × 320 picture is 150 KB, and past 8 requests per second
the receive buffer and the socket stay saturated, the client is reset and the session restarts.
Per-band cost is still ~1.0-1.4 ms to send and ~2.4-2.9 ms to decode and paint, so a picture
costs ~25 ms of device time on top of the TLS writes.



## Filter bar and device controls

The look column and the film edge code are drawn by the device and are not part of the phone
stream. The column carries the current look as a vertical name (up to four characters), the
`NN/NN` index, a strength bar, the mode word and the two key hints; the edge code carries
`LUMEN` plus `LIVE`, `STIL`, `IDLE` or `STBY`. The name is the device's reminder of which look is
applied while the phone is in your hand, and it updates the moment the phone changes filter, so
the two screens never disagree about the look.

When the phone closes its camera the page sends `mode:"idle"`, and the device leaves the
viewfinder for a standby page: a hairline frame, `LUMEN`, and either "phone opens the camera" or
"waiting for a phone" depending on the link. The panel therefore never sits on the last frame of
a session that has already ended.
The look column advertises `OK capture` while live, `OK save/delete` when a still exists, and
stays empty on the home screen or on a still-less state so it never advertises an action the
button does not perform.
The edge code is deliberately film-like. Its left group is `LUMEN` plus the mode word, the middle
group is the film stock the page reports with the `fs` field of `lut/state` (`P800`, `FP4`,
`GOLD200`, ...), and the right group is the frame counter (`01A` … `24A`, wrapping at
`ROLL_FRAMES`). Pressing OK in live mode advances the counter and flashes the panel black for
about 80 ms as a shutter cue, so the device feels like it took a picture even though the phone
owns the sensor. The stock name is only ever printed in ASCII; a Chinese or empty value falls
back to `3:4`. The rule is enforced in code, not only in prose: `put_text_ascii()` refuses CJK and
logs `caption is ASCII-only` instead of letting the band boundary swallow the line.
`tests/backscreen/test_text_rows_fit.py` also scans every text call site and fails when a line
would cross a 20-row band.

The on-device labels are Chinese; this paragraph translates them for readability. The phone
sends this state as a JSON control message:

```json
{"t":"lut","a":"state","i":1,"n":5,"orig":false,"mode":"live","nm":"Smoke","ph":0,"pid":0}
```

`i` is the zero-based selected filter, `n` is the filter count, `orig` is the current compare
state, `mode` is `"live"` while the phone camera is streaming or `"still"` after a capture or
image import, `nm` is the look name to print, `ph` says a still frame exists (`1`) or not (`0`),
and `pid` is the phone's still-frame generation. The device clamps `i`/`n`, and prints `nm` only when every glyph is in the generated
16 px CJK font; anything else falls back to "Original" or "Filter NN/NN", so a custom `.cube`
name can never show up as empty boxes. The name matters during live preview: the phone screen is
in your hand, so the device bar is the only reminder of which look is currently applied.

Live mode and the presence of a still frame decide what the `OK` key means on both ends. While
streaming, `OK` asks the phone for a shutter; once the still frame is on the device, the next
`OK` opens a save/delete overlay, `UP`/`DOWN` move between the two choices, and a third `OK`
confirms. Save sends the picture to the phone; Delete drops the pending still and returns to the
camera (or idle for an imported image). The page hides its compare button when there is no still
frame, so a press never ends in a "nothing happened" toast.

The overlay and its follow-up are drawn with text, not only colour blocks: the title changes
between "Save this photo?" and "Delete this photo?", the two buttons are `Save` / `Delete`, and
the footer changes with the selection (`UP/DOWN switch · current: save/delete`, then
`OK save to phone` / `OK delete and return`). The same two hint lines under the film edge code
change with the selection, so the bottom of the screen never still advertises "change filter"
while the overlay is open. Saving then shows a "Saving" card with "check the phone" for 2.6 s;
during that card short button presses are ignored and phone bands are dropped so the card cannot
be painted over. The device sends the still's `pid` with the save/delete decision, and the phone
checks it before acting; replacing or clearing the still invalidates an old overlay instead of
exporting the wrong picture.

| Input | While a client is connected | Otherwise |
| --- | --- | --- |
| OK, short press | `live`: ask the phone to capture and, once the request is accepted, play the device shutter sound; `still` with a photo: open the save/discard overlay | Next device page |
| OK, overlay open | Confirm the highlighted choice | — |
| UP / DOWN, overlay open | Switch between save and discard | — |
| OK, long press (500 ms) | Open hardware settings, which pauses phone rendering/sends while leaving WSS up (Filters, Guides, Shutter sound, System information, Back). UP/DOWN selects and scrolls; OK enters Filters, Guides or System information, toggles Shutter sound, or activates Back. Long names ticker in their selected row. Long OK again performs a clean shutdown into deep sleep. | Open hardware settings; long OK again inside settings sleeps. |
| UP | Previous filter | Back to the boot information page |
| DOWN | Next filter | Cycle backlight 25 % → 50 % → 100 % |

The Filters page contains the five read-only built-in metadata rows (Original with no grid
suffix, then Smoke Ember 33³ and Warm Sand, Cyan Mist and Silver Salt 17³), every LUT stored
over the link, including long names that would not fit the normal filter bar, and a Back row.
Built-in rows are informational and never deleted from NVS. UP/DOWN moves between entries and
a short OK on Back returns to the root settings page. On Shutter sound, a short OK toggles the
NVS preference, updates the row and previews the click when newly enabled; a failed save shows
a notice instead of claiming success. A double OK on a stored row asks `Delete LUT?`; UP/DOWN
chooses Cancel (the default) or Delete and OK applies the choice. Hardware settings does not
expose rename. The Guides page has independently selectable Thirds, Centre frame and
Mi-diagonal rows plus Back; OK toggles a row and saves only the guide mask.
The mask is applied only to the live device view, never to the phone export. Changes made on
the device are broadcast to the Web page; the same mask can be changed there and is then
acknowledged back by the device. System information shows read-only hardware/network details
with a Back row. While settings is open the device broadcasts
`{"t":"lut","a":"settings","open":true}` and leaving, sleeping, resetting or losing the session
broadcasts `open:false`. On the open notice the phone marks its viewer paused, stops rendering,
uploading and sending preview frames, and keeps the WebSocket open. Closing the notice resets
its pacing and upload state before streaming resumes, so no stale async pack result is sent
after either transition.

The phone sends the corresponding control messages back to the device:

```json
{"t":"lut","a":"prev"}
{"t":"lut","a":"next"}
{"t":"lut","a":"compare"}
```

and the device answers the shutter and the overlay with:

```json
{"t":"capture","a":"shot"}
{"t":"capture","a":"save","pid":7}
{"t":"capture","a":"discard","pid":7}
```

`shot` is device-to-phone only: the phone owns the camera, captures the current video frame,
freezes it, and reports `mode:"still"` with `ph:1` in the next `lut/state`. `save` makes the page
export the graded frame as a PNG download; `discard` drops the pending still and returns to the
camera (or idle for an imported image). The page must not open its own save dialog: the device
owns the decision. The page uses the same `pid` from the state message to reject a late
decision for a picture that is no longer current.

While the boot information page is visible, incoming bands are dropped so its information
stays readable; the phone's next full-screen pass repaints the area afterwards. Button
callbacks only record events; the main loop does the panel work.

The fps cap is decided once per second by the power guard, not by the renderer:

| State of charge | Behaviour |
| --- | --- |
| ≥ 20 % | Full cap, 6 fps |
| 5..19 % | Cap halved to 2 fps |
| < 5 % | Frames refused with `ERR_LOW_BATTERY`, charge hint shown |

Backlight has two layers: the extreme-low-battery blank wins first, then the user's 25/50/100 %
setting applies. Shutdown suspends the panel and arms a GPIO0 low-level deep-sleep wake with
`esp_deep_sleep_enable_gpio_wakeup()`, falling back to a 30 s timer wake, so a long press cannot
leave the screen unrecoverable. ESP32-C3 has no `ext1` wake source, which is why the GPIO wake
API is used instead. Battery percentages come from the CW2017 with the board's cell profile and
are advisory.

## Filter storage on the device

Saved filters get their own flash partition instead of living in NVS:

| Item | Value |
| --- | --- |
| Partition | `lutfs` (`data/fat`), offset `0x710000`, size `0xe0000` (896 KB) |
| Application | `factory` shrinks to `0x700000` (7 MB) to make room |
| Slot | `LUT_SLOT_BYTES` = 4096 |
| Header | 16 B: magic `LUT1`, version (2 current, 1 legacy read-only), name length, grid, data length, generation, CRC32 |
| Payload | `grid³ × 3` bytes, 8 bit per channel, RGB |
| Name | ≤ 40 bytes (`LUT_NAME_MAX`), matched case-insensitively; JSON-safe printable names only |
| Grid | 2…17 (`LUT_GRID_MAX`); the phone extraction panel always uses 17³ = 14,739 B |
| Capacity | **56 records** at 17³ = 896 KB ÷ 4 slots (16 KB per record) |

A 17³ record spans four contiguous 4 KB sectors (14,739 B data + 16 B header + padded name);
legacy 10³ records remain readable and still consume one sector each. `main/app_lut_store.c`
owns the format (`esp_partition_*` only — no FAT driver, no `esp_vfs`). The page footer reports
the device's `cap` (56) as the 17³ limit and never hard-codes it. A new record is written into a
separate free span; the old same-name record is erased only after the new header is committed.
If no independent 4-slot span exists, `begin` returns `ESP_ERR_NO_MEM` instead of destroying the
old record. Legacy entries can therefore make the store full/fragmented and block new 17³ saves;
they are never auto-deleted. A 16-bit generation field makes the newer record win if power is
lost after the new header but before the old record is erased.

## Moving filters over the back-screen link

Filter operations are control messages on the same WebSocket as the frame stream, and only
after a `hello` opens the session without token entry; a legacy client-supplied token is
still checked and a wrong or malformed value is rejected. That path is deliberately small:
`WS_CTRL_MAX` is 1,024 B for inbound text frames and each outbound queue slot (`WS_TXQ_LEN`) is
1,024 B. A 17³ LUT is 14,739 B → 19,652 base64 characters, so it never fits one message:

- **upload**: `{"t":"lut","a":"put","nm":"…","grid":17,"i":0,"n":26,"d":"<768 chars>"}`
  — 26 chunks of 768 base64 characters (576 B raw) sent 80 ms apart. The device decodes each
  chunk straight into a 4-slot flash span with `app_lut_store_begin/write/finish`; it never
  assembles the 14.7 KB LUT or its 19.6 KB base64 in RAM. After the last chunk it answers
  `{"a":"ok","nm","count"}`. An error carries `"op":"put"` and cancels the page's remaining
  timer chain; a new upload gets a new generation and any chunk from an old one is rejected.
- **list**: `{"t":"lut","a":"list","i":<offset>,"n":12}` →
  `{"count":n,"total":N,"off":<offset>,"cap":56,"items":"A|B|C"}`. The page accumulates pages
  and advances by `off + names.length`, not by deduplicated names. 12 names of ≤40 bytes plus
  JSON overhead still fit one 1 KB frame.
- **download**: `{"t":"lut","a":"get","nm":"…","i":k,"q":<fetch generation>}` returns exactly
  one chunk `{"a":"data","nm","grid","i","n","q","d"}`; the page only asks for `k+1` after it
  has `k`, matches `q` so a late chunk cannot attach to a newer fetch, and retries a missing
  chunk up to twice before giving up. At `i=0` the device verifies the whole record's CRC by
  reading it in 256 B blocks.
- **rename**: `{"t":"lut","a":"rename","from":"old","to":"new"}` changes only the stored name.
  Both names use the same printable, JSON-safe UTF-8 budget and the new name must not collide.
  Success replies `{"a":"ok","nm":"new","count":N}` and then the authoritative
  `{"a":"renamed","from":"old","nm":"new","count":N}`. The page keeps the operation locked
  between those two messages and updates only the matching device-backed entry. A rename is
  offered on the phone for the selected device entry, never in the device's own settings UI.
- **delete**: `{"t":"lut","a":"del","nm":"…"}` replies `ok` with the name and new count, then
  broadcasts `{"a":"del","nm":"…","count":N}`. Any active upload is cancelled and the uploader
  may retry from the start; a failed delete changes neither list. The page removes only the
  matching device-backed entries, invalidates fetches for that name and selects a remaining
  look when the deleted one was active. The device asks for confirmation before sending it.
- **settings visibility**: `{"t":"lut","a":"settings","open":true|false}` is an unsolicited
  state notice, not an acknowledgement. Rename/delete/put acknowledgements never replace it;
  the hardware settings transition itself pauses and resumes the phone's pixel pipeline.
- **catalog reconciliation**: after an authoritative `renamed` or `del` event, the page
  requests the device catalog again from offset 0 instead of trusting only its cached names.
  Rename commits the new record before trying to erase the old one; a failed cleanup retry
  does not undo the new name. If the old-named record survives, the refreshed list exposes
  it so the user can select and delete it individually. This never changes local-only looks,
  including ones with the same name.

The chunking is not cosmetic: the first version sent one 4,000-character message, and the
device dropped the socket because the text frame exceeded the 1 KB receive buffer.
`tests/backscreen/test_lut_store_contract.py` pins partition size, slot span, name budget,
both frame limits, the page chunk length and the 26-chunk count together.

### Local-first LUT library and device synchronization

The phone library is the user's durable copy. Both imported `.cube` files and filters extracted
from a photo are saved automatically to IndexedDB (`lumen-passport-library`, store `luts`) as
soon as they are created, then queued for the device. Built-in looks remain read-only firmware
metadata and are not uploaded. Each local entry has an independent ID, a phone copy named
`lut.name`, and optionally `deviceName` for the corresponding device record. The phone copy is
never overwritten or removed when a device upload, rename or delete is pending or confirmed;
the device can therefore hold a normalized upload copy while the phone keeps its original
full-resolution or procedural look.

`lutForDevice()` samples the look in normalized RGB coordinates with the existing trilinear
`sampleLut()`, rounds RGB to 8 bits, sets alpha 255, and uses `min(17, grid)`. A larger cube is
reduced to 17³ before the 26-chunk uploader sees it, while a smaller source keeps its grid (the
device accepts 2..17). The normalized copy never replaces the phone's texture. Upload,
rename and delete intents are persisted before the first network frame. IndexedDB writes are
serialized; a failed local write is reported and blocks synchronization rather than claiming
that the change is durable. If browser storage is cleared, the local library and queued
intents are lost; they are not recoverable from the device.

`pumpImportedLutSync()` runs when the library is ready, the authenticated socket is open, no
save/rename/delete/catalog fetch or library write is in progress, and the current connection
is not blocked. It works in order: pending uploads, then pending renames, then delete
tombstones. An upload collision with a device or queued name receives a deterministic
available device name; the phone copy keeps its own name. A successful `put ok` marks that
device name as stored. Device errors, timeouts and invalid or unrepresentable uploads are
reported and stop automatic retry on that connection; valid pending intents remain in the
library and are retried after reconnect and catalog synchronization. Disconnect clears only
transient busy state. This is durable, at-least-once intent with catalog reconciliation, not
an exactly-once or transactional guarantee against a crash during the device operation.

Renaming or deleting a stored look is local-first too. Controls appear for a device-linked or
deleting entry, not for built-ins or a purely local look. While offline the page can remember a
rename or delete intent; controls disable while an operation is busy. Rename changes the
phone copy immediately and stores a pending device rename; if the desired name conflicts with
another stored or queued name, the phone reports it rather than overwriting. Delete removes
only the device link, retaining the phone copy. Both wait for authoritative device events;
after either event the page refetches the catalog from offset zero so an old name left by a
partial device-side cleanup is visible and individually deletable.

### Extracting a filter from a style photo

The "✦ Extract filter" control derives a filter from a single photo: the image is downsampled to 48×48,
split into eight luminance buckets, and each bucket records its average colour ratio
plus the frame's black/white points and mean saturation. Neutral grey is then
re-tinted by those ratios, contrast-stretched to the measured black/white points, and
a **17³** grid LUT (4,913 samples, 14,739 B) is generated through `makeProcLut()` — the
same render path as an imported `.cube`. The higher grid gives much finer tonal and
colour transitions than the old 10³ extraction. The name is editable up to **40 UTF-8 bytes**
and cannot contain control characters, `|`, quotes or a backslash; an empty edit falls back to
the built-in default extraction label. Extraction validates the edited name and reports a specific error instead of silently
shortening it; photo names are only used as suggestions when printable. Confirming extraction
saves the local entry and queues its upload automatically; there is no separate “Save to
camera” step. Local duplicates are allowed because entries have independent IDs, while the
device name chosen for synchronization is unique.

On connect the phone pages through `list` until all names arrive, pulls unknown saved filters
chunk by chunk, and reconciles them with local records by stable ID and device name. A camera
badge marks a linked device copy, not the only place the look exists. Reloading restores local
entries, pending renames/deletes and tombstones. The device's replies remain authoritative for
its own records: a rejected upload or rename is reported, while a valid local intent remains
available for later retry. An old-named record surviving a failed device cleanup is shown by
the authoritative refresh rather than hidden by an optimistic phone-side rename.

### Polaroid ejection instead of a spinner

A 24 MP re-grade takes a few hundred milliseconds. Instead of a progress bar the page
shows a polaroid card sliding out of a dark slot while the photo develops from the top
down (a wet edge separates developed and undeveloped halves), captioned
load / develop / fix / wash / print plus a percentage. The animation is driven by the same
progress fraction the export loop already computes, so it costs nothing extra.

## Using the LUT app

1. Turn the device on and wait for the QR onboarding page. Scan the Wi-Fi code to join
   `Passport-XXXX` (or join it manually with the printed password). The phone OS probes the
   network to decide whether it is captive: Android's `generate_204` probes are answered with
   `204 No Content` so the phone keeps the association and does **not** pop up a "sign in"
   sheet; iOS and other probes still receive the HTTP 302 to the page, so iOS may open it
   automatically.
2. Open `https://lut.passport/` in the phone browser. On Android the page never opens by itself,
   because the `204` above tells the OS the network is fine; on iOS it may open automatically.
   The certificate is self-signed for `lut.passport`, so accept the browser's one-time warning
   (`Advanced` → `Proceed`). No token entry is needed: opening the page on the joined AP
   connects automatically. The service still checks the supplied token if a legacy client sends
   one, rejects a wrong/malformed one, and accepts at most one active controller session.
3. Wait for the page to connect. It reconnects automatically after a temporary drop. An
   incompatible or busy admission is shown as an explicit error/retry state instead of looping
   indefinitely in the background.
4. Pick a look: Original, one of the built-in looks (Smoke, Warm Sand, Blue Mist, Silver
   Salt), or import a `.cube` file. The page shows a five-card filter bank on phones. The five
   hardware settings look rows are firmware metadata, not copies of these preview textures.
   Imported files and photo-extracted filters are saved automatically in the phone library and
   queued for the camera as a normalized copy at most 17³ (a smaller grid is kept), uploaded
   when authenticated and no other LUT operation/fetch holds the link. The local copy and
   pending intent survive reloads and temporary disconnects. A device error or timeout reports
   failure without deleting the local look; that valid intent waits for a later connection,
   while an invalid or unrepresentable upload stops retrying on the current connection.
5. Tap the camera button to start live preview. Because the page is HTTPS, `getUserMedia` is
   available. The page asks for the **rear main camera** (`facingMode: environment`, preferring a
   `deviceId` whose label matches back/rear/main and rejecting front, ultra-wide, tele, macro and
   depth cameras) at the **highest 4:3 mode** it will give — 3840×2880 down to 1280×960, then any
   rear camera. Auto uses the real video dimensions after metadata arrives without cropping
   (and then preserves the actual still/video aspect in the upright Web preview and export). An
   explicit 3:4 or 4:3 frame centre-crops only to the selected aspect before preparing hardware
   output. Still photos are taken with `ImageCapture.takePhoto()` so grading gets the sensor's
   full-resolution JPEG, not a preview frame. If the browser refuses the camera, the page falls
   back to the native capture picker.
   The **FIELD KIT** frame buttons choose Auto, 3:4 portrait or 4:3 landscape. Auto takes the
   source's actual orientation and dimensions (falling back to the browser viewport only before
   media is loaded), and an explicit choice is remembered across reloads. The canvas, guide
   overlay and export all follow the resulting phone composition and stay upright. A landscape
   phone browser with a tall camera still shows a tall full composition in Auto. The
   hardware-preview branch fits the framed output proportionally inside the fixed portrait
   180 × 240 sink. A landscape frame therefore has margins at the top and bottom; a portrait
   frame has margins at the sides when needed; square and other aspects are likewise
   contained. Nothing is rotated or cover-cropped a second time. The Web preview/export and
   guide overlay show the same upright composition. The device stream remains six
   upright RGB565 bands and the panel is never rotated; host frame choices are local-only and
   legacy orientation fields are ignored. On mobile the preview remains visible while the
   controls scroll independently; narrow landscape (≤480 px wide) stacks the preview above its
   scrollable controls.
   The thirds grid, centre cross and Mi-diagonal guides are independently switchable, drawn
   over the phone preview and never exported. Their mask is also sent to the device for its
   live-view guides; the device can change the mask and the phone applies that authoritative
   preference when it has no unsent local change.
6. Press OK on the device in live mode to trigger the remote shutter. The phone freezes the
   frame, the device bar switches to `Filter NN/NN`, and the photo can be graded and previewed.
   Adjust strength, tap compare, or use the device's UP/DOWN/OK keys to switch and compare
   looks while the phone stays in your pocket. Once the live capture request is accepted by
   the link, the device plays its own synthesized shutter click from the BSP audio output;
   no click is played when the request is rejected or when only the phone is capturing an
   import. Its hardware settings shutter-sound row switches that click on/off, saves the choice in
   NVS and previews it when enabled. The hardware click has no volume row. Separately, the
   page's **Shutter** switch and 0–100 volume control govern its WebAudio click, which plays
   only for an actual phone camera capture and can be muted independently. Changing previews,
   importing photos or pressing export does not trigger either click.
7. Import a photo or drop/paste an image if you do not need the live camera, then export a
   full-resolution PNG or JPEG. The **film frame** option wraps the export in a film strip:
perforations above and below the picture, a rounded bevel and a soft diagonal light sweep for
depth. The strip and lettering scale to the short edge for both 3:4 and 4:3 exports, keeping
their margins and the picture clear; preview guides are never included. The strip carries no
lettering at all — every mark is printed inside the picture, as a
flowing-light watermark rather than a busy border: `LUMEN PASSPORT` and `24mm f/1.8` across the
   top, stock plus date at the bottom left, and `FRAME NNA` at the bottom right. Long-side
   dimensions and short-edge-based typography keep those labels clear of one another on wide
   exports. `flowPrint()`
fills each line with a gradient whose highlight sits mid-line and falls off to amber at both
ends, then masks a narrow diagonal white band with the glyphs and blends it back with
`lighter`, so the light really travels across the strokes; a faint cyan/amber fringe and an
amber glow keep it readable over any picture. The frame counter advances per capture, not per
export, so exporting the same picture twice keeps its number. Lettering uses `printSpaced()` so
the top and bottom lines keep the same typographic rhythm as the device edge code;
   leave it off for a clean picture. **Dither** and **grain** are shader-side finishing (a 4×4
   Bayer offset and a hash-noise grain), meant to stop a perfectly smooth gradient from looking
   digital on a 240 px panel; both are off at 0 and can be driven from the console with
   `window.__lumen.setFx({dither, grain})`. Grading and packing run in a Worker so a slow phone
   cannot starve the 1 Hz heartbeat; processing is local and no photo or LUT leaves the phone.
   While the full-resolution pass runs, the page shows a **develop card** — framed at the chosen
   3:4 portrait or 4:3 landscape aspect — where the
   picture rises out of the black behind a moving liquid line, with the stage word (load, develop,
   fix, wash, print), a segmented progress bar and a percentage. The reveal is drawn from a
   downscale 288 pixels wide (288×384 portrait or 288×216 landscape), so it follows the same
   composition as the export and costs nothing next to the grading pass. The card only appears
   when the render takes longer than one frame. Preview guides are not part of that downscale.

## Hardware acceptance test

Use this sequence after flashing the merged image. Record the first failing step and a photo
of the device screen; that is more useful than a broad "does not work" report.

1. Power on. Confirm the boot page shows `LUMEN PASSPORT`, one Wi-Fi QR code, the AP name,
   password, `https://lut.passport/`, firmware version, and ID. No text should overlap or
   repeat across bands.
2. Scan the Wi-Fi QR. The phone should join `Passport-XXXX`. Android shows no sign-in sheet
   because its connectivity probes receive `204`; that is the expected behaviour, not a failure.
   iOS may still open the page by itself.
3. Open `https://lut.passport/` if the page is not already open. Accept the self-signed certificate
   warning once. The page should connect automatically without token entry, and only one
   controlling session may be active. Check that an incompatible, rejected, or busy admission
   is reported on the page instead of causing an endless silent retry loop.
4. Tap the camera button and allow camera permission. The device should show the live phone
   camera — not an all-black or zero-filled band — in the 180×240 preview area within a few
   seconds; the filter bar should show the name of the selected look on the left and the `OK`
   capture hint on the right. Test the layout at
   320×480, 390×844, a tall portrait viewport and short landscape viewports. The preview must
   stay visible while controls scroll independently underneath it; a very narrow landscape
   viewport places the preview above a separately scrollable control area instead of collapsing
   it to a tiny rectangle. Auto uses the actual camera/image dimensions and orientation, not
   the browser viewport, and updates when media metadata arrives. For example, a tall phone
   camera in a wide browser should remain tall. The phone's Web canvas, preview and exports
   stay upright and follow that final aspect; the Web preview and export show the same whole
   composition as the hardware preview. Only an explicit 3:4 or
   4:3 choice centre-crops to the chosen aspect, and that local frame choice survives reload.
   It is not sent to or persisted on the device. For the hardware preview, the framed
   composition should appear upright and proportionally contained in the portrait 180×240
   area, with margins when the aspects differ and no extra rotation or cover crop. Neither the
   packed bands nor the panel are rotated: the device always receives six fixed upright bands
   rendered from the phone's framed composition.
   Toggle the thirds, centre and Mi guides: they affect only the phone preview and the device's
   live-view overlay, never a captured/exported image. Confirm the mask reaches the device and
   that toggling a guide on the device's Guides page updates the phone when it has no unsent
   local change. Reload while disconnected after changing a guide: the local pending guide
   choice should stay visible and synchronize after reconnect; once acknowledged, both sides
   and a subsequent reload should show the same guide mask. The local frame mode, by contrast,
   stays on the phone and does not wait for or follow device state.
5. Press OK on the device. Once the request is accepted, the device should play its own
   shutter click from the audio output (unless the hardware shutter sound is off). Rejected/ignored requests
   should stay silent. The phone should freeze the current frame; the device bar should
   keep showing the look name (or the index) and switch its right side to the save/delete hint.
   Change the filter on the phone and with UP/DOWN; the preview, the bar name, and the index
   should follow. Press OK again to open the confirmation card: the title, button labels,
   bottom card line and the two hint lines must all follow the highlighted choice. Save should
   export the captured still and return to live; Delete should drop the pending still and
   return to live (or idle for an imported image). The confirmation must not change to another
   photo if the phone imports a replacement while it is open.
5b. Long-press OK from the normal screen. Hardware settings should list Filters, Guides,
   Shutter sound, System information and Back. UP/DOWN should select every row; OK enters a
   submenu or toggles sound, and Back returns to the previous level. Filters should contain
   the five read-only built-in rows Original, Smoke Ember, Warm Sand, Cyan Mist and Silver
   Salt, the full stored-LUT catalog and Back. Long stored names should ticker inside their
   selected row. The built-ins must remain with no stored filters at all and cannot be
   deleted. On Shutter sound, short OK toggles the saved preference, updates its displayed
   state and previews the click when turning it on. Check that it survives reconnect/reboot
   and that saving reports failure rather than false success if NVS cannot commit. Guides
   should offer Thirds, Centre frame, Mi-diagonal and Back; each short OK toggles its overlay
   and persists the mask, which must survive reboot and agree with the phone unless a local
   change is awaiting acknowledgement. Guides apply only to the live view, not exports.
   System information should show read-only details and a Back row. While settings is open
   the phone preview should pause and say so, but the connection should remain up; returning
   to live should resume with fresh timing. Long OK inside settings should sleep. Double OK
   on a stored catalog entry should show delete confirmation, defaulting to Cancel:
   Cancel/return must keep the entry, while Delete must persist across reconnect. Double OK
   on a built-in row, a guide row or the sound row must not offer to erase a filter or setting.
6. Import a local image and a `.cube` file, change strength, and export PNG/JPEG. Importing a
   `.cube` automatically saves it to the phone library and queues its normalized device copy
   after authentication/list synchronization. With a grid above 17 the upload metadata should
   read `CUBE <source>³ → camera 17³`, while a smaller cube retains its grid. Check that it
   appears in the stored device catalog, can be fetched back, and that reloading or reconnecting
   during a pending upload restores the local look and retries after catalog synchronization.
   A device error or timeout should report failure without deleting the valid local intent;
   automatic retry stops for that connection and resumes after reconnect. Invalid or
   unrepresentable uploads are reported and not retried. Built-in looks must not create device
   records. The exported file should keep the source resolution (capped at 4096 px / 24 MP)
   and the final Auto (actual source) or explicit 3:4/4:3 composition. Check both tall and
   landscape exports: film-frame perforations, corner labels and flowing watermark text must
   stay inside the image and not overlap, and preview guides must be absent. Extracted
   procedural filters are not `.cube` imports, but confirming extraction likewise saves a
   durable phone copy and queues a 17³ upload automatically. Try a long UTF-8 name near the
   40-byte limit and an invalid one (quotes, `|`, backslash or control characters); reject the
   invalid edit, then confirm the valid extraction. It should appear as a device entry after
   reconnect and remain in the phone library across reload. Rename/delete controls belong
   only to device-linked or deleting entries, not built-ins or purely local entries. Rename a
   linked entry, reload during a pending operation and confirm the phone keeps its edited
   name while the device catalog and Web list reconcile after acknowledgement. A duplicate
   target name must be rejected rather than overwrite another look. Delete a non-active
   entry, then an active one after testing cancel: the device list must lose it without a
   phantom entry, and the phone must not keep sending the deleted look, but its phone copy
   must remain. If device cleanup leaves an old-named record after a successful rename, both
   the device catalog and refreshed Web list must show it for separate deletion. Local-only
   looks, including ones with the same device name, must remain untouched. Finally, check
   that clearing or denying browser storage reports that local persistence is unavailable;
   the durable queue is not a guarantee against lost browser storage or a crash at the
   device during a multi-step rename/delete.
7. Reboot the device without reflashing. The AP password and page token should stay the same;
   the phone should reconnect automatically after the device is back. Stored LUTs, all five
   built-in rows, the hardware sound preference and the guide mask should still be present.
   The phone and device should agree on guides after reconnecting. The frame choice is local:
   the device has no orientation preference to restore, and the phone's frame mode survives
   its own reload independently. Check that the phone's shutter sound enable/volume settings
   also survive its own reload independently of the hardware sound setting.
8. Report the failing step, phone model/browser, whether the phone stayed on the AP, and any
   serial station connect/disconnect log lines.

## Build and flash from `0x0`

```bash
./tools/validate.sh --static      # repository checks + host tests
./tools/validate.sh --firmware    # ESP-IDF build + merged-image verification
```

Both need an activated ESP-IDF 5.5.3 environment; see [build and test](build-and-test.md) for
the toolchain and [firmware layout](firmware-layout.md) for partitions and the flashing data
policy. The firmware gate writes `build/FoloToy-AI-Passport-full.bin`, flashed at `0x0`. The
helper scripts wrap the same commands and add port detection and a confirmation step:

```powershell
.\tools\backscreen\build.ps1 -Repo C:\work\ai-passport
.\tools\backscreen\flash.ps1 -Repo C:\work\ai-passport -Port COM5
```

```bash
bash tools/backscreen/build.sh --repo ~/work/ai-passport
bash tools/backscreen/flash.sh --repo ~/work/ai-passport --port /dev/ttyACM0
```

`build.ps1`/`build.sh` run `idf.py build` and `idf.py merge-bin`, falling back to
`esptool.py merge_bin`. `flash.ps1`/`flash.sh` build the image when absent, detect the serial
port by asking the chip to identify itself, print what will be written, and require typing
`YES` (`-Yes`/`--yes` skips it). Both warn that a merged flash can reset NVS and PHY data; the
AP password and token live in the separate `identity` partition at `0x7F0000`, outside the
merged image, so normal `0x0` updates keep them. A full-chip erase also removes `identity`,
NVS, and calibration data and is not recommended. Flashing needs the user's approval, and a
successful build is not hardware validation.

## Connection troubleshooting

- Always open `https://lut.passport/`. Plain HTTP port 80 is a captive-portal helper: Android's
  connectivity probes (`/generate_204` and friends) are answered with `204 No Content`, so the
  phone keeps the Wi-Fi association and does not show a "sign in to network" sheet; every other
  request returns a 302 to the tokenless HTTPS page. The device's DNS resolves `lut.passport`
  (plus the common connectivity-check domains, with the authoritative-answer bit set) to
  `192.168.4.1`. Other names return NXDOMAIN instead of a global DNS hijack. If HTTPS startup
  failed, port 80 redirects to the fallback `http://lut.passport:8080/` instead.
- The SoftAP has no internet uplink. Android and iOS may switch back to a cellular or home
  network because the AP reports no internet; disable "auto-switch network", "Wi-Fi assistant",
  or mobile data while testing. The page and camera work without internet.
- The AP password and page token are generated once and stored in the dedicated `identity`
  partition at `0x7F0000`, so a reboot or a normal `0x0` merged-image update keeps the same
  credentials and the phone can reconnect automatically. A full-chip erase or an explicit
  write over that partition generates a new pair; rescan the QR code after that.
- The AP accepts up to four associations so a reconnect is not rejected while the old station
  ages out. The session itself remains single-client. Serial logs report station connect and
  disconnect events, including the disconnect reason, for diagnosis.
- The TLS server keeps exactly one client connection (`max_open_sockets = 2`, one listening
  socket plus the page). This is a correctness requirement, not an economy: a browser opens
  extra connections on its own (connectivity probes, icons, retries), and every concurrent
  handshake competes with the WebSocket for the same mbedTLS context. A ten-minute soak with a
  real phone produced a `mbedtls read error :-0x7100` roughly every six seconds and then
  `WS frame is not properly masked`, which the page hid by reconnecting. With one slot, extra
  connections are closed at accept time and the stream stays clean; a pure WebSocket client
  never triggered the problem even at 1,800 bands.
- The certificate is self-signed; accept the browser warning once. Its validity starts in 2020 so
  a phone with an unsynchronised clock does not reject it as "not yet valid".
- Captive-portal auto-open is best-effort: it depends on the phone OS honoring DHCP option 114,
  DNS probing, and the HTTP 302. If no notification appears, open `https://lut.passport/`
  manually; the Wi-Fi QR only joins the network, it cannot itself open a browser page.

## Validation status and known limitations

Current results are recorded in the delivery report and the repository's validation output.
At minimum the static gate covers repository checks, the host C suites, `protocol/tests`, and
`tests/backscreen`; the firmware gate verifies the merged image and its offsets. Device tests
must be reported separately, and no build result is hardware validation.

The final static gate passed 412 repository checks, 656 host/backscreen tests and 113
protocol tests, with 4 skipped. The final firmware gate passed against ESP-IDF v5.5.3 and produced
`build/FoloToy-AI-Passport-full.bin`
(2,054,400 bytes, SHA-256
`f2b699961da3990f7daec9e9885f40cf7044cb1ba9304f2a81277d89aa929f51`), with a
1,988,864-byte application at `0x10000`. Its layout and merged-image checks passed, and
the verified archive was placed under `build/firmware/f2b699961da3990f7daec9e9885f40cf7044cb1ba9304f2a81277d89aa929f51/`.
Both are generated, ignored build outputs; run the firmware gate to recreate them.
The local ESP-IDF checkout's pre-existing submodule state required the supported
`IDF_SKIP_CHECK_SUBMODULES=1` setting and a generated validation launcher shim for Git
Bash's `MSYSTEM`; no product-source workaround was added. The pre-existing
[delivered firmware artifact](../../../firmware/FoloToy-AI-Passport-full.bin) (1,667,488
bytes, SHA-256 `fbdc9ed8eec02f75ad6e572712fcc30856dd44cbe0aa1b9f89652e99d18990c7`)
remains unchanged.

The final image from this rebrand and renderer repair passed the build, merge and image
checks but has not been flashed. On resuming, the host enumerated only Bluetooth virtual
ports COM3–COM10; the native USB port `COM11` was absent. The flash and boot observations
below therefore belong to an earlier authorized test and are not acceptance of this image.
The earlier, separately hash-checked image
`a9fa644a6acf39b9ad41c93d70226490f7806046cf99b8433f4d22906aab4348` was written by esptool
to `COM11`, which reported `Hash of data verified.` A bounded post-reset capture observed
that artifact booting and reporting its display, audio worker, LUT store, identity
restoration, HTTPS service and USB loopback ready. Credential-bearing lines were omitted
from the sanitized capture, and no serial monitor remains open. An earlier limited WSS
catalog smoke also applies to an older artifact, not to the current image.

Host evidence includes a real headless Chrome WebGL2 probe of the maintained page
with an ephemeral profile and no device connection. It reported no GL errors: a
landscape source rendered into the fixed 180×240 hardware output stayed upright and
proportionally contained, with margins at the top and bottom rather than a rotation
or a second crop. Portrait and square sources also stayed upright and contained.
The ordinary Web preview and export show the same upright composition. Earlier headless Chrome mock diagnostics exercised actual-source
responsive framing, the mobile preview with independently scrolling controls,
tokenless automatic connection, pause and audio behavior, and emission of six
14,424-byte band frames. Node probes exercise the codec and film framing. These
are host simulations, not physical acceptance. Actual phone camera
orientation/metadata and resize behavior, touch-scroll ergonomics, the current image's panel
appearance, physical buttons and
audible output, persistence across a real reboot, storage-quota failures and
long-run performance/energy use remain unverified on hardware.

- Concurrency and flash-failure limits: an open confirmation on the physical device is not
  a transaction reservation against the Web. Web uploads and Web rename/delete operations
  are serialized by the device loop, and Web rename/delete resets an active upload before
  touching stored records. A hardware rename/delete during an in-progress Web upload does
  not cancel that upload, however; a later chunk can still commit its name. A confirmation
  captured earlier can therefore refer to a name whose contents were replaced in the
  meantime. Likewise, power loss or an I/O error partway through deleting or replacing
  slots can leave a recovery record and an outdated in-RAM count. Recovery is self-healing
  rather than a transaction guarantee: reload or reboot the list before treating it as
  authoritative after a fault. These flash-fault and concurrent-modification paths are not
  physically exercised by the host contract suite.
- The Web library is local-first, not an exactly-once transport. IndexedDB persists the
  phone copy and queued upload/rename/delete intent before the first network frame, but a
  denied or failed storage write is reported and blocks that queue; clearing browser data
  loses it. A device rejection or timeout stops retries on that connection and leaves a
  valid intent for reconnect. Concurrent hardware edits or a power loss during the
  device's multi-step rename/delete can still leave an old or recovery record; the
  authoritative catalog refresh exposes it for separate deletion. Recovery is not a
  transaction guarantee.
- The page uses a device-generated self-signed certificate, so the phone shows a certificate
  warning on first visit. There is no CA chain or public DNS name; `lut.passport` only resolves
  on the device SoftAP. WSS still protects the AP link from passive sniffing, but it is not a
  substitute for a pairing ceremony.
- One session per device, no multi-client arbitration, and BLE is disabled at runtime to leave
  RAM for TLS. BLE never carries pixels.
- Only raw `fmt=1` bands are painted today; `fmt=2` (RLE565) is defined but undecoded.
- If HTTPS startup fails, the link falls back to plain HTTP on port 8080 at
  `http://lut.passport:8080/`. In that mode `getUserMedia` is blocked and the camera button uses
  the native capture picker; the device log and page URL show the fallback.
- Dynamic Chinese LUT names are printed on the device bar only when every glyph exists in the
  generated 16 px CJK font; otherwise the bar falls back to the fixed vocabulary ("Original",
  "Filter NN/NN"). The font was regenerated to cover the new built-in look and sound labels;
  an arbitrary custom name still takes that fallback rather than rendering empty boxes. The
  page always shows the full name, and hardware settings gives every row a non-CJK marker or
  index when glyphs are unavailable.
- Measured on the reference device over the phone SoftAP with the 6 × 40-row band layout: 4–5 fps
  and `drop=0` in 40–60 s live soaks of the 180 × 240 preview, with roughly 17 KB of free heap and
  a 5–7 KB largest block while streaming. That margin is the reason for the housekeeping above:
  the TLS receive record alone is 16 KB, a second concurrent TLS client cannot fit, and a single
  orphaned handshake is enough to starve the device. Battery drain under sustained load is still
  unmeasured.
- On Git Bash the `--firmware` gate needs `idf.py` on `PATH`; ESP-IDF's `idf.py` skips its main
  routine whenever `MSYSTEM` is set, so run the gate from an ESP-IDF PowerShell prompt or wrap
  `idf.py` in a shim that drops that variable.

## Where the code lives

| Path | Content |
| --- | --- |
| `components/link/` | Header codec and validation, session state machine, SoftAP with HTTPS/WSS (HTTP fallback), optional BLE control plane, USB loopback, embedded LUT app in `www/index.html`, `lut`/`capture` control forwarding |
| `components/qr/` | Vendored Nayuki QR encoder used to draw the Wi-Fi join code |
| `components/link/src/link_https.c` | Isolated `esp_https_server` wrapper and embedded certificate startup |
| `components/render/` | Band scratch buffer, direct panel writes, corner mask, backlight, generated CJK font |
| `components/power/` | CW2017 polling, fps cap and charge-hint policy |
| `main/app_backscreen.c` | Lifecycle, 1 Hz tick, session wiring, LUT state and button actions, battery guard, deep sleep |
| `main/app_shutter_sound.c`, `.h` | Worker-task shutter synthesis, enable preference and short-OK preview; no UI/audio work in the button callback |
| `main/app_screen.c` | Boot, waiting, information, error pages, status bar, filter bar |
| `protocol/` | `schema/wire.json`, fixtures, reference codec, generator, tests |
| `tests/backscreen/test_web_console.py`, `test_shutter_sound_contract.py`, `test_firmware_followup.py` | Web actual-source framing and preview/audio contracts, upright contained hardware output contracts, wire codec and tokenless single-session admission, preference transport and hardware sound contracts; Chrome checks remain host evidence |
| `tools/backscreen/` | Build and flash helpers, console codec probes, `probe.py` (headless Chrome smoke test with assertions), `panel_png.py` (host-rendered 240 × 320 layout snapshot from the real C drawing code, not a panel readback), `gen_cjk_font.py` (glyph generation) |
