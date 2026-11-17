#ifndef _NOTDEC_MLSUB_TYPES_H_
#define _NOTDEC_MLSUB_TYPES_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "binarysub/binarysub-core.h"

namespace notdec::mlsub {

using binarysub::SimpleType;

struct GenTypesPhaseTiming {
  std::uint64_t WallUs = 0;
  std::uint64_t CpuUs = 0;
  bool CpuAvailable = false;
};

struct GenTypesTiming {
  GenTypesPhaseTiming Prepare;
  GenTypesPhaseTiming Bulk;
  GenTypesPhaseTiming Lower;
  GenTypesPhaseTiming Upper;
  GenTypesPhaseTiming DebugOutput;
};

// bottomUpPhase is split only at existing sequential boundaries. Each phase
// keeps its solver counters so time changes can be compared with recursive
// constraint work instead of only top-level addSubtype calls.
struct BottomUpPhaseTiming {
  std::uint64_t WallUs = 0;
  std::uint64_t CpuUs = 0;
  bool CpuAvailable = false;
  long ResidentRssKb = 0;
  binarysub::ConstraintSolverStats ConstraintStats;
};

// These counters split the expensive policy stages without retaining any
// candidate data after an SCC finishes. WorkItems is the number of entries or
// candidates seen by that subphase; it is only a scale indicator, not a result
// count. The whole structure is populated only with NOTDEC_DIAG=timing.
struct BottomUpSubphaseTiming {
  std::uint64_t WallUs = 0;
  std::uint64_t CpuUs = 0;
  bool CpuAvailable = true;
  std::uint64_t WorkItems = 0;
};

enum class BottomUpStage : std::size_t {
  FunctionNodes,
  VisitorConstraints,
  SccDeferredCalls,
  PNDiffSolve,
  CallInterfaceMerge,
  StructSlotMerge,
  FieldFollowupMerge,
  Overrides,
  SummaryInstantiation,
  PostSummaryDeferredCalls,
  PostSummaryCallInterfaceMerge,
  PostSummaryFieldFollowupMerge,
  Count,
};

enum class BottomUpSubstage : std::size_t {
  DeferredCallSubtype,
  DeferredCallCandidateCollect,
  CallInterfacePlan,
  CallInterfacePrecheck,
  CallInterfaceTransaction,
  StructSlotCandidateCollect,
  StructSlotCandidateApply,
  FieldFollowupCandidateCollect,
  FieldFollowupCandidateApply,
  Count,
};

struct BottomUpTiming {
  std::array<BottomUpPhaseTiming,
             static_cast<std::size_t>(BottomUpStage::Count)>
      Phases;
  std::array<BottomUpSubphaseTiming,
             static_cast<std::size_t>(BottomUpSubstage::Count)>
      Subphases;
  // Cross-SCC summary instantiation reuses the same policy functions. Keep a
  // second aggregate so their work is not silently charged to the main SCC
  // stages with similar names.
  std::array<BottomUpSubphaseTiming,
             static_cast<std::size_t>(BottomUpSubstage::Count)>
      PostSummarySubphases;

  BottomUpPhaseTiming &at(BottomUpStage Stage) {
    return Phases.at(static_cast<std::size_t>(Stage));
  }
  const BottomUpPhaseTiming &at(BottomUpStage Stage) const {
    return Phases.at(static_cast<std::size_t>(Stage));
  }
  BottomUpSubphaseTiming &at(BottomUpSubstage Stage) {
    return Subphases.at(static_cast<std::size_t>(Stage));
  }
  const BottomUpSubphaseTiming &at(BottomUpSubstage Stage) const {
    return Subphases.at(static_cast<std::size_t>(Stage));
  }
  BottomUpSubphaseTiming &atPostSummary(BottomUpSubstage Stage) {
    return PostSummarySubphases.at(static_cast<std::size_t>(Stage));
  }
  const BottomUpSubphaseTiming &atPostSummary(BottomUpSubstage Stage) const {
    return PostSummarySubphases.at(static_cast<std::size_t>(Stage));
  }
};

// This control-flow signal unwinds the pass pipeline before an incomplete type
// map reaches lowering or an output backend. main translates it to exit 75.
class SimplifyDiagnosticStop final : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};


#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
// One origin id space per recovery.  instantiate_type_graph copies types (and
// the origins carried on them) from one SCC into another, so a per-generator
// table would let a foreign id be read against the wrong kind table.  The
// description/kind tables are shared, so a type instantiated into another SCC
// never carries an id that would be read against the wrong table.
struct BoundOriginTable {
  std::vector<std::string> Descriptions;
  std::vector<std::uint8_t> Kinds;
};
#endif

} // namespace notdec::mlsub

#endif
