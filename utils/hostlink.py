#!/usr/bin/env python3
"""
Read what the BrebOS kernel sends to the host (see src/kernel/misc/HostLink.h).

QEMU backs the guest RAM with a file, in which the kernel keeps ring buffers of text lines:
    @<channel> <uptime ms> <payload>
Channels: con (console text), sys (kernel events), proc (process events), stat (periodic snapshots, see dashboard.py).
Reading never disturbs the guest, and works after it crashed. Several readers can run at the same time.

Usage:
    hostlink.py log [-f] [-c CHANNEL]   print the lines (-f: keep following, -c: only this channel, repeatable.
                                        Default: all but stat)
    hostlink.py screen                  print the text currently on screen

Reads the VM started by vm.py, or the one started by `make run` with --run.
"""

import argparse
import hashlib
import heapq
import mmap
import os
import re
import struct
import sys
import time
from typing import NamedTuple

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STATE_DIR = os.environ.get("BREBOS_VM_DIR", os.path.join(ROOT, "build", "vm"))
# In /dev/shm so that the guest RAM is never written to disk
VM_RAM = f"/dev/shm/brebos-vm-{hashlib.sha1(os.path.abspath(STATE_DIR).encode()).hexdigest()[:8]}.ram"
RUN_RAM = "/dev/shm/brebos-run.ram"  # Keep in sync with RUN_RAM in the Makefile

# Layout of HostLink::RingHeader
MAGIC = b"BREBLINK"
PAGE_SIZE = 4096
HEADER = struct.Struct("<8sIIII8s")  # magic, size, boot_id, head, tail, name
DATA_OFFSET = PAGE_SIZE
KERNEL_START, KERNEL_MAX_END = 0x100000, 0x400000

ESCAPE = re.compile(r"\\(?:x([0-9a-f]{2})|(n)|(\\))")


def parse_slabs(payload):
    """Parses "slab <object size>:<objects>/<capacity>...". Returns {object size: (objects, capacity)}"""
    slabs = {}
    for entry in payload.split()[1:]:
        object_size, objects, capacity = map(int, re.split("[:/]", entry))
        # Allocators may only differ by their alignment
        before = slabs.get(object_size, (0, 0))
        slabs[object_size] = before[0] + objects, before[1] + capacity
    return dict(sorted(slabs.items()))


def distance(end, start):
    """Positions are 32-bit and wrap around"""
    return (end - start) & 0xFFFFFFFF


class Line(NamedTuple):
    channel: str
    ms: int
    payload: str

    def __str__(self):
        return f"@{self.channel} {self.ms} {self.payload}"

    def text(self):
        """Payload without escape sequences"""
        return ESCAPE.sub(lambda m: chr(int(m[1], 16)) if m[1] else "\n" if m[2] else "\\", self.payload)

    def fields(self):
        """Splits "<kind> key=value..." payloads. bin is always the last key, as it may contain spaces"""
        kind, _, rest = self.payload.partition(" ")
        rest, has_bin, binary = rest.partition("bin=")
        fields = dict(field.split("=", 1) for field in rest.split())
        if has_bin:
            fields["bin"] = binary
        return kind, fields


def parse(data):
    lines = []
    for raw in data.decode("ascii", errors="replace").splitlines():
        parts = raw.split(" ", 2)
        if len(parts) == 3 and parts[0].startswith("@") and parts[1].isdigit():
            lines.append(Line(parts[0][1:], int(parts[1]), parts[2]))
    return lines


class Reader:
    """Reads the lines sent since the last call to read(), or since the boot for the first one"""

    def __init__(self, path=VM_RAM, name="main"):
        self.name = name.encode()
        with open(path, "rb") as f:
            self.ram = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        self.ring = None
        self.boot_id = None
        self.pos = 0
        self.lost = 0  # Bytes overwritten before they could be read

    def _is_ring(self, page):
        magic, *_, name = HEADER.unpack_from(self.ram, page)
        return magic == MAGIC and name.rstrip(b"\0") == self.name

    def _header(self):
        """Returns size, boot_id, head, tail, or None if the kernel has not started yet"""
        if self.ring is None or not self._is_ring(self.ring):
            self.ring = next(filter(self._is_ring, range(KERNEL_START, KERNEL_MAX_END, PAGE_SIZE)), None)
            if self.ring is None:
                return None
        return HEADER.unpack_from(self.ram, self.ring)[1:5]

    def read(self):
        return parse(self.read_bytes())

    def read_bytes(self):
        """read() without the parsing, to keep up with fast outputs"""
        header = self._header()
        if header is None:
            return b""
        size, boot_id, head, tail = header
        if boot_id != self.boot_id:
            self.boot_id = boot_id
            self.pos = 0

        n = distance(head, self.pos)
        start = self.pos % size
        ring_data = self.ring + DATA_OFFSET
        if n > size:
            data = b""  # Way too late, handled below
        else:
            data = self.ram[ring_data + start:ring_data + min(start + n, size)]
            data += self.ram[ring_data:ring_data + n - len(data)]

        # Drop what the kernel overwrote, including while the copy was made
        header = self._header()
        if header is None or header[1] != boot_id:
            return b""  # Reset in the meantime
        lost = distance(header[3], self.pos)
        if 0 < lost < 1 << 31:
            if n > size or lost > n:
                self.pos = header[3]
                self.lost += lost
                return self.read_bytes()
            # The first line left is most likely incomplete
            line_end = data.find(b"\n", lost)
            lost = line_end + 1 if line_end != -1 else n
            data = data[lost:]
            self.lost += lost
        self.pos = head
        return data


class Console:
    """Rebuilds the displayed text from the console channel, the same way FB::putchar does"""

    def __init__(self):
        self.cols = self.rows = None
        self.lines = [""]

    def feed(self, line):
        if line.channel == "sys" and line.payload.startswith("screen "):
            size = dict(field.split("=") for field in line.payload.split()[1:])
            self.cols, self.rows = int(size["cols"]), int(size["rows"])
        elif line.channel == "con":
            for c in line.text():
                self._putchar(c)

    def _putchar(self, c):
        if c == "\f":
            self.lines = [""]
        elif c == "\n":
            self.lines.append("")
        elif c == "\b":
            if self.lines[-1]:
                self.lines[-1] = self.lines[-1][:-1]
            elif len(self.lines) > 1:
                self.lines.pop()
                self.lines[-1] = self.lines[-1][:-1]
        else:
            self.lines[-1] += c if c.isprintable() else "?"
            if len(self.lines[-1]) == self.cols:
                self.lines.append("")

    def text(self):
        """Everything since the last screen clear"""
        return "\n".join(self.lines).rstrip()

    def screen(self):
        return "\n".join(self.lines[-self.rows:] if self.rows else self.lines).rstrip()


def warn_lost(reader):
    if reader.lost:
        print(f"hostlink: {reader.lost} bytes overwritten before being read", file=sys.stderr)
        reader.lost = 0


def screen_text(path=VM_RAM):
    console = Console()
    for line in Reader(path).read():
        console.feed(line)
    return console.screen()


def cmd_log(args, path):
    readers = [Reader(path)]
    if "stat" in (args.channel or []):
        readers.append(Reader(path, "stat"))
    while True:
        for line in heapq.merge(*(reader.read() for reader in readers), key=lambda l: l.ms):
            if not args.channel or line.channel in args.channel:
                print(line, flush=args.follow)
        for reader in readers:
            warn_lost(reader)
        if not args.follow:
            break
        time.sleep(0.05)  # Writes to the guest RAM cannot be waited for


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--run", action="store_true", help="read the VM started by `make run`")
    sub = parser.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("log")
    p.add_argument("-f", "--follow", action="store_true")
    p.add_argument("-c", "--channel", action="append")
    sub.add_parser("screen")
    args = parser.parse_args()

    path = RUN_RAM if args.run else VM_RAM
    if not os.path.exists(path):
        sys.exit(f"hostlink.py: no VM RAM at {path}, start the VM first")
    try:
        if args.cmd == "log":
            cmd_log(args, path)
        else:
            print(screen_text(path))
    except (KeyboardInterrupt, BrokenPipeError):
        sys.stderr.close()


if __name__ == "__main__":
    main()
