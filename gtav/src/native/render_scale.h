// gtav - native renderer: the internal resolution (--gtav_native_render_scale), shared by the
// backend and the settings menu.
//
// The game draws its frame into 1280x720 targets. The full-width single-sampled ones (G-buffer,
// lighting, post-processing, front buffer) are created at this multiple of their size instead, and
// the translated shaders get 1 / scale as a specialization constant so that their vPos stays in
// guest pixels. Below 1 it saves GPU time (phones run 0.75); above 1 the game renders at a higher
// resolution than the console did (1.5 = 1920x1080, 2 = 2560x1440, 3 = 3840x2160). The cvar is
// live: the backend switches at the start of the next frame.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace gtav::native {

// Targets are up to 4096 rows tall (backend.cpp kMaxTargetRows): 3x keeps them inside the 16384
// texels desktop GPUs allow. Phones stop at 1x: they are GPU-bound below it already, and the larger
// targets cost memory that iOS stops apps for.
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
inline constexpr double kMinRenderScale = 0.5, kMaxRenderScale = 1.0;
#else
inline constexpr double kMinRenderScale = 0.5, kMaxRenderScale = 3.0;
#endif

// Size of the guest's full-width targets (pitch 1280; at least 720 rows).
inline constexpr uint32_t kFullWidth = 1280, kFullHeight = 720;

// The scale in effect for a requested one: clamped and rounded to 1/1000, so that a value from the
// menu, the settings file or the command line compares equal to the one the backend uses.
inline float ClampRenderScale(double scale) {
  if (!std::isfinite(scale)) return 1.0f;
  scale = std::clamp(scale, kMinRenderScale, kMaxRenderScale);
  return float(std::round(scale * 1000.0) / 1000.0);
}

// Host size of `guest` pixels at `scale` (rounded, so neighbouring rects stay adjacent).
inline uint32_t ScaledSize(uint32_t guest, float scale) {
  return scale == 1.0f ? guest : std::max(1u, uint32_t(std::lround(guest * scale)));
}

}  // namespace gtav::native
