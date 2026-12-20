#include "d3d11-zero-copy.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <d3d11.h>
#include <dxgi.h>

extern "C" {
#include <libavutil/buffer.h>
}

namespace {

bool require(bool cond, const char *message) {
  if (!cond) {
    std::cerr << "FAIL: " << message << "\n";
    return false;
  }
  return true;
}

ID3D11Texture2D *create_nv12_texture(ID3D11Device *device, uint32_t tex_w,
                                     uint32_t tex_h, uint8_t y_val,
                                     uint8_t u_val, uint8_t v_val) {
  std::vector<uint8_t> data(static_cast<size_t>(tex_w) * tex_h * 3 / 2, 0);
  std::memset(data.data(), y_val, static_cast<size_t>(tex_w) * tex_h);
  uint8_t *uv = data.data() + static_cast<size_t>(tex_w) * tex_h;
  for (size_t i = 0; i < static_cast<size_t>(tex_w) * tex_h / 2; i += 2) {
    uv[i] = u_val;
    uv[i + 1] = v_val;
  }

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = tex_w;
  desc.Height = tex_h;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_NV12;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_DECODER;

  D3D11_SUBRESOURCE_DATA init = {};
  init.pSysMem = data.data();
  init.SysMemPitch = tex_w;

  ID3D11Texture2D *tex = nullptr;
  HRESULT hr = device->CreateTexture2D(&desc, &init, &tex);
  if (FAILED(hr)) {
    // Some software adapters disallow D3D11_BIND_DECODER with initial data.
    desc.BindFlags = 0;
    hr = device->CreateTexture2D(&desc, &init, &tex);
    if (FAILED(hr)) {
      return nullptr;
    }
  }
  return tex;
}

bool read_center_pixel_from_shared_handle(ID3D11Device *consumer_device,
                                          ID3D11DeviceContext *consumer_ctx,
                                          HANDLE shared_handle,
                                          uint32_t expected_w,
                                          uint32_t expected_h, uint8_t &out_b,
                                          uint8_t &out_g, uint8_t &out_r,
                                          uint8_t &out_a) {
  ID3D11Texture2D *opened = nullptr;
  HRESULT hr = consumer_device->OpenSharedResource(
      shared_handle, __uuidof(ID3D11Texture2D),
      reinterpret_cast<void **>(&opened));
  if (FAILED(hr) || !opened) {
    std::cerr << "OpenSharedResource failed hr=0x" << std::hex << hr << "\n";
    return false;
  }

  D3D11_TEXTURE2D_DESC opened_desc = {};
  opened->GetDesc(&opened_desc);
  if (opened_desc.Width != expected_w || opened_desc.Height != expected_h ||
      opened_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
    opened->Release();
    return false;
  }

  IDXGIKeyedMutex *km = nullptr;
  hr = opened->QueryInterface(__uuidof(IDXGIKeyedMutex),
                              reinterpret_cast<void **>(&km));
  if (FAILED(hr) || !km) {
    opened->Release();
    return false;
  }

  hr = km->AcquireSync(0, 2000);
  if (FAILED(hr)) {
    km->Release();
    opened->Release();
    return false;
  }

  D3D11_TEXTURE2D_DESC staging_desc = opened_desc;
  staging_desc.Usage = D3D11_USAGE_STAGING;
  staging_desc.BindFlags = 0;
  staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  staging_desc.MiscFlags = 0;

  ID3D11Texture2D *staging = nullptr;
  hr = consumer_device->CreateTexture2D(&staging_desc, nullptr, &staging);
  if (FAILED(hr) || !staging) {
    km->ReleaseSync(0);
    km->Release();
    opened->Release();
    return false;
  }

  consumer_ctx->CopyResource(staging, opened);
  km->ReleaseSync(0);
  km->Release();
  opened->Release();

  D3D11_MAPPED_SUBRESOURCE mapped = {};
  hr = consumer_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
  if (FAILED(hr) || !mapped.pData) {
    staging->Release();
    return false;
  }

  const uint32_t cx = expected_w / 2;
  const uint32_t cy = expected_h / 2;
  const uint8_t *row = static_cast<const uint8_t *>(mapped.pData) +
                       static_cast<size_t>(cy) * mapped.RowPitch;
  out_b = row[cx * 4 + 0];
  out_g = row[cx * 4 + 1];
  out_r = row[cx * 4 + 2];
  out_a = row[cx * 4 + 3];

  consumer_ctx->Unmap(staging, 0);
  staging->Release();
  return true;
}

bool create_test_d3d11_device(D3D_DRIVER_TYPE driver_type,
                              ID3D11Device **dev_out,
                              ID3D11DeviceContext **ctx_out) {
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,
                                      D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL achieved = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(
      nullptr, driver_type, nullptr,
      D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
      levels, 2, D3D11_SDK_VERSION, dev_out, &achieved, ctx_out);
  if (FAILED(hr)) {
    hr = D3D11CreateDevice(nullptr, driver_type, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                           D3D11_SDK_VERSION, dev_out, &achieved, ctx_out);
  }
  return SUCCEEDED(hr) && *dev_out && *ctx_out;
}

} // namespace

int main() {
  // 1. Validate null/defensive handling on D3D11SharedBlitter
  D3D11SharedBlitter blitter;
  std::string err;
  if (!require(!blitter.blit_from_d3d11_surface(nullptr, nullptr, nullptr, 0,
                                                320, 180, true, false, &err),
               "null arguments must fail cleanly")) {
    return 1;
  }
  if (!require(!blitter.latest_frame().valid,
               "latest_frame must start invalid")) {
    return 1;
  }

  // 2. Create independent producer & consumer D3D11 devices (mirroring FFmpeg
  // decoder device + OBS graphics device) and probe ID3D11VideoDevice support.
  ID3D11Device *producer_dev = nullptr;
  ID3D11DeviceContext *producer_ctx = nullptr;
  D3D_DRIVER_TYPE active_driver = D3D_DRIVER_TYPE_HARDWARE;
  if (!create_test_d3d11_device(D3D_DRIVER_TYPE_HARDWARE, &producer_dev,
                                &producer_ctx)) {
    active_driver = D3D_DRIVER_TYPE_WARP;
    if (!require(create_test_d3d11_device(D3D_DRIVER_TYPE_WARP, &producer_dev,
                                          &producer_ctx),
                 "must create at least WARP D3D11 device")) {
      return 1;
    }
  }

  ID3D11Device *consumer_dev = nullptr;
  ID3D11DeviceContext *consumer_ctx = nullptr;
  if (!require(create_test_d3d11_device(active_driver, &consumer_dev,
                                        &consumer_ctx),
               "must create second independent consumer D3D11 device")) {
    producer_ctx->Release();
    producer_dev->Release();
    return 1;
  }

  // Check if this adapter actually supports hardware D3D11VA video decode /
  // processing (headless Azure / GitHub Actions runners with Microsoft Basic
  // Render Driver either lack ID3D11VideoDevice or expose 0 decoder profiles).
  ID3D11VideoDevice *video_dev = nullptr;
  UINT decoder_profile_count = 0;
  if (SUCCEEDED(producer_dev->QueryInterface(
          __uuidof(ID3D11VideoDevice), reinterpret_cast<void **>(&video_dev))) &&
      video_dev != nullptr) {
    decoder_profile_count = video_dev->GetVideoDecoderProfileCount();
    video_dev->Release();
  }
  const bool has_video_dev = decoder_profile_count > 0;

  // 3. Validate FFmpeg D3D11VA hardware device creation (required when
  // ID3D11VideoDevice is present; verify clean graceful failure when absent).
  AVBufferRef *hw_ctx = nullptr;
  std::string adapter_name;
  std::string hw_err;
  const bool created_hw = d3d11_create_hwdevice_for_luid(
      nullptr, false, true, &hw_ctx, &adapter_name, &hw_err);
  if (has_video_dev) {
    if (!require(created_hw && hw_ctx != nullptr,
                 "d3d11_create_hwdevice_for_luid must succeed when "
                 "ID3D11VideoDevice is available")) {
      std::cerr << "d3d11_create_hwdevice_for_luid error: " << hw_err << "\n";
      consumer_ctx->Release();
      consumer_dev->Release();
      producer_ctx->Release();
      producer_dev->Release();
      return 1;
    }
    std::cout << "Created FFmpeg D3D11VA device on adapter: "
              << (adapter_name.empty() ? "(default)" : adapter_name) << "\n";
    av_buffer_unref(&hw_ctx);
  } else {
    if (created_hw && hw_ctx != nullptr) {
      std::cout << "Created FFmpeg D3D11VA device on headless adapter: "
                << (adapter_name.empty() ? "(default)" : adapter_name) << "\n";
      av_buffer_unref(&hw_ctx);
    } else {
      if (!require(hw_ctx == nullptr && !hw_err.empty(),
                   "failed D3D11VA creation must leave hw_ctx null and report "
                   "error cleanly")) {
        consumer_ctx->Release();
        consumer_dev->Release();
        producer_ctx->Release();
        producer_dev->Release();
        return 1;
      }
      std::cout << "Headless runner without ID3D11VideoDevice (" << hw_err
                << "); verified clean D3D11VA CPU fallback path.\n";
    }
    blitter.reset();
    consumer_ctx->Release();
    consumer_dev->Release();
    producer_ctx->Release();
    producer_dev->Release();
    return 0;
  }

  // 4. Blit BT.709 limited-range green NV12 (padded 320x192 -> visible 320x180)
  // BT.709 limited green: Y=173, U=42, V=26 -> approx RGB (0, 255, 0)
  ID3D11Texture2D *green_nv12 =
      create_nv12_texture(producer_dev, 320, 192, 173, 42, 26);
  if (!green_nv12) {
    std::cout << "NV12 texture creation unsupported on this adapter; skipping "
                 "GPU blit test.\n";
    consumer_ctx->Release();
    consumer_dev->Release();
    producer_ctx->Release();
    producer_dev->Release();
    return 0;
  }

  err.clear();
  if (!blitter.blit_from_d3d11_surface(producer_dev, producer_ctx, green_nv12,
                                       0, 320, 180, true, false, &err)) {
    green_nv12->Release();
    if (active_driver == D3D_DRIVER_TYPE_WARP) {
      std::cout << "WARP adapter does not support NV12 VideoProcessorBlt ("
                << err << "); graceful fallback confirmed.\n";
      consumer_ctx->Release();
      consumer_dev->Release();
      producer_ctx->Release();
      producer_dev->Release();
      return 0;
    }
    std::cerr << "FAIL: Hardware D3D11SharedBlitter blit failed: " << err
              << "\n";
    consumer_ctx->Release();
    consumer_dev->Release();
    producer_ctx->Release();
    producer_dev->Release();
    return 1;
  }
  green_nv12->Release();

  const D3D11SharedFrameView view1 = blitter.latest_frame();
  if (!require(view1.valid && view1.width == 320 && view1.height == 180 &&
                   view1.shared_handle != nullptr && view1.frame_seq == 1,
               "first blitted shared frame metadata must match 320x180")) {
    return 1;
  }

  uint8_t b = 0, g = 0, r = 0, a = 0;
  if (!require(read_center_pixel_from_shared_handle(
                   consumer_dev, consumer_ctx, view1.shared_handle, 320, 180, b,
                   g, r, a),
               "consumer D3D11 device must open and read shared keyed-mutex "
               "texture")) {
    return 1;
  }
  std::cout << "Cross-device zero-copy green pixel: R=" << int(r)
            << " G=" << int(g) << " B=" << int(b) << " A=" << int(a) << "\n";
  if (!require(g > 200 && r < 45 && b < 45 && a == 255,
               "BT.709 green NV12 -> BGRA pixel color out of tolerance")) {
    return 1;
  }

  // 5. Second frame (BT.709 red: Y=63, U=102, V=240) verifies double-buffering
  // slot flip
  ID3D11Texture2D *red_nv12 =
      create_nv12_texture(producer_dev, 320, 192, 63, 102, 240);
  if (!require(red_nv12 != nullptr, "red NV12 texture creation")) {
    return 1;
  }
  if (!require(blitter.blit_from_d3d11_surface(producer_dev, producer_ctx,
                                               red_nv12, 0, 320, 180, true,
                                               false, &err),
               "second blit must succeed")) {
    red_nv12->Release();
    return 1;
  }
  red_nv12->Release();

  const D3D11SharedFrameView view2 = blitter.latest_frame();
  if (!require(view2.valid && view2.frame_seq == 2 &&
                   view2.slot_index != view1.slot_index,
               "double-buffered blitter must alternate slot indices")) {
    return 1;
  }
  if (!require(read_center_pixel_from_shared_handle(
                   consumer_dev, consumer_ctx, view2.shared_handle, 320, 180, b,
                   g, r, a),
               "consumer read of second slot")) {
    return 1;
  }
  std::cout << "Cross-device zero-copy red pixel: R=" << int(r)
            << " G=" << int(g) << " B=" << int(b) << " A=" << int(a) << "\n";
  if (!require(r > 200 && g < 45 && b < 45 && a == 255,
               "BT.709 red NV12 -> BGRA pixel color out of tolerance")) {
    return 1;
  }

  // 6. Orientation change / resize test (320x180 -> 240x320 portrait)
  ID3D11Texture2D *portrait_nv12 =
      create_nv12_texture(producer_dev, 240, 320, 128, 128, 128);
  if (!require(portrait_nv12 != nullptr, "portrait NV12 texture creation")) {
    return 1;
  }
  if (!require(blitter.blit_from_d3d11_surface(producer_dev, producer_ctx,
                                               portrait_nv12, 0, 240, 320,
                                               false, false, &err),
               "portrait resize blit must succeed")) {
    portrait_nv12->Release();
    return 1;
  }
  portrait_nv12->Release();

  const D3D11SharedFrameView view3 = blitter.latest_frame();
  if (!require(view3.valid && view3.width == 240 && view3.height == 320 &&
                   view3.generation > view2.generation,
               "resize must reallocate shared texture and increment generation")) {
    return 1;
  }
  if (!require(read_center_pixel_from_shared_handle(
                   consumer_dev, consumer_ctx, view3.shared_handle, 240, 320, b,
                   g, r, a),
               "consumer read of rotated portrait shared texture")) {
    return 1;
  }

  // 7. Reset invalidates published slots cleanly
  blitter.reset();
  if (!require(!blitter.latest_frame().valid,
               "reset must invalidate latest_frame")) {
    return 1;
  }

  consumer_ctx->Release();
  consumer_dev->Release();
  producer_ctx->Release();
  producer_dev->Release();
  std::cout << "PASS: D3D11 zero-copy cross-device keyed-mutex GPU pipeline "
               "verified.\n";
  return 0;
}
