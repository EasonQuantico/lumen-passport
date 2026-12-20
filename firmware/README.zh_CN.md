<p align="right">
  <a href="README.md">English</a> · <strong>简体中文</strong>
</p>

# 固件

- `FoloToy-AI-Passport-full.bin`：合并镜像，从 `0x0` 写入
- `FoloToy-AI-Passport.bin`：应用镜像，从 `0x10000` 写入
- `FoloToy-AI-Passport.elf` / `.map`：调试符号与内存映射
- `bootloader/`、`partition_table/`：分段镜像
- `flash_args`：分段布局的 esptool 参数文件
- `manifest.json`：构建元数据

镜像身份与 SHA-256 同时记录在仓库 README 与 `SHA256SUMS`。源码改动后请重新运行
`./tools/validate.sh --firmware`，确保所有文件来自同一次构建。

写入合并镜像：

```powershell
python -m esptool --chip esp32c3 -p COM11 -b 460800 --before default_reset --after hard_reset write_flash 0x0 FoloToy-AI-Passport-full.bin
```
