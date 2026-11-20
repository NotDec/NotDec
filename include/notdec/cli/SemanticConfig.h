#ifndef _NOTDEC_CLI_SEMANTIC_CONFIG_H_
#define _NOTDEC_CLI_SEMANTIC_CONFIG_H_

#include <string>

#include "DecompilerContext.h"

namespace notdec::cli {

// Root semantic-input document.  Every path is absolute by the time it reaches
// this structure; the loader resolves relative paths against the root file.
// This first version deliberately keeps only the six inputs the interactive
// workflow already understands, instead of growing a second configuration
// language next to the existing JSON documents.
struct SemanticConfig {
  int Version = 0;
  std::string Mode;
  std::string Functions;
  std::string ExtraConstraints;
  std::string SummaryOverride;
  std::string SignatureOverride;
  std::string PNDiff;
  std::string Merges;
  // 交互式命名文件（结构体/成员名）。和 merges 一样按路径引用。
  std::string Names;
};

// Parses and validates the root document.  Unknown top-level keys, a missing
// version, unsupported versions and missing referenced files are errors.
bool loadSemanticConfig(llvm::StringRef Path, SemanticConfig &Config,
                        std::string &Error);

// Applies the document to the driver options and the existing loaders.  The
// current loaders still read environment variables, so this function is the
// single hand-off point: config values win over environment/CLI values and the
// conflict is reported.  The actual pass pipeline therefore sees exactly the
// same inputs whether they came from the root document or from the old
// environment-variable workflow.
bool applySemanticConfig(const SemanticConfig &Config, notdec::Options &Opts,
                         std::string &Error);

} // namespace notdec::cli

#endif
