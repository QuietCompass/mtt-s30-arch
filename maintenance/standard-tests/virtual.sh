#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Run only under a private, non-displayed KWin. Never use the login socket.
set -euo pipefail
umask 077
if [[ $# -lt 2 || $EUID == 0 ]]; then echo 'usage: virtual.sh NEW_LOG_DIR COMMAND [ARG ...]' >&2; exit 2; fi
out=$(realpath -m -- "$1"); shift
if [[ "${1:-}" != --inside ]]; then
    mkdir -m700 -- "$out"
    if [[ -n "${XDG_RUNTIME_DIR:-}" ]]; then
        exec 8>"$XDG_RUNTIME_DIR/mtgpu-virtual-tests.lock"
        flock -n 8 || { echo "Another S30 test is running" >&2; exit 1; }
    fi
    cleanup_private() {
        local rc=$1 attempt
        trap - EXIT
        set +e
        printf 'session_exit=%d\n' "$rc" >> "$out/cleanup.log"
        # A private bus helper may still be unmounting. Check bind mounts too.
        for attempt in {1..20}; do
            if LC_ALL=C awk -v root="$private" '
                $5 == root || index($5, root "/") == 1 { mounted = 1 }
                END { exit (!NR || mounted) }
            ' /proc/self/mountinfo 2>> "$out/cleanup.log" &&
                rm -rf --one-file-system -- "$private" 2>> "$out/cleanup.log"; then
                printf 'cleanup=removed attempt=%d\n' "$attempt" >> "$out/cleanup.log"
                exit "$rc"
            fi
            sleep .1
        done
        printf 'cleanup=deferred path=%s\n' "$private" | tee -a "$out/cleanup.log" >&2
        exit "$rc"
    }
    private=$(mktemp -d "/tmp/s30-virtual-XXXXXXXX")
    trap 'cleanup_private "$?"' EXIT
    mkdir "$private"/{home,runtime}
    env -i PATH=/usr/bin USER="$(id -un)" LOGNAME="$(id -un)" LC_ALL=C.UTF-8 \
        HOME="$private/home" XDG_RUNTIME_DIR="$private/runtime" XDG_SESSION_TYPE=wayland \
        DBUS_SYSTEM_BUS_ADDRESS="unix:path=$private/no-system-bus" GVFS_DISABLE_FUSE=1 \
        S30_TOOLS="${S30_TOOLS:-}" S30_RESULTS="${S30_RESULTS:-}" \
        S30_VIRTUAL_EGL="${S30_VIRTUAL_EGL:-}" \
        S30_STAGED_EGL_JSON="${S30_STAGED_EGL_JSON:-}" \
        S30_STAGED_VK_ICD="${S30_STAGED_VK_ICD:-}" \
        S30_STAGED_LIBVA_PATH="${S30_STAGED_LIBVA_PATH:-}" \
        S30_STAGED_LD_LIBRARY_PATH="${S30_STAGED_LD_LIBRARY_PATH:-}" \
        dbus-run-session -- bash "$(realpath -- "$0")" "$out" --inside "$@" \
        > "$out/session.log" 2>&1
    exit $?
fi
shift
[[ $XDG_RUNTIME_DIR == /tmp/s30-virtual-*/runtime && ! -v WAYLAND_DISPLAY && ! -v DISPLAY ]]
case "$DBUS_SESSION_BUS_ADDRESS" in unix:*) ;; *) exit 2;; esac
socket=s30-test
compositor=()
if [[ -n "${S30_VIRTUAL_EGL:-}" ]]; then compositor+=("__EGL_VENDOR_LIBRARY_DIRS=$S30_VIRTUAL_EGL"); fi
if [[ -n "${S30_STAGED_LD_LIBRARY_PATH:-}" ]]; then compositor+=("LD_LIBRARY_PATH=$S30_STAGED_LD_LIBRARY_PATH"); fi
env "${compositor[@]}" kwin_wayland --virtual --width 1920 --height 1080 --output-count 1 \
    --no-lockscreen --no-global-shortcuts --no-kactivities --socket "$socket" \
    >"$out/kwin.log" 2>&1 &
kw=$!
trap 'kill -TERM "$kw" 2>/dev/null || :; wait "$kw" 2>/dev/null || :' EXIT
export WAYLAND_DISPLAY=$socket S30_VIRTUAL_KWIN_PID=$kw
for i in {1..80}; do
    kill -0 "$kw"
    if [[ -S "$XDG_RUNTIME_DIR/$socket" ]] && timeout 3 qdbus6 org.kde.KWin /KWin org.kde.KWin.supportInformation > "$out/compositor.txt" 2>/dev/null; then
        break
    fi
    sleep .2
done
[[ -S "$XDG_RUNTIME_DIR/$socket" ]]
timeout 5 wayland-info > "$out/wayland.txt"
[[ $(grep -c "interface: 'wl_output'" "$out/wayland.txt") == 1 ]]
grep -Eq '^[[:space:]]+name: Virtual-0$' "$out/wayland.txt"
grep -E '^(OpenGL (vendor|renderer)|Compositing Type)' "$out/compositor.txt" || :
if [[ "$1" == --probe ]]; then exit 0; fi
grep -q "interface: 'zwp_linux_dmabuf_v1'" "$out/wayland.txt"
grep -Eq '^OpenGL renderer string: .*MTT S30' "$out/compositor.txt"
kill -0 "$kw"
"$@"
