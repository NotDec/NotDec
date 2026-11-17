#include "cli/OutputWriter.h"

#include <iostream>
#include <string>
#include <system_error>

#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

#include "Utils/Utils.h"

using namespace llvm;

namespace notdec::cli {

int writeOutput(llvm::Module &M, llvm::StringRef OutputPath) {
  const std::string Path = OutputPath.str();
  std::string Suffix = getSuffix(Path);
  if (Suffix == ".c" || Suffix == ".sol") {
    // The backend pass already wrote the source file.
    return 0;
  }

  if (Suffix != ".ll" && Suffix != ".bc") {
    std::cout << "Error: Unknown suffix to output " << Path << std::endl;
    return 1;
  }

  std::error_code EC;
  llvm::raw_fd_ostream OS(Path, EC);
  if (EC) {
    std::cerr << "Cannot open output file." << std::endl;
    std::cerr << EC.message() << std::endl;
    return 1;
  }

  if (Suffix == ".ll") {
    M.print(OS, nullptr);
    std::cout << "IR dumped to " << Path << std::endl;
  } else {
    llvm::WriteBitcodeToFile(M, OS);
    std::cout << "Bitcode dumped to " << Path << std::endl;
  }
  return 0;
}

} // namespace notdec::cli
