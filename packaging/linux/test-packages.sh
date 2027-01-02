#!/usr/bin/env bash
# Install the packages build-packages.sh made for a system on a clean copy of
# that system, and use them. Run as root in a fresh container:
#
#   docker run --rm -v "$PWD":/src:ro -v "$PWD/dist/ubuntu-24.04":/pkgs:ro ubuntu:24.04 \
#       /src/packaging/linux/test-packages.sh
#
# It picks the .deb, .rpm or Arch packages by the package manager it finds.
#
# Given the NVIDIA build (dist/ubuntu-24.04-cuda) it tests zm-next-cuda and
# zm-next-plugins-ai-cuda. Mount the CPU packages for the same system at
# /pkgs-cpu as well and it also checks that the NVIDIA build takes their place,
# and runs the dev kit checks with the zm-next-dev found there. With a GPU in the
# container (--device nvidia.com/gpu=all) it decodes and detects on it; MODEL
# names a detection model to use in place of the test one.
#
# Checks, in order:
#   * the package manager installs zm-next and zm-next-plugins-ai from the files
#     alone, bringing the system's FFmpeg with them
#   * the packages carry no FFmpeg of their own
#   * every binary finds all its libraries and every function it calls in them;
#     FFmpeg is the system's and ONNX Runtime comes from /usr/lib/zm-next/lib
#   * zm-core lists every packaged plugin and rejects none
#   * the script that downloads the sound model is there and starts
#   * a worker takes a pipeline over its socket: file -> decode -> motion + detect
#   * with the dev kit, the template plugin builds and packages; its package
#     installs, the plugin is listed as third_party, runs, and is gone when removed
#   * the package manager refuses a plugin package built for another plugin ABI
#   * removing the packages leaves nothing behind
# And for the NVIDIA build:
#   * apt refuses it while NVIDIA's repository is not set up, naming the library
#   * installed over the CPU packages, it removes them
#   * zm-core reports the cuda backend, and zm-infer is beside it
#   * on a GPU: decode_detect decodes on NVDEC and detects on the GPU, alone and
#     through zm-infer
set -uo pipefail

SRC="${SRC:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
PKGS="${PKGS:-/pkgs}"
CPU_PKGS="${CPU_PKGS:-/pkgs-cpu}"
TREE=/usr/lib/zm-next
export DEBIAN_FRONTEND=noninteractive
fails=0
pass() { echo "  PASS: $1"; }
fail() { echo "  FAIL: $1"; fails=$((fails + 1)); }
check() { if eval "$1"; then pass "$2"; else fail "$2"; fi; }
step() { printf '\n%s\n' "$*"; }
log=/tmp/pm.log

# ---- one package manager, four spellings ------------------------------------
#
# pm_names installs from the system's repositories, pm_files installs package
# files (and what they depend on), pm_remove removes by name, owns lists a
# package's files. BUILD_TOOLS is what the dev kit needs to build the template.

if command -v apt-get > /dev/null; then
    PM=apt FORMAT=deb CPACK=DEB DEV=zm-next-dev
    BASICS="python3 file" BUILD_TOOLS="g++ make cmake nlohmann-json3-dev dpkg-dev"
    pm_setup()  { apt-get update -qq; }
    pm_names()  { apt-get -y -q -o Dpkg::Use-Pty=0 install --no-install-recommends "$@"; }
    pm_files()  { pm_names "$@"; }
    pm_remove() { apt-get -y -qq -o Dpkg::Use-Pty=0 purge "$@"; }
    owns()      { dpkg -L "$1"; }
    pkg_file()  { ls "${2:-$PKGS}"/"$1"_[0-9]*.deb 2> /dev/null | head -1; }
elif command -v pacman > /dev/null; then
    PM=pacman FORMAT=arch CPACK="" DEV=zm-next-dev
    BASICS="python file" BUILD_TOOLS="gcc make cmake nlohmann-json"
    pm_setup()  { pacman -Syu --noconfirm; }
    pm_names()  { pacman -S --noconfirm --needed "$@"; }
    pm_files()  { pacman -U --noconfirm "$@"; }
    pm_remove() { pacman -Rn --noconfirm "$@"; }
    owns()      { pacman -Qlq "$1"; }
    pkg_file()  { ls "${2:-$PKGS}"/"$1"-[0-9]*.pkg.tar.zst 2> /dev/null | head -1; }
elif command -v zypper > /dev/null; then
    PM=zypper FORMAT=rpm CPACK=RPM DEV=zm-next-devel
    BASICS="python3 file findutils" BUILD_TOOLS="gcc-c++ make cmake nlohmann_json-devel rpm-build"
    # Packman, for the FFmpeg that can decode H.264 and H.265.
    pm_setup()  {
        zypper --non-interactive addrepo -cfp 90 \
            "https://ftp.gwdg.de/pub/linux/misc/packman/suse/openSUSE_Tumbleweed/Essentials/" packman-essentials &&
        zypper --non-interactive --gpg-auto-import-keys refresh
    }
    pm_names()  { zypper --non-interactive install --no-recommends "$@"; }
    pm_files()  { zypper --non-interactive --no-gpg-checks install --no-recommends --allow-unsigned-rpm "$@"; }
    pm_remove() { zypper --non-interactive remove "$@"; }
    owns()      { rpm -ql "$1"; }
    pkg_file()  { ls "${2:-$PKGS}"/"$1"-[0-9]*.rpm 2> /dev/null | head -1; }
elif command -v dnf > /dev/null; then
    PM=dnf FORMAT=rpm CPACK=RPM DEV=zm-next-devel
    BASICS="python3 file" BUILD_TOOLS="gcc-c++ make cmake json-devel rpm-build"
    # The repositories ZoneMinder's own packages need: RPM Fusion for the full
    # FFmpeg, and on Rocky also EPEL and CRB.
    pm_setup()  {
        if grep -q '^ID=fedora' /etc/os-release; then
            dnf -y install --nogpgcheck "https://mirrors.rpmfusion.org/free/fedora/rpmfusion-free-release-$(rpm -E %fedora).noarch.rpm"
        else
            dnf -y install epel-release dnf-plugins-core && dnf config-manager --set-enabled crb &&
            dnf -y install --nogpgcheck "https://mirrors.rpmfusion.org/free/el/rpmfusion-free-release-$(rpm -E %rhel).noarch.rpm"
        fi
    }
    pm_names()  { dnf -y install --setopt=install_weak_deps=False "$@"; }
    pm_files()  { pm_names "$@"; }
    pm_remove() { dnf -y remove "$@"; }
    owns()      { rpm -ql "$1"; }
    pkg_file()  { ls "${2:-$PKGS}"/"$1"-[0-9]*.rpm 2> /dev/null | head -1; }
else
    echo "no package manager this script knows (apt-get, dnf, zypper, pacman)" >&2; exit 2
fi
quiet() { "$@" > "$log" 2>&1; }
. /etc/os-release
echo "$PRETTY_NAME, $PM, $(uname -m)"

# CORE and AI are the two packages under test: the CPU build's, or the NVIDIA
# build's when that is what /pkgs holds.
CORE=zm-next AI=zm-next-plugins-ai CUDA=no GPU=no
if [ -n "$(pkg_file zm-next-cuda)" ]; then CORE=zm-next-cuda AI=zm-next-plugins-ai-cuda CUDA=yes; fi
[ -e /dev/nvidiactl ] && GPU=yes
core_pkg="$(pkg_file "$CORE")" ai_pkg="$(pkg_file "$AI")" dev_pkg="$(pkg_file "$DEV")"
cpu_core="" cpu_ai=""
if [ "$CUDA" = yes ]; then
    # The dev kit is not built twice. It and the packages the NVIDIA build
    # replaces come from the CPU build, when that is mounted too.
    dev_pkg="$(pkg_file "$DEV" "$CPU_PKGS")" cpu_core="$(pkg_file zm-next "$CPU_PKGS")" cpu_ai="$(pkg_file zm-next-plugins-ai "$CPU_PKGS")"
    [ -n "$dev_pkg" ] || echo "no CPU packages in $CPU_PKGS: the dev kit and the swap from the CPU build are not checked"
fi
[ -n "$core_pkg" ] && [ -n "$ai_pkg" ] && { [ "$CUDA" = yes ] || [ -n "$dev_pkg" ]; } ||
    { echo "the $FORMAT packages are not all in $PKGS" >&2; ls "$PKGS" >&2; exit 2; }

step "install"
quiet pm_setup || { fail "the package manager works"; tail -20 "$log"; exit 1; }
quiet pm_names $BASICS || { fail "$BASICS install"; tail -20 "$log"; exit 1; }
if [ "$CUDA" = yes ]; then
    # The CUDA libraries are dependencies, on NVIDIA's packages. Without
    # NVIDIA's repository apt has to say no, and say which library.
    if quiet pm_files "$core_pkg" "$ai_pkg"; then
        fail "without NVIDIA's repository, $PM refuses $AI"
    else
        check 'grep -q "cuda-cudart\|libcudart" "$log"' "without NVIDIA's repository, $PM refuses $AI and names the CUDA runtime"
    fi
    check '[ ! -e "$TREE" ]' "and installs nothing"
    quiet pm_names curl ca-certificates &&
        quiet curl -fsSL -o /tmp/cuda-keyring.deb "https://developer.download.nvidia.com/compute/cuda/repos/ubuntu${VERSION_ID//./}/x86_64/cuda-keyring_1.1-1_all.deb" &&
        quiet dpkg -i /tmp/cuda-keyring.deb && quiet pm_setup || { fail "NVIDIA's repository is added"; tail -20 "$log"; exit 1; }
    if [ -n "$cpu_core" ] && [ -n "$cpu_ai" ]; then
        if quiet pm_files "$cpu_core" "$cpu_ai"; then pass "$PM installs the CPU packages first"; else fail "$PM installs the CPU packages first"; tail -20 "$log"; fi
    fi
fi
if quiet pm_files "$core_pkg" "$ai_pkg"; then
    pass "$PM installs $CORE and $AI"
else
    fail "$PM installs $CORE and $AI"; tail -30 "$log"; exit 1
fi
if [ -n "$cpu_core" ] && [ -n "$cpu_ai" ]; then
    # Removed, not purged: dpkg still knows the name, as it does after any remove.
    installed() { [ "$(dpkg-query -W -f='${db:Status-Status}' "$1" 2> /dev/null)" = installed ]; }
    check 'installed "$CORE" && installed "$AI" && ! installed zm-next && ! installed zm-next-plugins-ai' \
          "and they take the place of the CPU packages"
fi
check '[ "$(readlink -f /usr/bin/zm-core)" = "$TREE/zm-core" ]' "zm-core is on PATH"
check '"$TREE/zm-redact" --help > /dev/null' "zm-redact is beside zm-core and starts"
check 'grep -q "APP_ZMNEXT__WORKER__BINARY=$TREE/zm-core" /usr/lib/systemd/system/zm-api.service.d/20-zm-next.conf' \
      "the zm-api drop-in names the worker"
check '[ -d "$TREE/plugins-third-party" ]' "plugins-third-party exists"
check '! { owns "$CORE"; owns "$AI"; } | grep -E "/lib(av[a-z]+|sw[a-z]+|postproc|x264)\.so"' \
      "the packages carry no FFmpeg of their own"
if [ "$PM" = dnf ]; then
    check 'rpm -q ffmpeg-libs > /dev/null' "the FFmpeg installed with them is RPM Fusion's ($(rpm -q ffmpeg-libs 2>&1))"
elif [ "$PM" = zypper ]; then
    from="$(rpm -qa --qf '%{name} %{vendor}\n' 'libavcodec*' | tr '\n' ';')"
    check 'echo "$from" | grep -q packman' "the FFmpeg installed with them is Packman's ($from)"
fi

step "libraries"
missing="" outside="" unresolved="" bundled="" ffmpeg_from="" ort_seen="" binaries=0
while IFS= read -r f; do
    file -b "$f" 2>/dev/null | grep -q ELF || continue
    binaries=$((binaries + 1))
    out="$(ldd -r "$f" 2>&1)"
    # The driver's library is not a dependency. Without a GPU nothing has put it
    # here, and nothing that needs it is run.
    [ "$GPU" = yes ] || out="$(echo "$out" | grep -v 'libcuda\.so\.1 => not found')"
    # ONNX Runtime loads its providers itself, after the library that has the
    # functions they call, so ldd alone cannot find those.
    case "$f" in */libonnxruntime_providers_*) out="$(echo "$out" | grep -v '^undefined symbol\|symbol lookup error')" ;; esac
    echo "$out" | grep -q "not found" && missing="$missing\n$f: $(echo "$out" | grep 'not found' | tr -s ' \t' ' ' | tr '\n' ';')"
    echo "$out" | grep -q "^undefined symbol\|symbol lookup error" && unresolved="$unresolved\n$f: $(echo "$out" | grep 'undefined symbol\|symbol lookup error' | head -3 | tr -s ' \t' ' ' | tr '\n' ';')"
    # ldd gives the path as the loader built it: .../plugins/x/../../lib/libavcodec.so.61
    # sed, not awk: a bare openSUSE has no awk, and a check that finds nothing
    # to look at must not pass for that reason.
    while read -r lib; do
        case "$(realpath -m "$lib")" in "$TREE"/lib/*) ort_seen=yes ;; *) outside="$outside\n$f: $lib" ;; esac
    done < <(echo "$out" | sed -n 's|^[[:space:]]*libonnxruntime[^ ]* => \(/[^ ]*\) .*|\1|p')
    while read -r lib; do
        case "$(realpath -m "$lib")" in "$TREE"/*) bundled="$bundled\n$f: $lib" ;; *) ffmpeg_from="$(dirname "$lib")" ;; esac
    done < <(echo "$out" | sed -n 's|^[[:space:]]*lib[as][vw][a-z]*\.so[^ ]* => \(/[^ ]*\) .*|\1|p')
done < <(find "$TREE" -type f)
# A bare image can lack find or file; then the loop looks at nothing and every
# check below would pass. The count makes that a failure.
check '[ "$binaries" -ge 10 ]' "the check looked at the binaries ($binaries of them)"
check '[ -z "$missing" ]' "every binary finds its libraries$(printf '%b' "$missing")"
check '[ -z "$unresolved" ]' "and every function it calls in them$(printf '%b' "$unresolved")"
check '[ -n "$ort_seen" ] && [ -z "$outside" ]' "ONNX Runtime comes from $TREE/lib$(printf '%b' "$outside")"
check '[ -n "$ffmpeg_from" ] && [ -z "$bundled" ]' "FFmpeg is the system's, from ${ffmpeg_from:-nowhere}$(printf '%b' "$bundled")"
if [ "$CUDA" = yes ]; then
    cudart="$(ldd "$TREE/plugins/decode_detect/decode_detect.so" | sed -n 's|^[[:space:]]*libcudart[^ ]* => \(/[^ ]*\) .*|\1|p')"
    cudnn="$(ldd "$TREE/lib/libonnxruntime_providers_cuda.so" | sed -n 's|^[[:space:]]*libcudnn\.so[^ ]* => \(/[^ ]*\) .*|\1|p')"
    check '[ -n "$cudart" ] && dpkg -S "$(readlink -f "$cudart")" > /dev/null 2>&1' \
          "the CUDA runtime is a package's ($(dpkg -S "$(readlink -f "${cudart:-/none}")" 2> /dev/null | cut -d: -f1))"
    check '[ -n "$cudnn" ] && dpkg -S "$(readlink -f "$cudnn")" > /dev/null 2>&1' \
          "so is cuDNN ($(dpkg -S "$(readlink -f "${cudnn:-/none}")" 2> /dev/null | cut -d: -f1))"
    check '! { owns "$CORE"; owns "$AI"; } | grep -E "/lib(cu[a-z]+|nv[a-z]+)\.so"' "the packages carry no CUDA library"
    check 'owns "$AI" | grep -qx "$TREE/zm-infer" && "$TREE/zm-infer" --help > /dev/null' "zm-infer is beside zm-core and starts"
fi

step "catalog"
zm-core --catalog > /tmp/catalog.json 2> /tmp/catalog.err || fail "zm-core --catalog exits 0: $(cat /tmp/catalog.err)"
python3 - "$TREE" "$CUDA" <<'EOF' || fails=$((fails + 1))
import json, os, sys
tree, cuda = sys.argv[1], sys.argv[2] == "yes"
cat = json.load(open("/tmp/catalog.json"))
packaged = sorted(d for d in os.listdir(f"{tree}/plugins") if os.path.isdir(f"{tree}/plugins/{d}"))
listed = sorted(p["kind"] for p in cat["plugins"])
bad = 0
def check(ok, what):
    global bad
    print(("  PASS: " if ok else "  FAIL: ") + what)
    bad += not ok
check(len(packaged) >= 20, f"{len(packaged)} plugins are packaged")
check(listed == packaged, f"zm-core lists every one of them (missing: {sorted(set(packaged) - set(listed))})")
check(cat["plugins_rejected"] == [], f"and rejects none ({cat['plugins_rejected']})")
check(all(p["origin"] == "bundled" for p in cat["plugins"]), "all as bundled")
for kind in ("capture_rtsp_multi", "decode_ffmpeg", "store", "detect_onnx", "lpr"):
    check(kind in listed, f"{kind} is among them")
check("hello" not in listed, "the test plugin is not")
backends = cat["hw"]["backends"]
check(("cuda" in backends) == cuda, f"hardware backends: {backends}")
sys.exit(1 if bad else 0)
EOF

# Start a worker, send it one configure, let the pipeline run for five seconds
# after the worker answers, and return what wl_dump printed. The answer is
# waited for up to <limit> seconds, and /tmp/answered.secs says how long it took.
configure() {   # <pipeline json> [limit, default 10]
    local sock=/tmp/zm-test.sock dump=/tmp/wl_dump.out limit="${2:-10}" began
    rm -f "$sock" "$dump"
    zm-core --socket "$sock" --monitor-id 0 > /tmp/worker.log 2>&1 &
    local pid=$!
    for _ in $(seq 1 50); do [ -S "$sock" ] && break; sleep 0.1; done
    began="$(date +%s)"
    "$TREE/wl_dump" "$sock" "$((limit + 10))" "{\"cmd\":\"configure\",\"request_id\":1,\"pipeline\":$1}" > "$dump" 2>&1 &
    local dump_pid=$!
    for _ in $(seq 1 "$((limit * 10))"); do grep -q '^RESPONSE ' "$dump" && break; sleep 0.1; done
    echo "$(($(date +%s) - began))" > /tmp/answered.secs
    sleep 5
    kill "$dump_pid" 2> /dev/null; wait "$dump_pid" 2> /dev/null
    kill "$pid" 2> /dev/null; wait "$pid" 2> /dev/null
    cat "$dump"
}
CLIP="$SRC/packaging/windows/smoke.mp4"   # 128x96, 2 s

step "the models' download scripts"
check 'owns "$AI" | grep -qx /usr/share/zm-next/fetch_ced.py' "$AI has it"
check '/usr/share/zm-next/fetch_ced.py --help > /dev/null' "and it starts"
check 'owns "$AI" | grep -qx /usr/share/zm-next/fetch_detectors.sh' "$AI has the detectors' script"
check '{ /usr/share/zm-next/fetch_detectors.sh || true; } | grep yolox_s > /dev/null' "and it lists the models"

step "a worker runs a pipeline"
out="$(configure "{\"name\":\"t\",\"root\":true,\"plugins\":[{\"id\":\"in\",\"kind\":\"capture_file\",\"cfg\":{\"path\":\"$CLIP\"},
  \"children\":[{\"id\":\"decode\",\"kind\":\"decode_ffmpeg\",\"cfg\":{\"output_format\":\"rgb24\"},\"children\":[
    {\"id\":\"motion\",\"kind\":\"motion_pixel_diff\",\"cfg\":{\"frame_width\":128,\"frame_height\":96}},
    {\"id\":\"detect\",\"kind\":\"detect_onnx\",\"cfg\":{\"ep\":\"cpu\",\"model_path\":\"/nonexistent/none.onnx\",\"frame_width\":128,\"frame_height\":96}}]}]}]}")"
check 'echo "$out" | grep -q "^WORKER_HELLO "' "the worker says hello"
if echo "$out" | grep '^RESPONSE ' | head -1 | grep -q '"ok":true'; then
    pass "and accepts file -> decode -> motion + detect"
else
    fail "and accepts file -> decode -> motion + detect"; echo "$out" | grep -v '^MEDIA' | tail -5; tail -15 /tmp/worker.log
fi

if [ "$CUDA" = yes ] && [ "$GPU" = yes ]; then
    step "on the GPU ($(nvidia-smi --query-gpu=name,driver_version --format=csv,noheader 2> /dev/null | head -1))"
    # The test model answers for any picture. MODEL names a real one instead.
    MODEL="${MODEL:-$SRC/plugins/detect_onnx/tests/data/mean_box.onnx}"
    # What decode_detect counted, from the line it logs as it stops.
    counted() { sed -n "s/.*decode_detect stats (final):.* $1=\([0-9]*\).*/\1/p" /tmp/worker.log | tail -1; }
    # The first use of a GPU by an account can take most of a minute: where
    # ONNX Runtime's release has no code for the GPU's generation, the driver
    # compiles it, and keeps the result under that account's home.
    gpu_pipeline() {    # <decode_detect settings>
        configure "{\"name\":\"t\",\"root\":true,\"plugins\":[{\"id\":\"in\",\"kind\":\"capture_file\",\"cfg\":{\"path\":\"$CLIP\"},
          \"children\":[{\"id\":\"detect\",\"kind\":\"decode_detect\",\"cfg\":{$1,\"model_path\":\"$MODEL\",\"roi_motion\":false}}]}]}" 180
    }
    out="$(gpu_pipeline '"hw":"cuda"')"
    if echo "$out" | grep '^RESPONSE ' | head -1 | grep -q '"ok":true'; then
        pass "a worker accepts file -> decode_detect on cuda ($(basename "$MODEL"), answered after $(cat /tmp/answered.secs) s)"
    else
        fail "a worker accepts file -> decode_detect on cuda"; echo "$out" | grep -v '^MEDIA' | tail -5; tail -15 /tmp/worker.log
    fi
    check 'grep -q "decode_ffmpeg: hardware decode (cuda)" /tmp/worker.log' "it decodes on NVDEC"
    check 'grep -q "fused decode+detect via cuda backend (hwaccel=cuda" /tmp/worker.log' "and detects with the cuda backend"
    frames="$(counted frames)" infers="$(counted infers)"
    check '[ "${frames:-0}" -ge 10 ] && [ "$infers" = "$frames" ]' "the model ran on every frame (${infers:-0} of ${frames:-0})"
    check '! echo "$out" | grep -q "\"degraded\":true"' "and nothing was reported as degraded"

    "$TREE/zm-infer" --gpu 0 --socket /tmp/zm-infer.sock > /tmp/infer.log 2>&1 &
    infer_pid=$!
    for _ in $(seq 1 50); do [ -S /tmp/zm-infer.sock ] && break; sleep 0.1; done
    out="$(gpu_pipeline '"hw":"cpu","infer_endpoint":"/tmp/zm-infer.sock","gpu_id":0')"
    held="$(nvidia-smi --query-compute-apps=name,used_memory --format=csv,noheader 2> /dev/null | grep zm-infer | head -1)"
    kill "$infer_pid" 2> /dev/null; wait "$infer_pid" 2> /dev/null
    check 'grep -q "inference via zm-infer at /tmp/zm-infer.sock" /tmp/worker.log' "a second worker sends its frames to zm-infer (answered after $(cat /tmp/answered.secs) s)"
    frames="$(counted frames)" infers="$(counted infers)"
    check '[ "${frames:-0}" -ge 10 ] && [ "$infers" = "$frames" ]' "zm-infer answered for every frame (${infers:-0} of ${frames:-0})"
    check 'grep -q "\[zm-infer\] loaded $MODEL" /tmp/infer.log && [ -n "$held" ]' "with the model on the GPU ($held)"
    check '! echo "$out" | grep -q "\"degraded\":true"' "and nothing was reported as degraded"
elif [ "$CUDA" = yes ]; then
    step "on the GPU"
    echo "  SKIP: this container has no GPU, so NVDEC, detection on the GPU and zm-infer were not run"
fi

abi="$(python3 -c 'import json; print(json.load(open("/tmp/catalog.json"))["zm_next"]["plugin_abi"])')"
work="$(mktemp -d)"

devkit() {
step "a third-party plugin, built with $DEV"
if quiet pm_files "$dev_pkg" && quiet pm_names $BUILD_TOOLS; then
    pass "$PM installs $DEV"
else
    fail "$PM installs $DEV"; tail -20 "$log"
fi
cp -r /usr/share/zm-next/sdk/template "$work/plugin"
if (cd "$work/plugin" && cmake -B build -DCMAKE_BUILD_TYPE=Release > "$work/build.log" 2>&1 &&
    cmake --build build >> "$work/build.log" 2>&1 &&
    cmake --build build --target example_tally_check_schema >> "$work/build.log" 2>&1); then
    pass "the template builds and passes its schema check"
else
    fail "the template builds and passes its schema check"; tail -30 "$work/build.log"
fi
if [ -n "$CPACK" ]; then
    (cd "$work/plugin/build" && cpack -G "$CPACK" >> "$work/build.log" 2>&1) || { fail "cpack -G $CPACK"; tail -30 "$work/build.log"; }
    made="$(ls "$work"/plugin/build/zm-next-plugin-example-tally[-_][0-9]*.$FORMAT 2> /dev/null | head -1)"
    check '[ -n "$made" ]' "it packages as zm-next-plugin-example-tally"
    if [ "$FORMAT" = deb ]; then needs="$(dpkg-deb -f "$made" Depends)"; else needs="$(rpm -qpR "$made" 2> /dev/null)"; fi
    check 'echo "$needs" | grep -q "zm-next-plugin-abi-$abi"' "and the package depends on zm-next-plugin-abi-$abi"
    if [ -n "$made" ] && quiet pm_files "$made"; then pass "$PM installs it"; else fail "$PM installs it"; tail -20 "$log"; fi
    remove_plugin() { quiet pm_remove zm-next-plugin-example-tally; }
else
    # CMake writes no Arch packages. An Arch author writes a PKGBUILD around the
    # same install step; here the step itself is what is checked.
    if quiet cmake --install "$work/plugin/build" --prefix /usr; then pass "cmake --install puts it in place"; else fail "cmake --install puts it in place"; tail -20 "$log"; fi
    remove_plugin() { rm -rf "$TREE/plugins-third-party/example_tally"; }
fi
origin="$(zm-core --catalog | python3 -c 'import json,sys; print({p["kind"]: p["origin"] for p in json.load(sys.stdin)["plugins"]}.get("example_tally"))')"
check '[ "$origin" = third_party ]' "zm-core lists example_tally as third_party (got $origin)"
out="$(configure "{\"name\":\"t\",\"root\":true,\"plugins\":[{\"id\":\"in\",\"kind\":\"capture_file\",\"cfg\":{\"path\":\"$CLIP\"},
  \"children\":[{\"id\":\"tally\",\"kind\":\"example_tally\",\"cfg\":{\"report_every\":5}}]}]}")"
if echo "$out" | grep '^RESPONSE ' | head -1 | grep -q '"ok":true' && grep -q "example_tally: reporting every 5" /tmp/worker.log; then
    pass "a worker runs it with its settings"
else
    fail "a worker runs it with its settings"; echo "$out" | grep -v '^MEDIA' | tail -5; tail -15 /tmp/worker.log
fi
out="$(configure "{\"name\":\"t\",\"root\":true,\"plugins\":[{\"id\":\"in\",\"kind\":\"capture_file\",\"cfg\":{\"path\":\"$CLIP\"},
  \"children\":[{\"id\":\"tally\",\"kind\":\"example_tally\",\"cfg\":{\"report_evry\":5}}]}]}")"
check 'echo "$out" | grep "^RESPONSE " | head -1 | grep -q "invalid_config"' "and refuses a setting its schema does not have"
remove_plugin || { fail "the plugin is removed"; tail -20 "$log"; }
left="$(zm-core --catalog | python3 -c 'import json,sys; c=json.load(sys.stdin); print([p["kind"] for p in c["plugins"] if p["kind"]=="example_tally"] + c["plugins_rejected"])')"
check '[ "$left" = "[]" ]' "removed, it is gone from the catalog (left: $left)"
check '[ -d "$TREE/plugins-third-party" ]' "and plugins-third-party is still there"
echo '{"plugins":[{"kind":"capture_file","children":[{"kind":"example_tally"}]}]}' | zm-core --pipeline - > /tmp/gone.log 2>&1
check '[ $? -eq 64 ] && grep -q "plugin .example_tally. is not installed" /tmp/gone.log' \
      "and a pipeline that names it stops with exit 64 and says so"
}
if [ -n "$dev_pkg" ]; then devkit; else DEV=""; fi

step "a plugin for another plugin ABI"
fake="$work/fake"
mkdir -p "$fake$TREE/plugins-third-party/future"
echo '{}' > "$fake$TREE/plugins-third-party/future/plugin.json"
case "$FORMAT" in
    deb)
        mkdir "$fake/DEBIAN"
        printf 'Package: zm-next-plugin-future\nVersion: 1.0\nArchitecture: all\nMaintainer: nobody <nobody@example.com>\nDepends: zm-next-plugin-abi-%s\nDescription: built for a plugin ABI this zm-next does not have\n' "$((abi + 1))" > "$fake/DEBIAN/control"
        dpkg-deb --build "$fake" "$work/future.deb" > /dev/null
        future="$work/future.deb" ;;
    rpm)
        printf 'Name: zm-next-plugin-future\nVersion: 1.0\nRelease: 1\nSummary: for a plugin ABI this zm-next does not have\nLicense: MIT\nBuildArch: noarch\nRequires: zm-next-plugin-abi-%s\n%%description\nFor a plugin ABI this zm-next does not have.\n%%install\ncp -a %s/. %%{buildroot}/\n%%files\n%s/plugins-third-party/future\n' \
            "$((abi + 1))" "$fake" "$TREE" > "$work/future.spec"
        rpmbuild -bb --quiet --define "_topdir $work/rpm" --define "_rpmdir $work" \
            --define '_rpmfilename future.rpm' "$work/future.spec" > "$work/future.log" 2>&1 || tail -20 "$work/future.log"
        future="$work/future.rpm" ;;
    arch)
        printf 'pkgname = zm-next-plugin-future\npkgver = 1.0-1\npkgdesc = for a plugin ABI this zm-next does not have\nbuilddate = 0\nsize = 2\narch = any\ndepend = zm-next-plugin-abi-%s\n' \
            "$((abi + 1))" > "$fake/.PKGINFO"
        (cd "$fake" && bsdtar -cf - .PKGINFO usr | zstd -q > "$work/future.pkg.tar.zst")
        future="$work/future.pkg.tar.zst" ;;
esac
check '[ -s "$future" ]' "a package that depends on zm-next-plugin-abi-$((abi + 1)) can be made"
if quiet pm_files "$future"; then
    fail "$PM refuses it"
else
    check 'grep -q "zm-next-plugin-abi-$((abi + 1))" "$log"' "$PM refuses it, naming zm-next-plugin-abi-$((abi + 1))"
fi
check '[ ! -e "$TREE/plugins-third-party/future" ]' "and nothing of it is installed"

step "remove"
# shellcheck disable=SC2086
quiet pm_remove "$CORE" "$AI" $DEV || { fail "$PM removes the packages"; tail -20 "$log"; }
check '[ ! -e "$TREE" ] && [ ! -e /usr/bin/zm-core ] && [ ! -e /usr/share/zm-next ] && [ ! -e /usr/lib/systemd/system/zm-api.service.d ]' \
      "nothing is left behind ($(ls -A "$TREE" 2> /dev/null | tr '\n' ' '))"

printf '\n%s\n' "$([ "$fails" -eq 0 ] && echo "all passed" || echo "$fails failure(s)")"
[ "$fails" -eq 0 ]
