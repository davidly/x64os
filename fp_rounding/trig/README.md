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
| compare.py | Compares every results/*.txt with both references; `--write` regenerates RESULTS.md |

It works like the rounding probe in the parent folder and shares its host detection and result names.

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

On Windows on Arm, `native64` and `native32` write `prism64` and `prism86`; for the 80-bit setting described in
ACCURACY.md, pass `--name prism64-80bit` or `--name prism86-80bit`.
