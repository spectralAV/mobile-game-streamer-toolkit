#include "airplay-h264.h"

#include <algorithm>
#include <cstring>

namespace {

struct NalScanResult {
  bool has_sps = false;
  bool has_pps = false;
  bool has_idr = false;
  bool has_slice = false;
};

struct HevcNalScanResult {
  bool has_vps = false;
  bool has_sps = false;
  bool has_pps = false;
  bool has_irap = false;
  bool has_vcl = false;
};

size_t match_start_code(const uint8_t *data, size_t size, size_t pos)
{
  if (pos + 4 <= size && data[pos] == 0 && data[pos + 1] == 0 &&
      data[pos + 2] == 0 && data[pos + 3] == 1) {
    return 4;
  }
  if (pos + 3 <= size && data[pos] == 0 && data[pos + 1] == 0 &&
      data[pos + 2] == 1) {
    return 3;
  }
  return 0;
}

NalScanResult scan_h264_nal_units(const uint8_t *data, size_t size)
{
  NalScanResult result;
  if (!data || size < 4) {
    return result;
  }

  for (size_t i = 0; i + 3 < size; ++i) {
    const size_t start_code_len = match_start_code(data, size, i);
    if (start_code_len > 0) {
      const size_t nal_offset = i + start_code_len;
      if (nal_offset < size && (data[nal_offset] & 0x80u) == 0) {
        const uint8_t nal_type = data[nal_offset] & 0x1Fu;
        if (nal_type == 7) {
          result.has_sps = true;
        } else if (nal_type == 8) {
          result.has_pps = true;
        } else if (nal_type == 5) {
          result.has_idr = true;
          result.has_slice = true;
        } else if (nal_type == 1) {
          result.has_slice = true;
        }
      }
      i += start_code_len - 1;
    }
  }

  return result;
}

HevcNalScanResult scan_hevc_nal_units(const uint8_t *data, size_t size)
{
  HevcNalScanResult result;
  if (!data || size < 5) {
    return result;
  }

  for (size_t i = 0; i + 3 < size; ++i) {
    const size_t start_code_len = match_start_code(data, size, i);
    if (start_code_len > 0) {
      const size_t nal_offset = i + start_code_len;
      if (nal_offset + 1 < size) {
        const uint8_t b0 = data[nal_offset];
        const uint8_t b1 = data[nal_offset + 1];
        const bool forbidden_zero = (b0 & 0x80u) == 0;
        const uint8_t layer_id =
            static_cast<uint8_t>(((b0 & 0x01u) << 5) | (b1 >> 3));
        const uint8_t tid_plus1 = b1 & 0x07u;
        if (forbidden_zero && layer_id == 0 && tid_plus1 >= 1) {
          const uint8_t nal_type = (b0 >> 1) & 0x3Fu;
          if (nal_type == 32) {
            result.has_vps = true;
          } else if (nal_type == 33) {
            result.has_sps = true;
          } else if (nal_type == 34) {
            result.has_pps = true;
          } else if (nal_type <= 31) {
            result.has_vcl = true;
            if (nal_type >= 16 && nal_type <= 21) {
              result.has_irap = true;
            }
          }
        }
      }
      i += start_code_len - 1;
    }
  }

  return result;
}

} // namespace

bool airplay_is_valid_video_geometry(int width, int height)
{
  if (width <= 0 || height <= 0 || width > kMaxAirPlayVideoDimension ||
      height > kMaxAirPlayVideoDimension) {
    return false;
  }
  const uint64_t pixels = static_cast<uint64_t>(width) *
                          static_cast<uint64_t>(height);
  return pixels > 0 && pixels <= kMaxAirPlayPixelCount;
}

bool airplay_is_valid_audio_frame(unsigned int sample_rate,
                                 unsigned short channels,
                                 unsigned short bits_per_sample,
                                 unsigned int data_len)
{
  if (data_len == 0 || bits_per_sample != 16) {
    return false;
  }
  if (channels != 1 && channels != 2) {
    return false;
  }
  if (sample_rate < 8000 || sample_rate > 192000) {
    return false;
  }
  const unsigned int bytes_per_frame =
      static_cast<unsigned int>(channels) * (bits_per_sample / 8);
  if (!bytes_per_frame || (data_len % bytes_per_frame) != 0) {
    return false;
  }
  return true;
}

AirPlayVideoCodec airplay_detect_video_codec(const uint8_t *data, size_t size)
{
  if (!data || size < 5) {
    return AirPlayVideoCodec::Unknown;
  }

  const HevcNalScanResult hevc = scan_hevc_nal_units(data, size);
  const NalScanResult h264 = scan_h264_nal_units(data, size);

  // HEVC VPS (0x40 0x01), SPS (0x42 0x01), PPS (0x44 0x01) map to unused/invalid
  // H.264 NAL types (0, 2, 4), so VPS + SPS (or SPS + PPS) without H.264 SPS/PPS
  // is completely unambiguous.
  if ((hevc.has_vps && (hevc.has_sps || hevc.has_pps)) ||
      (hevc.has_sps && hevc.has_pps && !h264.has_sps && !h264.has_pps)) {
    return AirPlayVideoCodec::Hevc;
  }

  // H.264 SPS (type 7) + PPS (type 8) map to reserved HEVC NAL types (51, 52),
  // so H.264 parameter sets are equally unambiguous.
  if (h264.has_sps && !hevc.has_vps && !hevc.has_sps) {
    return AirPlayVideoCodec::H264;
  }

  return AirPlayVideoCodec::Unknown;
}

bool airplay_h264_contains_sps(const uint8_t *data, size_t size)
{
  return scan_h264_nal_units(data, size).has_sps;
}

bool airplay_h264_contains_pps(const uint8_t *data, size_t size)
{
  return scan_h264_nal_units(data, size).has_pps;
}

bool airplay_h264_contains_idr(const uint8_t *data, size_t size)
{
  return scan_h264_nal_units(data, size).has_idr;
}

bool airplay_is_h264_parameter_set_only(const uint8_t *data, size_t size)
{
  const NalScanResult res = scan_h264_nal_units(data, size);
  return (res.has_sps || res.has_pps) && !res.has_slice;
}

std::vector<uint8_t> airplay_extract_sps_pps(const uint8_t *data, size_t size)
{
  std::vector<uint8_t> result;
  if (!data || size < 4) {
    return result;
  }

  size_t i = 0;
  while (i + 3 < size) {
    const size_t start_code_len = match_start_code(data, size, i);
    if (start_code_len > 0) {
      const size_t nal_start = i + start_code_len;
      if (nal_start < size) {
        const uint8_t nal_type = data[nal_start] & 0x1Fu;

        // Find next start code or end of buffer
        size_t next_start = size;
        for (size_t j = nal_start; j + 3 < size; ++j) {
          if (match_start_code(data, size, j) > 0) {
            next_start = j;
            break;
          }
        }

        // True SPS (7) and PPS (8) NALUs are typically 4 to 64 bytes, never exceeding 128 bytes.
        if ((data[nal_start] & 0x80u) == 0 && (nal_type == 7 || nal_type == 8)) {
          const size_t nal_len = next_start - nal_start;
          if (nal_len > 0 && nal_len <= 128) {
            result.push_back(0);
            result.push_back(0);
            result.push_back(0);
            result.push_back(1);
            result.insert(result.end(), data + nal_start, data + next_start);
          }
        }

        i = next_start;
        continue;
      }
    }
    ++i;
  }

  // Combined SPS + PPS parameter sets never exceed 256 bytes in total
  if (result.size() > 256 || !airplay_h264_contains_sps(result.data(), result.size())) {
    result.clear();
  }

  return result;
}

std::vector<uint8_t> airplay_prepare_h264_packet(
    const uint8_t *data, size_t size, int is_key, bool config_pending,
    const std::vector<uint8_t> &cached_sps_pps)
{
  if (!data || size == 0) {
    return {};
  }

  const NalScanResult res = scan_h264_nal_units(data, size);
  const bool needs_prepend = !cached_sps_pps.empty() &&
                             (res.has_idr || is_key != 0 || config_pending) &&
                             !res.has_sps;

  if (needs_prepend) {
    std::vector<uint8_t> prepared;
    prepared.reserve(cached_sps_pps.size() + size);
    prepared.insert(prepared.end(), cached_sps_pps.begin(),
                    cached_sps_pps.end());
    prepared.insert(prepared.end(), data, data + size);
    return prepared;
  }

  return std::vector<uint8_t>(data, data + size);
}

bool airplay_hevc_contains_vps(const uint8_t *data, size_t size)
{
  return scan_hevc_nal_units(data, size).has_vps;
}

bool airplay_hevc_contains_sps(const uint8_t *data, size_t size)
{
  return scan_hevc_nal_units(data, size).has_sps;
}

bool airplay_hevc_contains_pps(const uint8_t *data, size_t size)
{
  return scan_hevc_nal_units(data, size).has_pps;
}

bool airplay_hevc_contains_irap(const uint8_t *data, size_t size)
{
  return scan_hevc_nal_units(data, size).has_irap;
}

bool airplay_is_hevc_parameter_set_only(const uint8_t *data, size_t size)
{
  const HevcNalScanResult res = scan_hevc_nal_units(data, size);
  return (res.has_vps || res.has_sps || res.has_pps) && !res.has_vcl;
}

std::vector<uint8_t> airplay_extract_hevc_param_sets(const uint8_t *data,
                                                     size_t size)
{
  std::vector<uint8_t> result;
  if (!data || size < 5) {
    return result;
  }

  size_t i = 0;
  while (i + 3 < size) {
    const size_t start_code_len = match_start_code(data, size, i);
    if (start_code_len > 0) {
      const size_t nal_start = i + start_code_len;
      if (nal_start + 1 < size) {
        size_t next_start = size;
        for (size_t j = nal_start; j + 3 < size; ++j) {
          if (match_start_code(data, size, j) > 0) {
            next_start = j;
            break;
          }
        }

        const uint8_t b0 = data[nal_start];
        const uint8_t b1 = data[nal_start + 1];
        const bool valid_hdr =
            (b0 & 0x80u) == 0 && (((b0 & 0x01u) << 5) | (b1 >> 3)) == 0 &&
            (b1 & 0x07u) >= 1;
        const uint8_t nal_type = (b0 >> 1) & 0x3Fu;
        if (valid_hdr &&
            (nal_type == 32 || nal_type == 33 || nal_type == 34)) {
          const size_t nal_len = next_start - nal_start;
          if (nal_len >= 2 && nal_len <= 512) {
            result.push_back(0);
            result.push_back(0);
            result.push_back(0);
            result.push_back(1);
            result.insert(result.end(), data + nal_start, data + next_start);
          }
        }

        i = next_start;
        continue;
      }
    }
    ++i;
  }

  if (result.size() > 1024 ||
      !airplay_hevc_contains_sps(result.data(), result.size())) {
    result.clear();
  }

  return result;
}

std::vector<uint8_t> airplay_prepare_hevc_packet(
    const uint8_t *data, size_t size, int is_key, bool config_pending,
    const std::vector<uint8_t> &cached_param_sets)
{
  if (!data || size == 0) {
    return {};
  }

  const HevcNalScanResult res = scan_hevc_nal_units(data, size);
  const bool has_full_params = res.has_vps && res.has_sps && res.has_pps;
  const bool needs_prepend = !cached_param_sets.empty() &&
                             (res.has_irap || is_key != 0 || config_pending) &&
                             !has_full_params;

  if (needs_prepend) {
    std::vector<uint8_t> prepared;
    prepared.reserve(cached_param_sets.size() + size);
    prepared.insert(prepared.end(), cached_param_sets.begin(),
                    cached_param_sets.end());
    prepared.insert(prepared.end(), data, data + size);
    return prepared;
  }

  return std::vector<uint8_t>(data, data + size);
}

bool airplay_is_video_parameter_set_only(const uint8_t *data, size_t size,
                                         AirPlayVideoCodec codec)
{
  if (codec == AirPlayVideoCodec::Hevc) {
    return airplay_is_hevc_parameter_set_only(data, size);
  }
  return airplay_is_h264_parameter_set_only(data, size);
}

bool airplay_video_contains_param_sets(const uint8_t *data, size_t size,
                                       AirPlayVideoCodec codec)
{
  if (codec == AirPlayVideoCodec::Hevc) {
    const HevcNalScanResult res = scan_hevc_nal_units(data, size);
    return res.has_vps && res.has_sps && res.has_pps;
  }
  return airplay_h264_contains_sps(data, size);
}

bool airplay_video_contains_keyframe(const uint8_t *data, size_t size,
                                     AirPlayVideoCodec codec)
{
  if (codec == AirPlayVideoCodec::Hevc) {
    return airplay_hevc_contains_irap(data, size);
  }
  return airplay_h264_contains_idr(data, size);
}

std::vector<uint8_t> airplay_extract_video_param_sets(const uint8_t *data,
                                                      size_t size,
                                                      AirPlayVideoCodec codec)
{
  if (codec == AirPlayVideoCodec::Hevc) {
    return airplay_extract_hevc_param_sets(data, size);
  }
  return airplay_extract_sps_pps(data, size);
}

std::vector<uint8_t> airplay_prepare_video_packet(
    const uint8_t *data, size_t size, int is_key, bool config_pending,
    const std::vector<uint8_t> &cached_param_sets, AirPlayVideoCodec codec)
{
  if (codec == AirPlayVideoCodec::Hevc) {
    return airplay_prepare_hevc_packet(data, size, is_key, config_pending,
                                       cached_param_sets);
  }
  return airplay_prepare_h264_packet(data, size, is_key, config_pending,
                                     cached_param_sets);
}
