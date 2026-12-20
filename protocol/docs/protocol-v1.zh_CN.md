<p align="right">
  <strong>简体中文</strong> · <a href="protocol-v1.md">English</a>
</p>

# 背屏线协议 v1

本文件是「手机把 240×320 RGB565 画面推给 AI Passport」的规范文本：数据面走 Wi-Fi，
控制面复用同一条 WebSocket。**机器可读的唯一事实来源是 `protocol/schema/wire.json`**，
若本文件与它冲突，以它为准，本文件即为缺陷。

## 1. 范围

* **数据面**：承载 RGB565 像素水平条带（band）的二进制帧。
* **控制面**：JSON 文本帧（`hello`、`state`、`ack`、`bye`）。
* **v1 不做**：视频编码（`h264` 已删除——C3 解码 720p30 的像素吞吐差约 36 倍，
  见 `docs/m0-clarifications.md` §1）、逐帧确认、多客户端、音频，以及设备自行渲染的任何内容。

设备是**接收端**：它从不产生像素。画面是什么、哪些条带脏了，由手机决定；设备只做校验、拷贝、刷屏。

## 2. 传输层

| 档位 | 传输 | 状态 |
| --- | --- | --- |
| 主通路 | Wi-Fi WebSocket（RFC 6455）走 TLS：`wss://<device-ip>:443/ws` | v1 |
| 辅通路 | BLE（只走控制面；20–60 KB/s 远不够传像素） | v2 |
| 点亮阶段 | USB Serial/JTAG 回环，用样例回放在开发板上验证 | M2 |

SoftAP 在 `https://<device-ip>/` 提供单页应用（强制门户，也可经 AP 的 DNS 用 `https://lut.passport/` 访问），
它和 WebSocket 共用同一个 TLS 服务器，浏览器只需要一个源。证书由设备自己生成，是自签名的；页面因此
靠扫 AP 二维码进入，浏览器会弹一次证书告警，由用户确认接受。真正保护控制面的不是 TLS，而是 token——
这也是这条链路上仍然必须带 token 的原因。

在 C3 上跑 TLS 有两个会直接影响到协议的代价，写在这里：

* **一条 TLS 记录是 16 KB。** `CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN` 必须不小于 16384，否则浏览器
  跨记录的一次写入会让 WebSocket 分帧错位。
* **一个 TLS 会话约占 20 KB 堆。** 流式期间客户端不能再占额外的 TLS 连接：页面响应因此带
  `Connection: close`，`hello` 也是同一时刻只接受一个会话。

每台设备同时只接受一个会话：第一个带正确 token 的 `hello` 建会话，其余回 `ERR_BUSY`。

## 3. 帧布局

小端，24 字节头，载荷紧随其后。`magic` = ASCII `FP`。

| 偏移 | 长度 | 字段 | 类型 | 规则 |
| --- | --- | --- | --- | --- |
| 0 | 2 | `magic` | bytes | `0x46 0x50`（`"FP"`） |
| 2 | 1 | `ver` | u8 | 必须为 `1` |
| 3 | 1 | `type` | u8 | `1`=frame，`2`=ctrl，`3`=ack，`4`=hello |
| 4 | 1 | `flags` | u8 | bit0=1 表示载荷为 RLE565；`fmt`=1 时必须为 0（以 `fmt` 为准） |
| 5 | 1 | `fmt` | u8 | `1`=RGB565LE 原始，`2`=RLE565 |
| 6 | 2 | `w` | u16 | 1…240 |
| 8 | 2 | `h` | u16 | 1…320（面板高度，通常 320） |
| 10 | 2 | `y0` | u16 | 0…319，本条带首行 |
| 12 | 2 | `rows` | u16 | 1…320，条带行数 |
| 14 | 2 | `payload_len` | u16 | 0…16384，且必须等于头后真实字节数 |
| 16 | 4 | `seq` | u32 | 会话内单调，容忍跳号 |
| 20 | 4 | `ts_ms` | u32 | 发送端单调毫秒（49.7 天回绕） |

### 3.1 条带几何

* 面板 240 × 320，RGB565 小端，每像素 2 字节。
* 默认条带 20 行 → 原始载荷 9,600 字节，整屏 16 条带。
* 载荷硬上限 16,384 字节 → 原始 RGB565 单条带**最多 34 行**（34 × 240 × 2 = 16,320 B）。
  「越大越好」在这里不成立：超了上限就要么被拒，要么溢出接收缓冲。
* 恒有 `y0 + rows <= h`；条带可以重叠、可以在序号窗口内乱序，渲染器收到哪条就刷哪条。

## 4. 校验顺序

设备严格按下面的顺序校验并只报第一个错误。顺序本身是契约的一部分，因为它决定了畸形帧
究竟拿到哪个错误码。

| # | 检查 | 失败码 |
| --- | --- | --- |
| 1 | `magic` 等于 `FP` | `ERR_MAGIC` |
| 2 | `ver == 1` | `ERR_VER` |
| 3 | `type` 是已知值 | `ERR_TYPE` |
| 4 | 头完整、`payload_len <= 16384`、声明长度等于实际长度 | `ERR_LEN` |
| 5 | `fmt` 是已知值 | `ERR_FMT` |
| 6 | `1 <= w <= 240`、`1 <= h <= 320`、`1 <= rows <= 320`、`0 <= y0 <= 319`、`y0 + rows <= h` | `ERR_BOUNDS` |
| 7 | `fmt=1` 时 `payload_len == w * rows * 2` 且 `flags` bit0 为 0 | `ERR_OVERSIZE` |
| 8 | `seq` 不重复、且不早于 `highest - 31` | `ERR_SEQ` |

载荷拷贝之前还要检查运行时条件：

| 条件 | 错误 |
| --- | --- |
| 尚未收到 `hello` | `ERR_NO_SESSION` |
| 上一条带仍在刷屏 | `ERR_BUSY` |
| 请求速率超过上限（电量低于 20% 时 5 fps，否则 `caps.fps_max`） | `ERR_LOW_BATTERY` |
| 无法归类的失败 | `ERR_INTERNAL` |

## 5. 错误码

| 码 | 名称 | 含义 |
| --- | --- | --- |
| 0 | `OK` | 接受 |
| 1 | `ERR_MAGIC` | magic 错误 |
| 2 | `ERR_VER` | 版本不支持 |
| 3 | `ERR_TYPE` | 未知帧类型 |
| 4 | `ERR_FMT` | 未知像素格式 |
| 5 | `ERR_LEN` | 头不完整、超上限，或声明长度与实际不符 |
| 6 | `ERR_BOUNDS` | 几何越界或条带超出面板 |
| 7 | `ERR_SEQ` | 序号重复或过旧 |
| 8 | `ERR_BUSY` | 上一条带仍在传输 |
| 9 | `ERR_NO_SESSION` | `hello` 之前发帧 |
| 10 | `ERR_LOW_BATTERY` | 低电时超出速率上限 |
| 11 | `ERR_OVERSIZE` | 原始 RGB565 条带尺寸不符 |
| 12 | `ERR_INTERNAL` | 无法归类的内部错误 |

错误码永久稳定：新码只能追加，旧码不复用于别的含义，`ERR_*` 名字不改名（C、Dart、Python 三端
都靠名字对齐）。

## 6. 序号窗口与丢帧统计

`seq` 可从任意值起，单调递增；接收端维护 32 位滑窗位图：

* `seq > highest`：接受，按跳跃量左移位图并更新 `highest`。
* `highest - 31 <= seq <= highest` 且未见过：接受（在途乱序是正常现象）。
* 其余（重复，或 `highest - seq >= 32`）：丢弃并回 `ERR_SEQ`，`dropped` 加一。

**不做逐帧确认。** `seq` 加丢帧计数就是丢包信号，通过 `state` 回传。

## 7. 会话生命周期

```
手机                                 设备
  │ ── hello（文本，带 token）───────► │  校验 token 与 caps，会话建立
  │ ◄─ state（每个条带之后 + 空闲 1 Hz）─┤
  │ ── 二进制帧 ─────────────────────► │  校验 → 拷贝 → 刷条带
  │ ◄─ ack（可选，仅出错时）─────────  │  仅在拒帧时发送
  │ ◄─ bye（原因）───────────────────  │  shutdown / reboot / fatal / user
```

* `hello` 必须是第一个文本帧，否则回 `ERR_NO_SESSION`。
* `state` 在有条带被接受后立即推一条，会话开着但没有数据时每秒推一条。按条带推送是为了让手机在
  一幅画面传完之前就能看到 `fps`、`dropped`、`seq_last` 在动；每秒一条的下限则是"沉默等于断线"
  的判断依据。连续 3 s 收不到任何 `state`（也没有数据）即判流已死：手机断开重连，设备回到待机画面。
* `ack` **不是**逐帧发送，只在拒帧时携带 `{t, seq, code}`，让手机重同步而不至于刷爆链路。
* `bye.reason` 是固定枚举（`shutdown`、`reboot`、`fatal`、`user`），禁止自由文本，避免设备
  把堆栈细节泄出去。

### 7.1 码率与带宽预算

设备**不会**把帧率限制成"每秒 `fps_max` 个条带"——早期版本这么写过，实测会把真实画面压成
每秒一条条带。实际执行的是逐帧预算：合法帧最大 `240 × rows × 2` 字节（`rows` ≤ 320 由条带
几何约束，16384 以上按超长拒收），`fps_max` 是**画面刷新率**上限，按 `burst + sustained`
令牌发放，`burst` 够放下一整幅。

参考板实测（C3 上跑 TLS、默认 240×320 桌面）：**持续 480–575 KB/s，即每秒 3–4 幅画面。**
一幅是 14 条 20 行的条带（约 134 KB），单条上线约 17 ms，整幅约 0.25–0.3 s。设计时就该按这个
数字来：发送端要能**丢**画面（看 `state.fps` 和本地 `bufferedAmount`），而不是排队——排队会让
延迟无限增长，而 `dropped` 仍然是 0。

### 7.2 重连退避

`250, 500, 1000, 2000, 4000, 5000` ms，封顶 5,000 ms。会话连续存活 10 s 后手机清零计数。
设备侧只需在空闲态继续接受 `hello`。

## 8. 控制面消息

完整 JSON Schema 见 `protocol/schema/ctrl.schema.json`。未知字段被容忍（向前兼容），
未知 `t` 与未知枚举成员被拒。

* `hello`（手机 → 设备）：`t`、`v`=1、`proto`="passport-backscreen/1"、`device_id`、
  `fw_ver`、`token`（16–128 个 `[A-Za-z0-9._~-]` 字符）、`caps`=`{w:240, h:320,
  formats:[rgb565|rle565], max_payload:16384, fps_max:1…60}`。
* `state`（设备 → 手机，每个条带之后 + 空闲 1 Hz）：`t`、`id`、`n`（单调递增的状态计数器，
  u32，供手机丢弃乱序或重复的快照）、`fw_ver`、`online`、`battery_pct`(0…100)、`fps`、
  `dropped`、`seq_last`、`uptime_ms`、`rssi_dbm`(−127…0)，可选 `last_error`。
* `ack`（设备 → 手机）：`t`、`seq`、`code`。
* `bye`（双向）：`t`、`code`、`reason` ∈ {shutdown, reboot, fatal, user}。

## 9. 安全姿态

* 全链路 TLS：单页应用和 WebSocket 共用一个 443 端口的 `wss://` 服务器，80 端口只做强制门户
  跳转。证书是设备自签名生成的，因此它能挡住旁路嗅探和链路外注入，但**不能**向没见过的浏览器
  证明设备身份——那要靠 AP 二维码和一次性证书例外。
* 控制面的授权是 token，而不是证书：能连上 AP 又知道 token 的人就能驱动屏幕。AP 密码加 128 位
  token 才是访问边界；设备只渲染收到的东西，影响范围就是屏幕本身。
* Bearer token：16–128 字符，随设备一同下发（二维码/配网流程），只在 `hello` 校验一次。
  token 错误回 `bye{code:9,reason:user}`，会话不建立。
* 仓库里不提交任何密钥、token 或设备标识；样例统一用假 token。
* 第二个 TLS 会话不是被协议拒绝，而是被堆拒绝：页面响应带 `Connection: close`，设备同一时刻只
  保留一个会话。流式期间客户端不要再开第二条 TLS 连接（例如页面里额外的 fetch）。

## 10. 兼容规则

* 改头部布局或改既有字段含义 → 必须提升 `ver`。
* 新增控制消息或可选字段 → **不**提升版本。
* 新错误码追加到表尾；既有编号永不改变。
* 未知字段忽略、未知枚举值拒绝——这个不对称是有意设计的。

## 11. 样例与一致性

`protocol/fixtures/` 是黄金样例集，由 `protocol/tools/cases.py` 生成，
`protocol/tools/gen_fixtures.py --check` 保证磁盘与用例表一致。一个合规实现必须：

1. 接受所有 `expect` 为 `OK` 的样例；
2. 对每个 `expect` 为某错误码的样例，报出**恰好**那个码；
3. 复现 `err_seq` 场景：`seq_first` OK、`seq_replay` `ERR_SEQ`、`seq_too_old` `ERR_SEQ`；
4. 对控制面样例给出与 `ctrl.schema.json` 完全一致的判定。

Python 侧：`python -m pytest protocol/tests -q`（117 项）。C 与 Dart 消费者一旦落地，
即由 `tests/test_consumers.py` 接管一致性断言。
