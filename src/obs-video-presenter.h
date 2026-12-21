#pragma once

#include "d3d11-zero-copy.h"
#include "video-fit.h"

#include <obs.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct AVFrame;

// Unified OBS video presenter supporting:
// 1. Native zero-copy D3D11 shared texture rendering (gs_texture_open_shared +
//    keyed mutex sync) directly from FFmpeg D3D11VA decoded surfaces.
// 2. High-reliability CPU fallback (BGRA / I420 / NV12 / P010 / YUV420P10LE)
//    uploaded to a reusable dynamic gs_texture_t only when new frames arrive.
// 3. Clean disconnected placeholder frame presentation without redundant uploads.
class ObsVideoPresenter {
public:
  ObsVideoPresenter();
  ~ObsVideoPresenter();

  ObsVideoPresenter(const ObsVideoPresenter &) = delete;
  ObsVideoPresenter &operator=(const ObsVideoPresenter &) = delete;

  // Must be called once from the OBS graphics context (or inside
  // obs_enter_graphics/obs_leave_graphics) to detect whether OBS runs D3D11
  // and capture its exact GPU adapter LUID.
  void initialize_obs_graphics_info();

  bool obs_supports_d3d11_zero_copy() const { return obs_is_d3d11_.load(); }
  bool obs_adapter_luid(LUID &out) const;
  std::string obs_adapter_name() const;

  // Producer API (safe from background decode threads):
  bool submit_d3d11_avframe(const AVFrame *hw_frame,
                            std::string *error_out = nullptr);
  bool submit_cpu_avframe(const AVFrame *frame);
  bool submit_cpu_i420(const uint8_t *y, uint32_t y_stride, const uint8_t *u,
                       uint32_t u_stride, const uint8_t *v, uint32_t v_stride,
                       uint32_t width, uint32_t height, bool bt709,
                       bool full_range);
  bool submit_cpu_bgra(const uint8_t *bgra, uint32_t stride, uint32_t width,
                       uint32_t height);
  void clear();

  // Consumer API (MUST be called on the OBS graphics thread inside video_render):
  void render(gs_effect_t *effect);

  // Controls whether portrait/landscape orientation changes are aspect-fitted
  // inside a stable landscape/portrait source box or resize dynamically.
  void set_fit_mode(VideoFitMode mode) { fit_mode_.store(mode); }
  VideoFitMode fit_mode() const { return fit_mode_.load(); }

  // Destroys all OBS gs_texture_t handles. Must be called inside
  // obs_enter_graphics/obs_leave_graphics after stopping producer threads.
  void destroy_obs_resources();

  // Resets producer-side D3D11 blitter resources (e.g., on decoder recreation).
  void reset_producer();

  bool is_using_zero_copy() const { return using_zero_copy_.load(); }
  uint32_t active_width() const { return active_width_.load(); }
  uint32_t active_height() const { return active_height_.load(); }

private:
  enum class Mode {
    Empty,
    GpuZeroCopy,
    CpuBgra,
  };

  struct ImportedObsSlot {
    gs_texture_t *texture = nullptr;
    uint64_t generation = 0;
  };

  void render_gpu_zero_copy(gs_effect_t *effect);
  void render_cpu_bgra(gs_effect_t *effect);

  std::atomic<bool> obs_is_d3d11_{false};
  std::atomic<bool> has_obs_luid_{false};
  LUID obs_luid_ = {};
  mutable std::mutex info_mutex_;
  std::string obs_adapter_name_;

  D3D11SharedBlitter blitter_;

  mutable std::mutex state_mutex_;
  Mode mode_ = Mode::Empty;
  std::vector<uint8_t> cpu_bgra_;
  uint32_t cpu_width_ = 0;
  uint32_t cpu_height_ = 0;
  uint64_t cpu_seq_ = 0;

  // OBS graphics-thread owned state:
  ImportedObsSlot obs_shared_slots_[D3D11SharedBlitter::kSlotCount];
  gs_texture_t *obs_cpu_tex_ = nullptr;
  uint32_t obs_cpu_tex_w_ = 0;
  uint32_t obs_cpu_tex_h_ = 0;
  uint64_t obs_cpu_uploaded_seq_ = 0;

  std::atomic<bool> using_zero_copy_{false};
  std::atomic<VideoFitMode> fit_mode_{VideoFitMode::Native};
  std::atomic<uint32_t> active_width_{0};
  std::atomic<uint32_t> active_height_{0};
};
