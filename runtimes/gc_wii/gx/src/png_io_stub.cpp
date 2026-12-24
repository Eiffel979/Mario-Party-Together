// The game module links no libpng or zlib (ADR 0009, P2-21 amendment item 8). aurora reads PNG files
// only for texture replacement, which we do not offer: no path of ours loads a replacement folder,
// and texture dumps (off) are written as DDS. This replaces aurora's lib/gfx/png_io.cpp.
#include "gfx/png_io.hpp"

#include "logging.hpp"

namespace aurora::gfx::png {
namespace {
Module Log("aurora::gfx::png");
}

std::optional<ConvertedTexture> load_png_file(const std::filesystem::path& path) noexcept {
  Log.warn("PNG textures are not supported (ignored {})", reinterpret_cast<const char*>(path.u8string().c_str()));
  return std::nullopt;
}
}  // namespace aurora::gfx::png
