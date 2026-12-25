#!/usr/bin/env python3
"""
Look for kernel memory leaks: run a command many times in a fresh VM, and compare the kernel memory usage before and after.

Usage:
    leakcheck.py "ls /bin" ["cat /text-file.txt" ...]
        --runs N      number of measured runs of each command (default: 20)
        --warmup N    number of runs before measuring, to fill the caches (default: 3)

Exits with 1 if something grows with the number of runs. The size of the leaked objects is known, but not who allocated
them.
"""

import argparse
import os
import subprocess
import sys
import tempfile
import time

UTILS = os.path.dirname(os.path.abspath(__file__))
NUM_STABLE = 3  # Number of identical snapshots in a row to consider that background work is over
SETTLE_TIMEOUT = 10
PAGE_KB = 4


class VM:
    def __init__(self, image):
        self.image = image

    def __enter__(self):
        self.dir = tempfile.TemporaryDirectory(prefix="brebos-leakcheck-")
        os.environ["BREBOS_VM_DIR"] = self.dir.name  # Do not disturb the VM of the user. Read when importing hostlink
        import hostlink
        self.hostlink = hostlink
        try:
            self._vm("start", "--image", self.image, "--timeout", "20")
            self.stats = hostlink.Reader(name="stat")
        except BaseException:
            self.__exit__()
            raise
        return self

    def __exit__(self, *_):
        subprocess.run([sys.executable, os.path.join(UTILS, "vm.py"), "stop"], stdout=subprocess.DEVNULL)
        self.dir.cleanup()

    def _vm(self, *args):
        result = subprocess.run([sys.executable, os.path.join(UTILS, "vm.py"), *args], capture_output=True, text=True)
        if result.returncode:
            sys.exit(f"leakcheck.py: vm.py {' '.join(args)} failed\n{result.stdout}{result.stderr}")

    def run(self, command):
        self._vm("type", command, "--timeout", "30")

    def usage(self):
        """Returns {name: value}, once the usage is stable"""
        self.stats.read()  # Older than the last command
        deadline = time.monotonic() + SETTLE_TIMEOUT
        previous, num_same, mem = None, 0, None
        while time.monotonic() < deadline:
            for line in self.stats.read():
                if line.payload.startswith("mem "):
                    mem = {key: int(value) for key, value in line.fields()[1].items()}
                elif line.payload.startswith("slab ") and mem:
                    usage = {f"slab {object_size}": objects
                             for object_size, (objects, _) in self.hostlink.parse_slabs(line.payload).items()}
                    usage["large allocs (pages)"] = mem["large_kb"] // PAGE_KB
                    usage["other pages"] = (mem["used_kb"] - mem["fixed_kb"] - mem["cache_kb"] - mem["slab_kb"]) // PAGE_KB
                    usage["page cache (pages)"] = mem["cache_kb"] // PAGE_KB
                    num_same = num_same + 1 if usage == previous else 1
                    previous = usage
                    if num_same == NUM_STABLE:
                        return usage
            time.sleep(0.05)
        if previous is None:
            sys.exit("leakcheck.py: the kernel does not send statistics anymore")
        print("  warning: memory usage is not stable")
        return previous


def check(vm, command, runs, warmup):
    """Returns whether there is a leak"""
    print(f"{command}: {runs} runs", flush=True)
    for _ in range(warmup):
        vm.run(command)
    before = vm.usage()
    for _ in range(runs):
        vm.run(command)
    after = vm.usage()

    leak = False
    for name in after:
        diff = after[name] - before.get(name, 0)
        if not diff:
            continue
        # A cache may still grow a little, whereas a leak follows the number of runs
        is_leak = diff >= runs / 2
        leak |= is_leak
        print(f"  {name:<24} {before.get(name, 0):>7} -> {after[name]:<7} {diff:+} ({diff / runs:+.2f} per run)"
              f"{'  <- leak' if is_leak else ''}")
    if not leak:
        print("  no leak")
    return leak


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("commands", nargs="+")
    parser.add_argument("--runs", type=int, default=20)
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--image", default="stick.img")
    args = parser.parse_args()

    with VM(args.image) as vm:
        leaks = [check(vm, command, args.runs, args.warmup) for command in args.commands]
    sys.exit(any(leaks))


if __name__ == "__main__":
    main()
