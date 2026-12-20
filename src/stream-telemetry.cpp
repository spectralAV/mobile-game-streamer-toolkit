#include "stream-telemetry.h"

#include <iomanip>
#include <sstream>

std::string format_stream_telemetry_summary(const StreamTelemetrySnapshot &t)
{
  std::ostringstream out;
  out << t.state;
  if (!t.device_label.empty()) {
    out << " [" << t.device_label << "]";
  }
  if (!t.bind_interface.empty()) {
    out << " | Interface: " << t.bind_interface;
  }
  if (t.width > 0 && t.height > 0) {
    out << " | " << t.width << "x" << t.height;
  }
  if (!t.codec.empty()) {
    out << " (" << t.codec << ")";
  }
  if (!t.video_path.empty()) {
    out << " | Path: " << t.video_path;
  }
  if (t.fps > 0.05) {
    out << " | " << std::fixed << std::setprecision(1) << t.fps << " fps";
  }
  if (t.decode_avg_ms > 0.001) {
    out << " | Decode: " << std::fixed << std::setprecision(2)
        << t.decode_avg_ms << " ms";
    if (t.decode_max_ms > 0.001) {
      out << " (max " << std::fixed << std::setprecision(2) << t.decode_max_ms
          << " ms)";
    }
  }
  if (t.frames_rendered > 0) {
    out << " | Frames: " << t.frames_rendered;
    if (t.frames_suppressed > 0) {
      out << " (suppressed: " << t.frames_suppressed << ")";
    }
  }
  if (t.reconnect_count > 0 || t.decoder_reset_count > 0) {
    out << " | Recoveries: " << t.reconnect_count << " reconnects, "
        << t.decoder_reset_count << " decoder resets";
  }
  if (!t.last_recovery_reason.empty()) {
    out << " | Last recovery: " << t.last_recovery_reason;
  }
  return out.str();
}
