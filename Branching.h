#ifndef RIST_BRANCHING_H
#define RIST_BRANCHING_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/IRBuilder.h"
#include <cstdint>

namespace llvm {
class Loop;
}

namespace rist {
struct PointLoop;

// A proved point site's traversal, continuation fields and maximum live depth.
struct BranchingPlan {
  llvm::CallInst *Left = nullptr;
  llvm::CallInst *Right = nullptr;
  llvm::ReturnInst *Return = nullptr;
  llvm::StructType *Frame = nullptr;
  llvm::DenseMap<llvm::Value *, unsigned> Slots;
  uint64_t Depth = 0;
};

llvm::StringRef planBranching(llvm::CallBase &Site, llvm::ArrayRef<llvm::CallBase *> SelfCalls,
                              llvm::Loop &L, PointLoop &Point, BranchingPlan &Plan);
llvm::Function *makeBranchStep(const BranchingPlan &Plan);
void beginFrame(llvm::IRBuilder<> &B, llvm::Value *Frame, llvm::Value *Node, llvm::Value *Seed);
llvm::Value *loadFrameResult(llvm::IRBuilder<> &B, llvm::Value *RootFrame);
} // namespace rist

#endif
