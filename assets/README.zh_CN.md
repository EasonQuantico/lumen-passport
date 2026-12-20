<p align="right">
  <strong>简体中文</strong> · <a href="README.md">English</a>
</p>

# 资源目录（Assets）

本目录集中存放可复用的资源（字库、图片、音乐、电池参数等），按资源类型分子目录管理。每个资源放在其类型对应的子目录，并记录放置路径、命名方式、集成方式与来源/许可。二进制资源（字体、图片、音频）不属于纯 markdown 文档，请勿与文档混放。涉及版权/授权的资源需注明来源与许可。

## 字库（fonts）

可复用的字库文件与生成的字库源码放在 `fonts/`。

- 命名要能反映字族、字重、字级与格式。
- 记录来源、许可、字符范围、转换命令与目标放置路径。
- 添加字库前评估 Flash 与内部 RAM 影响；ESP32-C3 无 PSRAM。
- 不提交许可不允许分发的字库。

## 图片（images）

可复用的源图与生成的显示资产放在 `images/`。

| 文件 | 尺寸与格式 | 用途与来源 |
| --- | --- | --- |
| [`images/home.jpg`](images/home.jpg) | 3840 × 2160，JPEG RGB | 原样保留的原厂产品实拍图，继续作为两份 README 的硬件主图。它展示上游 FoloToy AI Passport 硬件，并非 LUMEN PASSPORT 的屏幕界面。 |
| [`images/readme-hardware-specs.png`](images/readme-hardware-specs.png) | 2172 × 724，PNG RGBA | 保留为可选技术参考图，不再用于首页主视觉。于 2026-09-17 为上游仓库使用内置图像生成工具制作；已根据文档中的硬件能力契约核对图中的六项标签与参数。 |
| [`images/readme-web-studio.png`](images/readme-web-studio.png) | 1440 × 900，PNG RGB | LUMEN PASSPORT 内嵌 Web 工作台的真实浏览器截图，于 2026-12-20 用本机 Chrome 干净载入当前 HTML 后捕获。截图记录了选择内置暖砂（WARM）观感、显示示例山景的真实交互。捕获时设备 WebSocket 由仿真提供：这是真实 Web 界面，不是手机或硬件实拍，不是实体设备验收，也不是性能测量。 |
| [`images/readme-lut-extract.png`](images/readme-lut-extract.png) | 1600 × 900，PNG RGB | 两份 README 保留的 LUT 原理示意图，展示风格参考、色彩统计量与生成的 17³ 查找表。于 2026-12-19 以本地 HTML/CSS/SVG 绘制虚构风景并渲染为 PNG；它是原理示意，不是产品截图或测试结果。 |
| [`images/readme-device-screens.png`](images/readme-device-screens.png) | 1600 × 720，PNG RGB | 三幅未经修饰的 240 × 320 固件渲染帧拼图，在深色画布上以最近邻放大 2 倍。从左到右为硬件设置、构图辅助线和系统信息。于 2026-12-20 编译当前 `main/app_screen.c` 与渲染器，配合主机桩和合成状态夹具运行，解码 RGB565 小端输出后并排摆放，未在帧内另行绘制。它们是真实的渲染器输出，不是实体屏幕照片；状态数值来自夹具。 |
| [`images/logo-wordmark.png`](images/logo-wordmark.png) | 1648 × 336，PNG RGBA | 上游 FoloToy 字标，原样保留供署名。LUMEN PASSPORT README 不再展示它。 |
| [`images/logo-wordmark-dark.png`](images/logo-wordmark-dark.png) | 1648 × 336，PNG RGBA | 上游浅色字标的深色背景版本，原样保留；LUMEN PASSPORT README 不再展示它。 |

Web 截图取自内嵌页面，不是重新绘制的模拟图。其中的示例图片、所选观感和仿真传输不能作为相机质量、真实设备行为或帧率的证据。设备拼图由版本控制之外的一次性主机测试程序生成；合成数值仅作展示，并非实体设备的遥测数据。两张图片都不含真实 AP 密码或会话令牌。上游硬件照片、信息图和 FoloToy 标志不会被改标为 LUMEN PASSPORT 的原创素材。

- 使用描述性命名，并记录尺寸、像素格式、转换步骤与目标路径。
- 优先采用适合 240 × 320 RGB565 显示的格式，并纳入 Flash 与内部 RAM 考量。
- 许可允许时保留可编辑源文件，并记录来源与许可。
- 图片中不得包含设备二维码秘密、凭证或个人数据。

## 音乐与音效（music）

可复用的音乐与音效源码放在 `music/`。

- 记录来源、许可、采样率、位深、声道、转换命令与目标路径。
- 与当前 BSP 音频路径匹配时优先采用 16 kHz、16 位单声道 PCM。
- 嵌入音频前评估 Flash 与内部 RAM 成本；长录音应流式或分块。
- 无再分发许可不提交媒体文件。

## 电池参数（battery）

[`battery/wanli-500mah-profile2-xil40x-20261020.txt`](battery/wanli-500mah-profile2-xil40x-20261020.txt)
保存万锂新能源 500 mAh 电芯的 CW2017 参数（profile2、XIL40X、2026-10-20）。
该文件是项目提供的 `喜梨_智能工卡_万锂新能源500mAh_profile2_XIL40X_20261020.txt`
的原样副本，按维护者要求保留用于本次固件更新；原文件没有附带单独的许可说明。

格式为 80 行两位十六进制数字，每行一个字节，按寄存器顺序排列。
BSP 在 `components/bsp/src/bsp_battery.c` 中嵌入这 80 字节，主机检查会验证
源文件及数组内容完全一致。文本文件 SHA-256：
`7ea96eba4634f4495a37c25ffacd54c1deaa0693b162c892d671a2ba68460919`。
解码后 80 字节 SHA-256：
`fa7365671093ef449c5bdcfb4adb279e3d275f888109f50b6b2f21e9b96220d5`。
这是电量计参数，不是充电配置，也不能通用于所有 500 mAh 电芯；详见
[硬件指南](../docs/hardware-design/AI_HARDWARE_DEVELOPMENT_GUIDE.zh_CN.md#9-cw2017-电池计)。
