// Force-included into the CORE-MATH objects of the WebAssembly build
// (build.sh). WebAssembly has no floating-point exception flags, so its
// <fenv.h> leaves the FE_* exception macros undefined, which C allows.
// CORE-MATH raises and tests those flags only to report them (and errno),
// never to compute a result, so flags that are no bits at all leave every
// value it returns as it is on the other targets.
#include <fenv.h>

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
