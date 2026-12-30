#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# No pacman install, DKMS change, root, or GPU use.
set -euo pipefail
umask 077
base=$(cd -- "$(dirname -- "$0")" && pwd)
target=$(realpath -m -- "${S30_TOOLS:-$base/../../work/standard-tests-v1}")
[[ $EUID != 0 && $(uname -m) == x86_64 ]] || exit 2
mkdir -p "$target"/{std-pkgs/{arch,deb},vk-research,va-research}
cd "$target/std-pkgs"
for distro in arch deb; do
    while read -r rel sum; do
        pkg=${rel##*/}
        if [[ ! -f "$pkg" ]]; then
            flags=(--proto '=https' --proto-redir '=https' -fsSL --retry 2 --max-time 300)
            if [[ $distro == arch ]]; then
                curl "${flags[@]}" "https://geo.mirror.pkgbuild.com/$rel" -o "$pkg.part" ||
                    curl "${flags[@]}" "https://archive.archlinux.org/packages/${pkg:0:1}/${pkg%%-[0-9]*}/$pkg" -o "$pkg.part"
            else
                curl "${flags[@]}" "https://deb.debian.org/debian/$rel" -o "$pkg.part"
            fi
            echo "$sum  $pkg.part" | sha256sum -c -
            mv "$pkg.part" "$pkg"
        fi
        echo "$sum  $pkg" | sha256sum -c -
        if [[ $distro == arch ]]; then
            bsdtar -xf "$pkg" -C arch usr/
        else
            bsdtar -xOf "$pkg" 'data.tar.*' | bsdtar -C deb -xf -
        fi
    done < "$base/$distro.pkgs"
done
cp -a "$base/va/." "$target/va-research/"
bash "$target/va-research/prepare.sh"
bash "$base/prepare-vk.sh" "$target/vk-research"
bash "$base/build-wayland.sh" "$target/cts-research"
S30_TOOLS="$target" python3 -B "$base/run.py" plan
