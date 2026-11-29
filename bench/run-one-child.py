#!/usr/bin/env python3
"""Generate, validate and time the x86-64 LLVM 10 one-child benchmark."""
import hashlib
import os
import random
import re
import shlex
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path
from string import Template

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from toolchain import llvm_bin_dir

BIN = llvm_bin_dir("llvm-config", "opt", "llc", "clang", "llvm-objdump", "llvm-nm")
PLUGIN = HERE.parent / "RIST.so"
SEED = 0x52495354
SIZES = (512, 65536)
VARIANTS = ("base", "rist")
SAMPLES = 6
MASK32 = 2**32 - 1
OUT = Path(tempfile.mkdtemp(prefix="rist-one-child.", dir="/tmp"))


def report(line):
    print(line, flush=True)
    with (OUT / "results.txt").open("a") as f:
        print(line, file=f)


def run(*args, stdout_file=None):
    argv = list(map(str, args))
    result = subprocess.run(argv, capture_output=True, text=True)
    with (OUT / "commands.log").open("a") as log:
        print(f"$ {shlex.join(argv)}\nexit {result.returncode}", file=log)
        if stdout_file is None:
            log.write(result.stdout)
        else:
            stdout_file.write_text(result.stdout)
            print(f"stdout in {stdout_file}", file=log)
        log.write(result.stderr)
    if result.returncode:
        raise RuntimeError(f"{shlex.join(argv)}\n{result.stderr}")
    return result


def generate(directory, size):
    rng = random.Random(SEED)
    order = list(range(size))
    rng.shuffle(order)
    # Each pair consumes exactly 128 nodes. Shuffle the lengths independently
    # of the node permutation so neighboring lanes can finish at different times.
    lengths = []
    for _ in range(size // 128):
        first = rng.randint(32, 96)
        lengths.extend((first, 128 - first))
    rng.shuffle(lengths)
    paths = []
    start = 0
    for length in lengths:
        paths.append(order[start:start + length])
        start += length

    links = ["null"] * size
    for path in paths:
        for node, child in zip(path, path[1:]):
            links[node] = f"@node{child}"
    globals_ir = [f"@node{i} = internal constant %Node {{ i32 {i+1}, %Node* {link} }}, align 64"
                  for i, link in enumerate(links)]
    roots = ", ".join(f"%Node* @node{path[0]}" for path in paths)
    globals_ir.append(f"@roots = internal constant [{len(paths)} x %Node*] [{roots}], align 8")
    template = Template((HERE / "one-child.ll.in").read_text())
    canonical = directory / "canonical.ll"
    canonical.write_text(template.substitute(graph="\n".join(globals_ir), count=len(paths)))
    report(f"{size} nodes, {len(paths)} roots, chain lengths {min(lengths)}..{max(lengths)}, "
           f"last {lengths[-1]}, canonical SHA-256 {hashlib.sha256(canonical.read_bytes()).hexdigest()}")
    return paths


def oracle(paths):
    # Use the original sequences, independently of the emitted pointers and IR.
    folds = [1]
    for path in paths:
        value = 2
        for node in path:
            value = (33 * value + node + 1) & MASK32
        folds.append((31 * folds[-1] + value) & MASK32)
    return folds


def expected(folds, count, repeats):
    cap = len(folds) - 1
    full = folds[min(count, cap)]
    shorter = folds[min(max(0, count - 1), cap)]
    checksum = 14695981039346656037
    for r in range(repeats):
        checksum = ((checksum ^ (shorter if r & 1 else full)) * 1099511628211) & (2**64 - 1)
    return f"{full} {checksum:016x}"


def execute(exe, count, repeats, answer):
    output = run(exe, count, repeats).stdout.strip()
    observed, ns = output.rsplit(" ", 1)
    if observed != answer:
        raise ValueError(f"{exe} {count} {repeats}: expected {answer}, got {output}")
    return int(ns)


def check_native(exe, paths):
    assembly = run(BIN / "llvm-objdump", "-d", "--disassemble-functions=main,points",
                   "--no-show-raw-insn", exe, stdout_file=exe.with_suffix(".asm")).stdout
    sections = re.split(r"^[0-9a-f]+ (main|points):$", assembly, flags=re.M)
    code = dict(zip(sections[1::2], sections[2::2]))
    timed = re.split(r"<(?:clock_gettime@plt|now_ns)>", code["main"])[1]
    assert re.search(r"<points>.*?\bj\w+\s+-\d+", timed, re.S), "missing timed call/backedge"
    walk = code["points"]
    cursors = re.findall(r"\bmovq\s+8\((%\w+)\), %\w+", walk)
    assert any(re.search(rf"\b(?:addl|movl)\s+\({reg}\),", walk) for reg in cursors), \
        "missing linked-node payload/child loads"
    assert re.search(r"\bj\w+\s+-\d+ <points", walk), "missing traversal backedge"

    symbols = run(BIN / "llvm-nm", "--defined-only", exe, stdout_file=exe.with_suffix(".nm")).stdout
    addresses = {int(node): int(address, 16) for address, node in
                 re.findall(r"^([0-9a-f]+) \w node(\d+)$", symbols, re.M)}
    gaps = [abs(addresses[a] - addresses[b]) for path in paths for a, b in zip(path, path[1:])]
    lines = {addr // 64 for addr in addresses.values()}
    assert len(lines) == sum(map(len, paths)), "nodes did not occupy distinct cache lines"
    report(f"  {exe.name}: {len(lines)} node lines, median absolute child address delta "
           f"{statistics.median(gaps):g} B, {sum(gap > 64 for gap in gaps)}/{len(gaps)} links > 64 B")


def prepare(size):
    directory = OUT / str(size)
    directory.mkdir()
    paths = generate(directory, size)
    canonical = directory / "canonical.ll"
    tiled = directory / "tiled.ll"
    opt = BIN / "opt"
    flags = ("-load", PLUGIN, "-rist-tile", "-verify", "-S")
    run(opt, "-verify", "-disable-output", canonical)
    early = run(opt, *flags, canonical, "-o", tiled)
    assert early.stderr == "RIST tile size=3 caller=points header=%loop traversal=walk\n", early.stderr
    assert "call { i1, %Node*, i32 } @walk.rist.step" in tiled.read_text()
    run(opt, "-verify", "-disable-output", tiled)
    for variant, source in zip(VARIANTS, (canonical, tiled)):
        exe = directory / variant
        optimized = exe.with_suffix(".O3.ll")
        obj = exe.with_suffix(".o")
        run(opt, "-O3", "-verify", "-S", source, "-o", optimized)
        run(opt, "-verify", "-disable-output", optimized)
        run(BIN / "llc", "-O3", "-relocation-model=static", "-filetype=obj", optimized, "-o", obj)
        run(BIN / "clang", "-O3", "-fno-lto", "-no-pie", OUT / "harness.o", obj, "-o", exe)
        check_native(exe, paths)

    optimized = directory / "base.O3.ll"
    control, late = directory / "control.ll", directory / "late.ll"
    run(opt, "-verify", "-S", optimized, "-o", control)
    probe = run(opt, *flags, optimized, "-o", late)
    run(opt, "-verify", "-disable-output", late)
    report(f"  -O3 then -rist-tile: accepted={'RIST tile size=' in probe.stderr}, "
           f"identical={late.read_bytes() == control.read_bytes()}, stderr={probe.stderr!r}")

    folds = oracle(paths)
    count = len(paths)
    for request in (0, 1, 3, count // 2, count - 1, count, count + 1, MASK32):
        answer = expected(folds, request, 3)
        for variant in VARIANTS:
            execute(directory / variant, request, 3, answer)
    report("  Both native prefix and checksum checks passed.")
    return folds, len(paths[-1])


def measure(size, folds, last_length):
    count = len(folds) - 1
    repeats = (2**26) // size
    answer = expected(folds, count, repeats)
    visits = repeats * size - (repeats // 2) * last_length
    report(f"{size} nodes, count {count}/{count-1}, {repeats} calls, {visits} nonnull visits/sample, "
           f"warm fold and timed checksum {answer}")
    for variant in VARIANTS:
        ns = execute(OUT / str(size) / variant, count, repeats, answer)
        report(f"  discarded warm-up {variant} {ns} ns")
    times = {v: [] for v in VARIANTS}
    for pair in range(SAMPLES):
        row = []
        for variant in (VARIANTS if pair % 2 == 0 else reversed(VARIANTS)):
            ns = execute(OUT / str(size) / variant, count, repeats, answer)
            times[variant].append(ns)
            row.append(f"{variant} {ns}")
        report(f"  pair {pair+1} (ns) " + ", ".join(row))
    base, rist = (statistics.median(times[v]) for v in VARIANTS)
    report(f"  medians (ns) base {base:.1f}, rist {rist:.1f}, base/rist {base/rist:.6f}")


if __name__ == "__main__":
    report(str(OUT))
    run(BIN / "clang", "-std=c11", "-O3", "-fno-lto", "-c", HERE / "harness.c", "-o", OUT / "harness.o")
    cpu = min(os.sched_getaffinity(0))
    model = re.search(r"^model name\s*:\s*(.*)$", Path("/proc/cpuinfo").read_text(), re.M)[1]
    report(f"{model}, logical CPU {cpu}, seed {SEED:#x}, six alternating pairs per size")
    inputs = [prepare(size) for size in SIZES]
    os.sched_setaffinity(0, {cpu})
    for size, (folds, last_length) in zip(SIZES, inputs):
        measure(size, folds, last_length)
