#!/usr/bin/env python3
"""
Test TCP reception with a fake server that sends segments in a chosen order.

The server never times out nor resends anything, so the kernel can be paused in a debugger for as long as needed.
It starts its own headless VM (vm.py). Run `make` first.

Usage:
    tcp_peer.py                 run every scenario
    tcp_peer.py hole reverse    run these ones
    tcp_peer.py --list          describe the scenarios
    tcp_peer.py hole --gdb      debug one: GDB stub on :1234, and each segment is sent when Enter is pressed
"""
import argparse
import os
import re
import socket
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vm

LINE = 10
WINDOW = 65535  # Announced by the kernel
MSS = 1460
FIN, SYN, ACK = 1, 2, 16

# Segments to send, as (first byte, last byte excluded) in the response body. The ones that end with the body carry the FIN
SCENARIOS = {
    "inorder": ("no hole, to check that the basics work",
                [(0, 1000), (1000, 2000), (2000, 3000)]),
    "hole": ("one segment arrives too early, then the missing one",
             [(0, 500), (1000, 1500), (500, 1000), (1500, 3000 - 100), (2900, 3000)]),
    "several": ("several consecutive segments after the hole, in order",
                [(500, 1000), (1000, 1500), (1500, 2000), (0, 500), (2000, 3000)]),
    "reverse": ("everything arrives backwards, except the end",
                [(1500, 2000), (1000, 1500), (500, 1000), (0, 500), (2000, 3000)]),
    "twoholes": ("filling the first hole must not skip the second one",
                 [(500, 1000), (1500, 2000), (0, 500), (1000, 1500), (2000, 3000)]),
    "duplicate": ("the same early segment arrives twice",
                  [(500, 1000), (1000, 1500), (1000, 1500), (500, 1000), (0, 500), (1500, 3000 - 100), (2900, 3000)]),
    "longer": ("an early segment is resent with more data",
               [(500, 800), (500, 1500), (0, 500), (1500, 2500), (2500, 3000)]),
    "overlap": ("an early segment overlaps the ones before and after it",
                [(500, 1000), (1500, 2000), (700, 1800), (0, 500), (2000, 3000)]),
    "fill": ("the missing segment also contains data that was already stored",
             [(500, 1000), (1000, 1500), (0, 700), (1500, 2500), (2500, 3000)]),
    "old": ("the missing segment begins with data that was already processed",
            [(0, 500), (1000, 1500), (200, 1000), (1500, 2500), (2500, 3000)]),
    "fin": ("the last segment, with the FIN, arrives before the missing one",
            [(0, 1000), (2000, 3000), (1000, 2000)]),
    "wrap": ("like reverse, but sequence numbers go past 2^32 in the stored data",
             [(1500, 2000), (1000, 1500), (500, 1000), (0, 500), (2000, 3000)]),
    "window": ("an early segment with the FIN ends after the window: only the part inside must be kept",
               [(65000, 66000)] + [(i, i + 1000) for i in range(0, 65000, 1000)] + [(65535, 66000)]),
    "flood": ("overlapping segments whose total size is larger than the window, the last one with the FIN",
              [(i, i + 1400) for i in range(10, 480, 10)] + [(1600, 3000), (0, 10)]),
}
# Scenarios in which the kernel may choose what to keep: any ACK that does not exceed what was sent is accepted, then the
# data is sent again from there
LENIENT = {"flood"}

GW, GUEST = bytes([10, 0, 2, 2]), bytes([10, 0, 2, 15])
MAC = b"\x52\x55\x0a\x00\x02\x02"


def checksum(b):
    b += b"\0" * (len(b) % 2)
    s = sum(struct.unpack("!%dH" % (len(b) // 2), b))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


class Link:
    """Ethernet link to the VM, through a QEMU socket netdev. Answers ARP and DHCP by itself."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1", 0))
            self.vm_addr = s.getsockname()
        self.netdev = f"socket,id=net0,udp=127.0.0.1:{self.sock.getsockname()[1]},localaddr=127.0.0.1:{self.vm_addr[1]}"
        self.segments = []
        self.cond = threading.Condition()
        self.network_up = threading.Event()  # DHCP is done
        threading.Thread(target=self.receive, daemon=True).start()

    def eth(self, dst, ethertype, payload):
        self.sock.sendto((dst + MAC + struct.pack("!H", ethertype) + payload).ljust(60, b"\0"), self.vm_addr)

    def ip(self, mac, dst, proto, payload):
        h = struct.pack("!BBHHHBBH", 0x45, 0, 20 + len(payload), 1, 0, 64, proto, 0) + GW + dst
        self.eth(mac, 0x800, h[:10] + struct.pack("!H", checksum(h)) + h[12:] + payload)

    def tcp(self, peer, seq, ack, flags, data=b""):
        mac, sport, dport = peer
        h = struct.pack("!HHIIBBHHH", sport, dport, seq % 2 ** 32, ack % 2 ** 32, 5 << 4, flags, 65535, 0, 0) + data
        c = checksum(GW + GUEST + struct.pack("!BBH", 0, 6, len(h)) + h)
        self.ip(mac, GUEST, 6, h[:16] + struct.pack("!H", c) + h[18:])

    def receive(self):
        while True:
            f = self.sock.recv(4000)
            src, ethertype = f[6:12], f[12:14]
            if ethertype == b"\x08\x06" and f[21] == 1 and f[38:42] == GW:
                self.eth(src, 0x806, struct.pack("!HHBBH", 1, 0x800, 6, 4, 2) + MAC + GW + src + f[28:32])
            elif ethertype == b"\x08\x00" and f[23] == 17 and f[36:38] == b"\x00\x43":
                self.dhcp(f[42:])
            elif ethertype == b"\x08\x00" and f[23] == 6:
                s = f[34:14 + struct.unpack("!H", f[16:18])[0]]
                sport, dport, seq, ack, offset, flags = struct.unpack("!HHIIBB", s[:14])
                with self.cond:
                    self.segments.append(dict(peer=(src, dport, sport), seq=seq, ack=ack, flags=flags,
                                              data=s[(offset >> 4) * 4:]))
                    self.cond.notify()

    def dhcp(self, q):
        discover = q[q.index(b"\x35\x01", 240) + 2] == 1
        r = b"\x02" + q[1:16] + GUEST + GW + b"\0" * 4 + q[28:44] + b"\0" * 192 + b"\x63\x82\x53\x63"
        r += bytes([53, 1, 2 if discover else 5, 54, 4]) + GW + bytes([1, 4, 255, 255, 255, 0, 3, 4]) + GW
        r += bytes([6, 4]) + GW + bytes([51, 4, 0, 1, 0x51, 0x80, 255])
        r = r.ljust(300, b"\0")
        self.ip(b"\xff" * 6, b"\xff" * 4, 17, struct.pack("!HHHH", 67, 68, 8 + len(r), 0) + r)
        if not discover:
            self.network_up.set()

    def next(self, timeout, match=lambda s: True):
        """Next TCP segment from the VM for which match is true, dropping the others. None on timeout"""
        end = None if timeout is None else time.monotonic() + timeout
        with self.cond:
            while True:
                while self.segments:
                    s = self.segments.pop(0)
                    if match(s):
                        return s
                left = None if end is None else end - time.monotonic()
                if left is not None and left <= 0:
                    return None
                self.cond.wait(left)

    def last(self, timeout):
        """Like next, but skips to the last segment if several ones are sent in a row"""
        s = self.next(timeout)
        while s and (n := self.next(0.03)):
            s = n
        return s


def body_of(name):
    size = max(end for _, end in SCENARIOS[name][1])  # Must be a multiple of LINE
    return b"".join(b"%-9.9s\n" % (b"%s%05d" % (name[:4].encode(), i)) for i in range(size // LINE))


def console():
    r = subprocess.run([sys.executable, "utils/hostlink.py", "log", "-c", "con"], cwd=vm.ROOT, capture_output=True,
                       text=True)
    return r.stdout


def run(link, name, gdb):
    """Runs a scenario, returns whether it passed"""
    print(f"\n=== {name}: {SCENARIOS[name][0]}")
    timeout = None if gdb else 1
    sent = list(SCENARIOS[name][1])
    lenient = name in LENIENT
    verbose = gdb or len(sent) <= 10
    body = body_of(name)
    BODY = len(body)
    headers = b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n" % BODY
    # Body byte 0 is sequence number `base`
    base = 2 ** 32 - 1200 if name == "wrap" else 1000000
    iss = base - len(headers) - 1

    link.segments.clear()
    typing = None
    for _ in range(10):
        typing = subprocess.Popen([sys.executable, "utils/vm.py", "type", "--timeout", "100000", "wget -h host -p 80 /x"],
                                  cwd=vm.ROOT, stdout=subprocess.PIPE, text=True)
        syn = link.next(2, lambda s: s["flags"] == SYN)
        if syn:
            break
        try:
            typing.wait(5)  # Network not ready yet
        except subprocess.TimeoutExpired:
            typing.kill()
            print("FAIL  the system does not respond")
            return False
        time.sleep(0.3)
    else:
        print("FAIL  no SYN received")
        return False

    peer, my_ack = syn["peer"], syn["seq"] + 1
    link.tcp(peer, iss, my_ack, SYN | ACK)
    get = link.next(timeout, lambda s: s["data"])
    if not get:
        print("FAIL  no GET received")
        return False
    my_ack += len(get["data"])
    link.tcp(peer, iss + 1, my_ack, ACK, headers)
    link.last(timeout)

    ok = True
    received = set()
    acked = 0
    print("      sent            ACK received   expected")
    if not verbose:
        print(f"      ({len(sent)} segments, only showing the wrong ACKs)")
    while sent:
        start, end = sent.pop(0)
        fin = end == BODY
        text = f"{start}-{end - 1}{' FIN' if fin else ''}"
        if gdb:
            input(f"Enter to send {text} ")
        # FIN consumes a sequence number. What is outside the window must be ignored
        received.update(range(max(start, acked), min(end + fin, acked + WINDOW)))
        expected = acked
        while expected in received:
            expected += 1
        link.tcp(peer, base + start, my_ack, ACK | (FIN if fin else 0), body[start:end])
        reply = link.last(timeout)
        got = None
        if reply:
            got = (reply["ack"] - base + 2 ** 31) % 2 ** 32 - 2 ** 31
        if lenient and got is not None and acked <= got <= expected and (start > acked or got >= min(end, BODY)):
            good = True
            if got > BODY > end:  # The FIN can only be accepted once it was received in full
                good = BODY in received
            received = {i for i in received if i >= got}
            expected = got
        else:
            good = got == expected
        ok &= good
        acked = expected
        if verbose or not good:
            print(f"{'ok  ' if good else 'FAIL'}  {text:<15} {'nothing' if got is None else got:<14} {expected}")
        if lenient and not sent and acked < BODY and good:
            sent = [(acked, min(acked + 1000, BODY))]
        if reply and reply["flags"] & FIN:
            link.tcp(peer, base + BODY + 1, reply["seq"] + 1, ACK)

    # wget prints the body once the connection is closed
    lines = body.decode().split()
    prefix = name[:4]
    shown = []
    for _ in range(30):
        shown = re.findall(re.escape(prefix) + r"\d{5}", console())
        if len(shown) >= len(lines):
            break
        time.sleep(0.1)
    if shown == lines:
        print("ok    data is identical")
    elif not shown:
        ok = False
        print("FAIL  wget did not print anything")
    else:
        ok = False
        i = next((i for i, (a, b) in enumerate(zip(shown, lines)) if a != b), min(len(shown), len(lines)))
        print(f"FAIL  data differs from body byte {i * LINE}: expected {lines[i] if i < len(lines) else 'the end'}, "
              f"got {shown[i] if i < len(shown) else 'the end'}")
    if typing.poll() is None:
        try:
            typing.wait(2)
        except subprocess.TimeoutExpired:
            typing.kill()
    return ok


def start_vm(link, gdb):
    popen = subprocess.Popen

    def patched(args, **kwargs):
        if args[0].startswith("qemu"):
            args = [link.netdev if a.startswith("user,id=net0") else a for a in args] + (["-s"] if gdb else [])
        return popen(args, **kwargs)

    argv = sys.argv
    sys.argv = ["vm.py", "start"]
    subprocess.Popen = patched
    try:
        vm.main()
    finally:
        subprocess.Popen = popen
        sys.argv = argv


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("scenarios", nargs="*", metavar="scenario")
    p.add_argument("--list", action="store_true", help="describe the scenarios")
    p.add_argument("--gdb", action="store_true", help="wait for a debugger, and send segments one by one")
    args = p.parse_args()
    if args.list:
        for name, (description, segments) in SCENARIOS.items():
            print(f"{name:<10} {description}\n{'':<10} " + ", ".join(f"{a}-{b - 1}" for a, b in segments))
        return
    names = args.scenarios or list(SCENARIOS)
    for n in names:
        if n not in SCENARIOS:
            p.error(f"unknown scenario '{n}', see --list")
    if args.gdb and len(names) != 1:
        p.error("--gdb needs exactly one scenario")
    if vm.qemu_running():
        sys.exit("tcp_peer.py: VM already running (vm.py stop)")

    link = Link()
    start_vm(link, args.gdb)
    results = {}
    try:
        # DHCP is not retried by the kernel: pausing it in a debugger now could leave it without network
        if not link.network_up.wait(10):
            print("DHCP did not complete")
            return
        time.sleep(0.3)
        if args.gdb:
            print("Attach the debugger:\n    gdb build/kernel.elf -ex 'target remote :1234' -ex 'break "
                  "TcpConnection::handle_packet_established' -ex continue")
            input("then press Enter here to start wget ")
        for n in names:
            results[n] = run(link, n, args.gdb)
            if "PANIC" in console():
                print("Kernel panic, stopping here")
                break
    except KeyboardInterrupt:
        print()
    finally:
        subprocess.run([sys.executable, "utils/vm.py", "stop"], cwd=vm.ROOT, stdout=subprocess.DEVNULL)
    print("\n" + "\n".join(f"{'PASS' if results.get(n) else 'FAIL' if n in results else 'not run':<8}{n}" for n in names))
    sys.exit(not all(results.get(n) for n in names))


if __name__ == "__main__":
    main()
