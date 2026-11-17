#ifndef _NOTDEC_CLI_INPUT_LOADER_H_
#define _NOTDEC_CLI_INPUT_LOADER_H_

#include <optional>

#include "cli/Options.h"
#include "DecompilerContext.h"

namespace notdec::cli {

// Loads the input module into Ctx according to the input suffix.  Returns
// nullopt when the driver should continue, otherwise the process exit code
// after reporting why the input was not loaded.
std::optional<int> loadInput(notdec::DecompilerContext &Ctx,
                             const DriverOptions &Opts);

} // namespace notdec::cli

#endif
