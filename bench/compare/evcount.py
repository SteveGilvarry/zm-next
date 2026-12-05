#!/usr/bin/env python3
"""evcount: count EVENT frames on zm-next worker sockets, events only (no media).

Connects to each socket, sends Subscribe {video:false, audio:false, events:true}
so the worker doesn't copy media to it, and for --duration seconds counts EVENT
frames by code and, where the JSON detail has one, by "type" (motion,
detection, ...). Prints one JSON object per socket.

  bench/compare/evcount.py --duration 300 /tmp/zmn/101.sock /tmp/zmn/102.sock

With --log DIR every event is also appended to DIR/<socket name>.jsonl as
{"t": wall clock, "code": ..., "detail": {...}}, flushed line by line, so a
run can be stopped with SIGTERM and still leave a usable timeline.
"""

import argparse
import json
import os
import select
import signal
import socket
import struct
import time
from collections import Counter

HEADER = 24
SUBSCRIBE, EVENT = 0x10, 0x06
TLV_JSON = 0x10


def frame(msg_type: int, payload: bytes) -> bytes:
    length = HEADER - 4 + len(payload)
    return struct.pack("<IBBBBIIQ", length, 1, msg_type, 2, 0, 0, 0, 0) + payload


def event_detail(body: bytes) -> tuple[int, dict | None]:
    code = struct.unpack_from("<H", body, 0)[0]
    pos = 2
    while pos + 3 <= len(body):
        tag = body[pos]
        n = struct.unpack_from("<H", body, pos + 1)[0]
        value = body[pos + 3:pos + 3 + n]
        pos += 3 + n
        if tag == TLV_JSON:
            try:
                return code, json.loads(value)
            except ValueError:
                return code, None
    return code, None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("sockets", nargs="+")
    ap.add_argument("--duration", type=float, default=60)
    ap.add_argument("--log", help="directory for a per-socket JSON-lines timeline of every event")
    a = ap.parse_args()
    stop = []
    signal.signal(signal.SIGTERM, lambda *_: stop.append(1))
    if a.log:
        os.makedirs(a.log, exist_ok=True)

    conns = {}
    for path in a.sockets:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(path)
        s.sendall(frame(SUBSCRIBE, json.dumps({"video": False, "audio": False, "events": True}).encode()))
        conns[s] = {"path": path, "buf": b"", "codes": Counter(), "types": Counter()}
        if a.log:
            name = os.path.splitext(os.path.basename(path))[0] + ".jsonl"
            conns[s]["log"] = open(os.path.join(a.log, name), "a", buffering=1)

    end = time.monotonic() + a.duration
    while conns and not stop and time.monotonic() < end:
        ready, _, _ = select.select(list(conns), [], [], 0.5)
        for s in ready:
            st = conns[s]
            data = s.recv(1 << 16)
            if not data:
                st["closed"] = True
                continue
            st["buf"] += data
            while len(st["buf"]) >= HEADER:
                length, _v, mtype = struct.unpack_from("<IBB", st["buf"], 0)
                total = 4 + length
                if len(st["buf"]) < total:
                    break
                body = st["buf"][HEADER:total]
                st["buf"] = st["buf"][total:]
                if mtype == EVENT and len(body) >= 2:
                    code, detail = event_detail(body)
                    st["codes"][f"0x{code:04x}"] += 1
                    if isinstance(detail, dict) and "type" in detail:
                        st["types"][detail["type"]] += 1
                    if "log" in st:
                        st["log"].write(json.dumps({"t": round(time.time(), 3), "code": code, "detail": detail}) + "\n")
    for s, st in conns.items():
        print(json.dumps({"socket": st["path"], "duration_s": a.duration, "codes": st["codes"],
                          "types": st["types"], "closed_early": st.get("closed", False)}))
        s.close()


if __name__ == "__main__":
    main()
