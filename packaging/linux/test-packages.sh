#!/usr/bin/env bash
# Install zm-next's packages on a clean system and use them. Run as root in a
# fresh container of each system the packages are meant for:
#
#   docker run --rm -v "$PWD":/src:ro -v "$PWD/dist":/debs:ro ubuntu:24.04 \
#       /src/packaging/linux/test-packages.sh
#
# Checks, in order:
#   * apt installs zm-next and zm-next-plugins-ai from the files alone
#   * every binary finds all its libraries, and FFmpeg and ONNX Runtime come
#     from /usr/lib/zm-next/lib
#   * zm-core lists every packaged plugin and rejects none
#   * a worker takes a pipeline over its socket: file -> decode -> motion + detect
#   * with zm-next-dev, the template plugin builds and packages; its package
#     installs, the plugin is listed as third_party, runs, and is gone when removed
#   * apt refuses a plugin package built for another plugin ABI
#   * removing the packages leaves nothing behind
set -uo pipefail

SRC="${SRC:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
DEBS="${DEBS:-/debs}"
TREE=/usr/lib/zm-next
export DEBIAN_FRONTEND=noninteractive
fails=0
pass() { echo "  PASS: $1"; }
fail() { echo "  FAIL: $1"; fails=$((fails + 1)); }
check() { if eval "$1"; then pass "$2"; else fail "$2"; fi; }
step() { printf '\n%s\n' "$*"; }
quiet_apt() { apt-get -y -qq -o Dpkg::Use-Pty=0 "$@" > /tmp/apt.log 2>&1; }

step "install"
apt-get update -qq > /dev/null
if quiet_apt install --no-install-recommends python3 file "$DEBS"/zm-next_*.deb "$DEBS"/zm-next-plugins-ai_*.deb; then
    pass "apt installs zm-next and zm-next-plugins-ai"
else
    fail "apt installs zm-next and zm-next-plugins-ai"; tail -20 /tmp/apt.log; exit 1
fi
check '[ "$(readlink -f /usr/bin/zm-core)" = "$TREE/zm-core" ]' "zm-core is on PATH"
check 'grep -q "APP_ZMNEXT__WORKER__BINARY=$TREE/zm-core" /usr/lib/systemd/system/zm-api.service.d/20-zm-next.conf' \
      "the zm-api drop-in names the worker"
check '[ -d "$TREE/plugins-third-party" ]' "plugins-third-party exists"

step "libraries"
missing="" outside=""
while IFS= read -r f; do
    file -b "$f" 2>/dev/null | grep -q ELF || continue
    out="$(ldd "$f" 2>&1)"
    echo "$out" | grep -q "not found" && missing="$missing\n$f: $(echo "$out" | grep 'not found' | tr -s ' \t' ' ' | tr '\n' ';')"
    # ldd gives the path as the loader built it: .../plugins/x/../../lib/libavcodec.so.61
    while read -r lib; do
        case "$(realpath -m "$lib")" in "$TREE"/lib/*) ;; *) outside="$outside\n$f: $lib" ;; esac
    done < <(echo "$out" | awk '/lib(av|sw)[a-z]+\.so|libonnxruntime/ && $2 == "=>" {print $3}')
done < <(find "$TREE" -type f)
check '[ -z "$missing" ]' "every binary finds its libraries$(printf '%b' "$missing")"
check '[ -z "$outside" ]' "FFmpeg and ONNX Runtime come from $TREE/lib$(printf '%b' "$outside")"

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

step "a third-party plugin, built with zm-next-dev"
if quiet_apt install --no-install-recommends "$DEBS"/zm-next-dev_*.deb g++ make cmake nlohmann-json3-dev dpkg-dev file; then
    pass "apt installs zm-next-dev"
else
    fail "apt installs zm-next-dev"; tail -20 /tmp/apt.log
fi
work="$(mktemp -d)"
cp -r /usr/share/zm-next/sdk/template "$work/plugin"
if (cd "$work/plugin" && cmake -B build -DCMAKE_BUILD_TYPE=Release > "$work/build.log" 2>&1 &&
    cmake --build build >> "$work/build.log" 2>&1 &&
    cmake --build build --target example_tally_check_schema >> "$work/build.log" 2>&1 &&
    cd build && cpack -G DEB >> "$work/build.log" 2>&1); then
    pass "the template builds, passes its schema check and packages"
else
    fail "the template builds, passes its schema check and packages"; tail -30 "$work/build.log"
fi
deb="$(ls "$work"/plugin/build/zm-next-plugin-example-tally_*.deb 2> /dev/null | head -1)"
abi="$(python3 -c 'import json; print(json.load(open("/tmp/catalog.json"))["zm_next"]["plugin_abi"])')"
check '[ -n "$deb" ]' "the package is named zm-next-plugin-example-tally"
check 'dpkg-deb -f "$deb" Depends | grep -q "zm-next-plugin-abi-$abi"' "and depends on zm-next-plugin-abi-$abi"
if [ -n "$deb" ] && quiet_apt install "$deb"; then pass "apt installs it"; else fail "apt installs it"; tail -20 /tmp/apt.log; fi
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
quiet_apt remove zm-next-plugin-example-tally || fail "apt removes it"
left="$(zm-core --catalog | python3 -c 'import json,sys; c=json.load(sys.stdin); print([p["kind"] for p in c["plugins"] if p["kind"]=="example_tally"] + c["plugins_rejected"])')"
check '[ "$left" = "[]" ]' "removed, it is gone from the catalog (left: $left)"
echo '{"plugins":[{"kind":"capture_file","children":[{"kind":"example_tally"}]}]}' | zm-core --pipeline - > /tmp/gone.log 2>&1
check '[ $? -eq 64 ] && grep -q "plugin .example_tally. is not installed" /tmp/gone.log' \
      "and a pipeline that names it stops with exit 64 and says so"

step "a plugin for another plugin ABI"
fake="$work/fake"
mkdir -p "$fake/DEBIAN" "$fake$TREE/plugins-third-party/future"
printf 'Package: zm-next-plugin-future\nVersion: 1.0\nArchitecture: all\nMaintainer: nobody <nobody@example.com>\nDepends: zm-next-plugin-abi-%s\nDescription: built for a plugin ABI this zm-next does not have\n' "$((abi + 1))" > "$fake/DEBIAN/control"
dpkg-deb --build "$fake" "$work/future.deb" > /dev/null
if quiet_apt install "$work/future.deb"; then
    fail "apt refuses it"
else
    pass "apt refuses it"
fi

step "remove"
quiet_apt purge zm-next zm-next-plugins-ai zm-next-dev || fail "apt purges the packages"
check '[ ! -e "$TREE" ] && [ ! -e /usr/bin/zm-core ] && [ ! -e /usr/share/zm-next ]' \
      "nothing is left behind ($(ls -A "$TREE" 2> /dev/null | tr '\n' ' '))"

printf '\n%s\n' "$([ "$fails" -eq 0 ] && echo "all passed" || echo "$fails failure(s)")"
[ "$fails" -eq 0 ]
