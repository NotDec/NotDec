#ifndef _NOTDEC_MLSUB_EVM_STORE_EVIDENCE_H_
#define _NOTDEC_MLSUB_EVM_STORE_EVIDENCE_H_

#include "TypeRecovery/mlsub/Types.h"
#include "notdec-llvm2c/Interface/ExtValuePtr.h"

#include <map>
#include <vector>

namespace llvm {
class Instruction;
class Value;
} // namespace llvm

namespace notdec::mlsub {

struct RecordedStore {
  ExtValuePtr Addr;
  SimpleType ValueTy = nullptr;
  unsigned BitSize = 0;
  llvm::Instruction *Source = nullptr;
};

// EVM semantic passes use this as field evidence after HType has already
// confirmed a buffer field.  It preserves the original store/value pair without
// exposing BinarySub's temporary type nodes past type recovery.
struct EVMStoreEvidence {
  ExtValuePtr Addr;
  llvm::Value *StoredValue = nullptr;
  unsigned BitSize = 0;
  llvm::Instruction *Source = nullptr;
};

/// EVM semantic passes need the original store instructions after BinarySub
/// state has been converted into HType. This is evidence collection only; it
/// does not model aliases or create any pointer-analysis constraints.
struct EVMStoreRecords {
  std::map<ExtValuePtr, std::vector<RecordedStore>> StoresByAddr;
};

} // namespace notdec::mlsub

#endif
