#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Mesa CI x86_64_test-vk, manifest sha256:6084239d9946177983d769fe4b5ec772d09a1d604d660ac59cf59ee2f4ea5e67
set -euo pipefail
cd -- "$1"
repo=mesa/mesa/debian/x86_64_test-vk
sha=462b32de9addec4e0f83b6bffbf38ecb09e833ab3f14fe5f9b15748f7b338afc
archive=mesa-test-vk-layer.tar.gz
if [[ ! -f $archive ]]; then
    token=$(curl --proto '=https' -fsS --max-time 30 "https://gitlab.freedesktop.org/jwt/auth?service=container_registry&scope=repository:$repo:pull" | jq -er '.token')
    curl --proto '=https' --proto-redir '=https' -fLsS --retry 2 --max-time 1200 --max-filesize 845056152 \
         --continue-at - -H "Authorization: Bearer $token" "https://registry.freedesktop.org/v2/$repo/blobs/sha256:$sha" -o "$archive.part"
    echo "$sha  $archive.part" | sha256sum -c -
    mv "$archive.part" "$archive"
fi
echo "$sha  $archive" | sha256sum -c -
mkdir -p vk-release
bsdtar -xzf "$archive" -C vk-release --strip-components 5 'deqp-vk/external/vulkancts/modules/vulkan'
bsdtar -xzf "$archive" -C vk-release --strip-components 1 deqp-vk/deqp-vk-version deqp-vk/mustpass/vk-main.txt.zst
sha256sum -c - <<'SUMS'
4ec14bb1d08c9cd50a6c686649cec850522c0822b081fbe92ee72886f2da0b2c  vk-release/deqp-vk
cde6b6981a799de8289a897153501bb8670318d7a14e79575eb68ea3c0d090b7  vk-release/mustpass/vk-main.txt.zst
SUMS
