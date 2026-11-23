#include "cli/Options.h"

#include "Utils/Files.h"
#include "Utils/WorkDir.h"

#include <algorithm>
#include <string>
#include <vector>

#include <llvm/IR/PassManager.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/Debug.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>

#ifdef NOTDEC_ENABLE_WASM
#include "notdec-wasm2llvm/interface.h"
#endif

#ifdef NOTDEC_ENABLE_LLVM2C
#include "notdec-llvm2c/Interface.h"
#endif

using namespace llvm;

static cl::OptionCategory NotdecCat("Notdec decompiler middle end options",
                             "These control the notdec middle end.");

// https://llvm.org/docs/CommandLine.html
static cl::opt<std::string> inputFilename(
    cl::Positional, cl::desc("<input file>"),
    cl::value_desc("input file for decompilation. Supported files: .ll, .bc"
#ifdef NOTDEC_ENABLE_WASM
                   ", .wasm, .wat"
#endif
                   ),
    cl::Required, cl::cat(NotdecCat));

static cl::opt<std::string> outputFilename(
    "o",
    cl::desc("Specify output filename. Supported extension: .ll, .bc, .c, .sol"),
    cl::value_desc("output.ll"), cl::Optional, cl::cat(NotdecCat));

static cl::opt<log_level>
    LogLevel("log-level", cl::desc("Log level:"),
             cl::values(clEnumValN(level_emergent, "emergent", "emergent"),
                        clEnumValN(level_alert, "alert", "alert"),
                        clEnumValN(level_critical, "critical", "critical"),
                        clEnumValN(level_error, "error", "error"),
                        clEnumValN(level_warning, "warning", "warning"),
                        clEnumValN(level_notice, "notice", "notice"),
                        clEnumValN(level_info, "info", "info"),
                        clEnumValN(level_debug, "debug", "debug")),
             cl::init(level_notice), cl::cat(NotdecCat));

#ifdef NOTDEC_ENABLE_WASM
#include "notdec-wasm2llvm/commandlines.def"

static cl::opt<log_level> Wasm2LLVMLogLevel(
    "wasm2llvm-log-level", cl::desc("Log level:"),
    cl::values(clEnumValN(level_emergent, "emergent", "emergent"),
               clEnumValN(level_alert, "alert", "alert"),
               clEnumValN(level_critical, "critical", "critical"),
               clEnumValN(level_error, "error", "error"),
               clEnumValN(level_warning, "warning", "warning"),
               clEnumValN(level_notice, "notice", "notice"),
               clEnumValN(level_info, "info", "info"),
               clEnumValN(level_debug, "debug", "debug")),
    cl::init(level_notice), cl::cat(Wasm2llvmCat));
#endif

#ifdef NOTDEC_ENABLE_LLVM2C
#include "notdec-llvm2c/Commandlines.def"
#endif

static cl::opt<int> trLevel(
    "tr-level",
    cl::desc("Type recovery level: 0: disable, 1: simple opt, 2: type recovery "
             "without breaking stack, 3: full type recovery"),
    cl::init(3), cl::cat(NotdecCat));

static cl::opt<std::string> dumpHTypes(
    "dump-htypes",
    cl::desc("Dump recovered HType results to the specified file."),
    cl::init(""), cl::value_desc("output.htypes"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<std::string> mergeEvalDir(
    "merge-eval-dir",
    cl::desc("Write DebugInfo merge-policy evaluation files to this directory."),
    cl::init(""), cl::value_desc("dir"), cl::Optional, cl::cat(NotdecCat));

static cl::opt<std::string> mergeEvalOracle(
    "merge-eval-oracle",
    cl::desc("JSON oracle table (stable selector -> debug type) emitted by a "
             "previous --merge-eval-dir run. Lets --merge-eval-dir score a "
             "debug-free module against a debug IR."),
    cl::init(""), cl::value_desc("oracle.json"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<bool> mergeStructPtrLoadStore(
    "merge-struct-ptr-load-store",
    cl::desc("Merge load/store target variables when both look like struct "
             "pointers. Enabled by default; pass=false disables it."),
    cl::init(true), cl::cat(NotdecCat));

static cl::list<std::string> primitiveSemanticLatticeFiles(
    "primitive-semantic-lattice",
    cl::desc("Load a primitive semantic lattice family definition from a DOT "
             "file. May be specified multiple times."),
    cl::value_desc("path.dot"), cl::ZeroOrMore, cl::cat(NotdecCat));

static cl::opt<std::string> namesPath(
    "names",
    cl::desc("JSON name bindings (struct/union/field names keyed by value "
             "selectors). Equivalent to the 'names' key in the semantic "
             "config."),
    cl::init(""), cl::value_desc("names.json"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<std::string> emitTypeCatalog(
    "emit-type-catalog",
    cl::desc("Write the recovered type/decl catalog (JSON) to this file."),
    cl::init(""), cl::value_desc("type-catalog.json"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<std::string> namesReportPath(
    "names-report",
    cl::desc("Write the name-binding application report (JSON) to this file."),
    cl::init(""), cl::value_desc("names-applied.json"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<bool> genWorkDir(
    "gen-work-dir",
    cl::desc("Generate intermediate work files in a work directory."),
    cl::init(false), cl::cat(NotdecCat));

static cl::opt<bool> fastWorkDir(
    "fast-work-dir",
    cl::desc("Use stable value labels without verbose LLVM value text in "
             "workdir type reports. Requires --gen-work-dir."),
    cl::init(false), cl::cat(NotdecCat));

static cl::alias genWorkDirShort(
    "g", cl::desc("Alias for --gen-work-dir"), cl::aliasopt(genWorkDir),
    cl::cat(NotdecCat));

static cl::opt<std::string> workDirOverride(
    "work-dir",
    cl::desc("Override the generated work directory path. Requires "
             "--gen-work-dir."),
    cl::init(""), cl::value_desc("path"), cl::Optional, cl::cat(NotdecCat));

static cl::opt<std::string> emitTRInputIR(
    "emit-tr-input-ir",
    cl::desc("Run the pre-type-recovery normalization pipeline, emit the "
             "resulting LLVM IR (.ll/.bc), and exit before type recovery."),
    cl::init(""), cl::value_desc("output.ll"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<bool> frozenTRInputIR(
    "frozen-tr-input-ir",
    cl::desc("Treat the input module as a frozen pre-type-recovery IR emitted "
             "by --emit-tr-input-ir. This is the explicit stage-B mode and "
             "requires --tr-level >= 2."),
    cl::init(false), cl::cat(NotdecCat));

static cl::opt<std::string> emitPostConstraintState(
    "emit-post-constraint-state",
    cl::desc("Save the completed post-constraint/pre-simplify type-recovery "
             "state to a new directory, then continue solving."),
    cl::init(""), cl::value_desc("directory"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<std::string> loadPostConstraintState(
    "load-post-constraint-state",
    cl::desc("Load a post-constraint/pre-simplify type-recovery state and skip "
             "constraint generation."),
    cl::init(""), cl::value_desc("directory"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<std::string> interactiveConfig(
    "interactive-config",
    cl::desc("Root JSON semantic-input document (version 1). Relative paths "
             "are resolved against the document."),
    cl::init(""), cl::value_desc("semantic-config.json"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<std::string> emitMergeList(
    "emit-merge-list",
    cl::desc("Export the heuristic variable-merge classes selected by the "
             "automatic merge pass to this JSON file."),
    cl::init(""), cl::value_desc("merge-list.json"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<std::string> mergeMode(
    "merge-mode",
    cl::desc("Merge mode: auto (run heuristic hooks and export a list) or "
             "list (apply only the merge list, reverse-edge still on)."),
    cl::init("auto"), cl::value_desc("auto|list"), cl::Optional,
    cl::cat(NotdecCat));

static cl::opt<std::string> mergeListPath(
    "merge-list",
    cl::desc("JSON merge list used by --merge-mode=list."),
    cl::init(""), cl::value_desc("merge-list.json"), cl::Optional,
    cl::cat(NotdecCat));

namespace notdec::cli {

int parseCommandLine(int argc, char **argv, DriverOptions &Out) {
  cl::ParseCommandLineOptions(argc, argv);

  Out.InputPath = inputFilename;
  Out.OutputPath = outputFilename;
  Out.HTypeDumpPath = dumpHTypes;
  Out.GenWorkDir = genWorkDir;
  Out.WorkDirOverride = workDirOverride;
  Out.Opts.trLevel = trLevel;
  Out.Opts.log_level = LogLevel;
  Out.Opts.mergeEvalDir = mergeEvalDir;
  Out.Opts.mergeEvalOracle = mergeEvalOracle;
  Out.Opts.mergeStructPtrLoadStore = mergeStructPtrLoadStore;
  Out.Opts.emitTRInputIR = emitTRInputIR;
  Out.Opts.frozenTRInputIR = frozenTRInputIR;
  Out.Opts.emitPostConstraintState = emitPostConstraintState;
  Out.Opts.loadPostConstraintState = loadPostConstraintState;
  Out.Opts.emitMergeList = emitMergeList;
  Out.Opts.namesPath = namesPath;
  Out.Opts.emitTypeCatalog = emitTypeCatalog;
  Out.Opts.namesReportPath = namesReportPath;
  Out.Opts.semanticConfigPath = interactiveConfig;
  auto EnvString = [](const char *Name) {
    const char *Value = std::getenv(Name);
    return Value != nullptr ? std::string(Value) : std::string();
  };
  Out.Opts.summaryOverride = EnvString("NOTDEC_SUMMARY_OVERRIDE");
  Out.Opts.signatureOverride = EnvString("NOTDEC_SIGNATURE_OVERRIDE");
  Out.Opts.extraConstraints = EnvString("NOTDEC_EXTRA_CONSTRAINTS");
  Out.Opts.polyFuncs = EnvString("NOTDEC_POLY_FUNCS");
  auto EnvFlag = [](const char *Name) {
    const char *Value = std::getenv(Name);
    if (Value == nullptr) {
      return false;
    }
    std::string Mode(Value);
    for (char &C : Mode) {
      C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
    }
    return Mode != "0" && Mode != "off" && Mode != "false" && Mode != "no";
  };
  Out.Opts.polyFuncsEnabled =
      Out.Opts.polyFuncs.empty() ? false : EnvFlag("NOTDEC_POLYMORPHIC_FUNCTIONS");
  Out.Opts.pndiffPolicy = EnvString("NOTDEC_PNDIFF_POLICY_OVERRIDE");
  Out.Opts.mergeListPath = mergeListPath;
  if (mergeMode == "list") {
    Out.Opts.useMergeList = true;
  } else if (mergeMode != "auto") {
    llvm::errs() << "Error: --merge-mode must be 'auto' or 'list', got '"
                 << mergeMode << "'\n";
    return 1;
  }
  Out.Opts.fastWorkDir = fastWorkDir;
  Out.Opts.primitiveSemanticLatticeFiles.assign(
      primitiveSemanticLatticeFiles.begin(), primitiveSemanticLatticeFiles.end());
  if (genWorkDir) {
    Out.Opts.workDir = workDirOverride.empty()
                           ? notdec::getDefaultWorkDir(Out.InputPath)
                           : workDirOverride;
  }
#ifdef NOTDEC_ENABLE_WASM
  if (trLevel >= 2) {
    Out.WasmOpts.GenIntToPtr = true;
    Out.WasmOpts.SplitMem = true;
    Out.WasmOpts.LogLevel = Wasm2LLVMLogLevel;
  } else {
    Out.WasmOpts = getWasmOptions(Wasm2LLVMLogLevel);
  }
#endif
  return 0;
}

::notdec::llvm2c::Options llvm2cOptions() { return getLLVM2COptions(); }

void configureWorkDirLLVMReports(llvm::StringRef WorkDir) {
  if (WorkDir.empty()) {
    return;
  }

  auto &RegisteredOptions = llvm::cl::getRegisteredOptions();
  auto *TimePasses = RegisteredOptions.lookup("time-passes");
  auto *TimePassesPerRun = RegisteredOptions.lookup("time-passes-per-run");
  auto *InfoOutputFile = RegisteredOptions.lookup("info-output-file");
  if (TimePasses == nullptr || TimePassesPerRun == nullptr ||
      InfoOutputFile == nullptr) {
    return;
  }

  const bool WantsTimingReport =
      TimePasses->getNumOccurrences() > 0 ||
      TimePassesPerRun->getNumOccurrences() > 0;
  if (!WantsTimingReport || InfoOutputFile->getNumOccurrences() > 0) {
    return;
  }

  std::error_code EC = llvm::sys::fs::create_directories(WorkDir);
  if (EC) {
    llvm::errs() << "Warning: failed to create work dir for LLVM timing "
                    "report: "
                 << WorkDir << ": " << EC.message() << "\n";
    return;
  }

  auto ReportPath = notdec::join(WorkDir.str(), "02-time-passes.txt");
  if (InfoOutputFile->addOccurrence(0, "info-output-file", ReportPath)) {
    llvm::errs() << "Warning: failed to route LLVM timing report to "
                 << ReportPath << "\n";
  }
}

} // namespace notdec::cli
