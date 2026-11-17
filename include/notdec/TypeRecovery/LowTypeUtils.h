#ifndef _NOTDEC_LOWTYPEUTILS_H
#define _NOTDEC_LOWTYPEUTILS_H

#include <cassert>
#include <iostream>
#include <string>

#include "binarysub/LowTy.h"

namespace llvm {
class LLVMContext;
class Type;
} // namespace llvm

// The LowTy lattice vocabulary (PtrOrNum/PNTy) lives in binarysub's
// notdec::retypd namespace, so these LLVM-type bridges stay there too.  Moving
// them to notdec would collide with notdec::getSize(llvm::Type*, unsigned),
// the backend's slightly different size helper.
namespace notdec::retypd {

unsigned getSize(llvm::Type *Ty, unsigned PointerSize);

llvm::Type *Elem2LLVMType(llvm::LLVMContext &Ctx, std::string a,
                          unsigned Size);
std::string llvmType2Elem(llvm::Type *T);
PtrOrNum fromLLVMTy(llvm::Type *LowTy, long PointerSize);
bool isPtrOrNum(llvm::Type *LowTy, long PointerSize);
PNTy makePNTyFromLLVMType(llvm::Type *Ty, unsigned PointerSize);

} // namespace notdec::retypd
#endif
