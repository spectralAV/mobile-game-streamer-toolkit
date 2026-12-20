#pragma once

#include <cstdint>
#include <mutex>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <d3d11.h>
#include <windows.h>

struct AVBufferRef;

struct D3D11SharedFrameView {
  int slot_index = -1;
  HANDLE shared_handle = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  uint64_t generation = 0;
  uint64_t frame_seq = 0;
  bool valid = false;
};

// Creates an FFmpeg AV_HWDEVICE_TYPE_D3D11VA hardware device context on the
// DXGI adapter matching target_luid (when has_luid is true), or the default
// adapter (with optional WARP software fallback for headless test runners).
bool d3d11_create_hwdevice_for_luid(const LUID *target_luid, bool has_luid,
                                    bool allow_warp_fallback,
                                    AVBufferRef **hw_device_ctx_out,
                                    std::string *adapter_name_out = nullptr,
                                    std::string *error_out = nullptr);

// Pure D3D11 double-buffered zero-copy GPU blitter:
// Converts decoded D3D11VA NV12/P010 surfaces on the GPU via ID3D11VideoProcessor
// directly into DXGI keyed-mutex shared BGRA textures ready for cross-device
// import into OBS via gs_texture_open_shared() with zero CPU/PCIe roundtrips.
class D3D11SharedBlitter {
public:
  static constexpr int kSlotCount = 2;

  D3D11SharedBlitter();
  ~D3D11SharedBlitter();

  D3D11SharedBlitter(const D3D11SharedBlitter &) = delete;
  D3D11SharedBlitter &operator=(const D3D11SharedBlitter &) = delete;

  // Blits (src_tex, array_slice) visible region [0..visible_w, 0..visible_h]
  // to the back shared BGRA texture using ID3D11VideoProcessor on the producer
  // D3D11 device, then atomically publishes the completed slot.
  bool blit_from_d3d11_surface(ID3D11Device *device,
                               ID3D11DeviceContext *context,
                               ID3D11Texture2D *src_tex, UINT array_slice,
                               uint32_t visible_w, uint32_t visible_h,
                               bool bt709, bool full_range,
                               std::string *error_out = nullptr);

  // Thread-safe snapshot of the most recently completed shared texture slot.
  D3D11SharedFrameView latest_frame() const;

  // Releases producer-side COM resources and invalidates published slots.
  void reset();

private:
  struct Slot {
    ID3D11Texture2D *texture = nullptr;
    IDXGIKeyedMutex *keyed_mutex = nullptr;
    ID3D11VideoProcessorOutputView *output_view = nullptr;
    HANDLE shared_handle = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t generation = 0;
  };

  void release_device_resources_locked();
  void release_slot_locked(Slot &slot);
  bool ensure_video_processor_locked(ID3D11Device *device,
                                     ID3D11DeviceContext *context,
                                     uint32_t src_w, uint32_t src_h,
                                     uint32_t dst_w, uint32_t dst_h,
                                     DXGI_FORMAT src_format,
                                     std::string *error_out);
  bool ensure_slot_locked(Slot &slot, uint32_t width, uint32_t height,
                          std::string *error_out);

  mutable std::mutex mutex_;
  ID3D11Device *bound_device_ = nullptr;
  ID3D11VideoDevice *video_device_ = nullptr;
  ID3D11VideoContext *video_context_ = nullptr;
  ID3D11VideoProcessorEnumerator *vp_enum_ = nullptr;
  ID3D11VideoProcessor *vp_ = nullptr;
  uint32_t vp_src_w_ = 0;
  uint32_t vp_src_h_ = 0;
  uint32_t vp_dst_w_ = 0;
  uint32_t vp_dst_h_ = 0;
  DXGI_FORMAT vp_src_format_ = DXGI_FORMAT_UNKNOWN;

  Slot slots_[kSlotCount];
  int active_slot_ = -1;
  uint64_t next_generation_ = 1;
  uint64_t frame_seq_ = 0;
};
