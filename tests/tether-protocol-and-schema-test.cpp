#include "iphone-tether.h"
#include "stream-telemetry.h"

#include <iostream>
#include <string>

namespace {

bool require(bool cond, const char *msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    return false;
  }
  return true;
}

} // namespace

int main() {
  // 1. Apple USB VID/PID classification tests
  uint16_t pid = 0;
  bool is_ipad = false;
  std::string short_serial;

  if (!require(ClassifyAppleUsbInstanceId(
                   "USB\\VID_05AC&PID_12A8\\00008110-001A2B3C4D5E6F7A", pid,
                   is_ipad, short_serial) &&
                   pid == 0x12A8 && !is_ipad && !short_serial.empty(),
               "PID_12A8 must classify as iPhone with serial") ||
      !require(ClassifyAppleUsbInstanceId(
                   "USB\\VID_05AC&PID_12AB\\00008103-0011223344556677", pid,
                   is_ipad, short_serial) &&
                   pid == 0x12AB && is_ipad && !short_serial.empty(),
               "PID_12AB must classify as iPad with serial") ||
      !require(ClassifyAppleUsbInstanceId("USB\\VID_05AC&PID_12A0\\ABC1234567",
                                          pid, is_ipad, short_serial) &&
                   pid == 0x12A0 && !is_ipad,
               "PID_12A0 must classify as iPhone") ||
      !require(!ClassifyAppleUsbInstanceId("USB\\VID_046D&PID_C52B\\LOGITECH",
                                           pid, is_ipad, short_serial),
               "non-Apple VID must be rejected")) {
    return 1;
  }

  // 1b. Apple CDC-NCM config index selection regression tests
  if (!require(SelectAppleNcmConfigIndex(4, {2, 3}) == 4,
               "stock 4-config iPhone with CDC-NCM at index 2/3 must keep kNcmIndex=4") ||
      !require(SelectAppleNcmConfigIndex(4, {}) == 4,
               "stock 4-config device with no NCM must select kNcmIndex=4") ||
      !require(SelectAppleNcmConfigIndex(5, {2, 4}) == 4,
               "5-config device must pick index 4 (not stock index 2)") ||
      !require(SelectAppleNcmConfigIndex(6, {2, 5}) == 5,
               "6-config device with NCM at index 5 must select index 5")) {
    return 1;
  }

  // 1c. Driver Software Key path validation for session-only usbccgp CDC Union Enumerator
  if (!require(BuildDriverSoftwareClassKeyPath(
                   L"{88bae032-5a81-49f0-bc3d-a4ff138216d6}\\0000") ==
                   L"SYSTEM\\CurrentControlSet\\Control\\Class\\{88bae032-5a81-49f0-bc3d-a4ff138216d6}\\0000",
               "valid Apple composite Driver value must resolve under Control\\Class") ||
      !require(BuildDriverSoftwareClassKeyPath(L"").empty(),
               "empty Driver value must be rejected") ||
      !require(BuildDriverSoftwareClassKeyPath(
                   L"{88bae032-5a81-49f0-bc3d-a4ff138216d6}\\..\\0000")
                   .empty(),
               "path traversal in Driver value must be rejected") ||
      !require(BuildDriverSoftwareClassKeyPath(
                   L"{88bae032-5a81-49f0-bc3d-a4ff138216d6}\\0000\\extra")
                   .empty(),
               "extra nested path in Driver value must be rejected") ||
      !require(BuildDriverSoftwareClassKeyPath(L"invalid-guid\\0000").empty(),
               "malformed GUID in Driver value must be rejected") ||
      !require(BuildDriverSoftwareClassKeyPath(
                   L"{88bae032-5a81-49f0-bc3d-a4ff138216d6}\\abcd")
                   .empty(),
               "non-numeric instance suffix in Driver value must be rejected")) {
    return 1;
  }

  // 1d. Apple CDC-NCM adapter priority scoring (MI_04 Reverse Tethering beats MI_02 Hotspot)
  const int score_mi04_up =
      ComputeAppleNcmAdapterScore(true, true, true, true, 1);
  const int score_mi02_usbncm_up =
      ComputeAppleNcmAdapterScore(true, true, true, false, 9);
  const int score_mi02_netaapl_up =
      ComputeAppleNcmAdapterScore(true, true, false, false, 9);
  const int score_mi04_down =
      ComputeAppleNcmAdapterScore(true, false, true, true, 1);
  const int score_wrong_pid_up =
      ComputeAppleNcmAdapterScore(false, true, true, true, 9);
  if (!require(score_mi04_up > score_mi02_usbncm_up,
               "MI_04 Reverse Tethering must outrank MI_02 UsbNcm") ||
      !require(score_mi02_usbncm_up > score_mi02_netaapl_up,
               "UsbNcm must outrank Netaapl") ||
      !require(score_mi02_netaapl_up > score_mi04_down,
               "Up adapter must outrank Down adapter on same PID") ||
      !require(score_mi04_down > score_wrong_pid_up,
               "matching PID must outrank non-matching PID")) {
    return 1;
  }

  // 1e. usbmuxd ListDevices XML parsing for AMDS preflight readiness (prevents WPD/PTP trust prompt race)
  const std::string usbmux_xml =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<plist version=\"1.0\"><dict><key>DeviceList</key><array>"
      "<dict><key>DeviceID</key><integer>2</integer><key>MessageType</key><string>Attached</string>"
      "<key>Properties</key><dict><key>ConnectionType</key><string>Network</string>"
      "<key>SerialNumber</key><string>00008103-0011223344556677</string></dict></dict>"
      "<dict><key>DeviceID</key><integer>1</integer><key>MessageType</key><string>Attached</string>"
      "<key>Properties</key><dict><key>ConnectionType</key><string>USB</string>"
      "<key>DeviceID</key><integer>1</integer><key>ProductID</key><integer>4776</integer>"
      "<key>SerialNumber</key><string>00008110-001415583A68401E</string></dict></dict>"
      "</array></dict></plist>";
  if (!require(UsbmuxListDevicesContainsSerial(
                   usbmux_xml, "USB\\VID_05AC&PID_12A8\\00008110001415583A68401E"),
               "hyphen-normalized USB serial must match usbmuxd ListDevices") ||
      !require(UsbmuxListDevicesContainsSerial(usbmux_xml, ""),
               "empty target must match any USB-attached usbmuxd device") ||
      !require(!UsbmuxListDevicesContainsSerial(
                   usbmux_xml, "USB\\VID_05AC&PID_12AB\\000081030011223344556677"),
               "Network-only Wi-Fi device must not satisfy USB preflight check") ||
      !require(!UsbmuxListDevicesContainsSerial(
                   usbmux_xml, "USB\\VID_05AC&PID_12A8\\DEADBEEFDEADBEEFDEADBEEF"),
               "unmatched serial must return false") ||
      !require(!UsbmuxListDevicesContainsSerial(
                   "<plist><dict><key>DeviceList</key><array/></dict></plist>",
                   "USB\\VID_05AC&PID_12A8\\00008110001415583A68401E"),
               "empty DeviceList must return false")) {
    return 1;
  }

  // 2. JSON string escaping & unescaping roundtrip (USB paths with backslashes)
  const std::string raw_path =
      "USB\\VID_05AC&PID_12A8\\00008110-\"quoted\"\tline1\nline2";
  const std::string escaped = EscapeJsonString(raw_path);
  const std::string roundtrip = UnescapeJsonString(escaped);
  if (!require(escaped.find("\\\\") != std::string::npos,
               "backslashes must be escaped in JSON") ||
      !require(roundtrip == raw_path,
               "EscapeJsonString/UnescapeJsonString must roundtrip exactly")) {
    return 1;
  }

  // 1e. Reverse tethering uplink selection (wired USB-NCM / PCIe Ethernet / Wi-Fi vs Apple / VPN)
  if (!require(IsValidReverseTetherUplink(
                   L"Ethernet", L"UsbNcm Host Device",
                   L"USB\\VID_18D1&PID_4EEC&MI_01\\7&298a34c9&2&0001",
                   6 /* IF_TYPE_ETHERNET_CSMACD */, 14, 67),
               "non-Apple USB-NCM wired uplink (e.g. USB-C dongle / Android NCM) must be accepted") ||
      !require(IsValidReverseTetherUplink(
                   L"Ethernet", L"Realtek PCIe GbE Family Controller",
                   L"PCI\\VEN_10EC&DEV_8168\\0000", 6, 12, 67),
               "standard PCIe wired Ethernet uplink must be accepted") ||
      !require(IsValidReverseTetherUplink(
                   L"Wi-Fi", L"RZ616 Wi-Fi 6E 160MHz",
                   L"PCI\\VEN_14C3&DEV_0616\\0000", 71 /* IF_TYPE_IEEE80211 */,
                   10, 67),
               "Wi-Fi uplink must be accepted") ||
      !require(!IsValidReverseTetherUplink(
                   L"Ethernet 4", L"UsbNcm Host Device #3",
                   L"USB\\VID_05AC&PID_12A8&REV_1404&CDC_0D&MI_04\\7&1fca324d&3&0004",
                   6, 67, 67),
               "target Apple iPhone NCM adapter must be rejected as uplink") ||
      !require(!IsValidReverseTetherUplink(
                   L"Ethernet 5", L"UsbNcm Host Device #4",
                   L"USB\\VID_05AC&PID_12AB&REV_1404&CDC_0D&MI_04\\7&1fca324d&3&0004",
                   6, 68, 67),
               "any secondary Apple mobile USB Ethernet adapter must be rejected as uplink") ||
      !require(!IsValidReverseTetherUplink(
                   L"Tailscale", L"Tailscale Tunnel",
                   L"SWD\\Wintun\\{37217669-42DA-4657-A55B-0D995D328250}",
                   6, 13, 67),
               "VPN tunnel adapter must be rejected as uplink") ||
      !require(!IsValidReverseTetherUplink(
                   L"vEthernet (Default Switch)", L"Hyper-V Virtual Ethernet Adapter",
                   L"", 6, 27, 67),
               "Hyper-V virtual switch must be rejected as uplink")) {
    return 1;
  }

  // 3. AppleUsbDeviceInfo display label formatting
  AppleUsbDeviceInfo dev;
  dev.instance_id = "USB\\VID_05AC&PID_12A8\\00008110-001A2B3C4D5E6F7A";
  dev.friendly_name = "Apple iPhone";
  dev.short_serial = "4D5E6F7A";
  dev.pid = 0x12A8;
  const std::string label = dev.display_label();
  if (!require(label.find("Apple iPhone") != std::string::npos &&
                   label.find("PID_12A8") != std::string::npos &&
                   label.find("4D5E6F7A") != std::string::npos,
               "display_label must include device name, PID, and short serial")) {
    return 1;
  }

  AppleUsbDeviceInfo ipad_dev;
  ipad_dev.instance_id = "USB\\VID_05AC&PID_12AB\\00008103-0011223344556677";
  ipad_dev.friendly_name = "Apple iPad";
  ipad_dev.short_serial = "44556677";
  ipad_dev.pid = 0x12AB;
  if (!require(ipad_dev.display_label().find("PID_12AB") != std::string::npos &&
                   ipad_dev.display_label().find("Apple iPad") !=
                       std::string::npos,
               "iPad display_label must include Apple iPad and PID_12AB")) {
    return 1;
  }

  // 4. Read-only device enumeration smoke test (safe when zero Apple devices attached)
  const auto devices = IPhoneTetherManager::EnumerateAppleDevices();
  std::cout << "Read-only Apple USB enumeration found " << devices.size()
            << " device(s).\n";

  // 5. Settings schema version & telemetry formatting tests
  if (!require(kToolkitSettingsSchemaVersion == 1,
               "v1.0.0 settings schema version must equal 1")) {
    return 1;
  }

  StreamTelemetrySnapshot idle;
  const std::string idle_text = format_stream_telemetry_summary(idle);
  if (!require(idle_text.find("Idle") != std::string::npos,
               "idle telemetry must report Idle")) {
    return 1;
  }

  StreamTelemetrySnapshot live;
  live.state = "Streaming";
  live.device_label = "Pixel 9 Pro";
  live.video_path = "D3D11 Zero-Copy GPU";
  live.codec = "h264";
  live.bind_interface = "Ethernet (192.168.1.50)";
  live.width = 2560;
  live.height = 1440;
  live.fps = 60.0;
  live.decode_avg_ms = 1.4;
  live.decode_max_ms = 3.2;
  live.pts_drift_ms = -0.5;
  live.frames_rendered = 3600;
  live.reconnect_count = 1;
  live.decoder_reset_count = 2;
  live.last_recovery_reason = "Orientation/session reset";

  const std::string live_text = format_stream_telemetry_summary(live);
  std::cout << "Formatted telemetry: " << live_text << "\n";
  if (!require(live_text.find("Streaming") != std::string::npos &&
                   live_text.find("2560x1440") != std::string::npos &&
                   live_text.find("D3D11 Zero-Copy GPU") !=
                       std::string::npos &&
                   live_text.find("Ethernet (192.168.1.50)") !=
                       std::string::npos &&
                   live_text.find("Orientation/session reset") !=
                       std::string::npos,
               "live telemetry summary missing expected fields")) {
    return 1;
  }

  std::cout << "PASS: Tether protocol, Apple USB classification & schema "
               "telemetry verified.\n";
  return 0;
}
