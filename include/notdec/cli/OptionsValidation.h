#ifndef _NOTDEC_CLI_OPTIONS_VALIDATION_H_
#define _NOTDEC_CLI_OPTIONS_VALIDATION_H_

#include <optional>
#include <string>

#include "cli/Options.h"

namespace notdec::cli {

// Cross-option validation that cannot be expressed in cl::opt itself.  Returns
// the user-facing error message (without the leading "Error: ") or nullopt when
// the combination is usable.  Keeping this at the CLI boundary lets the pass
// configuration report problems instead of aborting in the middle of a run.
std::optional<std::string> validateOptions(const DriverOptions &Opts);

} // namespace notdec::cli

#endif
