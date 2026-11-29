# RIST for LLVM 10.0.1

RIST is a legacy LLVM pass plugin that interleaves recursive pointer walks across a tile of three inputs. This package lets you check five supported traversal shapes against scalar results and measure one of them, a read-only one-child walk. The commands below start in the unpacked `RIST` directory unless stated otherwise.

## Build and smoke test

Use an x86-64 Linux system with LLVM **10.0.1** built with X86 and legacy plugin support, matching development headers (including the generated configuration headers), and a C++14 compiler ABI-compatible with that LLVM. The verified installation has assertions enabled, RTTI and exceptions disabled, and uses GCC 11.5.0. The plugin takes its compiler flags from the selected `llvm-config`. For the full workflow the same LLVM bin directory must contain `llvm-config`, `opt`, `lli`, `clang`, `llc`, `llvm-objdump` and `llvm-nm`.

You also need Bash, Python 3 with its standard library and assertions enabled (tested with 3.14.4), and standard Linux utilities including `mktemp`, `cmp` and `sha256sum`. Native tests require C development headers, startup objects, libc and a GNU-compatible linker supporting non-PIE, `--wrap` and `--defsym` (tested with GNU ld 2.46). The benchmark uses Linux CPU affinity, `/proc/cpuinfo`, a monotonic clock, and x86-64 disassembly with 64-byte cache lines. The source directory must be writable for the build. Allow native execution in `/tmp` and about 62 MiB there for each benchmark run, plus space for the correctness suites.

Point the two variables at your installation and compiler. `CXX` accepts one executable path or a command name on PATH. `LLVM_BIN_DIR` selects all LLVM tools for every entry point. An absolute path works across directory changes.

```bash
export LLVM_BIN_DIR=/path/to/llvm-10.0.1/bin
export CXX=/usr/bin/g++-11
bash smoke.sh
```

From the directory containing `RIST`, the same smoke command is `bash RIST/smoke.sh`. In the original `custom-passes` checkout you may leave both variables unset. The defaults are `../../build/bin` relative to `RIST` and `/usr/bin/g++-11`. Relative overrides are resolved from the directory where you invoke the command.

The smoke command compiles all six translation units, loads the new plugin with the selected `opt`, then runs the basic recognition, rejection and scalar-lowering check. Expect a fresh `/tmp/rist-task4.*` directory name, followed by these lines and exit status 0:

```text
2 27 2417 97
PASS
```

The directory contains the IR, diagnostics and both executions’ outputs in `base.stdout` and `pass.stdout`. To build only, use `bash build.sh`. To repeat only the basic check against the built `RIST.so`, use `bash tests/check-lower-single.sh`.

## Package inventory

| Location | Contents |
| --- | --- |
| `RIST.cpp`, `Traversal.h` | Candidate recognition and single-child lowering. |
| `PointLoop.cpp`, `Tile.cpp`, `Branching.cpp`, `Phases.cpp`, `Skew.cpp` and headers | Point-loop analysis, lane scheduler, branching continuations, phase and re-entry handling, and shared-link skewing. |
| `build.sh`, `smoke.sh`, `toolchain.py` | Build, basic test entry point and shared LLVM discovery/version checks. The build produces `RIST.so`. |
| `tests/` | LLVM IR fixtures, shell/Python drivers, scalar oracles and trace checks. The scripts generate additional inputs locally. |
| `bench/` | One-child LLVM IR template, deterministic input generator and timing driver, and native C harness. |
| `LAST_EXECUTION_REPORT.md` | Commands, exact outputs, measurements, paper coverage and packaging status. Task 11 gives the reference runs. Artifact Task 2 records both directory layouts. |

## Correctness

After the smoke command, run the remaining six regression suites and the optimized matrix from `RIST`:

```bash
(
  set -e
  for suite in check-tile check-branching check-tile-branching check-tile-phases check-tile-cycle check-tile-skew; do
    python3 -B "tests/$suite.py"
  done
  python3 -B tests/check-tile-o3.py
)
```

Each regression suite prints its output directory and a final `PASS including ...` line. The suites compare diagnostics, traces, rejected IR and program outputs. The optimized matrix compares five fixtures with independent expected values in both baseline and tiled native binaries. It exercises empty, partial, full and over-limit requests, scalar controls, runtime counts supplied from a separate translation unit for the first four fixtures, and the final shared pointer and scalar side entry for skewing.

| Optimized fixture | Behavior checked | Expected value at count 3 |
| --- | --- | ---: |
| `tile-prefix` | One child, null termination and input-order fold | 242747 |
| `tile-branching` | Two children, saved work on return and input-order fold | 71746 |
| `tile-phases` | Two ordered walks, per-point live-outs across phases | 18851578 |
| `tile-cycle` | Bounded re-entry into a pair of phases | 1413536 |
| `tile-skew` | Shared-link ordering with lane spacing two | 2091893661, link ID 1 |

**Run RIST before `-O3`.** The transformed path feeds canonical IR to `opt -load ./RIST.so -rist-tile -verify -S`, then `opt -O3`. The baseline applies the same optimization directly to the canonical IR. Both use `llc -O3 -relocation-model=static -filetype=obj` and `clang -O3 -fno-lto -no-pie`. With the reverse order, these inputs no longer trigger tiling. Expect one matrix line per fixture ending in `matched the oracle in both binaries. After -O3 accepted=False, identical=True`. The Task 5–11 Python drivers print fresh `/tmp/rist-taskN.*` directories containing `commands.log`, per-command stdout/stderr, IR and applicable native outputs.

## One-child benchmark

```bash
python3 -B bench/run-one-child.py
```

The driver uses seed `0x52495354` to generate disjoint immutable chains, aligns each node to 64 bytes, and compiles baseline and early-tiled code from the same input. It checks linked node spacing, disassembly and eight prefix requests against a scalar oracle. For each size it discards one warm-up per variant, then runs six pairs on one allowed logical CPU, alternating run order. The harness times just the repeated calls and prints the full-prefix fold, a 64-bit checksum and elapsed nanoseconds.

| Node footprint / roots | Exact fold and checksum | Task 11 median base / RIST (ms) | Task 11 base ÷ RIST | Artifact Task 1 base ÷ RIST |
| --- | --- | ---: | ---: | ---: |
| 32 KiB / 8 | `3619954437 09358e3272102325` | 56.54 / 97.27 | 0.581220× | 0.607386× |
| 4 MiB / 1,024 | `2532321325 4277bff90c0b4325` | 1,151.49 / 436.87 | 2.635780× | 2.116591× |

On the Intel Core 5 120U, the small graph fit in L1 and tiling increased elapsed time. The large graph exceeded L2 and fit in L3. Across Task 11’s six measured pairs, large-input times ranged from 978–1,306 ms for baseline and 420–479 ms for RIST. In Artifact Task 2, the checkout and standalone builds yielded small-input ratios of 0.595435× and 0.570196×, and large-input ratios of 2.139072× and 2.110701×. Cache hierarchy, CPU frequency and other activity affect the ratio.

Use the exact folds, checksums and two `Both native prefix and checksum checks passed.` lines as the functional criteria. The driver prints a fresh `/tmp/rist-one-child.*` directory. Its `results.txt` holds the input hashes, warm-ups, individual samples and medians. Its `commands.log` and `512/` and `65536/` subdirectories hold build and run evidence.

## Coverage of the paper

The reference audited in Artifact Task 1 is marked ICS ’26. The accepted manuscript for a CGO submission remains to be confirmed. Local timings cover a single-thread, tile-size-three traversal over already built chains. The other four paths have correctness checks only.

- Figures 10–15 require five construction applications (BST, linked-list append, skew heap, k-d tree and adjacency-list graph) and seven TreeLogy traversal applications (Barnes–Hut, NN, KNN, two-point correlation, k-means, photon mapping and FMM). Their application sources, inputs or generation recipes, reference answers and figure workflows are outside this package. The paper excludes LCP and FIM from positive speedup claims.
- The paper measures post-optimization RIST, sizes 3–5, and prefetching with CRISP and RIST-CRISP on the i9-14900 and i7-7700. The package has no runs of those prefetch variants, sizes 4/5 or the paper-platform matrix. Section 7’s hardware-counter data for IPC, branch misprediction and cache behavior are also outside the package.
- Figures 16–17 use four threads on the i9 at size five, excluding skew heap from parallel construction. The package lacks the parallel implementations, measurements and scripts for those figures.

Standalone verification uses an existing compatible LLVM installation. Provisioning LLVM on a clean machine and distributing an archival release are separate packaging steps. Artifact Task 1 records the open RIST licensing and archive questions.
