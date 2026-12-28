#!/usr/bin/env bash
# Install the packages build-packages.sh made for a system on a clean copy of
# that system, and use them. Run as root in a fresh container:
#
#   docker run --rm -v "$PWD":/src:ro -v "$PWD/dist/ubuntu-24.04":/pkgs:ro ubuntu:24.04 \
#       /src/packaging/linux/test-packages.sh
#
# It picks the .deb, .rpm or Arch packages by the package manager it finds.
#
# Checks, in order:
#   * the package manager installs zm-next and zm-next-plugins-ai from the files
#     alone, bringing the system's FFmpeg with them
#   * the packages carry no FFmpeg of their own
#   * every binary finds all its libraries and every function it calls in them;
#     FFmpeg is the system's and ONNX Runtime comes from /usr/lib/zm-next/lib
#   * zm-core lists every packaged plugin and rejects none
#   * a worker takes a pipeline over its socket: file -> decode -> motion + detect
#   * with the dev kit, the template plugin builds and packages; its package
#     installs, the plugin is listed as third_party, runs, and is gone when removed
#   * the package manager refuses a plugin package built for another plugin ABI
#   * removing the packages leaves nothing behind
set -uo pipefail

SRC="${SRC:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
PKGS="${PKGS:-/pkgs}"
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
    pkg_file()  { ls "$PKGS"/"$1"_[0-9]*.deb 2> /dev/null | head -1; }
elif command -v pacman > /dev/null; then
    PM=pacman FORMAT=arch CPACK="" DEV=zm-next-dev
    BASICS="python file" BUILD_TOOLS="gcc make cmake nlohmann-json"
    pm_setup()  { pacman -Syu --noconfirm; }
    pm_names()  { pacman -S --noconfirm --needed "$@"; }
    pm_files()  { pacman -U --noconfirm "$@"; }
    pm_remove() { pacman -Rn --noconfirm "$@"; }
    owns()      { pacman -Qlq "$1"; }
    pkg_file()  { ls "$PKGS"/"$1"-[0-9]*.pkg.tar.zst 2> /dev/null | head -1; }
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
    pkg_file()  { ls "$PKGS"/"$1"-[0-9]*.rpm 2> /dev/null | head -1; }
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
    pkg_file()  { ls "$PKGS"/"$1"-[0-9]*.rpm 2> /dev/null | head -1; }
else
    echo "no package manager this script knows (apt-get, dnf, zypper, pacman)" >&2; exit 2
fi
quiet() { "$@" > "$log" 2>&1; }
. /etc/os-release
echo "$PRETTY_NAME, $PM, $(uname -m)"

core_pkg="$(pkg_file zm-next)" ai_pkg="$(pkg_file zm-next-plugins-ai)" dev_pkg="$(pkg_file "$DEV")"
for f in "$core_pkg" "$ai_pkg" "$dev_pkg"; do
    [ -n "$f" ] || { echo "the $FORMAT packages are not all in $PKGS" >&2; ls "$PKGS" >&2; exit 2; }
done

step "install"
quiet pm_setup || { fail "the package manager works"; tail -20 "$log"; exit 1; }
quiet pm_names $BASICS || { fail "$BASICS install"; tail -20 "$log"; exit 1; }
if quiet pm_files "$core_pkg" "$ai_pkg"; then
    pass "$PM installs zm-next and zm-next-plugins-ai"
else
    fail "$PM installs zm-next and zm-next-plugins-ai"; tail -30 "$log"; exit 1
fi
check '[ "$(readlink -f /usr/bin/zm-core)" = "$TREE/zm-core" ]' "zm-core is on PATH"
check 'grep -q "APP_ZMNEXT__WORKER__BINARY=$TREE/zm-core" /usr/lib/systemd/system/zm-api.service.d/20-zm-next.conf' \
      "the zm-api drop-in names the worker"
check '[ -d "$TREE/plugins-third-party" ]' "plugins-third-party exists"
check '! { owns zm-next; owns zm-next-plugins-ai; } | grep -E "/lib(av[a-z]+|sw[a-z]+|postproc|x264)\.so"' \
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

step "catalog"
zm-core --catalog > /tmp/catalog.json 2> /tmp/catalog.err || fail "zm-core --catalog exits 0: $(cat /tmp/catalog.err)"
python3 - "$TREE" <<'EOF' || fails=$((fails + 1))
import json, os, sys
tree = sys.argv[1]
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
sys.exit(1 if bad else 0)
EOF

# Start a worker, send it one configure, and return what wl_dump printed.
configure() {   # <pipeline json>
    local sock=/tmp/zm-test.sock out
    rm -f "$sock"
    zm-core --socket "$sock" --monitor-id 0 > /tmp/worker.log 2>&1 &
    local pid=$!
    for _ in $(seq 1 50); do [ -S "$sock" ] && break; sleep 0.1; done
    out="$("$TREE/wl_dump" "$sock" 5 "{\"cmd\":\"configure\",\"request_id\":1,\"pipeline\":$1}" 2>&1)"
    kill "$pid" 2> /dev/null; wait "$pid" 2> /dev/null
    printf '%s\n' "$out"
}
CLIP="$SRC/packaging/windows/smoke.mp4"   # 128x96, 2 s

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

step "a third-party plugin, built with $DEV"
if quiet pm_files "$dev_pkg" && quiet pm_names $BUILD_TOOLS; then
    pass "$PM installs $DEV"
else
    fail "$PM installs $DEV"; tail -20 "$log"
fi
abi="$(python3 -c 'import json; print(json.load(open("/tmp/catalog.json"))["zm_next"]["plugin_abi"])')"
work="$(mktemp -d)"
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
quiet pm_remove zm-next zm-next-plugins-ai "$DEV" || { fail "$PM removes the packages"; tail -20 "$log"; }
check '[ ! -e "$TREE" ] && [ ! -e /usr/bin/zm-core ] && [ ! -e /usr/share/zm-next ] && [ ! -e /usr/lib/systemd/system/zm-api.service.d ]' \
      "nothing is left behind ($(ls -A "$TREE" 2> /dev/null | tr '\n' ' '))"

printf '\n%s\n' "$([ "$fails" -eq 0 ] && echo "all passed" || echo "$fails failure(s)")"
[ "$fails" -eq 0 ]
