#!/usr/bin/env bash
# Builds libmpv-2.dll with the vf_dlssfg filter, inside WSL (Ubuntu 24.04).
#
# Uses shinchiro/mpv-winbuild-cmake, the toolchain behind the SourceForge
# libmpv builds this repo shipped before, so the result is the same kind of
# self-contained DLL. mpv itself is pinned to the commit of the previous DLL
# (v0.39.0-502-ge52f9758) and patched with utils/fg/mpv-compat-deps.patch and
# utils/fg/mpv-vf_dlssfg.patch; the
# other dependencies come from the toolchain's own revisions.
#
# First run builds GCC and every dependency (1-3 h). Later runs only rebuild
# mpv. Output: deps/libmpv-fg/x86_64/{libmpv-2.dll,libmpv.dll.a}; publishing it into the
# deps/libmpv submodule (GARYTJ29/libmpv) is described in docs/BUILD.md step 9b.
#
#   wsl -d Ubuntu-24.04 --cd /root -- bash /mnt/c/<repo>/utils/fg/build-libmpv.sh [repo dir]
#
# Run it from a Linux directory (not /mnt/c): the build itself always happens
# in $MPV_WINBUILD_DIR on the Linux filesystem, which is many times faster.
#
# BUILD_CPUS (default 6) pins the build to that many cores. Every package's
# make/ninja sizes its job count from nproc, and running all 32 threads of a
# big CPU at once took ~10 GB and stalled the WSL VM; this keeps it usable
# without touching the user-wide .wslconfig. With WSL capped at 8 GB, 12 jobs
# still got the compiler OOM-killed on libjxl; 6 fits.
set -euo pipefail

BUILD_CPUS="${BUILD_CPUS:-6}"
if [ -z "${SFG_PINNED:-}" ] && [ "$(nproc)" -gt "$BUILD_CPUS" ]; then
    export SFG_PINNED=1
    exec taskset -c "0-$((BUILD_CPUS - 1))" bash "$0" "$@"
fi

REPO="${1:-$(cd "$(dirname "$0")/../.." && pwd)}"
WORK="${MPV_WINBUILD_DIR:-$HOME/mpv-winbuild}"
TOOLCHAIN_REV="${TOOLCHAIN_REV:-7e36e1eab5}"
MPV_REV="e52f975842196e1581299312b9c160aa16c81d04"
PATCH="$REPO/utils/fg/mpv-vf_dlssfg.patch"
# Fixes for building this Dec 2024 mpv against the toolchain's current
# dependencies (FFmpeg 8 dropped FF_PROFILE_*, newer ANGLE dropped D3D9).
COMPAT_PATCH="$REPO/utils/fg/mpv-compat-deps.patch"
OUT="$REPO/deps/libmpv-fg/x86_64"

mkdir -p "$WORK"
if [ ! -d "$WORK/src/.git" ]; then
    git clone -q https://github.com/shinchiro/mpv-winbuild-cmake.git "$WORK/src"
fi
# Touch the toolchain only when it isn't already at the pinned revision with
# our mpv.cmake edit: rewriting its files makes CMake re-run every package's
# patch step, and `git am` patches (luajit) then fail on already-patched trees.
if [ "$(git -C "$WORK/src" rev-parse --short=10 HEAD)" != "$TOOLCHAIN_REV" ]; then
    git -C "$WORK/src" fetch -q origin
    git -C "$WORK/src" checkout -q -f "$TOOLCHAIN_REV"
fi

# Pin mpv and apply the filter patch, in place and idempotently (only
# mpv.cmake changes, so no other package's steps are invalidated). Options the
# toolchain passes that this older mpv doesn't know are dropped, and so are the
# dependencies only those options needed: curl (whose ngtcp2 wants a QUIC
# OpenSSL), subrandr (Rust) and VapourSynth.
python3 - "$WORK/src/packages/mpv.cmake" "$MPV_REV" "$PATCH" "$COMPAT_PATCH" <<'EOF'
import re, sys
path, rev, patch, compat = sys.argv[1:]
s = orig = open(path).read()
# Our lines are rewritten every run, so changing the patch list never stacks.
s = re.sub(r'    GIT_TAG [0-9a-f]+\n', '', s)
s = re.sub(r'    PATCH_COMMAND git apply .*\n', '', s)
s = s.replace('    GIT_CLONE_FLAGS "--filter=tree:0"\n',
              f'    GIT_CLONE_FLAGS "--filter=tree:0"\n    GIT_TAG {rev}\n'
              f'    PATCH_COMMAND git apply --whitespace=nowarn {compat}'
              f' COMMAND git apply --whitespace=nowarn {patch}\n', 1)
for line in ('        -Dsubrandr=enabled\n', '        -Dlibcurl=enabled\n',
             '        curl\n', '        subrandr\n', '        vapoursynth\n'):
    s = s.replace(line, '')
s = s.replace('-Dvapoursynth=enabled', '-Dvapoursynth=disabled')
# This mpv's sdl2-gamepad needs the general sdl2 option, which the toolchain
# stopped passing after mpv merged them (the Dec 2024 toolchain had it on).
if '-Dsdl2=enabled' not in s:
    s = s.replace('        -Dsdl2-gamepad=enabled\n', '        -Dsdl2=enabled\n        -Dsdl2-gamepad=enabled\n')
if s != orig:
    open(path, 'w').write(s)
EOF
grep -q "GIT_TAG $MPV_REV" "$WORK/src/packages/mpv.cmake"

if [ ! -f "$WORK/build64/build.ninja" ]; then
    cmake -DTARGET_ARCH=x86_64-w64-mingw32 -DGCC_ARCH=x86-64 \
          -DSINGLE_SOURCE_LOCATION="$WORK/packages" -DRUSTUP_LOCATION="$WORK/rustup" \
          -G Ninja -B "$WORK/build64" -S "$WORK/src"
fi
cd "$WORK/build64"
ninja gcc
# Fresh mpv clone + patch on every run: drop its source and all of its
# ExternalProject state together (removing only the source leaves the
# "already cloned" stamp behind and the build runs on an empty folder).
rm -rf "$WORK/packages/mpv" "$WORK/build64/packages/mpv-prefix"
# The toolchain's packaging step afterwards copies files this older mpv
# doesn't have (etc/mpv-register.bat) and fails; the DLL is already built by
# then, so take it straight from the build directory instead.
ninja mpv || true
BUILT="$WORK/build64/packages/mpv-prefix/src/mpv-build"
if [ ! -f "$BUILT/libmpv-2.dll" ] || [ "$BUILT/libmpv-2.dll" -ot "$WORK/packages/mpv/video/filter/vf_dlssfg.c" ]; then
    echo "mpv build failed; see $WORK/build64/packages/mpv-prefix/src/mpv-stamp/mpv-build-out.log" >&2
    exit 1
fi
# The headers are not copied: the version is pinned, so deps/libmpv's match.
mkdir -p "$OUT"
cp "$BUILT/libmpv-2.dll" "$BUILT/libmpv.dll.a" "$OUT/"
echo "libmpv with vf_dlssfg: $OUT/libmpv-2.dll"
