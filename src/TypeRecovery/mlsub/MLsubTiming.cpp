#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <string>
#include <sys/resource.h>
#include <unistd.h>

#include <llvm/IR/Operator.h>
#include <llvm/Support/raw_ostream.h>

#include "binarysub/binarysub-core.h"
#include "binarysub/binarysub.h"

#include "notdec/TypeRecovery/mlsub/MLsubInternal.h"

namespace notdec::mlsub {

// 分阶段计时与资源统计：GenTypes / BottomUp 的 wall/cpu/RSS 汇总和打印。
//
// 从 MLsubSupport.cpp 拆出来的第一块：只依赖 MLsubInternal.h 里的计时类型和
// binarysub 的 ConstraintSolverStats，和语义输入、报告写出、合并策略都不耦合。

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

} // namespace notdec::mlsub
