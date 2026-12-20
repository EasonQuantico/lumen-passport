"""Host and source-contract checks for the follow-up firmware preferences."""

from __future__ import annotations

from pathlib import Path
import subprocess

import pytest
from hostkit import build

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests" / "backscreen" / "host"
STUB = ROOT / "tests" / "backscreen" / "stub"


def _source(name: str) -> str:
    return (ROOT / "main" / name).read_text(encoding="utf-8")


def _body(source: str, signature: str) -> str:
    start = source.index(signature)
    opening = source.index("{", start + len(signature))
    depth = 0
    for end in range(opening, len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[opening:end + 1]
    raise AssertionError(f"unclosed body: {signature}")


@pytest.fixture(scope="module")
def runner() -> Path:
    return build("settings_runner", [FIXTURE / "settings_runner.c"], [STUB, ROOT / "main"])


def _call(runner: Path, *args: str) -> str:
    result = subprocess.run([str(runner), *args], capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stdout + result.stderr
    return result.stdout.strip()


@pytest.mark.parametrize("value,expected", [
    ("0", "0"), ("7", "7"), ("3.0", "3"), ("-1", "invalid"), ("8", "invalid"),
    ("1.5", "invalid"), ("nan", "invalid"), ("inf", "invalid"), ("seven", "invalid"),
])
def test_guide_preference_accepts_only_integral_numeric_values(runner: Path, value: str, expected: str) -> None:
    assert _call(runner, "guide-value", value) == expected


def test_guide_geometry_matches_logical_frame_and_is_off_outside(runner: Path) -> None:
    assert _call(runner, "guide-alpha", "0", "60", "0") == "0"
    for g, point in ((1, (60, 0)), (1, (120, 239)), (1, (0, 80)), (1, (179, 160))):
        assert _call(runner, "guide-alpha", str(g), str(point[0]), str(point[1])) == "96"
    assert _call(runner, "guide-alpha", "1", "61", "0") == "0"
    for point in ((45, 60), (134, 60), (45, 179), (134, 179)):
        assert _call(runner, "guide-alpha", "2", str(point[0]), str(point[1])) == "112"
    assert _call(runner, "guide-alpha", "2", "60", "100") == "0"
    assert _call(runner, "guide-alpha", "2", "46", "61") == "0"
    for point in ((90, 10), (10, 120), (3, 4), (4, 233)):
        assert _call(runner, "guide-alpha", "4", str(point[0]), str(point[1])) == "80"
    assert _call(runner, "guide-alpha", "4", "10", "10") == "0"
    assert _call(runner, "guide-alpha", "7", "-1", "0") == "0"
    assert _call(runner, "guide-alpha", "7", "0", "240") == "0"
    # The amber centre frame takes precedence where overlays intersect.
    assert _call(runner, "guide-alpha", "3", "60", "60") == "112"


def test_guide_blending_preserves_bytes_at_zero_and_is_bounded(runner: Path) -> None:
    assert _call(runner, "guide-blend", "1234", "EF19", "0") == str(0x1234)
    assert _call(runner, "guide-blend", "0000", "FFFF", "255") == str(0xFFFF)
    assert _call(runner, "guide-blend", "FFFF", "0000", "255") == "0"
    assert _call(runner, "guide-blend", "FFFF", "0000", "128") == str(0x8410)


def test_pure_settings_menu_has_ledger_pages_and_guide_toggles(runner: Path) -> None:
    assert [_call(runner, "page-rows", str(page), "0") for page in range(3)] == ["5", "6", "4"]
    assert _call(runner, "page-rows", "3", "0") == "1"
    assert _call(runner, "page-rows", "1", "9") == "15"
    assert _call(runner, "page-rows", "4", "0") == "0"
    assert [_call(runner, "is-stored", str(row), "3") for row in (4, 5, 7, 8)] == [
        "no", "yes", "yes", "no"
    ]
    assert _call(runner, "is-stored", "5", "0") == "no"
    assert [_call(runner, "toggle-guide", "0", str(row)) for row in (0, 1, 2)] == ["1", "2", "4"]
    assert [_call(runner, "toggle-guide", "7", str(row)) for row in (0, 1, 2)] == ["6", "5", "3"]
    assert _call(runner, "toggle-guide", "7", "3") == "7"
    assert _call(runner, "toggle-guide", "255", "0") == "6"


def test_generic_bsp_orientation_is_only_a_controller_transform_and_defaults_portrait() -> None:
    header = (ROOT / "components/bsp/include/bsp_display.h").read_text(encoding="utf-8")
    assert "BSP_DISPLAY_PORTRAIT = 0" in header and "BSP_DISPLAY_LANDSCAPE" in header
    assert "bsp_display_set_orientation" in header
    source = (ROOT / "components/bsp/src/bsp_display.c").read_text(encoding="utf-8")
    init = _body(source, "esp_err_t bsp_display_init(")
    assert "s_orientation = BSP_DISPLAY_PORTRAIT;" in init
    fn = _body(source, "esp_err_t bsp_display_set_orientation(")
    assert "orientation == BSP_DISPLAY_LANDSCAPE" in fn
    assert "esp_lcd_panel_swap_xy(s_panel, landscape)" in fn
    assert "esp_lcd_panel_mirror(s_panel, false, landscape)" in fn
    assert fn.index("swap_xy") < fn.index("esp_lcd_panel_mirror")
    for forbidden in ("malloc", "heap_caps", "render_panel", "spi_bus", "esp_lcd_new_panel"):
        assert forbidden not in fn


def test_wire_bands_stay_fixed_and_guides_are_non_destructive() -> None:
    back = _source("app_backscreen.c")
    frame = _body(back, "static void on_frame(")
    assert "h->w != RENDER_VIEW_W" in frame and "h->y0" in frame and "h->rows" in frame
    assert "render_panel_push_view(frame->payload, (int)y0, (int)rows)" in frame
    assert "render_panel_push_scratch_rect(0, (int)(y0 + dy), RENDER_VIEW_W, (int)n)" in frame
    assert "frame->payload[" not in frame
    assert "s_confirm_open || s_settings_open || s_toast_until_ms != 0u || s_sleeping" in frame
    assert "app_guides_pixel_alpha(guides, x, fy)" in frame
    assert "app_guides_blend_rgb565" in frame


def test_authenticated_preferences_snapshot_persistence_and_guide_commands() -> None:
    back = _source("app_backscreen.c")
    send = _body(back, "static void prefs_send_locked(")
    assert "if (!s_web_session)" in send
    assert "if (!s_prefs_pending) return;" in send
    assert r'{\"t\":\"lut\",\"a\":\"prefs\",\"g\":%u,\"or\":0}' in send
    assert "s_prefs_pending = false" in send and "lut_send(" in send
    assert "(unsigned)s_guides" in send and "s_orientation" not in send
    notify = _body(back, "static void prefs_notify_web(")
    assert "xSemaphoreTake(s_settings_notify_lock" in notify
    assert "s_prefs_pending = true" in notify and "prefs_send_locked()" in notify
    retry = _body(back, "static void prefs_notify_retry(")
    assert "prefs_send_locked()" in retry
    connect = _body(back, "static void on_connect(")
    assert "s_web_session = true" in connect and "s_prefs_pending = true" in connect
    assert "prefs_send_locked()" in connect
    guides = _body(back, 'if (strcmp(action->valuestring, "guides") == 0)')
    assert "cJSON_IsNumber(item)" in guides and "app_prefs_decode_int(item->valuedouble, 0, (int)APP_GUIDE_MASK" in guides
    assert guides.index("settings_save_prefs(s_guides)") < guides.index("prefs_notify_web()")
    load = _body(back, "static void settings_load_prefs(")
    assert load.count("nvs_get_u8") == 1
    assert "nvs_get_u8(h, PREFS_KEY_GUIDES" in load and "orient" not in load.lower()
    save = _body(back, "static bool settings_save_prefs(")
    assert save.count("nvs_set_u8") == 1
    assert save.index("nvs_set_u8(h, PREFS_KEY_GUIDES") < save.index("nvs_commit(h)")
    assert "orient" not in save.lower()
    assert "PREFS_KEY_ORIENT" not in back and "nvs_erase" not in back


def test_firmware_is_fixed_portrait_and_legacy_orientation_cannot_rotate(runner: Path) -> None:
    """Legacy NVS orient=1 and state or=1 have no path into the display hardware."""
    back = _source("app_backscreen.c")
    for path in sorted((ROOT / "main").glob("*.[ch]")):
        source = path.read_text(encoding="utf-8")
        assert "orientation" not in source.lower(), path.name
        assert "BSP_DISPLAY_LANDSCAPE" not in source, path.name
        assert "BSP_DISPLAY_PORTRAIT" not in source, path.name
    assert "s_guides" in back and "render_panel_init()" in back
    start = _body(back, "esp_err_t app_backscreen_start(")
    assert start.index("settings_load_prefs()") < start.index("render_panel_init()")
    state = back[back.index('cJSON *guide_item'):back.index("static bool send_lut_action")]
    assert 'cJSON_GetObjectItemCaseSensitive(root, "or")' not in state
    assert "orient_item" not in state
    assert "app_prefs_decode_int(guide_item->valuedouble, 0, (int)APP_GUIDE_MASK" in state
    assert "if (prefs_changed) prefs_notify_web()" in state
    assert "if (prefs_changed && !settings_save_prefs(s_guides))" in state
    # The removed host rotation commands must not linger as an alternate path.
    for args in (("orientation-value", "1"), ("map", "1", "0", "20")):
        result = subprocess.run([str(runner), *args], capture_output=True, text=True, check=False)
        assert result.returncode == 2, result.stdout + result.stderr


def test_guides_menu_repaints_saves_and_broadcasts_while_root_navigation_and_sound_do_not_close() -> None:
    back = _source("app_backscreen.c")
    buttons = _body(back, "void app_backscreen_on_button")
    assert "} else if (row == APP_SETTINGS_ROOT_SOUND) {" in buttons
    assert "else if (page == APP_SETTINGS_PAGE_GUIDES)" in buttons
    block = buttons[buttons.index("else if (page == APP_SETTINGS_PAGE_GUIDES)"):]
    block = block[:block.index("else if (page == APP_SETTINGS_PAGE_SYSTEM)")]
    assert "s_guides ^= bit" in block and "settings_save_prefs(s_guides)" in block
    assert "changed_prefs = true" in block
    assert "if (changed_prefs) prefs_notify_web()" in buttons
    assert "if (close) settings_close_locked()" in buttons
    assert "else if (!(page == APP_SETTINGS_PAGE_ROOT && row == APP_SETTINGS_ROOT_SOUND))" in buttons
    assert "settings_draw_locked()" in block or "settings_draw_locked();" in buttons
