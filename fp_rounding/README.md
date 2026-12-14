# x86 floating-point rounding probe

See [Floating-point accuracy](ACCURACY.md) for the Intel rules, measured differences between
implementations and separate x87 transcendental tests.

This folder measures how x86 implementations round floating-point results and set exception flags. It runs the same
908 cases where supported and compares every result with a reference computed from the Intel SDM rules using
rational arithmetic. For irrational square roots the generator uses the midpoint of a 400-bit fractional interval.
Implementations covered so far include Intel hardware (Windows and Linux), x64os, x32os, QEMU,
Rosetta 2 and Windows Prism. To add or rerun a machine, see "Adding results from other machines" below.

The cases cover:
- SSE arithmetic under each MXCSR rounding mode. Selected binary64 cases vary FTZ and DAZ
  independently. Selected binary32 cases vary FTZ only.
- x87 add/sub/mul/div/sqrt under each rounding mode and precision control setting.
- FSTP m64/m32, FISTP m32/m64, FISTTP m32, FRNDINT.
- CVTSD2SI, CVTTSD2SI, CVTSS2SI, 64-bit CVTSD2SI and CVTSD2SS.
- ROUNDSD with immediates 0, 1, 2, 3, 4, 8 and 12 under all four MXCSR rounding modes.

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
| [trig/](trig/README.md) | Separate 3,600-argument FSIN/FCOS/FPTAN accuracy sample, with its own run.py and compare.py |
| [intel-tx87ops.txt](intel-tx87ops.txt) | Separate verbose x87 instruction transcript from the [Intel hardware comparison](ACCURACY.md#intel-hardware-comparison) |

The reference follows these rules:
- Tininess is detected after rounding.
- When UM is masked, UE is set only when the tiny result is also inexact.
- FTZ flushes a tiny result to a signed zero and sets UE and PE.
- DAZ treats a denormal input as a signed zero and doesn't set DE.
- Invalid operations return the x86 indefinite values.
- x87 C1 is set when the result was rounded up in magnitude.

If Intel hardware disagrees with expected.txt anywhere, the hardware is right: fix gen.py and regenerate.

## Status and next steps

This section is for a person or a coding assistant picking up the work on one of the machines. Check RESULTS.md
first: a column that isn't `ok` in every row is either a known difference (see Findings) or stale.

As of 2026-12-12, x64os commit edec190 ("Set SSE and x87 exception flags and x87 C1") is the first to set exception
flags and C1. Results recorded before it show `0 / N` in the x64os and x32os columns: every value right, flags
missing. Read the `# x64os commit:` line at the top of a results file to see which commit produced it.

| results file | where it runs | status |
|---|---|---|
| x64os-linux-x64, x32os-linux-x64 | Intel machine, Linux (WSL) | current (edec190 or later): all applicable cases match |
| x64os-windows-arm64, x32os-windows-arm64 | Windows on Arm | current (edec190 or later): all applicable cases match |
| x64os-linux-x64-on-qemu, x32os-linux-x64-on-qemu | Windows on Arm, WSL + QEMU | current (edec190 or later): only QEMU's 70 C1 cases differ |
| x64os-windows-x64, x32os-windows-x64 | Intel machine, Windows | current (edec190 or later): all applicable cases match |
| x64os-macos-arm64, x32os-macos-arm64 | Apple silicon Mac | current (edec190 or later): all applicable cases match |
| x64os-linux-arm64, x32os-linux-arm64 | Arm Linux (Ubuntu in a Lima VM on the Apple silicon Mac) | current (a7cdd38): all applicable cases match |
| intel*, rosetta-macos, qemu*, prism* | hardware and other emulators | current; don't depend on x64os, so no rerun is needed |

After a change to the x64os floating-point code, refresh a pair on the machine named in the
table:

1. `git pull`, and check that `git log` includes edec190 or later.
2. Rebuild both emulators in the checkout's root: `./mr.sh x64os && ./mr.sh x32os` on macOS, or `.\mr.bat x64os`
   and `.\mr.bat x32os` on Windows. Builds left over from before the pull give stale results.
3. If fp_rounding/build/ is missing, run `run.py build` (see below). Only the x64os and x32os runs are needed:
   `run.py run x64os` and `run.py run x32os`.
4. `compare.py`: expect `ok` in every row of the two refreshed columns, except `n/a` for roundsd (and for
   cvtsd2si64 in the x32os column). Anything else is a regression: `compare.py --detail x64os-macos-arm64` lists the
   failing cases with expected and actual results. Report it rather than committing it as the new result.
5. `compare.py --write`, then commit the two results/*.txt files **and** RESULTS.md together and push. RESULTS.md is
   generated from the results files, so committing one without the other leaves them out of step.

The software x87 in x87.hxx matches all applicable cases on Windows on Arm, Windows on Intel, macOS and Arm Linux. The native x87 path
(GCC builds on x86 hosts) matches on Intel hardware, as the Linux results show.

## Adding results from other machines

Every machine listed below has results; these steps rerun them or add another machine. Each machine needs:
- Python 3.
- A C++ compiler: Xcode's clang on macOS, LLVM clang++ with the Windows SDK on Windows, g++ on Linux.
- The x86 Linux cross toolchains in toolchains/, for the x64os and x32os runs. `tests/x86_toolchain.py` says where
  it looks for them.

On x86 Linux, if the corresponding ELF is absent, the build copies the static native probe into its place.
Building both widths with the host's g++ requires multilib. Without multilib, an x86-64 kernel with 32-bit
support can still run a freshly cross-compiled `fp_rounding/build/probe32.elf` directly on the CPU.
Check the build's `built:` line before using `run.py list`, which can include binaries from earlier builds.
Anywhere else without the toolchains, copy build/probe64.elf and build/probe32.elf from a
machine that has them. They are static Linux binaries.

macOS and Linux:

```sh
git pull
./mr.sh x64os && ./mr.sh x32os          # release builds of the emulators in the checkout's root
python3 fp_rounding/run.py build        # build/probe64.elf, probe32.elf, probe_native64 (and probe_native32)
python3 fp_rounding/run.py list         # what this host can run, and the result file each run writes
python3 fp_rounding/run.py run native64
python3 fp_rounding/run.py run native32 # Linux only; needs g++ -m32 (gcc-multilib)
python3 fp_rounding/run.py run x64os
python3 fp_rounding/run.py run x32os
python3 fp_rounding/run.py run qemu64   # optional, if qemu-user is installed
python3 fp_rounding/compare.py          # summary in the terminal
python3 fp_rounding/compare.py --write  # regenerate RESULTS.md
```

Windows: run the same commands with `.\mr.bat x64os`, `.\mr.bat x32os` and `py -3` in place of `python3`.

For a Prism precision comparison, first capture the default setting. Enable
**Disable floating point optimization** on the Windows probe executable, then run
`py -3 fp_rounding/run.py run native64 --name prism64-80bit` or
`py -3 fp_rounding/run.py run native32 --name prism86-80bit`. Record the setting in
the capture header and restore the previous setting after testing. Run
`py -3 fp_rounding/compare.py --write` after updating the headers.

Then commit the new results/*.txt files and RESULTS.md, and push.

What each machine adds:
- **Intel machine running Windows and Linux.** This is the hardware ground truth.
  - `native64` and `native32` write `intel64-windows`/`intel32-windows` on Windows, or `intel64-linux`/`intel32-linux`
    on Linux. They should match expected.txt in every value and flag; investigate any difference before trusting the
    other columns. If hardware and expected.txt disagree, the hardware is right: fix gen.py.
  - `x64os` and `x32os` write `x64os-windows-x64` and so on.
  - The two operating systems test different x64os code. On Linux, g++ builds x64os with native 80-bit long double
    x87 math (`NATIVE_X87_LONG_DOUBLE` in x64.hxx). On Windows, clang with the MSVC target has 64-bit long double, so
    x64os uses the software x87 in x87.hxx.
  - Linux under WSL on the same machine works as well as a separate Linux install.
- **Apple silicon Mac.** `native64` runs the probe under Rosetta 2 and writes `results/rosetta-macos.txt`. That probe
  is a Mach-O binary built with `clang++ -arch x86_64`. `x64os` writes `results/x64os-macos-arm64.txt`, which uses the
  software x87. macOS can't run 32-bit x86 code, so the Mac has no `native32` result; the x32os results still come
  from the emulator. QEMU's user mode doesn't exist on macOS.
- **Arm Linux.** `x64os` and `x32os` write `results/x64os-linux-arm64.txt` and `results/x32os-linux-arm64.txt`, which use
  the software x87. `qemu64` and `qemu32` run the probes under QEMU user mode; name them with the QEMU version, for
  example `--name qemu64-10.2`.

Add `--name NAME` to `run` to record more detail, for example the CPU model.

To look at one implementation's mismatches, or at where two implementations differ:

```sh
python3 fp_rounding/compare.py --detail rosetta-macos --values          # wrong values only
python3 fp_rounding/compare.py --detail rosetta-macos --kind x87        # values and flags for one kind
python3 fp_rounding/compare.py --diff intel64-linux rosetta-macos
```

Questions the results answered (see Findings):
- Does Intel hardware match expected.txt exactly?
- Does Rosetta compute x87 at the full 64-bit precision, honour precision control, and set the x87 exception flags and
  C1? How does the Prism precision setting affect each measurement?
- Does Rosetta follow x86 FTZ, DAZ, tininess and default-NaN rules in SSE? Prism x86 uses Arm's rules instead.
- Do all the x64os columns still show zero wrong values on real x86 hardware and on the Mac?

## Findings from the 2026-12-12 runs

The Prism findings below describe the default settings. For the 2026-12-14 runs with
**Disable floating point optimization** enabled, see [the comparison](ACCURACY.md#prism-on-windows-on-arm).

- **Intel hardware (Windows and Linux):** matches every applicable value and flag in expected.txt (908 in 64-bit code, 884 in 32-bit code).
- **Rosetta 2 (macOS 27.2.1, Apple M5 Pro):** identical to the Intel hardware in all 908 cases. It computes x87 at the
  full 64-bit precision, honours precision control, and sets the x87 exception flags and C1. Its SSE follows the x86
  rules for FTZ, DAZ, tininess and default NaNs, flags included. Rechecked on 2026-12-14 with the same result.
  Outside this probe Rosetta differs from Intel in some x87 state and encodings; see
  [instruction state](ACCURACY.md#instruction-state-beyond-rounding).
- **x64os and x32os:** every result value matches the reference, on both the software x87 (Windows on Arm, Windows
  on Intel, macOS) and the native long-double x87 (x86-64 Linux build, run on Intel hardware and under QEMU). Their
  CPUID doesn't report SSE4.1, so the ROUNDSD cases print `skip`.
  - Every x64os and x32os result was recorded after the exception-flag change (edec190). x64os sets the MXCSR
    exception flags and the x87 status-word exception flags and C1, as masked responses: unmasking an exception
    doesn't fault. With the software x87 every applicable case matches, flags included, on Windows on Arm,
    Windows on Intel and macOS (Apple M5 Pro).
  - The native x87 path runs the guest's instruction on the host x87 and reads its status word. On Intel hardware
    (Linux) it matches all applicable cases, C1 included. Under QEMU it matches everything except the 70
    rounding cases that expect C1 to be set.
  - The rounding probe does not exercise stack faults, transcendental functions or unmasked traps. ACCURACY.md
    covers stack faults and transcendental functions with separate tests.
  - Flags for instructions this probe doesn't cover were checked against Prism x64, whose SSE matches Intel here, on
    552 more cases. Those cases cover comisd, ucomisd, minsd, maxsd, cmpsd, cvtss2sd, cvtsi2sd and cvtsi2ss, with and
    without DAZ.
  - Bugs fixed by the commit that added this folder:
    - SSE arithmetic and CVTSD2SS ignored the MXCSR rounding mode, FTZ and DAZ.
    - x87 arithmetic ignored the rounding mode and rounded twice under reduced precision control.
    - FST m32/m64 ignored the rounding mode, and FST m32 rounded twice.
    - FIST m64 returned 0 on overflow instead of 0x8000000000000000.
    - 64-bit CVTSD2SI saturated instead of returning 0x8000000000000000.
    - FSQRT of a negative number returned the wrong NaN.
- **QEMU 10.2.1:** every value and exception flag matched. C1 stayed clear throughout this rounding probe.
- **Prism x64 (Windows 11 on Arm, default settings):** SSE is exact, flags included. The x87 arithmetic
  results show reduced precision and do not consistently follow precision control. Both default Prism
  captures report at least one x87 exception flag in 95 of 320 cases. C1 is set in 14 cases, all
  `FSTP m64`. All 36 of those stores match Intel, including flags. One `FSTP m32` and two `FISTP m64`
  results have incorrect values in each capture.
- **Prism x86 (default settings):** the SSE probe also shows these differences from Intel.
  - It returns a positive default NaN.
  - FTZ detects tininess before rounding, and FTZ and DAZ each flush both inputs and outputs.
  - Most MXCSR exception flags are never set.
