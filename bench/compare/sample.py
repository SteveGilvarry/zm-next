#!/usr/bin/env python3
"""sample: server-side cost of a surveillance stack, per process group, over time.

Linux only. Every --interval seconds it reads /proc for every process, assigns
each to a group by executable name, and records per group:
  cpu   % of one core, from utime+stime deltas (children that exited in between
        are not counted, so short-lived CGI processes are under-counted; zms
        streams live as long as the viewer, so they are counted)
  pss   MiB, proportional set size from /proc/<pid>/smaps_rollup (needs root for
        other users' processes; run with sudo)
  procs number of processes
  write MiB/s written to storage (write_bytes from /proc/<pid>/io; root needed)
plus whole-system cpu % (all cores = 100 * ncpu) and network rx/tx Mbit/s.

Writes one CSV row per sample and group, and prints a summary table of medians
at the end (Ctrl+C or --duration).

  sudo bench/compare/sample.py --duration 300 --label classic-4cam-0viewers --out /home/steve/bench
"""

import argparse
import csv
import os
import signal
import statistics
import sys
import time
from pathlib import Path

# Group name -> executable basenames (comm or argv[0] basename).
GROUPS = {
    "zmc": ["zmc"],
    "zma": ["zma"],
    "zms": ["zms", "nph-zms"],
    "zm-perl": ["zmdc.pl", "zmfilter.pl", "zmwatch.pl", "zmstats.pl", "zmtelemetry.pl", "zmaudit.pl",
                "zmupdate.pl", "zmtrigger.pl", "zm_rtsp_server"],
    "web": ["apache2", "php-fpm8.3", "php-fpm", "nginx"],
    "db": ["mariadbd", "mysqld"],
    "zm-api": ["zm-api"],
    "zm-core": ["zm-core"],
    "zm-infer": ["zm-infer"],
}
TICKS = os.sysconf("SC_CLK_TCK")
NCPU = os.cpu_count() or 1


def group_of(pid: str) -> str | None:
    try:
        comm = Path(f"/proc/{pid}/comm").read_text().strip()
        argv0 = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0", 1)[0].decode(errors="replace")
    except OSError:
        return None
    names = {comm, os.path.basename(argv0)}
    # Perl daemons run as "perl /usr/bin/zmdc.pl ..."; look at argv[1] too.
    if comm.startswith("perl") or comm.startswith("zm"):
        try:
            parts = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")
            names.update(os.path.basename(p.decode(errors="replace")) for p in parts[:2])
        except OSError:
            pass
    for g, exes in GROUPS.items():
        if names & set(exes):
            return g
    return None


def proc_cpu_ticks(pid: str) -> int:
    stat = Path(f"/proc/{pid}/stat").read_text()
    fields = stat[stat.rindex(")") + 2:].split()
    return int(fields[11]) + int(fields[12])  # utime + stime


def proc_write_bytes(pid: str) -> int:
    try:
        for line in Path(f"/proc/{pid}/io").read_text().splitlines():
            if line.startswith("write_bytes:"):
                return int(line.split()[1])
    except OSError:
        pass
    return 0


def proc_pss_kib(pid: str) -> int:
    try:
        for line in Path(f"/proc/{pid}/smaps_rollup").read_text().splitlines():
            if line.startswith("Pss:"):
                return int(line.split()[1])
    except OSError:
        pass
    return 0


def system_ticks() -> tuple[int, int]:
    f = [int(x) for x in Path("/proc/stat").read_text().splitlines()[0].split()[1:]]
    idle = f[3] + f[4]
    return sum(f), idle


def net_bytes() -> tuple[int, int]:
    rx = tx = 0
    for line in Path("/proc/net/dev").read_text().splitlines()[2:]:
        name, data = line.split(":", 1)
        if name.strip() == "lo":
            continue
        v = data.split()
        rx += int(v[0])
        tx += int(v[8])
    return rx, tx


def snapshot():
    procs = {}
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        g = group_of(pid)
        if g is None:
            continue
        try:
            procs[pid] = (g, proc_cpu_ticks(pid), proc_write_bytes(pid))
        except OSError:
            continue
    return procs


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--interval", type=float, default=5.0)
    ap.add_argument("--duration", type=float, default=0, help="seconds; 0 = until Ctrl+C")
    ap.add_argument("--label", required=True, help="scenario name, stored in every row")
    ap.add_argument("--out", type=Path, default=Path("."))
    a = ap.parse_args()

    a.out.mkdir(parents=True, exist_ok=True)
    path = a.out / f"{a.label}.csv"
    stop = False

    def on_signal(*_):
        nonlocal stop
        stop = True

    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    rows = []
    prev = snapshot()
    prev_sys = system_ticks()
    prev_net = net_bytes()
    prev_t = time.monotonic()
    start = prev_t
    with open(path, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["label", "t_s", "group", "procs", "cpu_pct", "pss_mib", "sys_cpu_pct", "rx_mbit", "tx_mbit",
                    "write_mib_s"])
        while not stop:
            time.sleep(a.interval)
            now = time.monotonic()
            dt = now - prev_t
            cur = snapshot()
            sys_t = system_ticks()
            net = net_bytes()
            sys_cpu = 100.0 * NCPU * (1 - (sys_t[1] - prev_sys[1]) / max(1, sys_t[0] - prev_sys[0]))
            rx = (net[0] - prev_net[0]) * 8 / 1e6 / dt
            tx = (net[1] - prev_net[1]) * 8 / 1e6 / dt
            per = {g: [0, 0.0, 0, 0] for g in GROUPS}
            for pid, (g, ticks, wbytes) in cur.items():
                base_ticks, base_w = (prev[pid][1], prev[pid][2]) if pid in prev else (ticks, wbytes)
                per[g][0] += 1
                per[g][1] += 100.0 * (ticks - base_ticks) / TICKS / dt
                per[g][2] += proc_pss_kib(pid)
                per[g][3] += max(0, wbytes - base_w)
            t_s = round(now - start, 1)
            for g, (n, cpu, pss, wr) in per.items():
                if n == 0:
                    continue
                row = [a.label, t_s, g, n, round(cpu, 1), round(pss / 1024, 1), round(sys_cpu, 1),
                       round(rx, 2), round(tx, 2), round(wr / dt / 1048576, 2)]
                w.writerow(row)
                rows.append(row)
            fh.flush()
            prev, prev_sys, prev_net, prev_t = cur, sys_t, net, now
            if a.duration and now - start >= a.duration:
                break

    if not rows:
        print("no samples", file=sys.stderr)
        return
    print(f"\n{a.label}: {len({r[1] for r in rows})} samples every {a.interval:g}s -> {path}")
    print(f"{'group':10} {'procs':>5} {'cpu %':>7} {'pss MiB':>8} {'write MiB/s':>11}")
    for g in GROUPS:
        gr = [r for r in rows if r[2] == g]
        if gr:
            print(f"{g:10} {statistics.median(r[3] for r in gr):>5g} {statistics.median(r[4] for r in gr):>7.1f} "
                  f"{statistics.median(r[5] for r in gr):>8.1f} {statistics.mean(r[9] for r in gr):>11.2f}")
    ts = {r[1]: r for r in rows}.values()
    print(f"{'system':10} {'':>5} {statistics.median(r[6] for r in ts):>7.1f}   "
          f"rx {statistics.median(r[7] for r in ts):.1f} / tx {statistics.median(r[8] for r in ts):.1f} Mbit/s"
          f"  (medians; cpu 100 = one core, {NCPU} cores)")


if __name__ == "__main__":
    main()
