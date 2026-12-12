
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubRecovery.h"

#include "notdec/TypeRecovery/NameBindings.h"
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
#include "notdec/TypeRecovery/mlsub/MergeList.h"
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
#include <variant>
#include <vector>

using namespace llvm;

#define DEBUG_TYPE "mlsub_generator"

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif


namespace notdec::mlsub {

// 类型落地的主驱动：为整个模块建立 HType 上下文、逐 SCC 求解约束并生成
// AST 类型（genTypes，约 410 行单函数），整体移动。

GenTypesTiming
ConstraintsGenerator::genTypes(ast::HTypeContext &HCtx,
                               unsigned PointerSizeBytes, bool SolveGlobals,
                               ExtValueLabelCache *DebugLabelCache,
                               TypeBuilder *SharedTB) {
  const bool GenTypesDiag = diagEnabled("simplify");
  GenTypesTiming Timing;
  auto PhaseWallStart = GenTypesClock::now();
  auto PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  binarysub::TypeSimplifier Ts;
  using binarysub::PolarVar;
  SnapshotContraVariantValues = ContraVariantValues;
  // Late merge policies can leave V2N entries pointing at variables that now
  // forward to a representative through mergedInto.  Normalize here so the final
  // solve roots, eval grouping, and HType lowering all use the same root.
  std::vector<std::pair<SimpleType, SimpleType>> ResolvedV2NMerges;
  ResolvedV2NMerges.reserve(V2N.rev().size());
  for (const auto &Ent : V2N.rev()) {
    auto Resolved = binarysub::resolve_variable(Ent.first);
    if (Resolved && Resolved.get() != Ent.first.get()) {
      ResolvedV2NMerges.push_back({Ent.first, Resolved});
    }
  }
  for (const auto &[From, To] : ResolvedV2NMerges) {
    V2N.merge(From, To);
  }
  std::set<PolarVar> Tys;
  for (auto &Ent : V2N) {
    if (!Ent.second->isVariableState()) {
      continue;
    }
    Tys.insert(PolarVar{.var = Ent.second, .pos = true});
    Tys.insert(PolarVar{.var = Ent.second, .pos = false});
  }
  auto PolMem = PolarVar{.var = MemoryType, .pos = false};
  auto PolStorage = PolarVar{.var = StorageType, .pos = false};
  if (SolveGlobals) {
    Tys.insert(PolMem);
    if (StorageType != nullptr) {
      Tys.insert(PolStorage);
    }
  }
  // Each line is a completed, process-wide interval. The timing snapshot is
  // taken before reading RSS or printing so diagnostics do not become part of
  // the following phase.
  auto reportGenTypesStage = [&](llvm::StringRef Stage,
                                 const GenTypesPhaseTiming &Phase) {
    if (!GenTypesDiag) {
      return;
    }
    llvm::errs() << "[gen-types-diag] stage=" << Stage
                 << " scc=" << llvm::StringRef(Name).take_front(80)
                 << " values=" << V2N.size() << " roots=" << Tys.size();
    printGenTypesTimingFields(Phase);
    llvm::errs() << " rss_kb=" << currentResidentRssKb() << "\n";
  };
  binarysub::BulkSimplifyOptions BulkOptions;
  BulkOptions.enableParallel = true;
  // 静态图分析探针：canonicalize 之前 dump roots 可达的引用图，用于
  // 折叠展开爆炸的预检（SCC/路径计数/节点贡献），见 logs/20260731-03。
  if (auto DumpPath = binarysub::log_file_path("type-graph.dot")) {
    binarysub::dumpTypeGraph(Tys, *DumpPath);
  }
  // CompactType 层图探针：go1 构建 merged snapshot 时记录引用边，用于
  // 折叠展开爆炸的预检（见 logs/20260731-03）。
  if (auto DumpPath = binarysub::log_file_path("compact-graph.txt")) {
    Ts.setCompactGraphDump(*DumpPath);
  }
  Timing.Prepare = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("prepare", Timing.Prepare);

  PhaseWallStart = GenTypesClock::now();
  PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  auto BulkResult = Ts.bulkSimplifyDetailed(Tys, false, BulkOptions);
  Timing.Bulk = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("bulk", Timing.Bulk);
  const auto &Res = BulkResult.types;

  PhaseWallStart = GenTypesClock::now();
  PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  // P3a module-level sharing (see the SharedTB note on the declaration in
  // ConstraintsGenerator.h): when the caller passes a builder, reuse it
  // directly instead of minting a fresh TypeBuilderContext/TypeBuilder per
  // SCC, so its TypeCache / RecordDeclByRequirement / synthetic panel+union
  // decl caches span SCCs and the same UTypePtr (or the same synthesized
  // union panel) reached from another SCC does not create a second
  // RecordDecl/UnionDecl. The bound-origin lookups on a shared builder are
  // the caller's responsibility (MLsubRecovery builds one merged VarById
  // table over every SCC); the SCC-local lookup built below is only for
  // direct callers that pass no shared builder.
  //
  // Cross-SCC reuse is safe w.r.t. transient builder state: every stack
  // that exists only inside one top-level convert() is empty again when it
  // returns -- InProgress/InProgressConversions are erased on the convert()
  // exit path, RecordFillInProgress on the craftStruct exit path,
  // RecursiveTypeNames/RecursiveTypeNodes restore the shadowed outer
  // binding (or erase) on the convertRecursive exit path,
  // ElementScopeDepth is paired ++/-- and ConvertStructTraceDepth is an
  // RAII scope, and CurrentRootDebugLabel/CurrentDebugPath are cleared by
  // setDebugRootLabel(std::nullopt) after every root conversion below
  // (which also clears the path). What remains across calls is only the
  // deliberate caches (TypeCache, RecordDeclByRequirement,
  // SyntheticRecordDecls/SyntheticUnionDecls, AccessedPointeeSizeMemo,
  // EmittedFieldFallbackWarnings) -- exactly what sharing is meant to keep.
  std::optional<TypeBuilderContext> LocalTBCtx;
  std::optional<TypeBuilder> LocalTB;
  TypeBuilder *ActiveTB = SharedTB;
  if (ActiveTB == nullptr) {
    LocalTBCtx.emplace(HCtx, PointerSizeBytes, notdec::getWorkDirOpt());
  // μ 回边的解析现在由类型本身携带：递归变量节点的
  // UTypeVariable::recursiveType 直接指向它所属的递归类型节点（生成侧写好），
  // 解析时不再需要按名字扫本轮根建索引，也不再受同名影响 / 不受 SCC 边界限制。
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
  // Field-level traceability: map each original variable id back to the bound
  // origins the solver recorded on it, so TypeBuilder can explain a field.
  // Two consumers share the lookup: the human-readable trace
  // (NOTDEC_FIELD_ORIGINS) and the layout-side operation filter
  // (BINARYSUB_FILTER_BULK_ORIGIN_FIELDS).  The origins are the per-edge sets
  // the solver keeps on VariableState bounds; reading them on demand keeps
  // this O(#variables).
  const bool WantOriginTrace = binarysub::env_flag("NOTDEC_FIELD_ORIGINS");
  const bool WantBulkPolicy =
      binarysub::env_flag("BINARYSUB_FILTER_BULK_ORIGIN_FIELDS");
  if (WantOriginTrace || WantBulkPolicy) {
    using VarStatePtr = decltype(std::declval<SimpleType>()
                                 ->getAsVariableState());
    auto VarById =
        std::make_shared<std::map<std::uint32_t, VarStatePtr>>();
    for (const auto &[Val, Node] : V2N) {
      auto *VS = Node ? Node->getAsVariableState() : nullptr;
      if (VS != nullptr) {
        (*VarById)[VS->id] = VS;
      }
    }
    const std::vector<std::string> *Descriptions =
        &boundOriginTable().Descriptions;
    if (WantOriginTrace) {
      LocalTBCtx->BoundOriginLookup =
          [VarById, Descriptions](
              const std::string & /*FieldKey*/,
              const std::vector<std::uint32_t> &VarIds,
              std::vector<std::string> &Out) {
            for (auto Id : VarIds) {
              auto It = VarById->find(Id);
              if (It == VarById->end()) {
                continue;
              }
              for (const auto &Set : It->second->upperBoundOrigins) {
                if (!Set) {
                  continue;
                }
                for (auto OriginId : *Set) {
                  if (OriginId < Descriptions->size()) {
                    Out.push_back((*Descriptions)[OriginId]);
                  }
                }
              }
              for (const auto &Set : It->second->lowerBoundOrigins) {
                if (!Set) {
                  continue;
                }
                for (auto OriginId : *Set) {
                  if (OriginId < Descriptions->size()) {
                    Out.push_back((*Descriptions)[OriginId]);
                  }
                }
              }
            }
            std::sort(Out.begin(), Out.end());
            Out.erase(std::unique(Out.begin(), Out.end()), Out.end());
          };
      // The backend prints the field-level origins (not only the value-side
      // ones), so hand it the id -> description table.
      LocalTBCtx->BoundOriginDescriptions =
          std::make_shared<const std::vector<std::string>>(*Descriptions);
    }
    if (WantOriginTrace || WantBulkPolicy) {
      // Machine-readable origin ids: the offline dataset (origin_ids=) and the
      // layout-side operation filter both match on ids, not descriptions.
      LocalTBCtx->BoundOriginIdLookup =
          [VarById](const std::string & /*FieldKey*/,
                    const std::vector<std::uint32_t> &VarIds,
                    std::vector<std::uint32_t> &OutIds) {
            auto Push = [&](const std::shared_ptr<const binarysub::SmallIdSet>
                            &Set) {
              if (!Set) {
                return;
              }
              for (auto OriginId : *Set) {
                OutIds.push_back(OriginId);
              }
            };
            for (auto Id : VarIds) {
              auto It = VarById->find(Id);
              if (It == VarById->end()) {
                continue;
              }
              for (const auto &Set : It->second->upperBoundOrigins) {
                Push(Set);
              }
              for (const auto &Set : It->second->lowerBoundOrigins) {
                Push(Set);
              }
            }
          };
    }
    if (WantBulkPolicy) {
      // Origin classes for the layout-side bulk-operation filter.
      LocalTBCtx->BoundOriginKinds =
          std::make_shared<const std::vector<std::uint8_t>>(
              boundOriginTable().Kinds);
    }
  }
#endif // BINARYSUB_ENABLE_BOUND_ORIGINS (SCC-local bound-origin lookup)
    LocalTB.emplace(*LocalTBCtx);
    ActiveTB = &*LocalTB;
  } // if (ActiveTB == nullptr): SCC-local builder for direct callers.
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
#ifdef BINARYSUB_ENABLE_FIELD_ORIGINS
  // Field-origin coverage: how many record fields still carry a stamped
  // origin after solving/merging.  Gated so it costs nothing unless asked for.
  if (diagEnabled("field-origins")) {
    std::set<const binarysub::TypeNode *> Seen;
    std::size_t Records = 0;
    std::size_t Fields = 0;
    std::size_t FieldsWithOrigins = 0;
    std::function<void(const SimpleType &)> Walk = [&](const SimpleType &Ty) {
      if (!Ty || !Seen.insert(Ty.get()).second) {
        return;
      }
      if (auto *Mem = Ty->getAsTMemObject()) {
        ++Records;
        for (std::size_t I = 0; I < Mem->fields.size(); ++I) {
          ++Fields;
          if (I < Mem->fieldOrigins.size() && !Mem->fieldOrigins[I].empty()) {
            ++FieldsWithOrigins;
          }
        }
        for (const auto &[FieldName, FieldTy] : Mem->fields) {
          Walk(FieldTy);
        }
        if (Mem->directLoad) {
          Walk(Mem->directLoad->to);
        }
        if (Mem->directStore) {
          Walk(Mem->directStore->to);
        }
        return;
      }
      if (auto *F = Ty->getAsTFunction()) {
        for (const auto &Arg : F->args) {
          Walk(Arg);
        }
        Walk(F->result);
      }
    };
    for (const auto &[Val, Node] : V2N) {
      if (auto *VS = Node ? Node->getAsVariableState() : nullptr) {
        for (const auto &Bound : VS->lowerBounds) {
          Walk(Bound);
        }
        for (const auto &Bound : VS->upperBounds) {
          Walk(Bound);
        }
      }
    }
    std::cerr << "[field-origin] scc=" << Name << " records=" << Records
              << " fields=" << Fields << " with_origins=" << FieldsWithOrigins
              << "\n";
  }
#endif // BINARYSUB_ENABLE_FIELD_ORIGINS
#endif // BINARYSUB_ENABLE_BOUND_ORIGINS
  TypeBuilder &TB = *ActiveTB;

  // 已求解 UType 的查找（双侧 Res 或 coalesceType）：convertSolvedType 与
  // 下面的按需极性决策必须共用同一份查找，否则决策依据的 lower 解会与
  // 实际物化时取到的解漂移。
  auto solvedUTy = [&](SimpleType Ty, bool Pos) -> binarysub::UTypePtr {
    if (!Ty) {
      return nullptr;
    }
    if (Ty->isVariableState()) {
      auto It = Res.find(PolarVar{.var = Ty, .pos = Pos});
      if (It != Res.end()) {
        return It->second;
      }
      return nullptr;
    }
    return binarysub::coalesceType(Ty, Pos);
  };

  auto convertSolvedType = [&](SimpleType Ty, bool Pos,
                               llvm::StringRef RootLabel) {
    // 诊断（NOTDEC_TRACE_VALUE=<子串>）：打印某个值在求解后挂了哪些界。
    // 用来对比两次运行里同一个值"取类型的来源"是否相同。
    const char *TraceWant = std::getenv("NOTDEC_TRACE_VALUE");
    const bool TraceThisValue = TraceWant != nullptr && TraceWant[0] != '\0' &&
                                RootLabel.contains(TraceWant);
    if (TraceThisValue) {
      {
        std::cerr << "[value-trace] " << RootLabel.str() << " pos=" << Pos
                  << "\n";
        auto PrintBounds = [&](const char *Side,
                               const std::vector<SimpleType> &Bounds) {
          std::cerr << "  " << Side << " count=" << Bounds.size() << "\n";
          for (std::size_t I = 0; I < Bounds.size() && I < 400; ++I) {
            std::string Text = binarysub::debug_string(Bounds[I]);
            if (Text.size() > 150) {
              Text.resize(150);
            }
            std::cerr << "  " << Side << "[" << I << "] " << Text << "\n";
          }
        };
        if (auto *VS = Ty->getAsVariableState()) {
          std::cerr << "  var id=" << VS->id << " size=" << VS->size << "\n";
          PrintBounds("lower", VS->lowerBounds);
          PrintBounds("upper", VS->upperBounds);
        } else {
          std::cerr << "  (root is not a variable)\n";
        }
      }
    }
    binarysub::UTypePtr SolvedTy = solvedUTy(Ty, Pos);
    if (TraceThisValue) {
      std::string SolvedText =
          SolvedTy ? binarysub::printType(SolvedTy) : std::string("null");
      if (SolvedText.size() > 1500) {
        SolvedText.resize(1500);
        SolvedText += "...";
      }
      std::cerr << "  solved=" << SolvedText << "\n";
    }
    if (!SolvedTy) {
      return static_cast<ast::HType *>(nullptr);
    }
    TB.setDebugRootLabel(RootLabel.str());
    // 保持既有行为：IsCovariant 用默认值 true，不随 Pos 变化。P2 只改"哪一侧
    // 送进来物化"，不改单侧转换语义；把 Pos 传进 convert() 会同时改变
    // upper 侧的转换结果，属于无关变量。
    auto *Converted = TB.convert(SolvedTy);
    TB.setDebugRootLabel(std::nullopt);
    return Converted;
  };

  const bool ConvertProgress =
      binarysub::env_flag("NOTDEC_CONVERT_PROGRESS");
  auto convertStart = std::chrono::steady_clock::now();
  auto reportConvertProgress = [&](std::size_t Done, std::size_t Total) {
    if (!ConvertProgress) {
      return;
    }
    auto Elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - convertStart)
                       .count();
    llvm::errs() << "[convert-progress] scc=" << Name << " done=" << Done
                 << " total=" << Total << " elapsed_ms=" << Elapsed << "\n";
  };
  // Partial parameter polymorphism (C1): a declared-monomorphic position is
  // reported as the one shared node every call site merged into - for BOTH
  // bounds - instead of the function's own generalized formal.  genTypes runs
  // after the whole bottom-up phase and re-solves this group's roots, so the
  // shared node's solution already contains every call-site merge.
  // HType lowering is order-sensitive: TypeBuilder keeps per-SCC state
  // (TypeCache/RecordDeclByRequirement/InProgress) and HTypeContext/FreshName
  // are shared by every value, so which value is converted first changes
  // recursive cycle fallbacks, decl identity and decl numbering.  V2N is a
  // std::map<ExtValuePtr, ...> whose iteration follows llvm::Value* addresses;
  // convert in stable-label order instead so the HType report and lvar map do
  // not depend on the allocator state.  Labels are unique for real values; the
  // content hash is only a deterministic tie-breaker for malformed input.
  struct OrderedValueEntry {
    std::string StableLabel;
    ExtValuePtr Key;
    SimpleType Type;
  };
  std::vector<OrderedValueEntry> OrderedV2N;
  OrderedV2N.reserve(V2N.size());
  for (const auto &Ent : V2N) {
    OrderedV2N.push_back({toStableString(Ent.first), Ent.first, Ent.second});
  }
  std::stable_sort(
      OrderedV2N.begin(), OrderedV2N.end(),
      [](const OrderedValueEntry &Lhs, const OrderedValueEntry &Rhs) {
        if (Lhs.StableLabel != Rhs.StableLabel) {
          return Lhs.StableLabel < Rhs.StableLabel;
        }
        return binarysub::stableTypeNodeHash(Lhs.Type) <
               binarysub::stableTypeNodeHash(Rhs.Type);
      });
  // P2（按需单极性物化）：Res 双侧求解结果保持不变（决定 ValueTypes.txt /
  // VarOrigins.txt），这里只决定每个值的哪一侧极性送进
  // TypeBuilder::convert()。双侧物化会对未被消费的极性也生成 struct/union
  // decl，造成 decl 膨胀。默认只物化最终被消费的一侧：
  //   - ContraVariantValues 中的值（prefersUpperValueType）消费 upper；
  //   - 其余值消费 lower，但 lower 解为空或为 UBot 时改消费 upper
  //     （与 HTypeResult::getDefaultValueType 的 bottom->upper 回退一致）。
  // 未物化的一侧仍写入占位条目（nullptr；lower 解为 UBot 时为 bottom
  // HType），不把该侧送进 convert()、不生成 decl，但保持
  // ValueTypes{Lower,Upper} 的值枚举与 hasValueType 语义不变：按
  // ValueTypesLower 枚举值的消费者（TypeManager 的 ValueUsage、
  // HTypeDebug 的函数表）和只读 default 极性的消费者（EVM passes、
  // TypeManager）不受影响；只有显式读非 default 极性的路径（CBackend
  // phi-demote、type catalog anchors）会看到 nullptr，那正是被砍掉的
  // 未用 decl。NOTDEC_MATERIALIZE_BOTH_BOUNDS=1 切回旧双侧物化。
  const bool MaterializeBothBounds =
      binarysub::env_flag("NOTDEC_MATERIALIZE_BOTH_BOUNDS");
  struct MaterializeSide {
    bool Lower = true;
    bool Upper = true;
    // 未物化 lower 但其解为 UBot 时仍保留 bottom 条目：convert(UBot) 只
    // 产生单例 bottom、不生成 decl；若直接留 nullptr 占位，
    // getDefaultValueType 的 bottom->upper 回退会因判定条件
    // （Ty != nullptr && isBottomType()）不成立而失效。
    bool LowerIsBottom = false;
  };
  std::vector<MaterializeSide> Sides;
  Sides.reserve(OrderedV2N.size());
  std::size_t PlannedConverts = 0;
  for (const auto &Ent : OrderedV2N) {
    MaterializeSide Side;
    if (!MaterializeBothBounds) {
      // 只在 UType 层看 lower 解决定极性，不物化。
      binarysub::UTypePtr LowerUTy = solvedUTy(Ent.Type, true);
      Side.LowerIsBottom =
          LowerUTy != nullptr &&
          std::holds_alternative<binarysub::UBot>(LowerUTy->v);
      if (ContraVariantValues.count(Ent.Key) != 0 || LowerUTy == nullptr ||
          Side.LowerIsBottom) {
        Side.Lower = false;
        Side.Upper = true;
      } else {
        Side.Lower = true;
        Side.Upper = false;
      }
    }
    PlannedConverts += (Side.Lower ? 1 : 0) + (Side.Upper ? 1 : 0) +
                       (!Side.Lower && Side.LowerIsBottom ? 1 : 0);
    Sides.push_back(Side);
  }
  std::size_t ConvertCount = 0;
  for (std::size_t Idx = 0; Idx < OrderedV2N.size(); ++Idx) {
    auto &Ent = OrderedV2N[Idx];
    auto RootLabel = formatTypeBuilderRootLabel(Ent.Key);
    // 未物化 lower 只留占位条目（nullptr 或 bottom），不调用 convert()。
    ast::HType *Lower = nullptr;
    if (Sides[Idx].Lower || Sides[Idx].LowerIsBottom) {
      Lower = convertSolvedType(Ent.Type, true, RootLabel + " lower");
    }
    ValueTypesLower.insert({Ent.Key, Lower});
    ++ConvertCount;
    if (ConvertCount % 5000 == 0) {
      reportConvertProgress(ConvertCount, PlannedConverts);
    }
  }
  Timing.Lower = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("lower", Timing.Lower);

  PhaseWallStart = GenTypesClock::now();
  PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  if (SolveGlobals) {
    auto MemUTy = Res.at(PolMem);
    TB.setDebugRootLabel(std::string("<memory>"));
    ValueTypesUpper.insert({nullptr, TB.convert(MemUTy)});
    TB.setDebugRootLabel(std::nullopt);

    if (StorageType != nullptr && StorageFields != nullptr) {
      auto It = Res.find(PolStorage);
      if (It != Res.end() && It->second != nullptr) {
        TB.setDebugRootLabel(std::string("<storage>"));
        StorageHType = TB.convertStorageRecord(It->second, *StorageFields);
        TB.setDebugRootLabel(std::nullopt);
        if (StorageHType != nullptr && StorageHType->isRecordType()) {
          StorageDecl = StorageHType->getAsRecordDecl();
        }
      }
    }
  }
  for (std::size_t Idx = 0; Idx < OrderedV2N.size(); ++Idx) {
    auto &Ent = OrderedV2N[Idx];
    auto RootLabel = formatTypeBuilderRootLabel(Ent.Key);
    // 未物化 upper 只留 nullptr 占位条目，不调用 convert()。
    ast::HType *Upper = nullptr;
    if (Sides[Idx].Upper) {
      Upper = convertSolvedType(Ent.Type, false, RootLabel + " upper");
    }
    ValueTypesUpper.insert({Ent.Key, Upper});
    ++ConvertCount;
    if (ConvertCount % 5000 == 0) {
      reportConvertProgress(ConvertCount, PlannedConverts);
    }
  }
  reportConvertProgress(ConvertCount, PlannedConverts);
  Timing.Upper = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("upper", Timing.Upper);

  PhaseWallStart = GenTypesClock::now();
  PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  if (auto WorkDir = notdec::getWorkDirOpt()) {
    appendDebugValueTypes(*WorkDir, Name, V2N, ContraVariantValues, Res,
                          OriginalVariableSources, SolveGlobals, PolMem,
                          DebugLabelCache);
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    const std::vector<std::string> *BoundOriginTable =
        &boundOriginTable().Descriptions;
#else
    const std::vector<std::string> *BoundOriginTable = nullptr;
#endif
    appendDebugVarOrigins(*WorkDir, Name, V2N, ContraVariantValues, Res,
                          OriginalVariableSources, SolveGlobals, PolMem,
                          DebugLabelCache, BoundOriginTable);
  }
  Timing.DebugOutput = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("debug_output", Timing.DebugOutput);
  return Timing;
}

} // namespace notdec::mlsub
