/* The game module's C ABI from a host's point of view: load the module, look up its one export, check
 * versioning and argument validation. No dump: boots that need disc files are the dump lane's (P1-16). */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* dladdr */
#endif
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define LOAD(path) ((void*)LoadLibraryA(path))
#define SYM(h, name) ((void*)GetProcAddress((HMODULE)(h), name))
#else
#include <dlfcn.h>
#define LOAD(path) dlopen(path, RTLD_NOW | RTLD_LOCAL)
#define SYM(h, name) dlsym(h, name)
#endif

#include "mpt/mp4/game_abi.h"

static int failures = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: mpt_mp4_abi_tests <mp4_game module>\n");
    return 2;
  }
  void* module = LOAD(argv[1]);
  CHECK(module != NULL);
  if (module == NULL) return 1;
  MptMp4GetApiFn get_api = (MptMp4GetApiFn)SYM(module, "mpt_mp4_get_api");
  CHECK(get_api != NULL);
  if (get_api == NULL) return 1;

  CHECK(get_api(MPT_MP4_ABI_VERSION + 1) == NULL);
  const MptMp4Api* api = get_api(MPT_MP4_ABI_VERSION);
  CHECK(api != NULL);
  if (api == NULL) return 1;
  CHECK(api->struct_size >= MPT_MP4_API_SIZE_V1_1 && api->status != NULL);
  CHECK(mpt_mp4_api_has_v1_1(api));
  CHECK(api->struct_size >= MPT_MP4_API_SIZE_V1_2 && api->debug_perturb != NULL);
  CHECK(api->debug_perturb(NULL, MPT_MP4_PERTURB_GAME_DATA) == MPT_MP4_ERR_ARGUMENT);
  CHECK(api->struct_size >= MPT_MP4_API_SIZE_V1_3 && api->debug_deep_hash != NULL);
  {
    uint64_t deep = 0x1234;
    CHECK(api->debug_deep_hash(NULL, &deep) == MPT_MP4_ERR_ARGUMENT && deep == 0x1234);
    CHECK(api->debug_hash_items != NULL && api->debug_hash_items(NULL, NULL, NULL) == MPT_MP4_ERR_ARGUMENT);
    CHECK(api->debug_perturb(NULL, MPT_MP4_PERTURB_SAMPLE | (5u << 8)) == MPT_MP4_ERR_ARGUMENT);
  }
  CHECK(api->struct_size >= MPT_MP4_API_SIZE_V1_5 && api->check_state != NULL);
  {
    uint64_t frame = 77;
    uint8_t junk[16];
    memset(junk, 0, sizeof junk);
    CHECK(api->check_state(NULL, junk, sizeof junk, &frame, NULL) == MPT_MP4_ERR_ARGUMENT && frame == 77);
  }
  CHECK(api->struct_size >= MPT_MP4_API_SIZE_V1_4 && api->memory_use != NULL);
  {
    MptMp4MemoryUse use;
    memset(&use, 0, sizeof use);
    use.struct_size = sizeof use;
    CHECK(api->memory_use(NULL, &use) == MPT_MP4_ERR_ARGUMENT);
  }
  {
    /* A v1.0 table ends at struct_size 160: the host's check rejects it whatever lies past the end
     * (here a copy with a non-NULL status beyond struct_size). */
    MptMp4Api v1_0;
    memcpy(&v1_0, api, sizeof v1_0);
    v1_0.struct_size = MPT_MP4_API_SIZE_V1_0;
    CHECK(!mpt_mp4_api_has_v1_1(&v1_0));
    v1_0.struct_size = MPT_MP4_API_SIZE_V1_1;
    CHECK(mpt_mp4_api_has_v1_1(&v1_0));
    v1_0.status = NULL;
    CHECK(!mpt_mp4_api_has_v1_1(&v1_0));
    CHECK(!mpt_mp4_api_has_v1_1(NULL));
  }
  /* The fixed image base (ADR 0008 section 11, mp4/layout.cmake). */
#if defined(_WIN32)
  CHECK((uintptr_t)module == (uintptr_t)MPT_MP4_MODULE_BASE);
#else
  {
    Dl_info info;
    CHECK(dladdr((void*)get_api, &info) != 0 && (uintptr_t)info.dli_fbase == (uintptr_t)MPT_MP4_MODULE_BASE);
  }
#endif
  CHECK(api->state_format() != 0);
  CHECK(api->card_format() != 0);
  CHECK(api->abi_version == MPT_MP4_ABI_VERSION);
  CHECK(api->build_id != NULL && strncmp(api->build_id, "mp4-", 4) == 0);

  MptMp4Game* game = (MptMp4Game*)1;
  MptMp4Error error;
  memset(&error, 0, sizeof error);
  error.struct_size = sizeof error;
  CHECK(api->create(NULL, &game, &error) == MPT_MP4_ERR_ARGUMENT);

  MptMp4BootConfig config;
  memset(&config, 0, sizeof config);
  config.struct_size = sizeof config;
  config.abi_version = MPT_MP4_ABI_VERSION + 1;
  config.disc_root = "no-such-disc";
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_VERSION);
  CHECK(game == NULL);

  config.abi_version = MPT_MP4_ABI_VERSION;
  config.struct_size = MPT_MP4_BOOT_CONFIG_SIZE_V1_0 - 8; /* shorter than v1.0 */
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_VERSION);
  config.struct_size = sizeof config;
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_DISC);
  CHECK(game == NULL);
  CHECK(error.message[0] != '\0');

  /* v1.5 test_start (M4-07): only a minigame number 401..499 with a focus player in bits 12..13. */
  config.test_start = 400; /* not a minigame */
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_ARGUMENT);
  CHECK(game == NULL);
  config.test_start = 401u | 0x8000u; /* bit 15 is not part of the field */
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_ARGUMENT);
  config.test_start = 401u | 0x400u; /* bit 10, between the number and the focus player */
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_ARGUMENT);
  config.test_start = 500;
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_ARGUMENT);
  config.test_start = MPT_MP4_TEST_START(499, 0); /* the top of the range: reaches the disc check */
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_DISC);
  CHECK(game == NULL);
  config.test_start = MPT_MP4_TEST_START(401, 3); /* valid: the run reaches the disc and fails there */
  CHECK(api->create(&config, &game, &error) == MPT_MP4_ERR_DISC);
  CHECK(game == NULL);
  config.test_start = 0;

  if (failures == 0) printf("game module ABI: all checks passed (%s)\n", api->build_id);
  return failures == 0 ? 0 : 1;
}
