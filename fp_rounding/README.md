# x86 floating-point rounding probe

This folder measures how x86 implementations round floating-point results and set exception flags. It runs the same
908 cases on each implementation and compares every result with a reference computed from the Intel SDM rules using
exact rational arithmetic. Implementations covered so far: x64os, x32os, QEMU and Windows Prism. Results from Intel
hardware and Rosetta 2 are still needed: see "Adding results from a Mac" below.

The cases cover:
- SSE add/sub/mul/div/sqrt (double and float) under each MXCSR rounding mode, with FTZ and DAZ.
- x87 add/sub/mul/div/sqrt under each rounding mode and precision control setting.
- FST m64/m32, FIST/FISTP m32/m64, FISTTP, FRNDINT.
- CVTSD2SI, CVTTSD2SI, CVTSS2SI, 64-bit CVTSD2SI and CVTSD2SS.
- ROUNDSD, with every immediate.

The inputs include ties, values just above and below a tie, overflow, underflow, denormals, infinities and NaNs.
Each case records the result bits plus the MXCSR exception flags, or for x87 the status-word exception flags and C1.

| file | purpose |
|---|---|
| gen.py | Generates probe.cxx and expected.txt: `python3 gen.py probe.cxx expected.txt` |
| probe.cxx, probe_body.h, probe_main.h | The probe. Prints one line per case: `index result flags` |
| expected.txt | The reference: one `label<TAB>result flags` line per case |
| run.py | Builds the probe for this host and runs one implementation into results/NAME.txt |
| compare.py | Compares every results/*.txt with expected.txt; `--write` regenerates RESULTS.md |
| results/ | One file per implementation and host. `#` lines say where, when and how it ran |
| RESULTS.md | The summary table across all results |

The reference follows these rules:
- Tininess is detected after rounding.
- When UM is masked, UE is set only when the tiny result is also inexact.
- FTZ flushes a tiny result to a signed zero and sets UE and PE.
- DAZ treats a denormal input as a signed zero and doesn't set DE.
- Invalid operations return the x86 indefinite values.
- x87 C1 is set when the result was rounded up in magnitude.

If Intel hardware disagrees with expected.txt anywhere, the hardware is right: fix gen.py and regenerate.

## Adding results from a Mac

You need Python 3 and Xcode's clang. The x64os and x32os runs also need the x86 Linux cross toolchains in
toolchains/; `tests/x86_toolchain.py` says where it looks for them. If the toolchains can't be built on a machine,
copy build/probe64.elf and build/probe32.elf from a machine where they can: they are static Linux binaries.

```sh
git pull
./mr.sh x64os && ./mr.sh x32os        # release builds of the emulators in the checkout's root
python3 fp_rounding/run.py build      # build/probe64.elf, build/probe32.elf, build/probe_native64
python3 fp_rounding/run.py list       # what this host can run, and the result file each run writes
python3 fp_rounding/run.py run native64
python3 fp_rounding/run.py run x64os
python3 fp_rounding/run.py run x32os
python3 fp_rounding/compare.py        # summary in the terminal
python3 fp_rounding/compare.py --write  # regenerate RESULTS.md
```

Then commit the new results/*.txt files and RESULTS.md, and push.

What each machine adds:
- **Intel Mac.** `native64` writes `results/intel-macos.txt`, the hardware ground truth. It should match expected.txt
  in every value and flag; investigate any difference before trusting the other columns. Add the CPU model with
  `--name intel-<model>` if you like. `x64os` writes `results/x64os-macos-x64.txt`. On an x86 host x64os computes
  x87 math with the host's native 80-bit long double (`NATIVE_X87_LONG_DOUBLE` in x64.hxx), a different path from
  the Arm hosts.
- **Apple silicon Mac.** `native64` runs the probe under Rosetta 2 and writes `results/rosetta-macos.txt`. That
  probe is a Mach-O binary built with `clang++ -arch x86_64`. `x64os` writes `results/x64os-macos-arm64.txt`,
  which uses the software 80-bit x87 in x87.hxx.

macOS can't run 32-bit x86 code, so there is no `native32` result on a Mac. The x32os results still come from the
emulator. QEMU's user mode doesn't exist on macOS; the QEMU results here came from Linux.

To look at one implementation's mismatches, or at where two implementations differ:

```sh
python3 fp_rounding/compare.py --detail rosetta-macos --values          # wrong values only
python3 fp_rounding/compare.py --detail rosetta-macos --kind x87        # values and flags for one kind
python3 fp_rounding/compare.py --diff intel-macos rosetta-macos
```

Questions worth answering with the Mac results:
- Does Rosetta compute x87 at the full 64-bit precision, honour precision control, and set the x87 exception flags
  and C1? Prism doesn't do any of these.
- Does Rosetta follow x86 FTZ, DAZ, tininess and default-NaN rules in SSE? Prism x86 uses Arm's rules instead.
- Does every x64os column still show zero wrong values on real x86 hardware and under Rosetta?

## Findings so far (2026-12-12)

- **x64os and x32os:** every result value matches the reference, on both the software x87 (Windows on Arm) and the
  native long-double x87 (x86-64 Linux build, run under QEMU). They never set exception flags: no MXCSR flags, no x87
  status-word exception bits, no C1. Their CPUID doesn't report SSE4.1, so the ROUNDSD cases print `skip`.
  - Bugs fixed by the commit that added this folder:
    - SSE arithmetic and CVTSD2SS ignored the MXCSR rounding mode, FTZ and DAZ.
    - x87 arithmetic ignored the rounding mode and rounded twice under reduced precision control.
    - FST m32/m64 ignored the rounding mode, and FST m32 rounded twice.
    - FIST m64 returned 0 on overflow instead of 0x8000000000000000.
    - 64-bit CVTSD2SI saturated instead of returning 0x8000000000000000.
    - FSQRT of a negative number returned the wrong NaN.
- **QEMU 10.2.1:** every value is correct. Its only difference is that it never sets x87 C1.
- **Prism x64 (Windows 11 on Arm):** SSE is exact, flags included. Its x87 computes at double precision, ignores
  precision control, and never sets status-word exception flags or C1. As a result, FIST m64 and FST m32 round twice.
- **Prism x86:** everything above, plus Arm rules in SSE and x87:
  - It returns a positive default NaN.
  - FTZ detects tininess before rounding, and FTZ and DAZ each flush both inputs and outputs.
  - Most MXCSR exception flags are never set.
