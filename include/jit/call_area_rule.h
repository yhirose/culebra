#pragma once

// The call area's rule (docs/internals/memory.md §6.2), read off the IR of
// one lowered function and nothing else.
//
// A compiled frame hands a call its Values in memory, through one area per
// function (`call.area`), and gets a result back through one slot
// (`call.result`). The stack scan reads that memory for as long as the frame
// lives, so each call's window clears what it put there once the call is
// over, on both its edges (JIT::with_call_area, JIT::settle_call_area). The
// rule below says that of a function, and derives all it needs from the
// function's IR: which stores fill the area, which call a fill is for, which
// words a pad must clear. It shares no bookkeeping with the emitter, so a
// slip in what the emitter records cannot hide from it.
//
// Split out of jit.h, as jit/baked_address.h is, so a hand-written function
// can test it (tests/jit_call_area_rule_test.cc): each way of breaking the
// rule is a function there that must be reported.

#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/PtrUseVisitor.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>

#include <cstdint>
#include <format>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace culebra::vm::call_area {

// The two slots' names. The rule finds them by name, as the check after the
// optimizer must (the pieces SROA leaves of a slot keep it as a prefix).
inline constexpr llvm::StringLiteral kArea = "call.area";
inline constexpr llvm::StringLiteral kResult = "call.result";

namespace detail {

// Bytes [from, to) of a slot.
struct Bytes {
  int64_t from = 0, to = 0;
};

// What the uses of one alloca are: its stores with the bytes each writes, the
// calls it is handed to with the words at which, and the uses the rule does
// not allow, each said in words.
struct Uses {
  llvm::MapVector<llvm::StoreInst*, Bytes> stores;
  llvm::MapVector<llvm::CallBase*, std::set<int64_t>> calls;
  std::vector<std::string> bad;
};

inline std::string callee_name(const llvm::CallBase& cb) {
  auto* f = cb.getCalledFunction();
  return f ? "@" + f->getName().str() : std::string("an indirect callee");
}

// LLVM's use walker (the one SROA builds its slices with) follows an address
// through every GEP and cast and keeps its constant offset. The base passes
// over what it has no hook for (an unforeseen instruction, a memory
// intrinsic, a lifetime marker) in silence, and for the address stored,
// turned into an integer or handed to a call it only notes an escape and goes
// on. Every one of those hooks is taken over here, so a use the rule did not
// foresee is reported instead of missed. The walk never stops early: one run
// lists every breach.
//
// "Every one" is as of LLVM 23.1.5's PtrUseVisitor (misc/prebuilt_llvm.env;
// 23.1.3's is the same), the version the hooks below were compared with. A
// hook a later LLVM adds that only notes an escape would pass in silence.
// No one place sees an LLVM upgrade (that file pins only the macOS build's;
// CI's Linux and Windows jobs take their package manager's), so this is the
// note: on a new LLVM, compare the walker's hooks with the ones below.
class SlotUses : public llvm::PtrUseVisitor<SlotUses> {
  friend class llvm::PtrUseVisitor<SlotUses>;
  friend class llvm::InstVisitor<SlotUses>;
  using Base = llvm::PtrUseVisitor<SlotUses>;

 public:
  // `escapes`: for an alloca other than the two slots. The lowering reads
  // and writes those as it likes; only the address leaving the frame's sight
  // is reported (rule (i)), and it is followed through a phi or a select.
  SlotUses(const llvm::DataLayout& dl, uint64_t size, bool escapes)
      : Base(dl), size_(size), escapes_(escapes) {}

  Uses run(llvm::AllocaInst& slot) {
    visitPtr(slot);
    return std::move(uses_);
  }

 private:
  void bad(const llvm::Instruction& i, std::string why) {
    uses_.bad.push_back(std::format("{} (by {})", why, i.getOpcodeName()));
  }

  // The bytes [offset, offset + n) of the use, when its offset is known and
  // they lie inside the slot; a breach otherwise.
  std::optional<Bytes> at(const llvm::Instruction& i, uint64_t n) {
    if (!IsOffsetKnown) {
      bad(i, "is reached at an offset that is not a constant");
      return std::nullopt;
    }
    int64_t from = Offset.getSExtValue();
    int64_t to = from + static_cast<int64_t>(n);
    if (from < 0 || to > static_cast<int64_t>(size_)) {
      bad(i, std::format("is reached at bytes {} to {}, outside its {}", from,
                         to, size_));
      return std::nullopt;
    }
    return Bytes{from, to};
  }

  void visitLoadInst(llvm::LoadInst& li) {
    if (!escapes_) at(li, DL.getTypeStoreSize(li.getType()).getFixedValue());
  }
  void visitStoreInst(llvm::StoreInst& si) {
    if (si.getValueOperand() == U->get())
      return bad(si, "has its address stored");
    if (escapes_) return;
    auto n = DL.getTypeStoreSize(si.getValueOperand()->getType());
    if (auto b = at(si, n.getFixedValue())) uses_.stores[&si] = *b;
  }
  void visitCallBase(llvm::CallBase& cb) {
    if (cb.isCallee(U)) return bad(cb, "is called");
    if (cb.isBundleOperand(U)) return bad(cb, "is an operand bundle's");
    if (escapes_) return bad(cb, "is handed to " + callee_name(cb));
    auto b = at(cb, 1);
    if (!b) return;
    if (b->from % 8)
      return bad(cb, std::format("is handed to {} at byte {}, inside a word",
                                 callee_name(cb), b->from));
    uses_.calls[&cb].insert(b->from / 8);
  }
  void visitMemIntrinsic(llvm::MemIntrinsic& mi) {
    bad(mi, "is used by " + callee_name(mi));
  }
  void visitIntrinsicInst(llvm::IntrinsicInst& ii) {
    bad(ii, "is used by " + callee_name(ii));
  }
  void visitPtrToIntInst(llvm::PtrToIntInst& i) {
    bad(i, "is turned into an integer");
  }
  void visitICmpInst(llvm::ICmpInst& i) {
    if (!escapes_) bad(i, "is compared");
  }
  void visitPHINode(llvm::PHINode& phi) { merged(phi); }
  void visitSelectInst(llvm::SelectInst& sel) { merged(sel); }
  void visitInstruction(llvm::Instruction& i) {
    bad(i, "is used in a way the rule does not know");
  }

  // A phi or select: past it the offset is not known. A breach for a slot,
  // whose words the rule must know; another alloca's address is followed on,
  // since where it goes is what (i) asks.
  void merged(llvm::Instruction& i) {
    if (!escapes_) return bad(i, "is merged with another address");
    IsOffsetKnown = false;
    Offset = llvm::APInt();
    enqueueUsers(i);
  }

  uint64_t size_;
  bool escapes_;
  Uses uses_;
};

inline std::string show(const std::set<int64_t>& w) {
  std::string s;
  for (auto k : w) s += (s.empty() ? "" : ", ") + std::to_string(k);
  return s;
}

// The 8-byte words a store writes whole, and those it writes any byte of.
inline std::set<int64_t> whole_words(Bytes b) {
  std::set<int64_t> w;
  for (int64_t k = (b.from + 7) / 8; k * 8 + 8 <= b.to; ++k) w.insert(k);
  return w;
}
inline std::set<int64_t> touched_words(Bytes b) {
  std::set<int64_t> w;
  for (int64_t k = b.from / 8; k * 8 < b.to; ++k) w.insert(k);
  return w;
}

// A call the rule counts: any call or invoke but an intrinsic's.
inline bool is_call(const llvm::Instruction& i) {
  return llvm::isa<llvm::CallBase>(i) && !llvm::isa<llvm::IntrinsicInst>(i);
}

inline bool stores_nil(const llvm::StoreInst& st) {
  auto* k = llvm::dyn_cast<llvm::Constant>(st.getValueOperand());
  return k && k->isNullValue();
}

}  // namespace detail

// The breaches of the call area's rule in `fn`, a line each:
//  (i)   no alloca but the call area and the result slot has its address
//        handed to a call, stored, turned into an integer or used in a way
//        the rule does not know;
//  (ii)  every store into the area belongs to a window: the first call after
//        it in its block takes the area. The call is handed only words its
//        window filled, and the words its window filled are cleared after it,
//        before any other call on the normal edge, and first thing at its
//        unwind destination. Only a callee writes the result slot, and every
//        call handed it is followed the same way by the clear of the whole
//        slot. A slot is reached at constant offsets inside it, by loads,
//        stores and calls alone;
//  (iii) a clear is a volatile store of nil.
// One call per window: a window's fill, call and normal-edge clear sit in one
// block (an invoke's clear in its normal destination), so no two windows of a
// function overlap, and a call between a fill and its window's call breaks
// (ii).
inline std::vector<std::string> breaches(llvm::Function& fn) {
  using namespace llvm;
  using namespace detail;
  const DataLayout& dl = fn.getParent()->getDataLayout();
  const std::string name = fn.getName().str();
  std::vector<std::string> out;

  struct Slot {
    AllocaInst* al = nullptr;
    Uses uses;
  };
  Slot area, result;
  std::vector<AllocaInst*> others;
  for (auto& bb : fn)
    for (auto& i : bb)
      if (auto* al = dyn_cast<AllocaInst>(&i)) {
        if (al->getName() == kArea)
          area.al = al;
        else if (al->getName() == kResult)
          result.al = al;
        else
          others.push_back(al);
      }
  auto size_of = [&](const AllocaInst* al) -> uint64_t {
    auto s = al->getAllocationSize(dl);
    return s ? s->getFixedValue() : 0;
  };
  auto slot_name = [](const AllocaInst* al) {
    return al->hasName() ? "%" + al->getName().str()
                         : std::string("an unnamed slot");
  };

  for (auto* al : others)
    for (auto& why : SlotUses(dl, size_of(al), /*escapes=*/true).run(*al).bad)
      out.push_back(std::format("(i) {}: {} {}", name, slot_name(al), why));
  for (auto* s : {&area, &result}) {
    if (!s->al) continue;
    s->uses = SlotUses(dl, size_of(s->al), /*escapes=*/false).run(*s->al);
    for (auto& why : s->uses.bad)
      out.push_back(std::format("(ii) {}: {} {}", name, slot_name(s->al), why));
  }

  // The bytes `i` stores into `s`, if it is one of its stores.
  auto store_into = [](const Slot& s, Instruction& i) -> const Bytes* {
    auto* st = dyn_cast<StoreInst>(&i);
    if (!st || !s.al) return nullptr;
    auto it = s.uses.stores.find(st);
    return it == s.uses.stores.end() ? nullptr : &it->second;
  };
  auto clears_a_slot = [&](Instruction& i) {
    auto* st = dyn_cast<StoreInst>(&i);
    return st && st->isVolatile() && stores_nil(*st) &&
           (store_into(area, i) || store_into(result, i));
  };

  // The words of `s` stored nil whole from `it` on, by volatile stores and by
  // plain ones: up to the next call, or with `first`, up to the first
  // instruction that is neither a GEP nor a slot's clear. `stop` is where the
  // scan ended (null at the end of the block).
  struct Cleared {
    std::set<int64_t> by_volatile, by_plain;
    Instruction* stop = nullptr;
  };
  auto cleared = [&](const Slot& s, BasicBlock::iterator it,
                     BasicBlock::iterator end, bool first) {
    Cleared c;
    for (; it != end; ++it) {
      if (is_call(*it)) {
        c.stop = &*it;
        break;
      }
      if (auto* b = store_into(s, *it)) {
        auto& st = cast<StoreInst>(*it);
        if (stores_nil(st)) {
          auto w = whole_words(*b);
          (st.isVolatile() ? c.by_volatile : c.by_plain).insert(w.begin(),
                                                                w.end());
          continue;
        }
      }
      if (it->isTerminator() ||
          (first && !isa<GetElementPtrInst>(*it) && !clears_a_slot(*it))) {
        c.stop = &*it;
        break;
      }
    }
    return c;
  };
  auto require = [&](CallBase& cb, const Slot& s, const std::set<int64_t>& want,
                     BasicBlock::iterator it, BasicBlock::iterator end,
                     bool first, const char* edge) {
    Cleared c = cleared(s, it, end, first);
    std::set<int64_t> missing, plain;
    for (auto w : want)
      if (!c.by_volatile.count(w))
        (c.by_plain.count(w) ? plain : missing).insert(w);
    if (!missing.empty())
      out.push_back(std::format(
          "(ii) {}: the call to {}{} leaves words {} of {} set on its {} edge",
          name, callee_name(cb),
          c.stop && isa<UnreachableInst>(c.stop) ? ", followed by unreachable,"
                                                 : "",
          show(missing), slot_name(s.al), edge));
    if (!plain.empty())
      out.push_back(std::format(
          "(iii) {}: words {} of {} are cleared after the call to {} on its {} "
          "edge by a store that is not volatile",
          name, show(plain), slot_name(s.al), callee_name(cb), edge));
  };
  auto both_edges = [&](CallBase& cb, const Slot& s,
                        const std::set<int64_t>& want) {
    if (want.empty()) return;
    if (auto* inv = dyn_cast<InvokeInst>(&cb)) {
      auto* next = inv->getNormalDest();
      require(cb, s, want, next->getFirstInsertionPt(), next->end(), false,
              "normal");
      auto* pad = inv->getUnwindDest();
      require(cb, s, want, pad->getFirstInsertionPt(), pad->end(), true,
              "unwind");
    } else {
      require(cb, s, want, std::next(cb.getIterator()), cb.getParent()->end(),
              false, "normal");
    }
  };

  for (auto* s : {&area, &result})
    for (auto& [st, b] : s->uses.stores)
      if (st->isVolatile() && !stores_nil(*st))
        out.push_back(std::format(
            "(iii) {}: a volatile store into {} stores something but nil", name,
            slot_name(s->al)));

  if (area.al) {
    // Each fill's window is the first call after it in its block.
    MapVector<CallBase*, std::set<int64_t>> filled;
    for (auto& [st, b] : area.uses.stores) {
      if (st->isVolatile()) continue;  // a clear
      CallBase* call = nullptr;
      for (auto it = std::next(st->getIterator()); it != st->getParent()->end();
           ++it)
        if (is_call(*it)) {
          call = cast<CallBase>(&*it);
          break;
        }
      auto words = touched_words(b);
      if (!call)
        out.push_back(std::format(
            "(ii) {}: a fill of words {} of {} is followed by no call in its "
            "block",
            name, show(words), slot_name(area.al)));
      else if (!area.uses.calls.count(call))
        out.push_back(std::format(
            "(ii) {}: a fill of words {} of {} is followed by the call to {}, "
            "which does not take it",
            name, show(words), slot_name(area.al), callee_name(*call)));
      else
        filled[call].insert(words.begin(), words.end());
    }
    for (auto& [cb, handed] : area.uses.calls) {
      auto& want = filled[cb];
      std::set<int64_t> unfilled;
      for (auto w : handed)
        if (!want.count(w)) unfilled.insert(w);
      if (!unfilled.empty())
        out.push_back(std::format(
            "(ii) {}: the call to {} is handed words {} of {}, which its "
            "window did not fill",
            name, callee_name(*cb), show(unfilled), slot_name(area.al)));
      both_edges(*cb, area, want);
    }
  }
  if (result.al) {
    for (auto& [st, b] : result.uses.stores)
      if (!st->isVolatile())
        out.push_back(std::format(
            "(ii) {}: the frame stores into {}, which only a callee writes",
            name, slot_name(result.al)));
    const std::set<int64_t> whole{0, 1};
    for (auto& [cb, handed] : result.uses.calls) both_edges(*cb, result, whole);
  }
  return out;
}

// (i) as the optimizer leaves it, a line for each alloca it kept in `fn`
// but the two slots: where the optimizer ran (not on a function marked
// `optnone`, which a function past the size cut is), every other stack slot
// is promoted to registers, so none is memory that keeps a dropped value for
// the scan. The pieces the optimizer splits a slot into, and an inlined
// callee's slots, keep the slot's name as a prefix. What breaches() says of
// the lowered IR is a model of what the optimizer will promote; this is the
// outcome itself, and it is what turns red when an LLVM stops promoting
// something. The slots themselves stay at most 16-aligned: a clear is one
// vector store, which an optimizer may take as reason to align the slot to
// the whole store, and past the stack's 16 every frame would realign.
// Whether the optimizer ran over `fn`: what survivors() reads, and what the
// lowering counts as checked after it.
inline bool optimized(const llvm::Function& fn) {
  return !fn.isDeclaration() &&
         !fn.hasFnAttribute(llvm::Attribute::OptimizeNone);
}

inline std::vector<std::string> survivors(llvm::Function& fn) {
  using namespace llvm;
  std::vector<std::string> out;
  if (!optimized(fn)) return out;
  for (auto& bb : fn)
    for (auto& i : bb)
      if (auto* al = dyn_cast<AllocaInst>(&i)) {
        StringRef n = al->getName();
        if (n.starts_with(kArea) || n.starts_with(kResult)) {
          if (al->getAlign().value() > 16)
            out.push_back(std::format(
                "(i) {}: %{} is aligned to {} bytes, past the stack's 16",
                fn.getName().str(), n.str(), al->getAlign().value()));
          continue;
        }
        out.push_back(std::format(
            "(i) {}: %{} is still in memory after the optimizer",
            fn.getName().str(), n.empty() ? "<unnamed>" : n.str()));
      }
  return out;
}

}  // namespace culebra::vm::call_area
