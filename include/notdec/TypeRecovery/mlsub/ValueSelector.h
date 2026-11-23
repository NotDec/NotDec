// Stable, pointer-free identifiers for the IR values that back type variables.
//
// The checkpoint codec needs them to rebind a saved graph to a freshly parsed
// module; the interactive merge list needs the same identity before any graph
// exists.  Keeping one selector definition here avoids a second, subtly
// different "stable id" scheme in the front end.
#ifndef NOTDEC_TYPERECOVERY_MLSUB_VALUE_SELECTOR_H
#define NOTDEC_TYPERECOVERY_MLSUB_VALUE_SELECTOR_H

#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include <llvm/ADT/ArrayRef.h>

#include "notdec-backends/Core/ExtValuePtr.h"

namespace llvm {
class Module;
}

namespace notdec::mlsub {

// One alternative per ExtValuePtr kind.  The numeric values are part of the
// checkpoint wire format and the merge-list file format; do not renumber them.
enum class ValueSelectorKind : std::uint8_t {
  LLVMValue = 1,
  ReturnValue = 2,
  UConstant = 3,
  ConstantAddr = 4,
  StackObject = 5,
  HeapObject = 6,
};

// The stable text is human-readable and already used by SelectableValues.txt.
// `kind` and `type` stay separate so an accidental textual collision cannot
// turn one ExtValuePtr alternative into another.
struct ValueSelector {
  ValueSelectorKind kind = ValueSelectorKind::LLVMValue;
  std::string stable;
  std::string type;

  bool operator<(const ValueSelector &other) const {
    return std::tie(kind, stable, type) <
           std::tie(other.kind, other.stable, other.type);
  }
  bool operator==(const ValueSelector &other) const {
    return kind == other.kind && stable == other.stable && type == other.type;
  }
};

// Build a selector for a value that is already known to be valid.  Returns
// false and sets Error for a null/unknown alternative instead of aborting, so
// callers can decide whether a bad selector is a checkpoint failure or a user
// configuration error.
bool tryMakeValueSelector(const ExtValuePtr &value, ValueSelector &selector,
                          std::string &Error);

// Equality of the variant alternatives, including the pointer identity that
// ExtValuePtr's operator< uses.
bool sameExtValue(const ExtValuePtr &left, const ExtValuePtr &right);

// Resolve a batch of selectors against the current module.  The module scan is
// shared by the checkpoint loader and the merge-list loader; the former turns
// an error into a checkpoint abort, the latter into a user-facing message.
// Resolved values are returned in the same order as `selectors`.
bool tryResolveValueSelectors(const llvm::Module &module,
                              llvm::ArrayRef<ValueSelector> selectors,
                              std::vector<ExtValuePtr> &resolved,
                              std::string &Error);

// 宽松解析：只按 (kind, stable) 匹配，`type` 只作为一致性检查。
//
// 用途是跨"结构相同但类型名不同"的两份 IR：例如 debug IR 和去掉 debug、
// 匿名化聚合类型名后的黑盒 IR。`stable` 来自 IR 结构（全局名、函数名 +
// 指令序号/名字），不含元数据 id，所以这种场景下是稳定的。
//
// `TypeMismatches` 收集 type 文本不一致的 stable 串，调用方决定是告警还是
// 忽略；解析不到或出现歧义仍然返回 false 并设置 Error。
bool tryResolveValueSelectorsByStableKey(
    const llvm::Module &module, llvm::ArrayRef<ValueSelector> selectors,
    std::vector<ExtValuePtr> &resolved, std::vector<std::string> &TypeMismatches,
    std::string &Error);

} // namespace notdec::mlsub

#endif
