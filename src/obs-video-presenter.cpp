#include "obs-video-presenter.h"

#include <graphics/graphics.h>
#include <obs-module.h>

#include <algorithm>
#include <cstring>
#include <dxgi.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixfmt.h>
}

namespace {

inline uint8_t clamp_u8(int value)
{
  return static_cast<uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
}

std::string wide_to_utf8_local(const wchar_t *wstr)
{
  if (!wstr || !wstr[0]) {
    return {};
  }
  const int len =
      WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
  if (len <= 1) {
    return {};
  }
  std::string out(static_cast<size_t>(len - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len - 1, nullptr,
                      nullptr);
  return out;
}

bool avframe_is_bt709(const AVFrame *frame)
{
  switch (frame->colorspace) {
  case AVCOL_SPC_BT470BG:
  case AVCOL_SPC_SMPTE170M:
  case AVCOL_SPC_SMPTE240M:
    return false;
  case AVCOL_SPC_BT709:
    return true;
  default:
    return frame->height >= 720;
  }
}

bool avframe_is_full_range(const AVFrame *frame)
{
  return frame->color_range == AVCOL_RANGE_JPEG ||
         frame->format == AV_PIX_FMT_YUVJ420P;
}

// Fast integer YUV -> BGRA conversion (BT.709 / BT.601, full / limited range).
void yuv_to_bgra_pixel(int y_val, int u_val, int v_val, bool bt709,
                       bool full_range, uint8_t *dst)
{
  const int d = u_val - 128;
  const int e = v_val - 128;
  int r = 0, g = 0, b = 0;

  if (full_range) {
    const int y = y_val << 8;
    if (bt709) {
      r = (y + 403 * e + 128) >> 8;
      g = (y - 48 * d - 120 * e + 128) >> 8;
      b = (y + 475 * d + 128) >> 8;
    } else {
      r = (y + 359 * e + 128) >> 8;
      g = (y - 88 * d - 183 * e + 128) >> 8;
      b = (y + 454 * d + 128) >> 8;
    }
  } else {
    const int c = std::max(0, y_val - 16) * 298;
    if (bt709) {
      r = (c + 459 * e + 128) >> 8;
      g = (c - 55 * d - 136 * e + 128) >> 8;
      b = (c + 541 * d + 128) >> 8;
    } else {
      r = (c + 409 * e + 128) >> 8;
      g = (c - 100 * d - 208 * e + 128) >> 8;
      b = (c + 516 * d + 128) >> 8;
    }
  }

  dst[0] = clamp_u8(b);
  dst[1] = clamp_u8(g);
  dst[2] = clamp_u8(r);
  dst[3] = 255;
}

} // namespace

ObsVideoPresenter::ObsVideoPresenter() = default;

ObsVideoPresenter::~ObsVideoPresenter() { reset_producer(); }

void ObsVideoPresenter::initialize_obs_graphics_info()
{
  obs_enter_graphics();
  const int dev_type = gs_get_device_type();
  if (dev_type == GS_DEVICE_DIRECT3D_11 && gs_shared_texture_available()) {
    auto *obs_dev = static_cast<ID3D11Device *>(gs_get_device_obj());
    if (obs_dev) {
      obs_is_d3d11_.store(true);
      IDXGIDevice *dxgi_dev = nullptr;
      if (SUCCEEDED(obs_dev->QueryInterface(
              __uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi_dev))) &&
          dxgi_dev) {
        IDXGIAdapter *adapter = nullptr;
        if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
          DXGI_ADAPTER_DESC desc = {};
          if (SUCCEEDED(adapter->GetDesc(&desc))) {
            std::lock_guard<std::mutex> lock(info_mutex_);
            obs_luid_ = desc.AdapterLuid;
            obs_adapter_name_ = wide_to_utf8_local(desc.Description);
            has_obs_luid_.store(true);
          }
          adapter->Release();
        }
        dxgi_dev->Release();
      }
    }
  }
  obs_leave_graphics();
}

bool ObsVideoPresenter::obs_adapter_luid(LUID &out) const
{
  if (!has_obs_luid_.load()) {
    return false;
  }
  std::lock_guard<std::mutex> lock(info_mutex_);
  out = obs_luid_;
  return true;
}

std::string ObsVideoPresenter::obs_adapter_name() const
{
  std::lock_guard<std::mutex> lock(info_mutex_);
  return obs_adapter_name_;
}

bool ObsVideoPresenter::submit_d3d11_avframe(const AVFrame *hw_frame,
                                             std::string *error_out)
{
  if (!obs_is_d3d11_.load() || !hw_frame ||
      hw_frame->format != AV_PIX_FMT_D3D11 || !hw_frame->data[0] ||
      !hw_frame->hw_frames_ctx || hw_frame->width <= 0 ||
      hw_frame->height <= 0) {
    if (error_out) {
      *error_out = "frame is not eligible for D3D11 zero-copy presentation";
    }
    return false;
  }

  auto *frames_ctx =
      reinterpret_cast<AVHWFramesContext *>(hw_frame->hw_frames_ctx->data);
  if (!frames_ctx || !frames_ctx->device_ctx ||
      !frames_ctx->device_ctx->hwctx) {
    if (error_out) {
      *error_out = "missing AVHWFramesContext D3D11 device context";
    }
    return false;
  }

  auto *d3d_ctx =
      static_cast<AVD3D11VADeviceContext *>(frames_ctx->device_ctx->hwctx);
  if (!d3d_ctx->device || !d3d_ctx->device_context) {
    if (error_out) {
      *error_out = "incomplete AVD3D11VADeviceContext";
    }
    return false;
  }

  auto *src_tex = reinterpret_cast<ID3D11Texture2D *>(hw_frame->data[0]);
  const UINT slice_idx =
      static_cast<UINT>(reinterpret_cast<intptr_t>(hw_frame->data[1]));

  if (d3d_ctx->lock) {
    d3d_ctx->lock(d3d_ctx->lock_ctx);
  }
  const bool ok = blitter_.blit_from_d3d11_surface(
      d3d_ctx->device, d3d_ctx->device_context, src_tex, slice_idx,
      static_cast<uint32_t>(hw_frame->width),
      static_cast<uint32_t>(hw_frame->height), avframe_is_bt709(hw_frame),
      avframe_is_full_range(hw_frame), error_out);
  if (d3d_ctx->unlock) {
    d3d_ctx->unlock(d3d_ctx->lock_ctx);
  }

  if (!ok) {
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    mode_ = Mode::GpuZeroCopy;
  }
  using_zero_copy_.store(true);
  active_width_.store(static_cast<uint32_t>(hw_frame->width));
  active_height_.store(static_cast<uint32_t>(hw_frame->height));
  return true;
}

bool ObsVideoPresenter::submit_cpu_i420(const uint8_t *y, uint32_t y_stride,
                                        const uint8_t *u, uint32_t u_stride,
                                        const uint8_t *v, uint32_t v_stride,
                                        uint32_t width, uint32_t height,
                                        bool bt709, bool full_range)
{
  if (!y || !u || !v || width == 0 || height == 0 || y_stride < width) {
    return false;
  }
  const uint32_t chroma_w = (width + 1) / 2;
  if (u_stride < chroma_w || v_stride < chroma_w) {
    return false;
  }

  std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4);
  for (uint32_t row = 0; row < height; ++row) {
    const uint8_t *y_row = y + static_cast<size_t>(row) * y_stride;
    const uint32_t uv_row_idx = row >> 1;
    const uint8_t *u_row = u + static_cast<size_t>(uv_row_idx) * u_stride;
    const uint8_t *v_row = v + static_cast<size_t>(uv_row_idx) * v_stride;
    uint8_t *dst_row = bgra.data() + static_cast<size_t>(row) * width * 4;
    for (uint32_t col = 0; col < width; ++col) {
      const uint32_t uv_col = col >> 1;
      yuv_to_bgra_pixel(y_row[col], u_row[uv_col], v_row[uv_col], bt709,
                        full_range, dst_row + col * 4);
    }
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cpu_bgra_ = std::move(bgra);
    cpu_width_ = width;
    cpu_height_ = height;
    ++cpu_seq_;
    mode_ = Mode::CpuBgra;
  }
  using_zero_copy_.store(false);
  active_width_.store(width);
  active_height_.store(height);
  return true;
}

bool ObsVideoPresenter::submit_cpu_avframe(const AVFrame *frame)
{
  if (!frame || frame->width <= 0 || frame->height <= 0 || !frame->data[0] ||
      frame->linesize[0] <= 0) {
    return false;
  }

  const uint32_t width = static_cast<uint32_t>(frame->width);
  const uint32_t height = static_cast<uint32_t>(frame->height);
  const bool bt709 = avframe_is_bt709(frame);
  const bool full_range = avframe_is_full_range(frame);

  if (frame->format == AV_PIX_FMT_YUV420P ||
      frame->format == AV_PIX_FMT_YUVJ420P) {
    if (!frame->data[1] || !frame->data[2] || frame->linesize[1] <= 0 ||
        frame->linesize[2] <= 0) {
      return false;
    }
    return submit_cpu_i420(frame->data[0],
                           static_cast<uint32_t>(frame->linesize[0]),
                           frame->data[1],
                           static_cast<uint32_t>(frame->linesize[1]),
                           frame->data[2],
                           static_cast<uint32_t>(frame->linesize[2]), width,
                           height, bt709, full_range);
  }

  if (frame->format == AV_PIX_FMT_NV12) {
    if (!frame->data[1] || frame->linesize[1] <= 0) {
      return false;
    }
    std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4);
    for (uint32_t row = 0; row < height; ++row) {
      const uint8_t *y_row =
          frame->data[0] + static_cast<size_t>(row) * frame->linesize[0];
      const uint8_t *uv_row =
          frame->data[1] + static_cast<size_t>(row >> 1) * frame->linesize[1];
      uint8_t *dst_row = bgra.data() + static_cast<size_t>(row) * width * 4;
      for (uint32_t col = 0; col < width; ++col) {
        const uint32_t uv_idx = (col >> 1) * 2;
        yuv_to_bgra_pixel(y_row[col], uv_row[uv_idx], uv_row[uv_idx + 1], bt709,
                          full_range, dst_row + col * 4);
      }
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      cpu_bgra_ = std::move(bgra);
      cpu_width_ = width;
      cpu_height_ = height;
      ++cpu_seq_;
      mode_ = Mode::CpuBgra;
    }
    using_zero_copy_.store(false);
    active_width_.store(width);
    active_height_.store(height);
    return true;
  }

  if (frame->format == AV_PIX_FMT_P010LE) {
    if (!frame->data[1] || frame->linesize[1] <= 0) {
      return false;
    }
    std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4);
    for (uint32_t row = 0; row < height; ++row) {
      const auto *y_row = reinterpret_cast<const uint16_t *>(
          frame->data[0] + static_cast<size_t>(row) * frame->linesize[0]);
      const auto *uv_row = reinterpret_cast<const uint16_t *>(
          frame->data[1] + static_cast<size_t>(row >> 1) * frame->linesize[1]);
      uint8_t *dst_row = bgra.data() + static_cast<size_t>(row) * width * 4;
      for (uint32_t col = 0; col < width; ++col) {
        const uint32_t uv_idx = (col >> 1) * 2;
        yuv_to_bgra_pixel(y_row[col] >> 8, uv_row[uv_idx] >> 8,
                          uv_row[uv_idx + 1] >> 8, bt709, full_range,
                          dst_row + col * 4);
      }
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      cpu_bgra_ = std::move(bgra);
      cpu_width_ = width;
      cpu_height_ = height;
      ++cpu_seq_;
      mode_ = Mode::CpuBgra;
    }
    using_zero_copy_.store(false);
    active_width_.store(width);
    active_height_.store(height);
    return true;
  }

  if (frame->format == AV_PIX_FMT_YUV420P10LE) {
    if (!frame->data[1] || !frame->data[2] || frame->linesize[1] <= 0 ||
        frame->linesize[2] <= 0) {
      return false;
    }
    std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4);
    for (uint32_t row = 0; row < height; ++row) {
      const auto *y_row = reinterpret_cast<const uint16_t *>(
          frame->data[0] + static_cast<size_t>(row) * frame->linesize[0]);
      const auto *u_row = reinterpret_cast<const uint16_t *>(
          frame->data[1] + static_cast<size_t>(row >> 1) * frame->linesize[1]);
      const auto *v_row = reinterpret_cast<const uint16_t *>(
          frame->data[2] + static_cast<size_t>(row >> 1) * frame->linesize[2]);
      uint8_t *dst_row = bgra.data() + static_cast<size_t>(row) * width * 4;
      for (uint32_t col = 0; col < width; ++col) {
        const uint32_t uv_col = col >> 1;
        yuv_to_bgra_pixel(std::min<int>(255, y_row[col] >> 2),
                          std::min<int>(255, u_row[uv_col] >> 2),
                          std::min<int>(255, v_row[uv_col] >> 2), bt709,
                          full_range, dst_row + col * 4);
      }
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      cpu_bgra_ = std::move(bgra);
      cpu_width_ = width;
      cpu_height_ = height;
      ++cpu_seq_;
      mode_ = Mode::CpuBgra;
    }
    using_zero_copy_.store(false);
    active_width_.store(width);
    active_height_.store(height);
    return true;
  }

  return false;
}

bool ObsVideoPresenter::submit_cpu_bgra(const uint8_t *bgra, uint32_t stride,
                                        uint32_t width, uint32_t height)
{
  if (!bgra || width == 0 || height == 0 || stride < width * 4) {
    return false;
  }

  std::vector<uint8_t> copy(static_cast<size_t>(width) * height * 4);
  for (uint32_t row = 0; row < height; ++row) {
    memcpy(copy.data() + static_cast<size_t>(row) * width * 4,
           bgra + static_cast<size_t>(row) * stride,
           static_cast<size_t>(width) * 4);
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cpu_bgra_ = std::move(copy);
    cpu_width_ = width;
    cpu_height_ = height;
    ++cpu_seq_;
    mode_ = Mode::CpuBgra;
  }
  using_zero_copy_.store(false);
  active_width_.store(width);
  active_height_.store(height);
  return true;
}

void ObsVideoPresenter::clear()
{
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    mode_ = Mode::Empty;
    cpu_bgra_.clear();
    cpu_width_ = 0;
    cpu_height_ = 0;
    ++cpu_seq_;
  }
  using_zero_copy_.store(false);
}

void ObsVideoPresenter::reset_producer() { blitter_.reset(); }

void ObsVideoPresenter::render_gpu_zero_copy(gs_effect_t *effect)
{
  const D3D11SharedFrameView view = blitter_.latest_frame();
  if (!view.valid || view.slot_index < 0 ||
      view.slot_index >= D3D11SharedBlitter::kSlotCount) {
    return;
  }

  ImportedObsSlot &slot = obs_shared_slots_[view.slot_index];
  if (!slot.texture || slot.generation != view.generation) {
    if (slot.texture) {
      gs_texture_destroy(slot.texture);
      slot.texture = nullptr;
      slot.generation = 0;
    }
    const uint32_t handle_u32 =
        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(view.shared_handle));
    slot.texture = gs_texture_open_shared(handle_u32);
    if (!slot.texture) {
      return;
    }
    slot.generation = view.generation;
  }

  if (gs_texture_acquire_sync(slot.texture, 0, 16) == 0) {
    const VideoFitRect rect =
        compute_video_fit_rect(view.width, view.height, fit_mode_.load());
    if (rect.dst_w > 0 && rect.dst_h > 0) {
      gs_eparam_t *image =
          effect ? gs_effect_get_param_by_name(effect, "image") : nullptr;
      if (image) {
        gs_effect_set_texture(image, slot.texture);
        if (rect.dst_x != 0 || rect.dst_y != 0) {
          gs_matrix_push();
          gs_matrix_translate3f(static_cast<float>(rect.dst_x),
                                static_cast<float>(rect.dst_y), 0.0f);
          gs_draw_sprite(slot.texture, 0, rect.dst_w, rect.dst_h);
          gs_matrix_pop();
        } else {
          gs_draw_sprite(slot.texture, 0, rect.dst_w, rect.dst_h);
        }
      } else {
        obs_source_draw(slot.texture, rect.dst_x, rect.dst_y, rect.dst_w,
                        rect.dst_h, false);
      }
    }
    gs_texture_release_sync(slot.texture, 0);
  }
}

void ObsVideoPresenter::render_cpu_bgra(gs_effect_t *effect)
{
  std::vector<uint8_t> upload_buf;
  uint32_t w = 0;
  uint32_t h = 0;
  uint64_t seq = 0;
  bool needs_upload = false;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (mode_ != Mode::CpuBgra || cpu_bgra_.empty() || cpu_width_ == 0 ||
        cpu_height_ == 0) {
      return;
    }
    w = cpu_width_;
    h = cpu_height_;
    seq = cpu_seq_;
    if (seq != obs_cpu_uploaded_seq_ || !obs_cpu_tex_ || obs_cpu_tex_w_ != w ||
        obs_cpu_tex_h_ != h) {
      upload_buf = cpu_bgra_;
      needs_upload = true;
    }
  }

  if (needs_upload) {
    if (!obs_cpu_tex_ || obs_cpu_tex_w_ != w || obs_cpu_tex_h_ != h) {
      if (obs_cpu_tex_) {
        gs_texture_destroy(obs_cpu_tex_);
        obs_cpu_tex_ = nullptr;
      }
      const uint8_t *initial = upload_buf.data();
      obs_cpu_tex_ =
          gs_texture_create(w, h, GS_BGRA, 1, &initial, GS_DYNAMIC);
      obs_cpu_tex_w_ = obs_cpu_tex_ ? w : 0;
      obs_cpu_tex_h_ = obs_cpu_tex_ ? h : 0;
    } else {
      gs_texture_set_image(obs_cpu_tex_, upload_buf.data(), w * 4, false);
    }
    obs_cpu_uploaded_seq_ = seq;
  }

  if (!obs_cpu_tex_) {
    return;
  }

  const VideoFitRect rect =
      compute_video_fit_rect(w, h, fit_mode_.load());
  if (rect.dst_w == 0 || rect.dst_h == 0) {
    return;
  }
  gs_eparam_t *image =
      effect ? gs_effect_get_param_by_name(effect, "image") : nullptr;
  if (image) {
    gs_effect_set_texture(image, obs_cpu_tex_);
    if (rect.dst_x != 0 || rect.dst_y != 0) {
      gs_matrix_push();
      gs_matrix_translate3f(static_cast<float>(rect.dst_x),
                            static_cast<float>(rect.dst_y), 0.0f);
      gs_draw_sprite(obs_cpu_tex_, 0, rect.dst_w, rect.dst_h);
      gs_matrix_pop();
    } else {
      gs_draw_sprite(obs_cpu_tex_, 0, rect.dst_w, rect.dst_h);
    }
  } else {
    obs_source_draw(obs_cpu_tex_, rect.dst_x, rect.dst_y, rect.dst_w,
                    rect.dst_h, false);
  }
}

void ObsVideoPresenter::render(gs_effect_t *effect)
{
  Mode current_mode = Mode::Empty;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    current_mode = mode_;
  }

  if (current_mode == Mode::GpuZeroCopy) {
    render_gpu_zero_copy(effect);
  } else if (current_mode == Mode::CpuBgra) {
    render_cpu_bgra(effect);
  }
}

void ObsVideoPresenter::destroy_obs_resources()
{
  obs_enter_graphics();
  for (int i = 0; i < D3D11SharedBlitter::kSlotCount; ++i) {
    if (obs_shared_slots_[i].texture) {
      gs_texture_destroy(obs_shared_slots_[i].texture);
      obs_shared_slots_[i].texture = nullptr;
      obs_shared_slots_[i].generation = 0;
    }
  }
  if (obs_cpu_tex_) {
    gs_texture_destroy(obs_cpu_tex_);
    obs_cpu_tex_ = nullptr;
    obs_cpu_tex_w_ = 0;
    obs_cpu_tex_h_ = 0;
    obs_cpu_uploaded_seq_ = 0;
  }
  obs_leave_graphics();
  reset_producer();
}
