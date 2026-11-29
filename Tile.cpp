#include "Branching.h"
#include "Phases.h"
#include "PointLoop.h"
#include "Skew.h"
#include "Traversal.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include <algorithm>

using namespace llvm;

namespace {

using rist::TileSize;
enum BranchLaneField : unsigned { LaneDepth, LaneFrames };

struct TilePlan {
  rist::PointLoop Point{};
  rist::PhasePlan Phases;
  rist::BranchingPlan Branch;
  StructType *BranchLane = nullptr;
  CallBase *SkewWalk = nullptr;
};

StructType *checkedBranchLane(const DataLayout &DL, const rist::BranchingPlan &Branch) {
  // LLVM 10 computes aggregate type sizes in uint64_t bits. Bound the whole
  // allocation in bytes both for that calculation and for signed GEP offsets.
  uint64_t IndexLimit = maxIntN(DL.getIndexSizeInBits(DL.getAllocaAddrSpace()));
  uint64_t MaxLaneBytes = std::min<uint64_t>(IndexLimit, UINT64_MAX / 8) / TileSize;
  uint64_t Stride = DL.getTypeAllocSize(Branch.Frame).getFixedSize();
  if (Branch.Depth > MaxLaneBytes / Stride)
    return nullptr;
  // The inner array now fits. Include the depth and ABI padding in the
  // actual lane stride before constructing the outer three-lane array.
  LLVMContext &C = Branch.Frame->getContext();
  auto *Lane = StructType::get(C, {Type::getInt64Ty(C), ArrayType::get(Branch.Frame, Branch.Depth)});
  return DL.getTypeAllocSize(Lane).getFixedSize() <= MaxLaneBytes ? Lane : nullptr;
}

StringRef planTile(CallBase &Site, ArrayRef<CallBase *> Calls, Loop &L, TilePlan &Plan) {
  if (Calls.size() == 1 && Calls.front()->arg_size() == 2 &&
      isa<PHINode>(Calls.front()->getArgOperand(0))) {
    Plan.SkewWalk = Calls.front();
    return rist::planSkew(Site, *Plan.SkewWalk, L, Plan.Point);
  }
  if (Calls.size() == 2) {
    StringRef Reason = rist::planBranching(Site, Calls, L, Plan.Point, Plan.Branch);
    if (!Reason.empty())
      return Reason;
    Plan.BranchLane = checkedBranchLane(Site.getModule()->getDataLayout(), Plan.Branch);
    if (!Plan.BranchLane)
      return "three-lane continuation storage exceeds the layout or signed GEP size limit";
    return {};
  }
  StringRef Reason = rist::planPhases(Site, Calls, Plan.Phases);
  if (Reason.empty())
    Reason = rist::matchPointLoop(Site, L, Plan.Point);
  uint64_t Depth;
  if (Reason.empty())
    Reason = rist::proveRoots(Plan.Point, 1, Plan.Phases.Walks, Depth, Plan.Phases.BudgetLoad);
  return Reason;
}

Value *slotAt(IRBuilder<> &B, Value *Array, Value *Index, StringRef Name) {
  return B.CreateInBoundsGEP(Array->getType()->getPointerElementType(), Array,
                             {B.getInt32(0), Index}, Name);
}

Value *rootFrame(IRBuilder<> &B, Value *Slot, StringRef Name) {
  return B.CreateInBoundsGEP(Slot->getType()->getPointerElementType(), Slot,
                             {B.getInt32(0), B.getInt32(LaneFrames), B.getInt64(0)}, Name);
}

Value *initialState(IRBuilder<> &B, Type *State, Value *Root, Value *Seed) {
  Value *Start = B.CreateInsertValue(Constant::getNullValue(State), Seed, rist::StepValue);
  return B.CreateInsertValue(Start, Root, rist::StepNode);
}

// Preserve the accumulator in this slot, restore its original root and clear done.
void restartLane(IRBuilder<> &B, Value *Slot, Value *RootAddr, StringRef StateName,
                 StringRef SeedName) {
  Type *State = Slot->getType()->getPointerElementType();
  Value *Root = B.CreateLoad(RootAddr->getType()->getPointerElementType(), RootAddr, "original.root");
  Value *Final = B.CreateLoad(State, Slot, StateName);
  Value *Seed = B.CreateExtractValue(Final, rist::StepValue, SeedName);
  B.CreateStore(initialState(B, State, Root, Seed), Slot);
}

Value *emitInitialBudget(IRBuilder<> &B, Value *Root, const LoadInst &Source, BasicBlock *Before) {
  BasicBlock *Init = B.GetInsertBlock();
  BasicBlock *Read = BasicBlock::Create(B.getContext(), "rist.budget.read", Init->getParent(), Before);
  BasicBlock *Ready = BasicBlock::Create(B.getContext(), "rist.budget.ready", Init->getParent(), Before);
  B.CreateCondBr(B.CreateIsNull(Root), Ready, Read);
  B.SetInsertPoint(Read);
  Value *Field = B.CreateStructGEP(Root->getType()->getPointerElementType(), Root, 0);
  Value *Payload = B.CreateAlignedLoad(B.getInt32Ty(), Field, Source.getAlign(), "root.payload");
  Value *Masked = B.CreateAnd(Payload, B.getInt32(3), "masked.budget");
  B.CreateBr(Ready);
  B.SetInsertPoint(Ready);
  auto *Budget = B.CreatePHI(B.getInt32Ty(), 2, "initial.budget");
  Budget->addIncoming(B.getInt32(0), Init);
  Budget->addIncoming(Masked, Read);
  return Budget;
}

// Debit is zero at tile initialization and one after a complete pair of phases.
// Slots at zero already hold their final result and bypass all writes.
BasicBlock *emitCycleScan(PHINode &Debit, Value *Width, Value *Slots, Value *Roots,
                          Value *Budgets, BasicBlock *Round, BasicBlock *Fold) {
  BasicBlock *Cycle = Debit.getParent();
  auto block = [&](StringRef Name) {
    return BasicBlock::Create(Cycle->getContext(), Name, Cycle->getParent(), Round);
  };
  BasicBlock *Scan = block("rist.cycle.lane");
  BasicBlock *Update = block("rist.cycle.budget");
  BasicBlock *Start = block("rist.cycle.start");
  BasicBlock *Latch = block("rist.cycle.lane.end");
  BasicBlock *Test = block("rist.cycle.test");
  IRBuilder<> B(Cycle);
  B.CreateBr(Scan);
  B.SetInsertPoint(Scan);
  auto *Index = B.CreatePHI(B.getInt32Ty(), 2, "cycle.lane");
  auto *Any = B.CreatePHI(B.getInt1Ty(), 2, "any.budget");
  Index->addIncoming(B.getInt32(0), Cycle);
  Any->addIncoming(B.getFalse(), Cycle);
  Value *Addr = slotAt(B, Budgets, Index, "budget.addr");
  Value *Old = B.CreateLoad(B.getInt32Ty(), Addr, "old.budget");
  B.CreateCondBr(B.CreateIsNull(Old), Latch, Update);

  B.SetInsertPoint(Update);
  Value *Left = B.CreateSub(Old, &Debit, "next.budget");
  B.CreateStore(Left, Addr);
  B.CreateCondBr(B.CreateIsNull(Left), Latch, Start);
  B.SetInsertPoint(Start);
  Value *Slot = slotAt(B, Slots, Index, "cycle.slot");
  Value *Root = slotAt(B, Roots, Index, "cycle.root.addr");
  restartLane(B, Slot, Root, "previous.state", "cycle.seed");
  B.CreateBr(Latch);
  B.SetInsertPoint(Latch);
  auto *More = B.CreatePHI(B.getInt1Ty(), 3, "cycle.live");
  More->addIncoming(Any, Scan);
  More->addIncoming(Any, Update);
  More->addIncoming(B.getTrue(), Start);
  Any->addIncoming(More, Latch);
  Value *Next = B.CreateAdd(Index, B.getInt32(1));
  Index->addIncoming(Next, Latch);
  B.CreateCondBr(B.CreateICmpULT(Next, Width), Scan, Test);
  B.SetInsertPoint(Test);
  B.CreateCondBr(More, Round, Fold);
  return Test;
}

// Scan the active width once per round. The only edge to Finished comes
// from a complete scan in which every lane was already done or just retired.
BasicBlock *emitRounds(Function &Step, StructType *BranchLane, Value *Slots, Value *Width,
                       BasicBlock *Round, BasicBlock *Finished, StringRef Suffix,
                       BasicBlock *SkewEntry = nullptr) {
  auto block = [&](StringRef Name) {
    return BasicBlock::Create(Round->getContext(), Name + Suffix, Round->getParent(), Finished);
  };
  BasicBlock *Lane = block("rist.lane");
  BasicBlock *Advance = block("rist.advance");
  BasicBlock *LaneEnd = block("rist.lane.end");
  BasicBlock *RoundEnd = block("rist.round.end");
  IRBuilder<> B(Round);
  PHINode *RoundIndex = nullptr;
  if (SkewEntry) {
    RoundIndex = B.CreatePHI(B.getInt32Ty(), 2, "skew.round");
    RoundIndex->addIncoming(B.getInt32(0), SkewEntry);
  }
  auto retired = [&](Value *Current, StringRef Name) {
    return BranchLane ? B.CreateICmpEQ(Current, B.getInt64(0), Name)
                      : B.CreateExtractValue(Current, rist::StepDone, Name);
  };
  B.CreateBr(Lane);

  B.SetInsertPoint(Lane);
  auto *LaneIndex = B.CreatePHI(B.getInt32Ty(), 2, "lane.index" + Suffix);
  auto *AnyLive = B.CreatePHI(B.getInt1Ty(), 2, "any.live");
  LaneIndex->addIncoming(B.getInt32(0), Round);
  AnyLive->addIncoming(B.getFalse(), Round);
  Value *Slot = slotAt(B, Slots, LaneIndex, "lane.slot");
  Value *StateAddr = BranchLane ? B.CreateStructGEP(BranchLane, Slot, LaneDepth, "depth.addr")
                                : Slot;
  Value *Current = B.CreateLoad(Step.getReturnType(), StateAddr, BranchLane ? "depth" : "current");
  Value *Skip = retired(Current, "retired");
  Value *LiveOnSkip = AnyLive;
  if (RoundIndex) {
    Value *Start = B.CreateMul(LaneIndex, B.getInt32(rist::SkewSpacing), "start.round");
    Value *Waiting = B.CreateICmpULT(RoundIndex, Start, "waiting");
    Skip = B.CreateOr(Skip, Waiting, "skip");
    // A waiting lane still holds its initial live state. It can keep the
    // tile open even when none of the lanes advanced so far is still live.
    LiveOnSkip = B.CreateOr(AnyLive, Waiting, "pending");
  }
  B.CreateCondBr(Skip, LaneEnd, Advance);

  B.SetInsertPoint(Advance);
  Value *Next;
  if (BranchLane) {
    Next = B.CreateCall(&Step, {rootFrame(B, Slot, "lane.frames"), Current}, "next.depth");
  } else {
    Value *Node = B.CreateExtractValue(Current, rist::StepNode, "node");
    Value *Acc = B.CreateExtractValue(Current, rist::StepValue, "acc");
    Next = B.CreateCall(&Step, {Node, Acc}, "next.state");
  }
  B.CreateStore(Next, StateAddr);
  Value *Done = retired(Next, "done");
  Value *StillLive = B.CreateOr(AnyLive, B.CreateNot(Done), "still.live");
  B.CreateBr(LaneEnd);

  B.SetInsertPoint(LaneEnd);
  auto *More = B.CreatePHI(B.getInt1Ty(), 2, "more");
  More->addIncoming(LiveOnSkip, Lane);
  More->addIncoming(StillLive, Advance);
  AnyLive->addIncoming(More, LaneEnd);
  Value *NextLane = B.CreateAdd(LaneIndex, B.getInt32(1), "next.lane");
  LaneIndex->addIncoming(NextLane, LaneEnd);
  B.CreateCondBr(B.CreateICmpULT(NextLane, Width, "more.lanes"), Lane, RoundEnd);

  B.SetInsertPoint(RoundEnd);
  if (RoundIndex)
    RoundIndex->addIncoming(B.CreateAdd(RoundIndex, B.getInt32(1), "next.round"), RoundEnd);
  B.CreateCondBr(More, Round, Finished);
  return RoundEnd;
}

void emitTile(const TilePlan &Plan, Function &Step, Function *SecondStep) {
  const rist::PointLoop &P = Plan.Point;
  StructType *BranchLane = Plan.BranchLane;
  LoadInst *BudgetLoad = Plan.Phases.BudgetLoad;
  Function *F = P.Entry->getParent();
  LLVMContext &Ctx = F->getContext();
  BasicBlock *Exit = P.Exit->getParent();
  auto block = [&](StringRef Name) { return BasicBlock::Create(Ctx, Name, F, Exit); };
  BasicBlock *Tile = block("rist.tile");
  BasicBlock *Setup = block("rist.tile.setup");
  BasicBlock *Init = block("rist.init");
  BasicBlock *Cycle = BudgetLoad ? block("rist.cycle") : nullptr;
  BasicBlock *Round = block("rist.round");
  BasicBlock *Handoff = SecondStep ? block("rist.phase2.init") : nullptr;
  BasicBlock *SecondRound = SecondStep ? block("rist.round.phase2") : nullptr;
  BasicBlock *Reenter = BudgetLoad ? block("rist.reenter") : nullptr;
  BasicBlock *Fold = block("rist.fold");

  IRBuilder<> B(P.Entry->getTerminator());
  Type *State = Step.getReturnType();
  Type *NodePtr = P.RootLoad->getType();
  auto *Storage = ArrayType::get(BranchLane ? BranchLane : State, TileSize);
  Value *Slots = B.CreateAlloca(Storage, nullptr, "rist.slots");
  Value *SavedRoots = nullptr;
  if (SecondStep)
    SavedRoots = B.CreateAlloca(ArrayType::get(NodePtr, TileSize), nullptr, "rist.saved.roots");
  Value *Budgets = nullptr;
  if (BudgetLoad)
    Budgets = B.CreateAlloca(ArrayType::get(B.getInt32Ty(), TileSize), nullptr, "rist.budgets");
  cast<BranchInst>(P.Entry->getTerminator())->setSuccessor(0, Tile);

  B.SetInsertPoint(Tile);
  auto *Base = B.CreatePHI(B.getInt32Ty(), 2, "tile.base");
  auto *PriorFold = B.CreatePHI(B.getInt32Ty(), 2, "tile.fold");
  Base->addIncoming(B.getInt32(0), P.Entry);
  PriorFold->addIncoming(P.InitialFold, P.Entry);
  B.CreateCondBr(B.CreateICmpULT(Base, P.Bound), Setup, Exit);
  P.Exit->setOperand(0, PriorFold);

  B.SetInsertPoint(Setup);
  Value *Remaining = B.CreateSub(P.Bound, Base, "remaining");
  Value *Three = B.getInt32(TileSize);
  Value *Width = B.CreateSelect(B.CreateICmpULT(Remaining, Three), Remaining, Three, "width");
  Value *NextBase = B.CreateAdd(Base, Width, "next.base");
  B.CreateBr(Init);

  B.SetInsertPoint(Init);
  auto *InitIndex = B.CreatePHI(B.getInt32Ty(), 2, "init.index");
  InitIndex->addIncoming(B.getInt32(0), Setup);
  Value *Point = B.CreateAdd(Base, InitIndex, "point");
  Value *Address = B.CreateInBoundsGEP(P.Roots->getValueType(), P.Roots, {B.getInt32(0), Point});
  Value *Root = B.CreateAlignedLoad(NodePtr, Address, P.RootLoad->getAlign(), "root");
  Value *InitSlot = slotAt(B, Slots, InitIndex, "init.slot");
  if (BranchLane) {
    rist::beginFrame(B, rootFrame(B, InitSlot, "init.frame"), Root, P.Seed);
    B.CreateStore(B.getInt64(1), B.CreateStructGEP(BranchLane, InitSlot, LaneDepth, "depth.addr"));
  } else {
    if (SavedRoots)
      B.CreateStore(Root, slotAt(B, SavedRoots, InitIndex, "saved.root.addr"));
    if (BudgetLoad) {
      Value *Budget = emitInitialBudget(B, Root, *BudgetLoad, Cycle);
      B.CreateStore(Budget, slotAt(B, Budgets, InitIndex, "initial.budget.addr"));
      // A zero-budget lane starts retired, with its scalar return already in place.
      B.CreateStore(ConstantStruct::get(cast<StructType>(State),
                                        {B.getTrue(), Constant::getNullValue(NodePtr), P.Seed}), InitSlot);
    } else {
      B.CreateStore(initialState(B, State, Root, P.Seed), InitSlot);
    }
  }
  BasicBlock *InitEnd = B.GetInsertBlock();
  Value *NextInit = B.CreateAdd(InitIndex, B.getInt32(1));
  InitIndex->addIncoming(NextInit, InitEnd);
  B.CreateCondBr(B.CreateICmpULT(NextInit, Width), Init, Cycle ? Cycle : Round);

  BasicBlock *LastRound = emitRounds(Step, BranchLane, Slots, Width, Round,
                                    Handoff ? Handoff : Fold, "", Plan.SkewWalk ? InitEnd : nullptr);
  if (SecondStep) {
    // Each retired state still holds its phase 1 result. Reset that same slot
    // only at the tile barrier, using the root saved before either walk.
    B.SetInsertPoint(Handoff);
    auto *Index = B.CreatePHI(B.getInt32Ty(), 2, "handoff.index");
    Index->addIncoming(B.getInt32(0), LastRound);
    BasicBlock *HandoffEnd = Handoff;
    if (Budgets) {
      auto *Active = BasicBlock::Create(Ctx, "rist.phase2.active", F, SecondRound);
      HandoffEnd = BasicBlock::Create(Ctx, "rist.phase2.init.end", F, SecondRound);
      Value *Left = B.CreateLoad(B.getInt32Ty(), slotAt(B, Budgets, Index, "phase2.budget.addr"));
      B.CreateCondBr(B.CreateIsNull(Left), HandoffEnd, Active);
      B.SetInsertPoint(Active);
    }
    Value *Slot = slotAt(B, Slots, Index, "handoff.slot");
    restartLane(B, Slot, slotAt(B, SavedRoots, Index, "original.root.addr"),
                "phase1.final", "phase1.result");
    if (Budgets) {
      B.CreateBr(HandoffEnd);
      B.SetInsertPoint(HandoffEnd);
    }
    Value *Next = B.CreateAdd(Index, B.getInt32(1));
    Index->addIncoming(Next, HandoffEnd);
    B.CreateCondBr(B.CreateICmpULT(Next, Width), Handoff, SecondRound);
    LastRound = emitRounds(*SecondStep, nullptr, Slots, Width, SecondRound,
                           Reenter ? Reenter : Fold, ".phase2");
  }
  BasicBlock *FoldEntry = LastRound;
  if (Cycle) {
    B.SetInsertPoint(Reenter);
    B.CreateBr(Cycle);
    B.SetInsertPoint(Cycle);
    auto *Debit = B.CreatePHI(B.getInt32Ty(), 2, "cycle.debit");
    Debit->addIncoming(B.getInt32(0), InitEnd);
    Debit->addIncoming(B.getInt32(1), Reenter);
    FoldEntry = emitCycleScan(*Debit, Width, Slots, SavedRoots, Budgets, Round, Fold);
  }

  B.SetInsertPoint(Fold);
  auto *FoldIndex = B.CreatePHI(B.getInt32Ty(), 2, "fold.index");
  auto *Running = B.CreatePHI(B.getInt32Ty(), 2, "running");
  FoldIndex->addIncoming(B.getInt32(0), FoldEntry);
  Running->addIncoming(PriorFold, FoldEntry);
  Value *FoldSlot = slotAt(B, Slots, FoldIndex, "fold.slot");
  Value *Result;
  if (BranchLane)
    Result = rist::loadFrameResult(B, rootFrame(B, FoldSlot, "fold.frame"));
  else
    Result = B.CreateExtractValue(B.CreateLoad(State, FoldSlot), rist::StepValue, "result");
  Value *Updated = B.CreateAdd(B.CreateMul(Running, P.Factor), Result, "updated.fold");
  Running->addIncoming(Updated, Fold);
  Value *NextFold = B.CreateAdd(FoldIndex, B.getInt32(1));
  FoldIndex->addIncoming(NextFold, Fold);
  B.CreateCondBr(B.CreateICmpULT(NextFold, Width), Fold, Tile);
  Base->addIncoming(NextBase, Fold);
  PriorFold->addIncoming(Updated, Fold);

  DeleteDeadBlocks({P.Header, P.Body});
}

struct TilePass : ModulePass {
  static char ID;
  TilePass() : ModulePass(ID) {}

  bool runOnModule(Module &M) override {
    SmallVector<TilePlan, 4> Plans;
    rist::visitRecursiveSites(M, *this, [&](CallBase &Site, ArrayRef<CallBase *> Calls,
                                           Loop &L, StringRef Reason) {
      TilePlan P;
      if (Reason.empty())
        Reason = planTile(Site, Calls, L, P);
      if (!Reason.empty()) {
        rist::diagnose("RIST tile rejected", Site, L, Reason);
        return;
      }
      rist::diagnose(P.SkewWalk ? "RIST tile size=3 skew=2" : "RIST tile size=3", Site, L, {});
      Plans.push_back(std::move(P));
    }, /*IncludePhaseWrappers=*/true);

    DenseMap<Function *, Function *> Steps;
    auto stepFor = [&](CallBase *Self, const rist::BranchingPlan *Branch = nullptr) {
      Function *&Step = Steps[Self->getFunction()];
      if (!Step)
        Step = Branch ? rist::makeBranchStep(*Branch) : rist::makeStep(*Self);
      return Step;
    };
    for (const TilePlan &P : Plans) {
      if (P.SkewWalk) {
        Function *&Step = Steps[P.SkewWalk->getFunction()];
        if (!Step)
          Step = rist::makeSkewStep(*P.SkewWalk);
        emitTile(P, *Step, nullptr);
        continue;
      }
      Function *First = P.BranchLane ? stepFor(P.Branch.Left, &P.Branch) : stepFor(P.Phases.Walks.front());
      Function *Second = P.Phases.Walks.size() == 2 ? stepFor(P.Phases.Walks[1]) : nullptr;
      emitTile(P, *First, Second);
    }
    return !Plans.empty();
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<LoopInfoWrapperPass>();
  }
};

char TilePass::ID = 0;
RegisterPass<TilePass> X("rist-tile", "Tile proved point traversals in rounds of three",
                         false, false);
} // namespace
