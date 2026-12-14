#include "mpt/asset_import/toolchain_pin.h"

#include <algorithm>

#include "mpt/asset_import/build.h"

namespace mpt::asset_import {
namespace {

constexpr const char* kWhereToRead = " (docs/BUILDING.md, \"The pinned LLVM\")";

bool looks_like_path(const std::string& text) {
  return text.find('/') != std::string::npos || text.find('\\') != std::string::npos;
}

// Short hashes are allowed: one must be a prefix of the other.
bool same_revision(const std::string& a, const std::string& b) {
  const std::size_t n = std::min(a.size(), b.size());
  return a.compare(0, n, b, 0, n) == 0;
}

std::string with_revision(const std::string& text, const std::string& revision) {
  return revision.empty() ? text : text + " (revision " + revision.substr(0, 12) + ")";
}

}  // namespace

bool is_toolchain_revision(std::string_view text) {
  if (text.size() < 7 || text.size() > 40) return false;
  for (const char c : text) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

std::string ToolchainPin::install_name() const { return product + " " + version; }

Result check_toolchain_pin(const ToolchainPin& pin, const ToolchainInfo& found) {
  for (const std::string* field : {&pin.compiler, &pin.version, &pin.product}) {
    if (field->empty()) return Result::failure("The recipe's toolchain pin is incomplete.");
    if (looks_like_path(*field)) return Result::failure("The recipe's toolchain pin '" + *field + "' looks like a path.");
  }
  if (!pin.revision.empty() && !is_toolchain_revision(pin.revision)) {
    return Result::failure("The recipe's toolchain pin has an invalid revision.");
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
  // Same version, another source: for example a vendor build of a different commit.
  if (!pin.revision.empty() && !found.revision.empty() &&
      (!is_toolchain_revision(found.revision) || !same_revision(pin.revision, found.revision))) {
    return Result::failure("This build needs " + with_revision(pin.install_name(), pin.revision) +
                           ", but the compiler found is " +
                           with_revision(found.compiler + " " + found.version, found.revision) + ". Install " +
                           pin.install_name() + " and try again" + kWhereToRead + ".");
  }
  return Result::success();
}

}  // namespace mpt::asset_import
