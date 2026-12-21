#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

enum class VideoFitMode {
  Native,
  FitLandscape,
  FitPortrait,
};

struct VideoFitRect {
  uint32_t canvas_w = 0;
  uint32_t canvas_h = 0;
  int32_t dst_x = 0;
  int32_t dst_y = 0;
  uint32_t dst_w = 0;
  uint32_t dst_h = 0;
};

inline VideoFitMode parse_video_fit_mode(const std::string &mode)
{
  if (mode == "native") {
    return VideoFitMode::Native;
  }
  if (mode == "fit_portrait") {
    return VideoFitMode::FitPortrait;
  }
  return VideoFitMode::FitLandscape;
}

inline VideoFitRect compute_video_fit_rect(uint32_t frame_w, uint32_t frame_h,
                                           VideoFitMode mode)
{
  VideoFitRect out;
  if (frame_w == 0 || frame_h == 0) {
    return out;
  }

  if (mode == VideoFitMode::Native) {
    out.canvas_w = frame_w;
    out.canvas_h = frame_h;
    out.dst_w = frame_w;
    out.dst_h = frame_h;
    return out;
  }

  if (mode == VideoFitMode::FitLandscape) {
    out.canvas_w = std::max(frame_w, frame_h);
    out.canvas_h = std::min(frame_w, frame_h);
    if (frame_w >= frame_h) {
      out.dst_w = frame_w;
      out.dst_h = frame_h;
      return out;
    }
    // Portrait frame inside landscape canvas: fit height to canvas_h and center
    // horizontally with transparent pillarbox margins so nothing is cut off.
    out.dst_h = out.canvas_h;
    const double scaled_w =
        static_cast<double>(frame_w) * static_cast<double>(out.canvas_h) /
        static_cast<double>(frame_h);
    out.dst_w = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround(scaled_w)), 1u, out.canvas_w);
    out.dst_x = static_cast<int32_t>((out.canvas_w - out.dst_w) / 2);
    out.dst_y = 0;
    return out;
  }

  // VideoFitMode::FitPortrait
  out.canvas_w = std::min(frame_w, frame_h);
  out.canvas_h = std::max(frame_w, frame_h);
  if (frame_h >= frame_w) {
    out.dst_w = frame_w;
    out.dst_h = frame_h;
    return out;
  }
  // Landscape frame inside portrait canvas: fit width to canvas_w and center
  // vertically with transparent letterbox margins so nothing is cut off.
  out.dst_w = out.canvas_w;
  const double scaled_h =
      static_cast<double>(frame_h) * static_cast<double>(out.canvas_w) /
      static_cast<double>(frame_w);
  out.dst_h = std::clamp<uint32_t>(
      static_cast<uint32_t>(std::lround(scaled_h)), 1u, out.canvas_h);
  out.dst_x = 0;
  out.dst_y = static_cast<int32_t>((out.canvas_h - out.dst_h) / 2);
  return out;
}
