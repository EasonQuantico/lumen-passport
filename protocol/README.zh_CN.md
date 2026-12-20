<p align="right">
  <strong>简体中文</strong> · <a href="README.md">English</a>
</p>

# 背屏协议（v1）

本目录是「手机作为背屏」这一特性的**协议工作包**。它刻意只跑在主机上：只要有 Python 3.10+，
不需要任何工具链，就能先冻结线格式并把它测通，然后再动一行固件或 Flutter 代码。

| 路径 | 说明 |
| --- | --- |
| `schema/wire.json` | **唯一事实来源**：头部布局、枚举、错误码、序号窗口、心跳、重连退避 |
| `schema/frame.schema.json` | 同一帧的「逻辑视图」（非 JSON 线格式），供读规范的人使用 |
| `schema/ctrl.schema.json` | 控制面消息的 JSON Schema（2020-12） |
| `tools/reference_codec.py` | 仅用标准库的参考编解码器、序号窗口、运行时守卫函数 |
| `tools/cases.py` | 用例表：每个黄金样例在这里定义，且只定义一次 |
| `tools/gen_fixtures.py` | 生成/刷新 `fixtures/`；`--check` 在漂移时报错 |
| `tools/gen_code.py` | 生成 `generated/passport_protocol.{h,dart}`；`--check` 防止消费者常量过期 |
| `fixtures/` | 黄金字节与 JSON，供测试和 C/Dart 消费者共用 |
| `generated/` | 已提交的 C 头与 Dart 类：M2 的 `components/link` include 前者，M3 的 `app/lib/codec` import 后者 |
| `tests/` | pytest 套件（布局、编解码、控制面 schema、漂移、生成代码三向一致、消费者一致性、文档双语） |

规范正文：[`docs/protocol-v1.zh_CN.md`](docs/protocol-v1.zh_CN.md) /
[`docs/protocol-v1.md`](docs/protocol-v1.md)。

## 跑测试

```bash
python protocol/tools/gen_fixtures.py            # 改过 cases.py 后重新生成样例
python protocol/tools/gen_fixtures.py --check    # 磁盘上的样例与用例表不一致则失败
python protocol/tools/gen_code.py                # 重新生成 C 头与 Dart 类
python protocol/tools/gen_code.py --check        # 生成物过期则失败
python -m pytest protocol/tests -q               # 117 项测试，无需联网、无需工具链
```

`protocol/pytest.ini` 里设了 `testpaths = tests`，所以在 `protocol` 目录下直接
`python -m pytest` 也可以。

## 设计规则

1. **数字只允许改在 `wire.json` 里。** 参考编解码器在 import 时从它派生
   `HEADER_SIZE`、`MAGIC`、`MAX_PAYLOAD`、`PANEL_W/H`、`FIELDS`、`VALIDATION_ORDER`、
   `ERRORS`、`CODES`、`ENUMS`、`SEQ_WINDOW_SIZE`、`HEARTBEAT_*`、
   `RECONNECT_BACKOFF_MS`；`tests/test_wire_layout.py` 还把两个 JSON Schema 与它对账，
   避免「文档写了一个上限、代码并不执行」。
2. **样例只生成，不手改。** `tests/test_fixtures_drift.py` 把磁盘字节与 `cases.py` 的输出
   逐文件比对，多一个孤儿文件也算失败；CI 里用 `gen_fixtures.py --check` 表达同一份契约。
3. **十二个错误码，每个只有一个产出点。** 结构性违规由 `decode_frame` 抛出（magic、版本、
   类型、长度、格式、边界、超尺寸）；`SeqWindow` 独占 `ERR_SEQ`；`check_session`、
   `check_ready`、`check_rate`、`internal_error` 分别独占 `ERR_NO_SESSION`、`ERR_BUSY`、
   `ERR_LOW_BATTERY`、`ERR_INTERNAL`。`test_all_twelve_error_codes_are_reachable` 证明每个
   非 OK 码都真的可达。
4. **这里把载荷当不透明字节。** 协议层不做解压：RLE565 解压属于渲染器，编解码器只校验
   长度与格式一致性。
5. **样例里不放密钥。** 黄金 `hello` 里的 `token` 是 32 个字符的假值，本目录任何内容都不来自
   真实设备。

## 当前状态

| 门禁 | 结果 |
| --- | --- |
| Host tests（`pytest`） | PASS —— 115 通过，2 跳过（消费者一致性，尚无 C/Dart 代码） |
| 样例漂移 | PASS —— 29 个文件，生成器幂等 |
| 固件构建 | NOT RUN —— 本包只跑主机，不含 ESP-IDF |
| 真机测试 | NOT RUN —— 不涉及硬件 |
| 文档双语成对 | PASS —— 4 篇文档，中英各一 |
| C / Dart 消费者一致性 | NOT RUN —— `components/link` 与 `app/lib/codec` 分别在 M2 / M3 落地 |

## 下一步

* M2 增加 `components/link`（C 解码器 + 会话状态机）与 `components/render`
  （RGB565 条带经 `bsp_display_panel()` 上屏），先用 host test 吃掉 `fixtures/`，再谈烧机。
* M3 增加 Flutter 侧 `app/lib/codec`（同一张表、同一套错误码）。
* `tests/test_consumers.py` 已先行断言两端必须保持 magic `FP`、24 字节头、16,384 字节
  载荷上限和十二个错误名。
