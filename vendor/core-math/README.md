# CORE-MATH (vendored subset)

Correctly rounded binary64 functions from the CORE-MATH project. `Math.log`,
`Math.log2`, `Math.exp`, `Math.sin`, `Math.cos`, `Math.tan`, `Math.asin`, `Math.acos`,
`Math.atan`, `Math.atan2` and a Float `**` call these in every engine
(`include/base/core_math.h`), so their results are the same bits on every
machine rather than whatever the platform's libm returns.

- **Source:** https://gitlab.inria.fr/core-math/core-math
- **Commit:** `e47f699` ("Optimize division by 64 in cos, sin, sincos and tan")
- **License:** MIT (`LICENSE`, copied from the repository root)

Files, at their paths in the upstream tree:

- `src/binary64/{log,log2,exp,sin,cos,tan,asin,acos,atan,atan2,pow}/<fn>.c` —
  each defines `double cr_<fn>(double)` (`cr_atan2` and `cr_pow` take two).
- `src/binary64/log/dint.h`, `src/binary64/atan2/tint.h`,
  `src/binary64/pow/{pow,dint,qint}.h` — the headers those files include.

No local edits: every build compiles `src/runtime/core_math/<fn>.c`, which
includes `src/runtime/core_math_prelude.h` and then the file here, and the
prelude makes up for what a target or its C library lacks (the `FE_*` macros
WebAssembly's `<fenv.h>` leaves out, C23's `roundeven` where an x86 compiler
without SSE4.1 calls it and the C library has none, as Windows' UCRT), with
no value CORE-MATH returns changed. Each `.c` file is its own translation
unit (they share static helper names, so they cannot be concatenated),
compiled as C with
`-ffp-contract=off` and never with `-ffast-math`: CORE-MATH asks for FMA
contraction everywhere or nowhere, and calls `__builtin_fma` itself where it
wants one. `CORE_MATH_SUPPORT_ERRNO` is left undefined, so the functions do
not touch `errno`. The x86 intrinsics they use are behind `__x86_64__`.

## Updating

Copy the same files from a newer commit, bump the commit above, give a new
function its `src/runtime/core_math/<fn>.c`, and run the
`tests/test_math_correctly_rounded.cul` cases on each engine.
