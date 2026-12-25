#!/usr/bin/env python3
"""
Live view of the processes and memory of a BrebOS VM, from what the kernel sends to the host (see hostlink.py).

Usage:
    dashboard.py            VM started by vm.py
    dashboard.py --run      VM started by `make run`
    dashboard.py --once     print the current state and exit

Keys: q quit, c sort by CPU usage, p sort by PID
"""

import argparse
import collections
import curses
import os
import signal
import sys

import hostlink

NUM_EVENTS = 200
SLAB_HISTORY = 20  # Slab growth is measured over that many snapshots


class State:
    """Everything known about the VM"""

    def __init__(self, path):
        self.path = path
        self.inode = None
        self._reset()

    def _reset(self):
        self.pending = None  # Snapshot whose lines are being received
        self.cpu = None  # Last complete snapshot: its cpu line
        self.procs = {}  # and its processes, by PID
        self.usage = {}  # CPU usage (%) by PID, during the last period
        self.idle = None
        self.ms = 0
        self.names = {}
        self.mem = None  # Last mem line
        self.slabs = collections.deque(maxlen=SLAB_HISTORY + 1)
        self.events = collections.deque(maxlen=NUM_EVENTS)

    def update(self):
        """Returns False if there is no VM"""
        try:
            inode = os.stat(self.path).st_ino
        except FileNotFoundError:
            self.inode = None
            return False
        if inode != self.inode:  # Another VM was started
            try:
                self.readers = hostlink.Reader(self.path), hostlink.Reader(self.path, "stat")
            except (FileNotFoundError, ValueError):  # Removed in the meantime, or not sized by QEMU yet
                return False
            self.inode = inode
            self._reset()

        events, stats = self.readers
        for line in events.read():
            if line.channel == "sys" and line.payload == "boot":
                self._reset()
            elif line.channel == "proc":
                self._event(line)
        for line in stats.read():
            if line.channel == "stat":
                self._stat(line)
        return True

    def _event(self, line):
        kind, f = line.fields()
        pid = int(f["pid"])
        if kind == "fork":
            text = f"fork {pid} from {f['ppid']}"
            self.names[pid] = self.names.get(int(f["ppid"]), "?")
        elif kind == "exec":
            text = f"exec {pid} {f['bin']}"
            self.names[pid] = f["bin"]
        elif kind == "exit":
            text = f"exit {pid} {self.names.pop(pid, '?')}: {describe_status(int(f['status']))}, " \
                   f"{int(f['cpu_us']) / 1000:.1f} ms CPU"
        else:
            text = f"{kind} {f}"
        self.events.append(f"{line.ms / 1000:9.2f}  {text}")

    def _stat(self, line):
        if line.payload.startswith("slab "):
            self.slabs.append(hostlink.parse_slabs(line.payload))
            return
        kind, f = line.fields()
        if kind == "mem":
            self.mem = {key: int(value) for key, value in f.items()}
            return
        if kind == "cpu":
            self.pending = (f, {})
            return
        if kind != "proc" or self.pending is None or f["snap"] != self.pending[0]["snap"]:
            return
        cpu, procs = self.pending
        procs[int(f["pid"])] = f
        if len(procs) < int(cpu["procs"]):
            return

        # Snapshot complete. Compare it with the previous one
        period = int(cpu["uptime_us"]) - int(self.cpu["uptime_us"]) if self.cpu else 0
        self.usage, self.idle = {}, None
        if period > 0:
            self.idle = 100 * (int(cpu["idle_us"]) - int(self.cpu["idle_us"])) / period
            for pid, proc in procs.items():
                used = int(proc["cpu_us"])
                before = int(self.procs[pid]["cpu_us"]) if pid in self.procs else 0
                # Less than before: the PID was reused
                self.usage[pid] = 100 * (used - before if used >= before else used) / period
        self.cpu, self.procs, self.ms = cpu, procs, line.ms
        self.pending = None

    def summary(self):
        if self.cpu is None:
            return "waiting for the kernel..."
        busy = "?" if self.idle is None else f"{min(max(100 - self.idle, 0), 100):.0f}%"
        return f"CPU {busy}   {len(self.procs)} processes   up {self.ms / 1000:.1f} s"

    def memory(self, width):
        """Lines describing the memory usage"""
        if self.mem is None or not self.slabs:
            return []
        m = self.mem
        other = m["used_kb"] - m["fixed_kb"] - m["cache_kb"] - m["slab_kb"]
        total = f" / {size(m['total_kb'])}" if m["total_kb"] else ""
        lines = [f"MEM {size(m['used_kb'])}{total}:   fixed {size(m['fixed_kb'])}   cache {size(m['cache_kb'])} "
                 f"({size(m['dirty_kb'])} dirty)   slabs {size(m['slab_kb'])}   other {size(other)}"]
        line = "SLABS"
        old, new = self.slabs[0], self.slabs[-1]
        for object_size, (objects, _) in new.items():
            diff = objects - old.get(object_size, (0, 0))[0]
            entry = f"  {object_size}:{objects}" + (f"({diff:+})" if diff else "")
            if len(line) + len(entry) >= width:
                lines.append(line)
                line = "     "
            line += entry
        return lines + [line]

    HEADER = f"{'PID':>3} {'PPID':>4} {'STATE':<8} {'CPU%':>5} {'CPU TIME':>10} {'RES':>7} {'SHARED':>7} {'VIRT':>7} {'FDS':>3}  BIN"

    def rows(self, by_cpu):
        def key(pid):
            return (-self.usage.get(pid, 0), pid) if by_cpu else pid

        rows = []
        for pid in sorted(self.procs, key=key):
            p = self.procs[pid]
            rows.append(f"{pid:>3} {p['ppid']:>4} {p['state']:<8} {self.usage.get(pid, 0):>5.1f} "
                        f"{int(p['cpu_us']) / 1000:>7.1f} ms {size(p['res_kb']):>7} {size(p['shared_kb']):>7} "
                        f"{size(p['virt_kb']):>7} {p['fds']:>3}  {p['bin']}")
        return rows


def size(kb):
    kb = int(kb)
    return "-" if kb == 0 else f"{kb} K" if kb < 1024 else f"{kb / 1024:.1f} M"


def describe_status(status):
    """Cf. wait.h"""
    if sig := status & 0x7F:
        try:
            return f"killed by {signal.Signals(sig).name}"
        except ValueError:
            return f"killed by signal {sig}"
    return f"status {status >> 8 & 0xFF}"


def run(screen, state):
    curses.curs_set(0)
    screen.timeout(100)
    by_cpu = False
    while True:
        running = state.update()
        height, width = screen.getmaxyx()
        screen.erase()

        def put(y, text, attr=0):
            if 0 <= y < height:
                screen.addnstr(y, 0, text, width - 1, attr)

        if not running:
            put(0, "No VM running", curses.A_BOLD)
        else:
            put(0, state.summary(), curses.A_BOLD)
            y = 1
            for line in state.memory(width):
                put(y, line)
                y += 1
            put(y + 1, state.HEADER.ljust(width), curses.A_REVERSE)
            rows = state.rows(by_cpu)
            for i, row in enumerate(rows):
                put(y + 2 + i, row)
            y += 3 + len(rows)
            put(y, "EVENTS".ljust(width), curses.A_REVERSE)
            room = height - y - 1
            for i, event in enumerate(list(state.events)[-room:] if room > 0 else []):
                put(y + 1 + i, event)
        screen.refresh()

        key = screen.getch()
        if key == ord("q"):
            return
        if key in (ord("c"), ord("p")):
            by_cpu = key == ord("c")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--run", action="store_true", help="show the VM started by `make run`")
    parser.add_argument("--once", action="store_true", help="print the current state and exit")
    args = parser.parse_args()

    state = State(hostlink.RUN_RAM if args.run else hostlink.VM_RAM)
    if args.once:
        if not state.update():
            sys.exit("dashboard.py: no VM running")
        print(state.summary(), *state.memory(120), "", state.HEADER, *state.rows(False), "", *state.events, sep="\n")
        return
    try:
        curses.wrapper(run, state)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
