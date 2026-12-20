#pragma once

// Single source of truth for the version. `culebra --version` prints it, and
// playground/build.sh greps this line to stamp the Playground title, so keep
// the `#define CULEBRA_VERSION "X.Y.Z"` form on one line. What `--version`
// appends past it to name a development build is build_info.h's.
#define CULEBRA_VERSION "0.11.0"

#include "frontend/module_loader.h"

// The compiled lanes run bytecode: vm.h holds the compiler and the executor,
// and needs no LLVM. vm_lowering.h adds the second consumer of the same
// bytecode and defines JIT::run / JIT::build_object over it.
#include "vm/vm.h"

// The session a C++ host drives (docs/deployment.md §2). It rides this header
// so an embedder includes one thing; vm.h already pulls what it costs.
#include "vm/embed.h"

#ifdef CULEBRA_JIT_ENABLED
#include "jit/jit.h"
#include "jit/lowering.h"
#endif
