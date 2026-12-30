#!/usr/bin/env bash
# Rebuild without installing anything or invoking test_va_api, ffmpeg or vainfo.
set -euo pipefail
cd -- "$(dirname -- "$0")"
mkdir -p tmp
export TMPDIR="$PWD/tmp" CCACHE_DISABLE=1
fetch_source() {
    local archive="$1" sha="$2" url="$3" directory="$4"
    if [[ ! -f "$archive" ]]; then
        curl --fail --show-error --silent --location --proto '=https' --proto-redir '=https' \
          --max-time 90 --max-filesize 4000000 "$url" -o "$archive.part"
        printf '%s  %s\n' "$sha" "$archive.part" | sha256sum --check -
        mv -- "$archive.part" "$archive"
    fi
    printf '%s  %s\n' "$sha" "$archive" | sha256sum --check -
    if [[ ! -d "$directory" ]]; then tar -xzf "$archive"; fi
    test -d "$directory"
}
fetch_source libva-utils.tar.gz bf959a1ced3cde8176a7ff50ad358ee98e93301ac068581a8b2617c5b83afcb3 \
    https://codeload.github.com/intel/libva-utils/tar.gz/refs/tags/2.24.0 libva-utils-2.24.0
fluster_commit=4deabd8d4c7dbce0d02c0995bda4597211c1b8aa
fetch_source fluster-pinned.tar.gz d0ddb759ee32c32f0950c400a0c109f62cfe2ae3b9d546f82ae0552deeb2d708 \
    "https://codeload.github.com/fluendo/fluster/tar.gz/$fluster_commit" "fluster-$fluster_commit"
meson setup build libva-utils-2.24.0 -Dtests=true -Ddrm=true -Dx11=false -Dwayland=false -Dwin32=false --wrap-mode=nodownload
meson compile -C build -j 3 test_va_api
sha256sum build/test/test_va_api
chmod +x strict-bin/ffmpeg run-va.sh
python3 -B fetch_vectors.py
