# CORE-MATH (vendored subset)

Correctly rounded binary64 functions from the CORE-MATH project. `Math.log`,
`Math.exp`, `Math.sin`, `Math.cos`, `Math.tan`, `Math.asin`, `Math.acos`,
`Math.atan`, `Math.atan2` and a Float `**` call these in every engine
(`include/stdlib/core_math.h`), so their results are the same bits on every
machine rather than whatever the platform's libm returns.

- **Source:** https://gitlab.inria.fr/core-math/core-math
- **Commit:** `e47f699` ("Optimize division by 64 in cos, sin, sincos and tan")
- **License:** MIT (`LICENSE`, copied from the repository root)

Files, at their paths in the upstream tree:

- `src/binary64/{log,exp,sin,cos,tan,asin,acos,atan,atan2,pow}/<fn>.c` —
  each defines `double cr_<fn>(double)` (`cr_atan2` and `cr_pow` take two).
- `src/binary64/log/dint.h`, `src/binary64/atan2/tint.h`,
  `src/binary64/pow/{pow,dint,qint}.h` — the headers those files include.

No local edits. Each `.c` file is its own translation unit (they share
static helper names, so they cannot be concatenated), compiled as C with
`-ffp-contract=off` and never with `-ffast-math`: CORE-MATH asks for FMA
contraction everywhere or nowhere, and calls `__builtin_fma` itself where it
wants one. `CORE_MATH_SUPPORT_ERRNO` is left undefined, so the functions do
not touch `errno`. The x86 intrinsics they use are behind `__x86_64__`.
WebAssembly has no floating-point exception flags, so the playground build
force-includes `playground/core_math_fenv.h`, which defines the `FE_*`
exception macros its `<fenv.h>` leaves out as `0`: CORE-MATH only reports
those flags, so no returned value changes.

## Updating

Copy the same files from a newer commit, bump the commit above, and run the
`tests/test_math_correctly_rounded.cul` cases on each engine.
