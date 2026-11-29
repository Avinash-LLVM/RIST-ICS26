#ifndef RIST_SKEW_H
#define RIST_SKEW_H

#include "llvm/ADT/StringRef.h"

namespace llvm {
class CallBase;
class Function;
class Loop;
}

namespace rist {
struct PointLoop;
constexpr unsigned SkewSpacing = 2;

llvm::StringRef planSkew(llvm::CallBase &Site, llvm::CallBase &Self, llvm::Loop &L,
                         PointLoop &Point);
llvm::Function *makeSkewStep(llvm::CallBase &Self);
} // namespace rist

#endif
