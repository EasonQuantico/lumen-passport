<p align="right">
  <a href="README.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# Assets

This directory stores reusable fonts, images, music, sound effects, and battery profiles, organized by asset type.

Keep each asset in the matching subdirectory and document its destination, naming, integration method, and source/license. Do not mix binary assets with Markdown documentation.

## Fonts

Store reusable font files and generated font sources in `fonts/`.

- Use descriptive names that include the family, weight, size, and format when relevant.
- Document the source, license, character range, conversion command, and expected destination.
- Check Flash and internal-RAM impact before adding a font; the ESP32-C3 has no PSRAM.
- Do not commit fonts whose license does not permit redistribution.

## Images

Store reusable source images and generated display assets in `images/`.

| File | Dimensions and format | Use and source |
| --- | --- | --- |
| [`images/home.jpg`](images/home.jpg) | 3840 × 2160, JPEG RGB | Genuine supplied product photograph, retained unchanged as the hardware hero in both READMEs. It shows the upstream FoloToy AI Passport hardware, not the LUMEN PASSPORT screen interface. |
| [`images/readme-hardware-specs.png`](images/readme-hardware-specs.png) | 2172 × 724, PNG RGBA | Technical infographic retained as a reference asset; it is no longer used as the homepage hero. Generated for the upstream repository with the built-in image generation tool on 2026-09-17; the six labels and values were checked against the documented hardware contract. |
| [`images/readme-web-studio.png`](images/readme-web-studio.png) | 1440 × 900, PNG RGB | Actual browser screenshot of the embedded LUMEN PASSPORT Web studio, captured on 2026-12-20 with installed Chrome and a clean load of the current HTML. The screenshot shows a real interaction selecting the built-in WARM look with a sample mountain photo. The device WebSocket was emulated for the capture: this is real Web UI, not a phone or hardware photograph, a physical-device acceptance test, or a performance measurement. |
| [`images/readme-lut-extract.png`](images/readme-lut-extract.png) | 1600 × 900, PNG RGB | Retained LUT-principle diagram for both READMEs, illustrating a style reference, its color statistics, and the generated 17³ lookup table. Created on 2026-12-19 as local HTML/CSS/SVG artwork with a fictional landscape and rendered to PNG; it is a principle illustration, not a product screenshot or a test result. |
| [`images/readme-device-screens.png`](images/readme-device-screens.png) | 1600 × 720, PNG RGB | Contact sheet of three unedited 240 × 320 firmware-renderer frames, enlarged 2× with nearest-neighbor sampling on a dark canvas. From left to right: Hardware Settings, Composition Guides, and System Information. Generated on 2026-12-20 by compiling the current `main/app_screen.c` and renderer with host stubs and a synthetic state fixture, decoding RGB565 little-endian output, and placing the frames side by side without drawing inside them. These are genuine renderer outputs, not physical-display photographs; status values come from the fixture. |
| [`images/logo-wordmark.png`](images/logo-wordmark.png) | 1648 × 336, PNG RGBA | Upstream FoloToy wordmark retained unchanged for attribution. The LUMEN PASSPORT READMEs no longer display it. |
| [`images/logo-wordmark-dark.png`](images/logo-wordmark-dark.png) | 1648 × 336, PNG RGBA | Upstream light-on-dark version retained unchanged; no longer displayed by the LUMEN PASSPORT READMEs. |

The Web screenshot was taken from the embedded page, not from a redrawn mockup. Its sample image, selected look, and emulated transport must not be cited as evidence of camera quality, live-device behavior, or frame rate. The device contact sheet was produced in a disposable host harness outside version control; its synthetic data is illustrative and is not telemetry from a physical device. Neither image contains a real AP password or session token. The upstream hardware photograph, infographic, and FoloToy marks are not rebranded as LUMEN PASSPORT artwork.

- Use descriptive names and document dimensions, pixel format, conversion steps, and destination.
- Prefer formats suitable for the 240 × 320 RGB565 display and account for Flash and internal RAM.
- Preserve editable sources where licensing permits, and record the source and license.
- Never commit device QR secrets, credentials, or personal data in images.

## Music and sound effects

Store reusable music and sound-effect sources in `music/`.

- Document the source, license, sample rate, bit depth, channels, conversion command, and destination.
- Prefer 16 kHz, 16-bit mono PCM when it matches the current BSP audio path.
- Check Flash and internal-RAM cost before embedding audio; stream or chunk long recordings.
- Do not commit media without redistribution permission.

## Battery profiles

[`battery/wanli-500mah-profile2-xil40x-20261020.txt`](battery/wanli-500mah-profile2-xil40x-20261020.txt)
contains the supplied CW2017 profile for the Wanli New Energy 500 mAh cell
(profile2, XIL40X, 2026-10-20). It is an unchanged copy of the project-supplied
file, retained at the maintainer's request for this firmware update. Its
original filename is recorded in the paired Chinese document. No separate
license was included in the supplied file.

The format is 80 lines of two hexadecimal digits, one byte per line in register
order. The BSP embeds those bytes in `components/bsp/src/bsp_battery.c`; the
host gate checks the source file and initializer for an exact match. Text-file
SHA-256: `7ea96eba4634f4495a37c25ffacd54c1deaa0693b162c892d671a2ba68460919`.
Decoded 80-byte SHA-256:
`fa7365671093ef449c5bdcfb4adb279e3d275f888109f50b6b2f21e9b96220d5`.
This is a fuel-gauge profile, not a charging configuration or a generic profile
for every 500 mAh cell; see the [hardware guide](../docs/hardware-design/AI_HARDWARE_DEVELOPMENT_GUIDE.md#9-cw2017-fuel-gauge).
