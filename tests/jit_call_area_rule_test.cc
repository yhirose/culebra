// The control for the call area's rule (include/jit/call_area_rule.h). A
// rule that has never been seen to fire could have a blind spot that nothing
// shows. The first version had one: it found the area through inbounds GEPs
// only, so the area handed on through any other form was not seen.
//
// Each case below is a function written the way the lowering writes one,
// with one way of breaking the rule, and names the breach it must get. The
// clean cases must get none. Their IR is text, so a case reads as the
// function it stands for.
//
// Checks are explicit rather than `assert`: every lane builds Release, where
// an assert compiles out and a control that cannot fail is no control.

#include "jit/call_area_rule.h"

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdio>
#include <string>

namespace {

const char* const kDecls = R"(
%Value = type { i64, i64 }
declare void @take(ptr, i64, ptr)
declare void @helper(ptr)
declare void @other()
declare i32 @__gxx_personality_v0(...)
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)
declare void @llvm.prefetch.p0(ptr, i32, i32, i32)
)";

struct Case {
  const char* name;
  const char* want;  // a breach line must contain this; null: no breach
  const char* ir;    // defines @f
  // Read as the optimizer left it (call_area::survivors), not as lowered.
  bool optimized = false;
};

const Case kCases[] = {
    {"a call's window, cleared", nullptr, R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [2 x %Value], align 8
  %call.result = alloca %Value, align 8
  store %Value %v, ptr %call.area, align 8
  %a1 = getelementptr inbounds %Value, ptr %call.area, i64 1
  store %Value %v, ptr %a1, align 8
  call void @take(ptr %call.result, i64 2, ptr %call.area)
  %r = load %Value, ptr %call.result, align 8
  store volatile <2 x i64> zeroinitializer, ptr %call.result, align 8
  %t0 = getelementptr inbounds %Value, ptr %call.area, i64 0, i32 0
  store volatile i64 0, ptr %t0, align 8
  %d0 = getelementptr inbounds %Value, ptr %call.area, i64 0, i32 1
  store volatile i64 0, ptr %d0, align 8
  store volatile %Value zeroinitializer, ptr %a1, align 8
  ret void
}
)"},
    {"an invoke's window, cleared on both edges, its area read back",
     nullptr, R"(
define void @f(%Value %v) personality ptr @__gxx_personality_v0 {
entry:
  %call.area = alloca [1 x %Value], align 8
  %call.result = alloca %Value, align 8
  store %Value %v, ptr %call.area, align 8
  invoke void @take(ptr %call.result, i64 1, ptr %call.area)
          to label %cont unwind label %pad
cont:
  %r = load %Value, ptr %call.result, align 8
  store volatile %Value zeroinitializer, ptr %call.result, align 8
  %back = load %Value, ptr %call.area, align 8
  store volatile <2 x i64> zeroinitializer, ptr %call.area, align 8
  ret void
pad:
  %lp = landingpad { ptr, i32 } cleanup
  store volatile <2 x i64> zeroinitializer, ptr %call.area, align 8
  store volatile %Value zeroinitializer, ptr %call.result, align 8
  resume { ptr, i32 } %lp
}
)"},
    {"another slot, read and written any way, its address kept", nullptr, R"(
define void @f(%Value %v, i64 %n, i1 %c) {
entry:
  %x = alloca [4 x %Value], align 8
  %y = alloca %Value, align 8
  %g = getelementptr inbounds %Value, ptr %x, i64 %n
  store %Value %v, ptr %g, align 8
  %s = select i1 %c, ptr %x, ptr %y
  %r = load %Value, ptr %s, align 8
  ret void
}
)"},
    {"the area turned into an integer", "%call.area is turned into an integer",
     R"(
define void @f() {
entry:
  %call.area = alloca [1 x %Value], align 8
  %i = ptrtoint ptr %call.area to i64
  ret void
}
)"},
    {"the area through a select", "%call.area is merged with another address",
     R"(
define void @f(%Value %v, i1 %c) {
entry:
  %call.area = alloca [2 x %Value], align 8
  %a1 = getelementptr inbounds %Value, ptr %call.area, i64 1
  %p = select i1 %c, ptr %call.area, ptr %a1
  store %Value %v, ptr %p, align 8
  ret void
}
)"},
    {"the area through a phi", "%call.area is merged with another address",
     R"(
define void @f(%Value %v, i1 %c) {
entry:
  %call.area = alloca [2 x %Value], align 8
  %a1 = getelementptr inbounds %Value, ptr %call.area, i64 1
  br i1 %c, label %one, label %two
one:
  br label %two
two:
  %p = phi ptr [ %call.area, %entry ], [ %a1, %one ]
  store %Value %v, ptr %p, align 8
  ret void
}
)"},
    {"the area handed on through a GEP that is not inbounds",
     "leaves words 0, 1 of %call.area set on its normal edge", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  %call.result = alloca %Value, align 8
  store %Value %v, ptr %call.area, align 8
  %p = getelementptr %Value, ptr %call.area, i64 0
  call void @take(ptr %call.result, i64 1, ptr %p)
  store volatile %Value zeroinitializer, ptr %call.result, align 8
  ret void
}
)"},
    {"the area at a variable index",
     "%call.area is reached at an offset that is not a constant", R"(
define void @f(%Value %v, i64 %n) {
entry:
  %call.area = alloca [2 x %Value], align 8
  %p = getelementptr inbounds %Value, ptr %call.area, i64 %n
  store %Value %v, ptr %p, align 8
  ret void
}
)"},
    {"the area past its end", "outside its 16", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  %p = getelementptr inbounds i8, ptr %call.area, i64 16
  store %Value %v, ptr %p, align 8
  ret void
}
)"},
    {"the area cleared by a memset",
     "%call.area is used by @llvm.memset.p0.i64", R"(
define void @f() {
entry:
  %call.area = alloca [1 x %Value], align 8
  call void @llvm.memset.p0.i64(ptr %call.area, i8 0, i64 16, i1 true)
  ret void
}
)"},
    {"the area handed to an intrinsic", "%call.area is used by @llvm.prefetch.p0",
     R"(
define void @f() {
entry:
  %call.area = alloca [1 x %Value], align 8
  call void @llvm.prefetch.p0(ptr %call.area, i32 0, i32 3, i32 1)
  ret void
}
)"},
    {"the area called", "%call.area is called", R"(
define void @f() {
entry:
  %call.area = alloca [1 x %Value], align 8
  call void %call.area()
  ret void
}
)"},
    {"the area's address stored", "%call.area has its address stored", R"(
define void @f() {
entry:
  %call.area = alloca [1 x %Value], align 8
  %x = alloca ptr, align 8
  store ptr %call.area, ptr %x, align 8
  ret void
}
)"},
    {"a fill in one block, its call in the next",
     "a fill of words 0, 1 of %call.area is followed by no call in its block",
     R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  %call.result = alloca %Value, align 8
  store %Value %v, ptr %call.area, align 8
  br label %next
next:
  call void @take(ptr %call.result, i64 1, ptr %call.area)
  store volatile %Value zeroinitializer, ptr %call.result, align 8
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  ret void
}
)"},
    {"a call between a fill and its window's call",
     "is followed by the call to @other, which does not take it", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  %call.result = alloca %Value, align 8
  store %Value %v, ptr %call.area, align 8
  call void @other()
  call void @take(ptr %call.result, i64 1, ptr %call.area)
  store volatile %Value zeroinitializer, ptr %call.result, align 8
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  ret void
}
)"},
    {"a call handed a word its window did not fill",
     "is handed words 2 of %call.area, which its window did not fill", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [2 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  %a1 = getelementptr inbounds %Value, ptr %call.area, i64 1
  call void @helper(ptr %a1)
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  ret void
}
)"},
    {"no clear on the normal edge",
     "leaves words 0, 1 of %call.area set on its normal edge", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  call void @helper(ptr %call.area)
  ret void
}
)"},
    {"the clear after the next call",
     "leaves words 0, 1 of %call.area set on its normal edge", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  call void @helper(ptr %call.area)
  call void @other()
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  ret void
}
)"},
    {"a window's call followed by unreachable", "followed by unreachable", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  call void @helper(ptr %call.area)
  unreachable
}
)"},
    {"a clear that is not volatile",
     "words 0, 1 of %call.area are cleared after the call to @helper on its "
     "normal edge by a store that is not volatile",
     R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  call void @helper(ptr %call.area)
  store %Value zeroinitializer, ptr %call.area, align 8
  ret void
}
)"},
    {"a clear of one word of two",
     "leaves words 1 of %call.area set on its normal edge", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  call void @helper(ptr %call.area)
  store volatile i64 0, ptr %call.area, align 8
  ret void
}
)"},
    {"a volatile store of something but nil",
     "a volatile store into %call.area stores something but nil", R"(
define void @f(%Value %v) {
entry:
  %call.area = alloca [1 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  call void @helper(ptr %call.area)
  store volatile %Value { i64 1, i64 0 }, ptr %call.area, align 8
  ret void
}
)"},
    {"no clear at the landing pad",
     "leaves words 0, 1 of %call.area set on its unwind edge", R"(
define void @f(%Value %v) personality ptr @__gxx_personality_v0 {
entry:
  %call.area = alloca [1 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  invoke void @helper(ptr %call.area) to label %cont unwind label %pad
cont:
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  ret void
pad:
  %lp = landingpad { ptr, i32 } cleanup
  resume { ptr, i32 } %lp
}
)"},
    {"the landing pad's clear after other work",
     "leaves words 0, 1 of %call.area set on its unwind edge", R"(
define void @f(%Value %v) personality ptr @__gxx_personality_v0 {
entry:
  %call.area = alloca [1 x %Value], align 8
  store %Value %v, ptr %call.area, align 8
  invoke void @helper(ptr %call.area) to label %cont unwind label %pad
cont:
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  ret void
pad:
  %lp = landingpad { ptr, i32 } cleanup
  %e = extractvalue { ptr, i32 } %lp, 0
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  resume { ptr, i32 } %lp
}
)"},
    // One landing pad for a narrow and a wide invoke: it clears the widest
    // window that unwinds to it, which the narrow one is the start of.
    {"a landing pad shared by a narrow and a wide invoke, clearing the widest",
     nullptr, R"(
define void @f(%Value %v) personality ptr @__gxx_personality_v0 {
entry:
  %call.area = alloca [2 x %Value], align 8
  %a1 = getelementptr inbounds %Value, ptr %call.area, i64 1
  store %Value %v, ptr %call.area, align 8
  invoke void @helper(ptr %call.area) to label %wide unwind label %pad
wide:
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  store %Value %v, ptr %call.area, align 8
  store %Value %v, ptr %a1, align 8
  invoke void @helper(ptr %call.area) to label %cont unwind label %pad
cont:
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  store volatile %Value zeroinitializer, ptr %a1, align 8
  ret void
pad:
  %lp = landingpad { ptr, i32 } cleanup
  %p1 = getelementptr inbounds %Value, ptr %call.area, i64 1
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  store volatile %Value zeroinitializer, ptr %p1, align 8
  resume { ptr, i32 } %lp
}
)"},
    {"a landing pad shared by a narrow and a wide invoke, clearing the narrow",
     "the call to @helper leaves words 2, 3 of %call.area set on its unwind "
     "edge",
     R"(
define void @f(%Value %v) personality ptr @__gxx_personality_v0 {
entry:
  %call.area = alloca [2 x %Value], align 8
  %a1 = getelementptr inbounds %Value, ptr %call.area, i64 1
  store %Value %v, ptr %call.area, align 8
  invoke void @helper(ptr %call.area) to label %wide unwind label %pad
wide:
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  store %Value %v, ptr %call.area, align 8
  store %Value %v, ptr %a1, align 8
  invoke void @helper(ptr %call.area) to label %cont unwind label %pad
cont:
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  store volatile %Value zeroinitializer, ptr %a1, align 8
  ret void
pad:
  %lp = landingpad { ptr, i32 } cleanup
  store volatile %Value zeroinitializer, ptr %call.area, align 8
  resume { ptr, i32 } %lp
}
)"},
    {"the result slot written by the frame",
     "the frame stores into %call.result, which only a callee writes", R"(
define void @f(%Value %v) {
entry:
  %call.result = alloca %Value, align 8
  store %Value %v, ptr %call.result, align 8
  ret void
}
)"},
    {"the result slot not cleared",
     "leaves words 0, 1 of %call.result set on its normal edge", R"(
define void @f() {
entry:
  %call.area = alloca [1 x %Value], align 8
  %call.result = alloca %Value, align 8
  call void @take(ptr %call.result, i64 0, ptr null)
  %r = load %Value, ptr %call.result, align 8
  ret void
}
)"},
    {"the result slot's second word handed out alone, only it cleared",
     "leaves words 0 of %call.result set on its normal edge", R"(
define void @f() {
entry:
  %call.result = alloca %Value, align 8
  %d = getelementptr inbounds %Value, ptr %call.result, i32 0, i32 1
  call void @helper(ptr %d)
  store volatile i64 0, ptr %d, align 8
  ret void
}
)"},
    {"another slot handed to a call", "(i) f: %x is handed to @helper", R"(
define void @f() {
entry:
  %x = alloca %Value, align 8
  call void @helper(ptr %x)
  ret void
}
)"},
    {"another slot handed to a call through a select",
     "(i) f: %x is handed to @helper", R"(
define void @f(i1 %c) {
entry:
  %x = alloca %Value, align 8
  %y = alloca %Value, align 8
  %s = select i1 %c, ptr %x, ptr %y
  call void @helper(ptr %s)
  ret void
}
)"},
    {"another slot's address stored", "(i) f: %x has its address stored", R"(
define void @f(ptr %out) {
entry:
  %x = alloca %Value, align 8
  store ptr %x, ptr %out, align 8
  ret void
}
)"},
    {"another slot turned into an integer",
     "(i) f: %x is turned into an integer", R"(
define void @f() {
entry:
  %x = alloca %Value, align 8
  %i = ptrtoint ptr %x to i64
  ret void
}
)"},
    {"a slot the optimizer kept",
     "(i) f: %x is still in memory after the optimizer", R"(
define void @f(%Value %v) {
entry:
  %x = alloca %Value, align 8
  store volatile %Value %v, ptr %x, align 8
  ret void
}
)",
     true},
    {"the slots' pieces and an inlined callee's, after the optimizer", nullptr,
     R"(
define void @f(%Value %v) {
entry:
  %call.area.sroa.0 = alloca %Value, align 8
  %call.result.i = alloca %Value, align 8
  store volatile %Value %v, ptr %call.area.sroa.0, align 8
  store volatile %Value %v, ptr %call.result.i, align 8
  ret void
}
)",
     true},
    {"a slot realigned past the stack's alignment",
     "(i) f: %call.area is aligned to 64 bytes, past the stack's 16", R"(
define void @f() {
entry:
  %call.area = alloca [4 x %Value], align 64
  store volatile <8 x i64> zeroinitializer, ptr %call.area, align 64
  ret void
}
)",
     true},
    {"a function past the size cut, which the optimizer skips", nullptr, R"(
define void @f(%Value %v) #0 {
entry:
  %x = alloca %Value, align 8
  store volatile %Value %v, ptr %x, align 8
  ret void
}
attributes #0 = { noinline optnone }
)",
     true},
};

int failures = 0;

void fail(const Case& c, const std::string& why) {
  std::fprintf(stderr, "jit_call_area_rule_test FAIL: %s: %s\n", c.name,
               why.c_str());
  failures++;
}

}  // namespace

int main() {
  for (const auto& c : kCases) {
    llvm::LLVMContext ctx;
    llvm::SMDiagnostic diag;
    auto mod = llvm::parseAssemblyString(std::string(kDecls) + c.ir, diag, ctx);
    if (!mod) {
      std::string msg;
      llvm::raw_string_ostream os(msg);
      diag.print("case", os);
      fail(c, "the case's IR does not parse: " + msg);
      continue;
    }
    auto& f = *mod->getFunction("f");
    auto got = c.optimized ? culebra::vm::call_area::survivors(f)
                           : culebra::vm::call_area::breaches(f);
    std::string all;
    for (const auto& line : got) all += "\n  " + line;
    if (!c.want) {
      if (!got.empty()) fail(c, "a clean function was reported:" + all);
      continue;
    }
    bool found = false;
    for (const auto& line : got) found |= line.find(c.want) != std::string::npos;
    if (!found)
      fail(c, std::string("no breach says \"") + c.want + "\"; got:" +
                  (all.empty() ? std::string(" none") : all));
  }
  if (failures) return 1;
  std::printf("jit_call_area_rule_test OK (%zu cases)\n",
              sizeof(kCases) / sizeof(kCases[0]));
  return 0;
}
