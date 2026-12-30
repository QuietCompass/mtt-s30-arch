#!/usr/bin/env bash
# One test group or one conformance vector per invocation. No automatic downloading.
set -euo pipefail
if (( $# != 2 )); then
    echo "Usage: $0 {api|api-full|avc-base|avc-main|avc-high|hevc-main|hevc-main10} NEW_OUTPUT_DIR" >&2
    exit 64
fi
mode=$1
case "$mode" in
    api|api-full|avc-base|avc-main|avc-high|hevc-main|hevc-main10) ;;
    *) echo "Unknown test $mode" >&2; exit 64 ;;
esac
mkdir -p -- "$(dirname -- "$2")"
mkdir -- "$2"
out="$(realpath -- "$2")"
cd -- "$(dirname -- "$0")"
export VA_CASE_DIR="$out" PYTHONUNBUFFERED=1 PYTHONDONTWRITEBYTECODE=1
export LIBVA_DRIVER_NAME=mtgpu LIBVA_DRIVERS_PATH="${S30_STAGED_LIBVA_PATH:-/usr/lib/dri}" LIBVA_MESSAGING_LEVEL=2
export LC_ALL=C.UTF-8
unset LIBVA_TRACE LIBVA_TRACE_BUFDATA LIBVA_TRACE_SURFACE LIBVA_TRACE_CODEDBUF
# This version of test_va_api auto-selects the first non-vgem DRM device.
nodes=(/dev/dri/renderD*)
if [[ ${#nodes[@]} != 1 || ${nodes[0]} != /dev/dri/renderD128 || ! -c /dev/dri/renderD128 ]]; then
    echo 'Expected a single render node at /dev/dri/renderD128' >&2; exit 65
fi
dev=/sys/class/drm/renderD128/device
[[ $(<"$dev/vendor") == 0x1ed5 && $(<"$dev/device") == 0x0102 && $(basename "$(realpath "$dev/driver")") == mtgpu ]] || {
    echo 'Unexpected PCI or driver identity for renderD128' >&2; exit 65
}
{
    date --iso-8601=seconds
    realpath "$dev" "$dev/driver"
    cat "$dev/vendor" "$dev/device"
    sha256sum "${LIBVA_DRIVERS_PATH}"/mtgpu_drv_video*.so
} > "$out/device.txt"
if [[ "$mode" == api* ]]; then
    filter='VAAPIFixture.getDisplay:VAAPIInitTerminate.vaInitialize_vaTerminate:VAAPIQueryVendor.*:VAAPIGetMaxValues.*:*/VAAPIQueryConfig.*'
    limit=30
    if [[ "$mode" == api-full ]]; then filter='*'; limit=240; fi
    cmd=(build/test/test_va_api --gtest_color=no "--gtest_filter=$filter" "--gtest_output=xml:$out/gtest.xml")
else
    python3 -B fetch_vectors.py "$mode" > "$out/vector.json"
    read -r suite name codec < <(python3 -c 'import json,sys; v=json.load(open(sys.argv[1])); print(v["suite"],v["name"],v["codec"])' "$out/vector.json")
    fluster="$PWD/fluster-4deabd8d4c7dbce0d02c0995bda4597211c1b8aa"
    export PATH="$PWD/strict-bin:$PATH"
    limit=45
    cmd=(python3 -B "$fluster/fluster.py" -ne -tsd "$fluster/test_suites" -r "$PWD/resources" -o "$out/scratch"
         run -v -j 1 -t 25 -th 1 -ts "$suite" -tv "$name" -d "FFmpeg-$codec-VAAPI")
fi
printf '%q ' "${cmd[@]}" > "$out/launch.txt"
rc=0
timeout --foreground --kill-after=5s "${limit}s" "${cmd[@]}" > "$out/run.log" 2>&1 || rc=$?
printf '%d\n' "$rc" > "$out/exit-code"
tail -12 "$out/run.log"
python3 -B summarize.py "$mode" "$out"
