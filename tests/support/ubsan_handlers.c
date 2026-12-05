/* UBSan handlers for the dump lane's sanitizer runs (phase-1.md section 8, ADR 0008 section 5, issue #111).
 *
 * Built only through the test-only host option MPT_MP4_RECIPE_SANITIZE (docs/titles/mp4.md section 25.1).
 * Windows' stock UBSan runtime (clang_rt.ubsan_standalone) is built for the static CRT and cannot link
 * into the /MD game module (lld-link: /failifmismatch RuntimeLibrary). This file replaces it for the two
 * checks the runs use, float-cast-overflow and array-bounds: it logs each distinct site and call stack
 * once, continues (the checks never change a value, so the trail stays the normal build's), and prints
 * per-site hit counts at exit.
 *
 * Use (a RelWithDebInfo clang-cl host build of this tree with MPT_BUILD_TESTS=ON, null backend, and a
 * build cache of its own outside the dump folder; nothing here reads or writes the dump):
 *   cmake ... -DMPT_MP4_RECIPE_SANITIZE=float-cast-overflow,array-bounds
 *   set MPT_UBSAN_LOG=<file outside the repository>
 *   mpt_dump_lane --supervise --boot mp4 --party --every 1000   (or --e2 --e2-rows ..., --verify-replay FILE)
 * The recipe passes the checks to the module build (MPT_MP4_SANITIZE), which compiles everything linked
 * into the module with them, links this file (MPT_MP4_RECIPE_SANITIZE_RUNTIME, default this path) and
 * drops the stock runtime. The checks and this file's content hash are in the module's build ID, so editing
 * this file gives a new sanitizer module. Do not set CFLAGS, CXXFLAGS or LDFLAGS by hand: since issue #124
 * the recipe clears them (and the other ambient flag variables) for every tool, so that procedure now
 * gives an unsanitized run without any error. Symbolize the logged stack addresses with
 *   llvm-symbolizer --obj=<cache>\builds\mp4\<key>\module\mp4_game.dll 0x<address>
 * Self-test: clang-cl /MD -fsanitize=float-cast-overflow,array-bounds -DMPT_UBSAN_SELFTEST ubsan_handlers.c
 * must log one float-cast site and two out-of-bounds sites (index 5, and index -1 from a signed 16-bit
 * index), each with frame 0 in main.
 *
 * Single-threaded only: the state below is unsynchronized, which fits the game module (all game code runs on
 * the one stepping thread). Do not link it into multithreaded host code.
 *
 * Handler ABI: compiler-rt ubsan_handlers.h (FloatCastOverflowData with a location, OutOfBoundsData). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define MPT_UBSAN_NOINLINE __attribute__((noinline))
/* Keeps each __ubsan_handle_* entry point a real frame (no jmp into the helper), for the frame count. */
#define MPT_UBSAN_NO_TAIL_CALL() __asm__ __volatile__("" ::: "memory")

typedef struct { const char* file; uint32_t line, column; } SrcLoc;
typedef struct { uint16_t kind, info; char name[1]; } TypeDesc;
typedef struct { SrcLoc loc; const TypeDesc* from; const TypeDesc* to; } FloatCastData;
typedef struct { SrcLoc loc; const TypeDesc* array; const TypeDesc* index; } OutOfBoundsData;

enum { kMaxSites = 4096, kFrames = 4 };
static struct { const SrcLoc* loc; uintptr_t key; uint64_t hits; } g_sites[kMaxSites];
static int g_count;
static uint64_t g_total;
static FILE* g_log;
static char g_line[1024];  /* static, not on the stack: game coroutine stacks are small */
static void* g_frames[kFrames];

static FILE* log_file(void) {
  if (!g_log) {
    const char* path = getenv("MPT_UBSAN_LOG");
    g_log = path ? fopen(path, "a") : NULL;
    if (!g_log) g_log = stderr;
  }
  return g_log;
}

/* The function that holds the check (frame 0) and its callers. The helpers between it and the capture
 * (new_site, float_cast or out_of_bounds, and the __ubsan_handle_* entry point) are all noinline, even
 * when the checked code is in this file, and the entry points make no tail call, so skipping exactly
 * three frames lands on it. Returns a key, or 0 if the
 * site and stack were seen before. */
MPT_UBSAN_NOINLINE static uintptr_t new_site(const SrcLoc* loc) {
  memset(g_frames, 0, sizeof g_frames);
#ifdef _WIN32
  RtlCaptureStackBackTrace(3, kFrames, g_frames, NULL);
#else
  g_frames[0] = __builtin_return_address(2);
#endif
  uintptr_t key = 0;
  for (int i = 0; i < kFrames; ++i) key = key * 31u + (uintptr_t)g_frames[i];
  ++g_total;
  for (int i = 0; i < g_count; ++i)
    if (g_sites[i].loc == loc && g_sites[i].key == key) {
      ++g_sites[i].hits;
      return 0;
    }
  if (g_count < kMaxSites) {
    g_sites[g_count].loc = loc;
    g_sites[g_count].key = key;
    g_sites[g_count].hits = 1;
    ++g_count;
  }
  return 1;
}

static double float_value(const TypeDesc* t, uintptr_t v) {
  if (t->kind != 1) return 0.0;
  if (t->info == 32) { float f; uint32_t b = (uint32_t)v; memcpy(&f, &b, sizeof f); return f; }
  if (t->info == 64) { double d; uint64_t b = (uint64_t)v; memcpy(&d, &b, sizeof d); return d; }
  return (double)*(const long double*)v;
}

static void emit(void) {
  fputs(g_line, log_file());
  fflush(log_file());
}

MPT_UBSAN_NOINLINE static void float_cast(const FloatCastData* d, uintptr_t from) {
  if (!new_site(&d->loc)) return;
  snprintf(g_line, sizeof g_line, "UBSAN float-cast-overflow %s:%u:%u value %.17g (%s) out of range for %s stack %p %p %p %p\n",
           d->loc.file ? d->loc.file : "?", d->loc.line, d->loc.column, float_value(d->from, from), d->from->name,
           d->to->name, g_frames[0], g_frames[1], g_frames[2], g_frames[3]);
  emit();
}

MPT_UBSAN_NOINLINE static void out_of_bounds(const OutOfBoundsData* d, uintptr_t index) {
  if (!new_site(&d->loc)) return;
  /* Integer type info: log2(bit width) << 1 | signed. The handle holds the value's own bits, so a signed
   * index narrower than 64 bits is sign-extended here (as compiler-rt's getSIntValue does). */
  const unsigned width = 1u << (d->index->info >> 1);
  long long i = (long long)index;
  if ((d->index->info & 1) && width < 64) i = (long long)((uint64_t)index << (64 - width)) >> (64 - width);
  snprintf(g_line, sizeof g_line, "UBSAN out-of-bounds %s:%u:%u index %lld out of bounds for %s stack %p %p %p %p\n",
           d->loc.file ? d->loc.file : "?", d->loc.line, d->loc.column, i, d->array->name, g_frames[0], g_frames[1],
           g_frames[2], g_frames[3]);
  emit();
}

MPT_UBSAN_NOINLINE void __ubsan_handle_float_cast_overflow(void* data, uintptr_t from) {
  float_cast((const FloatCastData*)data, from);
  MPT_UBSAN_NO_TAIL_CALL();
}
MPT_UBSAN_NOINLINE void __ubsan_handle_float_cast_overflow_abort(void* data, uintptr_t from) {
  float_cast((const FloatCastData*)data, from);
  abort();
}
MPT_UBSAN_NOINLINE void __ubsan_handle_out_of_bounds(void* data, uintptr_t index) {
  out_of_bounds((const OutOfBoundsData*)data, index);
  MPT_UBSAN_NO_TAIL_CALL();
}
MPT_UBSAN_NOINLINE void __ubsan_handle_out_of_bounds_abort(void* data, uintptr_t index) {
  out_of_bounds((const OutOfBoundsData*)data, index);
  abort();
}

static void summary(void) {
  FILE* f = log_file();
  fprintf(f, "UBSAN summary: %d distinct sites and stacks, %llu hits\n", g_count, (unsigned long long)g_total);
  for (int i = 0; i < g_count; ++i)
    fprintf(f, "  %s:%u:%u hits %llu\n", g_sites[i].loc->file ? g_sites[i].loc->file : "?", g_sites[i].loc->line, g_sites[i].loc->column,
            (unsigned long long)g_sites[i].hits);
  fflush(f);
}

#ifdef _WIN32
/* atexit from a CRT initializer: runs when the module unloads or the process exits. */
static void register_summary(void) { atexit(summary); }
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU")) __attribute__((used)) static void (*g_register_summary)(void) = register_summary;
#else
__attribute__((destructor)) static void at_unload(void) { summary(); }
#endif

#ifdef MPT_UBSAN_SELFTEST
volatile double g_big = 1e20;
volatile int g_index = 5;
volatile short g_negative = -1;
int g_array[4];
int main(void) {
  volatile int x = (int)g_big;
  g_array[g_index & 7] = 1;
  g_array[(short)g_negative] = 2;  /* logs index -1: a signed 16-bit index, sign-extended */
  return x == 12345;
}
#endif
