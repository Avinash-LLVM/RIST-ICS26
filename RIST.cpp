#include "Traversal.h"
#include "Skew.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Cloning.h"

using namespace llvm;

namespace rist {

static bool nodeField(const GetElementPtrInst &GEP, const Argument &Node) {
  if (GEP.getPointerOperand() != &Node || !GEP.getSourceElementType()->isStructTy() ||
      GEP.getNumIndices() != 2)
    return false;
  auto *Zero = dyn_cast<ConstantInt>(GEP.getOperand(1));
  return Zero && Zero->isZero() && isa<ConstantInt>(GEP.getOperand(2));
}

// Match the same SSA formal as both the GEP base and the parameter
// replaced by the child pointer at the recursive call.
static bool advancesNode(const CallBase &Self, const Argument &Node) {
  if (!Node.getType()->isPointerTy())
    return false;
  auto *Child = dyn_cast<LoadInst>(Self.getArgOperand(Node.getArgNo()));
  if (!Child || !Child->isSimple() || Child->getType() != Node.getType())
    return false;
  auto *Field = dyn_cast<GetElementPtrInst>(Child->getPointerOperand());
  return Field && nodeField(*Field, Node);
}

unsigned collectSelfCalls(Function &F, SmallVectorImpl<CallBase *> &SelfCalls) {
  unsigned Count = 0;
  for (BasicBlock &Block : F)
    for (Instruction &I : Block)
      if (auto *Call = dyn_cast<CallBase>(&I)) {
        if (isa<DbgInfoIntrinsic>(Call))
          continue;
        ++Count;
        if (Call->getCalledFunction() == &F)
          SelfCalls.push_back(Call);
      }
  return Count;
}

CallBase *findThreeArgCall(Function &F) {
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (auto *Call = dyn_cast<CallBase>(&I))
        if (!isa<DbgInfoIntrinsic>(Call) && Call->arg_size() == 3)
          return Call;
  return nullptr;
}

static void inspectLoop(Function &Caller, Loop &Outer, RecursiveSiteVisitor Visit,
                        bool IncludePhaseWrappers) {
  SmallVector<CallBase *, 4> Calls;
  for (BasicBlock *Block : Outer.blocks())
    for (Instruction &I : *Block)
      if (auto *Call = dyn_cast<CallBase>(&I))
        if (!isa<DbgInfoIntrinsic>(Call))
          Calls.push_back(Call);

  for (CallBase *Site : Calls) {
    Function *Traversal = Site->getCalledFunction();
    if (!Traversal || Traversal->isDeclaration())
      continue;

    SmallVector<CallBase *, 2> SelfCalls;
    unsigned Count = collectSelfCalls(*Traversal, SelfCalls);
    if (SelfCalls.empty() && !(IncludePhaseWrappers &&
                               (Count >= 2 || (Count == 1 && findThreeArgCall(*Traversal)))))
      continue;

    StringRef Reason;
    if (Calls.size() != 1)
      Reason = "expected one call site in loop";
    else if (!Outer.getSubLoops().empty())
      Reason = "nested loop";
    else if (Traversal == &Caller || !isa<CallInst>(Site))
      Reason = "expected ordinary call to separate traversal";
    Visit(*Site, SelfCalls, Outer, Reason);
  }
}

void visitRecursiveSites(Module &M, ModulePass &Pass, RecursiveSiteVisitor Visit,
                         bool IncludePhaseWrappers) {
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    LoopInfo &Loops = Pass.getAnalysis<LoopInfoWrapperPass>(F).getLoopInfo();
    for (Loop *Outer : Loops)
      inspectLoop(F, *Outer, Visit, IncludePhaseWrappers);
  }
}

StringRef checkSingleRecursion(ArrayRef<CallBase *> SelfCalls) {
  if (SelfCalls.size() != 1 || !isa<CallInst>(SelfCalls.front()))
    return "expected one ordinary direct self-call";
  CallBase &Self = *SelfCalls.front();
  if (llvm::none_of(Self.getFunction()->args(), [&](const Argument &Arg) {
        return advancesNode(Self, Arg);
      }))
    return "self-call does not advance a pointer argument through a node field";
  return {};
}

void visitSites(Module &M, ModulePass &Pass, SiteVisitor Visit) {
  visitRecursiveSites(M, Pass, [&](CallBase &Site, ArrayRef<CallBase *> SelfCalls,
                                   Loop &Outer, StringRef Reason) {
    if (Reason.empty())
      Reason = checkSingleRecursion(SelfCalls);
    Visit(Site, *SelfCalls.front(), Outer, Reason);
  });
}

void diagnose(StringRef Status, CallBase &Site, Loop &Outer, StringRef Reason) {
  errs() << Status << " caller=" << Site.getFunction()->getName() << " header=";
  Outer.getHeader()->printAsOperand(errs(), false);
  errs() << " traversal=" << Site.getCalledFunction()->getName();
  if (!Reason.empty())
    errs() << " reason=" << Reason;
  errs() << "\n";
}

struct RIST : ModulePass {
  static char ID;
  RIST() : ModulePass(ID) {}

  bool runOnModule(Module &M) override {
    visitSites(M, *this, [](CallBase &Site, CallBase &, Loop &Outer, StringRef Reason) {
      diagnose(Reason.empty() ? "RIST structural candidate" : "RIST rejected",
               Site, Outer, Reason);
    });
    return false;
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<LoopInfoWrapperPass>();
    AU.setPreservesAll();
  }
};

char RIST::ID = 0;
static RegisterPass<RIST> X("rist", "Recognize structural RIST candidates", false, true);

bool simpleFunctionABI(const Function &F) {
  return F.getCallingConv() == CallingConv::C && F.getAttributes().isEmpty() && !F.hasGC() &&
         !F.hasPersonalityFn() && !F.hasPrefixData() && !F.hasPrologueData() && !F.hasMetadata();
}

bool simpleCallABI(const CallBase &Call) {
  auto *Ordinary = dyn_cast<CallInst>(&Call);
  return Ordinary && Call.getCallingConv() == CallingConv::C && Call.getAttributes().isEmpty() &&
         !Call.hasOperandBundles() && !Call.hasMetadata() && !Ordinary->isMustTailCall();
}

StringRef matchNullGuard(Function &F, BasicBlock *&Body, unsigned Blocks) {
  Argument &Node = *F.getArg(0);
  Argument &Acc = *F.getArg(1);
  BasicBlock &Entry = F.getEntryBlock();
  auto *Br = dyn_cast<BranchInst>(Entry.getTerminator());
  if (F.size() != Blocks || Entry.size() != 2 || !Br || !Br->isConditional())
    return Blocks == 3 ? "expected a three-block traversal with an entry guard"
                       : "expected a seven-block traversal with an entry guard";
  auto *Guard = dyn_cast<ICmpInst>(&Entry.front());
  if (!Guard || Br->getCondition() != Guard || !Guard->isEquality() ||
      !((Guard->getOperand(0) == &Node && isa<ConstantPointerNull>(Guard->getOperand(1))) ||
        (Guard->getOperand(1) == &Node && isa<ConstantPointerNull>(Guard->getOperand(0)))))
    return "expected node null check";
  unsigned BaseIndex = Guard->getPredicate() == ICmpInst::ICMP_EQ ? 0 : 1;
  BasicBlock *Base = Br->getSuccessor(BaseIndex);
  Body = Br->getSuccessor(1 - BaseIndex);
  auto *BaseRet = dyn_cast<ReturnInst>(Base->getTerminator());
  if (Base->size() != 1 || !BaseRet || BaseRet->getReturnValue() != &Acc || Body == Base)
    return "expected null arm returning the accumulator";
  return {};
}

// A successful check establishes the entire three-block shape used by the emitter.
StringRef checkSingle(CallBase &Site, CallBase &Self) {
  Function &F = *Self.getFunction();
  if (!F.hasInternalLinkage() || F.isVarArg() || F.arg_size() != 2 ||
      !F.getArg(0)->getType()->isPointerTy() || !F.getReturnType()->isIntegerTy() ||
      F.getArg(1)->getType() != F.getReturnType())
    return "expected internal integer traversal (node pointer, integer accumulator)";
  if (!simpleFunctionABI(F) || !simpleCallABI(Site) || !simpleCallABI(Self))
    return "unsupported call ABI, attributes or metadata";
  Argument &Node = *F.getArg(0);
  Argument &Acc = *F.getArg(1);
  BasicBlock *Body;
  StringRef Reason = matchNullGuard(F, Body);
  if (!Reason.empty())
    return Reason;
  if (Self.getParent() != Body)
    return "expected null arm returning the accumulator";
  auto *TailRet = dyn_cast<ReturnInst>(Body->getTerminator());
  if (!TailRet || Self.getNextNode() != TailRet || TailRet->getReturnValue() != &Self)
    return "self-call result must be returned directly";
  if (!advancesNode(Self, Node))
    return "expected recursive child argument";

  for (BasicBlock &Block : F)
    for (Instruction &I : Block)
      if (I.hasMetadata())
        return "unsupported instruction metadata";

  SmallPtrSet<Value *, 8> AccValues;
  AccValues.insert(&Acc);
  for (Instruction &I : *Body) {
    if (&I == &Self)
      break;
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
      if (nodeField(*GEP, Node))
        continue;
    } else if (auto *Load = dyn_cast<LoadInst>(&I)) {
      // Every address-producing GEP in this block has already been checked.
      auto *Field = dyn_cast<GetElementPtrInst>(Load->getPointerOperand());
      if (Load->isSimple() && Field && Field->getParent() == Body &&
          (Load->getType()->isIntegerTy() || Load->getType() == Node.getType()))
        continue;
    } else if (auto *Op = dyn_cast<BinaryOperator>(&I)) {
      if (Op->getType()->isIntegerTy()) {
        if (AccValues.count(Op->getOperand(0)) || AccValues.count(Op->getOperand(1)))
          AccValues.insert(Op);
        continue;
      }
    }
    return "unsupported traversal body instruction";
  }
  Value *NextAcc = Self.getArgOperand(1);
  if (!isa<BinaryOperator>(NextAcc) || !AccValues.count(NextAcc))
    return "expected integer update using the accumulator";
  return {};
}

// All local operands of these straight-line instructions are arguments or
// earlier definitions. Cloning retains operation flags and load alignment.
using ValueMap = DenseMap<Value *, Value *>;

static Value *mapped(Value *V, const ValueMap &Map) {
  return isa<Constant>(V) ? V : Map.lookup(V);
}

Instruction *cloneInstruction(Instruction &I, IRBuilder<> &B,
                              function_ref<Value *(Value *)> Operand) {
  Instruction *Copy = I.clone();
  for (unsigned N = 0; N < I.getNumOperands(); ++N)
    Copy->setOperand(N, Operand(I.getOperand(N)));
  return B.Insert(Copy, I.getName());
}

static Value *cloneInto(Instruction &I, IRBuilder<> &B, ValueMap &Map) {
  return Map[&I] = cloneInstruction(I, B, [&](Value *V) { return mapped(V, Map); });
}

static void returnOutcome(IRBuilder<> &B, StructType *Ty, bool Done, Value *Node, Value *Acc) {
  Value *State = B.CreateInsertValue(UndefValue::get(Ty), B.getInt1(Done), StepDone);
  State = B.CreateInsertValue(State, Node, StepNode);
  B.CreateRet(B.CreateInsertValue(State, Acc, StepValue));
}

static Function *newStep(Function &F, StringRef Suffix) {
  LLVMContext &Ctx = F.getContext();
  Type *NodeTy = F.getArg(0)->getType();
  Type *AccTy = F.getReturnType();
  auto *Outcome = StructType::get(Ctx, {Type::getInt1Ty(Ctx), NodeTy, AccTy});
  return Function::Create(FunctionType::get(Outcome, {NodeTy, AccTy}, false),
                          GlobalValue::InternalLinkage, F.getName() + Suffix, F.getParent());
}

// Retain the original SSA, PHI edges and order of every access in each arm.
// Only the recursive call and the two scalar returns change representation.
Function *makeSkewStep(CallBase &Self) {
  Function &F = *Self.getFunction();
  Function *Step = newStep(F, ".rist.skew.step");
  auto *Outcome = cast<StructType>(Step->getReturnType());
  ValueToValueMapTy Map;
  for (Argument &Arg : F.args()) {
    Argument *NewArg = Step->getArg(Arg.getArgNo());
    NewArg->setName(Arg.getName());
    Map[&Arg] = NewArg;
  }
  for (BasicBlock &BB : F) {
    BasicBlock *Copy = CloneBasicBlock(&BB, Map, "", Step);
    Map[&BB] = Copy;
  }
  for (BasicBlock &BB : *Step)
    for (Instruction &I : BB)
      RemapInstruction(&I, Map, RF_NoModuleLevelChanges);

  auto *Call = cast<CallInst>(Map.lookup(&Self));
  for (BasicBlock &BB : *Step) {
    auto *Ret = dyn_cast<ReturnInst>(BB.getTerminator());
    if (!Ret)
      continue;
    IRBuilder<> B(Ret);
    if (Ret->getReturnValue() == Call)
      returnOutcome(B, Outcome, false, Call->getArgOperand(0), Call->getArgOperand(1));
    else
      returnOutcome(B, Outcome, true, Constant::getNullValue(F.getArg(0)->getType()), Step->getArg(1));
    Ret->eraseFromParent();
  }
  Call->eraseFromParent();
  return Step;
}

Function *makeStep(CallBase &Self) {
  Function &F = *Self.getFunction();
  LLVMContext &Ctx = F.getContext();
  Type *NodeTy = F.getArg(0)->getType();
  Function *Step = newStep(F, ".rist.step");
  auto *Outcome = cast<StructType>(Step->getReturnType());
  auto *Entry = BasicBlock::Create(Ctx, "entry", Step);
  auto *Base = BasicBlock::Create(Ctx, "base", Step);
  auto *Body = BasicBlock::Create(Ctx, "advance", Step);
  IRBuilder<> B(Entry);
  ValueMap Map;
  for (Argument &Arg : F.args()) {
    Argument *NewArg = Step->getArg(Arg.getArgNo());
    NewArg->setName(Arg.getName());
    Map[&Arg] = NewArg;
  }
  Value *Guard = cloneInto(F.getEntryBlock().front(), B, Map);
  auto *Br = cast<BranchInst>(F.getEntryBlock().getTerminator());
  bool AdvanceOnTrue = Br->getSuccessor(0) == Self.getParent();
  B.CreateCondBr(Guard, AdvanceOnTrue ? Body : Base, AdvanceOnTrue ? Base : Body);
  B.SetInsertPoint(Base);
  returnOutcome(B, Outcome, true, Constant::getNullValue(NodeTy), Step->getArg(1));

  B.SetInsertPoint(Body);
  for (Instruction &I : *Self.getParent()) {
    if (&I == &Self)
      break;
    cloneInto(I, B, Map);
  }
  returnOutcome(B, Outcome, false, mapped(Self.getArgOperand(0), Map),
                mapped(Self.getArgOperand(1), Map));
  return Step;
}

static Function *makeDriver(CallBase &Self) {
  Function &F = *Self.getFunction();
  Function *Step = makeStep(Self);
  auto *Driver = Function::Create(F.getFunctionType(), GlobalValue::InternalLinkage,
                                  F.getName() + ".rist.driver", F.getParent());
  auto *Entry = BasicBlock::Create(F.getContext(), "entry", Driver);
  auto *Loop = BasicBlock::Create(F.getContext(), "loop", Driver);
  auto *Exit = BasicBlock::Create(F.getContext(), "exit", Driver);
  IRBuilder<> B(Entry);
  B.CreateBr(Loop);
  B.SetInsertPoint(Loop);
  auto *Node = B.CreatePHI(F.getArg(0)->getType(), 2, "node");
  auto *Acc = B.CreatePHI(F.getReturnType(), 2, "acc");
  Node->addIncoming(Driver->getArg(0), Entry);
  Acc->addIncoming(Driver->getArg(1), Entry);
  Value *Outcome = B.CreateCall(Step, {Node, Acc}, "outcome");
  Value *Done = B.CreateExtractValue(Outcome, StepDone, "done");
  Node->addIncoming(B.CreateExtractValue(Outcome, StepNode, "next.node"), Loop);
  Value *ValueOrResult = B.CreateExtractValue(Outcome, StepValue, "value");
  Acc->addIncoming(ValueOrResult, Loop);
  B.CreateCondBr(Done, Exit, Loop);
  B.SetInsertPoint(Exit);
  B.CreateRet(ValueOrResult);
  return Driver;
}

struct LowerSingle : ModulePass {
  static char ID;
  LowerSingle() : ModulePass(ID) {}

  bool runOnModule(Module &M) override {
    SmallVector<std::pair<CallBase *, CallBase *>, 4> Eligible;
    visitSites(M, *this, [&](CallBase &Site, CallBase &Self, Loop &Outer, StringRef Reason) {
      if (Reason.empty())
        Reason = checkSingle(Site, Self);
      if (!Reason.empty())
        diagnose("RIST lower-single rejected", Site, Outer, Reason);
      else
        Eligible.emplace_back(&Site, &Self);
    });

    DenseMap<Function *, Function *> Drivers;
    for (auto &Match : Eligible) {
      CallBase &Site = *Match.first;
      Function *Traversal = Site.getCalledFunction();
      Function *&Driver = Drivers[Traversal];
      if (!Driver)
        Driver = makeDriver(*Match.second);
      Site.setCalledFunction(Driver);
      errs() << "RIST lower-single redirected caller=" << Site.getFunction()->getName()
             << " traversal=" << Traversal->getName() << " driver=" << Driver->getName() << "\n";
    }
    return !Eligible.empty();
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<LoopInfoWrapperPass>();
  }
};

char LowerSingle::ID = 0;
static RegisterPass<LowerSingle> Y("rist-lower-single", "Lower a single tail traversal", false, false);

} // namespace rist
