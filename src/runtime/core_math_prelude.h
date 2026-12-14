// Included first by each CORE-MATH object (src/runtime/core_math/<fn>.c,
// which every build compiles in place of vendor/core-math's own files), so
// vendor/core-math stays as upstream ships it. It makes up for what a target
// or its C library lacks, without changing a value CORE-MATH returns.
#include <fenv.h>

// WebAssembly has no floating-point exception flags, so its <fenv.h> leaves
// the FE_* exception macros undefined, which C allows. CORE-MATH raises and
// tests those flags only to report them (and errno), never to compute a
// result, so flags that are no bits at all leave every value as it is.
#ifndef FE_INVALID
#define FE_INVALID 0
#endif
#ifndef FE_DIVBYZERO
#define FE_DIVBYZERO 0
#endif
#ifndef FE_OVERFLOW
#define FE_OVERFLOW 0
#endif
#ifndef FE_UNDERFLOW
#define FE_UNDERFLOW 0
#endif
#ifndef FE_INEXACT
#define FE_INEXACT 0
#endif

// CORE-MATH rounds to the nearest integer with __builtin_roundeven on x86
// and AArch64. Without SSE4.1 an x86 compiler lowers that to a call to C23's
// roundeven, which not every C library has (Windows' UCRT has none). There
// it rounds with round(), which C99 gives everywhere, a tie moved to the even
// neighbour: the same value roundeven gives for every double, whatever the
// rounding mode.
#if (defined(__x86_64__) || defined(__i386__)) && !defined(__SSE4_1__)
static inline double culebra_roundeven(double x) {
  double r = __builtin_round(x);
  if (__builtin_fabs(r - x) == 0.5) r = 2.0 * __builtin_round(0.5 * x);
  return r;
}
#define __builtin_roundeven(x) culebra_roundeven(x)
#endif
