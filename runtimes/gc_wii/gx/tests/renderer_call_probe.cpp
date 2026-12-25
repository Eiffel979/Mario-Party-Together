// For gx_renderer_calls_detects_*: a front-end file that calls the renderer without a review. Never linked.
#include <cstdint>

#if defined(MPT_PROBE_GFX)
namespace aurora::gfx {
void end_offscreen();
}
void probe() { aurora::gfx::end_offscreen(); }
#elif defined(MPT_PROBE_GX)
namespace aurora::gx {
void evict_tlut_object(std::uint32_t id) noexcept;
}
void probe() { aurora::gx::evict_tlut_object(1); }
#elif defined(MPT_PROBE_DAWN)
extern "C" void wgpuQueueRelease(void* queue);
void probe() { wgpuQueueRelease(nullptr); }
#endif
