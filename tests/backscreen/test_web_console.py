"""Wire the backscreen web console into the protocol gate.

``components/link/www/index.html`` is the page that actually streams a band to the device,
and it carries its own copy of the 24 B frame header. Three things are checked here:

1. Syntax: the ``<script>`` blocks are extracted and handed to ``node --check``, so a typo
   fails the gate instead of the browser;
2. Byte parity: node runs the page's ``Protocol.encodeBand(...)`` and the bytes must equal
   ``protocol/tools/reference_codec.py`` -- the page, the Python reference implementation
   and the firmware C implementation (see ``test_host_link_proto.py``) must all emit the
   same bytes for the same band;
3. Header layout: the offsets the page pokes into its ``DataView`` must match
   ``protocol/schema/wire.json`` field by field, so a schema change cannot silently leave
   the browser talking an old dialect.

The suite skips itself when node is not on PATH (a plain ESP-IDF shell usually has none).
"""

from __future__ import annotations

import json
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[2]
HTML = ROOT / "components" / "link" / "www" / "index.html"
EXTRACTOR = ROOT / "tools" / "backscreen" / "_extract_console_js.py"
PROBE = ROOT / "tools" / "backscreen" / "_console_encode_probe.js"
CHECKER = ROOT / "tools" / "backscreen" / "_check_console_codec.py"
WIRE_JSON = ROOT / "protocol" / "schema" / "wire.json"
BUILD = pathlib.Path(__file__).resolve().parent / ".build"
CODECHECK_JS = BUILD / "console-check.js"
CONSOLE_HEX = BUILD / "console.hex"
FRAME_HEX = BUILD / "console-frame.hex"
LAYOUT_PROBE = BUILD / "console-layout-probe.js"

NODE = shutil.which("node") or shutil.which("node.exe")

pytestmark = pytest.mark.skipif(
    NODE is None, reason="node is not installed; skipping web console checks"
)


def _run(*args: str) -> subprocess.CompletedProcess:
    # 显式 UTF-8:工具的报错里有中文,依赖 locale(Windows 上常是 GBK)解不出来,
    # 会在 decode 阶段把一条“格式不对”的断言变成 UnicodeDecodeError。
    return subprocess.run(
        list(args),
        cwd=str(ROOT),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )


@pytest.fixture(scope="module")
def console_js() -> str:
    """The page's JS, extracted once into ``tests/backscreen/.build/``."""
    if not HTML.is_file():
        pytest.skip("components/link/www/index.html does not exist")
    BUILD.mkdir(parents=True, exist_ok=True)
    out = _run(sys.executable, str(EXTRACTOR), "--html", str(HTML), "--out", str(CODECHECK_JS))
    assert out.returncode == 0, f"extracting <script> failed:\n{out.stdout}\n{out.stderr}"
    assert CODECHECK_JS.is_file(), "the extractor produced no console-check.js"
    return CODECHECK_JS.read_text(encoding="utf-8")


def test_console_js_parses(console_js: str) -> None:
    """The extracted script must be syntactically valid JavaScript."""
    out = _run(NODE, "--check", str(CODECHECK_JS))
    assert out.returncode == 0, f"node --check failed:\n{out.stdout}\n{out.stderr}"


def test_console_encode_matches_reference_codec(console_js: str) -> None:
    """The page's encodeBand() must be byte-identical to the Python reference codec."""
    BUILD.mkdir(parents=True, exist_ok=True)
    probe = _run(NODE, str(PROBE), str(CODECHECK_JS), str(CONSOLE_HEX), str(FRAME_HEX))
    assert probe.returncode == 0, f"node probe failed:\n{probe.stdout}\n{probe.stderr}"
    assert CONSOLE_HEX.is_file(), "the probe wrote no console.hex"
    assert FRAME_HEX.is_file(), "the probe wrote no whole-frame packets"

    out = _run(sys.executable, str(CHECKER), str(CONSOLE_HEX))
    assert out.returncode == 0, f"console/reference mismatch:\n{out.stdout}\n{out.stderr}"
    assert "console bytes == reference codec" in out.stdout, out.stdout

    packets = [bytes.fromhex(line) for line in FRAME_HEX.read_text(encoding="ascii").splitlines()]
    assert len(packets) == 6, "180x240 RGB565 must be sent as six 40-row bands"
    headers = [struct.unpack_from("<HHHHHII", packet, 6) for packet in packets]
    assert all(len(packet) == 24 + 180 * 40 * 2 for packet in packets)
    assert [h[2] for h in headers] == [20, 60, 100, 140, 180, 220]
    assert {h[3] for h in headers} == {40}
    assert all(h[0] == 180 and h[1] == 320 and h[4] == 180 * 40 * 2 for h in headers)
    assert [h[5] for h in headers] == list(range(headers[0][5], headers[0][5] + 6))
    assert {h[6] for h in headers} == {987654}
    out = _run(sys.executable, str(CHECKER), str(FRAME_HEX))
    assert out.returncode == 0, f"whole-frame/reference mismatch:\n{out.stdout}\n{out.stderr}"
    assert "console bytes == reference codec (6 frame(s)" in out.stdout, out.stdout


def test_console_header_offsets_match_schema(console_js: str) -> None:
    """Every field offset in the page must agree with protocol/schema/wire.json."""
    wire = json.loads(WIRE_JSON.read_text(encoding="utf-8"))
    assert wire["header_size"] == 24, "header_size changed; re-check the page DataView offsets"
    assert wire["magic"] == [70, 80], "wire magic changed"

    expected = [
        # magic is written as two bytes: 0x46 ('F') and 0x50 ('P')
        "dv.setUint8(0, MAGIC0)",
        "dv.setUint8(1, MAGIC1)",
        "dv.setUint8(2, VER)",
        "dv.setUint8(3, TYPE_FRAME)",
        "dv.setUint8(4, FLAGS)",
        "dv.setUint8(5, FMT_RGB565)",
        "dv.setUint16(6, W, true)",
        "dv.setUint16(8, H, true)",
        "dv.setUint16(10, y0, true)",
        "dv.setUint16(12, rows, true)",
        "dv.setUint16(14, payloadLen, true)",
        "dv.setUint32(16, seq >>> 0, true)",
        "dv.setUint32(20, tsMs >>> 0, true)",
        f"HEADER_SIZE = {wire['header_size']}",
        f"MAX_PAYLOAD = {wire['max_payload']}",
    ]
    missing = [token for token in expected if token not in console_js]
    assert not missing, "web console header code drifted from wire.json: " + ", ".join(missing)


def test_preview_canvas_and_frame_follow_the_portable_viewport(console_js: str) -> None:
    """预览按可用窗口定尺，竖屏/横屏取景由真实来源决定，不拉伸画布。"""
    html = HTML.read_text(encoding="utf-8")
    assert '<canvas id="view" width="720" height="960"></canvas>' in html
    assert "aspect-ratio: 6 / 7" not in html, "桌面容器仍是 6:7，会把 3:4 画布横向拉宽"
    assert "--frame-ratio: .75;" in html
    assert "aspect-ratio: var(--frame-ratio);" in html
    assert "aspect-ratio: var(--develop-ratio, 3 / 4);" in html
    # 只加 max-height 会固定宽度、截断高度，容器和画布一起变形；必须用宽度反推。
    assert "max-height: 70vh; margin: 0 auto; aspect-ratio: 3 / 4" not in html
    assert "width: min(100%, 480px, 52.5vh)" not in html
    assert ".viewer-frame { flex: none; margin: 0 auto; max-width: 480px; width: 100%; }" in html
    assert "function layoutViewerFrame(aspect)" in console_js
    assert "var availableH;" in console_js and "availableH = vh - 232;" in console_js
    assert "if (state.frameMode === 'auto') applyFrameAspect(false);" in console_js
    assert "else layoutViewerFrame(desiredFrameAspect());" in console_js
    # 默认渲染（网页预览、拍照和导出）仍是保比例 contain，不裁掉取景内容。
    assert "uv = (uv - 0.5) / scale + 0.5;" in console_js
    assert "uv = (uv - 0.5) * scale + 0.5;" not in console_js
    assert "if (srcAspect > outAspect) scale.y = outAspect / srcAspect;" in console_js
    assert "else scale.x = srcAspect / outAspect;" in console_js
    assert "this._draw(this.canvas.width, this.canvas.height, false);" in console_js
    assert "this._draw(w, h, quarterTurn === true);" in console_js
    # 设备取景条带固定为 180x240，只有硬件预览入口按实际取景方向转成竖向铺满。
    assert "var pixels = renderer.renderHardwarePreview(Protocol.W, Protocol.VIEW_H);" in console_js
    assert "var pixels = renderer.renderToPixels(Protocol.W, Protocol.VIEW_H);" not in console_js
    assert "packAsync(pixels.data, Protocol.W, Protocol.VIEW_H).then(function (rgb)" in console_js
    assert "packAsync(pixels, Protocol.W, Protocol.VIEW_H)" not in console_js
    assert "var outW = rotated" not in console_js
    assert "lumen.deviceOr" not in console_js
    assert "renderToPixels(Protocol.W, 180)" not in console_js
    assert 'id="sinkSize">180 × 240 → DEVICE</span>' in html


def test_hardware_preview_rotates_landscape_source_to_fill_portrait(console_js: str) -> None:
    """横取景只给硬件转90°并铺满；网页和导出不带旋转，继续 contain。"""
    assert "uniform bool u_quarterTurn;" in console_js
    assert "gl.uniform1i(this.u.u_quarterTurn, quarterTurn ? 1 : 0);" in console_js
    assert "float viewAspect = u_quarterTurn ? 1.0 / max(srcAspect, 0.0001) : srcAspect;" in console_js
    # 转后宽高比决定缩放轴；cover 的 scale>1 只缩小采样范围，不会采出黑边。
    assert "if (viewAspect > outAspect) scale.x = viewAspect / outAspect;" in console_js
    assert "else scale.y = outAspect / viewAspect;" in console_js
    # 顺时针90°：输出底左取原图底右；默认路径仍只做 GL 的纵向翻转。
    assert "if (u_quarterTurn) uv = vec2(1.0 - uv.y, 1.0 - uv.x);" in console_js
    assert "else uv.y = 1.0 - uv.y;" in console_js
    assert "return this.renderToPixels(w, h, hardwarePreviewRotates(this.sourceW, this.sourceH));" in console_js

    functions = _js_function(console_js, "hardwarePreviewRotates")
    script = "\n".join([
        "'use strict';",
        functions,
        "var cases = [[1280, 720], [720, 1280], [960, 960], [0, 720], [-1280, 720]];",
        "console.log(JSON.stringify(cases.map(function (p) {",
        "  return hardwarePreviewRotates(p[0], p[1]);",
        "})));",
    ])
    BUILD.mkdir(parents=True, exist_ok=True)
    probe = BUILD / "console-hardware-preview-probe.js"
    probe.write_text(script, encoding="utf-8", newline="\n")
    out = _run(NODE, str(probe))
    assert out.returncode == 0, f"hardware preview probe failed:\n{out.stdout}\n{out.stderr}"
    assert json.loads(out.stdout) == [True, False, False, False, False]


def test_preview_pack_uses_rgba_bytes_and_never_silently_sends_black(console_js: str) -> None:
    """实际执行像素打包：已知彩色 RGBA 必须产生非零 RGB565，错传包装对象必须失败。

    ``renderToPixels`` 返回 ``{data,width,height}``。旧调用把它直接交给按索引读取
    RGBA 的打包器，于是真实摄像头每帧都变成六条合法的全黑带。这里既检查调用边界，
    也真正运行提取出的同步/异步（无 Worker 时回退）打包函数，避免只靠源码字符串。
    """
    functions = "\n\n".join(_js_function(console_js, name) for name in (
        "packRGB565", "getPackWorker", "packAsync",
    ))
    script = "\n".join([
        "'use strict';",
        "var packWorker = null, packSeq = 0, packPending = {};",
        functions,
        "var rgba = new Uint8Array([255, 0, 0, 255, 0, 255, 0, 255]);",
        "(async function () {",
        "  var syncBytes = Array.from(packRGB565(rgba, 1, 2));",
        "  var wrapperRejected = false;",
        "  try { packRGB565({data: rgba, width: 1, height: 2}, 1, 2); }",
        "  catch (e) { wrapperRejected = e instanceof TypeError; }",
        "  var asyncRejected = false;",
        "  await packAsync({data: rgba, width: 1, height: 2}, 1, 2).then(",
        "    function () {}, function (e) { asyncRejected = e instanceof TypeError; });",
        "  var asyncBytes = Array.from(await packAsync(rgba, 1, 2));",
        "  console.log(JSON.stringify({sync: syncBytes, async: asyncBytes,",
        "    wrapperRejected: wrapperRejected, asyncRejected: asyncRejected}));",
        "})().catch(function (e) { console.error(e.stack || e); process.exitCode = 1; });",
    ])
    BUILD.mkdir(parents=True, exist_ok=True)
    probe = BUILD / "console-pixels-probe.js"
    probe.write_text(script, encoding="utf-8", newline="\n")
    out = _run(NODE, str(probe))
    assert out.returncode == 0, f"pixel probe failed:\n{out.stdout}\n{out.stderr}"
    result = json.loads(out.stdout)
    # readPixels is bottom-up: green (bottom) comes first in the transmitted frame,
    # then red (top); both RGB565 values are little-endian.
    expected = [0xE0, 0x07, 0x00, 0xF8]
    assert result["sync"] == expected
    assert result["async"] == expected
    assert any(expected), "the packed frame must not be silently black"
    assert result["wrapperRejected"] is True
    assert result["asyncRejected"] is True


def test_frame_and_guides_are_optional_preview_settings(console_js: str) -> None:
    """方向与辅助线只作用于取景预览；默认关闭辅助线，不写进导出像素。"""
    assert "function desiredFrameAspect()" in console_js
    assert "return nativeSourceAspect() || (viewportIsLandscape() ? 4 / 3 : 3 / 4);" in console_js
    assert "if (state.frameMode === 'landscape') return 4 / 3;" in console_js
    assert "if (state.frameMode === 'portrait') return 3 / 4;" in console_js
    assert "var cw = landscape ? 960 : Math.max(1, Math.round(960 * aspect));" in console_js
    assert "var ch = landscape ? Math.max(1, Math.round(960 / aspect)) : 960;" in console_js
    assert "renderSource = [src.image.width || src.image.naturalWidth || 0," in console_js
    assert "renderSource = [src.video.videoWidth, src.video.videoHeight];" in console_js
    assert "return w > 1 && h > 1 ? w / h : 0;" in console_js
    assert "var right = frameAspectLabel(aspect) + ' · ' + w + '×' + h;" in console_js
    assert "var landscape = renderer && renderer.frameAspect > 1;" not in console_js
    assert "state.frameMode === 'auto'" in console_js
    assert "writeWebPref('lumen.guideThirds'" in console_js
    assert "writeWebPref('lumen.guideCenter'" in console_js
    assert "writeWebPref('lumen.guideMi'" in console_js
    assert "function applyGuidePrefs()" in console_js
    # <g> is SVG, not HTMLElement: assigning .hidden creates an expando and
    # leaves the original hidden attribute in place. Toggle the attribute.
    assert "if (groups[id]) el.removeAttribute('hidden');" in console_js
    assert "else el.setAttribute('hidden', '');" in console_js
    assert "el.hidden = !groups[id];" not in console_js
    html = HTML.read_text(encoding="utf-8")
    assert 'id="viewerGuides"' in html
    assert 'id="guideThirds"' in html and 'id="guideCenter"' in html and 'id="guideMi"' in html
    assert "pointer-events: none" in html
    # The note lives in the sibling console, not inside .viewer.
    assert ".viewer.paused ~ .console .pause-note" in html
    assert ".viewer.paused .pause-note" not in html


def test_preview_guide_geometry_matches_the_three_compositions() -> None:
    """九宫格/中心框/米字线应覆盖所述几何，且这些 SVG 仅是取景预览层。"""
    html = HTML.read_text(encoding="utf-8")
    match = re.search(r'<svg class="viewer-guides".*?</svg>', html, re.S)
    assert match is not None
    # HTML 允许无值的布尔属性，XML 解析器要求显式空值。
    svg = ET.fromstring(re.sub(r"\bhidden(?=[ >])", 'hidden=""', match.group(0)))
    assert svg.attrib["aria-hidden"] == "true"
    groups = {el.attrib["id"]: el for el in svg if "id" in el.attrib}
    assert set(groups) == {"guideThirds", "guideCenter", "guideMi"}
    assert all(group.attrib.get("hidden") == "" for group in groups.values())

    def lines(group_id: str) -> list[tuple[float, float, float, float]]:
        return [
            tuple(float(line.attrib[key]) for key in ("x1", "y1", "x2", "y2"))
            for line in groups[group_id].findall("line")
        ]

    thirds = lines("guideThirds")
    assert len(thirds) == 4
    assert sum(line[0] == line[2] and 0 < line[0] < 100 for line in thirds) == 2
    assert sum(line[1] == line[3] and 0 < line[1] < 100 for line in thirds) == 2
    for expected in (100 / 3, 200 / 3):
        assert any(
            abs(line[0] - line[2]) < 1e-3 and abs(line[0] - expected) < 1e-3
            and {line[1], line[3]} == {0, 100}
            for line in thirds
        )
        assert any(
            abs(line[1] - line[3]) < 1e-3 and abs(line[1] - expected) < 1e-3
            and {line[0], line[2]} == {0, 100}
            for line in thirds
        )

    rect = groups["guideCenter"].find("rect")
    assert rect is not None
    x, y, width, height = (
        float(rect.attrib[key]) for key in ("x", "y", "width", "height")
    )
    assert (x, y, width, height) == (25.0, 25.0, 50.0, 50.0)
    assert width * height == (100.0 * 100.0) / 4
    assert x + width / 2 == y + height / 2 == 50.0

    rice = lines("guideMi")
    assert len(rice) == 4
    assert (0.0, 50.0, 100.0, 50.0) in rice or (100.0, 50.0, 0.0, 50.0) in rice
    assert (50.0, 0.0, 50.0, 100.0) in rice or (50.0, 100.0, 50.0, 0.0) in rice
    assert (0.0, 0.0, 100.0, 100.0) in rice or (100.0, 100.0, 0.0, 0.0) in rice
    assert (0.0, 100.0, 100.0, 0.0) in rice or (100.0, 0.0, 0.0, 100.0) in rice


def test_device_settings_open_pauses_stream_without_closing_socket(console_js: str) -> None:
    """硬件设置期间停发实时帧；恢复时重置节流基线，连接本身保持不动。"""
    assert "if (!state.settingsOpen && renderer && state.source && sourceReady())" in console_js
    assert "if (state.settingsOpen || !state.connected || !state.active) return;" in console_js
    assert "setDeviceSettingsOpen(!!msg.open);" in console_js
    start = console_js.index("function setDeviceSettingsOpen(open)")
    body = console_js[start : console_js.index("function ", start + 10)]
    assert "viewer.classList.toggle('paused', next);" in body
    assert ".close(" not in body
    assert "state.lastSentVideoTime = null;" in body


def test_lut_management_uses_byte_limits_and_authoritative_events(console_js: str) -> None:
    """改名/删除走设备协议，40 UTF-8 字节限制，且不误改非选中的本地滤镜。"""
    assert "function utf8ByteLength(s)" in console_js
    assert "最多 40 个 UTF-8 字节" in console_js
    assert "最多 40 字节" in console_js
    assert ".slice(0, 12)" not in console_js
    assert "writeWebPref('lumen.frameMode', mode)" in console_js
    assert "state.ws.send(JSON.stringify({ t: 'lut', a: 'rename', from: from, to: to }))" in console_js
    assert "state.ws.send(JSON.stringify({ t: 'lut', a: 'del', nm: tomb.deviceName }))" in console_js
    assert "if (msg.a === 'renamed')" in console_js
    assert "applyDeviceRename(msg.from, msg.nm, msg.count);" in console_js
    assert "applyDeviceDelete(msg.nm, msg.count);" in console_js
    # 故障清理可能留下旧名；权威事件后必须重新分页取设备真实清单，而非只改本地缓存。
    rename_body = console_js.split("function applyDeviceRename(", 1)[1].split(
        "function applyDeviceDelete(", 1
    )[0]
    delete_body = console_js.split("function applyDeviceDelete(", 1)[1].split(
        "function requestLutChunk(", 1
    )[0]
    assert "requestDeviceLuts(0);" in rename_body
    assert "requestDeviceLuts(0);" in delete_body
    assert "if (state.savingLut || state.lutOp)" in console_js
    assert "if (!els.lutManage) return;" in console_js
    html = HTML.read_text(encoding="utf-8")
    assert 'id="renameLutBtn"' in html and 'id="deleteLutBtn"' in html
    assert 'id="lutRenameInput"' in html and 'maxlength="40"' in html


def test_shutter_sound_is_bounded_and_adjustable(console_js: str) -> None:
    """快门声为本地 WebAudio 合成，有静音和音量偏好，不依赖外部文件。"""
    assert "function initialShutterVolume()" in console_js
    assert "state.shutterVol = isFinite(n) ? Math.max(0, Math.min(100, Math.round(n))) : 70;" in console_js
    assert "function primeShutterAudio()" in console_js
    assert "function playShutterSound()" in console_js
    assert "ctx.createOscillator()" in console_js
    assert "if (!state.shutterOn) return;" in console_js
    assert "var vol = Math.max(0, Math.min(1, Number(state.shutterVol) / 100));" in console_js
    assert "if (vol <= 0) return;" in console_js
    assert "writeWebPref('lumen.shutterOn', state.shutterOn ? '1' : '0')" in console_js
    html = HTML.read_text(encoding="utf-8")
    assert 'id="shutterOpt"' in html and 'id="shutterVol"' in html


def test_export_and_develop_preview_follow_the_actual_aspect(console_js: str) -> None:
    """横/纵导出各自使用真实构图比例，显影预览不能把横片压回固定 3:4。"""
    assert "var aspect = this.frameAspect || FRAME_ASPECT;" in console_js
    assert "LookRenderer.prototype.cropToFrame = function (el, w, h)" in console_js
    assert "developShow('装片 · ' + size.w + '×' + size.h, size.w, size.h);" in console_js
    assert "var bw = 288, bh = Math.round(bw / ratio);" in console_js
    assert "developEl.classList.toggle('landscape', ratio > 1);" in console_js
    assert "function withFilmFrame(canvas)" in console_js
    assert "function drawWatermark(ctx, x, y, w, h)" in console_js
    assert "developSrc.width = developPhoto.width;" in console_js
    assert "developSrc.height = developPhoto.height;" in console_js
    assert "var framed = withFilmFrame(c);" in console_js
    assert "drawWatermark(c.getContext('2d'), photo.x, photo.y, photo.w, photo.h);" in console_js


def _js_function(console_js: str, name: str) -> str:
    """Copy one top-level testable function out of the page for a Node probe."""
    start = console_js.index(f"function {name}(")
    depth = 0
    for i in range(console_js.index("{", start), len(console_js)):
        if console_js[i] == "{":
            depth += 1
        elif console_js[i] == "}":
            depth -= 1
            if depth == 0:
                return console_js[start : i + 1]
    raise AssertionError(f"unterminated JavaScript function {name}")


def test_film_border_and_watermark_layout_fit_all_export_orientations(console_js: str) -> None:
    """片基/字印按短边定尺：真实执行布局函数，覆盖竖、横、高分辨率和小预览。"""
    film_cases = [
        [900, 1200], [1200, 900], [900, 900], [3000, 4000], [4000, 3000],
        [180, 240], [1600, 900],
    ]
    watermark_cases = [[720, 960], [960, 720], [720, 720], [3000, 4000],
                       [4000, 3000], [360, 480], [480, 360], [180, 240], [120, 160]]
    rows = [["LUMEN PASSPORT", "24mm  f/1.8"],
            ["CUBE  \u00b7  2026.12.16", "FRAME 12A"]]
    functions = "\n\n".join(_js_function(console_js, name) for name in (
        "filmFrameLayout", "spacedWidth", "watermarkFont", "watermarkLayout",
    ))
    script = "\n".join([
        "'use strict';",
        functions,
        f"var filmCases = {json.dumps(film_cases)};",
        f"var watermarkCases = {json.dumps(watermark_cases)};",
        f"var rows = {json.dumps(rows)};",
        "var mockCtx = { font: '', measureText: function (ch) {",
        "  var px = Number((/^600 ([0-9.]+)px/.exec(this.font) || [0, 9])[1]);",
        "  return { width: px * 0.6 };",
        "} };",
        "console.log(JSON.stringify({",
        "  film: filmCases.map(function (p) { return filmFrameLayout(p[0], p[1]); }),",
        "  watermark: watermarkCases.map(function (p) {",
        "    return watermarkLayout(mockCtx, p[0], p[1], rows);",
        "  })",
        "}));",
    ])
    BUILD.mkdir(parents=True, exist_ok=True)
    LAYOUT_PROBE.write_text(script, encoding="utf-8", newline="\n")
    out = _run(NODE, str(LAYOUT_PROBE))
    assert out.returncode == 0, f"layout probe failed:\n{out.stdout}\n{out.stderr}"
    result = json.loads(out.stdout)

    by_size = {}
    for (w, h), m in zip(film_cases, result["film"]):
        by_size[w, h] = m
        short = min(w, h)
        assert m["scale"] == max(1, short / 900)
        assert m["pad"] == max(26, round(short * 0.11))
        assert m["side"] == max(14, round(short * 0.055))
        assert m["width"] == w + 2 * m["side"]
        assert m["height"] == h + 2 * m["pad"]
        assert m["holeW"] == max(4, round(short * 0.050))
        assert m["holeH"] == max(6, round(m["pad"] * 0.34))
        assert m["gap"] == max(3, round(m["pad"] * 0.10))
        assert m["topY"] == m["pad"] - m["gap"] - m["holeH"]
        assert m["bottomY"] == m["pad"] + h + m["gap"]
        # Top/bottom gutters mirror each other, with every hole inside the strip.
        assert m["height"] - m["bottomY"] - m["holeH"] == m["topY"]
        step = m["width"] / m["holeCount"]
        assert step - m["holeW"] >= 2, "sprocket holes overlap"
        assert (step - m["holeW"]) / 2 >= 0, "outer holes leave the strip"

    portrait, landscape = by_size[3000, 4000], by_size[4000, 3000]
    assert portrait["scale"] == landscape["scale"]
    assert portrait["pad"] == landscape["pad"]
    assert portrait["holeW"] == landscape["holeW"]
    assert portrait["holeH"] == landscape["holeH"]
    assert landscape["holeCount"] > portrait["holeCount"], "long edge needs more sprocket holes"

    narrow_cases = {(360, 480), (180, 240), (120, 160)}
    for (w, h), m in zip(watermark_cases, result["watermark"]):
        short = min(w, h)
        initial_font = max(9, round(14 * max(1, short / 720)))
        assert m["scale"] == max(1, short / 720)
        assert m["pad"] == max(12, round(22 * m["scale"]))
        assert 1 <= m["fontPx"] <= initial_font
        available = w - 2 * m["pad"]
        clearance = max(4, int(m["fontPx"] * 0.8 + 0.5))
        assert max(m["rowWidths"]) + clearance <= available, (
            f"watermark rows touch or overflow at {w}x{h}: "
            f"font{m['fontPx']}, widths{m['rowWidths']}, available{available}"
        )
        # 720-wide design size and comfortable high-res outputs keep the base font;
        # only narrow previews shrink it, and never below the one-pixel floor.
        assert (m["fontPx"] < initial_font) == ((w, h) in narrow_cases)
        assert m["fontPx"] == initial_font or (w, h) in narrow_cases


def test_page_version_matches_firmware() -> None:
    html = HTML.read_text(encoding="utf-8")
    page_ver = int(re.search(r"var PAGE_VER = (\d+);", html).group(1))
    header = (ROOT / "components" / "link" / "include" / "link.h").read_text(encoding="utf-8")
    link_ver = int(re.search(r"#define LINK_PAGE_VER (\d+)", header).group(1))
    assert page_ver == link_ver == 4


def test_stream_is_always_upright_180x240_without_rotating_the_source(console_js: str) -> None:
    """取景在浏览器完成适配；设备条带不换轴、不镜像、不再次裁切。"""
    protocol = console_js.split("})();", 1)[0] + "})();\n"
    script = "\n".join([
        "'use strict';",
        protocol,
        "var d = new Uint8Array(Protocol.W * Protocol.VIEW_H * 2);",
        "for (var y=0; y<240; y++) for (var x=0; x<180; x++) {",
        "  var p=(y*180+x)*2; d[p]=x; d[p+1]=y;",
        "}",
        "var packets=Protocol.frameHex(d, 123, 1), bad=0, rows=0;",
        "if (packets.length !== 6 || packets.some(function(b){return b.byteLength!==14424;})) bad++;",
        "packets.forEach(function(buf,k){var a=new Uint8Array(buf);",
        "  for (var r=0;r<40;r++){ rows++; var y=k*40+r;",
        "    for (var x=0;x<180;x++){ var q=24+(r*180+x)*2;",
        "      if (a[q]!==x || a[q+1]!==y) bad++;",
        "    }",
        "  }",
        "});",
        "console.log(JSON.stringify({bad:bad,rows:rows,bands:packets.length}));",
    ])
    probe = BUILD / "console-rotation-probe.js"
    BUILD.mkdir(parents=True, exist_ok=True)
    probe.write_text(script, encoding="utf-8", newline="\n")
    out = _run(NODE, str(probe))
    assert out.returncode == 0, f"rotation probe failed:\n{out.stdout}\n{out.stderr}"
    assert json.loads(out.stdout) == {"bad": 0, "rows": 240, "bands": 6}


def test_library_and_device_preferences_survive_races(console_js: str) -> None:
    """New imports get independent durable IDs; a stale reply cannot undo pending prefs."""
    for fragment in (
        "id: newLutId('lut'), lut: lut, swatch: makeSwatch(lut), persisted: true,",
        "var entry = createLocalLibraryEntry(lut, true);",
        "storeLocalLibraryEntry(entry, '提取滤镜').then(function (stored)",
        "storeLocalLibraryEntry(entry, '导入的 LUT');",
        "function hydrateLutLibrary()",
        "function restoreLutLibrary(records)",
        "if (state.ws !== ws) return;",
        "state.luts.forEach(function (entry) { if (entry) entry.syncBusy = false; });",
        "var p = (h - 1 - y) * w * 4; // readPixels 原点在左下；协议要求顶行在前",
    ):
        assert fragment in console_js


def test_imported_cube_is_resampled_for_device(console_js: str) -> None:
    """Web imports are queued and larger-than-device cubes become 17³ RGBA copies."""
    for fragment in (
        "function createLocalLibraryEntry(lut, syncPending)",
        "id: newLutId('lut'), lut: lut, swatch: makeSwatch(lut), persisted: true,",
        "storeLocalLibraryEntry(entry, '导入的 LUT');",
        "Promise.resolve(persistEntry(entry)).then(function (stored)",
        "var DEVICE_LUT_GRID = 17;",
        "var n = Math.min(DEVICE_LUT_GRID, lut.size);",
        "entry.syncBusy = true;",
        "var sent = saveLutToDevice(upload, entry, entry.lut.name);",
        "payload = lutForDevice(lut);",
        "lutToBase64(payload)",
        "grid: payload.size",
        "if (discard) pe.syncPending = false;",
    ):
        assert fragment in console_js
    funcs = "\n\n".join(_js_function(console_js, name) for name in (
        "clamp", "clamp01", "sampleLut", "lutForDevice",
    ))
    script = "\n".join([
        "'use strict';",
        "var DEVICE_LUT_GRID = 17;",
        funcs,
        "var n = 18, data = new Uint8Array(n*n*n*4);",
        "for (var b=0,i=0;b<n;b++) for (var g=0;g<n;g++) for (var r=0;r<n;r++) {",
        "  data[i++]=Math.round(255*r/(n-1)); data[i++]=Math.round(255*g/(n-1));",
        "  data[i++]=Math.round(255*b/(n-1)); data[i++]=255;",
        "}",
        "var big = {name:'imported cube',sub:'CUBE 18³',size:n,data:data,domainMin:[0,0,0],domainMax:[1,1,1]};",
        "var small = {name:'fits',size:2,data:new Uint8Array(2*2*2*4).fill(255),domainMin:[0,0,0],domainMax:[1,1,1]};",
        "var out = lutForDevice(big), kept = lutForDevice(small);",
        "var worst = 0;",
        "for (var j=0;j<17*17*17;j++) {",
        "  var r=j%17, g=Math.floor(j/17)%17, b=Math.floor(j/289), k=",
        "    ((b*17+g)*17+r)*4;",
        "  worst=Math.max(worst,Math.abs(out.data[k]-Math.round(255*r/16)),",
        "    Math.abs(out.data[k+1]-Math.round(255*g/16)),Math.abs(out.data[k+2]-Math.round(255*b/16)));",
        "  if (out.data[k+3]!==255) worst=999;",
        "}",
        "console.log(JSON.stringify({grid:out.size,length:out.data.length,worst:worst,",
        "  keptGrid:kept.size,keptLength:kept.data.length,name:out.name}));",
    ])
    probe = BUILD / "console-import-sync-probe.js"
    BUILD.mkdir(parents=True, exist_ok=True)
    probe.write_text(script, encoding="utf-8", newline="\n")
    out = _run(NODE, str(probe))
    assert out.returncode == 0, f"import sync probe failed:\n{out.stdout}\n{out.stderr}"
    result = json.loads(out.stdout)
    assert result == {"grid": 17, "length": 17**3 * 4, "worst": 0,
                      "keptGrid": 2, "keptLength": 2**3 * 4, "name": "imported cube"}
