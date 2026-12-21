#include "scrcpy-command.h"
#include "video-fit.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

void expect_equal(const std::vector<std::string> &actual,
                  const std::vector<std::string> &expected,
                  const char *description)
{
  if (actual == expected) {
    return;
  }

  std::cerr << description << " failed\nExpected:";
  for (const std::string &arg : expected) {
    std::cerr << " [" << arg << "]";
  }
  std::cerr << "\nActual:";
  for (const std::string &arg : actual) {
    std::cerr << " [" << arg << "]";
  }
  std::cerr << '\n';
  std::exit(1);
}

void expect(bool condition, const char *description)
{
  if (condition) {
    return;
  }
  std::cerr << description << " failed\n";
  std::exit(1);
}

} // namespace

int main()
{
  expect(parse_scrcpy_version_output(
             "scrcpy 4.1 <https://github.com/Genymobile/scrcpy>\r\n\r\n"
             "Dependencies (compiled / linked):\r\n") == "4.1",
         "scrcpy 4.1 version output is parsed");
  expect(parse_scrcpy_version_output("scrcpy 4.0\n") == "4.0",
         "scrcpy 4.0 version output is parsed");
  expect(parse_scrcpy_version_output("unexpected output").empty(),
         "invalid scrcpy version output is rejected");
  expect(is_supported_scrcpy_server_version("4.0"),
         "scrcpy 4.0 remains supported");
  expect(is_supported_scrcpy_server_version("4.1"),
         "scrcpy 4.1 is supported");
  expect(!is_supported_scrcpy_server_version("4.2"),
         "unknown future protocols are rejected");

  ScrcpySettings tcpip;
  tcpip.connection_mode = ConnectionMode::Tcpip;
  tcpip.tcpip_address = "10.160.216.99:40661";

  expect_equal(build_adb_connect_args(tcpip),
               {"connect", "10.160.216.99:40661"},
               "TCP/IP sessions connect the configured address");
  expect_equal(build_adb_selector_args(tcpip),
               {"-s", "10.160.216.99:40661"},
               "TCP/IP sessions select the configured address");

  tcpip.serial = "stale-usb-serial";
  expect_equal(build_adb_selector_args(tcpip),
               {"-s", "10.160.216.99:40661"},
               "TCP/IP address takes precedence over a stale serial");

  ScrcpySettings usb;
  usb.serial = "usb-device";
  expect_equal(build_adb_connect_args(usb), {},
               "USB sessions do not run adb connect");
  expect_equal(build_adb_selector_args(usb), {"-s", "usb-device"},
               "USB sessions select the configured serial");

  expect(merge_realtime_video_codec_options("").empty(),
         "empty codec options are passed through unchanged");
  expect(merge_realtime_video_codec_options("bitrate-mode:int=1") ==
             "bitrate-mode:int=1",
         "custom codec options are passed through unchanged");
  expect(merge_realtime_video_codec_options("i-frame-interval:float=2") ==
             "i-frame-interval:float=2",
         "explicit iframe settings are passed through unchanged");
  expect(normalize_video_codec_options("Device default (no extra options)")
             .empty(),
         "UI preset labels must not be sent as MediaFormat options");
  expect(normalize_video_codec_options("Plugin default (auto 1s keyframes)")
             .empty(),
         "legacy UI preset labels must not be sent as MediaFormat options");
  expect(normalize_audio_codec_options("None").empty(),
         "audio None label must not be sent as MediaFormat options");

  // Orientation fit mode parsing and aspect-preserving geometry tests
  expect(parse_video_fit_mode("") == VideoFitMode::FitLandscape,
         "empty orientation mode defaults to FitLandscape");
  expect(parse_video_fit_mode("fit_landscape") == VideoFitMode::FitLandscape,
         "fit_landscape parses to FitLandscape");
  expect(parse_video_fit_mode("fit_portrait") == VideoFitMode::FitPortrait,
         "fit_portrait parses to FitPortrait");
  expect(parse_video_fit_mode("native") == VideoFitMode::Native,
         "native parses to Native");

  const VideoFitRect land_in_land =
      compute_video_fit_rect(1920, 860, VideoFitMode::FitLandscape);
  expect(land_in_land.canvas_w == 1920 && land_in_land.canvas_h == 860 &&
             land_in_land.dst_x == 0 && land_in_land.dst_y == 0 &&
             land_in_land.dst_w == 1920 && land_in_land.dst_h == 860,
         "landscape frame in FitLandscape must render 1:1 edge-to-edge");

  const VideoFitRect port_in_land =
      compute_video_fit_rect(860, 1920, VideoFitMode::FitLandscape);
  expect(port_in_land.canvas_w == 1920 && port_in_land.canvas_h == 860 &&
             port_in_land.dst_y == 0 && port_in_land.dst_h == 860 &&
             port_in_land.dst_w == 385 && port_in_land.dst_x == 767,
         "portrait frame in FitLandscape must fit inside 1920x860 centered");

  const VideoFitRect land_in_port =
      compute_video_fit_rect(1920, 860, VideoFitMode::FitPortrait);
  expect(land_in_port.canvas_w == 860 && land_in_port.canvas_h == 1920 &&
             land_in_port.dst_x == 0 && land_in_port.dst_w == 860 &&
             land_in_port.dst_h == 385 && land_in_port.dst_y == 767,
         "landscape frame in FitPortrait must fit inside 860x1920 centered");

  const VideoFitRect port_native =
      compute_video_fit_rect(860, 1920, VideoFitMode::Native);
  expect(port_native.canvas_w == 860 && port_native.canvas_h == 1920 &&
             port_native.dst_x == 0 && port_native.dst_y == 0 &&
             port_native.dst_w == 860 && port_native.dst_h == 1920,
         "Native mode must preserve dynamic portrait dimensions");

  return 0;
}
