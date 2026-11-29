#include "PointLoop.h"
#include "Traversal.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include <algorithm>

using namespace llvm;

namespace rist {

static bool branchesTo(BasicBlock *From, BasicBlock *To) {
  auto *Br = dyn_cast<BranchInst>(From->getTerminator());
  return Br && Br->isUnconditional() && Br->getSuccessor(0) == To;
}

static BinaryOperator *wrappingOp(Value *V, unsigned Opcode) {
  auto *Op = dyn_cast<BinaryOperator>(V);
  if (!Op || Op->getOpcode() != Opcode || Op->hasNoSignedWrap() ||
      Op->hasNoUnsignedWrap())
    return nullptr;
  return Op;
}

// Return the greatest count possible on any execution. The clamp consumes
// one frozen request for both its comparison and its selected value.
static ConstantInt *prefixCap(Value *Bound, BasicBlock *Entry) {
  if (Entry->size() == 1)
    return dyn_cast<ConstantInt>(Bound);
  auto *Min = dyn_cast<SelectInst>(Bound);
  if (Entry->size() != 4 || !Min || Min->getParent() != Entry)
    return nullptr;
  auto *Request = dyn_cast<FreezeInst>(Min->getTrueValue());
  auto *Fits = dyn_cast<ICmpInst>(Min->getCondition());
  if (!Request || Request->getParent() != Entry || !isa<Argument>(Request->getOperand(0)) ||
      !Fits || Fits->getParent() != Entry || Fits->getPredicate() != ICmpInst::ICMP_ULT ||
      Fits->getOperand(0) != Request || Fits->getOperand(1) != Min->getFalseValue())
    return nullptr;
  return dyn_cast<ConstantInt>(Min->getFalseValue());
}

StringRef matchPointLoop(CallBase &Site, Loop &L, PointLoop &P) {
  Function &F = *Site.getFunction();
  P.Entry = &F.getEntryBlock();
  P.Header = L.getHeader();
  P.Body = Site.getParent();
  BasicBlock *ExitBlock = L.getExitBlock();
  if (F.size() != 4 || L.getNumBlocks() != 2 || L.getLoopPreheader() != P.Entry ||
      L.getLoopLatch() != P.Body || P.Body == P.Header || !ExitBlock ||
      !branchesTo(P.Entry, P.Header) || !branchesTo(P.Body, P.Header))
    return "expected entry, point header, call body and return blocks";
  if (F.isVarArg() || !simpleFunctionABI(F) || F.getAddressSpace() != 0)
    return "unsupported point function ABI or metadata";
  for (BasicBlock &Block : F) {
    if (Block.hasAddressTaken())
      return "address-taken point loop block";
    for (Instruction &I : Block)
      if (I.hasMetadata())
        return "unsupported point loop metadata";
  }

  auto *Br = dyn_cast<BranchInst>(P.Header->getTerminator());
  if (!Br || !Br->isConditional() || Br->getSuccessor(0) != P.Body ||
      Br->getSuccessor(1) != ExitBlock || P.Header->size() != 4)
    return "expected two header PHIs and an unsigned prefix test";
  auto *Test = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Test || Test->getParent() != P.Header || Test->getPredicate() != ICmpInst::ICMP_ULT)
    return "expected index < count (unsigned)";
  auto *Index = dyn_cast<PHINode>(Test->getOperand(0));
  if (!Index || Index->getParent() != P.Header || !Index->getType()->isIntegerTy(32))
    return "expected i32 induction variable";
  P.Bound = Test->getOperand(1);
  auto *First = dyn_cast<ConstantInt>(Index->getIncomingValueForBlock(P.Entry));
  auto *Inc = wrappingOp(Index->getIncomingValueForBlock(P.Body), Instruction::Add);
  if (!First || !First->isZero() || !Inc || Inc->getParent() != P.Body ||
      Inc->getOperand(0) != Index || Inc->getOperand(1) != ConstantInt::get(Index->getType(), 1))
    return "expected points in increasing unit-stride order starting at zero";

  P.Exit = dyn_cast<ReturnInst>(ExitBlock->getTerminator());
  if (!P.Exit || ExitBlock->size() != 1 || !F.getReturnType()->isIntegerTy(32))
    return "expected return of the i32 fold";
  auto *Fold = dyn_cast<PHINode>(P.Exit->getReturnValue());
  if (!Fold || Fold == Index || Fold->getParent() != P.Header)
    return "expected independent loop-carried fold";
  P.InitialFold = dyn_cast<ConstantInt>(Fold->getIncomingValueForBlock(P.Entry));
  auto *Sum = wrappingOp(Fold->getIncomingValueForBlock(P.Body), Instruction::Add);
  if (!P.InitialFold || !Sum || Sum->getParent() != P.Body || Sum->getOperand(1) != &Site)
    return "expected fold update ending in add of the traversal result";
  auto *Product = wrappingOp(Sum->getOperand(0), Instruction::Mul);
  P.Factor = Product ? dyn_cast<ConstantInt>(Product->getOperand(1)) : nullptr;
  if (!P.Factor || Product->getParent() != P.Body || Product->getOperand(0) != Fold)
    return "expected fold multiplied by a constant";

  P.Seed = dyn_cast<ConstantInt>(Site.getArgOperand(1));
  P.RootLoad = dyn_cast<LoadInst>(Site.getArgOperand(0));
  if (!P.Seed || !P.RootLoad || !P.RootLoad->isSimple() || P.RootLoad->getParent() != P.Body)
    return "expected ordinary root load and independent constant seed";
  auto *Slot = dyn_cast<GetElementPtrInst>(P.RootLoad->getPointerOperand());
  if (!Slot || Slot->getParent() != P.Body || Slot->getNumIndices() != 2 ||
      Slot->getOperand(2) != Index)
    return "expected direct table access at the point index";
  auto *Zero = dyn_cast<ConstantInt>(Slot->getOperand(1));
  P.Roots = dyn_cast<GlobalVariable>(Slot->getPointerOperand());
  if (!Zero || !Zero->isZero() || !P.Roots || !isa<ArrayType>(P.Roots->getValueType()))
    return "expected a global root array";
  // All seven distinct instructions and their operands are now accounted for:
  // slot, load, call, product, sum, increment and branch.
  if (P.Body->size() != 7)
    return "unaccounted instruction or effect in point body";
  return {};
}

bool localObject(const GlobalVariable &G) {
  return G.hasLocalLinkage() && G.hasDefinitiveInitializer() &&
         G.getAddressSpace() == 0 && !G.isThreadLocal() && !G.hasSection() &&
         !G.hasComdat() && !G.hasMetadata();
}

unsigned objectAlignment(const GlobalVariable &G, const DataLayout &DL) {
  return G.getAlignment() ? G.getAlignment() : DL.getABITypeAlignment(G.getValueType());
}

static unsigned loadAlignment(const LoadInst &I, const DataLayout &DL) {
  return I.getAlignment() ? I.getAlignment() : DL.getABITypeAlignment(I.getType());
}

// The matchers establish a direct, constant-index field address and a simple load.
StringRef checkFieldRead(const LoadInst &Read, const DataLayout &DL, StructType *Node,
                         unsigned &RequiredAlignment) {
  auto *Field = cast<GetElementPtrInst>(Read.getPointerOperand());
  unsigned Index = cast<ConstantInt>(Field->getOperand(2))->getZExtValue();
  if (Field->getSourceElementType() != Node || Index >= Node->getNumElements() ||
      Read.getType() != Node->getElementType(Index))
    return "expected a load of the selected node field type";
  unsigned Align = loadAlignment(Read, DL);
  if (DL.getStructLayout(Node)->getElementOffset(Index) % Align != 0)
    return "node field offset does not prove load alignment";
  RequiredAlignment = std::max(RequiredAlignment, Align);
  return {};
}

StringRef checkWrappingArithmetic(BinaryOperator &Op) {
  unsigned Code = Op.getOpcode();
  if (!Op.getType()->isIntegerTy(32) ||
      (Code != Instruction::Add && Code != Instruction::Sub && Code != Instruction::Mul) ||
      !wrappingOp(&Op, Code))
    return "expected unflagged wrapping i32 add, sub or mul in traversal";
  for (Value *V : Op.operands())
    if (isa<Constant>(V) && !isa<ConstantInt>(V))
      return "undefined or nonliteral traversal arithmetic operand";
  return {};
}

static StringRef checkStepInputs(CallBase &Self, const DataLayout &DL, StructType *Node,
                                 unsigned &NodeAlignment) {
  for (Instruction &I : *Self.getParent()) {
    if (auto *Read = dyn_cast<LoadInst>(&I)) {
      StringRef Reason = checkFieldRead(*Read, DL, Node, NodeAlignment);
      if (!Reason.empty())
        return Reason;
    }
    if (auto *Op = dyn_cast<BinaryOperator>(&I)) {
      StringRef Reason = checkWrappingArithmetic(*Op);
      if (!Reason.empty())
        return Reason;
    }
  }
  return {};
}

StringRef proveRootTable(const PointLoop &P, unsigned &Count) {
  const Module &M = *P.Roots->getParent();
  const DataLayout &DL = M.getDataLayout();
  if (M.getDataLayoutStr().empty() || DL.getPointerSizeInBits(0) != 64 ||
      DL.getIndexSizeInBits(0) != 64 || DL.getAllocaAddrSpace() != 0 ||
      DL.getProgramAddressSpace() != 0 || DL.isNonIntegralAddressSpace(0))
    return "expected explicit 64-bit integral address-space-zero layout";
  if (!P.Roots->isConstant() || !localObject(*P.Roots))
    return "root table is not a defined immutable local object";
  auto *Table = cast<ArrayType>(P.Roots->getValueType());
  Type *Ptr = P.RootLoad->getType();
  if (Table->getElementType() != Ptr || !Ptr->isPointerTy() || Ptr->getPointerAddressSpace() != 0)
    return "expected a root array of address-space-zero node pointers";
  auto *Cap = prefixCap(P.Bound, P.Entry);
  if (!Cap || Cap->getZExtValue() > Table->getNumElements() ||
      Table->getNumElements() > INT32_MAX || DL.getTypeAllocSize(Ptr).getFixedSize() != 8)
    return "prefix bound is not proved within the root array";
  Count = Cap->getZExtValue();
  unsigned RootAlign = loadAlignment(*P.RootLoad, DL);
  if ((Count && objectAlignment(*P.Roots, DL) < RootAlign) ||
      (Count > 1 && 8 % RootAlign != 0))
    return "root slot alignment is not proved";
  return {};
}

StringRef proveRoots(const PointLoop &P, unsigned ChildCount, ArrayRef<CallBase *> Walks,
                     uint64_t &MaxDepth, const LoadInst *BudgetLoad) {
  if (llvm::any_of(Walks, [](CallBase *Self) { return Self->getFunction()->getAddressSpace() != 0; }))
    return "expected explicit 64-bit integral address-space-zero layout";
  unsigned Count;
  StringRef Reason = proveRootTable(P, Count);
  if (!Reason.empty())
    return Reason;
  const DataLayout &DL = P.Roots->getParent()->getDataLayout();
  Type *Ptr = P.RootLoad->getType();
  auto *Node = dyn_cast<StructType>(Ptr->getPointerElementType());
  if (!Node || Node->isOpaque() || Node->isPacked() || Node->getNumElements() != 1 + ChildCount ||
      !Node->getElementType(0)->isIntegerTy(32) || Node->getElementType(1) != Ptr ||
      (ChildCount == 2 && Node->getElementType(2) != Ptr))
    return ChildCount == 1 ? "expected a root array of pointers to {i32, node*}"
                           : "expected a root array of pointers to {i32, node*, node*}";
  unsigned NodeAlign = 1;
  for (CallBase *Self : Walks) {
    StringRef Reason = checkStepInputs(*Self, DL, Node, NodeAlign);
    if (!Reason.empty())
      return Reason;
  }
  unsigned BudgetAlign = 1;
  if (BudgetLoad) {
    StringRef Reason = checkFieldRead(*BudgetLoad, DL, Node, BudgetAlign);
    if (!Reason.empty())
      return Reason;
  }

  MaxDepth = 1;
  Constant *TableInit = P.Roots->getInitializer();
  if (isa<ConstantAggregateZero>(TableInit))
    return {};

  // Zero marks an active DFS ancestor. Publish its height only after every
  // child has finished. An explicit worklist also handles deep input graphs.
  DenseMap<GlobalVariable *, uint64_t> Heights;
  struct Visit {
    Constant *Link;
    bool Leaving;
  };
  SmallVector<Visit, 32> Work;
  auto height = [&](Constant *Link) -> uint64_t {
    return isa<ConstantPointerNull>(Link) ? 1 : Heights.lookup(cast<GlobalVariable>(Link));
  };
  for (unsigned I = 0; I < Count; ++I) {
    Constant *Root = TableInit->getAggregateElement(I);
    Work.push_back({Root, false});
    while (!Work.empty()) {
      Visit V = Work.pop_back_val();
      if (isa_and_nonnull<ConstantPointerNull>(V.Link))
        continue;
      auto *G = dyn_cast_or_null<GlobalVariable>(V.Link);
      if (!G || G->getValueType() != Node || !G->isConstant() || !localObject(*G))
        return "root or child is not null or a defined immutable node";
      Constant *Init = G->getInitializer();
      if (V.Leaving) {
        uint64_t Longest = 1;
        for (unsigned Field = 1; Field <= ChildCount; ++Field)
          Longest = std::max(Longest, height(Init->getAggregateElement(Field)));
        Heights[G] = 1 + Longest;
        continue;
      }
      auto Insert = Heights.try_emplace(G, 0);
      if (!Insert.second) {
        if (!Insert.first->second)
          return ChildCount == 1 ? "cycle in reachable node chain" : "cycle in reachable node graph";
        continue;
      }
      if (objectAlignment(*G, DL) < NodeAlign)
        return "node object alignment is not proved";
      if (!isa_and_nonnull<ConstantInt>(Init->getAggregateElement(0u)))
        return "node payload is not a defined integer literal";
      Work.push_back({G, true});
      for (unsigned Field = ChildCount; Field != 0; --Field)
        Work.push_back({Init->getAggregateElement(Field), false});
    }
    // A later table element may be a suffix already proved as a child.
    if (BudgetLoad && !isa<ConstantPointerNull>(Root) &&
        objectAlignment(*cast<GlobalVariable>(Root), DL) < BudgetAlign)
      return "root payload load alignment is not proved";
    MaxDepth = std::max(MaxDepth, height(Root));
  }
  return {};
}

} // namespace rist
