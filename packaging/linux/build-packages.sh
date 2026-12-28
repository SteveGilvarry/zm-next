#!/usr/bin/env bash
# Build zm-next's Linux packages. Run inside the image from Dockerfile.build:
#
#   docker build -t zm-next-build -f packaging/linux/Dockerfile.build packaging/linux
#   docker run --rm -v "$PWD":/src:ro -v "$PWD/dist":/out zm-next-build \
#       /src/packaging/linux/build-packages.sh
#
# One build, on the oldest system zm-api supports, wrapped three ways. Writes to
# /out (override with OUT=) a .deb, an .rpm and an Arch .pkg.tar.zst of each of:
#
#   zm-next             zm-core and the plugins that need no ONNX Runtime
#   zm-next-ffmpeg      FFmpeg 7 and x264, the only GPL code, on its own so a
#                       build under other terms can take its place
#   zm-next-plugins-ai  the detectors and ONNX Runtime
#   zm-next-dev         the plugin dev kit (sdk/README.md); zm-next-devel as an rpm
#
# Everything installs under /usr/lib/zm-next, the tree zm-core expects:
#
#   zm-core  wl_dump
#   lib/                    FFmpeg and ONNX Runtime, found through RUNPATH only
#   plugins/<kind>/         one folder per plugin
#   plugins-third-party/    for packages from other authors
#
# zm-next provides zm-next-plugin-abi-<n>. Every plugin package depends on it,
# ours and anyone else's, so the package manager refuses a plugin built for
# another plugin ABI. zm-next-ffmpeg provides zm-next-libavcodec-<n> the same way.
#
# FORMATS="deb rpm arch" picks which to write. CPU only: the CUDA build
# (decode_detect on NVDEC, zm-infer) is not packaged yet.
set -euo pipefail

SRC="${SRC:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
OUT="${OUT:-/out}"
BUILD="${BUILD:-/tmp/zm-next-build}"
STAGE="${STAGE:-/tmp/zm-next-stage}"
WORK="${WORK:-/tmp/zm-next-pack}"
FFMPEG="${FFMPEG:-/opt/zm-ffmpeg}"
ORT="${ORT:-/opt/onnxruntime}"
FORMATS="${FORMATS:-deb rpm arch}"
MAINTAINER="${MAINTAINER:-Steve Gilvarry <SteveGilvarry@users.noreply.github.com>}"
HOMEPAGE="https://github.com/SteveGilvarry/zm-next"
RELEASE="${RELEASE:-1}"

# The plugins that link ONNX Runtime. They and the runtime go in their own
# package: together they are most of the download, and a recorder that only
# detects motion needs neither.
AI_KINDS="audio_detect decode_detect detect_onnx detect_openvocab detect_pose detect_seg lpr recognize_face"
# Built for the tests, not for a pipeline anyone runs.
SKIP_KINDS="hello"

step() { printf '\n==> %s\n' "$*"; }
fail() { printf 'build-packages: %s\n' "$*" >&2; exit 1; }

step "build (Release, portable)"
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
AVCODEC="$(pkg-config --modversion libavcodec | cut -d. -f1)"
GLIBC="$(rpm -q --qf '%{version}' glibc)"
case "$VERSION" in *[!0-9.]*) fail "version $VERSION has a part the three package formats order differently; decide how to write it first" ;; esac
case "$(uname -m)" in
    x86_64)  DEB_ARCH=amd64 RPM_ARCH=x86_64 PAC_ARCH=x86_64 ;;
    aarch64) DEB_ARCH=arm64 RPM_ARCH=aarch64 PAC_ARCH=aarch64 ;;
    *) fail "no package names for $(uname -m)" ;;
esac
step "zm-next $VERSION, plugin ABI $ABI, libavcodec $AVCODEC, $(uname -m), C library $GLIBC"

# ---- the four trees -------------------------------------------------------

rm -rf "$STAGE" "$WORK"
core="$STAGE/zm-next"
ffmpeg="$STAGE/zm-next-ffmpeg"
ai="$STAGE/zm-next-plugins-ai"
dev="$STAGE/zm-next-dev"
tree=usr/lib/zm-next
mkdir -p "$core/$tree/plugins" "$core/$tree/plugins-third-party" "$core/usr/bin" \
         "$ffmpeg/$tree/lib" "$ai/$tree/lib" "$ai/$tree/plugins" "$OUT" "$WORK"

step "stage"
install -m 0755 "$BUILD/zm-core" "$BUILD/wl_dump" "$core/$tree/"
# zm-core finds its plugins beside the real file, so a link on PATH works.
ln -s ../lib/zm-next/zm-core "$core/usr/bin/zm-core"
# For zm-api up to 3.0.0-alpha.3, which reads this list and not `zm-core --catalog`.
install -m 0644 "$BUILD/plugins/manifest.json" "$core/$tree/plugins/"

# Shared libraries by their soname files only: no .so links, no .a, no pkg-config.
cp -a "$FFMPEG"/lib/lib*.so.* "$ffmpeg/$tree/lib/"
cp -a "$ORT"/lib/libonnxruntime.so.* "$ai/$tree/lib/"

kinds=""
for dir in "$BUILD"/plugins/*/; do
    kind="$(basename "$dir")"
    [ -f "$dir/plugin.json" ] && [ -f "$dir/$kind.so" ] || continue
    case " $SKIP_KINDS " in *" $kind "*) continue ;; esac
    case " $AI_KINDS " in *" $kind "*) to="$ai" ;; *) to="$core" ;; esac
    install -d "$to/$tree/plugins/$kind"
    # Executable, as shared libraries are on rpm systems: rpm reads what a file
    # links only if it is.
    install -m 0755 "$dir/$kind.so" "$to/$tree/plugins/$kind/"
    install -m 0644 "$dir/plugin.json" "$to/$tree/plugins/$kind/"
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
for so in "$ffmpeg/$tree"/lib/*.so.* "$ai/$tree"/lib/*.so.*; do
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

copyright() {   # <stage dir> <package>; the text on stdin
    install -d "$1/usr/share/doc/$2"
    cat > "$1/usr/share/doc/$2/copyright"
}
ours="zm-next: GNU Affero General Public License version 3, $HOMEPAGE/blob/main/LICENSE
A commercial licence is available: $HOMEPAGE/blob/main/LICENSE-COMMERCIAL.md"
copyright "$core" zm-next <<< "$ours"
copyright "$dev" zm-next-dev <<< "$ours"
copyright "$ai" zm-next-plugins-ai <<EOF
$ours

Also in this package, in /usr/lib/zm-next/lib: ONNX Runtime, MIT licence, as
released at https://github.com/microsoft/onnxruntime/releases
EOF
copyright "$ffmpeg" zm-next-ffmpeg <<EOF
This package is FFmpeg and x264 as zm-next uses them, and nothing of zm-next's
own. Both are under the GNU General Public License, version 2 or later. They
were built from unchanged sources:

$(cat "$FFMPEG/SOURCES")

The build recipe is packaging/linux/Dockerfile.build in $HOMEPAGE
EOF

# ---- what each package is -------------------------------------------------

PACKAGES="core ffmpeg ai dev"
declare -A DIR NAME LICENSE SUMMARY DESC REQ PROV REC
DIR=([core]="$core" [ffmpeg]="$ffmpeg" [ai]="$ai" [dev]="$dev")
NAME=([core]=zm-next [ffmpeg]=zm-next-ffmpeg [ai]=zm-next-plugins-ai [dev]=zm-next-dev)
LICENSE=([core]=AGPL-3.0-only [ffmpeg]=GPL-2.0-or-later [ai]="AGPL-3.0-only AND MIT" [dev]=AGPL-3.0-only)
# REQ, PROV and REC name other packages, ours or the virtual ones; "name>=version"
# asks for a version. The system libraries a package links are worked out below.
REQ=([core]="zm-next-libavcodec-$AVCODEC"
     [ffmpeg]=""
     [ai]="zm-next>=$VERSION zm-next-plugin-abi-$ABI zm-next-libavcodec-$AVCODEC"
     [dev]="cmake>=3.19 python3")
PROV=([core]="zm-next-plugin-abi-$ABI" [ffmpeg]="zm-next-libavcodec-$AVCODEC" [ai]="" [dev]="")
REC=([core]="zm-next-plugins-ai" [ffmpeg]="" [ai]="" [dev]="")
SUMMARY=([core]="plugin-based video pipeline engine for ZoneMinder"
         [ffmpeg]="FFmpeg $(pkg-config --modversion libavformat | sed 's/^/libavformat /') and x264, built for zm-next"
         [ai]="object, face, plate and sound detection plugins for zm-next"
         [dev]="build zm-next plugins outside the zm-next tree")
DESC=([core]="zm-core runs one camera's pipeline: capture, decode, motion, detection,
recording. zm-api starts one per monitor. This package has zm-core and the
plugins that need no ONNX Runtime.

It provides zm-next-plugin-abi-$ABI, which every plugin package depends on."
      [ffmpeg]="The FFmpeg libraries zm-next loads, with VAAPI decode and the x264 encoder.
They live in /usr/lib/zm-next/lib and nothing else on the system sees them.
This is the only part of zm-next under the GNU GPL."
      [ai]="The zm-next plugins that run ONNX models on the CPU, with ONNX Runtime.
Models are not included."
      [dev]="The plugin interface header, find_package(zm-next) with zm_plugin(),
the schema checker and a template plugin. Built for plugin ABI $ABI.
The guide is /usr/share/zm-next/sdk/README.md.")

arch_dependent() { [ "$1" != dev ]; }

# ---- the system libraries each package needs -------------------------------
#
# rpm reads them from the files itself and names them by soname, which is the
# same on every rpm system. dpkg and pacman want package names, and those come
# from this table. A library that is not in it stops the build: add it here and
# to the systems test-packages.sh runs on.

ours_so="$(find "$STAGE" \( -type f -o -type l \) \( -name '*.so' -o -name '*.so.*' \) -printf '%f\n' | sort -u)"
elf_files() { find "$1" -type f -exec sh -c 'file -b "$1" | grep -q "^ELF"' _ {} \; -print; }
needed() {      # <stage dir>: sonames it links that are not in these packages
    local files
    files="$(elf_files "$1")"
    [ -n "$files" ] || return 0
    # shellcheck disable=SC2086
    readelf -d $files | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u | grep -vxFf <(printf '%s\n' "$ours_so") || true
}
deb_owner() {
    case "$1" in
        libc.so.6|libm.so.6|libdl.so.2|libpthread.so.0|librt.so.1|ld-linux*) echo "libc6 (>= $GLIBC)" ;;
        libstdc++.so.6)    echo "libstdc++6 (>= 11)" ;;
        libgcc_s.so.1)     echo "libgcc-s1" ;;
        libz.so.1)         echo "zlib1g" ;;
        libva.so.2)        echo "libva2" ;;
        libva-drm.so.2)    echo "libva-drm2" ;;
        libdrm.so.2)       echo "libdrm2" ;;
        libgnutls.so.30)   echo "libgnutls30" ;;
        libmosquitto.so.1) echo "libmosquitto1" ;;
        libcurl.so.4)      echo "libcurl4" ;;
        *) return 1 ;;
    esac
}
pac_owner() {
    case "$1" in
        libc.so.6|libm.so.6|libdl.so.2|libpthread.so.0|librt.so.1|ld-linux*) echo "glibc>=$GLIBC" ;;
        libstdc++.so.6|libgcc_s.so.1) echo "gcc-libs" ;;
        libz.so.1)         echo "zlib" ;;
        libva.so.2|libva-drm.so.2) echo "libva" ;;
        libdrm.so.2)       echo "libdrm" ;;
        libgnutls.so.30)   echo "gnutls" ;;
        libmosquitto.so.1) echo "mosquitto" ;;
        libcurl.so.4)      echo "curl" ;;
        *) return 1 ;;
    esac
}
declare -A DEB_LIBS PAC_LIBS
for key in $PACKAGES; do
    DEB_LIBS[$key]="" PAC_LIBS[$key]=""
    for so in $(needed "${DIR[$key]}"); do
        d="$(deb_owner "$so")" && p="$(pac_owner "$so")" \
            || fail "${NAME[$key]} links $so, and no package is named for it in deb_owner and pac_owner"
        case ", ${DEB_LIBS[$key]}, " in *", $d, "*) ;; *) DEB_LIBS[$key]="${DEB_LIBS[$key]:+${DEB_LIBS[$key]}, }$d" ;; esac
        case " ${PAC_LIBS[$key]} " in *" $p "*) ;; *) PAC_LIBS[$key]="${PAC_LIBS[$key]:+${PAC_LIBS[$key]} }$p" ;; esac
    done
    echo "${NAME[$key]} needs: ${DEB_LIBS[$key]:-nothing from the system}"
done

# Not a restart: a new zm-next is used by each monitor's worker when that worker
# next starts. The reload only makes systemd read the drop-in, or forget it.
RELOAD='if [ -d /run/systemd/system ]; then systemctl daemon-reload || true; fi'

# ---- .deb -----------------------------------------------------------------

pack_deb() {    # <key>
    local key="$1" name="${NAME[$1]}" dir="$WORK/deb/${NAME[$1]}" arch=all depends="" dep
    arch_dependent "$key" && arch="$DEB_ARCH"
    mkdir -p "$WORK/deb" && cp -a "${DIR[$key]}" "$dir" && mkdir "$dir/DEBIAN"
    for dep in ${REQ[$key]}; do
        case "$dep" in *">="*) dep="${dep%%>=*} (>= ${dep#*>=})" ;; esac
        depends="${depends:+$depends, }$dep"
    done
    [ -z "${DEB_LIBS[$key]}" ] || depends="${depends:+$depends, }${DEB_LIBS[$key]}"
    {
        echo "Package: $name"
        echo "Version: $VERSION-$RELEASE"
        echo "Architecture: $arch"
        echo "Maintainer: $MAINTAINER"
        echo "Installed-Size: $(du -sk --exclude=DEBIAN "$dir" | cut -f1)"
        [ -z "$depends" ] || echo "Depends: $depends"
        [ -z "${REC[$key]}" ] || echo "Recommends: ${REC[$key]// /, }"
        [ -z "${PROV[$key]}" ] || echo "Provides: ${PROV[$key]// /, }"
        echo "Section: video"
        echo "Priority: optional"
        echo "Homepage: $HOMEPAGE"
        echo "Description: ${SUMMARY[$key]}"
        printf '%s\n' "${DESC[$key]}" | sed 's/^$/./; s/^/ /'
    } > "$dir/DEBIAN/control"
    if [ "$key" = core ]; then
        printf '#!/bin/sh\nset -e\n%s\n' "$RELOAD" > "$dir/DEBIAN/postinst"
        cp "$dir/DEBIAN/postinst" "$dir/DEBIAN/postrm"
        chmod 0755 "$dir/DEBIAN/postinst" "$dir/DEBIAN/postrm"
    fi
    (cd "$dir" && find . -type f ! -path './DEBIAN/*' -printf '%P\n' | sort | xargs md5sum > DEBIAN/md5sums)
    dpkg-deb --root-owner-group -Zxz --build "$dir" "$OUT" > /dev/null
}

# ---- .rpm -----------------------------------------------------------------

pack_rpm() {    # <key>
    local key="$1" name="${NAME[$1]}" spec="$WORK/rpm/${NAME[$1]}.spec" dep private path
    [ "$key" = dev ] && name=zm-next-devel
    mkdir -p "$WORK/rpm"
    # The bundled libraries are private: no other package may be given them as
    # what it asked for, and ours must not ask the system for them.
    private="$(printf '%s\n' "$ours_so" | sed 's/\.so.*//; s/[.+]/\\\\&/g' | sort -u | paste -sd'|')"
    {
        echo "%global __os_install_post %{nil}"
        echo "%global debug_package %{nil}"
        echo "%global _build_id_links none"
        echo "%global __provides_exclude_from ^/usr/lib/zm-next/.*\$"
        # cmake-filesystem is what Rocky's rpm asks for on seeing CMake files.
        # Only Rocky and Fedora have a package of that name; cmake itself is
        # asked for by name below.
        echo "%global __requires_exclude ^(($private)\\\\.so|cmake-filesystem\$)"
        echo "Name: $name"
        echo "Version: $VERSION"
        echo "Release: $RELEASE"
        echo "Summary: ${SUMMARY[$key]}"
        echo "License: ${LICENSE[$key]}"
        echo "URL: $HOMEPAGE"
        echo "Packager: $MAINTAINER"
        arch_dependent "$key" || echo "BuildArch: noarch"
        for dep in ${REQ[$key]}; do
            case "$dep" in *">="*) dep="${dep%%>=*} >= ${dep#*>=}" ;; esac
            echo "Requires: $dep"
        done
        for dep in ${PROV[$key]}; do echo "Provides: $dep"; done
        for dep in ${REC[$key]}; do echo "Recommends: $dep"; done
        printf '\n%%description\n%s\n' "${DESC[$key]}"
        printf '\n%%install\ncp -a %s/. %%{buildroot}/\n' "${DIR[$key]}"
        [ "$key" != core ] || printf '\n%%post\n%s\n\n%%postun\n%s\n' "$RELOAD" "$RELOAD"
        printf '\n%%files\n%%defattr(-,root,root,-)\n'
        # Every file, and the folders that are zm-next's alone.
        (cd "${DIR[$key]}" && find . -mindepth 1 | sort) | while IFS= read -r path; do
            path="${path#.}"
            if [ -d "${DIR[$key]}$path" ] && [ ! -L "${DIR[$key]}$path" ]; then
                case "$path" in *zm-next*|*zm-api.service.d*) echo "%dir \"$path\"" ;; esac
            else
                echo "\"$path\""
            fi
        done
    } > "$spec"
    rpmbuild -bb --quiet --define "_topdir $WORK/rpm/top" --define "_rpmdir $OUT" \
        --define '_rpmfilename %%{NAME}-%%{VERSION}-%%{RELEASE}.%%{ARCH}.rpm' "$spec" \
        > "$WORK/rpm/$name.log" 2>&1 || { cat "$WORK/rpm/$name.log" >&2; fail "rpmbuild $name"; }
}

# ---- Arch -----------------------------------------------------------------
#
# The same layout makepkg writes: .PKGINFO, .MTREE and the files, in a zstd tar.

pack_arch() {   # <key>
    local key="$1" name="${NAME[$1]}" dir="$WORK/arch/${NAME[$1]}" arch=any dep extra=""
    arch_dependent "$key" && arch="$PAC_ARCH"
    mkdir -p "$WORK/arch" && cp -a "${DIR[$key]}" "$dir"
    {
        echo "pkgname = $name"
        echo "pkgbase = zm-next"
        echo "pkgver = $VERSION-$RELEASE"
        echo "pkgdesc = ${SUMMARY[$key]}"
        echo "url = $HOMEPAGE"
        echo "builddate = $(date +%s)"
        echo "packager = $MAINTAINER"
        echo "size = $(du -sb "$dir" | cut -f1)"
        echo "arch = $arch"
        echo "license = ${LICENSE[$key]}"
        for dep in ${PROV[$key]}; do echo "provides = $dep"; done
        for dep in ${REQ[$key]}; do
            [ "$dep" = python3 ] && dep=python
            echo "depend = $dep"
        done
        for dep in ${PAC_LIBS[$key]}; do echo "depend = $dep"; done
        for dep in ${REC[$key]}; do echo "optdepend = $dep"; done
    } > "$dir/.PKGINFO"
    if [ "$key" = core ]; then
        printf 'post_install() {\n    %s\n}\npost_upgrade() {\n    post_install\n}\npost_remove() {\n    post_install\n}\n' \
            "$RELOAD" > "$dir/.INSTALL"
        extra=.INSTALL
    fi
    (
        cd "$dir"
        # shellcheck disable=SC2086
        LANG=C bsdtar -czf .MTREE --format=mtree --uid 0 --gid 0 \
            --options='!all,use-set,type,uid,gid,mode,time,size,md5,sha256,link' .PKGINFO $extra usr
        # shellcheck disable=SC2086
        LANG=C bsdtar -cf - --uid 0 --gid 0 --uname root --gname root .MTREE .PKGINFO $extra usr \
            | zstd -q -19 -T0 -o "$OUT/$name-$VERSION-$RELEASE-$arch.pkg.tar.zst" --force
    )
}

step "package"
for key in $PACKAGES; do
    for format in $FORMATS; do "pack_$format" "$key"; done
done
ls -l "$OUT"
