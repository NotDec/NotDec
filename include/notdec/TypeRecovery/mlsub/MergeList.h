// Equivalence classes of type variables selected by the automatic merge pass.
//
// The file is deliberately separate from the checkpoint: it is a user-editable
// input, not a saved graph.  A member is a stable value selector plus an
// optional callsite stack.  The stack is non-empty only for a summary-copy
// variable: the selector names the original IR value, and the stack says which
// instantiation path produced that copy.  A group means "these values share one
// type"; direction is not part of the format.
#ifndef NOTDEC_TYPERECOVERY_MLSUB_MERGE_LIST_H
#define NOTDEC_TYPERECOVERY_MLSUB_MERGE_LIST_H

#include <string>
#include <tuple>
#include <vector>

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>

#include "notdec/TypeRecovery/mlsub/ValueSelector.h"

namespace notdec::mlsub {

// One member of a merge group.  `Callsites` is empty for a value variable and
// holds the outermost-to-innermost callsite chain for an instantiated copy.
// Keeping the chain on the member (instead of inventing a second synthetic key
// namespace) makes the JSON self-describing and lets the runtime resolve the
// copy through the same value selector as the original.
struct MergeListMember {
  ValueSelector Value;
  // Two inline slots cover the common non-nested call; deeper instantiation
  // chains spill to the heap like llvm::SmallVector.
  llvm::SmallVector<std::string, 2> Callsites;

  bool operator<(const MergeListMember &other) const {
    return std::tie(Value, Callsites) <
           std::tie(other.Value, other.Callsites);
  }
  bool operator==(const MergeListMember &other) const {
    return Value == other.Value && Callsites == other.Callsites;
  }
};

struct MergeListGroup {
  // Optional human-readable label.  The reader accepts files without one.
  std::string id;
  // Analysis unit (SCC name) that produced the group.  List mode routes a
  // group to the generator that owns the unit, which also keeps a user merge
  // from silently crossing a level/module boundary.
  std::string unit;
  std::vector<MergeListMember> members;
};

struct MergeList {
  std::vector<MergeListGroup> groups;
};

// A merge-list group after its selectors have been resolved against the
// current module.  Value variables can be merged during Early merge; summary
// copies are merged when the instantiation observer creates them.
struct ResolvedInstantiatedMember {
  MergeListMember Member;
  ExtValuePtr Value;
};

struct ResolvedMergeGroup {
  std::string Id;
  std::vector<ExtValuePtr> Real;
  std::vector<ResolvedInstantiatedMember> Instantiated;
};

// Writer used by automatic mode.  Groups and members should already be in
// canonical order; the writer preserves that order so a re-export is stable.
bool writeMergeList(llvm::StringRef path, const MergeList &list,
                    std::string &Error);

// Reader used by list mode.  Validates only the file shape; resolving the
// selectors against a module and checking level/size is the caller's job.
bool readMergeList(llvm::StringRef path, MergeList &list, std::string &Error);

} // namespace notdec::mlsub

#endif
