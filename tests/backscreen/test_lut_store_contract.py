"""设备滤镜仓与 17³ 传输契约（宿主侧，不需要编译器）。

三件事必须同步，任何一处单独改动都会让“存进设备”静默失败：
1) partitions.csv 的 lutfs 分区、4 KB 槽位与 17³ 跨槽记录（4 槽）一致；
2) 文本帧上限、发送队列槽位、768 字符 base64 分片和 12 条目录分页装得下；
3) 页面提取网格、设备最大网格、名字字节上限与 JSON 回包长度一致。
"""
import math
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _read(rel):
    return (ROOT / rel).read_text(encoding="utf-8")


def _partition_value(name):
    for line in _read("partitions.csv").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or line.startswith("nvs,"):
            continue
        fields = [f.strip() for f in line.split(",") if f.strip()]
        if fields and fields[0] == name:
            return fields
    raise AssertionError("partition %s missing" % name)


def _macro(rel, name):
    match = re.search(r"^#define\s+" + re.escape(name) + r"\s+(\d+)", _read(rel), re.M)
    assert match, f"{name} missing from {rel}"
    return int(match.group(1))


def test_lutfs_partition_geometry():
    name, ptype, subtype, offset, size = _partition_value("lutfs")
    assert ptype == "data" and subtype == "fat"
    assert int(offset, 16) == 0x710000
    assert int(size, 16) == 0xE0000
    assert int(size, 16) % 4096 == 0


def test_capacity_matches_page_and_docs():
    _, _, _, _, size = _partition_value("lutfs")
    slot = _macro("main/app_lut_store.h", "LUT_SLOT_BYTES")
    span = _macro("main/app_lut_store.h", "LUT_MAX_SLOTS")
    capacity = int(size, 16) // (slot * span)
    assert slot == 4096 and span == 4
    assert capacity == 56, capacity
    page = _read("components/link/www/index.html")
    assert "每张 17³" in page
    # 文档里的容量与新布局保持一致（避免“224 张 10³”的旧说明误导现场）。
    assert "56" in _read("docs/development/engineering/phone-backscreen.md")


def test_17_grid_fits_only_as_multi_slot_record():
    header = _read("main/app_lut_store.h")
    slot = _macro("main/app_lut_store.h", "LUT_SLOT_BYTES")
    grid = _macro("main/app_lut_store.h", "LUT_GRID_MAX")
    span = _macro("main/app_lut_store.h", "LUT_MAX_SLOTS")
    name = _macro("main/app_lut_store.h", "LUT_NAME_MAX")
    data = grid * grid * grid * 3
    assert grid == 17 and data == 14739
    assert name == 40, "12 个中文字符最多 36 字节，40 留出终止符余量"
    assert data > slot, "17³ 不可能装进单个 4 KB 槽位"
    assert 16 + name + 3 + data <= slot * span, "17³ LUT 装不进 4 个槽位"
    assert "app_lut_store_begin" in _read("main/app_backscreen.c")


def test_transfer_chunks_fit_device_limits():
    ws = _read("components/link/src/link_ws.c")
    rx = int(re.search(r"#define WS_CTRL_MAX (\d+)", ws).group(1))
    tx = int(re.search(r"#define WS_TXQ_LEN (\d+)", ws).group(1))
    assert rx == tx == 1024
    page = _read("components/link/www/index.html")
    chunk = int(re.search(r"var LUT_CHUNK_B64 = (\d+)", page).group(1))
    assert chunk == 768
    assert chunk + 160 <= rx
    assert chunk % 4 == 0, "base64 分片长度要是 4 的倍数,单片才能独立解码"
    dev = _read("main/app_backscreen.c")
    assert "#define LUT_CHUNK_B64 768" in dev, "设备与页面的分片长度必须一致"
    # 17³：14,739 B → base64 19,652 字符 → 26 片；最后一片不足 768。
    b64_chars = math.ceil(14739 / 3) * 4
    assert b64_chars == 19652
    assert math.ceil(b64_chars / chunk) == 26


def test_list_pagination_and_name_budget_fit_one_control_frame():
    page = _read("components/link/www/index.html")
    dev = _read("main/app_backscreen.c")
    page_size = int(re.search(r"var LUT_LIST_PAGE = (\d+)", page).group(1))
    dev_size = int(re.search(r"#define LUT_LIST_PAGE_MAX (\d+)", dev).group(1))
    assert page_size == dev_size == 12
    name_max = _macro("main/app_lut_store.h", "LUT_NAME_MAX")
    # 12 条名字 + 11 个 | + JSON 字段头（约 120 B）仍低于 1 KB 文本帧上限。
    assert page_size * (name_max + 1) + 120 < 1024
    assert "total" in dev and "off" in dev
    assert "requestDeviceLuts(nextOff)" in page, "下一页必须按服务端页起点推进，不能用去重后的累计数"


def test_page_extracts_on_the_17_cube_grid():
    page = _read("components/link/www/index.html")
    assert "var EXTRACT_GRID = 17;" in page
    assert "EXTRACT 17³" in page
    assert "每张 17³" in page
    assert "10³" not in page, "页面仍残留旧的 10³ 文案"


def test_page_asks_for_chunks_one_by_one():
    page = _read("components/link/www/index.html")
    assert "function requestLutChunk(name, i, gen)" in page
    assert "requestLutChunk(rx.nm, idx + 1, gen)" in page
    assert "q: gen" in page, "请求代号随 get 发出，设备在 data 里原样回显"
