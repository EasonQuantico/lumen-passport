"""Host tests for the hardware-settings browser, ticker and LUT wire contract."""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pytest
from hostkit import build

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests" / "backscreen" / "host"
STUB = ROOT / "tests" / "backscreen" / "stub"


def _source(name: str) -> str:
    return (ROOT / "main" / name).read_text(encoding="utf-8")


def _body(source: str, signature: str) -> str:
    start = source.index(signature)
    while True:
        opening = source.index("{", start + len(signature))
        declaration_end = source.find(";", start + len(signature), opening)
        if declaration_end < 0:
            break
        start = source.index(signature, declaration_end + 1)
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


def _number(runner: Path, *args: str) -> int:
    value = _call(runner, *args)
    assert re.fullmatch(r"-?\d+", value), value
    return int(value)


def test_empty_and_wrapping_selection(runner: Path) -> None:
    assert _number(runner, "move", "-1", "-1", "0") == -1
    assert _number(runner, "move", "1", "-1", "0") == -1
    assert _number(runner, "move", "0", "-1", "12") == 11
    assert _number(runner, "move", "11", "1", "12") == 0
    assert _number(runner, "move", "5", "-1", "12") == 4
    assert _number(runner, "move", "5", "1", "12") == 6
    assert _number(runner, "move", "5", "-1", "1") == 0
    assert _number(runner, "move", "5", "1", "1") == 0


def test_down_reaches_every_row_with_automatic_paging(runner: Path) -> None:
    # Forty stored records must all be reachable, not only the first six.
    count = 40
    selected = 0
    first = 0
    seen = set()
    for _ in range(count):
        first = _number(runner, "first", str(selected), str(first), str(count))
        row = selected - first
        assert 0 <= row < 6
        assert first <= selected < first + 6
        seen.add(selected)
        selected = _number(runner, "move", str(selected), "1", str(count))
    assert seen == set(range(count))
    assert selected == 0
    assert first == 40 - 6


def test_up_moves_selection_back_and_pages_in(runner: Path) -> None:
    count, selected, first = 20, 19, 14
    visited = []
    for _ in range(count):
        first = _number(runner, "first", str(selected), str(first), str(count))
        assert 0 <= selected - first < 6
        assert 0 <= first <= count - 6
        visited.append(selected)
        selected = _number(runner, "move", str(selected), "-1", str(count))
    assert visited == list(reversed(range(count)))
    assert selected == count - 1
    assert first == 0


def test_short_lists_never_scroll_away_or_index_beyond_end(runner: Path) -> None:
    for count in range(0, 7):
        for selected in range(0, count):
            assert _number(runner, "first", str(selected), "0", str(count)) == 0
    for selected, first, count in [(0, 10, 20), (3, 2, 5), (-1, -1, 0), (99, 99, 20)]:
        got = _number(runner, "first", str(selected), str(first), str(count))
        assert 0 <= got <= max(0, count - 6)
        if count:
            bounded = min(max(selected, 0), count - 1)
            assert got <= bounded < got + 6


def test_fitting_names_never_move(runner: Path) -> None:
    assert _number(runner, "marquee", "120", "120", "0") == 0
    for elapsed in (0, 1, 900, 1000, 2500, 60000, 4294967295):
        assert _number(runner, "marquee", "100", "120", str(elapsed)) == 0
    assert _number(runner, "marquee", "0", "0", "60000") == 0
    assert _number(runner, "marquee", "-1", "0", "60000") == 0


def test_overflow_holds_then_moves_at_bounded_rate(runner: Path) -> None:
    text, avail = 200, 140
    for elapsed in (0, 899, 900, 931):
        assert _number(runner, "marquee", str(text), str(avail), str(elapsed)) == 0
    assert _number(runner, "marquee", str(text), str(avail), "962") == 1
    assert _number(runner, "marquee", str(text), str(avail), "1000") == 3
    assert _number(runner, "marquee", str(text), str(avail), "1125") == 7
    assert _number(runner, "marquee", str(text), str(avail), "1900") == 32


def test_overflow_reveals_tail_then_wraps_and_repeats(runner: Path) -> None:
    text, avail = 200, 140
    cycle = text + 24
    travel_ms = (cycle * 1000 + 31) // 32
    period = 900 + travel_ms
    samples = [_number(runner, "marquee", str(text), str(avail), str(t))
               for t in range(900, period, 125)]
    assert samples[0] == 0
    assert samples == sorted(samples)
    assert max(samples) >= text - avail
    assert max(samples) < cycle
    assert _number(runner, "marquee", str(text), str(avail), str(period - 1)) == (travel_ms - 1) * 32 // 1000
    for t in (0, 899, 900, period - 1, period, period + 1000, period * 2 + 1900,
              period * 100000 + 1900):
        assert (_number(runner, "marquee", str(text), str(avail), str(t))
                == _number(runner, "marquee", str(text), str(avail), str(t % period)))
    samples = [0, 1, 450, 899, 900, 901, 962, 1000, 1125, 1900, 3125, 5000,
               period - 2, period - 1, period, period + 899, period + 900,
               period + 1000, period + 1900, period * 2 - 1]
    for elapsed in samples:
        offset = _number(runner, "marquee", str(text), str(avail), str(elapsed))
        assert 0 <= offset < cycle
    # Overflow timing is in rendered pixels, irrespective of source byte length.
    assert _number(runner, "marquee", "160", "100", "1900") == 32


def test_browser_contract_and_nonblocking_actions() -> None:
    back = _source("app_backscreen.c")
    screen = _source("app_screen.c")
    header = _source("app_screen.h")
    assert "#define APP_SETTINGS_LUT_ROWS 6" in header
    assert "#define APP_SETTINGS_MARQUEE_FPS 8" in header
    assert "#define APP_SETTINGS_MARQUEE_HOLD_MS 900u" in header
    assert "#define APP_SETTINGS_MARQUEE_SPEED_PX_S 32u" in header
    draw = _body(back, "static void settings_draw_locked(void)")
    assert "app_lut_store_count()" in draw
    assert "app_lut_store_list_range" in draw
    assert "app_settings_scroll_first" in draw
    move = _body(back, "static void settings_move_locked(int dir)")
    assert "app_settings_move_index" in move
    assert "settings_draw_locked()" in move
    assert "vTaskDelay" not in move and "esp_wifi_" not in move


def test_delete_confirmation_defaults_to_cancel_and_only_removes_on_confirm() -> None:
    back = _source("app_backscreen.c")
    confirm = _body(back, "static void settings_confirm_open_locked(void)")
    assert "s_settings_delete_confirm = true;" in confirm
    assert "s_settings_delete_choice = 0;" in confirm
    remove = _body(back, "static void settings_delete_selected(void)")
    assert "s_settings_delete_choice != 1u" in remove
    assert "app_lut_store_remove(name)" in remove
    assert "lut_send_del(name, count)" in remove
    assert remove.index("app_lut_store_remove(name)") < remove.index("lut_send_del(name, count)")
    failure = remove[remove.index("} else {"):]
    assert "删除失败，请重试" in failure
    assert "lut_send_del" not in failure
    buttons = _body(back, "void app_backscreen_on_button")
    assert "BSP_BTN_DOUBLE" in buttons
    assert buttons.count("settings_delete_selected();") == 1
    assert buttons.index("if (s_settings_delete_choice == 1u)") < buttons.index(
        "settings_delete_selected();")
    # Hardware deletion returns from the store call before emitting; no wait/Wi-Fi call in it.
    assert "vTaskDelay" not in remove and "wifi_" not in remove and "esp_wifi_" not in remove


def test_rename_protocol_is_authenticated_whitelisted_and_bounded() -> None:
    back = _source("app_backscreen.c")
    link = (ROOT / "components" / "link" / "src" / "link.c").read_text(encoding="utf-8")
    gate = link.index("if (!session_open)")
    allowed = link.index('if (strcmp(type, "lut") == 0 || strcmp(type, "capture") == 0)')
    assert gate < allowed
    assert "cbs.on_ctrl(json, len, s_link.cbs.user)" in link[allowed:allowed + 220]
    ctrl = _body(back, "static void lut_store_ctrl(cJSON *root, const char *action)")
    assert 'strcmp(action, "rename") == 0' in ctrl
    assert "if (!cJSON_IsString(from) || !cJSON_IsString(to))" in ctrl
    assert "if (!lut_name_valid(from->valuestring) || !lut_name_valid(to->valuestring))" in ctrl
    assert "if (s_put.active) lut_put_reset();" in ctrl
    assert "app_lut_store_rename(from->valuestring, to->valuestring)" in ctrl
    assert '\\"a\\":\\"renamed\\",\\"from\\":\\"%s\\",\\"nm\\":\\"%s\\"' in ctrl
    assert '\\"a\\":\\"ok\\",\\"nm\\":\\"%s\\",\\"count\\":%d' in ctrl
    assert 'lut_send_err("name exists")' in ctrl
    assert 'lut_send_err("same name")' in ctrl
    assert "settings_store_changed();" in ctrl
    dispatcher = _body(back, "static void on_ctrl(")
    assert 'strcmp(action->valuestring, "rename") == 0' in dispatcher
    for action in ("put", "list", "get", "del", "rename"):
        assert f'strcmp(action->valuestring, "{action}")' in dispatcher
    # All control replies are bounded before reaching the existing transport API.
    send = _body(back, "static bool lut_send(const char *fmt, ...)")
    assert "char buf[1024]" in send
    assert "link_send_text(buf, (size_t)n)" in send
    assert "if (err != ESP_OK)" in send and "return true;" in send
    valid = _body(back, "static bool lut_name_valid(const char *s)")
    assert "if (n == 0u || n > LUT_NAME_MAX)" in valid
    for rejection in ("*p < 0x20u", "*p == 0x7Fu", "*p == '\"'", "*p == '\\\\'", "*p == '|'"):
        assert rejection in valid, rejection


def test_settings_events_are_deduplicated_retried_and_session_aware() -> None:
    back = _source("app_backscreen.c")
    send = _body(back, "static void settings_send_locked(bool open)")
    assert "if (!s_web_session)" in send
    assert "if (open == s_settings_web_open)" in send
    assert '\\"a\\":\\"settings\\",\\"open\\":%s' in send
    assert "if (lut_send(\"%s\", msg))" in send
    assert "s_settings_web_open = open;" in send
    notify = _body(back, "static void settings_notify_web(bool open)")
    assert "s_settings_web_want = open;" in notify
    retry = _body(back, "static void settings_notify_retry(void)")
    assert "settings_send_locked(s_settings_web_want)" in retry
    connect = _body(back, "static void on_connect(void *user)")
    assert "s_web_session = true;" in connect
    assert connect.index("s_web_session = true;") < connect.index("settings_notify_retry()")
    disconnect = _body(back, "static void on_disconnect(void *user)")
    assert "s_web_session = false;" in disconnect
    assert "s_settings_web_open = false;" in disconnect
    tick = _body(back, "static void tick_cb(void *arg)")
    assert "settings_notify_retry()" in tick
    buttons = _body(back, "void app_backscreen_on_button")
    assert "settings_notify_web(true);" in buttons and "settings_notify_web(false);" in buttons
    sleep = _body(back, "void app_backscreen_sleep_now(void)")
    assert "settings_notify_web(false);" in sleep


def test_marquee_is_row_local_and_stops_only_outside_screen_lock() -> None:
    back = _source("app_backscreen.c")
    screen = _source("app_screen.c")
    sync = _body(back, "static void settings_marquee_sync_locked(void)")
    assert "s_marquee_name_px > s_marquee_avail_px" in sync
    assert "!s_settings_delete_confirm" in sync
    assert "esp_timer_start_periodic(s_settings_anim, 1000000u / APP_SETTINGS_MARQUEE_FPS)" in sync
    # esp_timer_stop may wait for a callback which is taking the screen lock.
    assert "esp_timer_stop(" not in sync
    stop = _body(back, "static void settings_marquee_stop(void)")
    assert "esp_timer_is_active(s_settings_anim)" in stop
    assert "(void)esp_timer_stop(s_settings_anim);" in stop
    anim = _body(back, "static void settings_anim_cb(void *arg)")
    assert "if (s_sleeping) return;" in anim
    assert "!s_settings_open || s_settings_page != APP_SETTINGS_PAGE_FILTERS ||" in anim
    assert "s_settings_delete_confirm || s_marquee_name_px <= s_marquee_avail_px" in anim
    assert "s_marquee_name_px <= s_marquee_avail_px" in anim
    assert "if (off != s_marquee_last_offset)" in anim
    assert "app_settings_marquee_offset" in anim
    assert "app_screen_redraw_settings_lut(&view)" in anim
    assert "app_screen_show_settings(" not in anim
    assert "metas[row] = s_marquee_meta;" in anim
    close = _body(back, "static void settings_close_locked(void)")
    assert "s_settings_open = false;" in close
    assert "esp_timer_stop(" not in close
    buttons = _body(back, "void app_backscreen_on_button(bsp_btn_t btn, bsp_btn_ev_t ev)")
    ok = buttons.index("settings_close_locked();")
    assert ok < buttons.index("screen_unlock();", ok) < buttons.index("settings_marquee_stop();", ok)
    sleep = _body(back, "void app_backscreen_sleep_now(void)")
    assert "settings_marquee_stop();" in sleep
    assert "esp_timer_stop(s_settings_anim)" not in sleep
    paint = _body(screen, "static void settings_lut_row_paint(")
    assert "render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, BAND_ROWS, bg)" in paint
    assert "const int guard = suffix_x - 2;" in paint
    assert "render_panel_push_scratch(y, BAND_ROWS)" in paint
    partial = _body(screen, "void app_screen_redraw_settings_lut(")
    assert "view->lut_delete_confirm" in partial
    assert "row >= APP_SETTINGS_LUT_ROWS || row >= view->lut_shown" in partial
    assert "settings_lut_row_paint(row," in partial
    assert "app_screen_show_settings(" not in partial
    width = _body(screen, "int app_screen_settings_lut_name_width(const char *name)")
    assert "render_text_utf8_width(shown, 1)" in width
    assert "settings_name_escape(name, shown, sizeof(shown))" in width
    assert "settings_name_escape(meta->name, name, sizeof(name))" in paint
    assert "render_text_utf8_width(prefix, 1)" in _body(
        screen, "int app_screen_settings_lut_name_avail(int record_no, unsigned grid)")


def test_five_read_only_builtin_film_stocks_precede_sound_and_stored_luts() -> None:
    header = _source("app_screen.h")
    for row in (
        '{"原片", 0u}', '{"烟燧", 33u}', '{"暖砂", 17u}',
        '{"青岚", 17u}', '{"银盐", 17u}',
    ):
        assert row in header
    assert "APP_SETTINGS_BUILTIN_ROWS 5" in header
    assert "APP_SETTINGS_ROOT_SOUND 2" in header
    assert "APP_SETTINGS_STORED_BASE APP_SETTINGS_BUILTIN_ROWS" in header
    back = _source("app_backscreen.c")
    draw = _body(back, "static void settings_draw_locked(void)")
    # Built-in names/grids come from the single table, not a second copy.
    assert "app_settings_builtin_at(r)" in draw
    assert "b->name" in draw and "b->grid" in draw
    screen = _source("app_screen.c")
    assert "快门声音" in screen
    assert "view->shutter_sound_on" in screen
    assert "app_shutter_sound_enabled()" in draw
    # Built-ins are rendered from the constant table, never uploaded to NVS.
    assert "app_lut_store_write" not in draw and "app_lut_store_put" not in draw
    confirm = _body(back, "static void settings_confirm_open_locked(void)")
    assert "app_settings_row_is_stored(s_settings_lut_selected, count)" in confirm
    assert "app_lut_store_remove" not in confirm


def test_sound_row_toggles_and_tries_persisted_default_on_without_leaving_settings() -> None:
    back = _source("app_backscreen.c")
    buttons = _body(back, "void app_backscreen_on_button")
    assert "else if (row == APP_SETTINGS_ROOT_SOUND)" in buttons
    toggle = buttons.index("const bool enabled = app_shutter_sound_set_enabled(!app_shutter_sound_enabled())")
    play_line = "if (enabled && app_shutter_sound_enabled()) app_shutter_sound_play();"
    close = buttons.index(play_line, toggle) + len(play_line)
    branch = buttons[toggle:close]
    assert "app_shutter_sound_set_enabled(!app_shutter_sound_enabled())" in branch
    assert 'enabled ? "" : "音效保存失败"' in buttons[toggle:close]
    assert "settings_draw_locked();" in branch
    assert "app_screen_show_settings(" not in branch
    assert "settings_notify_web" not in branch  # toggling does not close settings
    assert play_line in branch
    # Persisted writes happen after releasing the screen lock; play follows the locked repaint.
    assert buttons.rfind("screen_unlock();", 0, toggle) > buttons.rfind("screen_lock();", 0, toggle)
    assert branch.index("app_shutter_sound_set_enabled") < branch.index("screen_lock();") < branch.index(play_line)
    assert branch.index("screen_lock();") < branch.index("screen_unlock();") < branch.index(play_line)
    # The ROOT sound row must not fall into the back/close branch.
    assert "} else if (row == APP_SETTINGS_ROOT_SOUND) {" in buttons
    # A failed NVS commit leaves the visible switch unchanged and emits no clip.
    source = (ROOT / "main" / "app_shutter_sound.c").read_text(encoding="utf-8")
    persist = _body(source, "bool app_shutter_sound_set_enabled(bool enabled)")
    assert persist.index("nvs_commit") < persist.index("s_enabled = enabled;")
    assert "return false;" in persist[persist.index("if (err != ESP_OK)"):persist.index("s_enabled = enabled;")]


def test_capture_plays_only_after_control_was_sent_and_stop_parks_audio_before_link() -> None:
    back = _source("app_backscreen.c")
    buttons = _body(back, "void app_backscreen_on_button")
    search = buttons.index("if (!send_capture_action())")
    play = buttons.index("app_shutter_sound_play();", search)
    assert search < play
    assert "break;" in buttons[search:play]
    assert "bsp_audio_" not in buttons  # callbacks only enqueue; codec stays in worker
    sleep = _body(back, "void app_backscreen_sleep_now(void)")
    assert sleep.index("settings_notify_web(false);") < sleep.index("app_shutter_sound_prepare_deep_sleep();")
    assert sleep.index("app_shutter_sound_prepare_deep_sleep();") < sleep.index("link_stop();")
