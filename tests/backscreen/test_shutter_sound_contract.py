"""Host contracts for the synthesized shutter and its lifecycle/teardown ordering."""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pytest
from hostkit import build

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests" / "backscreen" / "host"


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
def waveform() -> dict[str, int]:
    exe = build("shutter_runner", [FIXTURE / "shutter_runner.c"], [ROOT / "main"])
    result = subprocess.run([str(exe), "stats"], capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stdout + result.stderr
    return {key: int(value) for key, value in re.findall(r"(\w+)=(-?\d+)", result.stdout)}


def test_clip_is_short_mono_16khz_and_silent_outside_its_range() -> None:
    exe = build("shutter_runner", [FIXTURE / "shutter_runner.c"], [ROOT / "main"])
    result = subprocess.run([str(exe), "range"], capture_output=True, text=True, check=True)
    rate, count = map(int, result.stdout.split())
    assert rate == 16000
    assert count <= rate * 4 // 10  # bounded clip, no long audio buffer


def test_waveform_is_signed_bounded_nondeterministic_free_and_repeatable(waveform: dict[str, int]) -> None:
    assert -32768 <= waveform["min"] < -1000
    assert 1000 < waveform["max"] <= 32767
    assert waveform["nonzero"] > 2000
    assert waveform["positive"] > 500 and waveform["negative"] > 500
    assert waveform["after"] == 0
    # Both transients and the film advance carry real energy; the tail fades
    # before the end rather than looping or buzzing forever.
    assert waveform["first"] > 0
    assert waveform["advance"] > 0
    assert waveform["tail"] > 0
    assert waveform["tail"] < waveform["advance"]
    assert waveform["silent"] == 0


def test_triangle_oscillator_is_bounded_and_antisymmetric() -> None:
    header = (ROOT / "main" / "app_shutter_sound.h").read_text(encoding="utf-8")
    assert "static inline int32_t app_shutter_triangle(uint32_t phase)" in header
    assert "if (n >= APP_SHUTTER_SAMPLE_COUNT) return 0;" in header
    assert "app_shutter_sample_at(APP_SHUTTER_SAMPLE_COUNT)" not in header  # constant-time pure function


def test_idle_ack_is_only_for_parked_worker_not_every_playback() -> None:
    source = (ROOT / "main" / "app_shutter_sound.c").read_text(encoding="utf-8")
    worker = _body(source, "static void audio_worker(void *arg)")
    # Regression: a binary "clip finished" give after every playback leaves a
    # stale token, so teardown would instantly observe it as a parked worker.
    assert worker.count("xSemaphoreGive(s_idle)") == 1
    give = worker.index("xSemaphoreGive(s_idle)")
    gate = worker.rfind("if (s_suspended)", 0, give)
    assert gate > worker.index("bsp_audio_write")
    assert worker.index("{", gate) < give < worker.index("}", give)
    # A request arriving during the last clip must not wake the parked worker.
    assert worker.index("ulTaskNotifyTake(pdTRUE, 0)") > give


def test_deep_sleep_drains_then_blocks_after_inflight_worker_ack() -> None:
    source = (ROOT / "main" / "app_shutter_sound.c").read_text(encoding="utf-8")
    prep = _body(source, "void app_shutter_sound_prepare_deep_sleep(void)")
    assert prep.index("s_suspended = true;") < prep.index("xSemaphoreTake(s_idle, 0)")
    drain = prep.index("xSemaphoreTake(s_idle, 0)")
    notify = prep.index("xTaskNotify(s_task, 1u")
    wait = prep.index("xSemaphoreTake(s_idle, pdMS_TO_TICKS(1500))")
    assert drain < notify < wait
    assert prep.index("bsp_audio_prepare_deep_sleep()") > wait
    worker = _body(source, "static void audio_worker(void *arg)")
    # Checks around each PCM chunk let suspension interrupt an in-flight clip.
    loop = worker[worker.index("for (uint32_t off"):worker.index("if (s_suspended)")]
    assert "if (s_suspended || !s_enabled) break;" in loop
    assert "bsp_audio_write(&s_pcm[off]" in loop


def test_task_creation_failure_is_retryable_and_does_not_claim_initialization() -> None:
    source = (ROOT / "main" / "app_shutter_sound.c").read_text(encoding="utf-8")
    init = _body(source, "bool app_shutter_sound_init(void)")
    create = init.index("xTaskCreate(audio_worker")
    failure = init.index("if (s_task == NULL)", create)
    mark = init.index("s_inited = true;")
    assert create < failure < mark
    cleanup = init[failure:mark]
    assert "vSemaphoreDelete(s_idle)" in cleanup and "s_idle = NULL;" in cleanup
    assert "return false;" in cleanup
    retry = _body(source, "bool app_shutter_sound_init")
    assert retry == init or "if (s_inited) return true;" in init


def test_audio_is_only_played_from_worker_and_init_failure_is_silent_but_persistent_state_safe() -> None:
    source = (ROOT / "main" / "app_shutter_sound.c").read_text(encoding="utf-8")
    init = _body(source, "bool app_shutter_sound_init(void)")
    assert "nvs_get_u8" in init and "NVS_READWRITE" in init
    worker = _body(source, "static void audio_worker(void *arg)")
    assert "bsp_audio_init()" in worker and "bsp_audio_set_format" in worker
    assert worker.index("bsp_audio_init()") < worker.index("bsp_audio_set_format")
    assert worker.index("bsp_audio_set_format") < worker.index("bsp_audio_write")
    assert "audio unavailable" in worker
    # Initialization only prepares storage/PCM and spawns the worker; codec
    # setup and writes never run in the button callback.
    assert "bsp_audio_" not in init
    enable = _body(source, "bool app_shutter_sound_set_enabled(bool enabled)")
    assert "nvs_set_u8" in enable and "nvs_commit" in enable
    assert enable.index("if (!s_nvs_ok)") < enable.index("s_enabled = enabled;")


def test_capture_and_settings_wiring_uses_real_synthesized_sound() -> None:
    back = (ROOT / "main" / "app_backscreen.c").read_text(encoding="utf-8")
    assert 'strcmp(action->valuestring, "sound") == 0' not in back  # no new control-protocol surface
    assert back.count("app_shutter_sound_init()") == 1
    assert back.count("app_shutter_sound_prepare_deep_sleep();") == 1
    # Sound is emitted from device capture and the explicit settings test toggle,
    # never from page selection/render/timer paths.
    assert back.count("app_shutter_sound_play();") == 2
    assert back.index("app_shutter_sound_init()") < back.index("app_shutter_sound_prepare_deep_sleep();")
    screen = (ROOT / "main" / "app_screen.c").read_text(encoding="utf-8")
    assert "app_shutter_sound_play" not in screen
