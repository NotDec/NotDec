
#include <cstdlib>

#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubRecovery.h"
#include "Utils/CallGraphDotInfo.h"
#include "binarysub/LogDir.h"
#include "binarysub/binarysub-core.h"
#include "binarysub/binarysub-primitive-semantics.h"
#include "binarysub/binarysub.h"
#include "binarysub/HType.h"
#include "notdec/TypeRecovery/mlsub/HTypeDebug.h"
#include "notdec/TypeRecovery/mlsub/HTypeNormalize.h"
#include "notdec/TypeRecovery/mlsub/AllocatorBoundaryAnalysis.h"
#include "notdec/TypeRecovery/mlsub/PolymorphicMarking.h"
#include "notdec/TypeRecovery/mlsub/Metadata.h"
#include "notdec/TypeRecovery/mlsub/MLsubInternal.h"
#include "notdec/TypeRecovery/mlsub/PolymorphicPositions.h"
#include "binarysub/TypeBuilder.h"
#include "notdec/TypeRecovery/LowTypeUtils.h"
#include "Utils/Files.h"
#include "Utils/WorkDir.h"


#include <cassert>
#include <execinfo.h>
#include <llvm/IR/AssemblyAnnotationWriter.h>
#include <llvm/Support/GraphWriter.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/FormattedStream.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/SHA256.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <tuple>
#include <unistd.h>
#include <vector>

using namespace llvm;

#define DEBUG_TYPE "mlsub_generator"

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif

namespace notdec::mlsub {


bool diagEnabled(llvm::StringRef Name) {
  return binarysub::diag_enabled(Name.str().c_str());
}

// Ablation switch NOTDEC_MEM_PTR_SINGLE=covariant|contravariant: keep only a
// single pointer parameter.  Every memory access then contributes the accessed
// type to that one slot instead of to a separate read or write half, so the
// pointer type carries a single variance (see ptrVariance in
// binarysub/src/binarysub-core.cpp, which propagates the halves accordingly).
// Unset keeps the read/write split, so the default configuration is untouched.
enum class PtrSingleMode { Off, Covariant, Contravariant };

static PtrSingleMode ptrSingleMode() {
  static const PtrSingleMode Mode = [] {
    const char *Value = std::getenv("NOTDEC_MEM_PTR_SINGLE");
    if (Value == nullptr) {
      return PtrSingleMode::Off;
    }
    const std::string Text(Value);
    if (Text == "covariant") {
      return PtrSingleMode::Covariant;
    }
    if (Text == "contravariant") {
      return PtrSingleMode::Contravariant;
    }
    return PtrSingleMode::Off;
  }();
  return Mode;
}

// Store=true for a write access: the split design emits a PtrStore capability,
// the single-parameter modes emit the one slot they keep for both directions.
binarysub::SimpleType ptrAccessCapability(binarysub::SimpleType To,
                                          unsigned BitSize, bool Store) {
  switch (ptrSingleMode()) {
  case PtrSingleMode::Covariant:
    return binarysub::make_ptr_load(To, BitSize);
  case PtrSingleMode::Contravariant:
    return binarysub::make_ptr_store(To, BitSize);
  case PtrSingleMode::Off:
    break;
  }
  return Store ? binarysub::make_ptr_store(To, BitSize)
               : binarysub::make_ptr_load(To, BitSize);
}


static_assert(sizeof(ExtValuePtr) > 2 * sizeof(void *),
              "ExtValuePtr became small enough to revisit inline value handles");


// Bottom-up is currently serialized, but keep diagnostic state outside
// ConstraintsGenerator so enabling diagnostics cannot perturb its layout.
// Thread-local storage also keeps the context independent if SCC processing
// is parallelized later.
thread_local BottomUpTiming *ActiveBottomUpTimingContext = nullptr;
thread_local bool ActiveBottomUpPostSummaryContext = false;


std::uint64_t timevalToUs(const timeval &Time) {
  return static_cast<std::uint64_t>(Time.tv_sec) * 1000000 +
         static_cast<std::uint64_t>(Time.tv_usec);
}

ProcessCpuSnapshot currentProcessCpuTime() {
  rusage Usage{};
  if (getrusage(RUSAGE_SELF, &Usage) != 0) {
    return {};
  }
  return {.TotalUs = timevalToUs(Usage.ru_utime) +
                     timevalToUs(Usage.ru_stime),
          .Available = true};
}

GenTypesPhaseTiming finishGenTypesPhase(
    GenTypesClock::time_point WallStart, const ProcessCpuSnapshot &CpuStart) {
  const auto WallUs = std::chrono::duration_cast<std::chrono::microseconds>(
                          GenTypesClock::now() - WallStart)
                          .count();
  if (!CpuStart.Available) {
    return {.WallUs = static_cast<std::uint64_t>(WallUs)};
  }
  const auto CpuEnd = currentProcessCpuTime();
  const bool CpuAvailable =
      CpuEnd.Available && CpuEnd.TotalUs >= CpuStart.TotalUs;
  return {.WallUs = static_cast<std::uint64_t>(WallUs),
          .CpuUs = CpuAvailable ? CpuEnd.TotalUs - CpuStart.TotalUs : 0,
          .CpuAvailable = CpuAvailable};
}

std::string formatAverageCores(const GenTypesPhaseTiming &Timing) {
  if (!Timing.CpuAvailable || Timing.WallUs == 0) {
    return "unavailable";
  }
  std::ostringstream Out;
  Out << std::fixed << std::setprecision(2)
      << static_cast<double>(Timing.CpuUs) /
             static_cast<double>(Timing.WallUs);
  return Out.str();
}

void printGenTypesTimingFields(const GenTypesPhaseTiming &Timing) {
  llvm::errs() << " wall_ms=" << Timing.WallUs / 1000 << " cpu_ms=";
  if (!Timing.CpuAvailable) {
    llvm::errs() << "unavailable avg_cores=unavailable";
    return;
  }
  llvm::errs() << Timing.CpuUs / 1000
               << " avg_cores=" << formatAverageCores(Timing);
}

long currentResidentRssKb() {
  std::ifstream Statm("/proc/self/statm");
  long VirtualPages = 0;
  long ResidentPages = 0;
  if (!(Statm >> VirtualPages >> ResidentPages)) {
    return 0;
  }
  return ResidentPages * (sysconf(_SC_PAGESIZE) / 1024);
}

void addGenTypesPhaseTiming(GenTypesPhaseTiming &Total,
                            const GenTypesPhaseTiming &Current) {
  Total.WallUs += Current.WallUs;
  Total.CpuUs += Current.CpuUs;
  Total.CpuAvailable = Total.CpuAvailable && Current.CpuAvailable;
}

void addGenTypesTiming(GenTypesTiming &Total, const GenTypesTiming &Current) {
  addGenTypesPhaseTiming(Total.Prepare, Current.Prepare);
  addGenTypesPhaseTiming(Total.Bulk, Current.Bulk);
  addGenTypesPhaseTiming(Total.Lower, Current.Lower);
  addGenTypesPhaseTiming(Total.Upper, Current.Upper);
  addGenTypesPhaseTiming(Total.DebugOutput, Current.DebugOutput);
}


BottomUpPhaseStart startBottomUpPhase(bool Enabled) {
  return {.Wall = GenTypesClock::now(),
          .Cpu = Enabled ? currentProcessCpuTime() : ProcessCpuSnapshot{}};
}

BottomUpPhaseTiming finishBottomUpPhase(
    const BottomUpPhaseStart &Start,
    const binarysub::ConstraintSolverStats &Stats, bool Enabled) {
  if (!Enabled) {
    return {};
  }
  const auto Basic = finishGenTypesPhase(Start.Wall, Start.Cpu);
  return {.WallUs = Basic.WallUs,
          .CpuUs = Basic.CpuUs,
          .CpuAvailable = Basic.CpuAvailable,
          .ResidentRssKb = currentResidentRssKb(),
          .ConstraintStats = Stats};
}

void recordBottomUpSubphase(BottomUpTiming *Timing, BottomUpSubstage Stage,
                            const BottomUpPhaseStart &Start,
                            std::uint64_t WorkItems, bool PostSummary) {
  if (Timing == nullptr) {
    return;
  }
  const auto Basic = finishGenTypesPhase(Start.Wall, Start.Cpu);
  auto &Dst = PostSummary ? Timing->atPostSummary(Stage) : Timing->at(Stage);
  Dst.WallUs += Basic.WallUs;
  Dst.CpuUs += Basic.CpuUs;
  Dst.CpuAvailable = Dst.CpuAvailable && Basic.CpuAvailable;
  Dst.WorkItems += WorkItems;
}

void addConstraintSolverStats(binarysub::ConstraintSolverStats &Total,
                              const binarysub::ConstraintSolverStats &Current) {
  Total.constrainCalls += Current.constrainCalls;
  Total.mergeVariableCalls += Current.mergeVariableCalls;
  Total.constraintTasksEnqueued += Current.constraintTasksEnqueued;
  Total.constraintTasksPopped += Current.constraintTasksPopped;
  Total.constraintTasksProcessed += Current.constraintTasksProcessed;
  Total.mergeTasksEnqueued += Current.mergeTasksEnqueued;
  Total.mergeTasksPopped += Current.mergeTasksPopped;
  Total.mergeTasksProcessed += Current.mergeTasksProcessed;
  Total.upperBoundsAdded += Current.upperBoundsAdded;
  Total.lowerBoundsAdded += Current.lowerBoundsAdded;
  Total.directVariableEdgeFastPathHits +=
      Current.directVariableEdgeFastPathHits;
  Total.maxConstraintWorklistDepth =
      std::max(Total.maxConstraintWorklistDepth,
               Current.maxConstraintWorklistDepth);
  Total.maxMergeWorklistDepth =
      std::max(Total.maxMergeWorklistDepth, Current.maxMergeWorklistDepth);
}

void addBottomUpTiming(BottomUpTiming &Total, const BottomUpTiming &Current) {
  for (std::size_t I = 0; I < Total.Phases.size(); ++I) {
    auto &Dst = Total.Phases[I];
    const auto &Src = Current.Phases[I];
    Dst.WallUs += Src.WallUs;
    Dst.CpuUs += Src.CpuUs;
    Dst.CpuAvailable = Dst.CpuAvailable && Src.CpuAvailable;
    Dst.ResidentRssKb = std::max(Dst.ResidentRssKb, Src.ResidentRssKb);
    addConstraintSolverStats(Dst.ConstraintStats, Src.ConstraintStats);
  }
  for (std::size_t I = 0; I < Total.Subphases.size(); ++I) {
    auto &Dst = Total.Subphases[I];
    const auto &Src = Current.Subphases[I];
    Dst.WallUs += Src.WallUs;
    Dst.CpuUs += Src.CpuUs;
    Dst.CpuAvailable = Dst.CpuAvailable && Src.CpuAvailable;
    Dst.WorkItems += Src.WorkItems;
  }
  for (std::size_t I = 0; I < Total.PostSummarySubphases.size(); ++I) {
    auto &Dst = Total.PostSummarySubphases[I];
    const auto &Src = Current.PostSummarySubphases[I];
    Dst.WallUs += Src.WallUs;
    Dst.CpuUs += Src.CpuUs;
    Dst.CpuAvailable = Dst.CpuAvailable && Src.CpuAvailable;
    Dst.WorkItems += Src.WorkItems;
  }
}

std::string formatBottomUpAverageCores(const BottomUpPhaseTiming &Timing) {
  if (!Timing.CpuAvailable || Timing.WallUs == 0) {
    return "unavailable";
  }
  std::ostringstream Out;
  Out << std::fixed << std::setprecision(2)
      << static_cast<double>(Timing.CpuUs) /
             static_cast<double>(Timing.WallUs);
  return Out.str();
}

void printBottomUpTimingFields(const BottomUpPhaseTiming &Timing) {
  const auto &Stats = Timing.ConstraintStats;
  llvm::errs() << " wall_ms=" << Timing.WallUs / 1000 << " cpu_ms=";
  if (Timing.CpuAvailable) {
    llvm::errs() << Timing.CpuUs / 1000
                 << " avg_cores=" << formatBottomUpAverageCores(Timing);
  } else {
    llvm::errs() << "unavailable avg_cores=unavailable";
  }
  llvm::errs() << " rss_kb=" << Timing.ResidentRssKb
               << " constrain_calls=" << Stats.constrainCalls
               << " merge_calls=" << Stats.mergeVariableCalls
               << " constraint_enqueued=" << Stats.constraintTasksEnqueued
               << " constraint_popped=" << Stats.constraintTasksPopped
               << " constraint_processed=" << Stats.constraintTasksProcessed
               << " merge_enqueued=" << Stats.mergeTasksEnqueued
               << " merge_popped=" << Stats.mergeTasksPopped
               << " merge_processed=" << Stats.mergeTasksProcessed
               << " upper_added=" << Stats.upperBoundsAdded
               << " lower_added=" << Stats.lowerBoundsAdded
               << " direct_edge_fastpath="
               << Stats.directVariableEdgeFastPathHits
               << " max_constraint_depth="
               << Stats.maxConstraintWorklistDepth
               << " max_merge_depth=" << Stats.maxMergeWorklistDepth;
}

void printBottomUpSubphaseTimingFields(
    const BottomUpSubphaseTiming &Timing) {
  llvm::errs() << " wall_ms=" << Timing.WallUs / 1000 << " cpu_ms=";
  if (Timing.CpuAvailable) {
    llvm::errs() << Timing.CpuUs / 1000 << " avg_cores=";
    if (Timing.WallUs == 0) {
      llvm::errs() << "unavailable";
    } else {
      std::ostringstream Average;
      Average << std::fixed << std::setprecision(2)
              << static_cast<double>(Timing.CpuUs) /
                     static_cast<double>(Timing.WallUs);
      llvm::errs() << Average.str();
    }
  } else {
    llvm::errs() << "unavailable avg_cores=unavailable";
  }
  llvm::errs() << " work_items=" << Timing.WorkItems;
}

bool hasBottomUpSubphaseTiming(const BottomUpSubphaseTiming &Timing) {
  return Timing.WallUs != 0 || Timing.CpuUs != 0 || Timing.WorkItems != 0;
}

// Switch for the external policy input (NOTDEC_POLY_FUNCS): a JSON file that
// promotes individual function names of one binary to polymorphic.  The builtin
// name list below is part of the tool and is always applied (NOTDEC_POLY_NAME_EXCLUDE
// drops single entries); only the hand-curated per-binary policy stays opt-in.
// NOTDEC_POLYMORPHIC_FUNCTIONS=1 enables the policy file.
namespace {
bool gPolyFuncsOverrideSet = false;
bool gPolyFuncsOverrideEnabled = false;
std::string gPolyFuncsOverridePath;
bool gPNDiffOverrideSet = false;
std::string gPNDiffOverridePath;
} // namespace

void setPolyFuncsOverride(std::string Path, bool Enabled) {
  gPolyFuncsOverrideSet = true;
  gPolyFuncsOverrideEnabled = Enabled;
  gPolyFuncsOverridePath = std::move(Path);
}

void setPNDiffPolicyOverride(std::string Path) {
  gPNDiffOverrideSet = true;
  gPNDiffOverridePath = std::move(Path);
}

bool polyPolicyFileEnabled() {
  if (gPolyFuncsOverrideSet) {
    return gPolyFuncsOverrideEnabled;
  }
  static const bool Enabled =
      binarysub::env_flag("NOTDEC_POLYMORPHIC_FUNCTIONS");
  return Enabled;
}

// The call-slot decision log (CallSlotMergeDecisions.txt) is the only reader of
// the per-slot snapshots.  That file is written only when a work dir is set, and
// building a snapshot walks every lower/upper bound of the root and formats the
// field slices into a string, so a benchmark run without a work dir would pay
// that cost for output nobody reads.  NOTDEC_CALL_SLOT_DECISIONS=1 forces the
// log on for debugging.
bool callSlotDecisionLoggingEnabled() {
  static const bool Enabled = [] {
    return notdec::getWorkDirOpt().has_value() ||
           binarysub::env_flag("NOTDEC_CALL_SLOT_DECISIONS");
  }();
  return Enabled;
}

bool isBuiltinPolymorphicBufferFunctionName(llvm::StringRef Name) {
  // Benchmark knob: drop individual builtin names again (comma separated,
  // compared with leading underscores stripped like the list below).  The
  // libc buffer/IO entries (memcpy/memset/fwrite/read/...) are called from
  // hundreds of sites, so marking them polymorphic instantiates their
  // signature at every call site and dominates the run time; a container-only
  // name list is what "annotate by name" should mean for those runs.
  static const std::set<std::string> Excluded = [] {
    std::set<std::string> Out;
    const char *Raw = std::getenv("NOTDEC_POLY_NAME_EXCLUDE");
    if (Raw == nullptr || *Raw == '\0') {
      return Out;
    }
    llvm::SmallVector<llvm::StringRef, 16> Entries;
    llvm::StringRef(Raw).split(Entries, ',');
    for (llvm::StringRef Entry : Entries) {
      Entry = Entry.trim();
      while (!Entry.empty() && Entry.front() == '_') {
        Entry = Entry.drop_front();
      }
      if (!Entry.empty()) {
        Out.insert(Entry.str());
      }
    }
    return Out;
  }();
  static constexpr llvm::StringLiteral Names[] = {
      "read",          "write",          "pread",          "pwrite",
      "pread64",       "pwrite64",       "fread",          "fwrite",
      "fgets",         "fputs",          "gets",           "getline",
      "getdelim",      "recv",           "recvfrom",       "send",
      "sendto",        "memcpy",         "memmove",        "memset",
      "bzero",         "strcpy",         "strncpy",        "strcat",
      "strncat",       "sprintf",        "snprintf",       "vsprintf",
      "vsnprintf",     "__memcpy_chk",   "__memmove_chk",  "__memset_chk",
      "__strcpy_chk",  "__strncpy_chk",  "__strcat_chk",   "__strncat_chk",
      "__sprintf_chk", "__snprintf_chk", "__vsprintf_chk", "__vsnprintf_chk",
      // FFmpeg allocators, FIFO transfers, and qsort are generic over
      // caller-owned element types. The logging and option APIs likewise take
      // unrelated object layouts through one void* context parameter. One
      // declaration must not connect all callsites.
      "av_calloc", "av_mallocz", "av_malloc_array", "av_realloc_array",
      "av_fast_malloc", "av_fifo_read", "av_fifo_write", "av_log",
      "av_opt_set", "av_opt_set_int", "av_opt_set_bin", "qsort",
      // redis zmalloc family: generic allocators whose returned layout is
      // decided by each callsite. The automatic malloc-wrapper detection
      // rejects them because malloc results flow through malloc_usable_size
      // and the used_memory atomic counter. Marking them polymorphic
      // instantiates each callsite independently (same role as av_calloc).
      "zmalloc", "zcalloc", "zcalloc_num", "zrealloc", "zstrdup", "zfree",
      "ztrymalloc", "ztrycalloc", "ztryrealloc", "zmalloc_usable",
      "zcalloc_usable", "zrealloc_usable", "zfree_usable",
      // gnulib generic containers/allocators that are reused across element
      // types (see the poly-functions dataset): the hash-table family, the
      // obstack allocator, the scratch buffer, and the token reader.  The
      // hash functions take void* keys/entries supplied by each caller;
      // marking them instantiates each call site independently.
      "hash_initialize", "hash_insert", "hash_insert_if_absent",
      "hash_lookup", "hash_remove", "hash_delete", "hash_free",
      "hash_rehash", "hash_find_entry", "transfer_entries",
      "hash_clear", "hash_reset_tuning", "hash_get_first",
      "hash_get_next", "hash_get_entries", "hash_do_for_each",
      "obstack_init", "obstack_alloc", "obstack_free", "obstack_finish",
      "obstack_blank", "obstack_grow", "obstack_1grow", "obstack_room",
      "gl_scratch_buffer_grow", "gl_scratch_buffer_grow_preserve",
      "scratch_buffer_init", "scratch_buffer_free",
      "readtokens", "readtokens0", "readtokens0_init", "readtokens0_free",
      // ffmpeg option/tree/fifo APIs generic over the caller's context
      "av_opt_get", "av_opt_ptr", "av_opt_copy", "av_opt_find",
      "av_tree_insert", "av_tree_find", "av_tree_enumerate",
      "av_tree_destroy", "av_fifo_alloc", "av_fifo_alloc_array",
      // php/zend container API (the generic side lives in the php binary;
      // the loadable modules only import it)
      "zend_hash_init", "zend_hash_add", "zend_hash_update",
      "zend_hash_find", "zend_hash_del", "zend_hash_destroy",
      "zend_hash_apply", "zend_hash_clean"};
  // Recovered ELF symbol names keep their leading underscore (IDA reports
  // "_memcpy", "___snprintf_chk"), so compare with underscores stripped.
  auto StripUnderscores = [](llvm::StringRef S) {
    while (!S.empty() && S.front() == '_') {
      S = S.drop_front();
    }
    return S;
  };
  llvm::StringRef Normalized = StripUnderscores(Name);
  if (Excluded.count(Normalized.str()) != 0) {
    return false;
  }
  for (auto Candidate : Names) {
    if (Candidate == Name || StripUnderscores(Candidate) == Normalized) {
      return true;
    }
  }
  return false;
}

bool envFlagEnabled(llvm::StringRef Name) {
  // Same convention as binarysub::env_flag: unset = off, "0"/"off"/"false"/"no"
  // = off, anything else = on.
  return binarysub::env_flag(Name.data());
}

llvm::Value *getPNDiffLLVMValue(const ExtValuePtr &Val) {
  if (auto *V = std::get_if<llvm::Value *>(&Val)) {
    return *V;
  }
  if (auto *C = std::get_if<UConstant>(&Val)) {
    return C->Val;
  }
  return nullptr;
}

std::optional<int64_t> getPNDiffIntConstantValue(const ExtValuePtr &Val) {
  auto *Value = getPNDiffLLVMValue(Val);
  auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(Value);
  if (CI == nullptr || CI->getValue().getSignificantBits() > 64) {
    return std::nullopt;
  }
  return CI->getValue().getSExtValue();
}

OffsetRange getUnknownPNDiffOffsetRange() {
  return OffsetRange{.offset = 0, .access = {{1, 0}}};
}

bool isUnknownPNDiffOffsetRange(const OffsetRange &Range) {
  return Range == getUnknownPNDiffOffsetRange();
}

// Stride ablation (NOTDEC_NO_STRIDE_COLLECT=1)：前端照旧走同一条地址表达式
// 分析，但交给类型侧的 offset label 只保留常量子项，不再带 `+Ni`。这个 label
// 是 TypeBuilder 数组/嵌套结构体折叠（convertStruct 的 AllStrides 分支）的唯一
// 输入，所以关掉它等于在源头关掉 stride 恢复，layout 那一侧一行不用改。
// 只清收集到的步长：`@0+1i` 这个 unknown 哨兵和负 stride 过滤属于分析本身的
// 约定，不属于“收集到的步长”，不在这里一起清（否则 unknown 会变成常量 0）。
bool noStrideCollect() {
  static const bool Enabled = binarysub::env_flag("NOTDEC_NO_STRIDE_COLLECT");
  return Enabled;
}

OffsetRange dropStrideTerms(OffsetRange Range) {
  if (noStrideCollect()) {
    Range.access.clear();
  }
  return Range;
}

std::optional<uint64_t> parseConstantFieldOffset(llvm::StringRef FieldName) {
  if (FieldName.empty() || FieldName.contains("+") ||
      FieldName.contains("i")) {
    return std::nullopt;
  }
  if (FieldName.starts_with("@")) {
    FieldName = FieldName.drop_front();
  }
  uint64_t Offset = 0;
  if (FieldName.getAsInteger(10, Offset)) {
    return std::nullopt;
  }
  return Offset;
}

std::optional<OffsetRange> matchPNDiffOffsetRange(llvm::Value *I) {
  assert(I->getType()->isIntegerTy());
  if (auto *CI = llvm::dyn_cast<llvm::ConstantInt>(I)) {
    auto Constant = getPNDiffIntConstantValue(ExtValuePtr{CI});
    if (!Constant) {
      return std::nullopt;
    }
    return OffsetRange{.offset = *Constant};
  }
  if (!llvm::isa<llvm::BinaryOperator>(I)) {
    return std::nullopt;
  }

  auto *BinOp = llvm::cast<llvm::BinaryOperator>(I);
  auto Opcode = BinOp->getOpcode();
  if (Opcode != llvm::Instruction::Add && Opcode != llvm::Instruction::Mul &&
      Opcode != llvm::Instruction::Shl) {
    return std::nullopt;
  }

  auto *Src1 = BinOp->getOperand(0);
  auto *Src2 = BinOp->getOperand(1);
  if (llvm::isa<llvm::ConstantInt>(Src1) && llvm::isa<llvm::ConstantInt>(Src2)) {
    assert(false && "Constant at both sides. Run Optimization first!");
  }
  if (llvm::isa<llvm::ConstantInt>(Src1) && !llvm::isa<llvm::ConstantInt>(Src2) &&
      Opcode != llvm::Instruction::Shl) {
    // X64 源码级 IR 分支不跑 InstCombine，-O0 下 add/mul 的常量操作数
    // 保持源码顺序可能在左侧；add/mul 可交换，swap 语义不变（shl 不
    // 可交换，保持原样走 nullopt，不在这里 swap）。
    std::swap(Src1, Src2);
  }

  if (Opcode == llvm::Instruction::Add) {
    auto Result =
        matchPNDiffOffsetRange(Src1).value_or(getUnknownPNDiffOffsetRange()) +
        matchPNDiffOffsetRange(Src2).value_or(getUnknownPNDiffOffsetRange());
    if (isUnknownPNDiffOffsetRange(Result)) {
      return std::nullopt;
    }
    return Result;
  }
  if (Opcode == llvm::Instruction::Mul) {
    auto Result =
        matchPNDiffOffsetRange(Src1).value_or(getUnknownPNDiffOffsetRange()) *
        matchPNDiffOffsetRange(Src2).value_or(getUnknownPNDiffOffsetRange());
    if (isUnknownPNDiffOffsetRange(Result)) {
      return std::nullopt;
    }
    return Result;
  }
  if (Opcode == llvm::Instruction::Shl && llvm::isa<llvm::ConstantInt>(Src2)) {
    auto Shift = getPNDiffIntConstantValue(ExtValuePtr{Src2});
    if (!Shift || *Shift < 0 || *Shift >= 63) {
      return std::nullopt;
    }
    auto Result =
        matchPNDiffOffsetRange(Src1).value_or(getUnknownPNDiffOffsetRange()) *
        (int64_t{1} << *Shift);
    if (isUnknownPNDiffOffsetRange(Result)) {
      return std::nullopt;
    }
    return Result;
  }
  return std::nullopt;
}

std::optional<OffsetRange> matchPNDiffOffsetRangeNoNegativeAccess(
    const ExtValuePtr &Val) {
  auto *Value = getPNDiffLLVMValue(Val);
  if (Value == nullptr || !Value->getType()->isIntegerTy()) {
    return std::nullopt;
  }
  auto R = matchPNDiffOffsetRange(Value);
  if (!R) {
    return std::nullopt;
  }
  R->access.erase(std::remove_if(R->access.begin(), R->access.end(),
                                 [](ArrayOffset Val) { return Val.Size < 0; }),
                  R->access.end());
  if (noStrideCollect()) {
    // unknown 哨兵（`@0+1i`）是“这条整数表达式算不出常量偏移”，不是常量 0；
    // A1 下宁可不发这条 ptr-add 事实，也不要编一个 `@0` 的成员出来。
    if (isUnknownPNDiffOffsetRange(*R)) {
      return std::nullopt;
    }
    return dropStrideTerms(std::move(*R));
  }
  return R;
}

std::string formatPNDiffInstruction(void *Inst) {
  auto *I = static_cast<llvm::Instruction *>(Inst);
  if (I == nullptr) {
    return "<null-inst>";
  }
  std::string S;
  llvm::raw_string_ostream OS(S);
  I->print(OS);
  return OS.str();
}

bool isFunctionPointerTable(const llvm::GlobalVariable &GV) {
  auto *TableTy = GV.getValueType();
  if (!TableTy->isArrayTy()) {
    return false;
  }

  auto *ElemTy = TableTy->getArrayElementType();
  if (!ElemTy->isPointerTy()) {
    return false;
  }

  if (!GV.hasInitializer()) {
    return false;
  }
  auto *Init = GV.getInitializer();
  if (Init == nullptr) {
    return false;
  }

  // Opaque pointer mode no longer exposes the pointee from `ptr`, so only
  // trust tables whose initializer entries are visibly functions or casts of
  // functions.
  for (const auto &Op : Init->operands()) {
    auto *Entry = dyn_cast<Constant>(Op.get());
    if (Entry == nullptr) {
      continue;
    }
    if (isa<Function>(Entry)) {
      return true;
    }
    auto *CE = dyn_cast<ConstantExpr>(Entry);
    if (CE == nullptr || !CE->isCast()) {
      continue;
    }
    if (isa<Function>(CE->getOperand(0))) {
      return true;
    }
  }

  return false;
}

std::optional<int64_t> getSigned64ConstantAddress(const llvm::ConstantInt &CI) {
  const llvm::APInt &Value = CI.getValue();
  if (!Value.isSignedIntN(64)) {
    llvm::errs() << "Warning: skip constant memory field outside int64 range: "
                 << CI << "\n";
    return std::nullopt;
  }
  return Value.getSExtValue();
}

std::optional<int64_t> getSigned64APInt(const llvm::APInt &Value) {
  if (!Value.isSignedIntN(64)) {
    return std::nullopt;
  }
  return Value.getSExtValue();
}

std::optional<OffsetRange> getGEPOffsetRange(const llvm::GEPOperator &GEP,
                                             const llvm::DataLayout &DL) {
  if (GEP.getPointerOperandType()->isVectorTy() || GEP.getType()->isVectorTy()) {
    return std::nullopt;
  }

  auto BitWidth = DL.getIndexTypeSizeInBits(GEP.getPointerOperandType());
  llvm::APInt ConstantOffset(BitWidth, 0, true);
  if (GEP.accumulateConstantOffset(DL, ConstantOffset)) {
    auto Offset = getSigned64APInt(ConstantOffset);
    if (!Offset) {
      return std::nullopt;
    }
    return OffsetRange{.offset = *Offset};
  }

  llvm::SmallMapVector<llvm::Value *, llvm::APInt, 4> VariableOffsets;
  ConstantOffset = llvm::APInt(BitWidth, 0, true);
  if (!GEP.collectOffset(DL, BitWidth, VariableOffsets, ConstantOffset)) {
    return std::nullopt;
  }

  auto Offset = getSigned64APInt(ConstantOffset);
  if (!Offset) {
    return std::nullopt;
  }

  OffsetRange Range{.offset = *Offset};
  for (const auto &Entry : VariableOffsets) {
    auto Scale = getSigned64APInt(Entry.second);
    if (!Scale) {
      return std::nullopt;
    }
    if (*Scale == 0) {
      continue;
    }
    // OffsetRange can model array-like dynamic steps, but later record sizing
    // assumes non-negative access sizes. Keep negative dynamic addressing out
    // of field constraints until the type builder has a representation for it.
    if (*Scale < 0) {
      return std::nullopt;
    }
    Range.access.emplace_back(*Scale);
  }
  return dropStrideTerms(std::move(Range));
}

bool lowerGEPOperatorAsPtrAdd(ConstraintsGenerator &CG,
                              const llvm::GEPOperator &GEP,
                              llvm::User &GEPUser, const llvm::DataLayout &DL,
                              ExtValuePtr Result) {
  if (GEP.getPointerOperand()->getName().starts_with("table_")) {
    return false;
  }

  auto *BaseValue = const_cast<llvm::Value *>(GEP.getPointerOperand());
  auto Base = getExtValuePtr(BaseValue, &GEPUser,
                             llvm::GEPOperator::getPointerOperandIndex());
  if (GEP.hasAllZeroIndices()) {
    CG.getOrInsertNode(Base);
    CG.addRemapType(Result, Base);
    return true;
  }

  auto Offset = getGEPOffsetRange(GEP, DL);
  if (!Offset || Offset->hasNegativeBaseOffset()) {
    return false;
  }

  CG.setAsPtrAdd(Base, Result, std::move(*Offset),
                 "gep:" + toStableString(Base) + Offset->str() + "->" +
                     toStableString(Result));
  return true;
}

bool lowerConstantExprGEPAddress(ConstraintsGenerator &CG, llvm::Value *Ptr,
                                 llvm::User &User, long OpInd,
                                 const llvm::DataLayout &DL) {
  auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(Ptr);
  if (CE == nullptr) {
    return false;
  }

  if (CE->getOpcode() == llvm::Instruction::BitCast) {
    auto *InnerCE = llvm::dyn_cast<llvm::ConstantExpr>(CE->getOperand(0));
    if (InnerCE == nullptr ||
        InnerCE->getOpcode() != llvm::Instruction::GetElementPtr) {
      return false;
    }

    auto InnerResult = getExtValuePtr(InnerCE, CE, 0);
    if (!lowerGEPOperatorAsPtrAdd(CG, llvm::cast<llvm::GEPOperator>(*InnerCE),
                                  *InnerCE, DL, InnerResult)) {
      return false;
    }

    auto BitCastResult = getExtValuePtr(CE, &User, OpInd);
    CG.addRemapType(BitCastResult, InnerResult);
    return true;
  }

  if (CE->getOpcode() != llvm::Instruction::GetElementPtr) {
    return false;
  }

  auto Result = getExtValuePtr(CE, &User, OpInd);
  return lowerGEPOperatorAsPtrAdd(CG, llvm::cast<llvm::GEPOperator>(*CE), *CE,
                                  DL, Result);
}

[[noreturn]] void failSignatureOverride(llvm::StringRef Path,
                                        llvm::StringRef Message) {
  llvm::errs() << "Error: invalid MLsub override";
  if (!Path.empty()) {
    llvm::errs() << " at " << Path;
  }
  llvm::errs() << ": " << Message << "\n";
  // User input error: exit cleanly instead of dumping core in an
  // interactive loop.
  std::exit(1);
}

[[noreturn]] void failExtraConstraints(llvm::StringRef Path,
                                       llvm::StringRef Message) {
  llvm::errs() << "Error: invalid MLsub extra constraints";
  if (!Path.empty()) {
    llvm::errs() << " at " << Path;
  }
  llvm::errs() << ": " << Message << "\n";
  // User input error: exit cleanly instead of dumping core in an
  // interactive loop.
  std::exit(1);
}

[[noreturn]] void failPolyPolicy(llvm::StringRef Path,
                                 llvm::StringRef Message) {
  llvm::errs() << "Error: invalid NOTDEC_POLY_FUNCS policy";
  if (!Path.empty()) {
    llvm::errs() << " at " << Path;
  }
  llvm::errs() << ": " << Message << "\n";
  // User input error: exit cleanly instead of dumping core in an
  // interactive loop.
  std::exit(1);
}

[[noreturn]] void failPNDiffPolicy(llvm::StringRef Path,
                                   llvm::StringRef Message) {
  llvm::errs() << "Error: invalid NOTDEC_PNDIFF_POLICY_OVERRIDE policy";
  if (!Path.empty()) {
    llvm::errs() << " at " << Path;
  }
  llvm::errs() << ": " << Message << "\n";
  // User input error: exit cleanly instead of dumping core in an
  // interactive loop.
  std::exit(1);
}

const llvm::json::Object &requireObject(const llvm::json::Value &Value,
                                        llvm::StringRef Path) {
  if (const auto *Obj = Value.getAsObject()) {
    return *Obj;
  }
  failSignatureOverride(Path, "expected object");
}

const llvm::json::Array &requireArray(const llvm::json::Value &Value,
                                      llvm::StringRef Path) {
  if (const auto *Arr = Value.getAsArray()) {
    return *Arr;
  }
  failSignatureOverride(Path, "expected array");
}

llvm::StringRef requireString(const llvm::json::Object &Obj,
                              llvm::StringRef Key, llvm::StringRef Path) {
  if (auto Value = Obj.getString(Key)) {
    return *Value;
  }
  failSignatureOverride(
      Path,
      ("missing or invalid string field '" + Key.str() + "'").c_str());
}

int64_t requireInteger(const llvm::json::Object &Obj, llvm::StringRef Key,
                       llvm::StringRef Path) {
  if (auto Value = Obj.getInteger(Key)) {
    return *Value;
  }
  failSignatureOverride(
      Path,
      ("missing or invalid integer field '" + Key.str() + "'").c_str());
}

std::string appendJSONPath(llvm::StringRef Base, llvm::StringRef Suffix) {
  std::string Result = Base.str();
  if (!Result.empty()) {
    Result += ".";
  }
  Result += Suffix.str();
  return Result;
}

std::string appendJSONIndexPath(llvm::StringRef Base, size_t Index) {
  return Base.str() + "[" + std::to_string(Index) + "]";
}

PolyPolicyConfig loadPolyPolicyConfig() {
  PolyPolicyConfig Config;
  const char *PolicyFile = nullptr;
  if (gPolyFuncsOverrideSet) {
    PolicyFile = gPolyFuncsOverridePath.empty()
                     ? nullptr
                     : gPolyFuncsOverridePath.c_str();
  } else {
    PolicyFile = std::getenv("NOTDEC_POLY_FUNCS");
  }
  if (PolicyFile == nullptr || std::strlen(PolicyFile) == 0) {
    return Config;
  }
  if (!polyPolicyFileEnabled()) {
    // The accessor is queried once per function and per SCC decision, so warn
    // only once instead of once per query.
    static bool WarnedOnce = false;
    if (!WarnedOnce) {
      WarnedOnce = true;
      llvm::errs() << "Info: ignoring NOTDEC_POLY_FUNCS=" << PolicyFile
                   << " (the per-binary policy input is opt-in; set "
                      "NOTDEC_POLYMORPHIC_FUNCTIONS=1 to enable)\n";
    }
    return Config;
  }

  auto Content = readFileToString(PolicyFile);
  auto ValE = json::parse(Content);
  if (!ValE) {
    failPolyPolicy(PolicyFile, "JSON parse failed");
  }

  auto *Obj = ValE->getAsObject();
  if (Obj == nullptr) {
    failPolyPolicy(PolicyFile, "expected top-level object");
  }

  // Unified documents (version 2) list the polymorphic functions inside the
  // per-function "functions" object ("polymorphic": true) instead of the legacy
  // "poly_funcs" array, so that array is only required in the legacy shape.
  const bool IsUnifiedDoc = Obj->getObject("functions") != nullptr;
  auto *PolyArray = Obj->getArray("poly_funcs");
  // Unified documents derive the polymorphic set from the per-function
  // "polymorphic" flags; materialize it into a local array so the legacy loop
  // below stays untouched.
  llvm::json::Array UnifiedPoly;
  if (IsUnifiedDoc && PolyArray == nullptr) {
    if (auto *FuncsObj = Obj->getObject("functions")) {
      for (const auto &Ent : *FuncsObj) {
        const auto *Spec = Ent.second.getAsObject();
        if (Spec != nullptr && Spec->getBoolean("polymorphic").value_or(true)) {
          UnifiedPoly.emplace_back(Ent.first.str());
        }
      }
    }
    PolyArray = &UnifiedPoly;
  }
  if (PolyArray == nullptr && !IsUnifiedDoc) {
    failPolyPolicy(PolicyFile, "missing array field 'poly_funcs'");
  }
  for (size_t Index = 0; Index < PolyArray->size(); ++Index) {
    auto Name = (*PolyArray)[Index].getAsString();
    if (!Name) {
      failPolyPolicy(appendJSONIndexPath("poly_funcs", Index),
                     "expected string");
    }
    Config.PolyFuncs.insert(Name->str());
  }

  auto ParsePositionSpec = [&](const llvm::json::Value &Value,
                               llvm::StringRef Field,
                               llvm::StringRef Name)
      -> std::optional<PolymorphicPositionSpec> {
    if (auto Text = Value.getAsString()) {
      return PolymorphicPositionSpec::parse(*Text);
    }
    const auto *SpecObj = Value.getAsObject();
    if (SpecObj == nullptr) {
      return std::nullopt;
    }
    PolymorphicPositionSpec Parsed;
    if (auto *Args = SpecObj->getArray("args")) {
      for (size_t Index = 0; Index < Args->size(); ++Index) {
        auto Arg = (*Args)[Index].getAsInteger();
        if (!Arg || *Arg < 0) {
          failPolyPolicy(appendJSONPath(Field, Name),
                         "expected a non-negative argument index");
        }
        Parsed.MonomorphicArgs.push_back(static_cast<unsigned>(*Arg));
      }
    }
    if (auto Ret = SpecObj->getBoolean("return")) {
      Parsed.MonomorphicReturn = *Ret;
    }
    return Parsed;
  };

  if (auto *MonoObj = Obj->getObject("monomorphic_positions")) {
    for (auto &Ent : *MonoObj) {
      std::optional<PolymorphicPositionSpec> Spec;
      if (auto Text = Ent.second.getAsString()) {
        Spec = PolymorphicPositionSpec::parse(*Text);
      } else if (auto *SpecObj = Ent.second.getAsObject()) {
        PolymorphicPositionSpec Parsed;
        if (auto *Args = SpecObj->getArray("args")) {
          for (size_t Index = 0; Index < Args->size(); ++Index) {
            auto Value = (*Args)[Index].getAsInteger();
            if (!Value || *Value < 0) {
              failPolyPolicy(appendJSONPath("monomorphic_positions", Ent.first.str()),
                             "expected a non-negative argument index");
            }
            Parsed.MonomorphicArgs.push_back(static_cast<unsigned>(*Value));
          }
        }
        if (auto Ret = SpecObj->getBoolean("return")) {
          Parsed.MonomorphicReturn = *Ret;
        }
        Spec = Parsed;
      }
      if (!Spec) {
        failPolyPolicy(appendJSONPath("monomorphic_positions", Ent.first.str()),
                       "expected an object {args:[...], return:bool} or a "
                       "string such as args=0,2;ret=1");
      }
      Config.MonomorphicPositions[Ent.first.str()] = *Spec;
    }
  }

  if (auto *PolyObj = Obj->getObject("polymorphic_positions")) {
    for (auto &Ent : *PolyObj) {
      auto Spec = ParsePositionSpec(Ent.second, "polymorphic_positions",
                                    Ent.first.str());
      if (!Spec) {
        failPolyPolicy(
            appendJSONPath("polymorphic_positions", Ent.first.str()),
            "expected an object {args:[...], return:bool} or a string such "
            "as args=0,2;ret=1");
      }
      Config.PolymorphicPositions[Ent.first.str()] = *Spec;
    }
  }

  // Unified policy document (version 2): "functions" keyed by IR name, each
  // entry carrying polymorphic / monomorphic_positions / import_semantics /
  // pndiff / level_override.  The legacy forms above stay supported, so old
  // policy files keep working.
  if (auto *FuncsObj = Obj->getObject("functions")) {
    for (const auto &Ent : *FuncsObj) {
      const std::string Name = Ent.first.str();
      const auto *Spec = Ent.second.getAsObject();
      if (Spec == nullptr) {
        continue;
      }
      if (Spec->getBoolean("polymorphic").value_or(true)) {
        Config.PolyFuncs.insert(Name);
      }
      if (auto *Mono = Spec->getObject("monomorphic_positions")) {
        PolymorphicPositionSpec Parsed;
        if (const auto *Args = Mono->getArray("args")) {
          for (const auto &Arg : *Args) {
            if (auto Index = Arg.getAsInteger(); Index && *Index >= 0) {
              Parsed.MonomorphicArgs.push_back(
                  static_cast<unsigned>(*Index));
            }
          }
        }
        if (Mono->getBoolean("ret").value_or(false)) {
          Parsed.MonomorphicReturn = true;
        }
        if (!Parsed.empty()) {
          Config.MonomorphicPositions[Name] = Parsed;
        }
      }
      if (const auto *Poly = Spec->getObject("polymorphic_positions")) {
        llvm::json::Object PolyCopy = *Poly;
        const llvm::json::Value PolyValue(std::move(PolyCopy));
        if (auto Parsed = ParsePositionSpec(PolyValue, "polymorphic_positions",
                                            Name)) {
          Config.PolymorphicPositions[Name] = *Parsed;
        }
      } else if (auto Text = Spec->getString("polymorphic_positions")) {
        if (auto Parsed = PolymorphicPositionSpec::parse(*Text)) {
          Config.PolymorphicPositions[Name] = *Parsed;
        }
      }
      if (auto *Sem = Spec->getObject("import_semantics")) {
        if (const auto *PtrArgs = Sem->getArray("pointer_args")) {
          for (const auto &Arg : *PtrArgs) {
            if (auto Index = Arg.getAsInteger(); Index && *Index >= 0) {
              Config.PointerArgs[Name].insert(static_cast<unsigned>(*Index));
            }
          }
        }
        if (Sem->getBoolean("pointer_ret").value_or(false)) {
          Config.PointerRet.insert(Name);
        }
        if (auto Alias = Sem->getInteger("ret_alias_of_arg");
            Alias && *Alias >= 0) {
          Config.RetAliasOfArg[Name] = static_cast<unsigned>(*Alias);
        }
        if (const auto *ArgAlias = Sem->getArray("arg_alias")) {
          for (const auto &Pair : *ArgAlias) {
            const auto *Arr = Pair.getAsArray();
            if (Arr == nullptr || Arr->size() != 2) {
              continue;
            }
            auto L = (*Arr)[0].getAsInteger();
            auto R = (*Arr)[1].getAsInteger();
            if (L && R && *L >= 0 && *R >= 0) {
              Config.ArgAliases[Name].emplace_back(
                  static_cast<unsigned>(*L), static_cast<unsigned>(*R));
            }
          }
        }
      }
      if (auto Level = Spec->getInteger("level_override"); Level && *Level >= 0) {
        Config.LevelOverrides[Name] = static_cast<unsigned>(*Level);
      }
      // The v2 function entry already carries "pndiff" at its top level, which
      // is exactly the shape the summary-override consumer expects, so hand the
      // entry itself over (no synthesis needed).
      if (Spec->getArray("pndiff") != nullptr) {
        Config.PndiffSpecs.insert(std::make_pair(Name, Ent.second));
      }
    }
  }
  if (auto *SemObj = Obj->getObject("import_semantics")) {
    for (const auto &Ent : *SemObj) {
      const auto *Spec = Ent.second.getAsObject();
      if (Spec == nullptr) {
        failPolyPolicy(appendJSONPath("import_semantics", Ent.first.str()),
                       "expected an object");
      }
      if (auto Alias = Spec->getInteger("ret_alias_of_arg")) {
        Config.RetAliasOfArg[Ent.first.str()] =
            static_cast<unsigned int>(Alias.value());
      }
      if (const auto *PtrArgs = Spec->getArray("pointer_args")) {
        for (const auto &Arg : *PtrArgs) {
          if (auto Index = Arg.getAsInteger()) {
            Config.PointerArgs[Ent.first.str()].insert(
                static_cast<unsigned int>(*Index));
          }
        }
      }
      if (Spec->getBoolean("pointer_ret").value_or(false)) {
        Config.PointerRet.insert(Ent.first.str());
      }
    }
  }
  if (auto *AliasObj = Obj->getObject("ret_alias_of_arg")) {
    for (const auto &Ent : *AliasObj) {
      auto Index = Ent.second.getAsInteger();
      if (!Index || *Index < 0) {
        failPolyPolicy(appendJSONPath("ret_alias_of_arg", Ent.first.str()),
                       "expected a non-negative argument index");
      }
      Config.RetAliasOfArg[Ent.first.str()] =
          static_cast<unsigned int>(*Index);
    }
  }
  if (auto *LevelObj = Obj->getObject("level_override")) {
    for (auto &Ent : *LevelObj) {
      auto Level = Ent.second.getAsInteger();
      if (!Level || *Level < 0) {
        failPolyPolicy(appendJSONPath("level_override", Ent.first),
                       "expected non-negative integer");
      }
      Config.LevelOverrides[Ent.first.str()] =
          static_cast<unsigned int>(*Level);
    }
  }

  return Config;
}

PNDiffPolicyConfig loadPNDiffPolicyConfig() {
  PNDiffPolicyConfig Config;
  const char *PolicyFile = nullptr;
  if (gPNDiffOverrideSet) {
    PolicyFile = gPNDiffOverridePath.empty()
                     ? nullptr
                     : gPNDiffOverridePath.c_str();
  } else {
    PolicyFile = std::getenv("NOTDEC_PNDIFF_POLICY_OVERRIDE");
  }
  if (PolicyFile == nullptr || std::strlen(PolicyFile) == 0) {
    return Config;
  }

  auto Parsed = llvm::json::parse(readFileToString(PolicyFile));
  if (!Parsed) {
    failPNDiffPolicy(PolicyFile, "JSON parse failed");
  }

  auto *Obj = Parsed->getAsObject();
  if (Obj == nullptr) {
    failPNDiffPolicy(PolicyFile, "expected top-level object");
  }

  if (auto Version = Obj->getInteger("version")) {
    if (*Version != 1) {
      failPNDiffPolicy(PolicyFile, "unsupported version");
    }
  }

  if (auto *IntConstantPolicy = Obj->getObject("int_constant_policy")) {
    if (auto Threshold =
            IntConstantPolicy->getInteger("non_pointer_abs_lt")) {
      Config.nonPointerAbsLt = *Threshold;
    }
    if (auto ExcludeZero = IntConstantPolicy->getBoolean("exclude_zero")) {
      Config.excludeZero = *ExcludeZero;
    }
  }

  return Config;
}

bool hasFunctionTypeOverride(const llvm::json::Object &Spec,
                             llvm::StringRef FuncPath,
                             bool RequireFunctionType) {
  bool HasArgs = Spec.get("args") != nullptr;
  bool HasRet = Spec.get("ret") != nullptr;
  if (HasArgs != HasRet) {
    failSignatureOverride(
        FuncPath, "override must contain both 'args' and 'ret' or neither");
  }
  if (RequireFunctionType && !HasArgs) {
    failSignatureOverride(FuncPath,
                          "override requires both 'args' and 'ret'");
  }
  return HasArgs;
}

constexpr llvm::StringLiteral kBuiltinEVMI256SemanticLattice = R"dot(
digraph evm_i256_semantics {
  graph [base="uint", bits="256", namespace="evm"];

  root [kind="root", display_name="evm_word"];
  integer;
  address;
  storage_key;
  bytes;
  string;

  integer -> root;
  address -> root;
  storage_key -> root;
  bytes -> root;
  string -> bytes;
}
)dot";

std::string getOverrideArchName(const llvm::Module &M) {
  StringRef Triple = M.getTargetTriple().getTriple();
  if (Triple.starts_with("evm")) {
    return "evm";
  }
  if (Triple.starts_with("wasm32") || Triple.starts_with("wasm64")) {
    return "wasm";
  }

  auto Arch = Triple.split('-').first;
  return Arch.empty() ? std::string("unknown") : Arch.str();
}

bool overrideAllowedForModule(const llvm::json::Object &Spec,
                              llvm::StringRef Path, const llvm::Module &M) {
  auto *AllowedValue = Spec.get("allowed_arch");
  if (AllowedValue == nullptr) {
    return true;
  }

  const auto *Allowed = AllowedValue->getAsArray();
  if (Allowed == nullptr) {
    failSignatureOverride(appendJSONPath(Path, "allowed_arch"),
                          "expected array of strings");
  }

  auto CurrentArch = getOverrideArchName(M);
  for (size_t Index = 0; Index < Allowed->size(); ++Index) {
    auto EntryPath =
        appendJSONIndexPath(appendJSONPath(Path, "allowed_arch"), Index);
    auto Arch = (*Allowed)[Index].getAsString();
    if (!Arch) {
      failSignatureOverride(EntryPath, "expected string");
    }
    if (*Arch == CurrentArch) {
      return true;
    }
  }
  return false;
}

binarysub::expected<void, binarysub::Error>
registerBuiltinPrimitiveSemanticLatticesForModule(const llvm::Module &M) {
  if (getOverrideArchName(M) != "evm") {
    return {};
  }

  auto &Registry = binarysub::globalPrimitiveSemanticRegistry();
  if (Registry.findFamily("uint", 256, "evm") != nullptr) {
    return {};
  }

  auto Family = Registry.registerFamilyFromDot(kBuiltinEVMI256SemanticLattice,
                                               "<builtin-evm-i256>");
  if (!Family) {
    return binarysub::make_unexpected(Family.error());
  }
  return {};
}

enum class OverridePNDiffState {
  Ptr,
  Number,
};

llvm::StringRef getOverridePNDiffStateName(OverridePNDiffState State) {
  switch (State) {
  case OverridePNDiffState::Ptr:
    return "ptr";
  case OverridePNDiffState::Number:
    return "number";
  }
  llvm_unreachable("unhandled OverridePNDiffState");
}

std::string formatLLVMType(llvm::Type *Ty) {
  std::string Buffer;
  llvm::raw_string_ostream OS(Buffer);
  if (Ty == nullptr) {
    OS << "<null>";
  } else {
    Ty->print(OS);
  }
  return Buffer;
}

void warnIgnoredPNDiffOverride(llvm::StringRef Kind, llvm::StringRef Path,
                               llvm::StringRef TargetKey,
                               OverridePNDiffState State,
                               const ExtValuePtr &Value,
                               bool *WroteHeader) {
  std::string Message;
  llvm::raw_string_ostream OS(Message);
  OS << "Warning: skip MLsub " << Kind << " pndiff";
  if (!Path.empty()) {
    OS << " at " << Path;
  }
  OS << ": target '" << TargetKey << "' has non-PNDiff LLVM type '"
     << formatLLVMType(getType(Value))
     << "'; requested state '"
     << getOverridePNDiffStateName(State)
     << "' will be ignored\n";
  OS.flush();

  if (WroteHeader != nullptr && notdec::hasWorkDir()) {
    if (!*WroteHeader) {
      notdec::appendWorkDirLog(
          kPNDiffWarnFile,
          "# Override / validation warnings\n\n");
      *WroteHeader = true;
    }
    notdec::appendWorkDirLog(kPNDiffWarnFile, Message);
    return;
  }

  llvm::errs() << Message;
}

bool isPointerSizedNumberProjection(const llvm::Value &Source,
                                    const llvm::Instruction &User,
                                    unsigned PointerSize) {
  auto *SourceTy = llvm::dyn_cast<llvm::IntegerType>(Source.getType());
  auto *UserTy = llvm::dyn_cast<llvm::IntegerType>(User.getType());
  if (SourceTy == nullptr || UserTy == nullptr) {
    return false;
  }

  auto SourceBits = SourceTy->getBitWidth();
  auto UserBits = UserTy->getBitWidth();
  if (UserBits != PointerSize || SourceBits == PointerSize) {
    return false;
  }

  if (SourceBits > PointerSize) {
    return llvm::isa<llvm::TruncInst>(User);
  }
  return llvm::isa<llvm::ZExtInst, llvm::SExtInst>(User);
}

llvm::SmallVector<llvm::Value *, 4>
collectNumberOverrideUserScanSeeds(const ExtValuePtr &Value) {
  llvm::SmallVector<llvm::Value *, 4> Seeds;
  if (auto *V = std::get_if<llvm::Value *>(&Value)) {
    if (*V != nullptr) {
      Seeds.push_back(*V);
    }
    return Seeds;
  }

  auto *Ret = std::get_if<ReturnValue>(&Value);
  if (Ret == nullptr || Ret->Func == nullptr) {
    return Seeds;
  }

  for (auto *User : Ret->Func->users()) {
    auto *Call = llvm::dyn_cast<llvm::CallBase>(User);
    if (Call == nullptr || Call->getCalledFunction() != Ret->Func ||
        Call->getType()->isVoidTy()) {
      continue;
    }
    Seeds.push_back(Call);
  }
  return Seeds;
}

bool applyNumberOverrideToCompatibleCastUsers(ConstraintsGenerator &G,
                                              const ExtValuePtr &Value) {
  bool Applied = false;
  llvm::SmallPtrSet<llvm::Instruction *, 8> Seen;
  auto Seeds = collectNumberOverrideUserScanSeeds(Value);
  for (auto *Seed : Seeds) {
    if (Seed == nullptr || !Seed->getType()->isIntegerTy()) {
      continue;
    }
    for (auto *User : Seed->users()) {
      auto *Inst = llvm::dyn_cast<llvm::Instruction>(User);
      if (Inst == nullptr || !Seen.insert(Inst).second ||
          !isPointerSizedNumberProjection(*Seed, *Inst, G.PointerSize)) {
        continue;
      }
      auto *Node = G.getPNINodeOrNull(Inst);
      if (Node == nullptr || !Node->isPNRelated()) {
        continue;
      }
      Node->setNonPtr();
      Applied = true;
    }
  }
  return Applied;
}



ResolvedConstraintTarget resolveSummaryConstraintTarget(
    const llvm::json::Object &Obj, llvm::Function &Func,
    llvm::StringRef Path) {
  auto Kind = Obj.getString("kind");
  if (!Kind) {
    failSignatureOverride(Path, "missing or invalid string field 'kind'");
  }
  if (*Kind == "ret") {
    if (Func.getReturnType()->isVoidTy()) {
      failSignatureOverride(Path, "ret target requires non-void function");
    }
    return {
        .Value = ReturnValue{.Func = &Func},
        .Key = "ret",
    };
  }
  if (*Kind == "arg") {
    auto Index = Obj.getInteger("index");
    if (!Index) {
      failSignatureOverride(Path,
                            "missing or invalid integer field 'index'");
    }
    if (*Index < 0 || *Index >= static_cast<int64_t>(Func.arg_size())) {
      failSignatureOverride(Path, "arg target index out of range");
    }
    auto *Arg = Func.getArg(static_cast<unsigned>(*Index));
    assert(Arg != nullptr);
    return {
        .Value = Arg,
        .Key = "arg:" + std::to_string(*Index),
    };
  }
  failSignatureOverride(Path, "summary constraint target kind must be 'arg' or 'ret'");
}

bool isSummaryConstraintTargetOperand(const llvm::json::Value &Value) {
  const auto *Obj = Value.getAsObject();
  if (Obj == nullptr) {
    return false;
  }
  auto Kind = Obj->getString("kind");
  return Kind && (*Kind == "arg" || *Kind == "ret");
}

const llvm::json::Object *
getExtraConstraintBindings(const llvm::json::Object &Spec,
                           llvm::StringRef FuncPath) {
  auto *BindingsValue = Spec.get("bindings");
  if (BindingsValue == nullptr) {
    return nullptr;
  }
  const auto *Bindings = BindingsValue->getAsObject();
  if (Bindings == nullptr) {
    failExtraConstraints(appendJSONPath(FuncPath, "bindings"), "expected object");
  }
  for (const auto &Ent : *Bindings) {
    auto BindingPath =
        appendJSONPath(appendJSONPath(FuncPath, "bindings"), Ent.first);
    if (Ent.second.getAsObject() == nullptr) {
      failExtraConstraints(BindingPath, "expected object");
    }
  }
  return Bindings;
}

llvm::Instruction *findFirstNamedInstruction(llvm::Function &Func,
                                             llvm::StringRef Name) {
  for (llvm::BasicBlock &BB : Func) {
    for (llvm::Instruction &I : BB) {
      if (I.getType()->isVoidTy()) {
        continue;
      }
      if (!I.hasName()) {
        continue;
      }
      if (I.getName() == Name) {
        return &I;
      }
    }
  }
  return nullptr;
}

llvm::Instruction *findInstructionByStableId(llvm::Function &Func,
                                             llvm::StringRef StableId) {
  for (llvm::BasicBlock &BB : Func) {
    for (llvm::Instruction &I : BB) {
      if (toStableString(ExtValuePtr(&I)) == StableId) {
        return &I;
      }
    }
  }
  return nullptr;
}

llvm::Instruction *resolveOperandInstructionSelector(
    const llvm::json::Object &TargetObj, llvm::Function &Func,
    llvm::StringRef TargetPath, std::string &SelectorLabel) {
  bool HasInst = TargetObj.get("inst") != nullptr;
  bool HasName = TargetObj.get("name") != nullptr;
  if (HasInst == HasName) {
    failExtraConstraints(
        TargetPath,
        "operand target must contain exactly one of 'inst' or 'name'");
  }

  if (HasInst) {
    auto InstId = TargetObj.getString("inst");
    if (!InstId) {
      failExtraConstraints(TargetPath,
                           "missing or invalid string field 'inst'");
    }
    auto *Inst = findInstructionByStableId(Func, *InstId);
    if (Inst == nullptr) {
      failExtraConstraints(
          TargetPath,
          ("operand target instruction '" + InstId->str() +
           "' not found in function")
              .c_str());
    }
    SelectorLabel = InstId->str();
    return Inst;
  }

  auto Name = TargetObj.getString("name");
  if (!Name) {
    failExtraConstraints(TargetPath, "missing or invalid string field 'name'");
  }
  auto *Inst = findFirstNamedInstruction(Func, *Name);
  if (Inst == nullptr) {
    failExtraConstraints(
        TargetPath,
        ("operand target name '" + Name->str() +
         "' not found as a non-void instruction in function")
            .c_str());
  }
  SelectorLabel = "name:" + Name->str();
  return Inst;
}

void appendOverrideConstraints(
    notdec::mlsub::MLsubRecovery::OverrideTypeRecipe &Into,
    const notdec::mlsub::MLsubRecovery::OverrideTypeRecipe &From) {
  Into.Constraints.insert(Into.Constraints.end(),
                          From.Constraints.begin(), From.Constraints.end());
}

llvm::json::Value makeEmptyOverrideDoc() {
  return llvm::json::Object{{"version", int64_t(1)},
                            {"functions", llvm::json::Object{}}};
}

std::string computeSHA256Hex(llvm::StringRef Content) {
  llvm::SHA256 Hash;
  Hash.update(Content);
  return llvm::toHex(Hash.final(), true);
}

std::string renderModuleToString(const llvm::Module &M) {
  std::string Buffer;
  llvm::raw_string_ostream OS(Buffer);
  M.print(OS, nullptr);
  OS.flush();
  return Buffer;
}

void writeJSONFile(llvm::StringRef Path, const llvm::json::Value &Doc) {
  std::error_code EC;
  llvm::raw_fd_ostream OS(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Cannot open output file " << Path << ": "
                 << EC.message() << "\n";
    std::abort();
  }
  OS << llvm::formatv("{0:2}", Doc) << "\n";
}

void writeMLsubInputAnchor(const llvm::Module &M, llvm::StringRef AnchorPath,
                           llvm::StringRef ModuleSHA256Hex) {
  llvm::json::Object Anchor;
  Anchor["version"] = int64_t(1);
  Anchor["stage"] = "mlsub-input";
  Anchor["ir_file"] = kMLsubInputIRFile.str();
  Anchor["sha256"] = ModuleSHA256Hex.str();
  Anchor["data_layout"] = M.getDataLayout().getStringRepresentation();
  Anchor["target_triple"] = M.getTargetTriple().str();
  writeJSONFile(AnchorPath, llvm::json::Value(std::move(Anchor)));
}

void writeTRInputModule(llvm::Module &M, llvm::StringRef OutputPath) {
  auto Suffix = getSuffix(OutputPath.str());
  if (Suffix == ".ll") {
    printModule(M, OutputPath.str().c_str());
    return;
  }
  if (Suffix == ".bc") {
    std::error_code EC;
    llvm::raw_fd_ostream OS(OutputPath, EC);
    if (EC) {
      llvm::errs() << "Cannot open TR input IR output file " << OutputPath
                   << ": " << EC.message() << "\n";
      std::abort();
    }
    llvm::WriteBitcodeToFile(M, OS);
    return;
  }
  llvm::errs() << "Error: --emit-tr-input-ir expects output suffix .ll or .bc, "
                  "got "
               << OutputPath << "\n";
  std::abort();
}

void writeSelectableValues(const llvm::Module &M, llvm::StringRef Path) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Cannot open output file " << Path << ": "
                 << EC.message() << "\n";
    std::abort();
  }

  Out << "# Selectable MLsub extra-constraint targets\n\n";
  for (const llvm::Function &Func : M) {
    if (Func.isDeclaration()) {
      continue;
    }
    Out << "## Function: " << Func.getName() << "\n";
    for (const llvm::Argument &Arg : Func.args()) {
      Out << toStableString(ExtValuePtr(const_cast<llvm::Argument *>(&Arg)))
          << "\n";
    }
    if (!Func.getReturnType()->isVoidTy()) {
      Out << toStableString(ReturnValue{
                 .Func = const_cast<llvm::Function *>(&Func)})
          << "\n";
    }
    for (const llvm::BasicBlock &BB : Func) {
      for (const llvm::Instruction &I : BB) {
        auto InstId =
            toStableString(ExtValuePtr(const_cast<llvm::Instruction *>(&I)));
        Out << InstId << "\n";
        if (!I.getType()->isVoidTy() && I.hasName()) {
          Out << "named_value(" << I.getName() << ") -> " << InstId << "\n";
        }
        for (unsigned Index = 0; Index < I.getNumOperands(); ++Index) {
          auto OperandStable = toStableString(getExtValuePtr(
              I.getOperand(Index), const_cast<llvm::Instruction *>(&I), Index));
          Out << "operand(inst=\"" << InstId << "\", index=" << Index
              << ") -> " << OperandStable << "\n";
          if (!I.getType()->isVoidTy() && I.hasName()) {
            Out << "operand(name=\"" << I.getName() << "\", index=" << Index
                << ") -> " << OperandStable << "\n";
          }
        }
      }
    }
    Out << "\n";
  }
}

llvm::StringRef getOverrideKindLabel(bool RequireDefinition) {
  return RequireDefinition ? "signature" : "summary";
}

OverridePNDiffState parsePNDiffState(const llvm::json::Object &Obj,
                                     llvm::StringRef Path) {
  auto State = requireString(Obj, "state", Path);
  if (State == "ptr") {
    return OverridePNDiffState::Ptr;
  }
  if (State == "number" || State == "num") {
    return OverridePNDiffState::Number;
  }
  failSignatureOverride(Path, "pndiff state must be 'ptr' or 'number'");
}

OverridePNDiffState parseExtraConstraintPNDiffState(const llvm::json::Object &Obj,
                                                    llvm::StringRef Path) {
  auto State = Obj.getString("state");
  if (!State) {
    failExtraConstraints(Path, "missing or invalid string field 'state'");
  }
  if (*State == "ptr") {
    return OverridePNDiffState::Ptr;
  }
  if (*State == "number" || *State == "num") {
    return OverridePNDiffState::Number;
  }
  failExtraConstraints(Path, "pndiff state must be 'ptr' or 'number'");
}

ResolvedPNDiffTarget resolvePNDiffTarget(const llvm::json::Object &Obj,
                                        llvm::Function &Func,
                                        llvm::StringRef Path) {
  auto *TargetValue = Obj.get("target");
  if (TargetValue == nullptr) {
    failSignatureOverride(Path, "missing field 'target'");
  }
  const auto &TargetObj =
      requireObject(*TargetValue, appendJSONPath(Path, "target"));
  auto TargetPath = appendJSONPath(Path, "target");
  auto Kind = requireString(TargetObj, "kind", TargetPath);
  if (Kind == "ret") {
    if (Func.getReturnType()->isVoidTy()) {
      llvm::errs() << "Warning: MLsub override at " << TargetPath
                   << ": ret target on void function " << Func.getName()
                   << "; entry skipped\n";
      return {.Value = ExtValuePtr{}, .Key = ""};
    }
    return {
        .Value = ReturnValue{.Func = &Func},
        .Key = "ret",
    };
  }
  if (Kind == "arg") {
    auto Index = requireInteger(TargetObj, "index", TargetPath);
    if (Index < 0 || Index >= static_cast<int64_t>(Func.arg_size())) {
      llvm::errs() << "Warning: MLsub override at " << TargetPath
                   << ": arg target index " << Index << " out of range for "
                   << Func.getName() << " (args=" << Func.arg_size()
                   << "); entry skipped\n";
      return {.Value = ExtValuePtr{}, .Key = ""};
    }
    auto *Arg = Func.getArg(static_cast<unsigned>(Index));
    assert(Arg != nullptr);
    return {
        .Value = Arg,
        .Key = "arg:" + std::to_string(Index),
    };
  }
  failSignatureOverride(TargetPath, "pndiff target kind must be 'arg' or 'ret'");
}

ResolvedConstraintTarget resolveExtraConstraintTargetSelector(
    const llvm::json::Object &TargetObj, llvm::Function &Func,
    const llvm::json::Object *Bindings, llvm::StringRef TargetPath,
    bool ForPNDiff, std::set<std::string> &ResolvingBindings) {
  auto Kind = TargetObj.getString("kind");
  if (!Kind) {
    failExtraConstraints(TargetPath, "missing or invalid string field 'kind'");
  }
  if (*Kind == "ret") {
    if (Func.getReturnType()->isVoidTy()) {
      failExtraConstraints(TargetPath, "ret target requires non-void function");
    }
    return {
        .Value = ReturnValue{.Func = &Func},
        .Key = "ret",
    };
  }
  if (*Kind == "arg") {
    auto Index = TargetObj.getInteger("index");
    if (!Index) {
      failExtraConstraints(TargetPath,
                           "missing or invalid integer field 'index'");
    }
    if (*Index < 0 || *Index >= static_cast<int64_t>(Func.arg_size())) {
      failExtraConstraints(TargetPath, "arg target index out of range");
    }
    auto *Arg = Func.getArg(static_cast<unsigned>(*Index));
    assert(Arg != nullptr);
    return {
        .Value = Arg,
        .Key = "arg:" + std::to_string(*Index),
    };
  }
  if (*Kind == "named_value") {
    auto Name = TargetObj.getString("name");
    if (!Name) {
      failExtraConstraints(TargetPath,
                           "missing or invalid string field 'name'");
    }
    auto *Inst = findFirstNamedInstruction(Func, *Name);
    if (Inst == nullptr) {
      failExtraConstraints(
          TargetPath,
          ("named_value target '" + Name->str() +
           "' not found as a non-void instruction in function")
              .c_str());
    }
    return {
        .Value = Inst,
        .Key = "named_value:" + Name->str(),
    };
  }
  if (*Kind == "inst") {
    auto Id = TargetObj.getString("id");
    if (!Id) {
      failExtraConstraints(TargetPath, "missing or invalid string field 'id'");
    }
    auto *Inst = findInstructionByStableId(Func, *Id);
    if (Inst == nullptr) {
      failExtraConstraints(
          TargetPath,
          ("inst target '" + Id->str() + "' not found in function").c_str());
    }
    if (Inst->getType()->isVoidTy()) {
      failExtraConstraints(TargetPath,
                           "inst target requires non-void instruction");
    }
    return {
        .Value = Inst,
        .Key = "inst:" + Id->str(),
    };
  }
  if (*Kind == "operand") {
    auto Index = TargetObj.getInteger("index");
    if (!Index) {
      failExtraConstraints(TargetPath,
                           "missing or invalid integer field 'index'");
    }
    std::string SelectorLabel;
    auto *Inst = resolveOperandInstructionSelector(TargetObj, Func, TargetPath,
                                                   SelectorLabel);
    if (*Index < 0 ||
        *Index >= static_cast<int64_t>(Inst->getNumOperands())) {
      failExtraConstraints(TargetPath, "operand target index out of range");
    }
    auto OpIndex = static_cast<unsigned>(*Index);
    auto *Operand = Inst->getOperand(OpIndex);
    return {
        .Value = getExtValuePtr(Operand, Inst, *Index),
        .Key = "operand:" + SelectorLabel + ":" + std::to_string(OpIndex),
    };
  }
  if (*Kind == "binding") {
    auto Name = TargetObj.getString("name");
    if (!Name) {
      failExtraConstraints(TargetPath,
                           "missing or invalid string field 'name'");
    }
    if (Bindings == nullptr) {
      failExtraConstraints(TargetPath,
                           "binding target requires function-level 'bindings'");
    }
    std::string BindingName = Name->str();
    if (!ResolvingBindings.insert(BindingName).second) {
      failExtraConstraints(TargetPath,
                           ("binding cycle detected for '" + BindingName + "'")
                               .c_str());
    }
    auto *BindingValue = Bindings->get(*Name);
    if (BindingValue == nullptr) {
      failExtraConstraints(
          TargetPath, ("binding '" + BindingName + "' not found").c_str());
    }
    auto BindingPath = appendJSONPath("bindings", *Name);
    const auto *BindingObj = BindingValue->getAsObject();
    if (BindingObj == nullptr) {
      failExtraConstraints(BindingPath, "expected object");
    }
    auto Resolved = resolveExtraConstraintTargetSelector(
        *BindingObj, Func, Bindings, BindingPath, ForPNDiff, ResolvingBindings);
    ResolvingBindings.erase(BindingName);
    return Resolved;
  }
  if (ForPNDiff) {
    failExtraConstraints(
        TargetPath,
        "pndiff target kind must be 'arg', 'ret', 'named_value', 'inst', 'operand', or 'binding'");
  }
  failExtraConstraints(
      TargetPath,
      "target kind must be 'arg', 'ret', 'named_value', 'inst', 'operand', or 'binding' currently");
}

ResolvedPNDiffTarget resolveExtraConstraintPNDiffTarget(
    const llvm::json::Object &Obj, llvm::Function &Func,
    const llvm::json::Object *Bindings, llvm::StringRef Path) {
  auto *TargetValue = Obj.get("target");
  if (TargetValue == nullptr) {
    failExtraConstraints(Path, "missing field 'target'");
  }
  const auto *TargetObj = TargetValue->getAsObject();
  auto TargetPath = appendJSONPath(Path, "target");
  if (TargetObj == nullptr) {
    failExtraConstraints(TargetPath, "expected object");
  }
  std::set<std::string> ResolvingBindings;
  auto Resolved = resolveExtraConstraintTargetSelector(
      *TargetObj, Func, Bindings, TargetPath, true, ResolvingBindings);
  return {
      .Value = Resolved.Value,
      .Key = Resolved.Key,
  };
}

ResolvedConstraintTarget resolveExtraConstraintTarget(
    const llvm::json::Object &Obj, llvm::Function &Func,
    const llvm::json::Object *Bindings, llvm::StringRef Path) {
  auto *TargetValue = Obj.get("target");
  if (TargetValue == nullptr) {
    failExtraConstraints(Path, "missing field 'target'");
  }
  const auto *TargetObj = TargetValue->getAsObject();
  auto TargetPath = appendJSONPath(Path, "target");
  if (TargetObj == nullptr) {
    failExtraConstraints(TargetPath, "expected object");
  }
  std::set<std::string> ResolvingBindings;
  return resolveExtraConstraintTargetSelector(*TargetObj, Func, Bindings,
                                              TargetPath, false,
                                              ResolvingBindings);
}

void validateExtraConstraintOperand(const llvm::json::Value &Value,
                                    llvm::Function &Func,
                                    const llvm::json::Object *Bindings,
                                    llvm::StringRef Path) {
  const auto *Obj = Value.getAsObject();
  if (Obj == nullptr) {
    failExtraConstraints(Path, "expected object");
  }
  bool HasType = Obj->get("type") != nullptr;
  bool HasTarget = Obj->get("target") != nullptr;
  if (HasType == HasTarget) {
    failExtraConstraints(
        Path, "operand must contain exactly one of 'type' or 'target'");
  }
  if (HasTarget) {
    resolveExtraConstraintTarget(*Obj, Func, Bindings, Path);
    return;
  }
  if (Obj->get("type")->getAsObject() == nullptr &&
      !Obj->get("type")->getAsNull()) {
    failExtraConstraints(appendJSONPath(Path, "type"), "expected object");
  }
}

notdec::mlsub::MLsubRecovery::OverrideTypeRecipe buildExtraConstraintOperand(
    notdec::mlsub::MLsubRecovery &Recovery, ConstraintsGenerator &G,
    notdec::mlsub::MLsubRecovery::OverrideBuildContext &Ctx,
    llvm::Function &Func, const llvm::json::Object *Bindings,
    const llvm::json::Value &Value, llvm::StringRef Path) {
  validateExtraConstraintOperand(Value, Func, Bindings, Path);
  const auto &Obj = *Value.getAsObject();
  if (auto *TypeValue = Obj.get("type")) {
    return Recovery.buildOverrideType(*TypeValue, Ctx,
                                      appendJSONPath(Path, "type"), false);
  }

  auto Target = resolveExtraConstraintTarget(Obj, Func, Bindings, Path);
  auto Node = G.getNodeOrNull(Target.Value);
  if (Node == nullptr) {
    failExtraConstraints(
        Path, ("target '" + Target.Key + "' has no corresponding node").c_str());
  }
  notdec::mlsub::MLsubRecovery::OverrideTypeRecipe Recipe;
  Recipe.Root = Node;
  return Recipe;
}

void applyPNDiffOverrides(ConstraintsGenerator &G, llvm::Function &Func,
                          const llvm::json::Object &Spec,
                          llvm::StringRef FuncPath, bool *WroteHeader) {
  auto *PNDiffValue = Spec.get("pndiff");
  if (PNDiffValue == nullptr) {
    return;
  }

  const auto &PNDiffArray =
      requireArray(*PNDiffValue, appendJSONPath(FuncPath, "pndiff"));
  std::map<std::string, OverridePNDiffState> SeenTargets;
  for (size_t Index = 0; Index < PNDiffArray.size(); ++Index) {
    auto EntryPath =
        appendJSONIndexPath(appendJSONPath(FuncPath, "pndiff"), Index);
    const auto &EntryObj = requireObject(PNDiffArray[Index], EntryPath);
    auto Target = resolvePNDiffTarget(EntryObj, Func, EntryPath);
      if (Target.Key.empty()) {
        continue;
      }
    auto State = parsePNDiffState(EntryObj, EntryPath);

    auto [It, Inserted] = SeenTargets.insert({Target.Key, State});
    if (!Inserted && It->second != State) {
      failSignatureOverride(
          EntryPath,
          ("conflicting duplicate pndiff target '" + Target.Key + "'").c_str());
    }
    if (!Inserted) {
      continue;
    }

    auto *Node = G.getPNINodeOrNull(Target.Value);
    if (Node == nullptr) {
      failSignatureOverride(
          EntryPath,
          ("pndiff target '" + Target.Key + "' has no corresponding node")
              .c_str());
    }
    if (!Node->isPNRelated()) {
      if (State == OverridePNDiffState::Number) {
        if (applyNumberOverrideToCompatibleCastUsers(G, Target.Value)) {
          continue;
        }
        warnIgnoredPNDiffOverride("override", EntryPath, Target.Key, State,
                                  Target.Value, WroteHeader);
        continue;
      }
      failSignatureOverride(
          EntryPath,
          ("pndiff target '" + Target.Key +
           "' is not pointer-sized int or pointer")
              .c_str());
    }

    switch (State) {
    case OverridePNDiffState::Ptr:
      Node->setPtr();
      break;
    case OverridePNDiffState::Number:
      Node->setNonPtr();
      break;
    }
  }
}

void applyExtraConstraintPNDiffs(ConstraintsGenerator &G, llvm::Function &Func,
                                 const llvm::json::Object &Spec,
                                 llvm::StringRef FuncPath,
                                 bool *WroteHeader) {
  auto *Bindings = getExtraConstraintBindings(Spec, FuncPath);
  auto *ActionsValue = Spec.get("actions");
  if (ActionsValue == nullptr) {
    return;
  }
  const auto *Actions = ActionsValue->getAsArray();
  if (Actions == nullptr) {
    failExtraConstraints(appendJSONPath(FuncPath, "actions"), "expected array");
  }

  std::map<std::string, OverridePNDiffState> SeenTargets;
  for (size_t Index = 0; Index < Actions->size(); ++Index) {
    auto ActionPath =
        appendJSONIndexPath(appendJSONPath(FuncPath, "actions"), Index);
    const auto *ActionObj = (*Actions)[Index].getAsObject();
    if (ActionObj == nullptr) {
      failExtraConstraints(ActionPath, "expected object");
    }
    auto Kind = ActionObj->getString("kind");
    if (!Kind) {
      failExtraConstraints(ActionPath, "missing or invalid string field 'kind'");
    }
    if (*Kind != "pndiff") {
      continue;
    }

    auto Target = resolveExtraConstraintPNDiffTarget(*ActionObj, Func, Bindings,
                                                     ActionPath);
    auto State = parseExtraConstraintPNDiffState(*ActionObj, ActionPath);
    auto [It, Inserted] = SeenTargets.insert({Target.Key, State});
    if (!Inserted && It->second != State) {
      failExtraConstraints(
          ActionPath,
          ("conflicting duplicate pndiff target '" + Target.Key + "'").c_str());
    }
    if (!Inserted) {
      continue;
    }

    auto *Node = G.getPNINodeOrNull(Target.Value);
    if (Node == nullptr) {
      failExtraConstraints(
          ActionPath,
          ("pndiff target '" + Target.Key + "' has no corresponding node")
              .c_str());
    }
    if (!Node->isPNRelated()) {
      if (State == OverridePNDiffState::Number) {
        if (applyNumberOverrideToCompatibleCastUsers(G, Target.Value)) {
          continue;
        }
        warnIgnoredPNDiffOverride("extra constraints", ActionPath, Target.Key,
                                  State, Target.Value, WroteHeader);
        continue;
      }
      failExtraConstraints(
          ActionPath,
          ("pndiff target '" + Target.Key +
           "' is not pointer-sized int or pointer")
              .c_str());
    }

    switch (State) {
    case OverridePNDiffState::Ptr:
      Node->setPtr();
      break;
    case OverridePNDiffState::Number:
      Node->setNonPtr();
      break;
    }
  }
}

void loadOverrideFileImpl(llvm::Module &M, const char *Path,
                          llvm::json::Value &Doc,
                          std::set<llvm::Function *> &Funcs,
                          bool StrictValidation, bool RequireDefinition) {
  llvm::StringRef Kind = getOverrideKindLabel(RequireDefinition);
  llvm::errs() << "Loading MLsub " << Kind << " override from: " << Path
               << "\n";
  auto Parsed = llvm::json::parse(readFileToString(Path));
  if (!Parsed) {
    failSignatureOverride("",
                          ("JSON parse failed for " + std::string(Path)).c_str());
  }

  const auto &Root = requireObject(*Parsed, "<root>");
  auto Version = Root.getInteger("version");
  if (!Version || *Version != 1) {
    failSignatureOverride("<root>", "expected version = 1");
  }

  const auto *Functions = Root.getObject("functions");
  if (Functions == nullptr) {
    failSignatureOverride("<root>", "missing object field 'functions'");
  }

  std::size_t MissingOverrideFunctions = 0;
  llvm::SmallVector<std::string, 3> MissingOverrideSamples;
  for (const auto &Ent : *Functions) {
    std::string FuncPath = appendJSONPath("functions", Ent.first);
    const auto &Spec = requireObject(Ent.second, FuncPath);
    if (!overrideAllowedForModule(Spec, FuncPath, M)) {
      continue;
    }

    auto *Func = M.getFunction(Ent.first);
    if (Func == nullptr) {
      // An override file usually lists library functions the module does not
      // contain; one warning per entry drowns the interactive log.
      ++MissingOverrideFunctions;
      if (MissingOverrideSamples.size() < 3) {
        MissingOverrideSamples.push_back(Ent.first.str());
      }
      continue;
    }

    bool HasFunctionType =
        hasFunctionTypeOverride(Spec, FuncPath, RequireDefinition);
    if (HasFunctionType) {
      auto *Args = Spec.getArray("args");
      if (Args == nullptr) {
        failSignatureOverride(FuncPath, "field 'args' must be an array");
      }
      if (Func->isVarArg()) {
        if (StrictValidation) {
          failSignatureOverride(FuncPath,
                                "vararg functions are not supported yet");
        }
        llvm::errs() << "Warning: skip MLsub " << Kind
                     << " override for vararg " << Func->getName() << "\n";
        continue;
      }
      if (Args->size() != Func->arg_size()) {
        if (StrictValidation) {
          failSignatureOverride(
              FuncPath,
              ("override arg count does not match LLVM function '"
               + Func->getName().str() + "'")
                  .c_str());
        }
        llvm::errs() << "Warning: skip MLsub " << Kind << " override for "
                     << Func->getName() << " because arg count mismatched\n";
        continue;
      }
      if (RequireDefinition && Func->isDeclaration()) {
        if (StrictValidation) {
          failSignatureOverride(
              FuncPath, "signature override requires a function definition");
        }
        llvm::errs() << "Warning: skip MLsub signature override for declaration "
                     << Func->getName() << "\n";
        continue;
      }
    }
    if (auto *Constraints = Spec.get("constraints")) {
      const auto &ConstraintsArray =
          requireArray(*Constraints, appendJSONPath(FuncPath, "constraints"));
      for (size_t Index = 0; Index < ConstraintsArray.size(); ++Index) {
        auto ConstraintPath = appendJSONIndexPath(
            appendJSONPath(FuncPath, "constraints"), Index);
        const auto &ConstraintObj =
            requireObject(ConstraintsArray[Index], ConstraintPath);
        auto Kind = requireString(ConstraintObj, "kind", ConstraintPath);
        if (Kind != "subtype") {
          failSignatureOverride(ConstraintPath,
                                "only subtype constraints are supported");
        }
        if (ConstraintObj.get("lhs") == nullptr ||
            ConstraintObj.get("rhs") == nullptr) {
          failSignatureOverride(ConstraintPath,
                                "constraint requires lhs and rhs");
        }
      }
    }
    if (auto *PNDiff = Spec.get("pndiff")) {
      const auto &PNDiffArray =
          requireArray(*PNDiff, appendJSONPath(FuncPath, "pndiff"));
      std::map<std::string, OverridePNDiffState> SeenTargets;
      for (size_t Index = 0; Index < PNDiffArray.size(); ++Index) {
        auto EntryPath =
            appendJSONIndexPath(appendJSONPath(FuncPath, "pndiff"), Index);
        const auto &EntryObj = requireObject(PNDiffArray[Index], EntryPath);
        auto Target = resolvePNDiffTarget(EntryObj, *Func, EntryPath);
        if (Target.Key.empty()) {
          continue;
        }
        auto State = parsePNDiffState(EntryObj, EntryPath);
        auto [It, Inserted] = SeenTargets.insert({Target.Key, State});
        if (!Inserted && It->second != State) {
          failSignatureOverride(
              EntryPath,
              ("conflicting duplicate pndiff target '" + Target.Key + "'")
                  .c_str());
        }
      }
    }
    if (Spec.get("is_polymorphic") != nullptr &&
        !Spec.getBoolean("is_polymorphic")) {
      failSignatureOverride(appendJSONPath(FuncPath, "is_polymorphic"),
                            "expected boolean");
    }
    if (Spec.get("opaque_body") != nullptr &&
        !Spec.getBoolean("opaque_body")) {
      failSignatureOverride(appendJSONPath(FuncPath, "opaque_body"),
                            "expected boolean");
    }

    auto *DocRoot = Doc.getAsObject();
    assert(DocRoot != nullptr);
    auto *DocFunctions = DocRoot->getObject("functions");
    assert(DocFunctions != nullptr);
    (*DocFunctions)[Ent.first] = Ent.second;
    Funcs.insert(Func);
  }
  if (MissingOverrideFunctions != 0) {
    llvm::errs() << "Warning: MLsub " << Kind << " override: "
                 << MissingOverrideFunctions
                 << " function(s) not present in this module (first: "
                 << llvm::join(MissingOverrideSamples, ", ") << ")\n";
  }
}

const llvm::json::Value *getOverrideSpecImpl(
    const llvm::json::Value &Doc, const std::set<llvm::Function *> &Funcs,
    const llvm::Function &Func) {
  if (Funcs.count(const_cast<llvm::Function *>(&Func)) == 0) {
    return nullptr;
  }

  const auto *Root = Doc.getAsObject();
  if (Root == nullptr) {
    return nullptr;
  }
  const auto *Functions = Root->getObject("functions");
  if (Functions == nullptr) {
    return nullptr;
  }
  return Functions->get(Func.getName());
}

void validateExtraConstraintsAnchor(const llvm::json::Object &Root,
                                    const llvm::Module &M,
                                    llvm::StringRef ModuleSHA256Hex) {
  auto *AnchorValue = Root.get("ir_anchor");
  if (AnchorValue == nullptr) {
    return;
  }
  const auto *Anchor = AnchorValue->getAsObject();
  if (Anchor == nullptr) {
    failExtraConstraints("ir_anchor", "expected object");
  }

  auto Stage = requireString(*Anchor, "stage", "ir_anchor");
  if (Stage != "mlsub-input") {
    failExtraConstraints("ir_anchor.stage",
                         "expected stage = 'mlsub-input'");
  }

  auto SHA256 = Anchor->getString("sha256");
  if (!SHA256) {
    failExtraConstraints("ir_anchor.sha256",
                         "missing or invalid string field 'sha256'");
  }
  if (*SHA256 != ModuleSHA256Hex) {
    failExtraConstraints("ir_anchor.sha256",
                         ("sha256 mismatch: expected " +
                          ModuleSHA256Hex.str() + ", current " + SHA256->str())
                             .c_str());
  }

  if (auto DataLayout = Anchor->getString("data_layout")) {
    auto Current = M.getDataLayout().getStringRepresentation();
    if (*DataLayout != Current) {
      failExtraConstraints("ir_anchor.data_layout",
                           ("data layout mismatch: expected " + Current).c_str());
    }
  }

  if (auto TargetTriple = Anchor->getString("target_triple")) {
    auto Current = M.getTargetTriple().str();
    if (*TargetTriple != Current) {
      failExtraConstraints(
          "ir_anchor.target_triple",
          ("target triple mismatch: expected " + Current).c_str());
    }
  }
}

void validateExtraConstraintFunctions(const llvm::json::Object &Root,
                                      llvm::Module &M,
                                      llvm::json::Value &Doc,
                                      std::set<llvm::Function *> &Funcs) {
  auto *FunctionsValue = Root.get("functions");
  if (FunctionsValue == nullptr) {
    return;
  }
  const auto *Functions = FunctionsValue->getAsObject();
  if (Functions == nullptr) {
    failExtraConstraints("functions", "expected object");
  }

  for (const auto &Ent : *Functions) {
    std::string FuncPath = appendJSONPath("functions", Ent.first);
    const auto *Spec = Ent.second.getAsObject();
    if (Spec == nullptr) {
      failExtraConstraints(FuncPath, "expected object");
    }
    if (!overrideAllowedForModule(*Spec, FuncPath, M)) {
      continue;
    }

    auto *Func = M.getFunction(Ent.first);
    if (Func == nullptr) {
      llvm::errs() << "Warning: MLsub extra constraints function not found: "
                   << Ent.first << "\n";
      continue;
    }

    auto *ActionsValue = Spec->get("actions");
    if (ActionsValue == nullptr) {
      failExtraConstraints(FuncPath, "missing field 'actions'");
    }
    const auto *Actions = ActionsValue->getAsArray();
    if (Actions == nullptr) {
      failExtraConstraints(appendJSONPath(FuncPath, "actions"), "expected array");
    }
    auto *Bindings = getExtraConstraintBindings(*Spec, FuncPath);

    std::map<std::string, OverridePNDiffState> SeenTargets;
    for (size_t Index = 0; Index < Actions->size(); ++Index) {
      auto ActionPath =
          appendJSONIndexPath(appendJSONPath(FuncPath, "actions"), Index);
      const auto *ActionObj = (*Actions)[Index].getAsObject();
      if (ActionObj == nullptr) {
        failExtraConstraints(ActionPath, "expected object");
      }
      auto Kind = ActionObj->getString("kind");
      if (!Kind) {
        failExtraConstraints(ActionPath,
                             "missing or invalid string field 'kind'");
      }
      if (*Kind == "pndiff") {
        auto Target = resolveExtraConstraintPNDiffTarget(*ActionObj, *Func,
                                                         Bindings, ActionPath);
        auto State = parseExtraConstraintPNDiffState(*ActionObj, ActionPath);
        auto [It, Inserted] = SeenTargets.insert({Target.Key, State});
        if (!Inserted && It->second != State) {
          failExtraConstraints(
              ActionPath,
              ("conflicting duplicate pndiff target '" + Target.Key + "'")
                  .c_str());
        }
        continue;
      }
      if (*Kind == "subtype" || *Kind == "equal") {
        auto *LHSValue = ActionObj->get("lhs");
        auto *RHSValue = ActionObj->get("rhs");
        if (LHSValue == nullptr || RHSValue == nullptr) {
          failExtraConstraints(ActionPath, "constraint action requires lhs and rhs");
        }
        validateExtraConstraintOperand(
            *LHSValue, *Func, Bindings, appendJSONPath(ActionPath, "lhs"));
        validateExtraConstraintOperand(
            *RHSValue, *Func, Bindings, appendJSONPath(ActionPath, "rhs"));
        continue;
      }
      failExtraConstraints(
          ActionPath,
          "only actions.kind = 'pndiff', 'subtype', or 'equal' is supported currently");
    }

    auto *DocRoot = Doc.getAsObject();
    assert(DocRoot != nullptr);
    auto *DocFunctions = DocRoot->getObject("functions");
    assert(DocFunctions != nullptr);
    (*DocFunctions)[Ent.first] = Ent.second;
    Funcs.insert(Func);
  }
}

void applyExtraConstraintSubtypeActions(notdec::mlsub::MLsubRecovery &Recovery,
                                        ConstraintsGenerator &G,
                                        llvm::Function &Func,
                                        const llvm::json::Object &Spec,
                                        llvm::StringRef FuncPath) {
  auto *Bindings = getExtraConstraintBindings(Spec, FuncPath);
  auto *ActionsValue = Spec.get("actions");
  if (ActionsValue == nullptr) {
    return;
  }
  const auto *Actions = ActionsValue->getAsArray();
  if (Actions == nullptr) {
    failExtraConstraints(appendJSONPath(FuncPath, "actions"), "expected array");
  }

  notdec::mlsub::MLsubRecovery::OverrideBuildContext Ctx{
      .Generator = G, .Func = Func};
  for (size_t Index = 0; Index < Actions->size(); ++Index) {
    auto ActionPath =
        appendJSONIndexPath(appendJSONPath(FuncPath, "actions"), Index);
    const auto *ActionObj = (*Actions)[Index].getAsObject();
    if (ActionObj == nullptr) {
      failExtraConstraints(ActionPath, "expected object");
    }
    auto Kind = ActionObj->getString("kind");
    if (!Kind) {
      failExtraConstraints(ActionPath, "missing or invalid string field 'kind'");
    }
    if (*Kind != "subtype" && *Kind != "equal") {
      continue;
    }

    auto *LHSValue = ActionObj->get("lhs");
    auto *RHSValue = ActionObj->get("rhs");
    if (LHSValue == nullptr || RHSValue == nullptr) {
      failExtraConstraints(ActionPath, "constraint action requires lhs and rhs");
    }
    auto LHSRecipe =
        buildExtraConstraintOperand(Recovery, G, Ctx, Func, Bindings, *LHSValue,
                                    appendJSONPath(ActionPath, "lhs"));
    auto RHSRecipe =
        buildExtraConstraintOperand(Recovery, G, Ctx, Func, Bindings, *RHSValue,
                                    appendJSONPath(ActionPath, "rhs"));
    Recovery.applyOverrideRecipe(G, LHSRecipe);
    Recovery.applyOverrideRecipe(G, RHSRecipe);
    G.addSubtype(LHSRecipe.Root, RHSRecipe.Root);
    if (*Kind == "equal") {
      G.addSubtype(RHSRecipe.Root, LHSRecipe.Root);
    }
  }
}

struct UTypeVariableDetail {
  std::string Name;
  std::uint32_t Id = 0;
  std::uint32_t Size = 0;
  std::set<std::uint32_t> OriginIds;
};

struct VarOriginEntry {
  UTypeVariableDetail Detail;
  std::set<std::string> RootLabels;
};

std::string formatExtValueMappingLabel(
    ExtValuePtr Value, ExtValueLabelCache *Cache = nullptr);
std::string formatExtValueList(const std::set<ExtValuePtr> &Values,
                               ExtValueLabelCache *Cache);
std::string formatOriginIdSummary(const std::set<std::uint32_t> &OriginIds);
void appendVarOriginEntries(std::map<std::uint32_t, VarOriginEntry> &Entries,
                            const binarysub::UTypePtr &Ty,
                            llvm::StringRef RootLabel);

void appendDebugValueTypes(
    llvm::StringRef DebugDir, llvm::StringRef SCCName,
    DSUMap<ExtValuePtr, SimpleType> &V2N,
    const std::set<ExtValuePtr> &ContraVariantValues,
    const std::map<binarysub::PolarVar, binarysub::UTypePtr> &Res,
    const std::map<std::uint32_t, std::set<ExtValuePtr>> &OriginalVariableSources,
    bool SolveMemory, const binarysub::PolarVar &PolMem,
    ExtValueLabelCache *DebugLabelCache) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(join(DebugDir.str(), kValueTypesFile.str()), EC,
                           llvm::sys::fs::OF_Append);
  if (EC) {
    llvm::errs() << "Error printing to " << kValueTypesFile << ", "
                 << EC.message() << "\n";
    return;
  }

  // A Redis SCC can produce multi-megabyte UType strings for hundreds of
  // thousands of values. Keeping every completed line until the final sort
  // retained the whole 15 GB ValueTypes file in memory. The line prefix is the
  // polarity plus stable value label; sort that small key, then format and
  // write one full UType line at a time.
  struct DebugValueTypeEntry {
    std::string SortPrefix;
    SimpleType Type;
  };
  std::vector<DebugValueTypeEntry> Entries;
  Entries.reserve(V2N.size());
  for (const auto &Ent : V2N) {
    std::string Prefix =
        ContraVariantValues.count(Ent.first) == 0 ? "[+] " : "[-] ";
    Prefix += formatExtValueMappingLabel(Ent.first, DebugLabelCache);
    Entries.push_back({std::move(Prefix), Ent.second});
  }
  std::sort(Entries.begin(), Entries.end(),
            [](const DebugValueTypeEntry &Lhs,
               const DebugValueTypeEntry &Rhs) {
              return Lhs.SortPrefix < Rhs.SortPrefix;
            });

  auto findSolvedType = [&](const DebugValueTypeEntry &Entry, bool Pos)
      -> binarysub::UTypePtr {
    if (!Entry.Type->isVariableState()) {
      return nullptr;
    }
    auto It = Res.find(binarysub::PolarVar{.var = Entry.Type, .pos = Pos});
    if (It == Res.end() || !It->second) {
      return nullptr;
    }
    return It->second;
  };

  // Build one printer for the whole SCC section. This lets a recursive record
  // shared by many value rows be declared once before the rows instead of
  // repeating the same declaration in every printType() result.
  std::vector<binarysub::UTypePtr> PrintRoots;
  PrintRoots.reserve(Entries.size() * 2 + (SolveMemory ? 1 : 0));
  for (const auto &Entry : Entries) {
    if (auto Lower = findSolvedType(Entry, true)) {
      PrintRoots.push_back(Lower);
    }
    if (auto Upper = findSolvedType(Entry, false)) {
      PrintRoots.push_back(Upper);
    }
  }
  if (SolveMemory) {
    auto It = Res.find(PolMem);
    if (It != Res.end() && It->second) {
      PrintRoots.push_back(It->second);
    }
  }
  binarysub::UTypePrintSession PrintSession(PrintRoots);

  auto formatSolvedType = [&](const DebugValueTypeEntry &Entry, bool Pos) {
    if (!Entry.Type->isVariableState()) {
      return binarysub::debug_string(Entry.Type);
    }
    auto It = Res.find(binarysub::PolarVar{.var = Entry.Type, .pos = Pos});
    if (It == Res.end() || !It->second) {
      return std::string("<null>");
    }
    return PrintSession.print(It->second);
  };
  auto formatLine = [&](const DebugValueTypeEntry &Entry) {
    return Entry.SortPrefix + " => lower=" + formatSolvedType(Entry, true) +
           " ; upper=" + formatSolvedType(Entry, false);
  };
  auto writeEntry = [&](const DebugValueTypeEntry &Entry) {
    Out << Entry.SortPrefix << " => lower=" << formatSolvedType(Entry, true)
        << " ; upper=" << formatSolvedType(Entry, false) << "\n";
  };

  Out << "## SCC: " << SCCName << "\n";
  if (PrintSession.hasDeclarations()) {
    Out << "### Shared UTypes\n";
    Out << PrintSession.printDeclarations() << "\n";
  }
  for (std::size_t Begin = 0; Begin < Entries.size();) {
    std::size_t End = Begin + 1;
    while (End < Entries.size() &&
           Entries[End].SortPrefix == Entries[Begin].SortPrefix) {
      ++End;
    }
    if (End == Begin + 1) {
      writeEntry(Entries[Begin]);
    } else {
      // Stable labels should be unique. If malformed input produces a
      // collision, retain the old full-line lexicographic order locally.
      std::vector<std::string> CollisionLines;
      CollisionLines.reserve(End - Begin);
      for (std::size_t Index = Begin; Index < End; ++Index) {
        CollisionLines.push_back(formatLine(Entries[Index]));
      }
      std::sort(CollisionLines.begin(), CollisionLines.end());
      for (const auto &Line : CollisionLines) {
        Out << Line << "\n";
      }
    }
    Begin = End;
  }
  // `[memory]` sorts after the `[+]` and `[-]` value prefixes, so streaming it
  // last preserves the previous complete-file order.
  if (SolveMemory) {
    auto It = Res.find(PolMem);
    Out << "[memory] <memory> => ";
    if (It == Res.end() || !It->second) {
      Out << "<null>";
    } else {
      Out << PrintSession.print(It->second);
    }
    Out << "\n";
  }
  Out << "\n";
}

void appendDebugVarOrigins(
    llvm::StringRef DebugDir, llvm::StringRef SCCName,
    DSUMap<ExtValuePtr, SimpleType> &V2N,
    const std::set<ExtValuePtr> &ContraVariantValues,
    const std::map<binarysub::PolarVar, binarysub::UTypePtr> &Res,
    const std::map<std::uint32_t, std::set<ExtValuePtr>> &OriginalVariableSources,
    bool SolveMemory, const binarysub::PolarVar &PolMem,
    ExtValueLabelCache *DebugLabelCache,
    const std::vector<std::string> *BoundOriginDescriptions) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(join(DebugDir.str(), kVarOriginsFile.str()), EC,
                           llvm::sys::fs::OF_Append);
  if (EC) {
    llvm::errs() << "Error printing to " << kVarOriginsFile << ", "
                 << EC.message() << "\n";
    return;
  }

  auto getPol = [&](ExtValuePtr V) { return !ContraVariantValues.count(V); };
  std::map<std::uint32_t, VarOriginEntry> Entries;

  for (const auto &Ent : V2N) {
    if (!Ent.second->isVariableState()) {
      continue;
    }
    bool Pol = getPol(Ent.first);
    auto It = Res.find(binarysub::PolarVar{.var = Ent.second, .pos = Pol});
    if (It == Res.end() || !It->second) {
      continue;
    }
    appendVarOriginEntries(
        Entries, It->second,
        formatExtValueMappingLabel(Ent.first, DebugLabelCache));
  }
  if (SolveMemory) {
    auto It = Res.find(PolMem);
    if (It != Res.end() && It->second) {
      appendVarOriginEntries(Entries, It->second, "<memory>");
    }
  }

  Out << "## SCC: " << SCCName << "\n";
  if (Entries.empty()) {
    Out << "No UType variables in this SCC.\n\n";
    return;
  }

  for (const auto &[Id, Entry] : Entries) {
    const auto &Detail = Entry.Detail;
    Out << "ut#" << Id << " " << Detail.Name << " ; size=" << Detail.Size
        << " ; origins=" << formatOriginIdSummary(Detail.OriginIds) << "\n";
    Out << "  appears-in: " << llvm::join(Entry.RootLabels, " | ") << "\n";
    for (auto OriginId : Detail.OriginIds) {
      Out << "  vs#" << OriginId << " => ";
      if (auto It = OriginalVariableSources.find(OriginId);
          It != OriginalVariableSources.end()) {
        Out << formatExtValueList(It->second, DebugLabelCache);
      } else {
        Out << "<unknown>";
      }
      Out << "\n";
    }
    Out << "\n";
  }

#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
  // Which host constraint introduced each surviving bound.  A field of the
  // converted HType points at a UType variable whose origins are the vs# ids
  // printed above; the entries below say which ptr-add / access put the bound
  // there in the first place.
  {
    std::map<std::uint32_t, SimpleType> VarsById;
    for (const auto &Ent : V2N) {
      auto *State = Ent.second ? Ent.second->getAsVariableState() : nullptr;
      if (State != nullptr && State->mergedInto == nullptr) {
        VarsById[State->id] = Ent.second;
      }
    }
    std::set<std::uint32_t> UsedOrigins;
    std::ostringstream Body;
    auto dumpSide = [&](const SimpleType &Var, llvm::StringRef Side,
                        const std::vector<SimpleType> &Bounds,
                        const std::vector<std::shared_ptr<const binarysub::SmallIdSet>>
                            &Origins) {
      for (std::size_t I = 0; I < Origins.size() && I < Bounds.size(); ++I) {
        const auto &Set = Origins[I];
        if (!Set || Set->empty()) {
          continue;
        }
        std::string BoundText = binarysub::debug_string(Bounds[I]);
        if (BoundText.size() > 160) {
          BoundText.resize(160);
          BoundText += "...";
        }
        Body << "vs#" << Var->getAsVariableState()->id << " " << Side.str()
             << "[" << I << "] " << BoundText << "\n    origins=[";
        for (auto OriginId : *Set) {
          Body << "o#" << OriginId << " ";
          UsedOrigins.insert(OriginId);
        }
        Body << "]\n";
      }
    };
    for (const auto &[Id, Var] : VarsById) {
      auto *State = Var->getAsVariableState();
      dumpSide(Var, "lower", State->lowerBounds, State->lowerBoundOrigins);
      dumpSide(Var, "upper", State->upperBounds, State->upperBoundOrigins);
    }
    if (!UsedOrigins.empty()) {
      Out << "## Bound origins\n";
      Out << Body.str();
      Out << "## Bound origin legend\n";
      for (auto OriginId : UsedOrigins) {
        Out << "o#" << OriginId << " = ";
        if (BoundOriginDescriptions != nullptr &&
            OriginId < BoundOriginDescriptions->size()) {
          Out << (*BoundOriginDescriptions)[OriginId];
        } else {
          Out << "<unknown>";
        }
        Out << "\n";
      }
      Out << "\n";
    }
  }
#endif
}

void writeCallSlotMergeDecisions(llvm::StringRef Path, const AllGraphs &AG) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Error printing to " << Path << ", " << EC.message()
                 << "\n";
    return;
  }

  std::size_t Total = 0;
  std::map<std::string, std::size_t> DecisionCounts;
  for (const auto &Data : AG.AllSCCs) {
    if (Data.Generator == nullptr) {
      continue;
    }
    for (const auto &Decision : Data.Generator->CallSlotMergeDecisions) {
      ++Total;
      ++DecisionCounts[Decision.Decision];
    }
  }

  Out << "# Call slot merge decisions\n\n";
  Out << "total: " << Total << "\n";
  for (const auto &[Decision, Count] : DecisionCounts) {
    Out << Decision << ": " << Count << "\n";
  }
  Out << "\n";

  for (const auto &Data : AG.AllSCCs) {
    if (Data.Generator == nullptr ||
        Data.Generator->CallSlotMergeDecisions.empty()) {
      continue;
    }
    Out << "## SCC: " << Data.SCCName << "\n\n";
    std::size_t Index = 0;
    for (const auto &Decision : Data.Generator->CallSlotMergeDecisions) {
      Out << "### Decision " << ++Index << "\n";
      Out << "transaction: " << Decision.TransactionId << "\n";
      Out << "target: " << Decision.Target << "\n";
      Out << "policy: " << Decision.Policy << "\n";
      Out << "decision: " << Decision.Decision << "\n";
      Out << "reason: " << Decision.Reason << "\n";
      Out << "formal: " << Decision.Formal << "\n";
      Out << "touched-nodes: " << Decision.TouchedNodes << "\n";
      Out << "entries:\n";
      for (const auto &Entry : Decision.Entries) {
        Out << "  - " << Entry << "\n";
      }
      Out << "roots:\n";
      for (const auto &Root : Decision.Roots) {
        Out << "  - " << Root << "\n";
      }
      Out << "recursive-merges:\n";
      for (const auto &Merge : Decision.RecursiveMerges) {
        Out << "  - " << Merge << "\n";
      }
      Out << "\n";
    }
  }
}

llvm::StringRef
localSubtypeMergeModeName(ConstraintsGenerator::LocalSubtypeMergeMode Mode) {
  switch (Mode) {
  case ConstraintsGenerator::LocalSubtypeMergeMode::StructPointer:
    return "struct-pointer";
  case ConstraintsGenerator::LocalSubtypeMergeMode::Pointer:
    return "pointer";
  case ConstraintsGenerator::LocalSubtypeMergeMode::AllLocal:
    return "all-local";
  case ConstraintsGenerator::LocalSubtypeMergeMode::None:
    return "none";
  }
  llvm_unreachable("unknown local subtype merge mode");
}

void writeLocalSubtypeMergeStats(llvm::StringRef Path, const AllGraphs &AG) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Error printing to " << Path << ", " << EC.message()
                 << "\n";
    return;
  }

  std::size_t Checks = 0;
  std::size_t BasicCandidates = 0;
  std::size_t SameFunctionCandidates = 0;
  std::size_t PointerCandidates = 0;
  std::size_t Accepted = 0;
  std::size_t RefusedByNone = 0;
  std::size_t ReplaceBoundMergeEvents = 0;
  std::size_t AuxiliaryMergeEvents = 0;
  std::size_t EarlyCallMerged = 0;
  std::map<std::string, std::size_t> SubtypeFailures;
  for (const auto &Data : AG.AllSCCs) {
    if (Data.Generator == nullptr) {
      continue;
    }
    Checks += Data.Generator->LocalSubtypeHookChecks;
    BasicCandidates += Data.Generator->LocalSubtypeBasicCandidates;
    SameFunctionCandidates +=
        Data.Generator->LocalSubtypeSameFunctionCandidates;
    PointerCandidates += Data.Generator->LocalSubtypePointerCandidates;
    Accepted += Data.Generator->LocalSubtypeAccepted;
    RefusedByNone += Data.Generator->LocalSubtypeRefusedNoLocalMode;
    ReplaceBoundMergeEvents +=
        Data.Generator->LocalSubtypeReplaceBoundMergeEvents;
    AuxiliaryMergeEvents += Data.Generator->LocalSubtypeAuxiliaryMergeEvents;
    EarlyCallMerged += Data.Generator->EarlyCallInterfaceMerged;
    for (const auto &[Reason, Count] :
         Data.Generator->SubtypeConstraintFailures) {
      SubtypeFailures[Reason] += Count;
    }
  }

  Out << "# Local subtype merge experiment\n\n";
  Out << "hook-checks: " << Checks << "\n";
  Out << "same-level-size-candidates: " << BasicCandidates << "\n";
  Out << "same-function-candidates: " << SameFunctionCandidates << "\n";
  Out << "pointer-candidates: " << PointerCandidates << "\n";
  Out << "refused-by-mode-none: " << RefusedByNone << "\n";
  Out << "accepted: " << Accepted << "\n";
  Out << "policy-replace-bound-merge-events: " << ReplaceBoundMergeEvents
      << "\n";
  Out << "policy-auxiliary-merge-events: " << AuxiliaryMergeEvents << "\n";
  Out << "policy-merge-events: "
      << ReplaceBoundMergeEvents + AuxiliaryMergeEvents << "\n\n";
  Out << "early-call-interface-merged: " << EarlyCallMerged << "\n\n";
  Out << "subtype-constraint-failures: ";
  std::size_t TotalSubtypeFailures = 0;
  for (const auto &[_, Count] : SubtypeFailures) {
    TotalSubtypeFailures += Count;
  }
  Out << TotalSubtypeFailures << "\n";
  for (const auto &[Reason, Count] : SubtypeFailures) {
    Out << "  - " << Count << " x " << Reason << "\n";
  }
  Out << "\n";

  for (const auto &Data : AG.AllSCCs) {
    if (Data.Generator == nullptr) {
      continue;
    }
    const auto &G = *Data.Generator;
    Out << "## SCC: " << Data.SCCName << "\n";
    Out << "mode: " << localSubtypeMergeModeName(G.LocalSubtypeMode) << "\n";
    Out << "hook-checks: " << G.LocalSubtypeHookChecks << "\n";
    Out << "same-level-size-candidates: " << G.LocalSubtypeBasicCandidates
        << "\n";
    Out << "same-function-candidates: " << G.LocalSubtypeSameFunctionCandidates
        << "\n";
    Out << "pointer-candidates: " << G.LocalSubtypePointerCandidates << "\n";
    Out << "accepted: " << G.LocalSubtypeAccepted << "\n";
    Out << "policy-replace-bound-merge-events: "
        << G.LocalSubtypeReplaceBoundMergeEvents << "\n";
    Out << "policy-auxiliary-merge-events: "
        << G.LocalSubtypeAuxiliaryMergeEvents << "\n";
    Out << "policy-merge-events: "
        << G.LocalSubtypeReplaceBoundMergeEvents +
               G.LocalSubtypeAuxiliaryMergeEvents
        << "\n\n";
    Out << "early-call-interface-enabled: "
        << (G.EnableEarlyCallInterfaceMerge ? "true" : "false") << "\n";
    Out << "early-call-interface-merged: " << G.EarlyCallInterfaceMerged
        << "\n\n";
    std::size_t SCCSubtypeFailures = 0;
    for (const auto &[_, Count] : G.SubtypeConstraintFailures) {
      SCCSubtypeFailures += Count;
    }
    Out << "subtype-constraint-failures: " << SCCSubtypeFailures << "\n";
    for (const auto &[Reason, Count] : G.SubtypeConstraintFailures) {
      Out << "  - " << Count << " x " << Reason << "\n";
    }
    Out << "\n";
  }
}

std::string formatTypeBuilderRootLabel(ExtValuePtr Value) {
  return toStableString(Value);
}

std::string sanitizeTraceText(llvm::StringRef Text) {
  std::string Result = Text.str();
  for (char &Ch : Result) {
    if (Ch == '\n' || Ch == '\r' || Ch == '\t') {
      Ch = ' ';
    }
  }
  return Result;
}

std::string formatExtValueMappingLabel(ExtValuePtr Value,
                                       ExtValueLabelCache *Cache) {
  if (Cache != nullptr) {
    if (auto It = Cache->find(Value); It != Cache->end()) {
      return It->second;
    }
  }

  std::string Stable = toStableString(Value);
  if (notdec::isFastWorkDir()) {
    if (Cache != nullptr) {
      Cache->emplace(std::move(Value), Stable);
    }
    return Stable;
  }

  std::string Verbose = sanitizeTraceText(toString(Value, true));
  std::string Result;
  if (Stable.empty()) {
    Result = std::move(Verbose);
  } else if (Verbose.empty() || Verbose == Stable) {
    Result = std::move(Stable);
  } else {
    Result = Stable + " (" + Verbose + ")";
  }
  if (Cache != nullptr) {
    Cache->emplace(std::move(Value), Result);
  }
  return Result;
}

void collectUTypeVariableDetailsImpl(
    const binarysub::UTypePtr &Ty, std::unordered_map<std::uint32_t, UTypeVariableDetail> &Out,
    std::unordered_set<const binarysub::UType *> &Seen) {
  if (!Ty || !Seen.insert(Ty).second) {
    return;
  }

  std::visit(
      [&](auto const &Node) {
        using T = std::decay_t<decltype(Node)>;
        if constexpr (std::is_same_v<T, binarysub::UTypeVariable>) {
          auto &Entry = Out[Node.id];
          Entry.Name = Node.name;
          Entry.Id = Node.id;
          Entry.Size = Node.size;
          Entry.OriginIds.insert(Node.originIds.begin(), Node.originIds.end());
        } else if constexpr (std::is_same_v<T, binarysub::UFunctionType>) {
          for (const auto &Arg : Node.args) {
            collectUTypeVariableDetailsImpl(Arg, Out, Seen);
          }
          collectUTypeVariableDetailsImpl(Node.result, Out, Seen);
        } else if constexpr (std::is_same_v<T, binarysub::UUnion> ||
                             std::is_same_v<T, binarysub::UInter>) {
          for (const auto &Term : Node.types) {
            collectUTypeVariableDetailsImpl(Term, Out, Seen);
          }
        } else if constexpr (std::is_same_v<T, binarysub::URecordType>) {
          for (const auto &[_, FieldTy] : Node.fields) {
            collectUTypeVariableDetailsImpl(FieldTy, Out, Seen);
          }
        } else if constexpr (std::is_same_v<T, binarysub::URecursiveType>) {
          collectUTypeVariableDetailsImpl(Node.body, Out, Seen);
        } else if constexpr (std::is_same_v<T, binarysub::UPointerType>) {
          collectUTypeVariableDetailsImpl(Node.load, Out, Seen);
          collectUTypeVariableDetailsImpl(Node.store, Out, Seen);
        }
      },
      Ty->v);
}

std::unordered_map<std::uint32_t, UTypeVariableDetail>
collectUTypeVariableDetails(const binarysub::UTypePtr &Ty) {
  std::unordered_map<std::uint32_t, UTypeVariableDetail> Details;
  std::unordered_set<const binarysub::UType *> Seen;
  collectUTypeVariableDetailsImpl(Ty, Details, Seen);
  return Details;
}

std::string formatExtValueList(const std::set<ExtValuePtr> &Values,
                               ExtValueLabelCache *Cache) {
  if (Values.empty()) {
    return "<none>";
  }
  std::vector<std::string> Labels;
  Labels.reserve(Values.size());
  for (const auto &Value : Values) {
    Labels.push_back(formatExtValueMappingLabel(Value, Cache));
  }
  std::sort(Labels.begin(), Labels.end());
  return llvm::join(Labels, " | ");
}

std::string formatOriginIdSummary(const std::set<std::uint32_t> &OriginIds) {
  std::string Summary;
  bool First = true;
  for (auto OriginId : OriginIds) {
    if (!First) {
      Summary += ",";
    }
    First = false;
    Summary += "vs#" + std::to_string(OriginId);
  }
  if (Summary.empty()) {
    return "<none>";
  }
  return Summary;
}

void appendVarOriginEntries(
    std::map<std::uint32_t, VarOriginEntry> &Entries, const binarysub::UTypePtr &Ty,
    llvm::StringRef RootLabel) {
  auto Details = collectUTypeVariableDetails(Ty);
  for (const auto &[Id, Detail] : Details) {
    auto &Entry = Entries[Id];
    Entry.Detail = Detail;
    Entry.RootLabels.insert(RootLabel.str());
  }
}

std::shared_ptr<ConstraintsGenerator> getFuncCG(AllGraphs &AG,
                                                const llvm::Function *F) {
  auto *CGN = AG.CG->getOrInsertFunction(const_cast<llvm::Function *>(F));
  const auto It = AG.Func2SCCIndex.find(CGN);
  // A node without an SCC has no summary (the call graph may gain nodes after
  // the partition was built).  The index itself is checked as well: a stale
  // entry must degrade to "no summary" instead of throwing out of range.
  if (It == AG.Func2SCCIndex.end() || It->second >= AG.AllSCCs.size()) {
    return nullptr;
  }
  return AG.AllSCCs[It->second].Generator;
}

struct PNDiffStateInfo {
  std::string State;
  unsigned long NodeId = 0;
};

std::string formatPNDiffStateInfo(const PNDiffStateInfo &Info) {
  return Info.State + "#" + std::to_string(Info.NodeId);
}

std::optional<PNDiffStateInfo> getPNDiffStateInfo(ConstraintsGenerator &CG,
                                                  ExtValuePtr Val) {
  auto *Node = CG.getPNINodeOrNull(Val);
  if (Node == nullptr || !Node->isPNRelated()) {
    return std::nullopt;
  }
  if (Node->isPointer() || Node->isNull()) {
    return PNDiffStateInfo{
        .State = "ptr",
        .NodeId = Node->getId(),
    };
  }
  if (Node->isNumber()) {
    return PNDiffStateInfo{
        .State = "num",
        .NodeId = Node->getId(),
    };
  }
  return PNDiffStateInfo{
      .State = "unknown",
      .NodeId = Node->getId(),
  };
}

std::string joinParts(const std::vector<std::string> &Parts) {
  std::string Result;
  for (size_t I = 0; I < Parts.size(); ++I) {
    if (I != 0) {
      Result += ", ";
    }
    Result += Parts[I];
  }
  return Result;
}

std::optional<std::string>
formatInstructionPNDiffComment(ConstraintsGenerator &CG,
                               const llvm::Instruction &Inst) {
  std::vector<std::string> Parts;
  if (!Inst.getType()->isVoidTy()) {
    if (auto State = getPNDiffStateInfo(
            CG, const_cast<llvm::Instruction *>(&Inst))) {
      Parts.push_back("result=" + formatPNDiffStateInfo(*State));
    }
  }
  for (unsigned I = 0; I < Inst.getNumOperands(); ++I) {
    ExtValuePtr Op = Inst.getOperand(I);
    llvmValue2ExtVal(Op, const_cast<llvm::Instruction *>(&Inst), I);
    if (auto State = getPNDiffStateInfo(CG, Op)) {
      Parts.push_back("op" + std::to_string(I) + "=" +
                      formatPNDiffStateInfo(*State));
    }
  }
  if (Parts.empty()) {
    return std::nullopt;
  }
  return "pndiff: " + joinParts(Parts);
}

std::optional<std::string>
formatFunctionPNDiffComment(ConstraintsGenerator &CG, const llvm::Function &F) {
  std::vector<std::string> Parts;
  if (!F.getReturnType()->isVoidTy()) {
    if (auto State = getPNDiffStateInfo(
            CG, ReturnValue{.Func = const_cast<llvm::Function *>(&F)})) {
      Parts.push_back("ret=" + formatPNDiffStateInfo(*State));
    }
  }
  unsigned ArgIndex = 0;
  for (auto &Arg : F.args()) {
    if (auto State =
            getPNDiffStateInfo(CG, const_cast<llvm::Argument *>(&Arg))) {
      Parts.push_back("arg" + std::to_string(ArgIndex) + "=" +
                      formatPNDiffStateInfo(*State));
    }
    ++ArgIndex;
  }
  if (Parts.empty()) {
    return std::nullopt;
  }
  return "pndiff: " + joinParts(Parts);
}

std::string formatConstraintStateSummary(ConstraintsGenerator &CG,
                                         const ConsNode &Cons) {
  auto Nodes = const_cast<ConsNode &>(Cons).getNodes();
  auto formatStateOrUnknown = [&](PNIValue Val) {
    auto State = getPNDiffStateInfo(CG, CG.getPNIExtValue(Val));
    if (!State) {
      return std::string("unknown");
    }
    return formatPNDiffStateInfo(*State);
  };
  auto ResultState = formatStateOrUnknown(Nodes[2]);
  auto LeftState = formatStateOrUnknown(Nodes[0]);
  auto RightState = formatStateOrUnknown(Nodes[1]);
  return "result=" + ResultState + ", op0=" + LeftState +
         ", op1=" + RightState;
}

bool constraintHasUnknownState(ConstraintsGenerator &CG, const ConsNode &Cons) {
  auto Nodes = const_cast<ConsNode &>(Cons).getNodes();
  for (PNIValue Val : Nodes) {
    auto State = getPNDiffStateInfo(CG, CG.getPNIExtValue(Val));
    if (!State || State->State == "unknown") {
      return true;
    }
  }
  return false;
}

void writePNDiffWarnings(const std::string &Path, AllGraphs &AG,
                         bool PrependBlankLine) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC,
                           llvm::sys::fs::OF_Text | llvm::sys::fs::OF_Append);
  if (EC) {
    llvm::errs() << "Cannot open PNDiff warning output file " << Path << ": "
                 << EC.message() << "\n";
    std::abort();
  }

  if (PrependBlankLine) {
    Out << "\n";
  }
  Out << "# Residual PNDiff constraints after solve\n\n";
  bool AnyResidual = false;

  for (auto &Data : AG.AllSCCs) {
    if (!Data.Generator || Data.Generator->PG.Constraints.empty()) {
      continue;
    }

    auto &CG = *Data.Generator;
    bool WroteSCCHeader = false;
    for (const auto &Cons : CG.PG.Constraints) {
      if (!constraintHasUnknownState(CG, Cons)) {
        continue;
      }
      if (!WroteSCCHeader) {
        AnyResidual = true;
        WroteSCCHeader = true;
        Out << "## SCC: " << Data.SCCName << "\n";
      }
      auto Nodes = const_cast<ConsNode &>(Cons).getNodes();
      Out << "kind: " << (Cons.isAdd() ? "Add" : "Sub") << "\n";
      Out << "inst: " << formatPNDiffInstruction(Cons.getInst()) << "\n";
      Out << "result: " << toStableString(CG.getPNIExtValue(Nodes[2])) << "\n";
      Out << "op0: " << toStableString(CG.getPNIExtValue(Nodes[0])) << "\n";
      Out << "op1: " << toStableString(CG.getPNIExtValue(Nodes[1])) << "\n";
      Out << "state: " << formatConstraintStateSummary(CG, Cons) << "\n\n";
    }
  }

  if (!AnyResidual) {
    Out << "No residual Add/Sub constraints with unknown state after solve.\n";
  }
}

class PNDiffAnnotationWriter : public llvm::AssemblyAnnotationWriter {
  AllGraphs &AG;

public:
  explicit PNDiffAnnotationWriter(AllGraphs &AG) : AG(AG) {}

  void emitFunctionAnnot(const llvm::Function *F,
                         llvm::formatted_raw_ostream &OS) override {
    auto CG = getFuncCG(AG, F);
    if (!CG) {
      return;
    }
    auto Comment = formatFunctionPNDiffComment(*CG, *F);
    if (!Comment) {
      return;
    }
    OS << "; " << *Comment << "\n";
  }

  void printInfoComment(const llvm::Value &V,
                        llvm::formatted_raw_ostream &OS) override {
    auto *Inst = llvm::dyn_cast<llvm::Instruction>(&V);
    if (Inst == nullptr) {
      return;
    }
    auto CG = getFuncCG(AG, Inst->getFunction());
    if (!CG) {
      return;
    }
    auto Comment = formatInstructionPNDiffComment(*CG, *Inst);
    if (!Comment) {
      return;
    }
    OS << "; " << *Comment;
  }
};

void writePNDiffAnnotatedModule(const llvm::Module &M, const std::string &Path,
                                AllGraphs &AG) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Cannot open PNDiff annotated IR output file " << Path
                 << ": " << EC.message() << "\n";
    std::abort();
  }
  PNDiffAnnotationWriter Writer(AG);
  M.print(Out, &Writer);
}

// True when `Name` ends in one of the generic allocator entry points.  The
// name is matched component-wise because the microsub2 lifter does not call
// `malloc` directly: calls go through IDA-named PLT stubs
// (`ida_malloc_0x37b0`, `ida__calloc_0x39f0`, ...) or through the synthesized
// opaque-import declarations
// (`__microsub2_opaque_import___imp_malloc_r64_a1_sig_ri64_ai64`).  An exact
// string comparison therefore never matched anything and no generic malloc
// wrapper was ever detected in the microsub2 corpus (all 534 coreutils work
// dirs reported "No generic malloc wrappers detected"), which left
// allocation-site types unified and mixed.
bool isGenericAllocatorName(llvm::StringRef Name) {
  auto isAllocatorComponent = [](llvm::StringRef Component) {
    return Component == "malloc" || Component == "calloc" ||
           Component == "realloc" || Component == "reallocarray" ||
           Component == "recallocarray" || Component == "strdup" ||
           Component == "strndup";
  };
  llvm::StringRef Rest = Name;
  while (!Rest.empty()) {
    auto [Head, Tail] = Rest.split('_');
    if (!Head.empty() && isAllocatorComponent(Head)) {
      return true;
    }
    Rest = Tail;
  }
  return false;
}

bool isMallocWrapperAllocator(const llvm::Function *F) {
  if (F == nullptr || !F->hasName()) {
    return false;
  }
  // Generic allocator entry points whose pure forwarding wrappers can be
  // treated as polymorphic. The use checker below still rejects any function
  // that initializes or otherwise touches the returned memory, so adding the
  // realloc/strdup family only extends detection to the same wrapper shape
  // already accepted for malloc/calloc (tmux's xrealloc/xstrdup etc.).
  // The lifted IR names the import thunks with a leading underscore
  // (_malloc/_realloc), so normalise before the name table lookup; without this
  // coreutils' xmalloc (whose body calls _malloc) is not recognised, its
  // allocation flow breaks and the wrapper is not marked polymorphic.
  llvm::StringRef Name = F->getName();
  while (!Name.empty() && Name.front() == '_') {
    Name = Name.drop_front();
  }
  return isGenericAllocatorName(Name);
}

// Wrappers detected so far in this run.  A wrapper of a wrapper (e.g.
// coreutils' xpalloc -> xrealloc -> realloc) is only recognisable once the
// inner wrapper is known, so detection iterates to a fixpoint and consults
// this set in addition to the libc allocator names.
std::set<const llvm::Function *> &knownAllocatorWrappers() {
  static std::set<const llvm::Function *> Known;
  return Known;
}

bool isIgnorableMallocWrapperUser(const llvm::Instruction *I) {
  auto *CB = llvm::dyn_cast<llvm::CallBase>(I);
  if (CB == nullptr) {
    return false;
  }
  auto *Callee = CB->getCalledFunction();
  if (Callee == nullptr || !Callee->hasName()) {
    return false;
  }
  auto Name = Callee->getName();
  return Name.starts_with("llvm.dbg") || Name.starts_with("llvm.lifetime");
}

bool isKnownNoReturnCall(const llvm::CallBase &CB) {
  if (CB.hasFnAttr(llvm::Attribute::NoReturn)) {
    return true;
  }
  auto *Callee = CB.getCalledFunction();
  if (Callee == nullptr) {
    return false;
  }
  if (Callee->hasFnAttribute(llvm::Attribute::NoReturn)) {
    return true;
  }
  if (!Callee->hasName()) {
    return false;
  }
  auto Name = Callee->getName();
  return Name == "exit" || Name == "_Exit" || Name == "abort" ||
         Name == "__assert_fail";
}

// A pointer-sized integer is how the microsub2 lifter models a pointer *value*
// (memory addresses stay `ptr`); the NotDec frontends use real pointer types.
bool isPointerShapedType(const llvm::Type *Ty, const llvm::Module *M) {
  if (Ty == nullptr) {
    return false;
  }
  if (Ty->isPointerTy()) {
    return true;
  }
  auto *IT = llvm::dyn_cast<llvm::IntegerType>(Ty);
  return IT != nullptr && M != nullptr &&
         IT->getBitWidth() == M->getDataLayout().getPointerSizeInBits(0);
}

bool isPointerShapedValue(const llvm::Value *V) {
  if (V == nullptr) {
    return false;
  }
  if (auto *F = llvm::dyn_cast<llvm::Function>(V)) {
    return isPointerShapedType(F->getReturnType(), F->getParent());
  }
  if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
    return isPointerShapedType(CB->getType(), CB->getModule());
  }
  return isPointerShapedType(V->getType(), nullptr);
}

bool isNullPointerValue(const llvm::Value *V, const llvm::Module *M) {
  auto *C = llvm::dyn_cast_or_null<llvm::Constant>(V);
  return C != nullptr && C->isNullValue() &&
         isPointerShapedType(C->getType(), M);
}

bool blockCanReachReturn(llvm::BasicBlock *Start) {
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> Visited;
  llvm::SmallVector<llvm::BasicBlock *, 16> Worklist;
  Worklist.push_back(Start);

  while (!Worklist.empty()) {
    auto *BB = Worklist.pop_back_val();
    if (!Visited.insert(BB).second) {
      continue;
    }
    if (llvm::isa<llvm::ReturnInst>(BB->getTerminator())) {
      return true;
    }

    bool StopsHere = llvm::isa<llvm::UnreachableInst>(BB->getTerminator());
    for (auto &I : *BB) {
      auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
      if (CB != nullptr && isKnownNoReturnCall(*CB)) {
        StopsHere = true;
        break;
      }
    }
    if (StopsHere) {
      continue;
    }

    for (auto *Succ : llvm::successors(BB)) {
      Worklist.push_back(Succ);
    }
  }
  return false;
}

// The checker only accepts local forwarding of the allocator result. Any real
// use of that pointer, such as GEP, store-through, or passing it to another
// function, means the function is a factory/initializer, not a generic wrapper.
struct MallocWrapperUseChecker {
  // A generic wrapper may allocate on more than one path (gnulib's xpalloc
  // reallocates in two branches); every such call must feed the same forwarded
  // value.
  llvm::SmallPtrSet<const llvm::CallBase *, 4> Allocs;
  const llvm::Function *AllocFn = nullptr;
  const bool Debug = binarysub::env_flag("NOTDEC_MALLOC_WRAPPER_DEBUG");

  bool Fail(const char *Why, const llvm::Value *V) {
    if (Debug) {
      llvm::errs() << "[malloc-wrapper-flow] " << Why << ": ";
      if (V != nullptr) {
        V->print(llvm::errs());
      }
      llvm::errs() << "\n";
    }
    return false;
  }
  llvm::SmallPtrSet<const llvm::Value *, 32> ValueSeen;
  llvm::SmallPtrSet<const llvm::Value *, 32> UseSeen;
  llvm::SmallPtrSet<const llvm::AllocaInst *, 8> SlotValueSeen;
  llvm::SmallPtrSet<const llvm::AllocaInst *, 8> SlotUseSeen;

  llvm::AllocaInst *getLocalSlot(llvm::Value *Ptr) const {
    auto *Slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(
        Ptr->stripPointerCasts());
    if (Slot == nullptr || Slot->getFunction() != AllocFn) {
      return nullptr;
    }
    return Slot;
  }

  // Returns the argument index a function forwards unchanged (its body only
  // returns that argument, possibly through casts), or -1.  Blocks that do not
  // return (the abort/unreachable path of coreutils' nonnull) are ignored: the
  // lifted body keeps them and a strict "every terminator is a return" check
  // rejected real forwarding helpers such as xmalloc -> nonnull(malloc(...)).
  int identityForwarderArg(const llvm::Function &F) const {
    if (F.isDeclaration() || F.isIntrinsic() || F.arg_size() == 0) {
      return -1;
    }
    int Index = -1;
    for (const llvm::BasicBlock &BB : F) {
      auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator());
      if (Ret == nullptr || Ret->getReturnValue() == nullptr) {
        continue;
      }
      llvm::Value *V = Ret->getReturnValue();
      while (auto *C = llvm::dyn_cast<llvm::CastInst>(V)) {
        V = C->getOperand(0);
      }
      auto *Arg = llvm::dyn_cast<llvm::Argument>(V);
      if (Arg == nullptr || Arg->getParent() != &F) {
        return -1;
      }
      if (Index == -1) {
        Index = static_cast<int>(Arg->getArgNo());
      } else if (Index != static_cast<int>(Arg->getArgNo())) {
        return -1;
      }
    }
    return Index;
  }

  bool isMallocResultValue(llvm::Value *V) {
    if (V == nullptr) {
      return Fail("isMallocResultValue: null value", V);
    }
    if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V);
        CB != nullptr && Allocs.contains(CB)) {
      return true;
    }
    // A wrapper with a "nothing to allocate" path hands back the null pointer
    // there (xpalloc returns null when the caller asks for no growth).
    if (isNullPointerValue(V, AllocFn != nullptr ? AllocFn->getParent()
                                                 : nullptr)) {
      return true;
    }
    if (!ValueSeen.insert(V).second) {
      // Already visited: assume the flow is a wrapper flow (same convention as
      // the slot guards).  Returning false here made the answer depend on the
      // user-list order, which rejected the i64-pointer microsub2 wrappers.
      return true;
    }

    if (auto *I = llvm::dyn_cast<llvm::Instruction>(V)) {
      if (llvm::isa<llvm::BitCastInst, llvm::AddrSpaceCastInst>(I)) {
        return isMallocResultValue(I->getOperand(0));
      }
      if (auto *Freeze = llvm::dyn_cast<llvm::FreezeInst>(I)) {
        return isMallocResultValue(Freeze->getOperand(0));
      }
      if (auto *PN = llvm::dyn_cast<llvm::PHINode>(I)) {
        for (auto &Incoming : PN->incoming_values()) {
          if (!isMallocResultValue(Incoming.get())) {
            return false;
          }
        }
        return PN->getNumIncomingValues() > 0;
      }
      if (auto *Sel = llvm::dyn_cast<llvm::SelectInst>(I)) {
        return isMallocResultValue(Sel->getTrueValue()) &&
               isMallocResultValue(Sel->getFalseValue());
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        auto *Slot = getLocalSlot(Load->getPointerOperand());
        if (Slot == nullptr) {
          return Fail("load is not from a local slot", Load);
        }
        if (!slotStoresOnlyMallocResult(Slot)) {
          return Fail("slot stores more than the alloc result", Load);
        }
        return true;
      }
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
        if (auto *Callee = CB->getCalledFunction()) {
          const int Forwarded = identityForwarderArg(*Callee);
          if (Forwarded >= 0 &&
              static_cast<unsigned>(Forwarded) < CB->arg_size() &&
              isMallocResultValue(CB->getArgOperand(Forwarded))) {
            return true;
          }
        }
      }
    }
    return Fail("value is not the alloc result", V);
  }

  bool slotStoresOnlyMallocResult(llvm::AllocaInst *Slot) {
    if (!SlotValueSeen.insert(Slot).second) {
      return true;
    }

    bool SawStore = false;
    for (auto *User : Slot->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return Fail("non-instruction slot user", User);
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (getLocalSlot(Store->getPointerOperand()) != Slot) {
          return Fail("slot seen as a store side target", Store);
        }
        SawStore = true;
        if (!isMallocResultValue(Store->getValueOperand())) {
          return Fail("slot stores a non-alloc value", Store);
        }
        continue;
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        if (getLocalSlot(Load->getPointerOperand()) == Slot) {
          continue;
        }
        return Fail("slot used as a load address of another slot", Load);
      }
      return Fail("unhandled slot user", I);
    }
    if (!SawStore) {
      return Fail("slot never stores the alloc result", Slot);
    }
    return true;
  }

  bool isMallocNullCompare(llvm::ICmpInst &ICmp) {
    auto Pred = ICmp.getPredicate();
    if (Pred != llvm::CmpInst::ICMP_EQ && Pred != llvm::CmpInst::ICMP_NE) {
      return false;
    }

    auto *LHS = ICmp.getOperand(0);
    auto *RHS = ICmp.getOperand(1);
    auto *M = ICmp.getModule();
    return (isNullPointerValue(LHS, M) && isMallocResultValue(RHS)) ||
           (isNullPointerValue(RHS, M) && isMallocResultValue(LHS));
  }

  bool valueUsesOnlyWrapperFlow(llvm::Value *V) {
    if (!UseSeen.insert(V).second) {
      return true;
    }

    for (auto *User : V->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return Fail("non-instruction user", User);
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (llvm::isa<llvm::BitCastInst, llvm::AddrSpaceCastInst,
                    llvm::FreezeInst, llvm::PHINode, llvm::SelectInst>(I)) {
        if (!valueUsesOnlyWrapperFlow(I)) {
          return Fail("cast/phi/select chain", I);
        }
        continue;
      }
      if (auto *RI = llvm::dyn_cast<llvm::ReturnInst>(I)) {
        if (!isMallocResultValue(RI->getReturnValue())) {
          return Fail("return value is not the alloc result", RI);
        }
        continue;
      }
      if (auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(I)) {
        if (!isMallocNullCompare(*ICmp)) {
          return Fail("compare is not alloc-vs-null", ICmp);
        }
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (Store->getValueOperand() != V) {
          return Fail("value stored as a side operand", Store);
        }
        auto *Slot = getLocalSlot(Store->getPointerOperand());
        if (Slot == nullptr || !slotUsesOnlyWrapperFlow(Slot)) {
          return Fail("store target is not a wrapper-only slot", Store);
        }
        continue;
      }
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(I)) {
        // xmalloc returns nonnull(malloc(n)): the forwarding call consumes the
        // allocation result and hands it straight through, so the wrapper flow
        // continues at the call's result instead of stopping here.
        if (auto *Callee = CB->getCalledFunction()) {
          const int Forwarded = identityForwarderArg(*Callee);
          if (Forwarded >= 0 &&
              static_cast<unsigned>(Forwarded) < CB->arg_size() &&
              CB->getArgOperand(Forwarded) == V) {
            if (!valueUsesOnlyWrapperFlow(CB)) {
              return Fail("forwarder result chain", CB);
            }
            continue;
          }
        }
      }
      return Fail("unhandled user kind", I);
    }
    return true;
  }

  bool slotUsesOnlyWrapperFlow(llvm::AllocaInst *Slot) {
    if (!SlotUseSeen.insert(Slot).second) {
      return true;
    }

    for (auto *User : Slot->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return false;
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (getLocalSlot(Store->getPointerOperand()) != Slot ||
            !isMallocResultValue(Store->getValueOperand())) {
          return false;
        }
        continue;
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        if (getLocalSlot(Load->getPointerOperand()) != Slot ||
            !valueUsesOnlyWrapperFlow(Load)) {
          return false;
        }
        continue;
      }
      return false;
    }
    return true;
  }

  bool nullErrorBranchesDoNotReturn(llvm::Function &F) {
    for (auto &BB : F) {
      auto *BI = llvm::dyn_cast<llvm::BranchInst>(BB.getTerminator());
      if (BI == nullptr || !BI->isConditional()) {
        continue;
      }
      auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(BI->getCondition());
      if (ICmp == nullptr || !isMallocNullCompare(*ICmp)) {
        continue;
      }

      auto Pred = ICmp->getPredicate();
      auto *NullSucc =
          BI->getSuccessor(Pred == llvm::CmpInst::ICMP_EQ ? 0 : 1);
      if (!blockCanReachReturn(NullSucc)) {
        continue;
      }
      // The microsub2 lifter does not know that the allocator's failure path is
      // noreturn: it returns the (null) pointer instead.  Accept the branch when
      // every reachable return still hands back the allocator result.
      llvm::SmallVector<llvm::BasicBlock *, 16> Worklist{NullSucc};
      llvm::SmallPtrSet<llvm::BasicBlock *, 16> Visited;
      bool NullBranchOk = true;
      while (!Worklist.empty() && NullBranchOk) {
        auto *BB = Worklist.pop_back_val();
        if (!Visited.insert(BB).second) {
          continue;
        }
        if (auto *RI = llvm::dyn_cast<llvm::ReturnInst>(BB->getTerminator())) {
          if (!isMallocResultValue(RI->getReturnValue())) {
            NullBranchOk = false;
          }
          continue;
        }
        for (auto *Succ : llvm::successors(BB)) {
          Worklist.push_back(Succ);
        }
      }
      if (!NullBranchOk) {
        return Fail("null error branch returns a non-alloc value", BI);
      }
    }
    return true;
  }
};

llvm::CallBase *getGenericMallocWrapperAllocator(llvm::Function &F) {
  static const bool DebugWrapper = binarysub::env_flag("NOTDEC_MALLOC_WRAPPER_DEBUG");
  auto Reject = [&](const char *Why) -> llvm::CallBase * {
    if (DebugWrapper && F.getName().starts_with("sub_")) {
      llvm::errs() << "[malloc-wrapper] reject " << F.getName() << ": " << Why
                   << "\n";
    }
    return nullptr;
  };
  if (F.isDeclaration() || F.isIntrinsic() || !isPointerShapedValue(&F) ||
      isMallocWrapperAllocator(&F)) {
    return Reject("decl/intrinsic/not-pointer-shaped/is-allocator");
  }

  llvm::SmallVector<llvm::CallBase *, 4> Allocs;
  for (auto &BB : F) {
    for (auto &I : BB) {
      auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
      if (CB == nullptr) {
        continue;
      }
      llvm::Function *Callee = CB->getCalledFunction();
      if (!isMallocWrapperAllocator(Callee) &&
          knownAllocatorWrappers().count(Callee) == 0) {
        continue;
      }
      if (!isPointerShapedValue(CB)) {
        return Reject("allocator result is not pointer-shaped");
      }
      Allocs.push_back(CB);
    }
  }
  if (Allocs.empty()) {
    return Reject("no allocator call");
  }
  // More than one call is allowed as long as they all call the same allocator:
  // the wrapper reallocates on several paths and forwards whichever result its
  // path produced.
  for (llvm::CallBase *CB : Allocs) {
    if (CB->getCalledFunction() != Allocs.front()->getCalledFunction()) {
      return Reject("allocator calls have different callees");
    }
  }

  llvm::DominatorTree DT(F);
  MallocWrapperUseChecker Checker;
  Checker.AllocFn = &F;
  for (llvm::CallBase *CB : Allocs) {
    Checker.Allocs.insert(CB);
  }
  bool SawReturn = false;
  for (auto &BB : F) {
    auto *RI = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator());
    if (RI == nullptr) {
      continue;
    }
    SawReturn = true;
    // A single allocator call must dominate every return, as before.  With
    // several calls the returned value comes from whichever branch ran (xpalloc
    // returns either realloc result), so no single call dominates the join; the
    // value-flow check right below is what ties the return to an allocation.
    if (Allocs.size() == 1 && !DT.dominates(Allocs.front(), RI)) {
      return Reject("allocator does not dominate a return");
    }
    if (!Checker.isMallocResultValue(RI->getReturnValue())) {
      return Reject("return value is not the alloc result");
    }
  }
  if (!SawReturn) {
    return Reject("no return");
  }
  if (!Checker.nullErrorBranchesDoNotReturn(F)) {
    return Reject("null error branch reaches a return");
  }
  for (llvm::CallBase *CB : Allocs) {
    if (!Checker.valueUsesOnlyWrapperFlow(CB)) {
      return Reject("alloc value used outside wrapper flow");
    }
  }

  return Allocs.front();
}


bool isOpaqueSegmentReadValue(const llvm::Value *V) {
  if (V == nullptr) {
    return false;
  }
  const llvm::Value *Val = V;
  while (true) {
    if (const auto *CE = llvm::dyn_cast<llvm::CastInst>(Val)) {
      Val = CE->getOperand(0);
      continue;
    }
    if (const auto *CE = llvm::dyn_cast<llvm::FreezeInst>(Val)) {
      Val = CE->getOperand(0);
      continue;
    }
    if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(Val);
        CE != nullptr && CE->isCast()) {
      Val = CE->getOperand(0);
      continue;
    }
    break;
  }
  const auto *CB = llvm::dyn_cast<llvm::CallBase>(Val);
  if (CB == nullptr) {
    return false;
  }
  const llvm::Function *Callee = CB->getCalledFunction();
  if (Callee == nullptr) {
    Callee = llvm::dyn_cast<llvm::Function>(
        CB->getCalledOperand()->stripPointerCasts());
  }
  if (Callee == nullptr) {
    return false;
  }
  const auto Name = Callee->getName();
  // microsub2 models FS/GS reads as opaque helpers; GCC stack canaries use
  // readfsqword(0x28) on x86_64 (and the dword/qword siblings).
  return Name.contains("readfsqword") || Name.contains("readfsdword") ||
         Name.contains("readgsqword") || Name.contains("readgsdword");
}

bool isStackCanarySlotValue(const ExtValuePtr &Slot) {
  const llvm::Value *V = nullptr;
  if (const auto *SV = std::get_if<llvm::Value *>(&Slot)) {
    V = *SV;
  } else if (const auto *SO = std::get_if<StackObject>(&Slot)) {
    V = SO->Allocator;
  }
  if (V == nullptr) {
    return false;
  }
  const llvm::Value *SlotVal = V->stripPointerCasts();
  for (const llvm::User *U : SlotVal->users()) {
    const auto *SI = llvm::dyn_cast<llvm::StoreInst>(U);
    if (SI == nullptr || SI->getPointerOperand() != SlotVal) {
      continue;
    }
    if (isOpaqueSegmentReadValue(SI->getValueOperand())) {
      return true;
    }
  }
  return false;
}

void ConstraintsGenerator::emitMappingTrace(llvm::StringRef Event,
                                            ExtValuePtr Val,
                                            const SimpleType &Ty) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] value="
     << formatExtValueMappingLabel(Val) << " simple="
     << binarysub::debug_string(Ty);
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitRemapTrace(llvm::StringRef Event, ExtValuePtr Val,
                                          ExtValuePtr Target,
                                          const SimpleType &Ty) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] value="
     << formatExtValueMappingLabel(Val) << " target="
     << formatExtValueMappingLabel(Target) << " simple="
     << binarysub::debug_string(Ty);
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitMergeTrace(llvm::StringRef Event, SimpleType From,
                                          SimpleType To,
                                          llvm::ArrayRef<ExtValuePtr> MovedValues) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] from="
     << binarysub::debug_string(From) << " to=" << binarysub::debug_string(To);
  if (MovedValues.empty()) {
    OS << " values=<none>";
  } else {
    OS << " values=";
    for (size_t I = 0; I < MovedValues.size(); ++I) {
      if (I != 0) {
        OS << ", ";
      }
      OS << formatExtValueMappingLabel(MovedValues[I]);
    }
  }
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitTypeRecoveryTrace(const std::string &Message) {
  if (TraceStream == nullptr) {
    return;
  }
  binarysub::binarysub_trace(Message);
}

} // namespace notdec::mlsub
