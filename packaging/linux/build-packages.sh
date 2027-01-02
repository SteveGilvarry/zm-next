#!/usr/bin/env bash
# Build zm-next's packages for the system this runs on, against that system's
# own FFmpeg. Run as root in a clean container of the target system:
#
#   docker run --rm -v "$PWD":/src:ro -v "$PWD/dist":/out debian:13 \
#       /src/packaging/linux/build-packages.sh
#
# It installs what the build needs, builds, runs the tests, and writes the
# packages for that system to /out/<system> (debian-13, rocky-9, ...): .deb on
# Debian and Ubuntu, .rpm on Rocky, Fedora and openSUSE, .pkg.tar.zst on Arch.
#
#   zm-next             zm-core and the plugins that need no ONNX Runtime
#   zm-next-plugins-ai  the detectors and ONNX Runtime
#   zm-next-dev         the plugin dev kit (sdk/README.md); zm-next-devel as an rpm
#
# FFmpeg is the system's: the one ZoneMinder itself uses there. On Rocky and
# Fedora that is RPM Fusion's and on openSUSE Packman's, since those
# distributions' own cannot decode H.264 or H.265 in software. It has to be 6.1
# or later, which leaves out Ubuntu 22.04. ONNX Runtime is Microsoft's release,
# shipped inside zm-next-plugins-ai, because few systems package it and the
# detectors are tested against one version.
#
# Everything installs under /usr/lib/zm-next, the tree zm-core expects:
#
#   zm-core  wl_dump  zm-redact
#   lib/                    ONNX Runtime, found through RUNPATH only
#   plugins/<kind>/         one folder per plugin
#   plugins-third-party/    for packages from other authors
#
# except /usr/share/zm-next: the dev kit, and in zm-next-plugins-ai the script
# that downloads the model for audio_detect.
#
# zm-next provides zm-next-plugin-abi-<n>. Every plugin package depends on it,
# ours and anyone else's, so the package manager refuses a plugin built for
# another plugin ABI.
#
# CUDA=1 makes the NVIDIA build instead (decode on NVDEC, detection on the GPU,
# zm-infer), for Ubuntu 24.04 on x86-64, into /out/ubuntu-24.04-cuda:
#
#   zm-next-cuda             takes the place of zm-next
#   zm-next-plugins-ai-cuda  takes the place of zm-next-plugins-ai; has zm-infer
#                            and ONNX Runtime's GPU release
#
# The two sets differ in zm-core (it reports the cuda backend), decode_ffmpeg
# (it waits for NVDEC surfaces) and everything that links ONNX Runtime, so they
# are two builds and not one build with an add-on. Each -cuda package provides
# and conflicts with the package it replaces. The CUDA libraries are not in the
# packages: they are dependencies, on the packages in NVIDIA's own repository
# (developer.download.nvidia.com/compute/cuda/repos). The driver is not a
# dependency, since a container is given it by its host.
set -euo pipefail

SRC="${SRC:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
OUT="${OUT:-/out}"
BUILD="${BUILD:-/tmp/zm-next-build}"
STAGE="${STAGE:-/tmp/zm-next-stage}"
WORK="${WORK:-/tmp/zm-next-pack}"
ORT="${ORT:-/opt/onnxruntime}"
ORT_VERSION="${ORT_VERSION:-1.24.1}"
MAINTAINER="${MAINTAINER:-Steve Gilvarry <SteveGilvarry@users.noreply.github.com>}"
HOMEPAGE="https://github.com/SteveGilvarry/zm-next"
RELEASE="${RELEASE:-1}"
CUDA="${CUDA:-0}"
# The CUDA release built against, as NVIDIA's package names spell it. The
# packages run on any 12.x that is already installed, and ask for this one
# when none is.
CUDA_PKG="${CUDA_PKG:-12-9}"

# The plugins that link ONNX Runtime. They and the runtime go in their own
# package: together they are most of the download, and a recorder that only
# detects motion needs neither.
AI_KINDS="audio_detect decode_detect detect_onnx detect_openvocab detect_pose detect_seg lpr recognize_face"
# Built for the tests, not for a pipeline anyone runs.
SKIP_KINDS="hello"

step() { printf '\n==> %s\n' "$*"; }
fail() { printf 'build-packages: %s\n' "$*" >&2; exit 1; }
quiet() { "$@" > /tmp/zm-next-deps.log 2>&1 || { tail -30 /tmp/zm-next-deps.log >&2; fail "$1 failed"; }; }

# ---- which system this is ----------------------------------------------------
#
# SYSTEM names the output folder, FORMAT the kind of package, TAG what goes in
# the package's release so that builds for two systems never share a file name.

. /etc/os-release
case "$ID" in
    debian|ubuntu) FORMAT=deb  SYSTEM="$ID-$VERSION_ID"        TAG="~$ID$VERSION_ID" ;;
    rocky|almalinux|rhel|centos)
                   FORMAT=rpm  SYSTEM="$ID-${VERSION_ID%%.*}"  TAG=".el${VERSION_ID%%.*}" ;;
    fedora)        FORMAT=rpm  SYSTEM="$ID-$VERSION_ID"        TAG=".fc$VERSION_ID" ;;
    opensuse-*)    FORMAT=rpm  SYSTEM="$ID"                    TAG=".${ID#opensuse-}" ;;
    arch)          FORMAT=arch SYSTEM=arch                     TAG="" ;;
    *) fail "no package recipe for $PRETTY_NAME" ;;
esac
case "$(uname -m)" in
    x86_64)  DEB_ARCH=amd64 PAC_ARCH=x86_64 ORT_ARCH=x64 ;;
    aarch64) DEB_ARCH=arm64 PAC_ARCH=aarch64 ORT_ARCH=aarch64 ;;
    *) fail "no package names for $(uname -m)" ;;
esac
FLAVOUR="" ORT_KIND=""
if [ "$CUDA" = 1 ]; then
    [ "$SYSTEM" = ubuntu-24.04 ] && [ "$DEB_ARCH" = amd64 ] ||
        fail "the CUDA build is packaged for Ubuntu 24.04 on x86-64 only, not $SYSTEM on $(uname -m)"
    FLAVOUR=-cuda ORT_KIND=-gpu
    CUDA_HOME="/usr/local/cuda-${CUDA_PKG/-/.}"
fi
OUT="$OUT/$SYSTEM$FLAVOUR"

# ---- what the build needs ------------------------------------------------------

if [ "${SKIP_DEPS:-0}" != 1 ]; then
    step "install build dependencies ($PRETTY_NAME)"
    case "$ID" in
        debian|ubuntu)
            export DEBIAN_FRONTEND=noninteractive
            quiet apt-get update
            quiet apt-get install -y --no-install-recommends \
                build-essential cmake pkg-config git ca-certificates curl python3 file patchelf dpkg-dev \
                ffmpeg libavformat-dev libavcodec-dev libavutil-dev libavfilter-dev libswscale-dev libswresample-dev \
                libxsimd-dev nlohmann-json3-dev libboost-dev libmosquitto-dev libcurl4-openssl-dev
            if [ "$CUDA" = 1 ]; then
                # From NVIDIA's repository: the CUDA compiler, and the runtime
                # library the plugins link with its headers. No GPU is needed
                # to build.
                quiet curl -fsSL -o /tmp/cuda-keyring.deb \
                    "https://developer.download.nvidia.com/compute/cuda/repos/ubuntu${VERSION_ID//./}/x86_64/cuda-keyring_1.1-1_all.deb"
                quiet dpkg -i /tmp/cuda-keyring.deb
                quiet apt-get update
                quiet apt-get install -y --no-install-recommends "cuda-nvcc-$CUDA_PKG" "cuda-cudart-dev-$CUDA_PKG"
                # With a GPU in the container the tests run on it, and ONNX
                # Runtime's CUDA provider needs the rest of the libraries.
                if [ -e /dev/nvidiactl ]; then
                    quiet apt-get install -y --no-install-recommends "libcublas-$CUDA_PKG" "libcufft-$CUDA_PKG" \
                        "libcurand-$CUDA_PKG" "cuda-nvrtc-$CUDA_PKG" libcudnn9-cuda-12
                    # NVIDIA's packages do not ask dpkg to refresh the loader's
                    # cache, so the libraries are installed and not found.
                    ldconfig
                fi
            fi ;;
        rocky|almalinux|rhel|centos)
            # EPEL, CRB and RPM Fusion: what ZoneMinder's own packages need here.
            el="${VERSION_ID%%.*}"
            quiet dnf -y install epel-release dnf-plugins-core
            quiet dnf config-manager --set-enabled crb
            quiet dnf -y install --nogpgcheck "https://mirrors.rpmfusion.org/free/el/rpmfusion-free-release-$el.noarch.rpm"
            # Rocky 9's own compiler is gcc 11, too old for the C++20 used.
            compiler=gcc-c++; [ "$el" -ge 10 ] || compiler="gcc-toolset-13-gcc-c++ gcc-toolset-13-binutils"
            # shellcheck disable=SC2086
            quiet dnf -y install --allowerasing $compiler make cmake pkgconf-pkg-config git python3 file patchelf \
                rpm-build ffmpeg ffmpeg-devel xsimd-devel json-devel boost-devel mosquitto-devel libcurl-devel
            [ "$el" -ge 10 ] || export PATH="/opt/rh/gcc-toolset-13/root/usr/bin:$PATH" CC=gcc CXX=g++ ;;
        fedora)
            quiet dnf -y install --nogpgcheck "https://mirrors.rpmfusion.org/free/fedora/rpmfusion-free-release-$VERSION_ID.noarch.rpm"
            quiet dnf -y install --allowerasing gcc-c++ make cmake pkgconf-pkg-config git python3 file patchelf \
                rpm-build ffmpeg ffmpeg-devel xsimd-devel json-devel boost-devel mosquitto-devel libcurl-devel ;;
        opensuse-*)
            # Packman is to openSUSE what RPM Fusion is to Rocky: the FFmpeg that
            # can decode H.264 and H.265. Its higher priority makes zypper take
            # FFmpeg from there.
            quiet zypper --non-interactive addrepo -cfp 90 \
                "https://ftp.gwdg.de/pub/linux/misc/packman/suse/openSUSE_Tumbleweed/Essentials/" packman-essentials
            quiet zypper --non-interactive --gpg-auto-import-keys refresh
            quiet zypper --non-interactive install --no-recommends gcc-c++ make cmake pkgconf git python3 file \
                patchelf rpm-build curl tar gzip ffmpeg \
                xsimd-devel nlohmann_json-devel libboost_headers-devel mosquitto-devel libcurl-devel
            # Tumbleweed carries several FFmpeg releases side by side. Build
            # against the one its ffmpeg command is.
            ff="ffmpeg-$(rpm -q --qf '%{version}' ffmpeg | cut -d. -f1)"
            quiet zypper --non-interactive install --no-recommends "$ff-libavformat-devel" "$ff-libavcodec-devel" \
                "$ff-libavutil-devel" "$ff-libavfilter-devel" "$ff-libswscale-devel" "$ff-libswresample-devel" ;;
        arch)
            quiet pacman -Syu --noconfirm --needed base-devel cmake git python file patchelf \
                ffmpeg xsimd nlohmann-json boost mosquitto curl ;;
    esac
    if [ ! -e "$ORT/lib" ]; then
        quiet curl -fsSL "https://github.com/microsoft/onnxruntime/releases/download/v$ORT_VERSION/onnxruntime-linux-$ORT_ARCH$ORT_KIND-$ORT_VERSION.tgz" -o /tmp/ort.tgz
        mkdir -p "$ORT" && tar -xzf /tmp/ort.tgz -C "$ORT" --strip-components=1 && rm /tmp/ort.tgz
    fi
fi

step "build (Release, portable${FLAVOUR:+, CUDA})"
cmake_args=(-DCMAKE_BUILD_TYPE=Release -DZM_PORTABLE=ON -DONNXRUNTIME_ROOT="$ORT")
if [ "$CUDA" = 1 ]; then
    # No CMAKE_CUDA_ARCHITECTURES: nvcc's default runs on every GPU the CUDA
    # release supports, where naming one would leave the older ones out.
    cmake_args+=(-DZM_WITH_CUDA=ON -DCMAKE_CUDA_COMPILER="$CUDA_HOME/bin/nvcc" -DCUDAToolkit_ROOT="$CUDA_HOME")
fi
cmake -S "$SRC" -B "$BUILD" "${cmake_args[@]}"
cmake --build "$BUILD" -j"$(nproc)"
if [ "${SKIP_TESTS:-0}" != 1 ]; then
    step "test"
    ctest_args=()
    # DecodeFfmpegCudaTest links the driver's own library, so where there is no
    # driver it cannot start, let alone skip. The other GPU tests skip.
    [ "$CUDA" != 1 ] || [ -e /dev/nvidiactl ] || ctest_args+=(-E '^DecodeFfmpegCudaTest$')
    ctest --test-dir "$BUILD" --output-on-failure -j4 "${ctest_args[@]}"
fi

# What this build is, from the binary itself.
catalog="$("$BUILD/zm-core" --catalog)"
VERSION="$(printf '%s' "$catalog" | python3 -c 'import json,sys; print(json.load(sys.stdin)["zm_next"]["version"])')"
ABI="$(printf '%s' "$catalog" | python3 -c 'import json,sys; print(json.load(sys.stdin)["zm_next"]["plugin_abi"])')"
FFMPEG_VERSION="$(ffmpeg -version | sed -n '1s/^ffmpeg version \([^ ]*\).*/\1/p')"
case "$VERSION" in *[!0-9.]*) fail "version $VERSION has a part the three package formats order differently; decide how to write it first" ;; esac
step "zm-next $VERSION, plugin ABI $ABI, FFmpeg $FFMPEG_VERSION (libavcodec $(pkg-config --modversion libavcodec)), $SYSTEM, $(uname -m)"

# ---- the three trees ------------------------------------------------------------

rm -rf "$STAGE" "$WORK"
core="$STAGE/zm-next$FLAVOUR"
ai="$STAGE/zm-next-plugins-ai$FLAVOUR"
dev="$STAGE/zm-next-dev"
tree=usr/lib/zm-next
mkdir -p "$core/$tree/plugins" "$core/$tree/plugins-third-party" "$core/usr/bin" \
         "$ai/$tree/lib" "$ai/$tree/plugins" "$OUT" "$WORK"

step "stage"
install -m 0755 "$BUILD/zm-core" "$BUILD/wl_dump" "$BUILD/zm-redact" "$core/$tree/"
# zm-core finds its plugins beside the real file, so a link on PATH works.
ln -s ../lib/zm-next/zm-core "$core/usr/bin/zm-core"
# For zm-api up to 3.0.0-alpha.3, which reads this list and not `zm-core --catalog`.
install -m 0644 "$BUILD/plugins/manifest.json" "$core/$tree/plugins/"
# By its soname files only: no .so link, no headers.
cp -a "$ORT"/lib/libonnxruntime.so.* "$ai/$tree/lib/"
if [ "$CUDA" = 1 ]; then
    # ONNX Runtime loads its CUDA provider from its own folder, by these names.
    install -m 0755 "$ORT"/lib/libonnxruntime_providers_shared.so "$ORT"/lib/libonnxruntime_providers_cuda.so "$ai/$tree/lib/"
    # zm-api runs zm-infer from beside zm-core.
    install -m 0755 "$BUILD/zm-infer" "$ai/$tree/"
    strip --strip-unneeded "$ai/$tree/zm-infer"
    patchelf --set-rpath '$ORIGIN/lib' "$ai/$tree/zm-infer"
    printf '%s' "$catalog" | python3 -c 'import json,sys; sys.exit("cuda" not in json.load(sys.stdin)["hw"]["backends"])' ||
        fail "this zm-core does not report the cuda backend"
fi

kinds=""
for dir in "$BUILD"/plugins/*/; do
    kind="$(basename "$dir")"
    [ -f "$dir/plugin.json" ] && [ -f "$dir/$kind.so" ] || continue
    case " $SKIP_KINDS " in *" $kind "*) continue ;; esac
    links_ort=no; readelf -d "$dir/$kind.so" | grep -q 'NEEDED.*libonnxruntime' && links_ort=yes
    case " $AI_KINDS " in
        *" $kind "*) to="$ai" ;;
        *) to="$core"; [ "$links_ort" = no ] || fail "$kind links ONNX Runtime: add it to AI_KINDS" ;;
    esac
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
# No models are in the package. These download them.
install -D -m 0755 "$SRC/tools/fetch_ced.py" "$ai/usr/share/zm-next/fetch_ced.py"
install -m 0755 "$SRC/tools/fetch_detectors.sh" "$ai/usr/share/zm-next/fetch_detectors.sh"

# No binary may look for a library in the build machine. ONNX Runtime is found
# from the plugin's own folder; everything else is the system's.
strip --strip-unneeded "$core/$tree/zm-core" "$core/$tree/wl_dump" "$core/$tree/zm-redact"
patchelf --remove-rpath "$core/$tree/zm-core" "$core/$tree/wl_dump" "$core/$tree/zm-redact"
for so in "$core/$tree"/plugins/*/*.so "$ai/$tree"/plugins/*/*.so; do
    strip --strip-unneeded "$so"
    patchelf --set-rpath '$ORIGIN:$ORIGIN/../../lib' "$so"
done
for so in "$ai/$tree"/lib/*.so*; do
    [ -L "$so" ] || patchelf --set-rpath '$ORIGIN' "$so"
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
copyright "$core" "zm-next$FLAVOUR" <<< "$ours"
copyright "$dev" zm-next-dev <<< "$ours"
copyright "$ai" "zm-next-plugins-ai$FLAVOUR" <<EOF
$ours

Also in this package, in /usr/lib/zm-next/lib: ONNX Runtime $ORT_VERSION${FLAVOUR:+, the GPU release}, MIT licence, as
released at https://github.com/microsoft/onnxruntime/releases
EOF

# ---- what each package is ---------------------------------------------------------

PACKAGES="core ai dev"
declare -A DIR NAME LICENSE SUMMARY DESC REQ PROV REC SWAP
DIR=([core]="$core" [ai]="$ai" [dev]="$dev")
NAME=([core]=zm-next [ai]=zm-next-plugins-ai [dev]=zm-next-dev)
LICENSE=([core]=AGPL-3.0-only [ai]="AGPL-3.0-only AND MIT" [dev]=AGPL-3.0-only)
# REQ, PROV and REC name other packages, ours or the virtual one; "name>=version"
# asks for a version. The system libraries a package links, FFmpeg among them,
# are worked out by each format's own tool below.
REQ=([core]=""
     [ai]="zm-next>=$VERSION zm-next-plugin-abi-$ABI"
     [dev]="cmake>=3.19 python3")
PROV=([core]="zm-next-plugin-abi-$ABI" [ai]="" [dev]="")
# For the download scripts. Nothing else in the package needs them.
REC=([core]="zm-next-plugins-ai" [ai]="python3 ca-certificates curl git" [dev]="")
SUMMARY=([core]="plugin-based video pipeline engine for ZoneMinder"
         [ai]="object, face, plate and sound detection plugins for zm-next"
         [dev]="build zm-next plugins outside the zm-next tree")
DESC=([core]="zm-core runs one camera's pipeline: capture, decode, motion, detection,
recording. zm-api starts one per monitor. This package has zm-core and the
plugins that need no ONNX Runtime. It uses the system's FFmpeg.

It provides zm-next-plugin-abi-$ABI, which every plugin package depends on."
      [ai]="The zm-next plugins that run ONNX models on the CPU, with ONNX Runtime.
Models are not included. In /usr/share/zm-next, fetch_detectors.sh downloads
object detectors and fetch_ced.py a model that recognises sounds."
      [dev]="The plugin interface header, find_package(zm-next) with zm_plugin(),
the schema checker and a template plugin. Built for plugin ABI $ABI.
The guide is /usr/share/zm-next/sdk/README.md.")

# SWAP names the package a package takes the place of: it provides that name at
# its own version and conflicts with the real one.
SWAP=([core]="" [ai]="" [dev]="")
if [ "$CUDA" = 1 ]; then
    # The dev kit is the same for both builds. It comes from the CPU build.
    PACKAGES="core ai"
    NAME[core]=zm-next-cuda NAME[ai]=zm-next-plugins-ai-cuda
    SWAP[core]=zm-next SWAP[ai]=zm-next-plugins-ai
    REQ[ai]="zm-next-cuda>=$VERSION zm-next-plugin-abi-$ABI"
    REC[core]=zm-next-plugins-ai-cuda
    SUMMARY[core]="${SUMMARY[core]}, NVIDIA build"
    SUMMARY[ai]="${SUMMARY[ai]}, on an NVIDIA GPU"
    DESC[core]="${DESC[core]}

This is the build for NVIDIA GPUs. It takes the place of zm-next. zm-core
reports the cuda backend and decode_ffmpeg can hand NVDEC surfaces to a
detector. It needs no NVIDIA library itself."
    DESC[ai]="The zm-next plugins that run ONNX models, built for NVIDIA GPUs: decode
on NVDEC and detection on the GPU in decode_detect, the shared inference
daemon zm-infer, and ONNX Runtime's GPU release. It takes the place of
zm-next-plugins-ai. Models are not included. In /usr/share/zm-next,
fetch_detectors.sh downloads object detectors and fetch_ced.py a model that
recognises sounds.

The CUDA 12 and cuDNN 9 libraries come from NVIDIA's repository. The NVIDIA
driver has to be installed already (in a container, the host gives it)."
fi

# The CUDA libraries, which NVIDIA's packages hold without telling dpkg what
# they hold. Each is asked for as NVIDIA's package for the release built
# against, or any package that says it has the library.
nvidia_owner() {
    case "$1" in
        libcudart.so.12)                    echo "cuda-cudart-$CUDA_PKG | libcudart.so.12" ;;
        libcublas.so.12|libcublasLt.so.12)  echo "libcublas-$CUDA_PKG | libcublas.so.12" ;;
        libcufft.so.11)                     echo "libcufft-$CUDA_PKG | libcufft.so.11" ;;
        libcurand.so.10)                    echo "libcurand-$CUDA_PKG | libcurand.so.10" ;;
        libnvrtc.so.12)                     echo "cuda-nvrtc-$CUDA_PKG | libnvrtc.so.12" ;;
        libcudnn.so.9)                      echo "libcudnn9-cuda-12" ;;
        libcuda.so.1)                       ;;   # the driver's
        *) return 1 ;;
    esac
}

arch_dependent() { [ "$1" != dev ]; }
elf_files() { find "$1" -type f -exec sh -c 'file -b "$1" | grep -q "^ELF"' _ {} \; -print; }
# The libraries in these packages themselves: ONNX Runtime and the plugins.
ours_so="$(find "$STAGE" \( -type f -o -type l \) \( -name '*.so' -o -name '*.so.*' \) -printf '%f\n' | sort -u)"

# Not a restart: a new zm-next is used by each monitor's worker when that worker
# next starts. The reload only makes systemd read the drop-in, or forget it.
RELOAD='if [ -d /run/systemd/system ]; then systemctl daemon-reload || true; fi'

# ---- .deb --------------------------------------------------------------------------

pack_deb() {    # <key>
    local key="$1" name="${NAME[$1]}" dir="$WORK/deb/${NAME[$1]}" arch=all depends="" dep libs="" files so provides
    arch_dependent "$key" && arch="$DEB_ARCH"
    mkdir -p "$WORK/deb" && cp -a "${DIR[$key]}" "$dir" && mkdir "$dir/DEBIAN"
    for dep in ${REQ[$key]}; do
        case "$dep" in *">="*) dep="${dep%%>=*} (>= ${dep#*>=})" ;; esac
        depends="${depends:+$depends, }$dep"
    done
    # The system libraries, as dpkg works them out. ONNX Runtime is found with
    # -l and belongs to no package.
    files="$(elf_files "$dir")"
    if [ -n "$files" ]; then
        mkdir -p "$WORK/deb/shlibdeps/debian"
        printf 'Source: zm-next\n\nPackage: zm-next\nArchitecture: any\n' > "$WORK/deb/shlibdeps/debian/control"
        # shellcheck disable=SC2086
        # ONNX Runtime's CUDA provider is left out here: it links CUDA
        # libraries the build machine need not have, which stops dpkg-shlibdeps.
        # shellcheck disable=SC2086,SC2046
        libs="$(cd "$WORK/deb/shlibdeps" && dpkg-shlibdeps -O --ignore-missing-info -l"$ai/$tree/lib" \
                    $(printf '%s\n' $files | grep -v 'libonnxruntime_providers_cuda') 2> "$WORK/deb/shlibdeps.log" \
                | sed -n 's/^shlibs:Depends=//p')"
        [ -n "$libs" ] || { cat "$WORK/deb/shlibdeps.log" >&2; fail "dpkg-shlibdeps found nothing for $name"; }
        depends="${depends:+$depends, }$libs"
        # shellcheck disable=SC2086
        for so in $(readelf -d $files | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u | grep -E '^lib(cuda|cudart|cublas|cublasLt|cufft|cufftw|curand|cusolver|cusparse|cudnn[a-z_]*|cupti|nv[A-Za-z_-]+|npp[a-z]+)\.so' || true); do
            dep="$(nvidia_owner "$so")" || fail "$name links $so, and nvidia_owner names no package for it"
            [ -n "$dep" ] || continue
            case ", $depends, " in *", $dep, "*) ;; *) depends="$depends, $dep" ;; esac
        done
    fi
    provides="${PROV[$key]// /, }"
    [ -z "${SWAP[$key]}" ] || provides="${provides:+$provides, }${SWAP[$key]} (= $VERSION-$RELEASE$TAG)"
    {
        echo "Package: $name"
        echo "Version: $VERSION-$RELEASE$TAG"
        echo "Architecture: $arch"
        echo "Maintainer: $MAINTAINER"
        echo "Installed-Size: $(du -sk --exclude=DEBIAN "$dir" | cut -f1)"
        [ -z "$depends" ] || echo "Depends: $depends"
        [ -z "${REC[$key]}" ] || echo "Recommends: ${REC[$key]// /, }"
        [ -z "$provides" ] || echo "Provides: $provides"
        [ -z "${SWAP[$key]}" ] || printf 'Conflicts: %s\nReplaces: %s\n' "${SWAP[$key]}" "${SWAP[$key]}"
        echo "Section: video"
        echo "Priority: optional"
        echo "Homepage: $HOMEPAGE"
        echo "Description: ${SUMMARY[$key]}"
        printf '%s\n' "${DESC[$key]}" | sed 's/^$/./; s/^/ /'
    } > "$dir/DEBIAN/control"
    # NVIDIA's CUDA packages do not refresh the loader's cache when they are
    # installed, so ONNX Runtime then fails to load its CUDA provider. This
    # package asks dpkg to, at the end of the run that installs it and them.
    [ "$key:$CUDA" != ai:1 ] || echo "activate-noawait ldconfig" > "$dir/DEBIAN/triggers"
    if [ "$key" = core ]; then
        printf '#!/bin/sh\nset -e\n%s\n' "$RELOAD" > "$dir/DEBIAN/postinst"
        cp "$dir/DEBIAN/postinst" "$dir/DEBIAN/postrm"
        chmod 0755 "$dir/DEBIAN/postinst" "$dir/DEBIAN/postrm"
    fi
    (cd "$dir" && find . -type f ! -path './DEBIAN/*' -printf '%P\n' | sort | xargs md5sum > DEBIAN/md5sums)
    dpkg-deb --root-owner-group -Zxz --build "$dir" "$OUT" > /dev/null
}

# ---- .rpm --------------------------------------------------------------------------

pack_rpm() {    # <key>
    local key="$1" name="${NAME[$1]}" spec="$WORK/rpm/${NAME[$1]}.spec" dep private path
    [ "$key" = dev ] && name=zm-next-devel
    mkdir -p "$WORK/rpm"
    # ONNX Runtime and the plugins are private: no other package may be given
    # them as what it asked for, and ours must not ask the system for them.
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
        echo "Release: $RELEASE$TAG"
        echo "Summary: ${SUMMARY[$key]}"
        echo "License: ${LICENSE[$key]}"
        echo "URL: $HOMEPAGE"
        echo "Packager: $MAINTAINER"
        arch_dependent "$key" || echo "BuildArch: noarch"
        for dep in ${REQ[$key]}; do
            case "$dep" in *">="*) dep="${dep%%>=*} >= ${dep#*>=}" ;; esac
            echo "Requires: $dep"
        done
        # rpm asks for FFmpeg by soname, and on Rocky and Fedora the cut-down
        # build in the distribution's own repository answers to the same
        # sonames. Ask for RPM Fusion's by name, so a system without it says so
        # at install and not when an H.265 camera fails to decode.
        case "$key:$ID" in core:opensuse-*) ;; core:*) echo "Requires: ffmpeg-libs" ;; esac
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

# ---- Arch --------------------------------------------------------------------------
#
# The same layout makepkg writes: .PKGINFO, .MTREE and the files, in a zstd tar.
# pacman wants package names for the system libraries, and they come from this
# table. A library that is not in it stops the build.

pac_owner() {
    case "$1" in
        libc.so.6|libm.so.6|libdl.so.2|libpthread.so.0|librt.so.1|ld-linux*) echo "glibc" ;;
        libstdc++.so.6|libgcc_s.so.1) echo "gcc-libs" ;;
        libav*.so.*|libsw*.so.*|libpostproc.so.*) echo "ffmpeg" ;;
        libz.so.1)         echo "zlib" ;;
        libmosquitto.so.1) echo "mosquitto" ;;
        libcurl.so.4)      echo "curl" ;;
        *) return 1 ;;
    esac
}

pack_arch() {   # <key>
    local key="$1" name="${NAME[$1]}" dir="$WORK/arch/${NAME[$1]}" arch=any dep so owner libs="" files extra=""
    arch_dependent "$key" && arch="$PAC_ARCH"
    mkdir -p "$WORK/arch" && cp -a "${DIR[$key]}" "$dir"
    files="$(elf_files "$dir")"
    if [ -n "$files" ]; then
        # shellcheck disable=SC2086
        for so in $(readelf -d $files | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u | grep -vxFf <(printf '%s\n' "$ours_so") || true); do
            owner="$(pac_owner "$so")" || fail "$name links $so, and pac_owner names no package for it"
            case " $libs " in *" $owner "*) ;; *) libs="${libs:+$libs }$owner" ;; esac
        done
    fi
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
        for dep in $libs; do echo "depend = $dep"; done
        for dep in ${REC[$key]}; do
            [ "$dep" = python3 ] && dep=python
            echo "optdepend = $dep"
        done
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

step "package ($FORMAT)"
find "$OUT" -maxdepth 1 -type f \( -name '*.deb' -o -name '*.rpm' -o -name '*.pkg.tar.zst' \) -delete
for key in $PACKAGES; do "pack_$FORMAT" "$key"; done
ls -l "$OUT"
