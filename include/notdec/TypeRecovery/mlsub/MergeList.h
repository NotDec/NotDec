// Equivalence classes of type variables selected by the automatic merge pass.
//
// The file is deliberately separate from the checkpoint: it is a user-editable
// input, not a saved graph.  Members use the same stable ValueSelector as the
// checkpoint so a list survives process restarts and can be resolved before the
// type graph exists.  A group means "these values share one type"; direction is
// not part of the format.
#ifndef NOTDEC_TYPERECOVERY_MLSUB_MERGE_LIST_H
#define NOTDEC_TYPERECOVERY_MLSUB_MERGE_LIST_H

#include <string>
#include <vector>

#include <llvm/ADT/StringRef.h>

#include "notdec/TypeRecovery/mlsub/ValueSelector.h"

namespace notdec::mlsub {

struct MergeListGroup {
  // Optional human-readable label.  The reader accepts files without one.
  std::string id;
  // Analysis unit (SCC name) that produced the group.  List mode routes a
  // group to the generator that owns the unit, which also keeps a user merge
  // from silently crossing a level/module boundary.
  std::string unit;
  std::vector<ValueSelector> members;
};

struct MergeList {
  std::vector<MergeListGroup> groups;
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
