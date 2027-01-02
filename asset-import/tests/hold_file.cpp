// Test helper: keeps a file open the way the MP4 module loader does (GENERIC_READ, FILE_SHARE_READ
// only), from a process of its own.
//   mpt_asset_import_hold_file <file> <ready file> <stop file> [exclusive]
// With "exclusive" nobody else can even read the file.
// Creates <ready file> once it holds <file>, and ends when <stop file> exists, or after 60 s so that a
// failed test leaves no process behind.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

int wmain(int argc, wchar_t** argv) {
  if (argc != 4 && argc != 5) return 2;
  const DWORD share = argc == 5 ? 0 : FILE_SHARE_READ;
  const HANDLE file = CreateFileW(argv[1], GENERIC_READ, share, nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return 3;
  const HANDLE ready = CreateFileW(argv[2], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (ready == INVALID_HANDLE_VALUE) return 4;
  CloseHandle(ready);
  for (int i = 0; i < 3000 && GetFileAttributesW(argv[3]) == INVALID_FILE_ATTRIBUTES; ++i) Sleep(20);
  CloseHandle(file);
  return 0;
}
