#include "Phases.h"
#include "Traversal.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"

using namespace llvm;

namespace rist {
namespace {

StringRef planSinglePhase(CallBase &Site, ArrayRef<CallBase *> SelfCalls, PhasePlan &Plan) {
  StringRef Reason = checkSingleRecursion(SelfCalls);
  if (!Reason.empty())
    return Reason;
  Reason = checkSingle(Site, *SelfCalls.front());
  if (Reason.empty())
    Plan.Walks.push_back(SelfCalls.front());
  return Reason;
}

// Both the ordered wrapper and the cycle body take root and seed as formals 0 and 1.
StringRef matchPhasePair(FunctionType *Signature, CallInst &First, CallInst &Second,
                         PhasePlan &Plan) {
  Function &F = *First.getFunction();
  for (CallInst *Call : {&First, &Second}) {
    Function *Callee = Call->getCalledFunction();
    if (!Callee || Callee->getFunctionType() != Signature || Call->getFunctionType() != Signature ||
        !simpleCallABI(*Call))
      return "expected direct phase calls with the wrapper signature and supported ABI";
  }
  if (First.getCalledFunction() == Second.getCalledFunction())
    return "expected two distinct phase traversals";
  if (First.getArgOperand(0) != F.getArg(0) || Second.getArgOperand(0) != F.getArg(0))
    return "both phases must take the original root";
  if (First.getArgOperand(1) != F.getArg(1) || Second.getArgOperand(1) != &First)
    return "expected phase 1 to take the original seed and phase 2 to take the phase 1 result";

  for (CallInst *Call : {&First, &Second}) {
    SmallVector<CallBase *, 2> SelfCalls;
    collectSelfCalls(*Call->getCalledFunction(), SelfCalls);
    StringRef Reason = planSinglePhase(*Call, SelfCalls, Plan);
    if (!Reason.empty())
      return Reason;
  }
  return {};
}

bool hasOperands(const Instruction &I, const Value *A, const Value *B) {
  return (I.getOperand(0) == A && I.getOperand(1) == B) ||
         (I.getOperand(0) == B && I.getOperand(1) == A);
}

bool splitOnZero(Function &F, Value *Input, BasicBlock *&Zero, BasicBlock *&Nonzero) {
  BasicBlock &Entry = F.getEntryBlock();
  auto *Br = dyn_cast<BranchInst>(Entry.getTerminator());
  auto *Guard = dyn_cast<ICmpInst>(&Entry.front());
  if (Entry.size() != 2 || !Br || !Br->isConditional() || !Guard ||
      Br->getCondition() != Guard || !Guard->isEquality() ||
      !hasOperands(*Guard, Input, Constant::getNullValue(Input->getType())))
    return false;
  unsigned ZeroIndex = Guard->getPredicate() == ICmpInst::ICMP_EQ ? 0 : 1;
  Zero = Br->getSuccessor(ZeroIndex);
  Nonzero = Br->getSuccessor(1 - ZeroIndex);
  return Zero != Nonzero;
}

bool plainBlocks(const Function &F) {
  for (const BasicBlock &BB : F) {
    if (BB.hasAddressTaken())
      return false;
    for (const Instruction &I : BB)
      if (I.hasMetadata())
        return false;
  }
  return true;
}

bool controlCall(CallBase &Call, FunctionType *Signature) {
  Function *F = Call.getCalledFunction();
  return F && !F->isDeclaration() && F->hasInternalLinkage() && F->getAddressSpace() == 0 &&
         F->getFunctionType() == Signature && Call.getFunctionType() == Signature &&
         simpleFunctionABI(*F) && simpleCallABI(Call) && plainBlocks(*F);
}

// The null edge carries zero to the join. Only the other edge reads field 0.
// The mask may be applied on that edge or immediately after the merging PHI.
StringRef matchEntryBudget(Function &Wrapper, CallBase &Start, PhasePlan &Plan) {
  Value *Root = Wrapper.getArg(0);
  Value *Seed = Wrapper.getArg(1);
  BasicBlock *Zero, *Read;
  if (!plainBlocks(Wrapper))
    return "unsupported budget wrapper block address or metadata";
  if (!splitOnZero(Wrapper, Root, Zero, Read))
    return "expected a null guard before the root budget read";
  auto *ReadBr = dyn_cast<BranchInst>(Read->getTerminator());
  if (!ReadBr || !ReadBr->isUnconditional())
    return "expected the root budget read to branch to the cycle call";
  BasicBlock *Join = ReadBr->getSuccessor(0);
  BasicBlock *ZeroPred = &Wrapper.getEntryBlock();
  if (Zero != Join) {
    auto *ZeroBr = dyn_cast<BranchInst>(Zero->getTerminator());
    if (Zero->size() != 1 || !ZeroBr || !ZeroBr->isUnconditional() ||
        ZeroBr->getSuccessor(0) != Join)
      return "expected an empty null path to the cycle call";
    ZeroPred = Zero;
  }
  if (Wrapper.size() != (Zero == Join ? 3u : 4u) || Join == Read || Start.getParent() != Join)
    return "expected a single guarded root read and cycle call";
  auto *Ret = dyn_cast<ReturnInst>(Join->getTerminator());
  if (!Ret || Start.getNextNode() != Ret || Ret->getReturnValue() != &Start ||
      Start.getArgOperand(0) != Root || Start.getArgOperand(1) != Seed)
    return "expected the wrapper to return cycle(original root, original seed, budget)";
  auto *Phi = dyn_cast<PHINode>(&Join->front());
  Value *ZeroBudget = ConstantInt::get(Seed->getType(), 0);
  if (!Phi || Phi->getNumIncomingValues() != 2 ||
      Phi->getIncomingValueForBlock(ZeroPred) != ZeroBudget)
    return "expected a budget PHI with zero for the null root";
  bool MaskInRead = Start.getArgOperand(2) == Phi;
  if (Read->size() != (MaskInRead ? 4u : 3u) || Join->size() != (MaskInRead ? 3u : 4u))
    return "unexpected instruction or effect in the budget wrapper";
  auto *Field = dyn_cast<GetElementPtrInst>(&Read->front());
  auto *Load = dyn_cast<LoadInst>(Read->front().getNextNode());
  if (!Field || Field->getPointerOperand() != Root || !Field->getSourceElementType()->isStructTy() ||
      Field->getNumIndices() != 2 || !isa<ConstantInt>(Field->getOperand(1)) ||
      !cast<ConstantInt>(Field->getOperand(1))->isZero() ||
      Field->getOperand(2) != ZeroBudget || !Load || !Load->isSimple() ||
      Load->getType() != Seed->getType() || Load->getPointerOperand() != Field)
    return "expected an ordinary i32 budget load from field zero of the original root";
  Value *ReadEdge = Phi->getIncomingValueForBlock(Read);
  auto *Mask = dyn_cast<BinaryOperator>(MaskInRead ? ReadEdge : Start.getArgOperand(2));
  Value *MaskInput = MaskInRead ? static_cast<Value *>(Load) : Phi;
  if (!Mask || Mask->getParent() != (MaskInRead ? Read : Join) ||
      Mask->getOpcode() != Instruction::And || (!MaskInRead && ReadEdge != Load) ||
      !hasOperands(*Mask, MaskInput, ConstantInt::get(Seed->getType(), 3)))
    return "expected the root payload masked with 3 as the cycle budget";
  Plan.BudgetLoad = Load;
  return {};
}

bool decrementsOnce(Value *Next, Value *Budget, BasicBlock *Work) {
  auto *Op = dyn_cast<BinaryOperator>(Next);
  if (!Op || Op->getParent() != Work ||
      (Op->getOpcode() != Instruction::Sub && Op->getOpcode() != Instruction::Add) ||
      Op->hasNoUnsignedWrap() || Op->hasNoSignedWrap())
    return false;
  if (Op->getOpcode() == Instruction::Sub)
    return Op->getOperand(0) == Budget &&
           Op->getOperand(1) == ConstantInt::get(Budget->getType(), 1);
  return hasOperands(*Op, Budget, ConstantInt::getSigned(Budget->getType(), -1));
}

StringRef matchCycle(Function &Wrapper, CallBase &Start, PhasePlan &Plan) {
  Type *I32 = Wrapper.getReturnType();
  auto *Signature = FunctionType::get(I32, {Wrapper.getArg(0)->getType(), I32, I32}, false);
  if (!controlCall(Start, Signature))
    return "expected a direct internal cycle call with supported three-argument ABI";
  StringRef Reason = matchEntryBudget(Wrapper, Start, Plan);
  if (!Reason.empty())
    return Reason;

  Function &Cycle = *Start.getCalledFunction();
  Value *Budget = Cycle.getArg(2);
  BasicBlock *Base, *Work;
  if (Cycle.size() != 3 || !splitOnZero(Cycle, Budget, Base, Work))
    return "expected a zero-budget guard before the two phases";
  auto *BaseRet = dyn_cast<ReturnInst>(Base->getTerminator());
  if (Base->size() != 1 || !BaseRet || BaseRet->getReturnValue() != Cycle.getArg(1))
    return "expected the zero-budget arm to return the incoming seed";
  auto *Ret = dyn_cast<ReturnInst>(Work->getTerminator());
  auto *Back = Ret ? dyn_cast_or_null<CallInst>(Ret->getPrevNode()) : nullptr;
  if (!Back || Ret->getReturnValue() != Back || !controlCall(*Back, Signature) ||
      Back->getCalledFunction() == &Cycle)
    return "expected cycle to directly return a call to a distinct internal re-entry function";
  Value *Next = Back->getArgOperand(2);
  if (!decrementsOnce(Next, Budget, Work))
    return "re-entry budget must be the incoming budget minus one";

  SmallVector<CallInst *, 2> Pair;
  for (Instruction &I : *Work) {
    if (&I == Next || &I == Back || &I == Ret)
      continue;
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call)
      return "unexpected instruction or effect in the cycle body";
    Pair.push_back(Call);
  }
  if (Pair.size() != 2)
    return "expected exactly two phase calls before re-entry";
  Reason = matchPhasePair(Wrapper.getFunctionType(), *Pair[0], *Pair[1], Plan);
  if (!Reason.empty())
    return Reason;
  if (Back->getArgOperand(0) != Cycle.getArg(0) || Back->getArgOperand(1) != Pair[1])
    return "expected re-entry on the original root with the phase 2 result";

  Function &Reenter = *Back->getCalledFunction();
  BasicBlock &Body = Reenter.getEntryBlock();
  auto *Forward = dyn_cast<CallInst>(&Body.front());
  auto *ForwardRet = dyn_cast<ReturnInst>(Body.getTerminator());
  if (Reenter.size() != 1 || Body.size() != 2 || !Forward || !ForwardRet ||
      ForwardRet->getReturnValue() != Forward || Forward->getCalledFunction() != &Cycle ||
      Forward->getFunctionType() != Signature || !simpleCallABI(*Forward))
    return "expected re-entry to directly return a call back to the same cycle function";
  for (Argument &Arg : Reenter.args())
    if (Forward->getArgOperand(Arg.getArgNo()) != &Arg)
      return "re-entry must forward its exact root, seed and budget";
  return {};
}
} // namespace

StringRef planPhases(CallBase &Site, ArrayRef<CallBase *> SelfCalls, PhasePlan &Plan) {
  if (!SelfCalls.empty())
    return planSinglePhase(Site, SelfCalls, Plan);
  Function &Wrapper = *Site.getCalledFunction();
  if (!Wrapper.hasInternalLinkage() || Wrapper.getAddressSpace() != 0 || Wrapper.isVarArg() ||
      Wrapper.arg_size() != 2 || !Wrapper.getArg(0)->getType()->isPointerTy() ||
      !Wrapper.getReturnType()->isIntegerTy(32) || !Wrapper.getArg(1)->getType()->isIntegerTy(32) ||
      Site.getFunctionType() != Wrapper.getFunctionType() || !simpleFunctionABI(Wrapper) ||
      !simpleCallABI(Site))
    return "expected internal C phase wrapper i32 (node pointer, i32 seed) with supported ABI";
  if (CallBase *Start = findThreeArgCall(Wrapper))
    return matchCycle(Wrapper, *Start, Plan);

  BasicBlock &Body = Wrapper.getEntryBlock();
  if (Wrapper.size() != 1 || Body.size() != 3 || Body.hasAddressTaken())
    return "expected a straight-line phase wrapper containing only two calls and a return";
  auto *First = dyn_cast<CallInst>(&Body.front());
  auto *Second = dyn_cast<CallInst>(Body.front().getNextNode());
  auto *Ret = dyn_cast<ReturnInst>(Body.getTerminator());
  if (!First || !Second || !Ret || Ret->hasMetadata())
    return "expected a straight-line phase wrapper containing only two calls and a return";
  if (Ret->getReturnValue() != Second)
    return "expected wrapper to return the phase 2 result directly";
  return matchPhasePair(Wrapper.getFunctionType(), *First, *Second, Plan);
}
} // namespace rist
