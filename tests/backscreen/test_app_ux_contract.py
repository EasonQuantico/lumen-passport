"""Static UX/state contracts for the Lumen Passport hardware UI.

These checks pin the behaviors that the geometry tests cannot see: the long-press
settings entry, the save/discard overlay's dynamic wording, narrow scratch pushes,
the photo-id handshake that invalidates stale confirmations, and session gating.
They run on the host and do not require ESP-IDF.
"""

from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCREEN = (ROOT / "main" / "app_screen.c").read_text(encoding="utf-8")
BACK = (ROOT / "main" / "app_backscreen.c").read_text(encoding="utf-8")
PAGE = (ROOT / "components" / "link" / "www" / "index.html").read_text(encoding="utf-8")
LINK = (ROOT / "components" / "link" / "src" / "link.c").read_text(encoding="utf-8")
PANEL = (ROOT / "components" / "render" / "src" / "render_panel.c").read_text(encoding="utf-8")


def _body(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[start : pos + 1]
    raise AssertionError("unterminated function: " + signature)


def test_long_press_opens_hardware_settings_and_second_long_press_sleeps() -> None:
    body = _body(BACK, "void app_backscreen_on_button(")
    assert "settings_open_locked();" in body
    assert "if (s_settings_open)" in body
    assert "app_backscreen_sleep_now();" in body
    assert "settings_close_locked();" in body
    assert "settings_move_locked(-1)" in body
    assert "settings_move_locked(1)" in body
    assert "app_screen_show_loading" not in BACK
    assert "s_toast_until_ms != 0u" in body, "toast 显示期间必须门控短按键"


def test_settings_page_shows_hardware_info_and_lut_catalog() -> None:
    body = _body(SCREEN, "void app_screen_show_settings(")
    for needle in ("硬件设置", "SOC %s  FLASH %s", "FW %s  ID %s",
                   "内置 5 · 本地已存 %d/%d", "settings_lut_row_paint",
                   "UP/DOWN 翻看 · OK x2 删除本地", "UP/DOWN 选择 · OK 进入",
                   "内置样片只读 · 本地 LUT 可管理", "长按 OK 休眠",
                   '"滤镜目录", "构图辅助线", "快门声音", "系统信息", "返回取景"',
                   '"九宫格", "中心框", "米字线"'):
        assert needle in body, needle
    assert "app_lut_store_list_range" in BACK
    assert "view.lut_shown" in BACK


def test_confirm_overlay_wording_tracks_up_down_choice() -> None:
    body = _body(SCREEN, "void app_screen_draw_confirm(")
    assert 'static const char *const kOptions[2] = {"保存", "删除"};' in body
    assert 'save_selected ? "保存这张照片?" : "删除这张照片?"' in body
    assert 'save_selected ? "OK 保存到手机" : "OK 删除并返回取景"' in body
    assert "UP/DOWN 选择  OK 确认" in body
    assert 'save_selected ? "UP/DOWN 切换 · 当前:保存" : "UP/DOWN 切换 · 当前:删除"' in body
    # 两个选项必须在各自按钮框内居中，不能在整张卡片里居中叠字。
    assert "const int text_x = x + (64 - render_text_utf8_width(kOptions[i], 1)) / 2;" in body
    assert "put_text(px, card_w, rows, band, 184, 1, text_x, kOptions[i]" in body
    # 卡片只推自己的窄矩形，卡片外仍是静帧。
    assert "render_panel_push_scratch_rect(card_x, band, card_w, rows);" in body
    assert "render_panel_push_scratch_rect(0, band, RENDER_VIEW_W, rows)" not in body


def test_toast_also_uses_narrow_push_and_explains_blocked_input() -> None:
    body = _body(SCREEN, "void app_screen_show_toast(")
    assert "render_fill_rect(px, card_w, rows, 0, 0, card_w, rows, COLOR_PANEL);" in body
    assert "render_panel_push_scratch_rect(card_x, band, card_w, rows);" in body
    assert "正在保存到手机" in body and "请稍候" in body


def test_photo_id_invalidates_stale_save_confirm() -> None:
    assert "photo_id" in BACK and "s_confirm_photo_id" in BACK
    assert "send_capture_result(save, photo_id)" in BACK
    assert 'pid: state.photoId || 0' in PAGE
    assert "msg.pid !== undefined && Number(msg.pid) !== state.photoId" in PAGE
    assert 'photo_id != s_confirm_photo_id' in BACK


def test_lut_control_requires_authenticated_session() -> None:
    body = _body(LINK, "void link_ingest_ctrl(")
    assert "const bool session_open = s_link.session_open;" in body
    assert "if (!session_open)" in body
    assert "ERR_NO_SESSION" in body
    # hello 必须在重设会话状态之前拒绝重复握手。
    assert "const bool busy = s_link.session_open;" in body
    assert "ERR_BUSY" in body
    # 会话门控要排在 bye/lut/capture 分发之前。
    gate = body.index("if (!session_open)")
    assert gate < body.index('if (strcmp(type, "bye") == 0)')


def test_clear_does_not_force_backlight_back_to_full() -> None:
    body = _body(PANEL, "esp_err_t render_panel_clear(")
    assert "render_panel_backlight(100)" not in body
    assert "s_backlight_applied" in BACK
    assert "长按 OK 休眠" in BACK or "长按 OK 休眠" in SCREEN  # 设置页仍保留休眠入口
