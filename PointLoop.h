#ifndef RIST_POINT_LOOP_H
#define RIST_POINT_LOOP_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>

namespace llvm {
class BasicBlock;
class BinaryOperator;
class CallBase;
class ConstantInt;
class DataLayout;
class GlobalVariable;
class LoadInst;
class Loop;
class ReturnInst;
class StructType;
class Value;
}

namespace rist {
constexpr unsigned TileSize = 3;
// IR references survive the legacy pass manager's per-function LoopInfo.
struct PointLoop {
  llvm::BasicBlock *Entry;
  llvm::BasicBlock *Header;
  llvm::BasicBlock *Body;
  llvm::ReturnInst *Exit;
  llvm::Value *Bound;
  llvm::GlobalVariable *Roots;
  llvm::LoadInst *RootLoad;
  llvm::ConstantInt *Seed;
  llvm::ConstantInt *InitialFold;
  llvm::ConstantInt *Factor;
};

llvm::StringRef matchPointLoop(llvm::CallBase &Site, llvm::Loop &L, PointLoop &P);
// Prove the common layout, immutable table, prefix bound and load alignment.
llvm::StringRef proveRootTable(const PointLoop &P, unsigned &Count);
bool localObject(const llvm::GlobalVariable &G);
unsigned objectAlignment(const llvm::GlobalVariable &G, const llvm::DataLayout &DL);
llvm::StringRef checkFieldRead(const llvm::LoadInst &Read, const llvm::DataLayout &DL,
                               llvm::StructType *Node, unsigned &RequiredAlignment);
llvm::StringRef checkWrappingArithmetic(llvm::BinaryOperator &Op);
// Each matched body walks the same graph. Check every body's reads before
// visiting the shared roots. An optional budget load reads only those roots.
// Depth includes the frame for a null link.
llvm::StringRef proveRoots(const PointLoop &P, unsigned ChildCount,
                           llvm::ArrayRef<llvm::CallBase *> Walks, uint64_t &MaxDepth,
                           const llvm::LoadInst *BudgetLoad = nullptr);
} // namespace rist

#endif
