<p align="right">
  <strong>English</strong> · <a href="README.zh_CN.md">简体中文</a>
</p>

# LUMEN PASSPORT

**An independent offline LUT viewfinder and filter studio for the [FoloToy AI Passport](https://github.com/folotoy/ai-passport) hardware.**

LUMEN PASSPORT turns the open wearable into a pocket color-grading camera. Use the camera or a photo on your phone, apply and tune looks, compose on the device screen, and export a finished still. The firmware and Web studio live entirely on the device's own Wi-Fi network — no account, cloud service, or companion app is required.

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue" alt="MIT License"></a>
  <img src="https://img.shields.io/badge/target-ESP32--C3-E7352C" alt="Target: ESP32-C3">
  <img src="https://img.shields.io/badge/ESP--IDF-5.5.3-14b8a6" alt="ESP-IDF 5.5.3">
  <img src="https://img.shields.io/badge/interface-local%20Web%20studio-2563eb" alt="Local Web studio">
</p>

<p align="center">
  <img src="assets/images/home.jpg" alt="FoloToy AI Passport hardware in front, side and back views." width="100%">
  <br>
  <sub>Hardware target: FoloToy AI Passport. LUMEN PASSPORT is an independent application built for it, not an official FoloToy product.</sub>
</p>

## What it does

- **Look development on your phone.** Open a local Web studio, use the phone camera or load a still, import `.cube` LUTs or extract looks, compare them, adjust strength, and export the processed image. The phone library is stored in IndexedDB and keeps its own copy of each look.
- **A viewfinder that also knows when to pause.** The device displays the live composition on its 240×320 screen; its buttons change the look, trigger the physical shutter, and confirm save or delete. Entering Hardware Settings pauses Web rendering and transfer while keeping the connection open, then leaving resumes the viewfinder.
- **Composition that adapts to the shot.** The Web preview and exports stay upright and follow the browser viewport or an explicit portrait 3:4 / landscape 4:3 layout. The device stream remains a fixed 180×240 RGB565 image: the composed frame is fitted into it without being cropped again, so wide compositions have margins. Guides are for on-screen composition and are never exported.
- **Optional framing guides.** Rule-of-thirds, a centered middle frame, and Mi diagonals can be toggled independently. Both sides persist them, and neither burns them into captured or exported images.
- **Sound and tactile feedback.** The device synthesizes a shutter click for an actual capture, with a persistent on/off setting on the board. The Web studio has its own switch and volume control for synthesized capture audio.
- **Local filter management.** Extracted filters use a 17³ grid and stream into the device's `lutfs` partition. The Web studio lists every stored filter and can rename or delete device-backed entries. On the device, long-press `OK` opens Hardware Settings, which includes the complete stored-filter catalog with a scrolling name ticker and confirmed deletion. Built-in looks stay read-only.

## Inside the Web studio

<p align="center">
  <img src="assets/images/readme-web-studio.png" alt="Actual LUMEN PASSPORT Web studio screenshot: a warm-graded mountain landscape in the left preview, five built-in look cards underneath, and framing, strength, and export controls on the right." width="100%">
  <br>
  <sub><strong>Actual Web studio screenshot</strong> of the embedded interface at 1440 × 900, showing a sample landscape with the built-in <em>WARM</em> look selected. The device connection was emulated in the browser for this capture: this is not a photograph of a phone connected to hardware, and its counters are not performance measurements. The interface follows the Web implementation and your browser.</sub>
</p>

## Try it on the device

These steps assume compatible firmware is already installed. For a fresh checkout, build and flash it first.

1. Power on the Passport and scan the Wi-Fi QR code on its screen with your phone. Join the displayed `Passport-XXXX` network.
2. Open **`https://lut.passport/`** and accept the device's self-signed certificate once. The browser connects automatically; no token entry is needed. Only one control session is active at a time.
3. Start the camera or open a photo, choose or import a look, and tune its strength. Use the layout controls to switch between automatic, 3:4, and 4:3 framing, and turn guides on or off as needed.
4. Export from the Web studio, or press the device's `OK` button while the composition is live and confirm saving it.

If the login page does not open automatically, browse to `https://192.168.4.1/`. The certificate covers that address too.

### Device controls

| Control | While shooting | In Hardware Settings |
| --- | --- | --- |
| `UP` / `DOWN` | Previous / next look | Move the selection or scroll the stored-filter catalog |
| `OK`, short press | Take a still; then open Save / Delete and confirm the choice | Enter a menu, return, or toggle a setting |
| `OK`, double press | — | On a stored filter row: ask to delete it, with **Cancel** selected by default |
| `OK`, long press | Open Hardware Settings | Put the device to sleep |

Built-in looks — Original, Smoke Ember, Warm Sand, Cyan Mist, and Silver Salt — are always available for preview. They are not copied to the phone or deletable from the catalog.

### The device screen, up close

<p align="center">
  <img src="assets/images/readme-device-screens.png" alt="Three native 240 by 320 firmware frames: the Hardware Settings menu with filter catalog selected, the composition-guides page with center frame highlighted, and the read-only System Information page." width="100%">
  <br>
  <sub><strong>Unedited 240 × 320 frames from the firmware renderer</strong>, enlarged 2× without interpolation. From left to right: Hardware Settings, the composition-guide switches, and the read-only System Information page. They were generated by compiling the current application screen and renderer with host stubs and a synthetic state fixture — not photographed from a physical display; the small status details are fixture values. See the <a href="assets/README.md">asset provenance</a> for the capture method.</sub>
</p>

The device remains a viewfinder and control surface while you use the studio. Its buttons switch or confirm a look, initiate a physical-shutter capture, confirm save or delete, and reach settings without closing the live session. Guides are display and preview overlays only: they are not part of a captured or exported file.

## How a look becomes a 17³ LUT

<p align="center">
  <img src="assets/images/readme-lut-extract.png" alt="LUT-principle diagram: a sunset style reference on the left, its tonal and saturation traits summarized in the middle, and a browser-side 17 by 17 by 17 color lookup table on the right." width="100%">
  <br>
  <sub><strong>Principle diagram, not a product screenshot.</strong> A style reference supplies a small set of color statistics; the studio bakes them into a reusable three-dimensional lookup table. This is a heuristic color transfer, not a recovered editing recipe or a learned model.</sub>
</p>

There are two related problems here: turning a reference picture into a filter, and using that filter to change every pixel of another picture. The Web studio solves both locally in the browser. The steps below describe the implementation, including its limits.

### 1. Read the reference's overall color character

The selected style image is drawn into a small 48 × 48 scratch canvas. For each pixel, normalized channel values `R`, `G`, and `B` are summarized with Rec.709 luma, `Y = 0.2126R + 0.7152G + 0.0722B`, and with saturation measured as `max(R, G, B) − min(R, G, B)`. The extractor also records the image's darkest and brightest luma values.

Pixels are then grouped into eight luma bands from shadow to highlight. In every band with at least 12 samples, the studio averages the RGB values and compares them with neutral gray at the same average brightness. With `m = max(0.05, Y(average RGB))`, each channel gets a tint ratio `clamp(average_channel / m, 0.55, 1.9)`. Ratios above one mean that channel is relatively strong at that brightness; ratios below one mean it is weak. A sparse band repeats the previous band's ratio — leading sparse bands start from neutral — rather than inventing a tint from a few pixels. Separately, the mean saturation of the reference sets a global saturation gain.

So the profile is deliberately compact: a dark-to-bright sequence of RGB balance plus a brightness range and one saturation estimate. It does not retain objects, edges, lighting geometry, or a recipe of adjustment sliders.

### 2. Bake those statistics into a 17 × 17 × 17 lattice

The studio allocates a regular 3D grid spanning all combinations of normalized input `(R, G, B)` from 0 to 1. A 17-point axis gives `17³ = 4,913` color positions. For each lattice point, it performs the same calculation:

1. Measure luma `Y`. Remap it to a style brightness `t` with `clamp((Y − lo) / max(0.3, hi − lo), 0, 1)`, where `lo` and `hi` are the reference's luma range, clamped to `[0, 0.35]` and `[0.65, 1]` respectively. This gently reshapes the neutral brightness progression using the reference's dark and bright ends.
2. Interpolate the reference's channel ratios linearly between the neighboring luma bands at `t`. Write those ratios as `q_R(t)`, `q_G(t)`, and `q_B(t)`.
3. Apply the reference tint to neutral gray `t`: `tinted_c = t + 0.9 × (t × q_c(t) − t)`. The 0.9 weight leaves some of the original color in the result instead of making the tint absolute.
4. Recompute the tinted color's luma `Y′` and scale its distance from gray by `g = clamp(1.15 − max(0, averageReferenceSaturation − 0.18), 0.75, 1.25)`. The final channel is `Y′ + g × (tinted_c − Y′)`.

The resulting RGB value is quantized to eight bits and stored at that grid position. All 4,913 RGB triples take 14,739 bytes, about 14.4 KiB, before storage or transport overhead. The extracted look is therefore always a 17³ table, regardless of the reference photo's resolution.

### 3. Apply the table to every input color

The Web studio renders images with WebGL2. Its LUT is uploaded as a 3D texture and sampled with linear filtering. For a normalized input color `c`, the coordinate points directly at the right location between lattice nodes; if an imported `.cube` supplies a custom domain, the input is first rescaled from that domain to `[0, 1]` and clamped. A 3D texture coordinate is mapped to texel centers so the GPU can blend the eight surrounding table entries along red, green, and blue simultaneously. That is trilinear interpolation: the 17³ table supplies anchor colors, and the shader produces smooth intermediate colors instead of visible steps between lattice points.

That sampled color is the graded result. At strength `s` from 0 to 1, the shader blends `output = mix(original, graded, s)`. At 0% the image is untouched; at 100% it takes the full lookup result; values between show a direct linear blend. Turning on **Compare with original** bypasses the graded path. Optional grain and ordered dithering are applied after the lookup as separate display effects, not baked back into the table. Composition guides are drawn over the view without entering the processed pixels.

Extracted looks and imported 3D `.cube` files travel through this same lookup. The browser can keep an imported table at its original resolution up to the supported limit (128³), while the copy prepared for the device is resampled to at most 17 points per axis. Built-in looks are generated in the Web application; device-recorded looks are managed and stored in the device's `lutfs` partition. The Web studio runs the pixel grading for its preview, exports, and frames sent to the device; the board handles the catalog, storage, remote-screen presentation, and physical controls.

### What this approach can and cannot do

- It transfers broad color character: warmer highlights, cooler shadows, a particular balance between brightness and tint, and a general saturation tendency. Lookup is deterministic and cheap enough to run per frame.
- It cannot reproduce a reference photographer's local edits, relight a portrait, move color between unrelated objects, add texture, or recover the original camera response. Two very different pictures can share these statistics yet look nothing alike.
- A single reference works best as a deliberately chosen style target. Mixed lighting, extreme clipping, or many competing subjects can average into a muted compromise. The result is an artistic approximation to inspect and tune, not an objective film-stock simulation or a guarantee of matching the example.
- Because grading is a global color-to-color mapping, it preserves spatial detail while shifting color. Changing strength cannot add missing detail or recover clipped highlights; lower strength can only soften the color shift.

## Build from source

**Requirements:** ESP-IDF **5.5.3**, an ESP32-C3 FoloToy AI Passport with 8 MB flash and no PSRAM, Python with `pytest` available to the validation scripts, and a data-capable USB connection for flashing. See [environment setup](docs/development/engineering/environment-setup.md) for toolchain details.

From the repository root in an activated ESP-IDF environment:

```bash
# Repository checks, protocol tests, and host/unit tests
./tools/validate.sh --static

# ESP-IDF build plus merged-image and partition-layout verification
./tools/validate.sh --firmware
```

The firmware gate produces `build/FoloToy-AI-Passport-full.bin`. The build also runs `tools/backscreen/gen_https_cert.py` on first setup to create a device-local self-signed certificate; this is why the certificate and private key are not shipped. The component manager restores dependencies declared by the project, and the Web studio is embedded into the firmware from `components/link/www/index.html`.

On Windows, run the shell helpers from Git Bash; see the build documentation for environment-specific notes. These commands validate source on the host — a successful build is not a substitute for checks on your own Passport and phone.

### Flashing and your data

Flash only firmware you built or received from a source you trust. The merged image is written from offset `0x0`; it includes the bootloader, partition table, and application but not the separate `identity` partition. A normal update can still reset NVS or RF calibration data, so back up anything you need first. Do not perform a full-chip erase unless you explicitly intend to erase all stored data. Read the [firmware layout and data policy](docs/development/engineering/firmware-layout.md) before updating an existing unit.

## Project layout

```text
.
├── components/        Device components: BSP, link/WebSocket, render, power, QR
├── main/              Application, screen state machines, LUT storage, shutter audio
├── protocol/          Versioned wire/control protocol, schemas, fixtures, reference codec
├── tests/             C and Python host regression tests
├── tools/             Validation, packaging, firmware archive helpers, generators
├── docs/              Hardware, development, engineering, and community documentation
├── skills/            AI-assisted development and device-test workflows used by this repo
├── assets/            Product imagery and the battery-characterization profile
├── firmware/          Original prebuilt baseline package retained as delivered
├── partitions.csv     Partition layout (factory app, LUT store, identity)
├── sdkconfig.defaults Default ESP-IDF configuration; local sdkconfig is generated
└── README.md          This page (also available in Simplified Chinese)
```

Build directories, downloaded managed components, local `sdkconfig`, generated certificates, browser profiles, and test output are recreated locally and are not source files.

> The `firmware/` directory preserves the original prebuilt package supplied with this project. It is not the output of the current source tree. Build from source for the features described above and treat locally generated build artifacts as local files, not as source files to commit.

## Validation and current limits

The project has been built with ESP-IDF 5.5.3, checked with the automated repository/protocol/host-test gates, and flashed on an ESP32-C3 Passport for a bounded boot smoke test. The merged image passed layout and hash verification. Physical display appearance, touch/button feel, camera and browser compatibility, audible output, long-run performance, and power behavior still deserve testing on your own hardware before a release; see the [phone back-screen application notes](docs/development/engineering/phone-backscreen.md) for the acceptance checklist and test evidence.

Known limitations:

- The device uses a self-signed HTTPS certificate. You must trust it once, and some browsers or devices apply extra restrictions to WebSockets, camera access, or private networks over HTTPS.
- Joining Wi-Fi and opening the page are separate steps on systems without captive-portal support. Private DoH/DoT settings can also bypass device DNS; open `https://192.168.4.1/` manually if needed.
- The device bitmap font covers the built-in UI and common filter names. Unsupported characters in a custom name fall back to `LUT` plus an index on the device; the phone retains the full name.
- Legacy 10³ LUT records remain readable but are not migrated or deleted. They may occupy the contiguous space needed by a new 17³ filter.
- Sync is at-least-once with authoritative catalog reconciliation, not a cross-device transaction. Clearing browser storage removes the phone library and any pending work.
- OTA updates are not implemented; update over USB.

## Documentation

- [Phone back-screen application: behavior, controls, and acceptance](docs/development/engineering/phone-backscreen.md)
- [Build and test](docs/development/engineering/build-and-test.md)
- [Firmware layout and flashing data policy](docs/development/engineering/firmware-layout.md)
- [Backscreen protocol specification](protocol/docs/protocol-v1.md)
- [Hardware development guide](docs/hardware-design/AI_HARDWARE_DEVELOPMENT_GUIDE.md)
- [All project documentation](docs/README.md)

## Contributing and license

Contributions that improve the application, documentation, tests, or hardware compatibility are welcome. Read [CONTRIBUTING](.github/CONTRIBUTING.md) and [SECURITY](.github/SECURITY.md) first. Never commit device credentials, generated private keys, personal images, or unsanitized logs.

This project is released under the [MIT License](LICENSE). FoloToy and AI Passport names and supplied hardware imagery belong to their respective owners; see [asset notes](assets/README.md) for provenance. LUMEN PASSPORT is an independent project and is not endorsed by or affiliated with FoloToy.
