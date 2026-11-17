// Declarations shared by the ConstraintsGenerator translation units.
// The merge-policy support (audit/scope switches and their helpers) and the
// call/struct-pointer merge policies were split out of the 5k-line generator;
// these names are internal to src/TypeRecovery/mlsub and are not installed.
#ifndef NOTDEC_TYPERECOVERY_MLSUB_CONSTRAINTSGENERATOR_INTERNAL_H
#define NOTDEC_TYPERECOVERY_MLSUB_CONSTRAINTSGENERATOR_INTERNAL_H

#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"

#include <llvm/ADT/StringRef.h>
#include <optional>
#include <string>
#include <vector>

namespace notdec::mlsub {

// Merge diagnostics keep the historical stderr/event-log selector.
bool frameVetoDiagEnabled();

// Layout overlap mode (NOTDEC_LAYOUT_OVERLAP_MODE) is process-wide.
int layoutOverlapMode();

std::string formatStructFieldSlicesForTrace(
    const std::optional<std::vector<ConstraintsGenerator::StructFieldSlice>>
        &Slices);

namespace cg_detail {

enum class MergeAuditMode { Off, Stderr, EventLog, Both };

// ---- Per-function merge-policy scope (NOTDEC_MERGE_SCOPE_*) --------------
// Parsed once per process.  See diagEnabled() in ConstraintsGenerator.h and log
// 176 §5.1 (function axis) / log 187.
enum class MergeScopeMode { Off, Skip, Strict };

struct MergeFunctionScopeConfig {
  bool Active = false;
  MergeScopeMode Mode = MergeScopeMode::Off;
  unsigned Policies = 0;
  std::vector<std::string> Patterns;
  // Call-slot only: which slots the scope applies to (argN / ret).  Empty means
  // every slot, i.e. the whole-function behaviour of log 187.  Added for log
  // 195's "which parameter carries the implicit +0" experiment: the bad pair on
  // O0/cp is one actual/formal merge at one argument position, so the function
  // axis alone cannot isolate it (scope-f2-scratch-skip loses too much).
  std::vector<std::string> Slots;
  bool Diag = false;
};

MergeAuditMode mergeAuditMode();

unsigned mergeScopePolicyBit(ConstraintsGenerator::MergeScopePolicy Policy);

const MergeFunctionScopeConfig &mergeFunctionScopeConfig();

bool globMatch(llvm::StringRef Pattern, llvm::StringRef Name);

} // namespace cg_detail
} // namespace notdec::mlsub

#endif
