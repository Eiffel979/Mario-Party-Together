// Runs every synthetic scene for N frames on the linked renderer and writes, per frame:
//   <scene> frame=<n> gx=<xxh3 of __gx> stream=<xxh3 of every buffer the command processor saw> bytes=<n>
//   img=<xxh3 of the cpu_rgba8 readback, 0 for null> <w>x<h>
// and, for the last frame of each scene, the probe colours: probe <scene> <x> <y> <r> <g> <b> <a>.
//
//   mpt_gx_scenes[_null] --out <dir> [--frames N] [--scale S] [--api automatic|d3d12|vulkan|d3d11|dawn_null]
//                        [--allow-software-adapter] [--png] [--check-probes <golden file> [--tolerance T]]
//                        [--keep-cache] [--game-thread]
//
// --keep-cache keeps <dir>/cache (the pipeline and shader caches) from the last run instead of starting
// empty, for cold-against-warm comparisons. The Dawn build then prints, on stdout, the wall time of the
// whole run and of each scene's first frame, and aurora's pipeline counters: a harness measurement only.
//
// --game-thread draws every scene on an SDK game thread, on its arena stack, as the game does. Every column
// must be the same as without it, and nothing may write below that stack (issue #188): the run fails if a
// step faults, or if a save state's scrub reports stray bytes.
//
// --fault-recovery runs none of the above. On an SDK game thread it makes a step fault in the middle of a
// draw, ends that step as a title does (mpt::gx::finish_frame), loads the state from before it and draws
// the frame that should have come: picture and GX state must be those of a run that never faulted
// (issue #202).
//
// The GX-side columns (gx, stream, bytes) must be identical between the null and dawn renderers (G-c),
// and between runs. The img column must be identical between two dawn runs on one machine (G-e).
#include "scenes.hpp"

#include "mpt/gc/sdk.h"
#include "mpt/gx/renderer.h"

#include <dolphin/gx.h>

#include "dolphin/gx/__gx.h"
#ifdef MPT_GX_TEST_PNG
#include <aurora/gfx.h>
#endif
#include "gx/command_processor.hpp"

#include <xxhash.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>

#ifdef MPT_GX_TEST_PNG
#include <png.h>
#endif

namespace fs = std::filesystem;

// Declared here: mpt_gc/vi.h and aurora's dolphin headers both define GXRenderModeObj.
extern "C" void VIWaitForRetrace(void);
extern "C" void OSPanic(const char* file, int line, const char* fmt, ...);

namespace {
XXH3_state_t* g_stream = nullptr;
uint64_t g_streamBytes = 0;

void observe(const uint8_t* data, uint32_t size, bool bigEndian) {
  const uint8_t be = bigEndian ? 1 : 0;
  XXH3_64bits_update(g_stream, &be, 1);
  XXH3_64bits_update(g_stream, data, size);
  g_streamBytes += size;
}

mpt::gx::GpuApi parse_api(const std::string& s) {
  if (s == "d3d12") return mpt::gx::GpuApi::d3d12;
  if (s == "vulkan") return mpt::gx::GpuApi::vulkan;
  if (s == "d3d11") return mpt::gx::GpuApi::d3d11;
  if (s == "dawn_null") return mpt::gx::GpuApi::dawn_null;
  return mpt::gx::GpuApi::automatic;
}

#ifdef MPT_GX_TEST_PNG
void write_png(const fs::path& path, const mpt::gx::FrameImage& f) {
  png_image img{};
  img.version = PNG_IMAGE_VERSION;
  img.width = f.width;
  img.height = f.height;
  img.format = PNG_FORMAT_RGBA;
  png_image_write_to_file(&img, path.string().c_str(), 0, f.rgba.data(), static_cast<png_int_32>(f.width * 4), nullptr);
}
#endif

// --game-thread: the root SDK thread draws the scene the runner chose, one per frame.
void (*g_draw)() = nullptr;
void game_main(void*) {
  for (;;) {
    g_draw();
    VIWaitForRetrace();
  }
}

// --fault-recovery: what the next frame leaves open when it faults.
enum class FaultIn { nothing, counted_draw, sized_draw, list_draw };
FaultIn g_fault_in = FaultIn::nothing;
alignas(32) std::array<uint8_t, 1024> g_fault_list{};

void draw_or_fault() {
  scenes().front().draw();
  if (g_fault_in == FaultIn::nothing) return;
  // State the front end sends with the draw: it must reach the renderer although the draw does not.
  GXSetCullMode(GX_CULL_BACK);
  if (g_fault_in == FaultIn::list_draw) GXBeginDisplayList(g_fault_list.data(), static_cast<u32>(g_fault_list.size()));
  GXBegin(GX_QUADS, GX_VTXFMT0, g_fault_in == FaultIn::sized_draw ? GX_AUTO : 4);
  GXPosition3f32(10.f, 10.f, -1.f);
  OSPanic("scene_runner.cpp", 1, "a fault in the middle of a draw");
}

int fault_recovery(mpt::gx::Renderer& renderer, mpt::gc::Sdk& sdk) {
  aurora::gx::fifo::g_processObserver = nullptr;  // this mode writes no stream hashes
  (void)scenes();                                 // built here, not on the game thread
  struct Frame {
    mpt::gc::StepStatus status;
    mpt::gx::FrameImage image;
    uint64_t gx;
  };
  const auto frame = [&](FaultIn in) {
    g_draw = &draw_or_fault;
    g_fault_in = in;
    renderer.begin_frame();
    mpt::InputFrame input;
    input.frame = sdk.frame();
    Frame f{};
    f.status = sdk.stepFrame(input);
    mpt::gx::finish_frame(renderer, f.status == mpt::gc::StepStatus::running, &f.image);
    f.gx = XXH3_64bits(__gx, sizeof(*__gx));
    return f;
  };
  // The picture settles first (pipelines, copies), so the frames below differ only by what happens to them.
  for (int i = 0; i < 3; ++i) {
    if (frame(FaultIn::nothing).status != mpt::gc::StepStatus::running) {
      std::fprintf(stderr, "fault recovery: %s\n", sdk.fault().c_str());
      return 5;
    }
  }
  const std::vector<std::byte> state = sdk.saveState();
  const Frame want = frame(FaultIn::nothing);
  if (state.empty() || want.status != mpt::gc::StepStatus::running) return 5;
  int failures = 0;
  const std::pair<FaultIn, const char*> kinds[] = {{FaultIn::counted_draw, "a counted draw"},
                                                   {FaultIn::sized_draw, "a draw of unknown length"},
                                                   {FaultIn::list_draw, "a draw in a display list"}};
  for (const auto& [in, name] : kinds) {
    if (!sdk.loadState(state).ok()) return 5;
    renderer.reset_for_load_state();
    const bool faulted = frame(in).status == mpt::gc::StepStatus::faulted;  // must come back from end_frame
    if (!sdk.loadState(state).ok()) return 5;
    renderer.reset_for_load_state();
    const Frame got = frame(FaultIn::nothing);
    const bool ok = faulted && got.status == mpt::gc::StepStatus::running && got.gx == want.gx &&
                    got.image.width == want.image.width && got.image.rgba == want.image.rgba;
    std::printf("fault in %s: %s, then %zu picture bytes, picture %s, GX state %s: %s\n", name,
                faulted ? "faulted" : "DID NOT FAULT", got.image.rgba.size(),
                got.image.rgba == want.image.rgba ? "the same" : "DIFFERENT", got.gx == want.gx ? "the same" : "DIFFERENT",
                ok ? "ok" : "FAIL");
    if (!ok) ++failures;
  }
  if (mpt::gx::renderer_draws() && want.image.rgba.empty()) {
    std::fprintf(stderr, "fault recovery: the renderer gave no picture to compare\n");
    ++failures;
  }
  return failures == 0 ? 0 : 1;
}

using ProbeKey = std::tuple<std::string, int, int>;
struct Rgba {
  int r, g, b, a;
};
}  // namespace

int main(int argc, char** argv) {
  mpt::gx::RendererConfig config;
  fs::path out = "gx_scenes_out";
  fs::path golden;
  int frames = 3;
  int tolerance = 8;
  bool png = false;
  bool keep_cache = false;
  bool game_thread = false;
  bool recovery = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string{}; };
    if (a == "--out") out = next();
    else if (a == "--frames") frames = std::atoi(next().c_str());
    else if (a == "--scale") config.internal_scale = static_cast<uint32_t>(std::atoi(next().c_str()));
    else if (a == "--api") config.api = parse_api(next());
    else if (a == "--png") png = true;
    else if (a == "--keep-cache") keep_cache = true;
    else if (a == "--game-thread") game_thread = true;
    else if (a == "--fault-recovery") recovery = game_thread = true;
    else if (a == "--allow-software-adapter") config.allow_software_adapter = true;
    else if (a == "--check-probes") golden = next();
    else if (a == "--tolerance") tolerance = std::atoi(next().c_str());
    else {
      std::fprintf(stderr, "unknown argument %s\n", a.c_str());
      return 2;
    }
  }
  std::error_code ec;
  fs::create_directories(out, ec);
  config.cache_dir = (out / "cache").string();
  if (!keep_cache) fs::remove_all(config.cache_dir, ec);
  fs::create_directories(config.cache_dir, ec);

  const auto run_start = std::chrono::steady_clock::now();
  arena_init();
  std::string error;
  auto renderer = mpt::gx::create_renderer(config, error);
  if (!renderer) {
    std::fprintf(stderr, "renderer: %s\n", error.c_str());
    return 3;
  }
  GXInit(nullptr, 0);
  aurora::gx::fifo::g_processObserver = observe;
  g_stream = XXH3_createState();
  std::unique_ptr<mpt::gc::Sdk> sdk;
  if (game_thread) {
    const mpt::Result r = mpt::gc::Sdk::create({}, &game_main, nullptr, sdk);
    if (!r.ok()) {
      std::fprintf(stderr, "sdk: %s\n", r.error().c_str());
      return 3;
    }
  }

  if (recovery) return fault_recovery(*renderer, *sdk);

  std::ofstream res(out / "results.txt", std::ios::binary | std::ios::trunc);
  // aurora_pinned=0 marks a run that must not be used to record golden_probes.txt (ADR 0009 section 1).
  res << "# " << renderer->description() << " scale=" << config.internal_scale << " frames=" << frames
      << " aurora_pinned=" << MPT_GX_AURORA_PINNED << "\n";
  std::map<ProbeKey, Rgba> measured;
  for (const Scene& scene : scenes()) {
    for (int f = 0; f < frames; ++f) {
      const auto frame_start = std::chrono::steady_clock::now();
      XXH3_64bits_reset(g_stream);
      g_streamBytes = 0;
      renderer->begin_frame();
      if (sdk) {
        g_draw = scene.draw;
        mpt::InputFrame input;
        input.frame = sdk->frame();
        if (sdk->stepFrame(input) != mpt::gc::StepStatus::running) {
          std::fprintf(stderr, "scene %s frame %d: %s\n", scene.name, f, sdk->fault().c_str());
          return 5;
        }
      } else {
        scene.draw();
      }
      mpt::gx::FrameImage image;
      renderer->end_frame(&image);
      if (f == 0 && keep_cache) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frame_start).count();
        std::printf("timing %s first_frame_ms=%.2f\n", scene.name, ms);
      }
      const uint64_t stream = XXH3_64bits_digest(g_stream);
      const uint64_t gx = XXH3_64bits(__gx, sizeof(*__gx));
      const uint64_t img = image.rgba.empty() ? 0 : XXH3_64bits(image.rgba.data(), image.rgba.size());
      char line[256];
      std::snprintf(line, sizeof line, "%s frame=%d gx=%016llx stream=%016llx bytes=%llu img=%016llx %ux%u\n",
                    scene.name, f, static_cast<unsigned long long>(gx), static_cast<unsigned long long>(stream),
                    static_cast<unsigned long long>(g_streamBytes), static_cast<unsigned long long>(img),
                    image.width, image.height);
      res << line;
      if (f == frames - 1 && !image.rgba.empty()) {
#ifdef MPT_GX_TEST_PNG
        if (png) write_png(out / (std::string(scene.name) + ".png"), image);
#endif
        for (const auto& [x, y] : scene.probes) {
          const uint32_t px = static_cast<uint32_t>(x) * config.internal_scale + config.internal_scale / 2;
          const uint32_t py = static_cast<uint32_t>(y) * config.internal_scale + config.internal_scale / 2;
          const uint8_t* p = &image.rgba[(static_cast<size_t>(py) * image.width + px) * 4];
          measured[{scene.name, x, y}] = {p[0], p[1], p[2], p[3]};
          res << "probe " << scene.name << " " << x << " " << y << " " << int(p[0]) << " " << int(p[1]) << " "
              << int(p[2]) << " " << int(p[3]) << "\n";
        }
      }
    }
  }
  res.close();
  if (sdk) {
    if (sdk->saveState().empty() || sdk->lastScrub().stray != 0) {
      std::fprintf(stderr, "%llu bytes were written below the game's stack\n",
                   static_cast<unsigned long long>(sdk->lastScrub().stray));
      return 5;
    }
    std::printf("game thread: nothing below the stacks\n");
  }
  if (keep_cache) {
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - run_start).count();
#ifdef MPT_GX_TEST_PNG
    const AuroraStats* st = aurora_get_stats();
    std::printf("timing total_ms=%.1f created_pipelines=%u queued_pipelines=%u\n", ms, st->createdPipelines,
                st->queuedPipelines);
#else
    std::printf("timing total_ms=%.1f\n", ms);
#endif
  }
  renderer.reset();
  (void)png;

  if (golden.empty()) {
    return 0;
  }
  // Golden probe check (G-d with a tolerance: GPU output is not bit-identical across GPUs and drivers).
  std::ifstream in(golden);
  if (!in) {
    std::fprintf(stderr, "cannot read %s\n", golden.string().c_str());
    return 4;
  }
  int failures = 0;
  int checked = 0;
  std::string text;
  while (std::getline(in, text)) {
    if (text.empty() || text[0] == '#') continue;
    std::istringstream ls(text);
    std::string tag, name;
    int x, y;
    Rgba want{};
    if (!(ls >> tag >> name >> x >> y >> want.r >> want.g >> want.b >> want.a) || tag != "probe") continue;
    const auto it = measured.find({name, x, y});
    if (it == measured.end()) {
      std::fprintf(stderr, "probe %s %d %d: not measured\n", name.c_str(), x, y);
      ++failures;
      continue;
    }
    ++checked;
    const Rgba& got = it->second;
    if (std::abs(got.r - want.r) > tolerance || std::abs(got.g - want.g) > tolerance ||
        std::abs(got.b - want.b) > tolerance || std::abs(got.a - want.a) > tolerance) {
      std::fprintf(stderr, "probe %s (%d,%d): got %d %d %d %d, want %d %d %d %d (tolerance %d)\n", name.c_str(), x, y,
                   got.r, got.g, got.b, got.a, want.r, want.g, want.b, want.a, tolerance);
      ++failures;
    }
  }
  std::printf("%d probes checked, %d failed\n", checked, failures);
  return failures == 0 && checked > 0 ? 0 : 1;
}
