#pragma once

#include <cstdint>
#include <string>

// Production v1.0.0 settings schema version persisted in OBS source data.
constexpr int kToolkitSettingsSchemaVersion = 1;

struct StreamTelemetrySnapshot {
  std::string state = "Idle";
  std::string device_label;
  std::string video_path = "Pending";
  std::string codec;
  std::string bind_interface;
  uint32_t width = 0;
  uint32_t height = 0;
  double fps = 0.0;
  double decode_avg_ms = 0.0;
  double decode_max_ms = 0.0;
  double pts_drift_ms = 0.0;
  uint64_t frames_rendered = 0;
  uint64_t frames_suppressed = 0;
  uint64_t audio_frames = 0;
  uint32_t reconnect_count = 0;
  uint32_t decoder_reset_count = 0;
  uint32_t sps_pps_updates = 0;
  std::string last_recovery_reason;
};

// Formats a concise, single-block human-readable summary suitable for
// OBS_TEXT_INFO diagnostics fields inside source properties.
std::string format_stream_telemetry_summary(const StreamTelemetrySnapshot &t);
