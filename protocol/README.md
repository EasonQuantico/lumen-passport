<p align="right">
  <a href="README.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# Back-screen protocol (v1)

This directory is the **protocol work package** for the phone-as-back-screen feature on
AI Passport (ESP32-C3, 240×320 RGB565 panel). It is deliberately host-only: everything in
here runs on a laptop with Python 3.10+ and no toolchain, so the wire format can be
frozen and tested before a single line of firmware or Flutter code is written.

| Path | What it is |
| --- | --- |
| `schema/wire.json` | **Single source of truth**: header layout, enums, error codes, sequence window, heartbeat, backoff |
| `schema/frame.schema.json` | Logical (not JSON) view of the same frame, for readers of the spec |
| `schema/ctrl.schema.json` | JSON Schema (2020-12) for the control-plane messages |
| `tools/reference_codec.py` | Standard-library reference encoder/decoder, sequence window, guard helpers |
| `tools/cases.py` | The case table: every golden fixture is defined here, once |
| `tools/gen_fixtures.py` | Writes/refreshes `fixtures/`; `--check` fails on drift |
| `tools/gen_code.py` | Generates `generated/passport_protocol.{h,dart}`; `--check` fails when they go stale |
| `fixtures/` | Golden bytes and JSON used by the tests and by the C/Dart consumers |
| `generated/` | Committed C header + Dart class: M2's `components/link` includes one, M3's `app/lib/codec` imports the other |
| `tests/` | pytest suite (layout, codec, control schema, drift, generated-code parity, consumer parity, bilingual docs) |

Normative specification: [`docs/protocol-v1.md`](docs/protocol-v1.md) /
[`docs/protocol-v1.zh_CN.md`](docs/protocol-v1.zh_CN.md).

## Run the tests

```bash
python protocol/tools/gen_fixtures.py            # regenerate fixtures after editing cases.py
python protocol/tools/gen_fixtures.py --check    # fail if fixtures on disk drifted
python protocol/tools/gen_code.py                # regenerate the C header + Dart class
python protocol/tools/gen_code.py --check        # fail if the generated consumers went stale
python -m pytest protocol/tests -q               # 117 tests, no network, no toolchain
```

`protocol/pytest.ini` sets `testpaths = tests`, so `cd protocol && python -m pytest` works too.

## Design rules

1. **`wire.json` is the only place where a number may change.** The reference codec derives
   `HEADER_SIZE`, `MAGIC`, `MAX_PAYLOAD`, `PANEL_W/H`, `FIELDS`, `VALIDATION_ORDER`,
   `ERRORS`, `CODES`, `ENUMS`, `SEQ_WINDOW_SIZE`, `HEARTBEAT_*` and `RECONNECT_BACKOFF_MS`
   from it at import time. `tests/test_wire_layout.py` also cross-checks the two JSON Schemas
   against it, so a schema cannot advertise a limit the codec does not enforce.
2. **Fixtures are generated, never hand-edited.** `tests/test_fixtures_drift.py` compares the
   bytes on disk with what `cases.py` produces and fails on any difference or orphan file.
   `gen_fixtures.py --check` is the CI-friendly form of the same contract.
3. **Twelve error codes, one producer each.** Structural violations come out of
   `decode_frame` (magic, version, type, length, format, bounds, oversize); `SeqWindow`
   owns `ERR_SEQ`; `check_session`, `check_ready`, `check_rate` and `internal_error` own
   `ERR_NO_SESSION`, `ERR_BUSY`, `ERR_LOW_BATTERY`, `ERR_INTERNAL`.
   `test_all_twelve_error_codes_are_reachable` proves every non-OK code can actually occur.
4. **Payloads are opaque here.** The protocol layer never decompresses: RLE565 decoding
   belongs to the renderer, so the codec only checks lengths and format consistency.
5. **No secrets in fixtures.** The `token` in the golden `hello` is a dummy 32-character
   string; nothing in this directory is derived from a real device.

## Status

| Gate | Result |
| --- | --- |
| Host tests (`pytest`) | PASS — 115 passed, 2 skipped (consumer parity, no C/Dart code yet) |
| Fixture drift | PASS — 29 files, generator idempotent |
| Firmware build | NOT RUN — this package is host-only; ESP-IDF is not part of it |
| Device tests | NOT RUN — no hardware involved |
| Docs bilingual pairs | PASS — 4 docs, each with an English/Chinese counterpart |
| C / Dart consumer parity | NOT RUN — `components/link` and `app/lib/codec` land in M2 / M3 |

## Where this goes next

* M2 adds `components/link` (C decoder + session state machine) and
  `components/render` (RGB565 band → panel via `bsp_display_panel()`), consuming
  `fixtures/` through host tests before any device flashing.
* M3 adds the Flutter side in `app/lib/codec` (same table, same error codes).
* `tests/test_consumers.py` already asserts that both consumers keep the magic `FP`,
  the 24-byte header, the 16,384-byte payload cap and all twelve error names.
