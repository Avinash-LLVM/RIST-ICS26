#include "Branching.h"
#include "PointLoop.h"
#include "Traversal.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/raw_ostream.h"
#include <utility>

using namespace llvm;

namespace rist {
namespace {

enum ResumeState { Enter, AfterLeft, AfterRight };
enum FrameField : unsigned { State, Node, Seed, Inbox };

StringRef matchTraversal(CallBase &Site, ArrayRef<CallBase *> Calls, BranchingPlan &S) {
  if (Calls.size() != 2 || !isa<CallInst>(Calls[0]) || !isa<CallInst>(Calls[1]))
    return "expected two ordinary direct self-calls";
  S.Left = cast<CallInst>(Calls[0]);
  S.Right = cast<CallInst>(Calls[1]);
  Function &F = *Site.getCalledFunction();
  if (!F.hasInternalLinkage() || F.isVarArg() || F.arg_size() != 2 ||
      !F.getArg(0)->getType()->isPointerTy() || !F.getArg(1)->getType()->isIntegerTy(32) ||
      !F.getReturnType()->isIntegerTy(32))
    return "expected internal i32 traversal (node pointer, i32 seed)";
  if (!simpleFunctionABI(F) ||
      !rist::simpleCallABI(Site) || !rist::simpleCallABI(*S.Left) || !rist::simpleCallABI(*S.Right))
    return "unsupported call ABI, attributes or metadata";
  BasicBlock *Body;
  StringRef Reason = rist::matchNullGuard(F, Body);
  if (!Reason.empty())
    return Reason;
  S.Return = dyn_cast<ReturnInst>(Body->getTerminator());
  if (!S.Return || S.Left->getParent() != Body || S.Right->getParent() != Body)
    return "expected both recursive calls and return in the nonnull arm";
  for (BasicBlock &BB : F) {
    if (BB.hasAddressTaken())
      return "address-taken traversal block";
    for (Instruction &I : BB)
      if (I.hasMetadata())
        return "unsupported instruction metadata";
  }

  // Track the inputs of the left seed and the final expression separately.
  enum Dependency : unsigned { FromSeed = 1, FromPayload = 2, FromLeft = 4, FromRight = 8 };
  DenseMap<Value *, unsigned> Inputs;
  Inputs[F.getArg(1)] = FromSeed;
  LoadInst *Reads[3] = {};
  ResumeState Phase = Enter;
  for (Instruction &I : *Body) {
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
      if (GEP->getPointerOperand() != F.getArg(0) || GEP->getNumIndices() != 2 ||
          !GEP->getSourceElementType()->isStructTy() || !GEP->hasOneUse() ||
          !isa<LoadInst>(*GEP->user_begin()))
        return "expected direct node field GEPs used by ordinary loads";
      auto *Zero = dyn_cast<ConstantInt>(GEP->getOperand(1));
      auto *Field = dyn_cast<ConstantInt>(GEP->getOperand(2));
      if (!Zero || !Zero->isZero() || !Field || Field->getValue().ugt(2))
        return "expected node fields 0 (payload), 1 (left), 2 (right)";
    } else if (auto *Read = dyn_cast<LoadInst>(&I)) {
      auto *GEP = dyn_cast<GetElementPtrInst>(Read->getPointerOperand());
      if (!GEP || GEP->getParent() != Body || !Read->isSimple())
        return "expected ordinary loads from this node's fields";
      unsigned Field = cast<ConstantInt>(GEP->getOperand(2))->getZExtValue();
      if (Reads[Field] || Phase == AfterRight || (Field != 2 && Phase != Enter))
        return "expected one load per field before its first recursive use";
      Reads[Field] = Read;
      if (Field == 0)
        Inputs[Read] = FromPayload;
    } else if (&I == S.Left) {
      if (!Reads[0] || !Reads[1] || S.Left->getArgOperand(0) != Reads[1] ||
          !(Inputs.lookup(S.Left->getArgOperand(1)) & FromSeed))
        return "expected saved payload and a left call with a seed derived from the input seed";
      Phase = AfterLeft;
    } else if (&I == S.Right) {
      if (!Reads[2] || S.Right->getArgOperand(0) != Reads[2] || S.Right->getArgOperand(1) != S.Left)
        return "expected right child call seeded by the left result";
      Phase = AfterRight;
      Inputs.clear();
      Inputs[Reads[0]] = FromPayload;
      Inputs[S.Left] = FromLeft;
      Inputs[S.Right] = FromRight;
    } else if (auto *Op = dyn_cast<BinaryOperator>(&I)) {
      if (Phase == AfterLeft)
        return "expected seed arithmetic before the left call and combine arithmetic after the right";
      unsigned Used = 0;
      for (Value *V : Op->operands()) {
        if (!isa<Constant>(V) && !Inputs.count(V))
          return "unsupported operand in traversal arithmetic";
        Used |= Inputs.lookup(V);
      }
      Inputs[Op] = Used; // proveRoots checks the wrapping i32 opcode, flags and literals.
    } else if (&I != S.Return) {
      return "unsupported traversal body instruction";
    }
  }
  if (Inputs.lookup(S.Return->getReturnValue()) != (FromPayload | FromLeft | FromRight))
    return "expected deferred combine using the payload and both child results";
  return {};
}

void layoutFrame(BranchingPlan &S) {
  Function &F = *S.Left->getFunction();
  LLVMContext &C = F.getContext();
  Type *I32 = F.getReturnType();
  SmallVector<Type *, 8> Fields{Type::getInt8Ty(C), F.getArg(0)->getType(), I32, I32};
  S.Slots[F.getArg(0)] = Node;
  S.Slots[F.getArg(1)] = Seed;
  DenseMap<Value *, ResumeState> DefinedIn;
  ResumeState Phase = Enter;
  for (Instruction &I : *S.Left->getParent()) {
    for (Value *V : I.operands()) {
      auto Def = DefinedIn.find(V);
      if (Def != DefinedIn.end() && Def->second != Phase && !S.Slots.count(V)) {
        S.Slots[V] = Fields.size();
        Fields.push_back(V->getType());
      }
    }
    // Arguments of a call are consumed before suspension. Its result first
    // exists when the parent resumes.
    if (&I == S.Left)
      Phase = AfterLeft;
    if (&I == S.Right)
      Phase = AfterRight;
    DefinedIn[&I] = Phase;
  }
  S.Frame = StructType::get(C, Fields);
}
} // namespace

StringRef planBranching(CallBase &Site, ArrayRef<CallBase *> Calls, Loop &L,
                        PointLoop &Point, BranchingPlan &Plan) {
  StringRef Reason = matchTraversal(Site, Calls, Plan);
  if (Reason.empty())
    Reason = matchPointLoop(Site, L, Point);
  if (Reason.empty())
    Reason = proveRoots(Point, 2, {Plan.Left}, Plan.Depth);
  if (!Reason.empty())
    return Reason;
  layoutFrame(Plan);
  const DataLayout &DL = Site.getModule()->getDataLayout();
  if (Plan.Depth > INT64_MAX / DL.getTypeAllocSize(Plan.Frame).getFixedSize())
    return "continuation stack exceeds the signed GEP offset range";
  return {};
}

void beginFrame(IRBuilder<> &B, Value *Frame, Value *Child, Value *InitialSeed) {
  Type *Ty = Frame->getType()->getPointerElementType();
  B.CreateStore(B.getInt8(Enter), B.CreateStructGEP(Ty, Frame, State));
  B.CreateStore(Child, B.CreateStructGEP(Ty, Frame, Node));
  B.CreateStore(InitialSeed, B.CreateStructGEP(Ty, Frame, Seed));
}

Value *loadFrameResult(IRBuilder<> &B, Value *RootFrame) {
  Type *Ty = RootFrame->getType()->getPointerElementType();
  return B.CreateLoad(B.getInt32Ty(), B.CreateStructGEP(Ty, RootFrame, Inbox), "result");
}

namespace {
// One instance per resume state. Only values used across a suspension have
// spill slots. Lazily reloaded operands stay in SSA for the rest of the step.
class Segment {
  IRBuilder<> &B;
  const BranchingPlan &Layout;
  Value *Frame;
  DenseMap<Value *, Value *> Locals;

public:
  Segment(IRBuilder<> &B, const BranchingPlan &Layout, Value *Frame)
      : B(B), Layout(Layout), Frame(Frame) {}

  Value *get(Value *V) {
    if (isa<Constant>(V))
      return V;
    if (Value *Local = Locals.lookup(V))
      return Local;
    auto Slot = Layout.Slots.find(V);
    assert(Slot != Layout.Slots.end() && "missing continuation field");
    Value *Address = B.CreateStructGEP(Layout.Frame, Frame, Slot->second);
    return Locals[V] = B.CreateLoad(V->getType(), Address, V->getName() + ".saved");
  }

  void bind(Instruction &I, Value *Local) {
    Locals[&I] = Local;
    auto Slot = Layout.Slots.find(&I);
    if (Slot != Layout.Slots.end())
      B.CreateStore(Local, B.CreateStructGEP(Layout.Frame, Frame, Slot->second));
  }

  void copyUntil(Instruction *First, Instruction *Stop) {
    for (Instruction *I = First; I != Stop; I = I->getNextNode())
      bind(*I, rist::cloneInstruction(*I, B, [&](Value *V) { return get(V); }));
  }
};
} // namespace

Function *makeBranchStep(const BranchingPlan &S) {
  Function &F = *S.Left->getFunction();
  LLVMContext &C = F.getContext();
  StructType *Ty = S.Frame;
  Type *I64 = Type::getInt64Ty(C);
  auto *Signature = FunctionType::get(I64, {Ty->getPointerTo(), I64}, false);
  auto *Step = Function::Create(Signature, GlobalValue::InternalLinkage,
                                F.getName() + ".rist.branch.step", F.getParent());
  auto block = [&](StringRef Name) { return BasicBlock::Create(C, Name, Step); };
  BasicBlock *Dispatch = block("dispatch");
  BasicBlock *Entry = block("enter");
  BasicBlock *NonNull = block("nonnull");
  BasicBlock *Left = block("after.left");
  BasicBlock *Right = block("after.right");
  BasicBlock *Push = block("push");
  BasicBlock *Finish = block("finish");
  BasicBlock *Invalid = block("invalid.state");
  Value *Frames = Step->getArg(0);
  Value *Depth = Step->getArg(1);
  Frames->setName("frames");
  Depth->setName("depth");
  IRBuilder<> B(Dispatch);
  Value *Top = B.CreateSub(Depth, B.getInt64(1), "top");
  Value *Frame = B.CreateInBoundsGEP(Ty, Frames, Top, "current");
  Value *PC = B.CreateStructGEP(Ty, Frame, State, "pc.addr");
  auto *Switch = B.CreateSwitch(B.CreateLoad(B.getInt8Ty(), PC, "pc"), Invalid, 3);
  Switch->addCase(B.getInt8(Enter), Entry);
  Switch->addCase(B.getInt8(AfterLeft), Left);
  Switch->addCase(B.getInt8(AfterRight), Right);
  B.SetInsertPoint(Invalid);
  B.CreateUnreachable();

  B.SetInsertPoint(Entry);
  Segment Start(B, S, Frame);
  Value *InitialSeed = Start.get(F.getArg(1));
  Instruction &Guard = F.getEntryBlock().front();
  Value *Test = rist::cloneInstruction(Guard, B, [&](Value *V) { return Start.get(V); });
  bool NonNullOnTrue = cast<BranchInst>(Guard.getNextNode())->getSuccessor(0) == S.Left->getParent();
  B.CreateCondBr(Test, NonNullOnTrue ? NonNull : Finish, NonNullOnTrue ? Finish : NonNull);

  B.SetInsertPoint(NonNull);
  Start.copyUntil(&S.Left->getParent()->front(), S.Left);
  Value *LeftNode = Start.get(S.Left->getArgOperand(0));
  Value *LeftSeed = Start.get(S.Left->getArgOperand(1));
  B.CreateStore(B.getInt8(AfterLeft), PC);
  B.CreateBr(Push);

  B.SetInsertPoint(Left);
  Segment ResumeLeft(B, S, Frame);
  Value *LeftResult =
      B.CreateLoad(F.getReturnType(), B.CreateStructGEP(Ty, Frame, Inbox), "left.result");
  ResumeLeft.bind(*S.Left, LeftResult);
  ResumeLeft.copyUntil(S.Left->getNextNode(), S.Right);
  Value *RightNode = ResumeLeft.get(S.Right->getArgOperand(0));
  B.CreateStore(B.getInt8(AfterRight), PC);
  B.CreateBr(Push);

  B.SetInsertPoint(Right);
  Segment ResumeRight(B, S, Frame);
  Value *RightResult =
      B.CreateLoad(F.getReturnType(), B.CreateStructGEP(Ty, Frame, Inbox), "right.result");
  ResumeRight.bind(*S.Right, RightResult);
  ResumeRight.copyUntil(S.Right->getNextNode(), S.Return);
  Value *Combined = ResumeRight.get(S.Return->getReturnValue());
  B.CreateBr(Finish);

  B.SetInsertPoint(Push);
  auto *Child = B.CreatePHI(F.getArg(0)->getType(), 2, "child");
  auto *ChildSeed = B.CreatePHI(F.getReturnType(), 2, "child.seed");
  Child->addIncoming(LeftNode, NonNull);
  Child->addIncoming(RightNode, Left);
  ChildSeed->addIncoming(LeftSeed, NonNull);
  ChildSeed->addIncoming(LeftResult, Left);
  beginFrame(B, B.CreateInBoundsGEP(Ty, Frames, Depth, "new.frame"), Child, ChildSeed);
  B.CreateRet(B.CreateAdd(Depth, B.getInt64(1), "pushed.depth"));

  B.SetInsertPoint(Finish);
  auto *Returned = B.CreatePHI(F.getReturnType(), 2, "returned");
  Returned->addIncoming(InitialSeed, Entry);
  Returned->addIncoming(Combined, Right);
  // A root pop leaves the answer in frame zero for the driver.
  Value *Recipient = B.CreateSelect(B.CreateICmpEQ(Top, B.getInt64(0)), B.getInt64(0),
                                    B.CreateSub(Top, B.getInt64(1)), "recipient");
  Value *Destination = B.CreateInBoundsGEP(Ty, Frames, Recipient);
  B.CreateStore(Returned, B.CreateStructGEP(Ty, Destination, Inbox));
  B.CreateRet(Top);
  return Step;
}

namespace {
Function *makeDriver(Function &F, StructType *Frame, Function *Step, uint64_t Capacity) {
  auto *Driver = Function::Create(F.getFunctionType(), GlobalValue::InternalLinkage,
                                  F.getName() + ".rist.branch.driver", F.getParent());
  auto *Entry = BasicBlock::Create(F.getContext(), "entry", Driver);
  auto *Loop = BasicBlock::Create(F.getContext(), "loop", Driver);
  auto *Done = BasicBlock::Create(F.getContext(), "done", Driver);
  IRBuilder<> B(Entry);
  auto *Storage = ArrayType::get(Frame, Capacity);
  Value *Stack = B.CreateAlloca(Storage, nullptr, "stack");
  Value *Frames = B.CreateInBoundsGEP(Storage, Stack, {B.getInt64(0), B.getInt64(0)}, "frames");
  beginFrame(B, Frames, Driver->getArg(0), Driver->getArg(1));
  B.CreateBr(Loop);
  B.SetInsertPoint(Loop);
  auto *Depth = B.CreatePHI(B.getInt64Ty(), 2, "depth");
  Depth->addIncoming(B.getInt64(1), Entry);
  Value *Next = B.CreateCall(Step, {Frames, Depth}, "next.depth");
  Depth->addIncoming(Next, Loop);
  B.CreateCondBr(B.CreateICmpEQ(Next, B.getInt64(0)), Done, Loop);
  B.SetInsertPoint(Done);
  B.CreateRet(loadFrameResult(B, Frames));
  return Driver;
}

struct DriverPlan {
  BranchingPlan Branch;
  SmallVector<std::pair<CallBase *, uint64_t>, 2> Sites;
};

struct LowerBranching : ModulePass {
  static char ID;
  LowerBranching() : ModulePass(ID) {}

  bool runOnModule(Module &M) override {
    MapVector<Function *, DriverPlan> Plans;
    rist::visitRecursiveSites(M, *this, [&](CallBase &Site, ArrayRef<CallBase *> Calls,
                                           Loop &L, StringRef Reason) {
      BranchingPlan Branch;
      rist::PointLoop P{};
      if (Reason.empty())
        Reason = planBranching(Site, Calls, L, P, Branch);
      if (!Reason.empty()) {
        rist::diagnose("RIST lower-branching rejected", Site, L, Reason);
        return;
      }
      DriverPlan &Plan = Plans[Site.getCalledFunction()];
      Plan.Sites.emplace_back(&Site, Branch.Depth);
      if (Branch.Depth > Plan.Branch.Depth)
        Plan.Branch = std::move(Branch);
    });

    for (auto &Item : Plans) {
      Function &F = *Item.first;
      DriverPlan &Plan = Item.second;
      Function *Step = makeBranchStep(Plan.Branch);
      Function *Driver = makeDriver(F, Plan.Branch.Frame, Step, Plan.Branch.Depth);
      for (auto &Site : Plan.Sites) {
        Site.first->setCalledFunction(Driver);
        errs() << "RIST lower-branching redirected caller=" << Site.first->getFunction()->getName()
               << " traversal=" << F.getName() << " driver=" << Driver->getName()
               << " depth=" << Site.second << " stack=" << Plan.Branch.Depth << "\n";
      }
    }
    return !Plans.empty();
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override { AU.addRequired<LoopInfoWrapperPass>(); }
};

char LowerBranching::ID = 0;
RegisterPass<LowerBranching> X("rist-lower-branching", "Lower a two-child traversal with continuation frames",
                               false, false);
} // namespace
} // namespace rist
