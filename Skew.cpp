#include "Skew.h"
#include "PointLoop.h"
#include "Traversal.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"

using namespace llvm;

namespace rist {
namespace {
enum Role : unsigned { Reader = 0, Writer = 1, Suffix = 2 };
enum Field : unsigned { Payload, Tag, Next, Publish };

struct SharedAccess {
  GlobalVariable *Slot = nullptr;
  StoreInst *Store = nullptr;
  unsigned NodeAlignment = 1;
};

// Match the load together with its address in the same block. The exact
// instruction counts below then account for both instructions of each pair.
bool fieldLoad(Value *V, BasicBlock *BB, Argument *Node, Field Index) {
  auto *Read = dyn_cast<LoadInst>(V);
  if (!Read || !Read->isSimple() || Read->getParent() != BB)
    return false;
  auto *GEP = dyn_cast<GetElementPtrInst>(Read->getPointerOperand());
  if (!GEP || GEP->getParent() != BB || GEP->getPointerOperand() != Node ||
      GEP->getNumIndices() != 2)
    return false;
  auto *Zero = dyn_cast<ConstantInt>(GEP->getOperand(1));
  auto *Number = dyn_cast<ConstantInt>(GEP->getOperand(2));
  return Zero && Zero->isZero() && Number && Number->equalsInt(Index);
}

StringRef matchUpdate(SwitchInst &Switch, CallBase &Self) {
  BasicBlock *BB = Switch.getParent();
  Argument *Node = Self.getFunction()->getArg(0);
  if (!fieldLoad(Switch.getCondition(), BB, Node, Tag))
    return "expected a switch on the immutable role field";

  enum { FromSeed = 1, FromPayload = 2 };
  DenseMap<Value *, unsigned> Inputs;
  Inputs[Self.getFunction()->getArg(1)] = FromSeed;
  LoadInst *PayloadRead = nullptr;
  unsigned Operations = 0;
  for (Instruction &I : *BB) {
    if (&I == &Switch || &I == Switch.getCondition() || isa<GetElementPtrInst>(I))
      continue;
    if (auto *Read = dyn_cast<LoadInst>(&I)) {
      if (PayloadRead || !fieldLoad(Read, BB, Node, Payload))
        return "expected one ordinary payload load in the role dispatch";
      PayloadRead = Read;
      Inputs[Read] = FromPayload;
    } else if (auto *Op = dyn_cast<BinaryOperator>(&I)) {
      StringRef Reason = checkWrappingArithmetic(*Op);
      if (!Reason.empty())
        return Reason;
      unsigned Used = 0;
      for (Value *V : Op->operands()) {
        if (!isa<ConstantInt>(V) && !Inputs.count(V))
          return "unsupported operand in shared-link traversal arithmetic";
        Used |= Inputs.lookup(V);
      }
      Inputs[Op] = Used;
      ++Operations;
    } else {
      return "unexpected instruction or effect in the role dispatch";
    }
  }
  if (!PayloadRead || BB->size() != 5 + Operations ||
      Inputs.lookup(Self.getArgOperand(1)) != (FromSeed | FromPayload))
    return "expected an update from the incoming seed and payload before the role switch";
  return {};
}

StringRef matchWalk(CallBase &Site, CallBase &Self, SharedAccess &Access) {
  Function &F = *Self.getFunction();
  if (!F.hasInternalLinkage() || F.getAddressSpace() != 0 || F.isVarArg() || F.arg_size() != 2 ||
      !F.getReturnType()->isIntegerTy(32) || F.getArg(1)->getType() != F.getReturnType() ||
      Site.getFunctionType() != F.getFunctionType() || Self.getFunctionType() != F.getFunctionType() ||
      !simpleFunctionABI(F) || !simpleCallABI(Site) || !simpleCallABI(Self))
    return "unsupported shared-link traversal signature or call ABI";
  Argument *Node = F.getArg(0);
  auto *Ptr = dyn_cast<PointerType>(Node->getType());
  auto *Ty = Ptr ? dyn_cast<StructType>(Ptr->getElementType()) : nullptr;
  if (!Ty || Ptr->getAddressSpace() != 0 || Ty->isOpaque() || Ty->isPacked() ||
      Ty->getNumElements() != 4 || !Ty->getElementType(Payload)->isIntegerTy(32) ||
      !Ty->getElementType(Tag)->isIntegerTy(32) || Ty->getElementType(Next) != Ptr ||
      Ty->getElementType(Publish) != Ptr)
    return "expected an unpacked {i32, i32, node*, node*} shared-link node";
  for (BasicBlock &BB : F) {
    if (BB.hasAddressTaken())
      return "address-taken shared-link traversal block";
    for (Instruction &I : BB)
      if (I.hasMetadata())
        return "unsupported instruction metadata";
  }
  BasicBlock *Dispatch;
  StringRef Reason = matchNullGuard(F, Dispatch, 7);
  if (!Reason.empty())
    return Reason;
  auto *Switch = dyn_cast<SwitchInst>(Dispatch->getTerminator());
  if (!Switch || !Switch->getCondition()->getType()->isIntegerTy(32) || Switch->getNumCases() != 2)
    return "expected reader and writer cases and a default suffix";
  Reason = matchUpdate(*Switch, Self);
  if (!Reason.empty())
    return Reason;

  auto arm = [&](Role R) {
    auto *TagValue = ConstantInt::get(Type::getInt32Ty(F.getContext()), R);
    return Switch->findCaseValue(TagValue)->getCaseSuccessor();
  };
  BasicBlock *Read = arm(Reader), *Write = arm(Writer), *Tail = Switch->getDefaultDest();
  BasicBlock *Join = Self.getParent();
  auto *Phi = dyn_cast<PHINode>(Self.getArgOperand(0));
  auto *Ret = dyn_cast<ReturnInst>(Join->getTerminator());
  if (!Phi || Phi->getParent() != Join || Phi->getNumIncomingValues() != 3 ||
      Join->size() != 3 || !Ret || Ret->getReturnValue() != &Self || Read == Write ||
      Read == Tail || Write == Tail)
    return "expected three distinct role arms joining at one directly returned self-call";
  for (BasicBlock *BB : {Read, Write, Tail}) {
    auto *Br = dyn_cast<BranchInst>(BB->getTerminator());
    if (!Br || !Br->isUnconditional() || Br->getSuccessor(0) != Join)
      return "expected all role arms to branch directly to the tail call";
  }
  auto *SharedRead = dyn_cast<LoadInst>(Phi->getIncomingValueForBlock(Read));
  if (Read->size() != 2 || !SharedRead || SharedRead->getParent() != Read || !SharedRead->isSimple())
    return "reader must follow its one ordinary shared load";
  Access.Slot = dyn_cast<GlobalVariable>(SharedRead->getPointerOperand());
  if (!Access.Slot || Access.Slot->getValueType() != Ptr || Access.Slot->isConstant() ||
      !localObject(*Access.Slot))
    return "expected a defined local mutable node pointer slot";
  if (Tail->size() != 3 || !fieldLoad(Phi->getIncomingValueForBlock(Tail), Tail, Node, Next))
    return "suffix must follow only its immutable next field";
  Value *WriterNext = Phi->getIncomingValueForBlock(Write);
  if (Write->size() != 6 || !fieldLoad(WriterNext, Write, Node, Next) ||
      Write->getTerminator()->getPrevNode() != WriterNext)
    return "expected a single publication followed by the writer's immutable next load";
  for (Instruction &I : *Write)
    if (auto *Store = dyn_cast<StoreInst>(&I))
      Access.Store = Store;
  if (!Access.Store || !Access.Store->isSimple() || Access.Store->getPointerOperand() != Access.Slot ||
      !fieldLoad(Access.Store->getValueOperand(), Write, Node, Publish))
    return "writer must store its immutable publish field directly to the reader's slot";

  const DataLayout &DL = Site.getModule()->getDataLayout();
  for (BasicBlock *BB : {Dispatch, Write, Tail})
    for (Instruction &I : *BB)
      if (auto *Load = dyn_cast<LoadInst>(&I)) {
        Reason = checkFieldRead(*Load, DL, Ty, Access.NodeAlignment);
        if (!Reason.empty())
          return Reason;
      }
  return {};
}

StringRef checkSlotUses(const SharedAccess &Access) {
  GlobalVariable &Slot = *Access.Slot;
  Module &M = *Slot.getParent();
  // Assembly can name an internal symbol without an LLVM operand.
  if (!M.getModuleInlineAsm().empty())
    return "unproved assembly access to the shared slot";
  for (Function &F : M)
    for (Instruction &I : instructions(F)) {
      auto *Call = dyn_cast<CallBase>(&I);
      if (Call && Call->isInlineAsm())
        return "unproved assembly access to the shared slot";
    }

  const DataLayout &DL = M.getDataLayout();
  unsigned SlotAlign = objectAlignment(Slot, DL);
  for (User *U : Slot.users()) {
    unsigned Align;
    if (U == Access.Store) {
      Align = Access.Store->getAlignment();
    } else {
      auto *Load = dyn_cast<LoadInst>(U);
      if (!Load || Load->getPointerOperand() != &Slot || !Load->isSimple() || Load->hasMetadata())
        return "shared slot address escapes or has an unaccounted access";
      Align = Load->getAlignment();
    }
    if ((Align ? Align : DL.getABITypeAlignment(Slot.getValueType())) > SlotAlign)
      return "shared slot access alignment is not proved";
  }
  return {};
}

// Publication edges can cycle: a writer stores that pointer, but follows Next.
// Suffix Next edges must form finite chains. Cache their lengths independently.
class Graph {
  StructType *Node;
  const DataLayout &DL;
  unsigned Alignment;
  SmallPtrSet<GlobalVariable *, 16> Writers;
  DenseMap<GlobalVariable *, uint32_t> SuffixLengths;

  bool immutableNode(GlobalVariable *G) const {
    return G && G->getValueType() == Node && G->isConstant() && localObject(*G);
  }

  StringRef nodeRole(GlobalVariable *G, Role &R) const {
    if (!immutableNode(G))
      return "expected a direct pointer to a defined immutable shared-link node";
    if (objectAlignment(*G, DL) < Alignment)
      return "node object alignment is not proved";
    Constant *Init = G->getInitializer();
    if (!isa_and_nonnull<ConstantInt>(Init->getAggregateElement(Payload)))
      return "node payload is not a defined integer literal";
    auto *TagValue = dyn_cast_or_null<ConstantInt>(Init->getAggregateElement(Tag));
    if (!TagValue || TagValue->getValue().ugt(Suffix))
      return "expected a literal reader, writer or suffix role";
    R = static_cast<Role>(TagValue->getZExtValue());
    for (Field Index : {Next, Publish}) {
      Constant *Link = Init->getAggregateElement(Index);
      if (!isa_and_nonnull<ConstantPointerNull>(Link) &&
          !immutableNode(dyn_cast_or_null<GlobalVariable>(Link)))
        return "expected null or a direct immutable node pointer in each link field";
    }
    return {};
  }

  StringRef suffix(Constant *Link) {
    SmallVector<GlobalVariable *, 16> Path;
    uint32_t Length = 0;
    while (!isa<ConstantPointerNull>(Link)) {
      auto *G = dyn_cast<GlobalVariable>(Link);
      Role R;
      StringRef Reason = nodeRole(G, R);
      if (!Reason.empty())
        return Reason;
      if (R != Suffix)
        return "writer next must lead only through suffix nodes to null";
      auto Insert = SuffixLengths.try_emplace(G, 0);
      if (!Insert.second) {
        Length = Insert.first->second;
        if (!Length)
          return "cycle in immutable shared-link suffix";
        break;
      }
      Path.push_back(G);
      Link = G->getInitializer()->getAggregateElement(Next);
    }
    // Last base-case round = suffix length + 2 + maximum lane offset.
    // The latch computes round + 1 even on the final scan.
    constexpr uint32_t MaxLength = UINT32_MAX - 3 - SkewSpacing * (TileSize - 1);
    for (GlobalVariable *G : llvm::reverse(Path)) {
      if (Length == MaxLength)
        return "skewed round increment exceeds the i32 range";
      SuffixLengths[G] = ++Length;
    }
    return {};
  }

public:
  Graph(const SharedAccess &Access)
      : Node(cast<StructType>(Access.Slot->getValueType()->getPointerElementType())),
        DL(Access.Slot->getParent()->getDataLayout()), Alignment(Access.NodeAlignment) {}

  StringRef writers(Constant *Link) {
    while (true) {
      auto *G = dyn_cast<GlobalVariable>(Link);
      if (!G)
        return "shared initializer and published pointers must point directly to a writer";
      Role R;
      StringRef Reason = nodeRole(G, R);
      if (!Reason.empty())
        return Reason;
      if (R != Writer)
        return "shared initializer and published pointers must point directly to a writer";
      if (!Writers.insert(G).second)
        return {};
      Constant *Init = G->getInitializer();
      Reason = suffix(Init->getAggregateElement(Next));
      if (!Reason.empty())
        return Reason;
      Link = Init->getAggregateElement(Publish);
    }
  }

  StringRef entry(Constant *Root, bool NeedReader) {
    if (isa_and_nonnull<ConstantPointerNull>(Root))
      return NeedReader ? "selected root must be a nonnull reader" : "";
    Role R;
    StringRef Reason = nodeRole(dyn_cast_or_null<GlobalVariable>(Root), R);
    if (!Reason.empty())
      return Reason;
    if (NeedReader && R != Reader)
      return "selected root must be a nonnull reader";
    if (R == Writer)
      return writers(Root);
    if (R == Suffix)
      return suffix(Root);
    return {};
  }

  StringRef roots(const PointLoop &P, bool NeedReader) {
    unsigned Count;
    StringRef Reason = proveRootTable(P, Count);
    if (!Reason.empty())
      return Reason;
    Constant *Table = P.Roots->getInitializer();
    if (Count && isa<ConstantAggregateZero>(Table))
      return entry(Constant::getNullValue(P.RootLoad->getType()), NeedReader);
    for (unsigned I = 0; I < Count; ++I) {
      Reason = entry(Table->getAggregateElement(I), NeedReader);
      if (!Reason.empty())
        return Reason;
    }
    return {};
  }
};

// Other scalar entries can reach the very same store with a different node.
// Also accept other canonical point sites, including ones that will stay scalar.
StringRef checkOtherEntries(Function &F, CallBase &Site, CallBase &Self, Graph &G) {
  for (Use &U : F.uses()) {
    auto *Call = dyn_cast<CallBase>(U.getUser());
    if (!Call || !Call->isCallee(&U) || Call->getFunctionType() != F.getFunctionType() ||
        !simpleCallABI(*Call))
      return "shared-link traversal has an indirect or unsupported use";
    if (Call == &Site || Call == &Self)
      continue;
    if (!isa<ConstantInt>(Call->getArgOperand(1)))
      return "unproved seed at another shared-link traversal entry";
    StringRef Reason;
    if (auto *Root = dyn_cast<Constant>(Call->getArgOperand(0))) {
      Reason = G.entry(Root, false);
    } else {
      DominatorTree DT(*Call->getFunction());
      LoopInfo Loops(DT);
      Loop *L = Loops.getLoopFor(Call->getParent());
      PointLoop Other{};
      if (!L || !matchPointLoop(*Call, *L, Other).empty())
        return "unproved root at another shared-link traversal entry";
      Reason = G.roots(Other, false);
    }
    if (!Reason.empty())
      return Reason;
  }
  return {};
}
} // namespace

StringRef planSkew(CallBase &Site, CallBase &Self, Loop &L, PointLoop &P) {
  SharedAccess Access{};
  StringRef Reason = matchWalk(Site, Self, Access);
  if (Reason.empty())
    Reason = matchPointLoop(Site, L, P);
  if (Reason.empty())
    Reason = checkSlotUses(Access);
  if (!Reason.empty())
    return Reason;
  Graph G(Access);
  Reason = G.roots(P, true);
  if (Reason.empty())
    Reason = G.writers(Access.Slot->getInitializer());
  if (Reason.empty())
    Reason = checkOtherEntries(*Self.getFunction(), Site, Self, G);
  return Reason;
}
} // namespace rist
