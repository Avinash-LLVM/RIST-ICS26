#ifndef RIST_PHASES_H
#define RIST_PHASES_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

namespace llvm {
class CallBase;
class LoadInst;
}

namespace rist {
struct PhasePlan {
  llvm::SmallVector<llvm::CallBase *, 2> Walks; // Direct self-call of each one-child phase.
  llvm::LoadInst *BudgetLoad = nullptr;         // Present only for a matched re-entry cycle.
};

llvm::StringRef planPhases(llvm::CallBase &Site, llvm::ArrayRef<llvm::CallBase *> SelfCalls,
                           PhasePlan &Plan);
} // namespace rist

#endif
