#include "cli/SemanticConfig.h"

#include <cstdlib>
#include <set>
#include <string>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/raw_ostream.h>

namespace notdec::cli {
namespace {

bool resolveInputPath(llvm::StringRef RootFile, llvm::StringRef Value,
                      std::string &Resolved, std::string &Error,
                      llvm::StringRef Field) {
  if (Value.empty()) {
    Resolved.clear();
    return true;
  }
  if (llvm::sys::path::is_absolute(Value)) {
    Resolved = Value.str();
  } else {
    llvm::SmallString<256> Full(llvm::sys::path::parent_path(RootFile));
    llvm::sys::path::append(Full, Value);
    Resolved = Full.str().str();
  }
  if (!llvm::sys::fs::exists(Resolved)) {
    Error = "semantic config field '" + Field.str() + "' references missing file '" +
            Resolved + "'";
    return false;
  }
  return true;
}

bool readPathField(const llvm::json::Object &Root, llvm::StringRef RootFile,
                   llvm::StringRef Name, std::string &Out, std::string &Error) {
  auto Value = Root.getString(Name);
  if (!Value) {
    return true;
  }
  return resolveInputPath(RootFile, *Value, Out, Error, Name);
}

} // namespace

bool loadSemanticConfig(llvm::StringRef Path, SemanticConfig &Config,
                        std::string &Error) {
  auto Buffer = llvm::MemoryBuffer::getFile(Path);
  if (!Buffer) {
    Error = "cannot read semantic config '" + Path.str() + "'";
    return false;
  }
  auto Parsed = llvm::json::parse((*Buffer)->getBuffer());
  if (!Parsed) {
    Error = "semantic config '" + Path.str() + "' is not valid JSON: " +
            llvm::toString(Parsed.takeError());
    return false;
  }
  auto *Root = Parsed->getAsObject();
  if (Root == nullptr) {
    Error = "semantic config '" + Path.str() + "' must contain a JSON object";
    return false;
  }

  static const std::set<std::string> Allowed = {
      "version", "mode", "functions", "extra_constraints", "summary_override",
      "signature_override", "pndiff", "merges"};
  for (const auto &Entry : *Root) {
    if (Allowed.count(Entry.first.str()) == 0) {
      Error = "semantic config '" + Path.str() + "' has unknown key '" +
              Entry.first.str() + "'";
      return false;
    }
  }

  auto Version = Root->getInteger("version");
  if (!Version) {
    Error = "semantic config '" + Path.str() + "' is missing integer 'version'";
    return false;
  }
  if (*Version != 1) {
    Error = "semantic config '" + Path.str() + "' uses unsupported version " +
            std::to_string(*Version) + " (expected 1)";
    return false;
  }
  Config.Version = static_cast<int>(*Version);

  if (auto Mode = Root->getString("mode")) {
    Config.Mode = Mode->str();
    if (Config.Mode != "auto" && Config.Mode != "list") {
      Error = "semantic config 'mode' must be 'auto' or 'list', got '" +
              Config.Mode + "'";
      return false;
    }
  }

  if (!readPathField(*Root, Path, "functions", Config.Functions, Error) ||
      !readPathField(*Root, Path, "extra_constraints",
                     Config.ExtraConstraints, Error) ||
      !readPathField(*Root, Path, "summary_override",
                     Config.SummaryOverride, Error) ||
      !readPathField(*Root, Path, "signature_override",
                     Config.SignatureOverride, Error) ||
      !readPathField(*Root, Path, "pndiff", Config.PNDiff, Error) ||
      !readPathField(*Root, Path, "merges", Config.Merges, Error)) {
    return false;
  }

  if (Config.Mode == "list" && Config.Merges.empty()) {
    Error = "semantic config mode 'list' requires a non-empty 'merges' path";
    return false;
  }
  return true;
}

bool applySemanticConfig(const SemanticConfig &Config, notdec::Options &Opts,
                         std::string &Error) {
  (void)Error;

  auto SetEnv = [](const char *Name, const std::string &Value) {
    const char *Old = std::getenv(Name);
    if (Old != nullptr && Value != Old) {
      llvm::errs() << "Warning: semantic config overrides " << Name << "='"
                   << Old << "' with '" << Value << "'\n";
    }
    if (setenv(Name, Value.c_str(), 1) != 0) {
      llvm::errs() << "Warning: failed to set " << Name << "\n";
    }
  };

  if (!Config.Functions.empty()) {
    SetEnv("NOTDEC_POLY_FUNCS", Config.Functions);
    SetEnv("NOTDEC_POLYMORPHIC_FUNCTIONS", "1");
  }
  if (!Config.ExtraConstraints.empty()) {
    SetEnv("NOTDEC_EXTRA_CONSTRAINTS", Config.ExtraConstraints);
  }
  if (!Config.SummaryOverride.empty()) {
    SetEnv("NOTDEC_SUMMARY_OVERRIDE", Config.SummaryOverride);
  }
  if (!Config.SignatureOverride.empty()) {
    SetEnv("NOTDEC_SIGNATURE_OVERRIDE", Config.SignatureOverride);
  }
  if (!Config.PNDiff.empty()) {
    SetEnv("NOTDEC_PNDIFF_POLICY_OVERRIDE", Config.PNDiff);
  }

  if (Config.Mode == "list") {
    if (!Opts.useMergeList || Opts.mergeListPath != Config.Merges) {
      if (Opts.useMergeList || !Opts.mergeListPath.empty()) {
        llvm::errs() << "Warning: semantic config overrides command-line merge "
                        "options\n";
      }
    }
    Opts.useMergeList = true;
    Opts.mergeListPath = Config.Merges;
  } else if (Config.Mode == "auto") {
    if (!Config.Merges.empty()) {
      llvm::errs() << "Warning: semantic config 'merges' is ignored in auto "
                      "mode\n";
    }
    if (Opts.useMergeList) {
      llvm::errs() << "Warning: semantic config mode 'auto' overrides "
                      "--merge-mode=list\n";
    }
    Opts.useMergeList = false;
  }
  return true;
}

} // namespace notdec::cli
