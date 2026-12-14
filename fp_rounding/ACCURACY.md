# Floating-point accuracy on x86

Measured through 2026-12-14, including x64os and x32os at `a7cdd38`.

**x64os, x32os and Rosetta 2 matched Intel hardware on every rounding case they ran
directly.** QEMU 10.2.1 returned the same values but differed on the x87 C1 bit
in 70 cases. Prism's 80-bit setting fixed all the arithmetic value differences in this
probe. Integer conversions, flags and trigonometric accuracy still differed.

Three questions need separate answers. Does the instruction produce the right
bits? Does it leave the right processor state? For an approximate instruction
such as `FSIN`, how close is the answer to the intended mathematical result?

## Intel's rules and the hardware check

The [Intel Software Developer's Manual](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html)
describes the x87 control and status words in volume 1, chapter 8, MXCSR in
chapter 10, and individual instructions in volume 2. The [reference generator](gen.py)
uses exact arithmetic to derive [expected values and flags](expected.txt).
Independent runs on Intel hardware matched those predictions in every applicable
case on [Windows x64](results/intel64-windows.txt), [Windows x86](results/intel32-windows.txt),
[Linux x64](results/intel64-linux.txt) and [Linux x86](results/intel32-linux.txt).
These hardware captures cover the rounding probe. They do not provide hardware
measurements for every instruction in the separate transcendental tests below.

| Control | Behavior exercised by the tests |
|---|---|
| x87 precision | An 80-bit register holds a sign, a 15-bit exponent and a 64-bit significand including the integer bit. Precision control selects 24, 53 or 64 significant bits for operations such as add, multiply and square root. The exponent range stays extended. |
| Rounding | The x87 control word and SSE's MXCSR independently select nearest with ties to even, down, up or toward zero. Truncating conversions such as `FISTTP` ignore the selected direction. |
| Stores and conversions | A store to binary32 or binary64 rounds to the destination format. Rounding an extended result to binary64 first can change the final binary32 result. For a masked invalid integer conversion, check both the integer indefinite pattern and the invalid flag. |
| Status | The probe compares the six exception flags and, for x87, C1. On the arithmetic cases C1 distinguishes rounding up in magnitude. Other instructions give C1 different meanings. |
| Subnormals | SSE DAZ treats subnormal inputs as signed zero. FTZ affects tiny outputs when underflow is masked. The probe tests them separately, including results near the smallest normal number and the sign of zero. |

### Rounding results

The first three numeric columns partition the **same 320 x87 cases** for every
row. A wrong value counts once, regardless of flags. The final column covers
the separate SSE arithmetic, conversion and rounding cases. A match requires
both the value and the tested flags.

| Implementation | x87 match | Wrong value | Only flags differ | SSE matches / run |
|---|---:|---:|---:|---:|
| Intel x64 | 320 | 0 | 0 | 588 / 588 |
| Intel x86 | 320 | 0 | 0 | 564 / 564 |
| x64os | 320 | 0 | 0 | 420 / 420 |
| x32os | 320 | 0 | 0 | 396 / 396 |
| Rosetta 2, Apple M5 Pro | 320 | 0 | 0 | 588 / 588 |
| QEMU 10.2.1 x64 | 250 | 0 | 70 | 588 / 588 |
| QEMU 10.2.1 x86 | 250 | 0 | 70 | 564 / 564 |
| Prism x64, default | 109 | 55 | 156 | 588 / 588 |
| Prism x64, 80-bit | 215 | 6 | 99 | 588 / 588 |
| Prism x86, default | 97 | 79 | 144 | 131 / 564 |
| Prism x86, 80-bit | 188 | 6 | 126 | 131 / 564 |

The [full matrix](RESULTS.md) lists 908 possible cases. The 32-bit probes omit
24 conversions to 64-bit registers. Both x64os and x32os skip 168 `ROUNDSD`
cases because they do not advertise SSE4.1. That leaves **740** cases on x64os
and **716** on x32os. These counts exclude skips. Rosetta ran the x64 probe only.

The host matters. The [software x87](../x87.hxx) runs on Arm and on the tested
Windows builds. The native x87 path in the x86-64 Linux build uses host
instructions. Running that build under QEMU reproduced QEMU's 70 C1 differences,
while running on Intel hardware matched the reference. The probe exercises
masked responses. It does not establish correct trap delivery for unmasked exceptions.

### Prism on Windows on Arm

On Windows 11 ARM64 build 28000, the per-executable setting is **Properties →
Compatibility → Change emulation settings → Use advanced settings → Disable
floating point optimization**. [Microsoft describes the precision tradeoff](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-program-compat-troubleshooter).
The same test executables ran with the option off and on. Restoring the defaults
reproduced the original probe output.

* Among the 144 x87 arithmetic cases, the setting reduced wrong values from
  52 to zero for x64 and from 76 to zero for x86. The remaining six value
  differences in each 320-case set were two 32-bit and four 64-bit integer stores.
  For example, converting +1.5 to a 32-bit integer with nearest-even selected
  produced 1 instead of 2 in the 80-bit run.
* x86 and x64 Prism have different SSE behavior. The x86 results include
  differences in default NaN sign, handling of subnormal inputs and outputs,
  and MXCSR flags. Changing x87 precision left the SSE pass counts unchanged.

## Square root and transcendental instructions

These are **separate tests** from the 320 cases above. Each entry counts passing
results per guest width. The recorded 32-bit and 64-bit runs had equal counts.

| Implementation | `FSQRT` exact / 204 | Trig within 2 ULP / 70 | `F2XM1`, `FYL2XP1` within 2 ULP / 12 |
|---|---:|---:|---:|
| x64os and x32os, software x87 | 204 | 70 | 12 |
| QEMU 10.2.1 on Arm Linux | 204 | 13 | 12 |
| Prism, default | 65 | 13 | 3 |
| Prism, 80-bit | 199 | 13 | 3 |

[The square-root test](../c_tests/tx87sqrt.c) uses 17 MPFR-generated inputs,
three precision settings and four rounding directions. It checks the raw result
and control word. The comparison harness continued after mismatches to count
all vectors. All five remaining Prism mismatches used 64-bit significands.
The separate [MPFR oracle](../tests/test_x87_sqrt.py) exercises a much larger
input set directly against the software implementation.

### Why the value of pi matters

Intel documents a [66-bit approximation of pi](https://cdrdv2-public.intel.com/874240/325462-090-sdm-vol-1-2abcd-3abcd-4.pdf#page=227)
for reducing arguments to `FSIN`, `FCOS`, `FSINCOS` and `FPTAN` (volume 1,
§§8.3.8–8.3.10). The internal constant differs from the 64-significand-bit
value loaded by `FLDPI` under nearest rounding. The resulting `FSIN(FLDPI)`
is approximately −2⁻⁶⁴. Comparing to the mathematical sine of the loaded
operand using exact pi would measure a different error.

[tx87ops.c](../c_tests/tx87ops.c) uses high-precision references after Intel-style
argument reduction. Its threshold of two units in the last place (ULP) is a
project test criterion. For `FSIN(0.5)`, x64os matched the reference exactly.
QEMU and both Prism modes returned a significand ending in `8000` instead of
`7f44`, a difference of 188 extended-precision ULPs. The Prism trig transcripts
were identical with and without the precision option.

The [recorded Rosetta 2 observations](../README.md#floating-point-tests) report
trig results within one ULP on the tested inputs. No separate Intel or Rosetta
count for all three columns is available here. Their rounding results above
should not be extrapolated to these functions.

## Instruction state beyond rounding

* **Range:** At +2⁶³, `FSIN` should set C2 and leave ST(0) unchanged. x64os
  and Prism did so. QEMU 10.2.1 returned a sine and cleared C2.
* **Remainders:** After a completed `FPREM1`, C0, C3 and C1 encode the low
  three quotient bits. QEMU left them clear in cases where the quotient bits
  were nonzero. During partial reduction, check C2 before reading the quotient.
* **Environment:** `FNSTENV` saves the old control word and then masks exceptions.
  In the test, x64os changed the live control word from `0b60` to `0b7f`.
  QEMU kept `0b60`. The project reports the same masking discrepancy on Rosetta.
* **Undocumented encodings:** Both Prism modes stopped with an illegal instruction
  in the alias group. Rosetta skips several encodings in this test. Treat these
  as compatibility observations, separate from documented instruction behavior.

## Checking the results

See the [build and capture instructions](README.md#adding-results-from-other-machines).
The December 14 comparison used the same rounding cases in a combined test
executable and ran the x87 instruction groups separately so a fault in one group
could not suppress the others. Default Prism and direct x64os/x32os rounding
output matched the December 12 captures. The two additional Prism captures
record the precision option. From the repository root, run

```sh
python3 fp_rounding/compare.py --diff intel64-linux rosetta-macos
python3 fp_rounding/compare.py --detail qemu64-10.2 --kind x87
python3 fp_rounding/compare.py --detail prism64-80bit --values
python3 fp_rounding/compare.py --diff prism86 prism86-80bit --kind x87
```

For raw extended results, pass an argument to a built test, for example
`./x64os c_tests/bin2/tx87ops verbose`. Compare the printed status words and
register images as well as the exit code. Some checks print diagnostic values
for comparison against a transcript without failing the program.
