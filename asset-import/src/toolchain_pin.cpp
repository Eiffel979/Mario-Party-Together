#include "mpt/asset_import/toolchain_pin.h"

#include "mpt/asset_import/build.h"

namespace mpt::asset_import {
namespace {

constexpr const char* kWhereToRead = " (docs/BUILDING.md, \"The pinned LLVM\")";

bool looks_like_path(const std::string& text) {
  return text.find('/') != std::string::npos || text.find('\\') != std::string::npos;
}

}  // namespace

std::string ToolchainPin::install_name() const { return product + " " + version; }

Result check_toolchain_pin(const ToolchainPin& pin, const ToolchainInfo& found) {
  for (const std::string* field : {&pin.compiler, &pin.version, &pin.product}) {
    if (field->empty()) return Result::failure("The recipe's toolchain pin is incomplete.");
    if (looks_like_path(*field)) return Result::failure("The recipe's toolchain pin '" + *field + "' looks like a path.");
  }
  if (found.compiler.empty()) {
    return Result::failure("This build needs " + pin.install_name() + ", but no compiler was identified. Install " +
                           pin.install_name() + " and try again" + kWhereToRead + ".");
  }
  // Exact match only: "22.1.3" is not "22.1.30", "22.1" or "22.1.3-rc1". The version
  // is in the build_id, so any difference means peers could not join each other.
  if (found.compiler != pin.compiler || found.version != pin.version) {
    return Result::failure("This build needs " + pin.install_name() + ", but the compiler found is " + found.compiler +
                           " " + found.version + ". Install " + pin.install_name() + " and try again" + kWhereToRead +
                           ".");
  }
  return Result::success();
}

}  // namespace mpt::asset_import
