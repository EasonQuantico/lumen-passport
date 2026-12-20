#!/usr/bin/env bash
set -euo pipefail

mode="${1:---all}"
repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"

usage() {
    echo "Usage: $0 [--all|--static|--firmware]" >&2
}

# One interpreter for every Python step. ESP-IDF/Git Bash images ship `python3`, a plain
# Windows box usually only has `python`, and the Windows Store alias for `python3` exists
# but exits non-zero (status 49), so probe by *running* the interpreter instead of trusting
# `command -v`.
PYTHON=""
for candidate in python3 python; do
    if command -v "${candidate}" >/dev/null 2>&1 &&
        "${candidate}" -c 'import sys; sys.exit(0)' >/dev/null 2>&1; then
        PYTHON="${candidate}"
        break
    fi
done

require_python() {
    if [[ -z "${PYTHON}" ]]; then
        echo "ERROR: no working Python interpreter found (tried python3, python)." >&2
        return 1
    fi
}

run_static_checks() {
    local actionlint_bin
    local test_dir

    require_python
    "${PYTHON}" tools/check_repo.py

    # actionlint ships Linux/macOS binaries only. Windows contributors can still run every
    # other static check, so skip the workflow lint with a printed reason instead of failing
    # the whole gate; CI (.github/workflows) runs the real lint on ubuntu-latest.
    case "$(uname -s)" in
        MINGW* | MSYS* | CYGWIN*)
            echo "SKIP: actionlint has no Windows build; workflow lint runs in CI (ubuntu-latest)"
            ;;
        *)
            actionlint_bin="${ACTIONLINT_BIN:-}"
            if [[ -z "${actionlint_bin}" ]]; then
                actionlint_bin="$(command -v actionlint || true)"
            fi
            if [[ -z "${actionlint_bin}" || ! -x "${actionlint_bin}" ]]; then
                actionlint_bin="$(./tools/install-actionlint.sh)"
            fi
            "${actionlint_bin}" -color .github/workflows/*.yml
            ;;
    esac

    test_dir="$(mktemp -d /tmp/ai-passport-host-tests.XXXXXX)"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Imain \
        tests/test_key_guard.c -o "${test_dir}/test_key_guard"
    "${test_dir}/test_key_guard"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Icomponents/bsp/src \
        tests/test_bsp_display_rounding.c components/bsp/src/bsp_display_rounding.c \
        -o "${test_dir}/test_bsp_display_rounding"
    "${test_dir}/test_bsp_display_rounding"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Icomponents/bsp/src \
        tests/test_bsp_es8311_sleep_check.c components/bsp/src/bsp_es8311_sleep_check.c \
        -o "${test_dir}/test_bsp_es8311_sleep_check"
    "${test_dir}/test_bsp_es8311_sleep_check"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror \
        -Itests/battery_stubs -Itests/bsp_stubs -Icomponents/bsp/include \
        tests/test_bsp_battery.c -o "${test_dir}/test_bsp_battery"
    "${test_dir}/test_bsp_battery"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror \
        -Itests/bsp_stubs -Icomponents/bsp/include \
        tests/test_bsp_button.c -o "${test_dir}/test_bsp_button"
    "${test_dir}/test_bsp_button"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror \
        -Itests/bsp_stubs -Icomponents/bsp/include \
        tests/test_bsp_lvgl_init.c components/bsp/src/bsp_display_rounding.c \
        -o "${test_dir}/test_bsp_lvgl_init"
    "${test_dir}/test_bsp_lvgl_init"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror \
        -Itests/audio_stubs -Icomponents/bsp/include -Icomponents/bsp/src \
        tests/test_bsp_audio_recovery.c components/bsp/src/bsp_es8311_sleep_check.c \
        -o "${test_dir}/test_bsp_audio_recovery"
    "${test_dir}/test_bsp_audio_recovery"
    PYTHONDONTWRITEBYTECODE=1 "${PYTHON}" tests/test_battery_profile.py
    PYTHONDONTWRITEBYTECODE=1 "${PYTHON}" tests/test_deep_sleep_contract.py
    PYTHONDONTWRITEBYTECODE=1 "${PYTHON}" tests/test_key_wake_contract.py
    PYTHONDONTWRITEBYTECODE=1 "${PYTHON}" tests/test_check_repo.py
    PYTHONDONTWRITEBYTECODE=1 "${PYTHON}" tests/test_verify_firmware.py
    PYTHONDONTWRITEBYTECODE=1 "${PYTHON}" tests/test_archive_firmware.py
    PYTHONDONTWRITEBYTECODE=1 "${PYTHON}" tests/test_install_passport_skills.py

    # Wire-protocol and backscreen host suites (pytest). Additive to the C checks above:
    # protocol/tests covers the schema/codec/fixture drift, tests/backscreen compiles the
    # pure-logic firmware sources (link_proto, render, power_guard) with the host compiler
    # and checks the web console's encoder. Runs under whichever interpreter this machine
    # has: ESP-IDF/Git Bash images ship `python3`, a plain Windows box usually only `python`.
    local py
    local candidate
    local have_python
    py=""
    have_python=""
    for candidate in python3 python; do
        if ! command -v "${candidate}" >/dev/null 2>&1; then
            continue
        fi
        # Remember the interpreter even if pytest is missing, so the skip message says why.
        have_python="${candidate}"
        # A Windows "app execution alias" for python3 exists but exits non-zero, so probe
        # pytest itself instead of trusting `command -v`.
        if "${candidate}" -m pytest --version >/dev/null 2>&1; then
            py="${candidate}"
            break
        fi
    done
    if [[ -z "${py}" ]]; then
        if [[ -z "${have_python}" ]]; then
            echo "SKIP: no python interpreter found; pytest suites (protocol/tests, tests/backscreen) not run"
        else
            echo "SKIP: pytest is not installed for ${have_python}; pytest suites (protocol/tests, tests/backscreen) not run"
        fi
    else
        # Two invocations on purpose: one pytest call over both paths resolves rootdir to
        # protocol/ (its pytest.ini sits inside the first argument) and then labels the
        # backscreen node IDs with a "protocol\" prefix. Separate calls keep each count clear.
        PYTHONDONTWRITEBYTECODE=1 "${py}" -m pytest protocol/tests \
            -q -p no:cacheprovider -o addopts=
        PYTHONDONTWRITEBYTECODE=1 "${py}" -m pytest tests/backscreen \
            -q -p no:cacheprovider -o addopts=
    fi

    rm -rf "${test_dir}"
    echo "Host tests: PASS"
}

run_firmware_checks() (
    local validation_build_dir

    if ! command -v idf.py >/dev/null 2>&1; then
        echo "ERROR: idf.py is not available; activate ESP-IDF 5.5.3 first." >&2
        return 1
    fi

    validation_build_dir="$(mktemp -d /tmp/ai-passport-firmware.XXXXXX)"
    trap 'case "${validation_build_dir}" in /tmp/ai-passport-firmware.*) rm -rf -- "${validation_build_dir}" ;; esac' EXIT

    require_python
    SDKCONFIG_DEFAULTS="${repo_root}/sdkconfig.defaults" \
        idf.py -B "${validation_build_dir}" \
        -D "SDKCONFIG=${validation_build_dir}/sdkconfig" build
    idf.py -B "${validation_build_dir}" merge-bin \
        -o "${validation_build_dir}/FoloToy-AI-Passport-full.bin"
    "${PYTHON}" tools/verify_firmware.py "${validation_build_dir}"
    PYTHONDONTWRITEBYTECODE=1 "${PYTHON}" tools/archive_firmware.py create \
        "${validation_build_dir}" --archive-root "${repo_root}/build/firmware"
    mkdir -p "${repo_root}/build"
    install -m 0644 \
        "${validation_build_dir}/FoloToy-AI-Passport-full.bin" \
        "${repo_root}/build/FoloToy-AI-Passport-full.bin"
    echo "Firmware build: PASS"
)

cd "${repo_root}"
case "${mode}" in
    --all)
        run_static_checks
        run_firmware_checks
        ;;
    --static)
        run_static_checks
        ;;
    --firmware)
        run_firmware_checks
        ;;
    *)
        usage
        exit 2
        ;;
esac
