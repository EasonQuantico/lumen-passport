<p align="right">
  <strong>English</strong> · <a href="README.zh_CN.md">简体中文</a>
</p>

# Firmware

- FoloToy-AI-Passport-full.bin: merged image, flash at 0x0
- FoloToy-AI-Passport.bin: application image, flash at 0x10000
- FoloToy-AI-Passport.elf / .map: debug symbols and map
- bootloader/ and partition_table/: split artifacts
- flash_args: esptool argument file for the split layout
- manifest.json: build metadata

The image identity and SHA-256 are also recorded in the repository README and
`SHA256SUMS`. Re-run `./tools/validate.sh --firmware` after any source change so
all files come from the same build.

Flash merged image:

```powershell
python -m esptool --chip esp32c3 -p COM11 -b 460800 --before default_reset --after hard_reset write_flash 0x0 FoloToy-AI-Passport-full.bin
```
