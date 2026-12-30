#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Comprehensive MTT S30 Arch release verification gate (Tier 1 Desktop/E2E + optional Tier 2 Standard Smoke).
#
# Run after building or installing mtgpu-s30-dkms / mtgpu-s30-userland:
#   ./maintenance/tests/verify-release.sh [--guard-dir <dir>] [--isolated] [--skip-dkms] [--skip-browser] [--with-standard-smoke]
#
# Options:
#   --guard-dir <dir>       Test newly built guard .so dir OR unpacked package root (<dir>/usr/lib/...) BEFORE install
#   --isolated              Run Wayland/Chrome/Electron gates inside a private virtual KWin compositor (virtual.sh)
#   --skip-dkms             Skip DKMS userspace unit tests
#   --skip-browser          Skip Chrome / Electron desktop E2E tests (e.g. headless SSH)
#   --with-standard-smoke   Also run Tier 2 isolated upstream smoke suite (maintenance/standard-tests/run.py smoke)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
GUARD_DIR=""
ISOLATED=0
SKIP_DKMS=0
SKIP_BROWSER=0
WITH_STANDARD_SMOKE=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --guard-dir) GUARD_DIR="$2"; shift 2 ;;
        --isolated) ISOLATED=1; shift ;;
        --skip-dkms) SKIP_DKMS=1; shift ;;
        --skip-browser) SKIP_BROWSER=1; shift ;;
        --with-standard-smoke) WITH_STANDARD_SMOKE=1; shift ;;
        -h|--help)
            sed -n '2,14p' "$0"
            exit 0
            ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

TMP_WORK="$(mktemp -d /tmp/mtgpu-verify-release.XXXXXX)"
trap 'rm -rf "$TMP_WORK"' EXIT

# Auto-detect Wayland socket if running from SSH/non-GUI shell
if [[ -z "${WAYLAND_DISPLAY:-}" && -S "/run/user/$(id -u)/wayland-0" ]]; then
    export WAYLAND_DISPLAY="wayland-0"
    export XDG_RUNTIME_DIR="/run/user/$(id -u)"
elif [[ -z "${WAYLAND_DISPLAY:-}" && -S "/run/user/$(id -u)/wayland-1" ]]; then
    export WAYLAND_DISPLAY="wayland-1"
    export XDG_RUNTIME_DIR="/run/user/$(id -u)"
fi

STAGED_MUSA_DIR=""
if [[ -n "$GUARD_DIR" ]]; then
    GUARD_DIR="$(cd "$GUARD_DIR" && pwd)"
    EGL_SO_DIR="$GUARD_DIR"
    VA_SO_PATH="$GUARD_DIR/mtgpu_drv_video.so"
    WSI_LIB_DIR=""
    VK_SO_PATH="$GUARD_DIR/libVK_MT_guard.so"

    if [[ -d "$GUARD_DIR/usr/lib/mthreads/egl" ]]; then
        EGL_SO_DIR="$GUARD_DIR/usr/lib/mthreads/egl"
        VA_SO_PATH="$GUARD_DIR/usr/lib/dri/mtgpu_drv_video.so"
        VK_SO_PATH="$GUARD_DIR/usr/lib/mthreads/egl/libVK_MT_guard.so"
        if [[ -f "$GUARD_DIR/usr/lib/libmtgpu_wsi_dmabuf.so" ]]; then
            WSI_LIB_DIR="$TMP_WORK/wsi-lib"
            mkdir -p "$WSI_LIB_DIR"
            ln -s "$GUARD_DIR/usr/lib/libmtgpu_wsi_dmabuf.so" "$WSI_LIB_DIR/libmtgpu_wsi_dmabuf.so"
            for f in "$GUARD_DIR"/usr/lib/libmusa_mesa_wsi.so*; do
                [[ -e "$f" || -L "$f" ]] && cp -P "$f" "$WSI_LIB_DIR/"
            done
        fi
        if [[ -f "$GUARD_DIR/etc/musa.ini" ]]; then
            STAGED_MUSA_DIR="$GUARD_DIR/etc"
        fi
    fi

    # Stage GLVND EGL vendor dir (00_mtgpu -> 10_nvidia -> 40_mtt_mesa -> 50_mesa)
    mkdir -p "$TMP_WORK/egl_vendor.d"
    cat > "$TMP_WORK/egl_vendor.d/00_mtgpu.json" <<EOF
{"file_format_version":"1.0.0","ICD":{"library_path":"$EGL_SO_DIR/libEGL_mtgpu_guard.so"}}
EOF
    cat > "$TMP_WORK/egl_vendor.d/40_mtt_mesa.json" <<EOF
{"file_format_version":"1.0.0","ICD":{"library_path":"$EGL_SO_DIR/libEGL_mtt_mesa_guard.so"}}
EOF
    for sys_icd in 10_nvidia.json 50_mesa.json; do
        if [[ -f "/usr/share/glvnd/egl_vendor.d/$sys_icd" ]]; then
            ln -s "/usr/share/glvnd/egl_vendor.d/$sys_icd" "$TMP_WORK/egl_vendor.d/$sys_icd"
        fi
    done
    unset __EGL_VENDOR_LIBRARY_FILENAMES
    export __EGL_VENDOR_LIBRARY_DIRS="$TMP_WORK/egl_vendor.d"
    export S30_VIRTUAL_EGL="$TMP_WORK/egl_vendor.d"
    export S30_STAGED_EGL_JSON="$TMP_WORK/egl_vendor.d/40_mtt_mesa.json"

    # Stage VA-API wrapper + backend symlinks so Gate 4 tests the new mtgpu_drv_video.so
    if [[ -f "$VA_SO_PATH" ]]; then
        mkdir -p "$TMP_WORK/va-dri"
        ln -s "$VA_SO_PATH" "$TMP_WORK/va-dri/mtgpu_drv_video.so"
        for backend in mtgpu_drv_video_1.so mtgpu_drv_video_2.so; do
            if [[ -f "/usr/lib/dri/$backend" ]]; then
                ln -s "/usr/lib/dri/$backend" "$TMP_WORK/va-dri/$backend"
            fi
        done
        export LIBVA_DRIVERS_PATH="$TMP_WORK/va-dri"
        export S30_STAGED_LIBVA_PATH="$TMP_WORK/va-dri"
    fi

    # Stage Vulkan ICD & WSI helper if present
    if [[ -f "$VK_SO_PATH" ]]; then
        cat > "$TMP_WORK/musaicdconf.json" <<EOF
{"file_format_version":"1.0.0","ICD":{"library_path":"$VK_SO_PATH","api_version":"1.3.268"}}
EOF
        export VK_DRIVER_FILES="$TMP_WORK/musaicdconf.json"
        export S30_STAGED_VK_ICD="$TMP_WORK/musaicdconf.json"
    fi
    if [[ -n "$WSI_LIB_DIR" ]]; then
        export LD_LIBRARY_PATH="$WSI_LIB_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        export S30_STAGED_LD_LIBRARY_PATH="$WSI_LIB_DIR"
    fi

    echo "[MODE] Testing staged artifacts from: $GUARD_DIR"
    echo "       EGL dir=$__EGL_VENDOR_LIBRARY_DIRS  VA=$LIBVA_DRIVERS_PATH  WSI=${WSI_LIB_DIR:-system}"
else
    echo "[MODE] Testing system-installed mtgpu-s30-userland + mtgpu-s30-dkms"
fi

START_TS="$(date '+%Y-%m-%d %H:%M:%S')"
CORES_BEFORE="$(coredumpctl list --since today 2>/dev/null | wc -l || true)"
PASS_COUNT=0
FAIL_COUNT=0
RESULTS=()

run_gate() {
    local name="$1"
    shift
    echo ""
    echo "================================================================"
    echo "[GATE] $name"
    echo "================================================================"
    local t0 t1 dt
    t0="$(date +%s)"
    if "$@"; then
        t1="$(date +%s)"
        dt=$((t1 - t0))
        RESULTS+=("PASS  (${dt}s)  $name")
        PASS_COUNT=$((PASS_COUNT + 1))
    else
        t1="$(date +%s)"
        dt=$((t1 - t0))
        RESULTS+=("FAIL  (${dt}s)  $name")
        FAIL_COUNT=$((FAIL_COUNT + 1))
    fi
}

# Gate 1a: DKMS / kernel patch unit tests
if [[ "$SKIP_DKMS" -eq 0 ]]; then
    DKMS_SRC=""
    if [[ -d "/usr/src/mtgpu-s30-3.1.0" ]]; then
        DKMS_SRC="/usr/src/mtgpu-s30-3.1.0"
    elif [[ -d "$REPO_ROOT/work/mtgpu-3.1.0" ]]; then
        DKMS_SRC="$REPO_ROOT/work/mtgpu-3.1.0"
    fi
    if [[ -n "$DKMS_SRC" ]]; then
        run_gate "1a. DKMS kernel wrapper & V2 sync unit tests" bash -c "
            set -e
            MTGPU_SOURCE='$DKMS_SRC' python3 '$SCRIPT_DIR/test_wrappers.py'
            MTGPU_SOURCE='$DKMS_SRC' python3 '$SCRIPT_DIR/test_runtime_init.py'
            python3 '$SCRIPT_DIR/test-s30-fences.py' '$DKMS_SRC/src/pvr/osfunc.c'
            python3 '$SCRIPT_DIR/test-s30-sync.py' '$DKMS_SRC/src/pvr/osfunc.c' --sanitize
            python3 '$SCRIPT_DIR/test-s30-vmap.py' '$DKMS_SRC/src/pvr/osfunc.c' --sanitize
        "
    else
        echo "[SKIP] 1a. DKMS unit tests (no /usr/src/mtgpu-s30-3.1.0 or work/mtgpu-3.1.0)"
    fi
fi

# Gate 1b: Offline guard & standard-tests unit tests
run_gate "1b. Userland guard (kwin/fence/wsi) & standard-tests offline unit tests" bash -c "
    set -e
    tmp_g='$TMP_WORK/guards-copy'
    cp -a '$REPO_ROOT/maintenance/mtgpu-guards' \"\$tmp_g\"
    make -C \"\$tmp_g\" check-kwin check-wait
    make -C \"\$tmp_g/wsi\" check
    for t in test_suite.py test_full_profiles.py test_detached_worker.py test_virtual_cleanup.py; do
        python3 -B '$REPO_ROOT/maintenance/standard-tests/'\"\$t\"
    done
"

# Run GPU gates with staged musa.ini CWD if staged package provides etc/musa.ini
RUN_IN_MUSA_CWD() {
    if [[ -n "$STAGED_MUSA_DIR" ]]; then
        (cd "$STAGED_MUSA_DIR" && "$@")
    else
        "$@"
    fi
}

# Run a Wayland client gate either directly or inside a private virtual KWin session (--isolated)
RUN_WAYLAND_GATE() {
    local tag="$1"
    shift
    if [[ "$ISOLATED" -eq 0 ]]; then
        RUN_IN_MUSA_CWD "$@"
        return $?
    fi
    local vlog="$TMP_WORK/virtual-$tag"
    local env_args=()
    [[ -n "${__EGL_VENDOR_LIBRARY_DIRS:-}" ]] && env_args+=("__EGL_VENDOR_LIBRARY_DIRS=$__EGL_VENDOR_LIBRARY_DIRS")
    [[ -n "${LIBVA_DRIVERS_PATH:-}" ]] && env_args+=("LIBVA_DRIVERS_PATH=$LIBVA_DRIVERS_PATH")
    [[ -n "${VK_DRIVER_FILES:-}" ]] && env_args+=("VK_DRIVER_FILES=$VK_DRIVER_FILES")
    [[ -n "${LD_LIBRARY_PATH:-}" ]] && env_args+=("LD_LIBRARY_PATH=$LD_LIBRARY_PATH")
    local rc=0
    bash "$REPO_ROOT/maintenance/standard-tests/virtual.sh" "$vlog" \
        bash -c '
            set -euo pipefail
            cwd="$1"; shift
            if [[ -n "$cwd" ]]; then cd "$cwd"; fi
            exec "$@"
        ' _ "$STAGED_MUSA_DIR" env "${env_args[@]}" "$@" || rc=$?
    if [[ -f "$vlog/session.log" ]]; then
        cat "$vlog/session.log"
    fi
    return "$rc"
}

# Gate 2: Live DRM CRTC scanout color, XB24 guard, Wayland EGL, Vulkan & doctor
run_gate "2. Live DRM scanout color, swizzle, Wayland EGL & Vulkan" \
    RUN_WAYLAND_GATE gate2 python3 "$SCRIPT_DIR/test-live-drm-color.py"

# Gate 3: EGL native fence, TBDR flush, cross-process pixels, fd-leak, TDM & shader/PDS stress
run_gate "3. EGL native fence, cross-process pixels, fd-leak, TDM & shader churn" bash -c "
    set -e
    gcc -O2 '$SCRIPT_DIR/test-egl-native-fence.c' -o '$TMP_WORK/test-egl-native-fence' -lEGL -lGLESv2 -lgbm -lm
    ${STAGED_MUSA_DIR:+cd '$STAGED_MUSA_DIR' && }'$TMP_WORK/test-egl-native-fence'
"

# Gate 4: VA-API profiles, NV12 separate-plane import & BGRX/RGBX VPP color roundtrip
run_gate "4. VA-API codecs, NV12 separate-plane EGL & BGRX/RGBX VPP color accuracy" \
    RUN_IN_MUSA_CWD python3 "$SCRIPT_DIR/test-vaapi-media.py"

# Gate 5 & 6: Real Chrome & Electron desktop E2E tests
if [[ "$SKIP_BROWSER" -eq 0 ]]; then
    run_gate "5. Chrome E2E (4K images, H264/VP9 VPP colors, resize & fullscreen)" \
        RUN_WAYLAND_GATE gate5 python3 "$SCRIPT_DIR/test-chrome-e2e.py"
    run_gate "6. Electron popup, backdrop-blur & 60fps gate" \
        RUN_WAYLAND_GATE gate6 python3 "$SCRIPT_DIR/test-electron-overlay.py"
fi

# Optional Tier 2: Isolated virtual-KWin upstream CTS/Piglit/IGT/VA-API/Fluster smoke suite
run_standard_smoke() {
    local rc=0
    RUN_IN_MUSA_CWD python3 -B "$REPO_ROOT/maintenance/standard-tests/run.py" smoke || rc=$?
    if [[ "$rc" -eq 0 ]]; then
        return 0
    fi
    if [[ "$rc" -eq 2 ]]; then
        # Exit 2 = review/blocked (e.g. mtgpu does not declare DRM_CAP_SYNCOBJ for igt-syncobj_basic).
        # Accept only when finished cleanly with zero faults, zero failed steps, and zero lost passes.
        python3 - "$REPO_ROOT/work/standard-test-results" <<'PYEOF'
import json, os, pathlib, sys
res_dir = pathlib.Path(os.environ.get("S30_RESULTS") or sys.argv[1])
summaries = sorted(res_dir.glob("*-smoke/summary.json"))
if not summaries:
    sys.exit(1)
s = json.loads(summaries[-1].read_text())
bad_steps = [st["name"] for st in s.get("steps", []) if st.get("status") == "fail"]
lost = (s.get("comparison") or {}).get("lost_passes", 0)
if (s.get("finished") and not s.get("new_faults") and not s.get("previous_faults")
        and not s.get("initial_service_errors") and not bad_steps and not lost):
    print(f"  PASS Tier-2 standard smoke ({s.get('case_counts')}, status={s.get('status')}, 0 fail, 0 faults)")
    sys.exit(0)
sys.exit(1)
PYEOF
        return $?
    fi
    return "$rc"
}
if [[ "$WITH_STANDARD_SMOKE" -eq 1 ]]; then
    run_gate "7a. Tier-2 Standard upstream smoke suite (isolated virtual KWin)" run_standard_smoke
fi

# Gate 7: Kernel zero-fault & coredump watchdog gate across the entire run
check_kernel_zero_faults() {
    local faults
    faults="$(journalctl -k --since "$START_TS" --no-pager 2>/dev/null \
        | grep -iE "MMU pagefault|watchdog: meta hang|reboot fw|FW_PANIC|BUG:|Oops:|Call Trace" || true)"
    if [[ -n "$faults" ]]; then
        echo "  FAIL Kernel GPU/driver faults detected during test run:"
        echo "$faults" | head -n 20
        return 1
    fi
    local cores_after
    cores_after="$(coredumpctl list --since today 2>/dev/null | wc -l || true)"
    if [[ "$cores_after" -gt "$CORES_BEFORE" ]]; then
        echo "  FAIL New coredumps detected during test run ($CORES_BEFORE -> $cores_after):"
        coredumpctl list --since "$START_TS" 2>/dev/null | tail -n 10 || true
        return 1
    fi
    echo "  PASS Kernel zero-fault & zero-coredump gate (since $START_TS)"
}
run_gate "7. Kernel MMU/watchdog zero-fault & zero-coredump gate" check_kernel_zero_faults

echo ""
echo "================================================================"
echo "RELEASE VERIFICATION SUMMARY (PASS=$PASS_COUNT FAIL=$FAIL_COUNT)"
echo "================================================================"
for r in "${RESULTS[@]}"; do
    echo "  $r"
done

[[ "$FAIL_COUNT" -eq 0 ]]
