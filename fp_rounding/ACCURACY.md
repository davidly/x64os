# Floating-point accuracy on x86

Measured through 2026-12-14. The Intel and Windows software x87 measurements
include the expanded `FYL2XP1` tests at `ced53b4`.

**x64os, x32os and Rosetta 2 matched Intel hardware on every rounding case they ran
directly.** QEMU 10.2.1 returned the same values but differed on the x87 C1 bit
in 70 cases, and its x87 trigonometry is double precision at best. Prism's
80-bit setting fixed all the arithmetic value differences in this probe.
Integer conversions, flags and trigonometric accuracy still differed.

Three questions need separate answers. Does the instruction produce the right
bits? Does it leave the right processor state? For an approximate instruction
such as `FSIN`, how close is the answer to the intended mathematical result?

## Choosing an implementation

* **Intel hardware** is the reference for this page, but even it isn't exact
  everywhere. `FYL2XP1` isn't always correctly rounded: one tested result is
  0.53 ULP from the exact value. The Core Ultra 9 285H also [sets PE for
  exact results at both endpoints of F2XM1](#status-from-f2xm1-and-fyl2xp1).
  On the [3,600-argument sample](#a-larger-trigonometry-sample),
  10,545 of 10,800 trig results matched the rounded reference and the other
  255 differed by one ULP. No result was more than 0.68 ULP from the exact value. The trig instructions reduce arguments with Intel's
  66-bit pi, so for large arguments they match Intel's convention rather than
  the mathematical sine ([see below](#why-the-value-of-pi-matters)).
* **Rosetta 2** matches Intel on every rounding case, flags and C1 included,
  and on every `FSQRT` vector. Its `F2XM1` stays within 0.86 ULP, but
  **its `FYL2XP1` loses accuracy for small x**. `FYL2XP1` exists to
  avoid exactly this cancellation. The results behave as if
  Rosetta computes log₂ of the rounded 1 + x: a median of 37 correct bits for
  x between 2⁻⁴⁰ and 2⁻²⁰, and a result of zero for x near 2⁻⁶⁵
  ([see below](#fyl2xp1-on-rosetta-2)). On the 3,600-argument sample every sine, cosine and tangent was within 1.19 ULP
  of the exact value under Intel's convention, against 0.68 ULP for Intel. Where
  Rosetta and Intel disagreed, Intel was the correctly rounded one about
  two times in three. Its `F2XM1` doesn't report inexact results reliably
  ([see below](#status-from-f2xm1-and-fyl2xp1)). The other differences are in processor state and encodings.
  `FNSTENV` doesn't mask exceptions, and the 16-bit forms of `FNSTENV` and
  `FNSAVE` write the 32-bit layout. `FFREEP`, `FSETPM` and the undocumented
  aliases stop the program with `SIGILL`. GCC emits `FFREEP` when it tunes for
  AMD processors.
* **x64os and x32os** match Intel on every rounding case on every host
  tested except under QEMU. The x86 Linux build reproduced Intel's trig results
  bit for bit. The software x87 used everywhere else stayed within 0.68 ULP of the exact
  value, as Intel does. It differed from Intel by one ULP on 319 of 10,800 trig
  results, and its tangent was correctly rounded more often than Intel's.
  The software x87 also [correctly rounded all 12 exponential and logarithmic
  results](#software-exponential-and-logarithmic-precision), and every one of
  4,000 random inputs and 3,815 inputs spread over all magnitudes in the defined
  ranges. Outside the defined `FYL2XP1` range, where Intel documents no result,
  it also [correctly rounded all 2,005 additional test cases](#intel-results-outside-the-defined-range). Their
  exception responses are masked only: unmasking an exception doesn't fault. The
  x86-64 Linux build uses the host's x87, so it inherits the host's behavior,
  including QEMU's when it runs under QEMU.
* **QEMU 10.2.1** gets arithmetic values and exception flags right. It leaves C1
  and the `FPREM1` quotient bits clear, and it computes a sine of ±2⁶³ where
  Intel reports the argument out of range. It computes the x87 trig
  instructions in double precision. Even below 1 that leaves about 55 of 64
  bits correct, and near 2⁶³ only about 5.
  Its `F2XM1` and `FYL2XP1` were correctly rounded on all 12 tested inputs.
* **Prism** benefits from its 80-bit setting for x87 arithmetic and square
  roots. Some integer stores and flags still differ from Intel. The setting
  left all 10,800 results in the [trig sample](#a-larger-trigonometry-sample)
  and all 6,024 [exponential and logarithmic cases](#exponentials-and-logarithms-on-prism)
  unchanged. Both modes returned a negative result for `F2XM1` of 2⁻⁶⁰.
  Both modes returned zero for sine, cosine and tangent on all
  1,048 sampled inputs above 2³⁰ in magnitude. The 32-bit build also differs
  from Intel on SSE NaNs, FTZ, DAZ and MXCSR flags.

If a program needs trigonometry that matches the mathematical functions,
especially for large arguments, call a library `sin` or `cos` on SSE doubles. It
shouldn't depend on the x87 trig instructions on any of these implementations.

## Intel's rules and the hardware check

The [Intel Software Developer's Manual](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html)
describes the x87 control and status words in volume 1, chapter 8, MXCSR in
chapter 10, and individual instructions in volume 2. The [reference generator](gen.py)
uses rational arithmetic to derive [expected values and flags](expected.txt).
For irrational square roots it approximates the root to 400 fractional bits
before rounding to the target precision.
Independent runs on Intel hardware matched those predictions in every applicable
case on [Windows x64](results/intel64-windows.txt), [Windows x86](results/intel32-windows.txt),
[Linux x64](results/intel64-linux.txt) and [Linux x86](results/intel32-linux.txt).
On December 14, the Intel Core Ultra 9 285H reproduced all four captures and
the four direct x64os/x32os captures on Windows and Linux (WSL), including
the same skips. The [x87 instruction tests](#intel-hardware-comparison) below
use a separate set of inputs.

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

The host matters. The [software x87](../x87.hxx) runs on Arm (Windows, macOS and
Linux) and on the tested Windows builds. The native x87 path in the x86-64 Linux build uses host
instructions. Running that build under QEMU reproduced QEMU's 70 C1 differences,
while running on Intel hardware matched the reference. The probe exercises
masked responses. It does not establish correct trap delivery for unmasked exceptions.

### Prism on Windows on Arm

On Windows 11 ARM64 build 28000, the per-executable setting is **Properties →
Compatibility → Change emulation settings → Use advanced settings → Disable
floating point optimization**. [Microsoft describes the precision tradeoff](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-program-compat-troubleshooter).
**Normal mode** means the default configuration with this box unchecked.
**Accuracy mode** here means enabling just this option, labeled **80-bit** in
the tables. The same executables ran in both modes. Restoring the defaults
reproduced the original probe output. See the [x64 default](results/prism64.txt),
[x64 80-bit](results/prism64-80bit.txt), [x86 default](results/prism86.txt)
and [x86 80-bit](results/prism86-80bit.txt) rounding captures.

* Among the 144 x87 arithmetic cases, the setting reduced wrong values from
  52 to zero for x64 and from 76 to zero for x86. The remaining six value
  differences in each 320-case set were two 32-bit and four 64-bit integer stores.
  For example, converting +1.5 to a 32-bit integer with nearest-even selected
  produced 1 instead of 2 in the 80-bit run. All four 64-bit failures used
  −2⁶³ − 1, one per rounding mode. Both builds returned `7fffffffffffffff`
  with the invalid flag clear. Intel returned `8000000000000000` with invalid set.
* x86 and x64 Prism have different SSE behavior. The x86 results include
  differences in default NaN sign, handling of subnormal inputs and outputs,
  and MXCSR flags. Changing x87 precision left the SSE pass counts unchanged.
* For an x87 denormal input to `FXTRACT`, normal mode returned a zero
  significand and a negative infinite exponent with divide-by-zero set.
  Accuracy mode matched Intel's significand, exponent and denormal flag.
  Both widths showed the same change.

## Square root and transcendental instructions

These are **separate tests** from the 320 cases above. Each entry counts
passing values per guest width. The [status checks](#status-from-f2xm1-and-fyl2xp1)
are scored separately. The recorded 32-bit and 64-bit runs had equal counts.
Rosetta 2 runs only 64-bit code.

| Implementation | `FSQRT` exact / 204 | Trig within 2 ULP / 70 | `F2XM1`, `FYL2XP1` within 2 ULP / 12 |
|---|---:|---:|---:|
| Intel Core Ultra 9 285H, Windows and Linux | 204 | 70 | 12 |
| x64os and x32os, native x87 on Intel Linux | 204 | 70 | 12 |
| x64os and x32os, software x87 | 204 | 70 | 12 |
| Rosetta 2, macOS 27.2.1 on Apple M5 Pro | 204 | 70 | 12 (see [FYL2XP1 on Rosetta 2](#fyl2xp1-on-rosetta-2)) |
| QEMU 10.2.1 on Arm Linux | 204 | 13 | 12 |
| Prism, default | 65 | 13 | 3 |
| Prism, 80-bit | 199 | 13 | 3 |

[The square-root test](../c_tests/tx87sqrt.c) uses 17 inputs with MPFR-generated references,
three precision settings and four rounding directions. It checks the raw result
and control word. The comparison harness continued after mismatches to count
all vectors. All five remaining Prism mismatches used 64-bit significands.
The separate [MPFR oracle](../tests/test_x87_sqrt.py) exercises a much larger
input set directly against the software implementation.

### Intel hardware comparison

Native 32-bit and 64-bit code on Windows and Linux and both Intel Linux
emulators reproduced the [441-line Intel transcript](intel-tx87ops.txt)
after normalizing line endings. The eight new out-of-range cases add 16 lines
and are [scored separately](#intel-results-outside-the-defined-range).
Both Windows builds on Intel passed and differed from the saved transcript
on three raw results, each by one ULP. Both widths on Windows Arm64 and Arm
Linux reproduced those same three differences at `997d2ed`. The earlier 425-line software output
also matched across Windows Arm64, macOS (Apple M5 Pro), Arm Linux and
both guest widths inside the big-endian m68 and sparcos emulators.

The reference column is the exact result rounded to 64 bits. Trig references
use Intel's 66-bit pi. The distances compare rounded results.

| Execution path | Trig exact / 70 | Exponential and logarithmic exact / 12 | Largest distance from reference |
|---|---:|---:|---:|
| Intel hardware and x86 Linux emulators | 70 | 11 | 1 ULP |
| x64os and x32os, software x87 (Windows, macOS, Arm Linux) | 68 | 12 | 1 ULP |
| Rosetta 2, macOS 27.2.1 on Apple M5 Pro | 66 | 10 | 2 ULP |
| QEMU 10.2.1 on Arm Linux, both widths | 13 | 12 | over 1000 ULP |
| Prism, both widths and both modes | 13 | 2 | over 1000 ULP |

The 70 trig results come from 14 inputs, each producing a sine, cosine,
tangent and both outputs of `FSINCOS`. The software path differed on the
sine of `c00c c0e6b7318fc50481` in both `FSIN` and `FSINCOS`.
Rosetta's four trig differences are the sine of 2⁶² (`403d 8000000000000000`) in
`FSIN` and `FSINCOS`, and `FPTAN` of 2⁶² and of 2⁶³ − ½
(`403d ffffffffffffffff`, the largest extended value below 2⁶³).

The seven `F2XM1` and five `FYL2XP1` results show that "exact" depends on the
reference. For `FYL2XP1` with x ≈ 0.28 and y = −2, the exact result lies 0.47 ULP
from `bffe b6587b432e47501b` toward the more negative value ending in `501c`.

* Intel returned `501c`, 0.53 ULP away.
* Rosetta returned `501a`, 1.47 ULP away.
* QEMU and the software x87 returned the correctly rounded `501b`.

Rosetta's other miss was `FYL2XP1` with x = 0.1 and y = 1: `3ffc 8ccdb9465ce84001`,
1.52 ULP from the exact value.

### Software exponential and logarithmic precision

The previous software x87 rounded the constants and each series operation to
64 significant bits. Those errors accumulated to change the last bit on
six inputs. It correctly rounded 4 of 7 `F2XM1` results and 2 of 5 `FYL2XP1`
results. The [updated implementation](../x87.hxx) gets all 12 right.

The series now use 128-bit fixed-point arithmetic with 124 fractional bits
and wider constants for ln(2) and its reciprocal. The leading factor x, and
y for `FYL2XP1`, retain their separate exponents until the final result is
rounded to the extended format. This also preserves tiny logarithms that
become normal values after multiplication by a large y.

Run `python3 tests/test_x87_exp_log.py` to check both integer backends on a
host with native 128-bit integers. The [test](../tests/test_x87_exp_log.py)
uses 110 decimal digits and requires bit-for-bit agreement under round-to-nearest,
ties-to-even. All 4,000 seeded random cases (2,000 per instruction), the 12
cases above and seven boundary cases passed. Both Windows emulators also
matched all 4,000 random references when executing guest x87 instructions.
These samples give no guarantee of correct rounding for every input.
The native x87 path is unchanged.

### Status from F2XM1 and FYL2XP1

**The Intel Core Ultra 9 285H sets PE and clears C1 for both `F2XM1(1)` and
`F2XM1(−1)`.** The values are exactly 1 and −0.5. The software x87 now
reproduces these flags. Both paths preserve the sign of `F2XM1(±0)` and
raise no exception there. Intel hardware and both Windows emulators agreed
on all four inputs across three precision settings and four rounding modes.

The measurements used `FNINIT` before each case (control word `037f`,
nearest-even, exceptions masked) and `FNSTSW` immediately after the
instruction, before storing the result. The table gives the status word
masked with `023f`, retaining C1 (`0200`) and the six exception flags,
including PE (`0020`). These are the 12 [tx87ops](../c_tests/tx87ops.c) cases.

| Instruction and inputs | Intel and Linux native x87 | Software x87 |
|---|---:|---:|
| `F2XM1` of 1, −1 | `020` | `020` |
| `F2XM1` of −2⁻⁶⁰ | `220` | `220` |
| `F2XM1` of 2⁻³³, 0.1, −0.5, 0.75 | `020` | `020` |
| `FYL2XP1` of (−2⁻⁴⁰, 3), (−0.25, 1) | `220` | `220` |
| `FYL2XP1` of (2⁻⁵⁰, 1), (0.1, 1) | `020` | `020` |
| `FYL2XP1` of (0.28, −2) | `220` | `020` |

In the last row Intel returned the larger magnitude ending in `501c` and
software returned `501b`. Each C1 agrees with the direction of its own
result relative to the exact value. The test accepts both. At `5dbb3ca`
the test expected PE clear at ±1, causing 20 Linux `runall` failures.
It now requires PE set and C1 clear at both endpoints and checks that
both signed zeros retain their sign with C1 and the exception flags clear.
All 1,488 regressions passed on each of Windows and Linux after the change.

### Intel status on the seeded random inputs

The [software test](../tests/test_x87_exp_log.py) supplies 2,000 random
inputs per instruction with seed 123. Running those same binary operands
through x87 instructions gave identical values and status in 32-bit and
64-bit Windows and Linux code and both Linux emulators. Both Windows
emulators matched the software references on all 6,024 inputs, including
the original 4,019 and 2,005 additional out-of-range cases. Recomputing the random references at 220
decimal digits preserved the 110-digit results and rounding directions.

| Intel instruction | Correctly rounded | One ULP from rounded reference | PE set | C1 agrees with returned direction |
|---|---:|---:|---:|---:|
| `F2XM1` | 1,907 | 93 | 2,000 | 1,917 |
| `FYL2XP1` | 1,732 | 268 | 2,000 | 1,754 |

The last column checks whether C1 was set when the **returned magnitude**
exceeded the exact mathematical magnitude and clear when it was smaller.
All 329 disagreements occurred on correctly rounded values. For example,
`F2XM1` of `bffe ec771f544016d6e2` gave `bffd f21858bcdd15c485` with C1 set,
although its magnitude was about 0.020 ULP below the exact magnitude.
On this CPU, C1 alone cannot reliably locate the returned value relative
to the mathematical result. The software x87 continues to report its own
rounding direction for inexact results.

### Other hosts

The same 4,000 seeded random operands ran on the other implementations on
December 14, scored like the Intel table above. x64os ran the software x87 on
macOS. QEMU and Rosetta ran 64-bit code on the Apple M5 Pro: QEMU in Arm Linux,
Rosetta in macOS.

| Implementation | Instruction | Correctly rounded | One ULP from rounded reference | Further | PE set | C1 agrees with returned direction |
|---|---|---:|---:|---:|---:|---:|
| x64os, software x87 | `F2XM1` | 2,000 | 0 | 0 | 2,000 | 2,000 |
| x64os, software x87 | `FYL2XP1` | 2,000 | 0 | 0 | 2,000 | 2,000 |
| QEMU 10.2.1 | `F2XM1` | 2,000 | 0 | 0 | 2,000 | 982 |
| QEMU 10.2.1 | `FYL2XP1` | 2,000 | 0 | 0 | 2,000 | 966 |
| Rosetta 2 | `F2XM1` | 1,992 | 8 | 0 | 1,996 | 1,994 |
| Rosetta 2 | `FYL2XP1` | 763 | 107 | 1,130 (up to 649 ULP) | 2,000 | 1,385 |
| Prism, both widths and modes | `F2XM1` | 0 | 2 | 1,998 (up to 2,470,585 ULP) | 0 | 1,012 |
| Prism, both widths and modes | `FYL2XP1` | 0 | 1 | 1,999 (up to 5,017 ULP) | 0 | 1,089 |

QEMU never sets C1, so its agreement counts are the results it rounded down.

At the `F2XM1` endpoints neither QEMU nor Rosetta matches Intel. Both return
exactly 1 and −0.5 with PE and C1 clear, where Intel sets PE. Both preserve
the sign of `F2XM1(±0)` without raising exceptions, as Intel does. The updated
[tx87ops.c](../c_tests/tx87ops.c) therefore reports these status differences:
* **Rosetta:** missing PE for `F2XM1` of 2⁻³³, −2⁻⁶⁰, 1 and −1.
* **QEMU, both widths:** missing PE for `F2XM1` of 1 and −1, and missing C1 for
  the three results rounded up: `F2XM1` of −2⁻⁶⁰, and `FYL2XP1` of
  (−2⁻⁴⁰, 3) and (−0.25, 1).

An earlier sample of 612 inputs, weighted toward tiny arguments, gives a
clearer view of Rosetta's `F2XM1` flags. It reported PE for no argument below
2⁻¹⁵ in magnitude and for only 46 of the 72 larger ones. Its `FYL2XP1` always
set PE.

### Exponentials and logarithms on Prism

On Windows 11 Arm64 build 28000, switching from default to [80-bit
mode](#prism-on-windows-on-arm) changed **none of the 6,024 results or
masked status words** in either the x86 or x64 probe. The same executable
also added 1 and 2⁻⁶⁰ with x87 instructions. That control returned 1 in
default mode, exactly 1 + 2⁻⁶⁰ in 80-bit mode and 1 again after restoring
defaults. The restored runs reproduced the original outputs.

The probe loaded the [Python test's binary operands](../tests/test_x87_exp_log.py)
with `FLDT` after `FNINIT`, read `FNSTSW` immediately after the instruction
and stored the result with `FSTPT`. All 6,000 random results had the low
11 significand bits clear, consistent with at most 53 significant bits.
All 6,024 cases returned `000` under the `023f` mask. C1 therefore agreed
only when the result did not exceed the exact magnitude. The only x86/x64
difference was the sign of a quiet NaN for `FYL2XP1` of the smallest
positive extended subnormal with y = 2¹⁶³⁸³. The correct result is finite.

* **Endpoints and zeros.** Across three precision settings and four rounding
  modes, both Prism modes preserved both signed zeros and returned exactly
  1 and −0.5 for `F2XM1(±1)`. PE stayed clear at both endpoints, unlike Intel.
* **Tiny arguments.** A separate sweep tested x = ±2⁻ⁿ for n = 1 through 100.
  For every n from 55 through 100, `F2XM1` of the positive input returned
  **−2⁻⁵³** (`bfca 8000000000000000`), and the negative input gave +0.
  With y = 1, `FYL2XP1` retained a nonzero result for both signs throughout
  the sweep. For the small input where Rosetta returned zero below, Prism
  returned `3fbf afc524231c236000`.

### FYL2XP1 on Rosetta 2

`FYL2XP1` computes y · log₂(1 + x) for |x| < 1 − √2/2 ≈ 0.293. It exists
because forming 1 + x first discards the low bits of a small x. A December 14
sweep used 30 random significands at each binary exponent from 2⁻⁶⁵ to 2⁻²,
with either sign and y = 1. That gives 1,895 arguments in the defined range. Errors are measured
against the exact value, and correct bits are counted as in the trig tables above.

| \|x\| | Rosetta 2 median error | Rosetta 2 largest error | Rosetta 2 median correct bits | x64os software x87 largest error |
|---|---:|---:|---:|---:|
| below 2⁻⁴⁰ | 8.9 × 10¹⁴ ULP | all bits lost | 14.3 | 0.50 ULP |
| 2⁻⁴⁰ to 2⁻²⁰ | 1.8 × 10⁸ ULP | 5.2 × 10¹¹ ULP | 36.6 | 0.50 ULP |
| 2⁻²⁰ to 2⁻¹⁰ | 5,810 ULP | 6.8 × 10⁵ ULP | 51.5 | 0.50 ULP |
| 2⁻¹⁰ to 2⁻⁵ | 34 ULP | 571 ULP | 58.9 | 0.50 ULP |
| 2⁻⁵ to 0.293 | 2.2 ULP | 22 ULP | 62.8 | 0.50 ULP |

For x = `3fbe f3ab48767734d7c1` (about 5.2 × 10⁻²⁰) and y = 1, Rosetta
returned zero. Intel and the Windows software x87 both returned the correctly
rounded `3fbf afc524231c23642d` (about 7.4 × 10⁻²⁰), with PE set and C1 clear.
The Rosetta error grows as x shrinks,
consistent with rounding 1 + x to 64 bits before taking the logarithm. The
five `FYL2XP1` inputs in tx87ops didn't expose this. 2⁻⁵⁰ and −2⁻⁴⁰ are powers
of two, so 1 + x is exact, and the other three are large. Code
that relies on `FYL2XP1` to compute log(1 + x) for small x gets far less
precision under Rosetta than on Intel. The same sweep found Rosetta's
`F2XM1` within 0.86 ULP at every magnitude, and the software x87 correctly
rounded every argument of both instructions.

### FYL2XP1 outside its defined range

[Intel's instruction reference](https://cdrdv2-public.intel.com/835781/325462-sdm-vol-1-2abcd-3abcd-4.pdf#page=1075)
leaves the result undefined outside the specified range. The following
measurements describe the tested implementations. A December 14 sample used
1,061 such inputs:
* x between −1 and −0.293;
* positive x from just above 0.293 to 2⁶⁴, and a few up to 2¹⁶³⁸³;
* values of x that make 1 + x a power of two;
* y from tiny to huge, including a denormal.

| Implementation | Correctly rounded / 1,043 normal results | Largest error | C1 and PE right |
|---|---:|---:|---:|
| x64os, software x87 | 1,043 | 0.50 ULP | 1,043 |
| Rosetta 2 | 1,004 | 2.49 ULP | 1,025 C1, 1,041 PE |
| QEMU 10.2.1 | 53 of the 54 it computed | 0.501 ULP | PE 54; C1 never set |

* **x64os:** before this change the software x87 fell back to
  y · log₂(1 + x) in extended arithmetic. For 0.293 < |x| < 0.5 that had a
  median error of 508 ULP and a largest of 1,020. It now writes
  1 + x = 2ᵏ(1 + x′), with 1 + x′ between √2/2 and √2, and evaluates the same
  wide series for x′. Below 2⁶⁴, 1 + x is formed exactly. When 1 + x is a power of two
  the logarithm is an exact integer, but multiplication by y can still require
  rounding. For example, at x = 7 and y = 1 + 2⁻⁶³, Intel and software both
  rounded the product upward and set PE and C1.
  All 11 denormal results and the overflows to infinity matched the exact values and rounding.
* **Rosetta 2** stayed within 2.5 ULP everywhere outside the range, unlike its
  behavior for small x inside it.
* **QEMU 10.2.1** computed values only for x from −0.293 up to at least 0.405.
  For x below −0.293 or from 0.433 upward it returned the indefinite NaN and
  set the invalid-operation flag (IE) for all 1,004 such inputs.
  [tx87ops.c](../c_tests/tx87ops.c) now checks eight out-of-range values:
  x = 0.4, −0.9, 3.5, 10¹⁰, 2¹⁰⁰·√2, 1, −0.75 and −1 + 2⁻⁶⁴. QEMU passes only
  the first.

### Intel results outside the defined range

The Core Ultra 9 285H and the Windows software x87 correctly rounded all
eight new `tx87ops` values. A separate probe captured `FNSTSW` before
storing each result, using the [same status mask](#status-from-f2xm1-and-fyl2xp1)
as the in-range tests. The last three results are exact. Intel set PE on all
eight and also set C1 on two of the exact results.

| x | y | Intel and Linux native x87 | Windows software x87 |
|---|---:|---:|---:|
| 0.4 | 1 | `020` | `020` |
| −0.9 | 1 | `220` | `220` |
| 3.5 | 1 | `220` | `220` |
| 10¹⁰ | 1 | `020` | `020` |
| 2¹⁰⁰·√2 | 0.5 | `220` | `220` |
| 1 | −2 | `020` | `000` |
| −0.75 | 3 | `220` | `000` |
| −1 + 2⁻⁶⁴ | 1 | `220` | `000` |

For a broader comparison we used the [Python test's](../tests/test_x87_exp_log.py)
seed 456 and five exact cases. These inputs are separate from the 1,061
above. Both guest widths on Linux reproduced the 32-bit and 64-bit native
Windows and Linux results bit for bit, including status.

| Inputs | Intel correctly rounded | Intel largest error | Intel PE set | Intel C1 agrees with returned direction |
|---|---:|---:|---:|---:|
| 1,000 negative x | 940 | 0.656 ULP | 1,000 | 932 |
| 1,000 positive x | 950 | 0.649 ULP | 1,000 | 924 |
| 5 exact products | 5 | 0 ULP | 5 | 3 |

All 110 Intel misses were one ULP smaller in magnitude than the rounded
reference. Both Windows emulators matched the reference values and flags on
all 2,005 cases. Recomputing at 220 decimal digits confirmed the references.

### Prism outside the defined range

Both widths and both Prism modes gave the same results on the seed 456
sample. Of 1,000 negative inputs, none matched the rounded reference and
one was one ULP away. Of 1,000 positive inputs, two matched and all others
were further than one ULP away. The largest distances from the rounded
reference were 93,087 and 3,757 ULP respectively. Three of the five exact
products matched. PE and C1 stayed clear throughout.

Of the eight `tx87ops` cases above, Prism matched the rounded values for
2¹⁰⁰·√2, 1 and −0.75. At x = −1 + 2⁻⁶⁴ and y = 1 it returned **−1**
instead of −64. These inputs are outside Intel's specified range, so these
differences describe compatibility with the tested CPU.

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

### A larger trigonometry sample

The 14 inputs above are a spot check. On December 14 a separate harness ran
3,600 arguments through `FSIN`, `FCOS` and `FPTAN`:
* 1,555 with magnitude below 1;
* 406 from 1 to 2¹⁰;
* 638 from 2¹⁰ to 2³²;
* 1,001 from 2³² to just below 2⁶³.

The [harness](trig/README.md) compares each result with a reference computed
using 500-digit arithmetic and rounded to a 64-bit significand. An independent
MPFR calculation at 3,584 bits reproduced both reference files for all 3,600
arguments. The first table counts exact matches to the 66-bit pi reference.
The [full results](trig/RESULTS.md) list each build separately.

| Implementation | Sine exact | Cosine exact | Tangent exact | Largest distance | Largest error, sine / cosine / tangent |
|---|---:|---:|---:|---:|---:|
| Intel Core Ultra 9 285H and native x87 emulators on Intel Linux | 3,552 | 3,538 | 3,455 | 1 ULP | 0.58 / 0.61 / 0.68 ULP |
| x64os and x32os, software x87 on Windows, macOS and Arm Linux | 3,553 | 3,538 | 3,543 | 1 ULP | 0.68 / 0.68 / 0.68 ULP |
| Rosetta 2, macOS 27.2.1 on Apple M5 Pro | 3,490 | 3,517 | 3,320 | 1 ULP | 1.03 / 0.95 / 1.19 ULP |
| QEMU 10.2.1 on Arm Linux | 167 | 893 | 1 | wrong sign | |
| Prism on Windows on Arm, both widths and both modes | 167 | 893 | 1 | wrong sign | |

"Largest distance" compares rounded results with the rounded reference. "Largest
error" compares each result with the exact value under Intel's 66-bit pi: a
correctly rounded result is at most 0.5 ULP away. `trig/compare.py --errors`
reproduces that column.

The four native Intel runs (32-bit and 64-bit on Windows and Linux) and both
Linux emulators on that machine produced identical results. Windows x64os and
x32os matched the macOS and Arm Linux builds bit for bit. Comparing software
directly with Intel, 79 sines, 64 cosines and 176 tangents differed by one ULP.
All other results agreed. Even though the two paths have the same cosine
count, they missed different inputs. Every one of those differences was a
near-tie that one side rounded correctly and the other didn't:
* Sines: Intel was correctly rounded on 39 and software on 40.
* Cosines: 32 each.
* Tangents: Intel on 44 and software on 132.

Rosetta differed from Intel on 120 sines, 97 cosines and 355 tangents, all
by one ULP. Intel was the correctly rounded side on 91, 59 and 245 of them.

The second table gives the median number of correct significand bits for
sine and cosine together, by argument size. The count is 64 − log₂ of the error
in ULPs of the reference, and errors of at most 1 ULP count as 64 bits.

| Argument magnitude | Intel, x64os, x32os and Rosetta vs Intel's pi | QEMU vs Intel's pi | Prism, both modes vs Intel's pi | Intel hardware vs true pi |
|---|---:|---:|---:|---:|
| below 1 | 64 | 55.6 | 55.6 | 64 |
| 1 to 2¹⁰ | 64 | 50.2 | 50.2 | 64 |
| 2¹⁰ to 2³² | 64 | 34.2 | 34.2 | 48.4 |
| 2³² to 2⁶³ | 64 | 5.1 | 0.2 | 19.3 |

QEMU converts the operand to a double and calls the host's double-precision
functions, so the low 11 bits of every result are zero. That limits it to
about double precision (53 to 56 correct bits) on small arguments. Large arguments
lose the operand's low 11 bits before reduction, and some results come back with
the wrong sign.

Prism and QEMU have identical exact-match counts, yet only 6,252 of their
10,800 results match each other bit for bit. All four [Prism captures](trig/README.md#prism-on-windows-on-arm)
agree with each other. Every significand has its low 11 bits clear. For
1,048 arguments all three results were positive zero, including **every**
argument in the largest bin. Intel and QEMU returned no zero results in this
sample. The 0.2-bit median reflects the error metric for a zero answer.

A separate boundary check in both modes and widths gave nonzero results at
±2³⁰. At the next binary64 magnitude, 2³⁰ + 2⁻²², both signs produced three
positive zeros. These inputs are well inside the x87 range. This observation
applies to the tested Windows build.

The last column compares measured Intel results with the true sine and cosine.
Using the correctly rounded 66-bit pi reference in place of hardware gives
the same medians to one decimal place. Even a perfect implementation of Intel's convention drifts from the
mathematical functions as arguments grow. Near a multiple of pi the true sine
is tiny and nearly all bits can differ: the worst case below 2¹⁰ kept 1.4 bits.

## Instruction state beyond rounding

* **Range:** At +2⁶³, Intel, x64os, x32os, Rosetta 2 and Prism set C2 and left ST(0)
  unchanged after `FSIN`. QEMU 10.2.1 returned a sine and cleared C2.
* **Remainders:** After a completed `FPREM1`, C0, C3 and C1 encode the low
  three quotient bits. For 10 divided by 3, Intel returned remainder 1 and
  C0:C3:C1 = 011. Rosetta and both Prism modes matched Intel. QEMU left them clear in cases where the quotient bits
  were nonzero. During partial reduction, check C2 before reading the quotient.
* **Environment:** `FNSTENV` saves the old control word and then masks exceptions.
  Intel, x64os, x32os and both Prism modes changed the live control word from `0b60` to `0b7f`.
  QEMU and Rosetta 2 kept `0b60`. Code that sets aside the environment, then
  computes without traps, can rely on this masking: glibc's `feholdexcept` is an
  example. Rosetta also ignores the operand-size prefix on `FNSTENV` and
  `FNSAVE` and writes the 32-bit layout where the 16-bit layout is requested.
* **Stack faults and denormals:** Intel and Rosetta handle `FXCH` with an empty
  register as a masked stack underflow, so `FXAM` then reports a NaN. QEMU swapped the empty
  register's contents and `FXAM` reported a normal number. Both Prism modes
  also reported a normal number. `FXTRACT` of a
  denormal set the denormal flag on Intel and Rosetta but not on QEMU.
* **Undocumented and obsolete encodings:** Both Prism modes stopped with an illegal instruction
  in the alias group after successfully executing `FFREEP ST(0)` and the
  `D9 D9` alias for `FSTP ST(1)`. Rosetta 2 raises `SIGILL` for `FFREEP` (`DF C0+i`), `FSETPM`
  (`DB E4`) and each alias tested:
  * `D9 D8+i`, `DF D0+i` and `DF D8+i` (`FSTP`);
  * `DD C8+i` and `DF C8+i` (`FXCH`);
  * `DC D0+i` (`FCOM`);
  * `DC D8+i` and `DE D0+i` (`FCOMP`).

  It accepts `FENI` and `FDISI` as no-ops. `tx87ops` skips these encodings on macOS.
  Intel, QEMU, x64os and x32os execute all of them. `FFREEP` matters in practice:
  GCC 14 emits `ffreep %st(0)` in place of `fstp %st(0)` when tuning for AMD
  processors, for example `-mtune=k8`, `-mtune=athlon64` or `-mtune=znver4`. A
  binary built that way can stop under Rosetta.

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

To reproduce the Intel comparison from the repository root on x86-64 Linux,
use the same static binaries directly and under the emulators. This example
uses the repository's Buildroot g++ toolchains and requires a kernel that
runs 32-bit x86 binaries. Native Windows tests used Clang targeting MSVC.

```sh
mkdir -p fp_rounding/build
for bits in 64 32; do
    target=x86_64-buildroot-linux-gnu
    if [ "$bits" = 32 ]; then target=i686-buildroot-linux-gnu; fi
    cxx=toolchains/$target-linux/bin/$target-g++
    for test in tx87sqrt tx87ops; do
        exe=fp_rounding/build/$bits-$test
        "$cxx" -msse2 -O2 -static c_tests/$test.c -o "$exe" || exit 1
        "$exe" verbose > "$exe.native" || exit 1
        ./x${bits}os "$exe" verbose > "$exe.emulated" || exit 1
        diff -u "$exe.native" "$exe.emulated" || exit 1
    done
    diff -u fp_rounding/intel-tx87ops.txt "fp_rounding/build/$bits-tx87ops.native" || exit 1
done
```

On an Apple silicon Mac, build the tests as x86-64 Mach-O binaries and run them
under Rosetta 2. The tests are C++ despite their `.c` names. The transcript
omits the encodings that Rosetta rejects, so expect the differences
listed above plus 20 missing lines.

```sh
mkdir -p fp_rounding/build
for test in tx87sqrt tx87ops; do
    clang++ -x c++ -std=c++17 -arch x86_64 -O2 c_tests/$test.c -o fp_rounding/build/rosetta-$test
    arch -x86_64 fp_rounding/build/rosetta-$test verbose > fp_rounding/build/rosetta-$test.txt
done
diff -u fp_rounding/intel-tx87ops.txt fp_rounding/build/rosetta-tx87ops.txt
```

On Arm Linux with QEMU user mode, run the static Linux binaries from the
regular test build with `qemu-x86_64` and `qemu-i386`, for example
`qemu-x86_64 c_tests/bin2/tx87ops verbose`. QEMU's `tx87ops` run ends with
`tx87ops failed` because of the differences above.

For raw extended results, pass an argument to a built test, for example
`./x64os c_tests/bin2/tx87ops verbose`. Compare the printed status words and
register images as well as the exit code. Some checks print diagnostic values
for comparison against a transcript without failing the program.
