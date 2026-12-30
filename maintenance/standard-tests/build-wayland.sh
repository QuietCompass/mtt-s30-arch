#!/usr/bin/env bash
# Local native Wayland build of Khronos VK-GL-CTS. No test programs are run.
# Run: S30_TOOLS=/absolute/path/to/tools bash build-wayland.sh
# Or:  bash build-wayland.sh /absolute/path/to/cts-research [archive-cache-directory]
set -euo pipefail
root=${1:-${S30_TOOLS:+$S30_TOOLS/cts-research}}
root=${root:-$(dirname "$(realpath "${BASH_SOURCE[0]}")")}
mkdir -p -- "$root"
cd -- "$root"
root=$PWD
mkdir -p -- "${2:-$root}"
cache=$(realpath -- "${2:-$root}")
# Check the toolchain and desktop development libraries before downloading.
for util in curl git tar sha256sum cmake ninja pkg-config wayland-scanner clang clang++ python3; do
    command -v "$util" >/dev/null || { echo "Missing $util" >&2; exit 1; }
done
pkg-config --exists wayland-{client,egl,server,cursor,protocols} zlib libpng
# Both opengl-es-cts-3.2.14.1 and opengl-cts-4.6.8.1 point at this commit.
cts=067e8832315e79817ede1c4863804e440f5d1c80
fetch() {
    local repo=$1 commit=$2 name=$3 digest=$4 file="$cache/$3"
    if [[ ! -f $file ]]; then
        local tmp
        tmp=$(mktemp "$file.tmp.XXXXXXXX")
        if curl --proto '=https' -fsSL --connect-timeout 30 --max-time 600 --retry 2 \
            "https://codeload.github.com/$repo/tar.gz/$commit" -o "$tmp" &&
            [[ $(sha256sum < "$tmp" | cut -d' ' -f1) == "$digest" ]]; then
            mv -n -- "$tmp" "$file"
        else
            rm -- "$tmp"
            echo "Download or checksum failed for $name" >&2
            exit 1
        fi
    fi
    (cd "$cache" && printf '%s  %s\n' "$digest" "$name" | sha256sum -c -)
}
if [[ ! -f src/.wayland-sources-verified ]]; then
    if [[ -e src || -e build-wayland ]]; then
        echo 'Existing unmarked source/build directory. Supply a fresh cts-research directory.' >&2
        exit 1
    fi
    stage=$(mktemp -d -- "$root/wayland-src.XXXXXXXX")
    trap 'if [[ -d $stage ]]; then rm --recursive --one-file-system -- "$stage"; fi' EXIT
    fetch KhronosGroup/VK-GL-CTS "$cts" khr-cts.tar.gz ce9f37f536373b6d616cdf854876477be79503999b655d90bb2e0e9483d502df
    tar --no-same-owner -xzf "$cache/khr-cts.tar.gz" -C "$stage" --strip-components=1
    # Match the revisions in external/fetch_sources.py. Installed zlib and libpng are used.
    while read -r name repo sha digest; do
        grep -q "$sha" "$stage/external/fetch_sources.py"
        fetch "$repo" "$sha" "$name.tgz" "$digest"
        mkdir -p "$stage/external/$name/src"
        tar --no-same-owner -xzf "$cache/$name.tgz" --strip-components=1 -C "$stage/external/$name/src"
    done <<'DEPS'
spirv-tools KhronosGroup/SPIRV-Tools 65b2ace21293057714b7fa1e87bd764d3dcef305 2eae8a05988059199c7ba5f17384cf0f7dfd0a1fcca3dce2761cb821f987522a
glslang KhronosGroup/glslang 7881226269b1596feb604515743f528f02041375 98a324aba1c917a32a0ff72181bdcf035531d2a4687939993ea940939f1b40f9
spirv-headers KhronosGroup/SPIRV-Headers babee77020ff82b571d723ce2c0262e2ec0ee3f1 7a997a11fbe2af478c28617e838eb1928885a5d1b073bdae6cf2ce401a8755b3
amber google/amber 83c140b6f67f45220956b1971e83a53588b4c426 4f4d28a3dc60722e36a35385f52cebad16e482a7000da03ea4175d37ac5a64cf
jsoncpp open-source-parsers/jsoncpp 9059f5cad030ba11d37818847443a53918c327b1 e7a12f50c2125abc9e4b2a38f399393503b6eebd5b4ab75ebb7df1664e768ce7
DEPS
    # Linux build-only hunks of Mesa CI's "Don't build Vulkan utilities for GL builds"
    # by Daniel Stone (Change-Id Ie412f914bb6264ffbd502deea57d80cc11a9948e).
    # https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/.gitlab-ci/container/patches/build-deqp-gl_Build-Don-t-build-Vulkan-utilities-for-GL-builds.patch
    # The original patch SHA-256 is 76e9f0d90be39059aced6b6d1b9fd066296b1ba6de4c403b679d51afe14b0524.
    GIT_CEILING_DIRECTORIES="$root" git -C "$stage" apply - <<'PATCH'
diff --git a/framework/platform/CMakeLists.txt b/framework/platform/CMakeLists.txt
index 8f6e0c5847..a675b815a9 100644
--- a/framework/platform/CMakeLists.txt
+++ b/framework/platform/CMakeLists.txt
@@ -15,8 +15,6 @@ if (NOT DEFINED TCUTIL_PLATFORM_SRCS)
 			win32/tcuWin32Window.hpp
 			win32/tcuWin32EGLNativeDisplayFactory.hpp
 			win32/tcuWin32EGLNativeDisplayFactory.cpp
-			win32/tcuWin32VulkanPlatform.hpp
-			win32/tcuWin32VulkanPlatform.cpp
 			)
 
 	elseif ((DE_OS_IS_UNIX OR DE_OS_IS_OSX) AND (DEQP_USE_X11 OR DEQP_USE_WAYLAND OR DEQP_USE_HEADLESS))
@@ -28,8 +26,6 @@ if (NOT DEFINED TCUTIL_PLATFORM_SRCS)
 			lnx/tcuLnxPlatform.hpp
 			lnx/tcuLnxEglPlatform.hpp
 			lnx/tcuLnxEglPlatform.cpp
-			lnx/tcuLnxVulkanPlatform.hpp
-			lnx/tcuLnxVulkanPlatform.cpp
 		)
 
 		include_directories(lnx)
@@ -170,8 +166,6 @@ if (NOT DEFINED TCUTIL_PLATFORM_SRCS)
 		set(TCUTIL_PLATFORM_SRCS
 			osx/tcuOSXPlatform.cpp
 			osx/tcuOSXPlatform.hpp
-			osx/tcuOSXVulkanPlatform.cpp
-			osx/tcuOSXVulkanPlatform.hpp
 			osx/tcuOSXMetalView.mm
 			osx/tcuOSXMetalView.hpp
 			)
@@ -197,9 +191,6 @@ if (DEQP_USE_WAYLAND)
 	add_dependencies(tcutil-platform deqp-xdg-shell)
 endif()
 
-# Add vkutil to the deps before tcutil so that it picks up the c++11 dependencies
-target_link_libraries(tcutil-platform vkutil)
-
 target_link_libraries(tcutil-platform tcutil ${TCUTIL_PLATFORM_LIBS})
 
 # Always link to glutil as some platforms such as Win32 always support GL
diff --git a/framework/platform/lnx/tcuLnxPlatform.cpp b/framework/platform/lnx/tcuLnxPlatform.cpp
index 8c0a3ef06e..6b1a4985a1 100644
--- a/framework/platform/lnx/tcuLnxPlatform.cpp
+++ b/framework/platform/lnx/tcuLnxPlatform.cpp
@@ -23,12 +23,10 @@
 
 #include "tcuLnxPlatform.hpp"
 
-#include "tcuLnxVulkanPlatform.hpp"
 #include "tcuLnxEglPlatform.hpp"
 
 #include "deUniquePtr.hpp"
 #include "gluPlatform.hpp"
-#include "vkPlatform.hpp"
 
 #if defined(DEQP_SUPPORT_X11)
 #include <X11/Xlib.h>
@@ -64,10 +62,6 @@ public:
         return !m_eventState.getQuitFlag();
     }
 
-    const vk::Platform &getVulkanPlatform(void) const
-    {
-        return m_vkPlatform;
-    }
     const eglu::Platform &getEGLPlatform(void) const
     {
         return m_eglPlatform;
@@ -79,12 +73,11 @@ public:
 
 private:
     EventState m_eventState;
-    VulkanPlatform m_vkPlatform;
     egl::Platform m_eglPlatform;
     LinuxGLPlatform m_glPlatform;
 };
 
-LinuxPlatform::LinuxPlatform(void) : m_vkPlatform(m_eventState), m_eglPlatform(m_eventState)
+LinuxPlatform::LinuxPlatform(void) : m_eglPlatform(m_eventState)
 {
 #if defined(DEQP_SUPPORT_GLX)
     m_glPlatform.registerFactory(x11::glx::createContextFactory(m_eventState));
PATCH
    printf '%s\n' "$cts" > "$stage/.wayland-sources-verified"
    mv -T -- "$stage" "$root/src"
    trap - EXIT
fi
[[ $(cat src/.wayland-sources-verified) == "$cts" ]]
sha256sum -c - <<'DIGESTS'
31dd113016ba27757270ba38af13985219de7f09d8587fe1a70afbf46f675d12  src/framework/platform/CMakeLists.txt
08423e7961d5a89a2dfb4802eafadcaac8eb02b52604919cdbef8dee056e69ed  src/framework/platform/lnx/tcuLnxPlatform.cpp
DIGESTS
[[ ${CTS_SOURCES_ONLY:-0} == 1 ]] && exit 0
# Assertions disabled, no compiler optimization. Use this build for correctness checks.
nice -n 10 cmake -S src -B build-wayland -G Ninja \
  -DDEQP_TARGET=wayland -DDEQP_DISABLE_VK_VIDEO_TESTS=ON \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  '-DCMAKE_C_FLAGS_RELEASE=-O0 -DNDEBUG' '-DCMAKE_CXX_FLAGS_RELEASE=-O0 -DNDEBUG' \
  '-DSELECTED_BUILD_TARGETS=deqp-gles2;deqp-gles3;deqp-gles31;glcts;deqp-egl'
for target in deqp-gles2 deqp-gles3 deqp-gles31 deqp-egl glcts; do
    nice -n 10 ninja -C build-wayland -j6 "$target"
done
cd build-wayland
for exe in modules/{gles2,gles3,gles31,egl}/deqp-* external/openglcts/modules/glcts; do
    /usr/lib/ld-linux-x86-64.so.2 --list "$exe" >/dev/null
    sha256sum "$exe"
done
