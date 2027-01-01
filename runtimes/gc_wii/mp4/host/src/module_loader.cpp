// See module_loader.h.
#include "module_loader.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#include <fstream>
#include <link.h>
#endif

namespace mpt::mp4 {
namespace {

// The module's file, open for reading while the module is loaded. On Windows the handle shares reads
// only, so the file cannot be written, replaced, renamed or deleted, and no folder above it can be
// renamed (the loader's own open for reading and execution is a read). Linux keeps nothing open.
class ModuleFile {
 public:
  ModuleFile() = default;
  ModuleFile(ModuleFile&& o) noexcept { *this = std::move(o); }
  ModuleFile& operator=([[maybe_unused]] ModuleFile&& o) noexcept {
#if defined(_WIN32)
    std::swap(handle_, o.handle_);
#endif
    return *this;
  }
  ~ModuleFile() { close(); }

  // Opens `path` and hashes the whole file through the handle it keeps. False with `error` set.
  bool open(const std::filesystem::path& path, Sha256Digest& digest, std::string& error);
  void close() {
#if defined(_WIN32)
    if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
#endif
  }

 private:
#if defined(_WIN32)
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#endif
};

struct Loaded {
  std::filesystem::path path;
  void* handle = nullptr;
  const MptMp4Api* api = nullptr;
  int holds = 0;
  // The file as it was loaded: a rebuild that replaced it (possible on Linux; Windows locks the file)
  // is refused, since this process keeps running the old image. Its time stamp can still change.
  std::uintmax_t file_size = 0;
  std::filesystem::file_time_type file_time{};
  ModuleFile file;  // held until after the unload (shutdown_module)
  Sha256Digest sha256{};
};

Loaded g_loaded;  // one module per process, kept loaded until shutdown_module

constexpr const char* kRestart = "restart Mario Party Together to use the new build";

// A path for a message: UTF-8 on every platform (path::string() is the ANSI code page on Windows).
std::string utf8(const std::filesystem::path& p) {
  const std::u8string s = p.u8string();
  return std::string(s.begin(), s.end());
}

bool ModuleFile::open(const std::filesystem::path& path, Sha256Digest& digest, std::string& error) {
  Sha256 hasher;
  std::vector<std::byte> chunk(std::size_t{1} << 20);
#if defined(_WIN32)
  close();
  handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (handle_ == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    error = "cannot open the game module " + utf8(path) + " (error " + std::to_string(code) + ")";
    if (code == ERROR_SHARING_VIOLATION) error += ": another program is changing it; try again when it is done";
    return false;
  }
  for (;;) {
    DWORD got = 0;
    if (ReadFile(handle_, chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr) == 0) {
      error = "cannot read the game module " + utf8(path) + " (error " + std::to_string(GetLastError()) + ")";
      close();
      return false;
    }
    if (got == 0) break;
    hasher.update(std::span<const std::byte>(chunk.data(), got));
  }
#else
  std::ifstream in(path, std::ios::binary);
  while (in) {
    in.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
    hasher.update(std::span<const std::byte>(chunk.data(), static_cast<std::size_t>(in.gcount())));
  }
  if (!in.eof()) {
    error = "cannot read the game module " + utf8(path);
    return false;
  }
#endif
  digest = hasher.finish();
  return true;
}

// Unloads a module that failed the checks below, so a failed boot leaves nothing mapped.
void unload(void* handle) {
#if defined(_WIN32)
  FreeLibrary(static_cast<HMODULE>(handle));
#else
  dlclose(handle);
#endif
}

std::string hex(std::uintptr_t v) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(v));
  return buf;
}

// The end of the loaded image, from its headers in memory: SizeOfImage on Windows, the highest PT_LOAD
// segment on ELF. 0 when it cannot be found.
std::uintptr_t imageEnd([[maybe_unused]] std::uintptr_t base, [[maybe_unused]] const void* inside) {
#if defined(_WIN32)
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
  return base + nt->OptionalHeader.SizeOfImage;
#else
  struct Find {
    std::uintptr_t inside, end;
  } find{reinterpret_cast<std::uintptr_t>(inside), 0};
  dl_iterate_phdr(
      [](dl_phdr_info* info, std::size_t, void* user) -> int {
        auto* f = static_cast<Find*>(user);
        std::uintptr_t lo = ~std::uintptr_t{0}, hi = 0;
        for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
          const ElfW(Phdr)& ph = info->dlpi_phdr[i];
          if (ph.p_type != PT_LOAD) continue;
          const std::uintptr_t a = info->dlpi_addr + ph.p_vaddr;
          if (a < lo) lo = a;
          if (a + ph.p_memsz > hi) hi = a + ph.p_memsz;
        }
        if (f->inside < lo || f->inside >= hi) return 0;
        f->end = hi;
        return 1;
      },
      &find);
  return find.end;
#endif
}

}  // namespace

const MptMp4Api* load_module(const std::filesystem::path& path, std::uintptr_t expected_base, std::string& error,
                             const std::string& expected_build_id) {
  std::error_code ec;
  const std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
  if (g_loaded.api != nullptr) {
    if (canonical != g_loaded.path) {
      error = "another MP4 game module is already loaded in this process (" + utf8(g_loaded.path) + "); " + kRestart;
      return nullptr;
    }
    const std::string loaded_id = g_loaded.api->build_id != nullptr ? g_loaded.api->build_id : "";
    if (!expected_build_id.empty() && expected_build_id != loaded_id) {
      error = "the MP4 game module loaded in this process is build " + loaded_id + ", not " + expected_build_id +
              "; " + kRestart;
      return nullptr;
    }
    std::error_code size_ec, time_ec;
    const std::uintmax_t size = std::filesystem::file_size(canonical, size_ec);
    const std::filesystem::file_time_type time = std::filesystem::last_write_time(canonical, time_ec);
    if (size_ec || time_ec || size != g_loaded.file_size || time != g_loaded.file_time) {
      error = "the MP4 game module " + utf8(canonical) + " changed on disk since this process loaded it; " + kRestart;
      return nullptr;
    }
    ++g_loaded.holds;  // the module is kept loaded: no reload, so the same cookie (module_loader.h)
    return g_loaded.api;
  }
  if (!std::filesystem::is_regular_file(canonical, ec)) {
    error = "no game module at " + utf8(path) + "; build the title first";
    return nullptr;
  }
  // Held from here on: every return below unloads the image first and closes the file last.
  ModuleFile file;
  Sha256Digest digest{};
  if (!file.open(canonical, digest, error)) return nullptr;
  void* handle = nullptr;
  void* get_api = nullptr;
  std::uintptr_t base = 0;
#if defined(_WIN32)
  HMODULE module = LoadLibraryExW(canonical.wstring().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (module == nullptr) {
    const DWORD code = GetLastError();
    error = "cannot load " + utf8(canonical) + " (error " + std::to_string(code) + ")";
    // The module has no relocations (/DYNAMICBASE:NO /FIXED, ADR 0008 section 11), so it loads only at
    // its own base: when that range is taken, or when Windows forces ASLR on images without it
    // (Exploit protection, "Force randomization for images (Mandatory ASLR)", system-wide or for this
    // executable), the load fails. Mandatory ASLR must be off for the shell and the dump lane.
    if (code == ERROR_INVALID_ADDRESS || code == ERROR_ILLEGAL_DLL_RELOCATION || code == 487)
      error += ": its fixed base " + hex(expected_base) +
               " is in use in this process, or Mandatory ASLR (Exploit protection) is forced for it";
    return nullptr;
  }
  handle = module;
  base = reinterpret_cast<std::uintptr_t>(module);
  get_api = reinterpret_cast<void*>(GetProcAddress(module, "mpt_mp4_get_api"));
#else
  handle = dlopen(canonical.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* why = dlerror();
    error = "cannot load " + utf8(canonical) + ": " + (why ? why : "unknown error");
    return nullptr;
  }
  get_api = dlsym(handle, "mpt_mp4_get_api");
  Dl_info info{};
  if (get_api != nullptr && dladdr(get_api, &info) != 0) base = reinterpret_cast<std::uintptr_t>(info.dli_fbase);
#endif
  if (get_api == nullptr) {
    error = utf8(canonical) + " does not export mpt_mp4_get_api";
    unload(handle);
    return nullptr;
  }
  if (base != expected_base) {
    // A module elsewhere would make every function pointer in a save state wrong (ADR 0008 section 11).
    error = "the game module loaded at " + hex(base) + ", not at its fixed base " + hex(expected_base);
    unload(handle);
    return nullptr;
  }
  // Every module address must share the base's upper 32 bits (ADR 0008, "Module words: a safe rule
  // must not depend on layout", point 1): the image ends at or below the next 4 GiB boundary, which
  // for MPT_MP4_MODULE_BASE is 0x5B98'0000'0000.
  const std::uintptr_t end = imageEnd(base, get_api);
  const std::uintptr_t limit = (expected_base | std::uintptr_t{0xFFFF'FFFF}) + 1;
  if (end == 0 || end > limit) {
    error = end == 0 ? "cannot read the size of the game module's image"
                     : "the game module's image ends at " + hex(end) + ", above " + hex(limit) +
                           ": it must not cross a 4 GiB boundary";
    unload(handle);
    return nullptr;
  }
  const auto fn = reinterpret_cast<MptMp4GetApiFn>(get_api);
  const MptMp4Api* api = fn(MPT_MP4_ABI_VERSION);
  // The host calls status() (v1.1), so it needs a v1.1 table.
  if (!mpt_mp4_api_has_v1_1(api)) {
    error = "the game module does not implement ABI version " + std::to_string(MPT_MP4_ABI_VERSION) + ".1";
    unload(handle);
    return nullptr;
  }
  if (!expected_build_id.empty() && (api->build_id == nullptr || expected_build_id != api->build_id)) {
    error = "the game module " + utf8(canonical) + " is build " + std::string(api->build_id ? api->build_id : "?") +
            ", not " + expected_build_id + "; build the title again";
    unload(handle);
    return nullptr;
  }
  std::error_code size_ec, time_ec;
  g_loaded = {canonical, handle, api, 1, std::filesystem::file_size(canonical, size_ec),
              std::filesystem::last_write_time(canonical, time_ec), std::move(file), digest};
  return api;
}

void release_module() {
  if (g_loaded.api != nullptr && g_loaded.holds > 0) --g_loaded.holds;  // never unloads (module_loader.h)
}

bool shutdown_module(std::string& error) {
  if (g_loaded.api == nullptr) return true;
  if (g_loaded.holds > 0) {
    error = "the MP4 game module is still held by " + std::to_string(g_loaded.holds) +
            " runtime(s) at shutdown; it stays loaded";
    return false;
  }
  unload(g_loaded.handle);
  g_loaded.file.close();  // only now: until the unload the bytes on disk are the ones that were hashed
  g_loaded = {};
  return true;
}

std::optional<std::uint64_t> loaded_module_cookie() {
#if defined(_WIN32)
  if (g_loaded.handle == nullptr) return std::nullopt;
  const auto base = reinterpret_cast<std::uintptr_t>(g_loaded.handle);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return std::nullopt;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    return std::nullopt;
  const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG];
  if (dir.VirtualAddress == 0 || dir.Size < offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, SecurityCookie) + 8)
    return std::nullopt;
  const auto* config = reinterpret_cast<const IMAGE_LOAD_CONFIG_DIRECTORY64*>(base + dir.VirtualAddress);
  const std::uintptr_t at = static_cast<std::uintptr_t>(config->SecurityCookie);
  if (at < base || at + 8 > imageEnd(base, nullptr)) return std::nullopt;
  return *reinterpret_cast<const volatile std::uint64_t*>(at);
#else
  return std::nullopt;
#endif
}

std::optional<Sha256Digest> loaded_module_sha256() {
  if (g_loaded.api == nullptr) return std::nullopt;
  return g_loaded.sha256;
}

std::string loaded_module_build_id() {
  return g_loaded.api != nullptr && g_loaded.api->build_id != nullptr ? g_loaded.api->build_id : "";
}

}  // namespace mpt::mp4
