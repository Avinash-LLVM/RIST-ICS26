#ifndef RIST_TRAVERSAL_H
#define RIST_TRAVERSAL_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/IRBuilder.h"

namespace llvm {
class CallBase;
class Function;
class Loop;
class Module;
class ModulePass;
}

namespace rist {
using RecursiveSiteVisitor = llvm::function_ref<void(
    llvm::CallBase &, llvm::ArrayRef<llvm::CallBase *>, llvm::Loop &, llvm::StringRef)>;
// Tile discovery also visits ordered-phase and three-argument cycle wrappers.
// An empty self-call list identifies a potential phase wrapper.
void visitRecursiveSites(llvm::Module &M, llvm::ModulePass &Pass, RecursiveSiteVisitor Visit,
                         bool IncludePhaseWrappers = false);
// Append direct self-calls in instruction order and return the total non-debug call count.
unsigned collectSelfCalls(llvm::Function &F, llvm::SmallVectorImpl<llvm::CallBase *> &SelfCalls);
llvm::CallBase *findThreeArgCall(llvm::Function &F);
using SiteVisitor = llvm::function_ref<void(llvm::CallBase &, llvm::CallBase &,
                                            llvm::Loop &, llvm::StringRef)>;
void visitSites(llvm::Module &M, llvm::ModulePass &Pass, SiteVisitor Visit);
llvm::StringRef checkSingleRecursion(llvm::ArrayRef<llvm::CallBase *> SelfCalls);
void diagnose(llvm::StringRef Status, llvm::CallBase &Site, llvm::Loop &Outer,
              llvm::StringRef Reason);
llvm::StringRef checkSingle(llvm::CallBase &Site, llvm::CallBase &Self);
bool simpleFunctionABI(const llvm::Function &F);
bool simpleCallABI(const llvm::CallBase &Call);
llvm::StringRef matchNullGuard(llvm::Function &F, llvm::BasicBlock *&Body, unsigned Blocks = 3);
llvm::Instruction *cloneInstruction(llvm::Instruction &I, llvm::IRBuilder<> &B,
                                    llvm::function_ref<llvm::Value *(llvm::Value *)> Operand);

// A completed step carries its result in the accumulator field.
enum StepField : unsigned { StepDone, StepNode, StepValue };
llvm::Function *makeStep(llvm::CallBase &Self);
} // namespace rist

#endif
