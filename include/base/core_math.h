#pragma once

// The transcendental functions every engine computes Math with: CORE-MATH's
// correctly rounded binary64 functions (vendor/core-math, compiled as C). A
// correctly rounded result is one value, so Math.sin and the rest give the
// same bits on every machine, where a platform's libm differs from another's
// in the last bit. The executor's helpers call these; the JIT and AOT emit
// calls to them by name, never to libm's `sin` or an llvm.sin intrinsic,
// which LLVM would fold with the build machine's libm.
//
// The C sources are every src/runtime/core_math/*.c, each one of
// vendor/core-math's with what a target lacks made up for first — CMake, the
// playground build and `culebra embed-flags --sources` all list that
// directory — so anything that includes the runtime links them.

extern "C" {
double cr_log(double);
double cr_log2(double);
double cr_exp(double);
double cr_sin(double);
double cr_cos(double);
double cr_tan(double);
double cr_asin(double);
double cr_acos(double);
double cr_atan(double);
double cr_atan2(double, double);
double cr_pow(double, double);
}

namespace culebra::core_math {

// What the JIT defines each emitted name as (Jit::define_core_math): the
// driver's own definition, not one found through the process resolver,
// whose export list carries only the `culebra_*` names.
struct Symbol {
  const char* name;
  void* addr;
};
inline const Symbol kSymbols[] = {
    {"cr_log", reinterpret_cast<void*>(&cr_log)},
    {"cr_log2", reinterpret_cast<void*>(&cr_log2)},
    {"cr_exp", reinterpret_cast<void*>(&cr_exp)},
    {"cr_sin", reinterpret_cast<void*>(&cr_sin)},
    {"cr_cos", reinterpret_cast<void*>(&cr_cos)},
    {"cr_tan", reinterpret_cast<void*>(&cr_tan)},
    {"cr_asin", reinterpret_cast<void*>(&cr_asin)},
    {"cr_acos", reinterpret_cast<void*>(&cr_acos)},
    {"cr_atan", reinterpret_cast<void*>(&cr_atan)},
    {"cr_atan2", reinterpret_cast<void*>(&cr_atan2)},
    {"cr_pow", reinterpret_cast<void*>(&cr_pow)},
};

}  // namespace culebra::core_math
