#include "d3d11-zero-copy.h"

#include <dxgi1_2.h>

#include <algorithm>
#include <cstdio>
#include <vector>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

namespace {

std::string wide_to_utf8(const wchar_t *wstr)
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

std::string hr_to_hex(HRESULT hr)
{
  char buf[32] = {};
  snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
  return buf;
}

template <typename T> void safe_release(T *&ptr)
{
  if (ptr) {
    ptr->Release();
    ptr = nullptr;
  }
}

bool luid_equal(const LUID &a, const LUID &b)
{
  return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

} // namespace

bool d3d11_create_hwdevice_for_luid(const LUID *target_luid, bool has_luid,
                                    bool allow_warp_fallback,
                                    AVBufferRef **hw_device_ctx_out,
                                    std::string *adapter_name_out,
                                    std::string *error_out)
{
  if (!hw_device_ctx_out) {
    return false;
  }
  *hw_device_ctx_out = nullptr;

  IDXGIAdapter1 *selected_adapter = nullptr;
  IDXGIFactory1 *factory = nullptr;
  HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void **>(&factory));
  if (SUCCEEDED(hr) && factory) {
    IDXGIAdapter1 *first_hw_adapter = nullptr;
    for (UINT idx = 0;; ++idx) {
      IDXGIAdapter1 *candidate = nullptr;
      if (factory->EnumAdapters1(idx, &candidate) == DXGI_ERROR_NOT_FOUND) {
        break;
      }
      if (!candidate) {
        break;
      }
      DXGI_ADAPTER_DESC1 desc = {};
      if (SUCCEEDED(candidate->GetDesc1(&desc))) {
        if (has_luid && target_luid && luid_equal(desc.AdapterLuid, *target_luid)) {
          selected_adapter = candidate;
          if (adapter_name_out) {
            *adapter_name_out = wide_to_utf8(desc.Description);
          }
          break;
        }
        if (!first_hw_adapter && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
          first_hw_adapter = candidate;
          first_hw_adapter->AddRef();
          if (adapter_name_out && adapter_name_out->empty()) {
            *adapter_name_out = wide_to_utf8(desc.Description);
          }
        }
      }
      candidate->Release();
    }

    if (!selected_adapter && first_hw_adapter) {
      selected_adapter = first_hw_adapter;
      first_hw_adapter = nullptr;
    } else {
      safe_release(first_hw_adapter);
    }
    safe_release(factory);
  }

  static const D3D_FEATURE_LEVEL kFeatureLevels[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0,
  };

  const UINT create_flags =
      D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  ID3D11Device *device = nullptr;
  ID3D11DeviceContext *context = nullptr;

  if (selected_adapter) {
    hr = D3D11CreateDevice(selected_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           create_flags, kFeatureLevels,
                           static_cast<UINT>(std::size(kFeatureLevels)),
                           D3D11_SDK_VERSION, &device, nullptr, &context);
    safe_release(selected_adapter);
  } else {
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                           create_flags, kFeatureLevels,
                           static_cast<UINT>(std::size(kFeatureLevels)),
                           D3D11_SDK_VERSION, &device, nullptr, &context);
  }

  if (FAILED(hr) && allow_warp_fallback) {
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, kFeatureLevels,
                           static_cast<UINT>(std::size(kFeatureLevels)),
                           D3D11_SDK_VERSION, &device, nullptr, &context);
    if (SUCCEEDED(hr) && adapter_name_out) {
      *adapter_name_out = "Microsoft Basic Render Driver (WARP)";
    }
  }

  if (FAILED(hr) || !device || !context) {
    safe_release(context);
    safe_release(device);
    if (error_out) {
      *error_out = "D3D11CreateDevice failed (" + hr_to_hex(hr) + ")";
    }
    return false;
  }

  ID3D10Multithread *mt = nullptr;
  if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D10Multithread),
                                       reinterpret_cast<void **>(&mt))) &&
      mt) {
    mt->SetMultithreadProtected(TRUE);
    mt->Release();
  }

  AVBufferRef *hw_ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
  if (!hw_ref) {
    safe_release(context);
    safe_release(device);
    if (error_out) {
      *error_out = "av_hwdevice_ctx_alloc(D3D11VA) failed";
    }
    return false;
  }

  auto *hw_ctx = reinterpret_cast<AVHWDeviceContext *>(hw_ref->data);
  auto *d3d_ctx = static_cast<AVD3D11VADeviceContext *>(hw_ctx->hwctx);
  d3d_ctx->device = device;
  d3d_ctx->device_context = context;

  const int init_ret = av_hwdevice_ctx_init(hw_ref);
  if (init_ret < 0) {
    // av_buffer_unref invokes FFmpeg's d3d11va_device_free which releases
    // d3d_ctx->device and d3d_ctx->device_context.
    av_buffer_unref(&hw_ref);
    if (error_out) {
      *error_out = "av_hwdevice_ctx_init(D3D11VA) failed (" +
                   std::to_string(init_ret) + ")";
    }
    return false;
  }

  *hw_device_ctx_out = hw_ref;
  return true;
}

D3D11SharedBlitter::D3D11SharedBlitter() = default;

D3D11SharedBlitter::~D3D11SharedBlitter() { reset(); }

void D3D11SharedBlitter::release_slot_locked(Slot &slot)
{
  safe_release(slot.output_view);
  safe_release(slot.keyed_mutex);
  safe_release(slot.texture);
  slot.shared_handle = nullptr;
  slot.width = 0;
  slot.height = 0;
  slot.generation = 0;
}

void D3D11SharedBlitter::release_device_resources_locked()
{
  for (int i = 0; i < kSlotCount; ++i) {
    release_slot_locked(slots_[i]);
  }
  safe_release(vp_);
  safe_release(vp_enum_);
  safe_release(video_context_);
  safe_release(video_device_);
  safe_release(bound_device_);
  vp_src_w_ = 0;
  vp_src_h_ = 0;
  vp_dst_w_ = 0;
  vp_dst_h_ = 0;
  vp_src_format_ = DXGI_FORMAT_UNKNOWN;
  active_slot_ = -1;
}

void D3D11SharedBlitter::reset()
{
  std::lock_guard<std::mutex> lock(mutex_);
  release_device_resources_locked();
}

bool D3D11SharedBlitter::ensure_video_processor_locked(
    ID3D11Device *device, ID3D11DeviceContext *context, uint32_t src_w,
    uint32_t src_h, uint32_t dst_w, uint32_t dst_h, DXGI_FORMAT src_format,
    std::string *error_out)
{
  if (bound_device_ != device) {
    release_device_resources_locked();
    bound_device_ = device;
    bound_device_->AddRef();

    HRESULT hr = bound_device_->QueryInterface(
        __uuidof(ID3D11VideoDevice),
        reinterpret_cast<void **>(&video_device_));
    if (FAILED(hr) || !video_device_) {
      if (error_out) {
        *error_out = "QueryInterface(ID3D11VideoDevice) failed (" +
                     hr_to_hex(hr) + ")";
      }
      release_device_resources_locked();
      return false;
    }

    hr = context->QueryInterface(__uuidof(ID3D11VideoContext),
                                 reinterpret_cast<void **>(&video_context_));
    if (FAILED(hr) || !video_context_) {
      if (error_out) {
        *error_out = "QueryInterface(ID3D11VideoContext) failed (" +
                     hr_to_hex(hr) + ")";
      }
      release_device_resources_locked();
      return false;
    }
  }

  if (vp_ && vp_enum_ && vp_src_w_ == src_w && vp_src_h_ == src_h &&
      vp_dst_w_ == dst_w && vp_dst_h_ == dst_h &&
      vp_src_format_ == src_format) {
    return true;
  }

  safe_release(vp_);
  safe_release(vp_enum_);
  for (int i = 0; i < kSlotCount; ++i) {
    safe_release(slots_[i].output_view);
  }

  D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
  desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  desc.InputWidth = src_w;
  desc.InputHeight = src_h;
  desc.OutputWidth = dst_w;
  desc.OutputHeight = dst_h;
  desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

  HRESULT hr = video_device_->CreateVideoProcessorEnumerator(&desc, &vp_enum_);
  if (FAILED(hr) || !vp_enum_) {
    if (error_out) {
      *error_out = "CreateVideoProcessorEnumerator failed (" + hr_to_hex(hr) +
                   ")";
    }
    return false;
  }

  hr = video_device_->CreateVideoProcessor(vp_enum_, 0, &vp_);
  if (FAILED(hr) || !vp_) {
    safe_release(vp_enum_);
    if (error_out) {
      *error_out = "CreateVideoProcessor failed (" + hr_to_hex(hr) + ")";
    }
    return false;
  }

  vp_src_w_ = src_w;
  vp_src_h_ = src_h;
  vp_dst_w_ = dst_w;
  vp_dst_h_ = dst_h;
  vp_src_format_ = src_format;
  return true;
}

bool D3D11SharedBlitter::ensure_slot_locked(Slot &slot, uint32_t width,
                                            uint32_t height,
                                            std::string *error_out)
{
  if (slot.texture && slot.keyed_mutex && slot.shared_handle &&
      slot.width == width && slot.height == height) {
    if (!slot.output_view) {
      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov_desc = {};
      ov_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
      ov_desc.Texture2D.MipSlice = 0;
      HRESULT hr = video_device_->CreateVideoProcessorOutputView(
          slot.texture, vp_enum_, &ov_desc, &slot.output_view);
      if (FAILED(hr) || !slot.output_view) {
        if (error_out) {
          *error_out = "CreateVideoProcessorOutputView failed (" +
                       hr_to_hex(hr) + ")";
        }
        return false;
      }
    }
    return true;
  }

  release_slot_locked(slot);

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = width;
  td.Height = height;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

  HRESULT hr = bound_device_->CreateTexture2D(&td, nullptr, &slot.texture);
  if (FAILED(hr) || !slot.texture) {
    if (error_out) {
      *error_out = "CreateTexture2D(shared BGRA) failed (" + hr_to_hex(hr) +
                   ")";
    }
    release_slot_locked(slot);
    return false;
  }

  hr = slot.texture->QueryInterface(
      __uuidof(IDXGIKeyedMutex), reinterpret_cast<void **>(&slot.keyed_mutex));
  if (FAILED(hr) || !slot.keyed_mutex) {
    if (error_out) {
      *error_out = "QueryInterface(IDXGIKeyedMutex) failed (" + hr_to_hex(hr) +
                   ")";
    }
    release_slot_locked(slot);
    return false;
  }

  IDXGIResource *dxgi_res = nullptr;
  hr = slot.texture->QueryInterface(__uuidof(IDXGIResource),
                                    reinterpret_cast<void **>(&dxgi_res));
  if (FAILED(hr) || !dxgi_res) {
    if (error_out) {
      *error_out = "QueryInterface(IDXGIResource) failed (" + hr_to_hex(hr) +
                   ")";
    }
    release_slot_locked(slot);
    return false;
  }

  hr = dxgi_res->GetSharedHandle(&slot.shared_handle);
  dxgi_res->Release();
  if (FAILED(hr) || !slot.shared_handle) {
    if (error_out) {
      *error_out = "IDXGIResource::GetSharedHandle failed (" + hr_to_hex(hr) +
                   ")";
    }
    release_slot_locked(slot);
    return false;
  }

  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov_desc = {};
  ov_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  ov_desc.Texture2D.MipSlice = 0;
  hr = video_device_->CreateVideoProcessorOutputView(slot.texture, vp_enum_,
                                                     &ov_desc,
                                                     &slot.output_view);
  if (FAILED(hr) || !slot.output_view) {
    if (error_out) {
      *error_out = "CreateVideoProcessorOutputView failed (" + hr_to_hex(hr) +
                   ")";
    }
    release_slot_locked(slot);
    return false;
  }

  slot.width = width;
  slot.height = height;
  slot.generation = next_generation_++;
  return true;
}

bool D3D11SharedBlitter::blit_from_d3d11_surface(
    ID3D11Device *device, ID3D11DeviceContext *context,
    ID3D11Texture2D *src_tex, UINT array_slice, uint32_t visible_w,
    uint32_t visible_h, bool bt709, bool full_range, std::string *error_out)
{
  if (!device || !context || !src_tex || visible_w == 0 || visible_h == 0) {
    if (error_out) {
      *error_out = "invalid D3D11 surface arguments";
    }
    return false;
  }

  D3D11_TEXTURE2D_DESC src_desc = {};
  src_tex->GetDesc(&src_desc);
  if (src_desc.Width == 0 || src_desc.Height == 0) {
    if (error_out) {
      *error_out = "source D3D11 texture has zero dimensions";
    }
    return false;
  }

  const uint32_t clamped_w = std::min(visible_w, src_desc.Width);
  const uint32_t clamped_h = std::min(visible_h, src_desc.Height);

  std::lock_guard<std::mutex> lock(mutex_);
  if (!ensure_video_processor_locked(device, context, src_desc.Width,
                                     src_desc.Height, clamped_w, clamped_h,
                                     src_desc.Format, error_out)) {
    return false;
  }

  const int back_slot = (active_slot_ == 0) ? 1 : 0;
  Slot &slot = slots_[back_slot];
  if (!ensure_slot_locked(slot, clamped_w, clamped_h, error_out)) {
    return false;
  }

  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv_desc = {};
  iv_desc.FourCC = 0;
  iv_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  iv_desc.Texture2D.MipSlice = 0;
  iv_desc.Texture2D.ArraySlice = array_slice;

  ID3D11VideoProcessorInputView *input_view = nullptr;
  HRESULT hr = video_device_->CreateVideoProcessorInputView(
      src_tex, vp_enum_, &iv_desc, &input_view);
  if (FAILED(hr) || !input_view) {
    if (error_out) {
      *error_out = "CreateVideoProcessorInputView failed (" + hr_to_hex(hr) +
                   ")";
    }
    return false;
  }

  // Acquire key 0 before writing. ReleaseSync(0) flushes GPU work so the
  // consumer OBS D3D11 device sees the fully completed BGRA frame.
  hr = slot.keyed_mutex->AcquireSync(0, 50);
  if (hr != S_OK) {
    input_view->Release();
    if (error_out) {
      *error_out = "IDXGIKeyedMutex::AcquireSync failed (" + hr_to_hex(hr) +
                   ")";
    }
    return false;
  }

  D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs = {};
  in_cs.Usage = 0;
  in_cs.RGB_Range = 0;
  in_cs.YCbCr_Matrix = bt709 ? 1 : 0;
  in_cs.YCbCr_xvYCC = 0;
  in_cs.Nominal_Range = full_range ? 2 : 1; // 2 = 0..255, 1 = 16..235
  video_context_->VideoProcessorSetStreamColorSpace(vp_, 0, &in_cs);

  D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs = {};
  out_cs.Usage = 0;
  out_cs.RGB_Range = 0; // full 0..255 RGB
  out_cs.YCbCr_Matrix = bt709 ? 1 : 0;
  out_cs.YCbCr_xvYCC = 0;
  out_cs.Nominal_Range = 2;
  video_context_->VideoProcessorSetOutputColorSpace(vp_, &out_cs);

  video_context_->VideoProcessorSetStreamFrameFormat(
      vp_, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  video_context_->VideoProcessorSetStreamAutoProcessingMode(vp_, 0, FALSE);

  RECT src_rect = {0, 0, static_cast<LONG>(clamped_w),
                   static_cast<LONG>(clamped_h)};
  RECT dst_rect = {0, 0, static_cast<LONG>(clamped_w),
                   static_cast<LONG>(clamped_h)};
  video_context_->VideoProcessorSetStreamSourceRect(vp_, 0, TRUE, &src_rect);
  video_context_->VideoProcessorSetStreamDestRect(vp_, 0, TRUE, &dst_rect);
  video_context_->VideoProcessorSetOutputTargetRect(vp_, TRUE, &dst_rect);

  D3D11_VIDEO_PROCESSOR_STREAM stream = {};
  stream.Enable = TRUE;
  stream.pInputSurface = input_view;

  hr = video_context_->VideoProcessorBlt(vp_, slot.output_view, 0, 1, &stream);
  slot.keyed_mutex->ReleaseSync(0);
  input_view->Release();

  if (FAILED(hr)) {
    if (error_out) {
      *error_out = "VideoProcessorBlt failed (" + hr_to_hex(hr) + ")";
    }
    return false;
  }

  active_slot_ = back_slot;
  ++frame_seq_;
  return true;
}

D3D11SharedFrameView D3D11SharedBlitter::latest_frame() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  D3D11SharedFrameView view;
  if (active_slot_ < 0 || active_slot_ >= kSlotCount) {
    return view;
  }
  const Slot &slot = slots_[active_slot_];
  if (!slot.shared_handle || slot.width == 0 || slot.height == 0) {
    return view;
  }
  view.slot_index = active_slot_;
  view.shared_handle = slot.shared_handle;
  view.width = slot.width;
  view.height = slot.height;
  view.generation = slot.generation;
  view.frame_seq = frame_seq_;
  view.valid = true;
  return view;
}
