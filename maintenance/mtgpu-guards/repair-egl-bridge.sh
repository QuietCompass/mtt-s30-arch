#!/bin/bash
set -eu
in=$1
out=$2
# Scope all changes to the private, measured S30 Mesa ABI bridge.
echo "c39f1838e97a1e05e851ddc1f7dba0e68b44d04327701c1c26301ba2f89c2a6f  $in" | sha256sum -c -
rename=$(mktemp)
trap 'rm -f "$rename"' EXIT
printf '%s\n' '_glapi_get_proc_address musa_glapi_get_proc_address' '_glapi_get_dispatch musa_glapi_get_dispatch' > "$rename"
patchelf --set-soname libEGL_s30_wayland.so.0 --replace-needed libglapi.so.0 libglapi_musa.so.0 --rename-dynamic-symbols "$rename" --output "$out" "$in"
