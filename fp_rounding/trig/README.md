# x87 trig sample

This folder measures the accuracy of the x87 `FSIN`, `FCOS` and `FPTAN` instructions on 3,600 arguments. It
complements the 14 trig inputs in [tx87ops.c](../../c_tests/tx87ops.c). [ACCURACY.md](../ACCURACY.md#a-larger-trigonometry-sample)
discusses the results, and [RESULTS.md](RESULTS.md) has the current tables.

| file | purpose |
|---|---|
| trig_probe.c | Reads `se significand` hex pairs from stdin and prints the raw FSIN, FCOS and FPTAN results for each |
| inputs.txt | The 3,600 arguments: 1,555 below 1 in magnitude, 406 from 1 to 2¹⁰, 638 from 2¹⁰ to 2³², 1,001 from 2³² to just below 2⁶³ |
| ref-pi66.txt | Exact results with Intel's 66-bit pi for argument reduction, rounded to 64 bits: what Intel documents |
| ref-true.txt | Exact results with true pi, rounded to 64 bits: the mathematical functions |
| ref.py | Regenerates both references with 500-digit arithmetic, about 45 seconds each |
| run.py | Builds the probe for this host and runs one implementation into results/NAME.txt |
| compare.py | Compares every results/*.txt with both references; `--write` regenerates RESULTS.md, `--errors` prints the largest error from the exact value |

It works like the rounding probe in the parent folder and shares its host detection and result names.

## Continuing on Apple silicon

Commit `e211024` adds the Intel Core Ultra 9 285H captures. Start with the
direct comparison below. It works on the saved files without rebuilding.
The four native Intel captures and both Intel Linux emulator captures agree
bit for bit, so use `intel64-linux` for both widths. Keep `inputs.txt` in
its original order. Each output row corresponds to the same input row.

From the repository root, run this to compare against **hardware**.
`compare.py --detail` compares against the **rounded 66-bit pi reference**.
The extra line for each operation gives the first differing zero-based index,
input, Intel result, Mac result and reference, in that order.

```sh
git pull --ff-only
cd fp_rounding/trig
python3 - <<'PY'
from pathlib import Path
from compare import NAMES, pairs, ulps

inputs = pairs(Path("inputs.txt"))
intel = pairs(Path("results/intel64-linux.txt"))
ref = pairs(Path("ref-pi66.txt"))
for name in ("rosetta-macos", "x64os-macos-arm64", "x32os-macos-arm64"):
    rows = pairs(Path("results") / (name + ".txt"))
    assert len(rows) == len(intel) == len(ref) == len(inputs) == 3600
    for j, op in enumerate(NAMES):
        diffs = [i for i in range(len(rows)) if rows[i][j] != intel[i][j]]
        other = sum(ulps(rows[i][j], intel[i][j]) != 1 for i in diffs)
        print(name, op, len(diffs), "different,", other, "outside 1 ULP")
        if diffs:
            i = diffs[0]
            def raw(pair):
                return "%04x %016x" % pair
            print(i, raw(inputs[i][0]), raw(intel[i][j]), raw(rows[i][j]), raw(ref[i][j]))
PY
cd ../..
```

On the M5 Pro captures, Rosetta differs from Intel on 120 sines, 97 cosines
and 355 tangents. Each Mac emulator differs on 79, 64 and 176 respectively.
Every difference is one ULP, and in each one exactly one side matches the
rounded reference:
* Against Rosetta, Intel matches it on 91 sines, 59 cosines and 245 tangents.
* Against the software x87, Intel matches it on 39, 32 and 44, and software on
  40, 32 and 132.

Start with tangent at index 27, where software matches the reference and Intel
differs. At index 15 Intel matches the reference and Rosetta differs. Check
both comparisons before changing a kernel. Measured against the exact value,
the largest errors are 0.68 ULP for Intel and for the software x87, and 1.19 ULP
for Rosetta. [ACCURACY.md](../ACCURACY.md#a-larger-trigonometry-sample) records
these results.

To retest after a change, use a native Arm terminal with Xcode Clang and
Rosetta installed. The emulator probes need static Linux binaries. If the
cross compilers are missing, copy `trig64.elf` and `trig32.elf` from the
Arm Linux VM's `fp_rounding/trig/build/` into the same directory on the Mac.

```sh
./mr.sh x64os && ./mr.sh x32os
python3 fp_rounding/trig/run.py build
python3 fp_rounding/trig/run.py list
for impl in native64 x64os x32os; do
    python3 fp_rounding/trig/run.py run "$impl" || break
done
```

`native64` runs under Rosetta. macOS has no `native32` run. Repeat the
direct comparison and check the first table from `python3 fp_rounding/trig/compare.py`.
Investigate any sign change or distance above one ULP. If the software
results change, rerun both emulator widths in the Arm Linux VM and compare
the raw rows with the Mac. Keep the Intel captures intact. For changed
results, regenerate `RESULTS.md` with `compare.py --write`, update
[ACCURACY.md](../ACCURACY.md#a-larger-trigonometry-sample) and commit the
affected captures and tables together.

## Reproducing the Intel results

The Intel Core Ultra 9 285H gave identical results on Windows and Linux (WSL) in both widths.
To repeat the measurements, run these commands from the repository root.

```sh
git pull
./mr.sh x64os && ./mr.sh x32os            # Linux; on Windows: .\mr.bat x64os and .\mr.bat x32os
python3 fp_rounding/trig/run.py build     # on Windows use py -3 in place of python3
python3 fp_rounding/trig/run.py list
python3 fp_rounding/trig/run.py run native64    # writes intel64-linux or intel64-windows
python3 fp_rounding/trig/run.py run native32    # Linux needs g++ -m32 (gcc-multilib)
python3 fp_rounding/trig/run.py run x64os
python3 fp_rounding/trig/run.py run x32os
python3 fp_rounding/trig/compare.py --write
```

The Linux machine lacked multilib headers. For the 32-bit native run we copied the freshly built static
`fp_rounding/trig/build/trig32.elf` to `fp_rounding/trig/build/trig_native32` before running `native32`.
This runs the same i686 binary directly on the CPU and under x32os. It requires 32-bit kernel support.

When collecting results on multiple hosts, combine the new results/*.txt files before the final
`compare.py --write`. Then commit the captures and RESULTS.md together, and push.

What to look for:
- **native64 and native32** are the hardware answer. If they don't equal ref-pi66.txt in every case, the table shows
  how far Intel itself is from its documented convention. `compare.py --detail intel64-linux` lists each differing
  result with the reference.
- **x64os and x32os on Linux** use the host x87 (the native long double path), so they should equal the hardware
  results exactly.
- **x64os and x32os on Windows** use the software x87 in x87.hxx, so they should equal the macOS and Arm Linux
  results already recorded.
- Run `compare.py --detail` on two implementations and compare the listed results directly to see where they differ.
  Results that differ only from each other, both within 1 ULP, show where the hardware and the emulators round
  differently.

## Prism on Windows on Arm

The December 14 runs on Windows 11 ARM64 build 28000 produced identical raw
results for every input in all four configurations.

| Windows executable | Normal (default) | Accuracy (80-bit) |
|---|---|---|
| `trig_native64.exe` | [prism64](results/prism64.txt) | [prism64-80bit](results/prism64-80bit.txt) |
| `trig_native32.exe` | [prism86](results/prism86.txt) | [prism86-80bit](results/prism86-80bit.txt) |

From the repository root, build once and run both executables with default settings.

```powershell
py -3 fp_rounding/trig/run.py build
py -3 fp_rounding/trig/run.py run native64
py -3 fp_rounding/trig/run.py run native32
```

In `fp_rounding/trig/build`, enable [Disable floating point optimization](../ACCURACY.md#prism-on-windows-on-arm)
on **each** `trig_native*.exe`. The rounding probe has its own executables and
settings. Repeat using distinct capture names.

```powershell
py -3 fp_rounding/trig/run.py run native64 --name prism64-80bit
py -3 fp_rounding/trig/run.py run native32 --name prism86-80bit
```

Restore the original settings. Record each setting in a `# mode` header and run
`py -3 fp_rounding/trig/compare.py --write`. Compare the data lines directly
when checking for bitwise equality. Equal summary counts can hide differences.

To reproduce the boundary check, run this in each mode. Each pair is the
sign/exponent and significand of an extended-precision number. The first
input is 2³⁰, the second is the next larger binary64 value, and the last
two are their negatives. Only the second and fourth rows returned all zeros.

```powershell
$points = '401d 8000000000000000', '401d 8000000000000800',
          'c01d 8000000000000000', 'c01d 8000000000000800'
$points | .\fp_rounding\trig\build\trig_native64.exe
$points | .\fp_rounding\trig\build\trig_native32.exe
```
