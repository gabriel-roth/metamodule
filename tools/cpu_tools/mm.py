#!/usr/bin/env python3
"""Drive the MetaModule's CPU measurement console commands from a computer.

Needs firmware with the `tools` console command, and Developer Mode enabled.
Only uses the Python standard library. Works on macOS and Linux.
See docs/cpu-tools.md.
"""

import argparse
import collections
import glob
import json
import math
import os
import re
import select
import shutil
import statistics
import struct
import subprocess
import sys
import termios
import time
import tty

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEV_DRIVE_SH = os.path.join(REPO, "firmware", "flashing", "dev_drive.sh")


class Error(Exception):
    pass


def find_port(port=None):
    if port:
        return port
    port = os.environ.get("MM_PORT")
    if port:
        return port
    ports = sorted(glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/ttyACM*"))
    if not ports:
        raise Error("No console found. Is the USB cable connected, and Device Mode set to MIDI?")
    if len(ports) > 1:
        raise Error("Several consoles found, choose one with --port or MM_PORT: " + " ".join(ports))
    return ports[0]


class Console:
    def __init__(self, port):
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        tty.setraw(self.fd, termios.TCSANOW)
        self.buf = b""

    def close(self):
        os.close(self.fd)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def _fill(self, timeout):
        """Read what's available. Returns False on timeout."""
        if not select.select([self.fd], [], [], timeout)[0]:
            return False
        try:
            data = os.read(self.fd, 65536)
        except BlockingIOError:
            return False
        except OSError as e:
            raise Error(f"Lost the console: {e}")
        if not data:
            raise Error("Lost the console")
        self.buf += data
        return True

    def drain(self, quiet=0.15, limit=3.0):
        """Return the text printed before now, until nothing comes for a moment."""
        end = time.monotonic() + limit
        while time.monotonic() < end and self._fill(quiet):
            pass
        text, self.buf = self.buf, b""
        return text.decode(errors="replace")

    def send(self, line):
        data = line.encode() + b"\r"
        while data:
            if not select.select([], [self.fd], [], 2.0)[1]:
                raise Error("The console does not accept input")
            data = data[os.write(self.fd, data):]

    def lines(self, idle_timeout):
        """Yield complete lines until nothing arrives for idle_timeout seconds."""
        while True:
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                yield line.decode(errors="replace").strip("\r")
            if not self._fill(idle_timeout):
                raise Error(f"No answer for {idle_timeout:g}s. If the MetaModule crashed or hangs, use: mm.py reboot")

    def command(self, line, idle_timeout=30.0):
        """Run one of the CPU tools. Returns (ok, output lines)."""
        if len(line) > 500:
            raise Error("Command is too long")
        for _ in range(5):
            old = self.drain()
            show_crashes(old.splitlines())
            self.send(line)
            out = []
            echoed = False
            for text in self.lines(idle_timeout):
                if not echoed and text.endswith(line):
                    echoed = True
                    continue
                if text.startswith("#done"):
                    return text.split()[1:] == ["ok"], out
                if "Busy, try again" in text:
                    break
                if "Unknown command" in text:
                    raise Error("This firmware does not have the CPU tools")
                if "Command Timed out" in text:
                    raise Error("The MetaModule stopped responding while running the command. Use: mm.py reboot\n" +
                                "\n".join(out))
                out.append(text)
            time.sleep(1)
        raise Error("The console is busy")


def show_crashes(lines):
    for line in lines:
        if "[abort]" in line or "[rescue]" in line or "console overrun" in line:
            print("earlier output: " + line, file=sys.stderr)


def parse_line(line):
    """'bench slug=A:B n=3' -> ('bench', {'slug': 'A:B', 'n': 3})"""
    words = line.split()
    vals = {}
    for i, word in enumerate(words[1:], 1):
        key, eq, val = word.partition("=")
        if not eq:
            continue
        if key == "name":  # always last, and may have spaces
            vals[key] = line.split("name=", 1)[1]
            break
        if key not in ("slug", "hash", "base"):
            for kind in (int, float):
                try:
                    val = kind(val)
                    break
                except ValueError:
                    pass
        vals[key] = val
    return (words[0] if words else ""), vals


def run_checked(console, line):
    ok, out = console.command(line)
    if not ok:
        raise Error("\n".join(o for o in out if not o.startswith("> ")) or "The command failed")
    return out


#
# Symbols
#


class FirmwareSymbols:
    """Output of `nm -n -C main.elf`"""

    def __init__(self, path):
        self.syms = []
        with open(path) as f:
            for line in f:
                parts = line.rstrip("\n").split(" ", 2)
                if len(parts) == 3 and parts[1] in "tTwW":
                    self.syms.append((int(parts[0], 16) & ~1, parts[2]))
        self.syms.sort(key=lambda s: s[0])

    def find(self, addr):
        import bisect

        i = bisect.bisect_right(self.syms, addr, key=lambda s: s[0]) - 1
        return self.syms[i][1] if i >= 0 else None


def find_addr2line():
    for tool in ("arm-none-eabi-addr2line", "llvm-addr2line"):
        path = shutil.which(tool)
        if path:
            return path
    raise Error("arm-none-eabi-addr2line is not in the PATH")


def addr2line(elf, addrs):
    """{addr: (function, 'file:line')} using the innermost inlined function"""
    addrs = sorted(set(addrs))
    if not addrs:
        return {}
    out = subprocess.run([find_addr2line(), "-a", "-f", "-C", "-i", "-e", elf],
                         input="".join(f"{a:x}\n" for a in addrs),
                         capture_output=True, text=True, check=True).stdout.splitlines()
    found = {}
    i = 0
    while i < len(out):
        if re.fullmatch(r"0x[0-9a-fA-F]+", out[i]) and i + 2 < len(out):
            where = out[i + 2]
            where = re.sub(r" \(discriminator \d+\)", "", where)
            found[int(out[i], 16)] = (out[i + 1], where)
            i += 3
        else:
            i += 1  # the functions it's inlined into
    return found


def prof_report(out, elf, fw_symbols, top):
    plugins, samples = [], []
    slug = ""
    for line in out:
        if line.startswith("s "):
            _, pc, lr, n = line.split()
            samples.append((int(pc, 16), int(lr, 16), int(n)))
        else:
            kind, vals = parse_line(line)
            if kind == "plugin":
                plugins.append((int(vals["base"], 16), vals["size"], vals["name"]))
            elif kind == "prof":
                slug = vals["slug"]
                print(line)

    total = sum(s[2] for s in samples)
    if not total:
        raise Error("No samples")

    def plugin_of(addr):
        for base, size, name in plugins:
            if base <= addr < base + size:
                return base, name
        return None

    # elf is for one plugin: the one most of the samples are in
    in_plugin = collections.Counter()
    for pc, _, n in samples:
        if p := plugin_of(pc):
            in_plugin[p] += n
    target = in_plugin.most_common(1)[0][0] if in_plugin else None

    resolved = {}
    if elf and target:
        base = target[0]
        addrs = {a for pc, lr, _ in samples for a in (pc, lr) if plugin_of(a) == target}
        resolved = {a + base: r for a, r in addr2line(elf, [a - base for a in addrs]).items()}
    fw = FirmwareSymbols(fw_symbols) if fw_symbols else None

    def name_of(addr):
        if addr in resolved:
            return resolved[addr][0]
        if p := plugin_of(addr):
            return f"{p[1]}+0x{addr - p[0]:x}"
        return "[firmware] " + ((fw.find(addr) if fw else None) or f"0x{addr:x}")

    funcs, lines, callers = collections.Counter(), collections.Counter(), collections.defaultdict(collections.Counter)
    for pc, lr, n in samples:
        name = name_of(pc)
        funcs[name] += n
        if pc in resolved:
            lines[resolved[pc][1]] += n
        elif not plugin_of(pc):
            callers[name][name_of(lr)] += n

    print(f"\n{total} samples in {slug}\n\nBy function (excluding what it calls):")
    for name, n in funcs.most_common(top):
        print(f"{100 * n / total:6.1f}%  {name}")
        if name in callers:
            # Only right for functions that don't call others, so take it as a hint
            caller, count = callers[name].most_common(1)[0]
            print(f"             called from {caller} ({100 * count / n:.0f}%)")
    if lines:
        print("\nBy source line:")
        for where, n in lines.most_common(top):
            print(f"{100 * n / total:6.1f}%  {where}")


#
# Rendered audio
#


def read_render(lines):
    header, rows = None, []
    for line in lines:
        if line.startswith("render "):
            header = parse_line(line)[1]
        elif line.startswith("r "):
            rows.append([struct.unpack(">f", bytes.fromhex(w))[0] for w in line.split()[1:]])
    if not header:
        raise Error("Not a render")
    columns = [c for c in str(header.get("columns", "")).split(",") if c]
    if len(rows) != header["frames"] or any(len(r) != len(columns) for r in rows):
        raise Error("The render is incomplete")
    return header, columns, rows


def compare(a, b, threshold_db):
    ha, cols_a, rows_a = read_render(a)
    hb, cols_b, rows_b = read_render(b)
    for key in ("slug", "in", "frames"):
        if ha[key] != hb[key]:
            raise Error(f"Renders are of different things: {key}={ha[key]} and {key}={hb[key]}")
    if cols_a != cols_b:
        raise Error("Renders have different outputs")
    if not cols_a:
        raise Error("Renders have no outputs")

    same = True
    for i, col in enumerate(cols_a):
        xs, ys = [r[i] for r in rows_a], [r[i] for r in rows_b]
        if not all(map(math.isfinite, xs + ys)):
            print(f"output {col}: has NaN or infinite values: DIFFERENT")
            same = False
            continue
        err = math.sqrt(sum((x - y) ** 2 for x, y in zip(xs, ys)) / len(xs))
        sig = math.sqrt(sum(x * x for x in xs) / len(xs))
        peak = max(abs(x - y) for x, y in zip(xs, ys))
        # A silent output is compared to 1mV
        db = 20 * math.log10(err / max(sig, 1e-3)) if err else -math.inf
        ok = db <= threshold_db
        same &= ok
        note = "identical" if err == 0 else f"error {db:.1f} dB, peak {peak:.6f} V"
        print(f"output {col}: rms {sig:.4f} V, {note}: {'ok' if ok else 'DIFFERENT'}")
    return same


#
# Commands
#


def cmd_run(args):
    with Console(find_port(args.port)) as con:
        ok, out = con.command(" ".join(args.line))
    for line in out:
        if not line.startswith("> "):
            print(line)
    return 0 if ok else 1


def cmd_bench(args):
    runs = []
    with Console(find_port(args.port)) as con:
        for _ in range(args.repeat):
            out = run_checked(con, " ".join(["bench", args.module] + args.opts))
            runs.append(dict(collections.OrderedDict((k, v) for k, v in map(parse_line, out) if k in
                                                     ("bench", "cycles", "load", "events", "output"))))
    runs.sort(key=lambda r: r["cycles"]["avg"])
    result = runs[len(runs) // 2]
    result["avg_cycles_of_runs"] = [r["cycles"]["avg"] for r in runs]
    result["same_output_every_run"] = len({r["output"]["hash"] for r in runs}) == 1
    print(json.dumps(result, indent=2))
    return 0


def cmd_prof(args):
    for path in (args.elf, args.fw_symbols):
        if path and not os.path.isfile(path):
            raise Error(f"No file {path}")
    with Console(find_port(args.port)) as con:
        out = run_checked(con, " ".join(["prof", args.module] + args.opts))
    if args.raw:
        with open(args.raw, "w") as f:
            f.write("\n".join(out) + "\n")
    prof_report(out, args.elf, args.fw_symbols, args.top)
    return 0


def cmd_render(args):
    with Console(find_port(args.port)) as con:
        out = run_checked(con, " ".join(["render", args.module] + args.opts))
    out = [o for o in out if o.startswith(("render ", "r "))]
    read_render(out)  # check that it's complete
    with open(args.output, "w") as f:
        f.write("\n".join(out) + "\n")
    print(f"Wrote {args.output}")
    return 0


def cmd_compare(args):
    with open(args.a) as a, open(args.b) as b:
        same = compare(a.read().splitlines(), b.read().splitlines(), args.threshold)
    return 0 if same else 1


def wait_for_tools(port, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            with Console(find_port(port)) as con:
                ok, out = con.command("info", idle_timeout=3.0)
                if ok:
                    return [o for o in out if o.startswith("info ")]
        except (Error, OSError):
            pass
        time.sleep(1)
    raise Error("The MetaModule did not come back. It might need to be power-cycled")


def cmd_install(args):
    port = find_port(args.port)
    with Console(port) as con:
        show_crashes(con.drain().splitlines())
        result = subprocess.run(["bash", DEV_DRIVE_SH, *args.files, port])
        try:
            log = con.drain(quiet=1.0, limit=10.0)
        except Error:
            log = ""
    print(log)
    if result.returncode:
        return result.returncode
    if re.search(r"DevDrive: could not", log):
        return 1
    for line in wait_for_tools(args.port, 30):
        print(line)
    return 0


def cmd_reboot(args):
    with Console(find_port(args.port)) as con:
        print(con.drain(), end="")
        con.send("")  # end any half-typed line
        con.send("reboot")
        time.sleep(0.5)
    time.sleep(3)
    for line in wait_for_tools(args.port, args.timeout):
        print(line)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="console device (default: $MM_PORT, or the only one there is)")
    sub = ap.add_subparsers(required=True, metavar="COMMAND")

    p = sub.add_parser("run", help="run a console command such as: cpu 5")
    p.add_argument("line", nargs="+")
    p.set_defaults(func=cmd_run)

    opts_help = "options of the console command, such as in=lfo p3=0.5"

    p = sub.add_parser("bench", help="measure a module several times, and print the median run as JSON")
    p.add_argument("module", help="Brand:Module or #ID")
    p.add_argument("opts", nargs="*", help=opts_help)
    p.add_argument("--repeat", type=int, default=3)
    p.set_defaults(func=cmd_bench)

    p = sub.add_parser("prof", help="show which functions and lines of a module take the time")
    p.add_argument("module", help="Brand:Module or #ID")
    p.add_argument("opts", nargs="*", help=opts_help)
    p.add_argument("--elf", help="the plugin's unstripped .so")
    p.add_argument("--fw-symbols", help="firmware symbols: output of arm-none-eabi-nm -n -C main.elf")
    p.add_argument("--top", type=int, default=25)
    p.add_argument("--raw", help="also write the console output to this file")
    p.set_defaults(func=cmd_prof)

    p = sub.add_parser("render", help="save the output samples of a module")
    p.add_argument("module", help="Brand:Module or #ID")
    p.add_argument("opts", nargs="*", help=opts_help)
    p.add_argument("-o", "--output", required=True)
    p.set_defaults(func=cmd_render)

    p = sub.add_parser("compare", help="compare two renders. Fails if they're different")
    p.add_argument("a")
    p.add_argument("b")
    p.add_argument("--threshold", type=float, default=-80.0, help="largest error allowed, in dB (default: -80)")
    p.set_defaults(func=cmd_compare)

    p = sub.add_parser("install", help="install plugins and/or play a patch")
    p.add_argument("files", nargs="+", help=".mmplugin and .yml files")
    p.set_defaults(func=cmd_install)

    p = sub.add_parser("reboot", help="restart the MetaModule and wait until it's ready")
    p.add_argument("--timeout", type=float, default=60)
    p.set_defaults(func=cmd_reboot)

    args, extra = ap.parse_known_args()
    if extra:
        ap.error("unknown arguments: " + " ".join(extra))
    try:
        return args.func(args)
    except Error as e:
        print(f"mm.py: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
