#!/usr/bin/env bash
# Build zm-next's Debian packages. Run inside the image from Dockerfile.build:
#
#   docker build -t zm-next-build -f packaging/linux/Dockerfile.build packaging/linux
#   docker run --rm -v "$PWD":/src:ro -v "$PWD/dist":/out zm-next-build \
#       /src/packaging/linux/build-packages.sh
#
# Writes to /out (override with OUT=):
#
#   zm-next_<v>_<arch>.deb             zm-core, the plugins that need no ONNX Runtime,
#                                      FFmpeg 7, the zm-api drop-in
#   zm-next-plugins-ai_<v>_<arch>.deb  the detectors and ONNX Runtime
#   zm-next-dev_<v>_all.deb            the plugin dev kit (sdk/README.md)
#
# Everything installs under /usr/lib/zm-next, the tree zm-core expects:
#
#   zm-core  wl_dump
#   lib/                    FFmpeg and ONNX Runtime, found through RUNPATH only
#   plugins/<kind>/         one folder per plugin
#   plugins-third-party/    for packages from other authors
#
# zm-next provides zm-next-plugin-abi-<n>. Every plugin package depends on it,
# ours and anyone else's, so apt refuses a plugin built for another plugin ABI.
#
# CPU only. The CUDA build (decode_detect on NVDEC, zm-infer) is not packaged yet.
set -euo pipefail

SRC="${SRC:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
OUT="${OUT:-/out}"
BUILD="${BUILD:-/tmp/zm-next-build}"
STAGE="${STAGE:-/tmp/zm-next-stage}"
FFMPEG="${FFMPEG:-/opt/zm-ffmpeg}"
ORT="${ORT:-/opt/onnxruntime}"
MAINTAINER="${MAINTAINER:-Steve Gilvarry <SteveGilvarry@users.noreply.github.com>}"
HOMEPAGE="https://github.com/SteveGilvarry/zm-next"

# The plugins that link ONNX Runtime. They and the runtime go in their own
# package: together they are most of the download, and a recorder that only
# detects motion needs neither.
AI_KINDS="audio_detect decode_detect detect_onnx detect_openvocab detect_pose detect_seg lpr recognize_face"
# Built for the tests, not for a pipeline anyone runs.
SKIP_KINDS="hello"
BUNDLE_SYSTEM_LIBS="${BUNDLE_SYSTEM_LIBS:-libx264}"

step() { printf '\n==> %s\n' "$*"; }
fail() { printf 'build-packages: %s\n' "$*" >&2; exit 1; }

step "build (Release, portable)"
export PKG_CONFIG_PATH="$FFMPEG/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
cmake -S "$SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DZM_PORTABLE=ON -DONNXRUNTIME_ROOT="$ORT"
cmake --build "$BUILD" -j"$(nproc)"
if [ "${SKIP_TESTS:-0}" != 1 ]; then
    step "test"
    ctest --test-dir "$BUILD" --output-on-failure -j4
fi

# What this build is, from the binary itself.
catalog="$("$BUILD/zm-core" --catalog)"
VERSION="$(printf '%s' "$catalog" | python3 -c 'import json,sys; print(json.load(sys.stdin)["zm_next"]["version"])')"
ABI="$(printf '%s' "$catalog" | python3 -c 'import json,sys; print(json.load(sys.stdin)["zm_next"]["plugin_abi"])')"
ARCH="$(dpkg --print-architecture)"
AVCODEC="$(pkg-config --modversion libavcodec | cut -d. -f1)"
step "zm-next $VERSION, plugin ABI $ABI, libavcodec $AVCODEC, $ARCH"

rm -rf "$STAGE"
core="$STAGE/zm-next"
ai="$STAGE/zm-next-plugins-ai"
dev="$STAGE/zm-next-dev"
tree=usr/lib/zm-next
mkdir -p "$core/$tree/lib" "$core/$tree/plugins" "$core/$tree/plugins-third-party" "$core/usr/bin" \
         "$ai/$tree/lib" "$ai/$tree/plugins" "$OUT"

step "stage"
install -m 0755 "$BUILD/zm-core" "$BUILD/wl_dump" "$core/$tree/"
# zm-core finds its plugins beside the real file, so a link on PATH works.
ln -s ../lib/zm-next/zm-core "$core/usr/bin/zm-core"
# For zm-api up to 3.0.0-alpha.3, which reads this list and not `zm-core --catalog`.
install -m 0644 "$BUILD/plugins/manifest.json" "$core/$tree/plugins/"

# Shared libraries by their soname files only: no .so links, no .a, no pkg-config.
cp -a "$FFMPEG"/lib/lib*.so.* "$core/$tree/lib/"
cp -a "$ORT"/lib/libonnxruntime.so.* "$ai/$tree/lib/"
# System libraries whose soname differs between the systems these packages are
# for (libx264 is .164 on Ubuntu 24.04 and Debian 13, newer on Ubuntu 26.04)
# come along too, so one package installs on all of them.
bundled_from=""
for name in $BUNDLE_SYSTEM_LIBS; do
    lib="$(ldd "$FFMPEG"/lib/libavcodec.so.[0-9]* | awk -v n="$name" '$1 ~ "^"n"\\.so" {print $3; exit}')"
    [ -n "$lib" ] || fail "libavcodec does not link $name"
    install -m 0755 "$lib" "$core/$tree/lib/$(basename "$lib")"
    # dpkg would still name the system package it came from as a dependency.
    owner="$({ dpkg -S "$(realpath "$lib")" "$lib" 2> /dev/null || true; } | head -1 | cut -d: -f1)"
    [ -n "$owner" ] || fail "no package owns $lib"
    bundled_from="$bundled_from -x$owner"
    echo "bundled $(basename "$lib") from $owner"
done

kinds=""
for dir in "$BUILD"/plugins/*/; do
    kind="$(basename "$dir")"
    [ -f "$dir/plugin.json" ] && [ -f "$dir/$kind.so" ] || continue
    case " $SKIP_KINDS " in *" $kind "*) continue ;; esac
    case " $AI_KINDS " in *" $kind "*) to="$ai" ;; *) to="$core" ;; esac
    install -d "$to/$tree/plugins/$kind"
    install -m 0644 "$dir/$kind.so" "$dir/plugin.json" "$to/$tree/plugins/$kind/"
    [ -f "$dir/$kind.schema.json" ] && install -m 0644 "$dir/$kind.schema.json" "$to/$tree/plugins/$kind/"
    kinds="$kinds $kind"
done
[ -n "$kinds" ] || fail "no plugins in $BUILD/plugins"
echo "plugins:$kinds"

# Each binary looks for the bundled libraries where they will be installed and
# nowhere in the build machine. RUNPATH covers only an object's own
# dependencies, so the bundled libraries need one too, to find each other.
strip --strip-unneeded "$core/$tree/zm-core" "$core/$tree/wl_dump"
patchelf --set-rpath '$ORIGIN/lib' "$core/$tree/zm-core" "$core/$tree/wl_dump"
for so in "$core/$tree"/plugins/*/*.so "$ai/$tree"/plugins/*/*.so; do
    strip --strip-unneeded "$so"
    patchelf --set-rpath '$ORIGIN:$ORIGIN/../../lib' "$so"
done
for so in "$core/$tree"/lib/*.so.* "$ai/$tree"/lib/*.so.*; do
    [ -L "$so" ] && continue
    patchelf --set-rpath '$ORIGIN' "$so"
done

# zm-api starts the worker it is pointed at. EnvironmentFile wins over
# Environment in systemd, so /etc/zm-api/zm-api.env can still say otherwise.
install -d "$core/usr/lib/systemd/system/zm-api.service.d"
cat > "$core/usr/lib/systemd/system/zm-api.service.d/20-zm-next.conf" <<EOF
# Installed by the zm-next package: the worker zm-api runs for a zm-next monitor.
[Service]
Environment=APP_ZMNEXT__WORKER__BINARY=/usr/lib/zm-next/zm-core
EOF

cmake --install "$BUILD" --prefix "$dev/usr" --component devkit > /dev/null

copyright() {   # <stage dir> <package> <extra text>
    install -d "$1/usr/share/doc/$2"
    {
        echo "zm-next: AGPL-3.0-or-later, see /usr/share/common-licenses or $HOMEPAGE/blob/main/LICENSE"
        echo "A commercial licence is available: $HOMEPAGE/blob/main/LICENSE-COMMERCIAL.md"
        [ -z "$3" ] || printf '\n%s\n' "$3"
    } > "$1/usr/share/doc/$2/copyright"
}
copyright "$core" zm-next "Bundled in /usr/lib/zm-next/lib: FFmpeg $(pkg-config --modversion libavformat | sed 's/^/libavformat /'), built with
--enable-gpl --enable-libx264 and so under the GNU GPL version 2 or later. Source: https://ffmpeg.org/releases/
Also there: $BUNDLE_SYSTEM_LIBS, copied from the Ubuntu packages of the build system (GNU GPL version 2
or later; source from Ubuntu, \"apt-get source\")."
copyright "$ai" zm-next-plugins-ai "Bundled in /usr/lib/zm-next/lib: ONNX Runtime, MIT licence, as released at
https://github.com/microsoft/onnxruntime/releases"
copyright "$dev" zm-next-dev ""

# Depends on the system libraries the staged binaries link, as dpkg works them
# out. The bundled ones are found with -l and belong to no package.
shlibdeps() {   # <stage dir>: prints the Depends value
    local work files
    work="$(mktemp -d)"
    mkdir "$work/debian"
    printf 'Source: zm-next\n\nPackage: zm-next\nArchitecture: any\n' > "$work/debian/control"
    files="$(find "$1/$tree" -type f \( -name '*.so' -o -name '*.so.*' -o -perm -u+x \) -exec sh -c 'file -b "$1" | grep -q ELF' _ {} \; -print)"
    # shellcheck disable=SC2086
    (cd "$work" && dpkg-shlibdeps -O --ignore-missing-info $bundled_from \
        -l"$core/$tree/lib" -l"$ai/$tree/lib" $files 2>/dev/null) | sed -n 's/^shlibs:Depends=//p'
    rm -rf "$work"
}

control() {   # <stage dir> <package> <arch> <depends> <provides> <recommends> <summary> <description...>
    local dir="$1" pkg="$2" arch="$3" depends="$4" provides="$5" recommends="$6" summary="$7"
    shift 7
    install -d "$dir/DEBIAN"
    {
        echo "Package: $pkg"
        echo "Version: $VERSION"
        echo "Architecture: $arch"
        echo "Maintainer: $MAINTAINER"
        echo "Installed-Size: $(du -sk --exclude=DEBIAN "$dir" | cut -f1)"
        [ -z "$depends" ] || echo "Depends: $depends"
        [ -z "$recommends" ] || echo "Recommends: $recommends"
        [ -z "$provides" ] || echo "Provides: $provides"
        echo "Section: video"
        echo "Priority: optional"
        echo "Homepage: $HOMEPAGE"
        echo "Description: $summary"
        printf ' %s\n' "$@"
    } > "$dir/DEBIAN/control"
}

step "package"
control "$core" zm-next "$ARCH" "$(shlibdeps "$core")" \
    "zm-next-plugin-abi-$ABI, zm-next-libavcodec-$AVCODEC" "zm-next-plugins-ai" \
    "plugin-based video pipeline engine for ZoneMinder" \
    "zm-core runs one camera's pipeline: capture, decode, motion, detection," \
    "recording. zm-api starts one per monitor. This package has zm-core, FFmpeg 7" \
    "and the plugins that need no ONNX Runtime." \
    "." \
    "It provides zm-next-plugin-abi-$ABI, which every plugin package depends on."
# Not a restart: a new zm-next is used by each monitor's worker when that
# worker next starts. The reload only makes systemd read the drop-in.
cat > "$core/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ -d /run/systemd/system ]; then systemctl daemon-reload || true; fi
EOF
cp "$core/DEBIAN/postinst" "$core/DEBIAN/postrm"
chmod 0755 "$core/DEBIAN/postinst" "$core/DEBIAN/postrm"

ai_deps="$(shlibdeps "$ai")"
control "$ai" zm-next-plugins-ai "$ARCH" \
    "zm-next (>= $VERSION), zm-next-plugin-abi-$ABI, zm-next-libavcodec-$AVCODEC${ai_deps:+, $ai_deps}" "" "" \
    "object, face, plate and sound detection plugins for zm-next" \
    "The zm-next plugins that run ONNX models on the CPU, with ONNX Runtime." \
    "Models are not included."

control "$dev" zm-next-dev all "cmake (>= 3.19), python3" "" "" \
    "build zm-next plugins outside the zm-next tree" \
    "The plugin interface header, find_package(zm-next) with zm_plugin()," \
    "the schema checker and a template plugin. Built for plugin ABI $ABI." \
    "The guide is /usr/share/zm-next/sdk/README.md."

for dir in "$core" "$ai" "$dev"; do
    (cd "$dir" && find . -type f ! -path './DEBIAN/*' -printf '%P\n' | sort | xargs md5sum > DEBIAN/md5sums)
    fakeroot dpkg-deb --build -Zxz "$dir" "$OUT" > /dev/null
done
ls -l "$OUT"/*.deb
