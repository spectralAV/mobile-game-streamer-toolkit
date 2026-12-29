#include "iphone-tether.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <netcon.h>
#include <cfgmgr32.h>
#include <regstr.h>
#include <setupapi.h>
#include <initguid.h>
#include <devpkey.h>
#include <chrono>
#include <thread>
#include <sstream>
#include <iomanip>
#include <algorithm>

#include "lusb0_usb.h"

// Define function pointers for libusb0.dll
typedef void (*usb_init_t)(void);
typedef int (*usb_find_busses_t)(void);
typedef int (*usb_find_devices_t)(void);
typedef struct usb_bus *(*usb_get_busses_t)(void);
typedef usb_dev_handle *(*usb_open_t)(struct usb_device *dev);
typedef int (*usb_close_t)(usb_dev_handle *dev);
typedef int (*usb_control_msg_t)(usb_dev_handle *dev, int requesttype, int request,
                                 int value, int index, char *bytes, int size, int timeout);
typedef int (*usb_reset_t)(usb_dev_handle *dev);

static usb_init_t fn_usb_init = nullptr;
static usb_find_busses_t fn_usb_find_busses = nullptr;
static usb_find_devices_t fn_usb_find_devices = nullptr;
static usb_get_busses_t fn_usb_get_busses = nullptr;
static usb_open_t fn_usb_open = nullptr;
static usb_close_t fn_usb_close = nullptr;
static usb_control_msg_t fn_usb_control_msg = nullptr;
static usb_reset_t fn_usb_reset = nullptr;

namespace {

const uint32_t kSafeIndex = 2; // config 3 in initial mode: PTP + usbmux
const uint32_t kNcmIndex = 4;  // config 5 after switch: PTP + usbmux + CDC-NCM

std::string WideToUtf8(const std::wstring &wstr)
{
  if (wstr.empty()) return {};
  int size = WideCharToMultiByte(CP_UTF8, 0, wstr.data(), (int)wstr.size(), nullptr, 0, nullptr, nullptr);
  std::string result(size, 0);
  WideCharToMultiByte(CP_UTF8, 0, wstr.data(), (int)wstr.size(), &result[0], size, nullptr, nullptr);
  return result;
}

std::wstring Utf8ToWide(const std::string &str)
{
  if (str.empty()) return {};
  int size = MultiByteToWideChar(CP_UTF8, 0, str.data(), (int)str.size(), nullptr, 0);
  if (size <= 0) return {};
  std::wstring result(size, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, str.data(), (int)str.size(), &result[0], size);
  return result;
}

std::string ExtractShortSerial(const std::string &instance_id)
{
  const size_t slash = instance_id.find_last_of('\\');
  if (slash == std::string::npos || slash + 1 >= instance_id.size()) {
    return {};
  }
  const std::string tail = instance_id.substr(slash + 1);
  if (tail.size() <= 8) {
    return tail;
  }
  return tail.substr(tail.size() - 8);
}

uint64_t GetCurrentTimeNs()
{
  using namespace std::chrono;
  return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

bool CaseInsensitiveContains(const std::wstring &str, const std::wstring &sub)
{
  if (sub.empty()) return true;
  if (str.size() < sub.size()) return false;
  auto it = std::search(
      str.begin(), str.end(),
      sub.begin(), sub.end(),
      [](wchar_t ch1, wchar_t ch2) { return towlower(ch1) == towlower(ch2); });
  return it != str.end();
}

bool ExtractUsbPid(const std::wstring &id, uint16_t &pid_out)
{
  std::wstring lower = id;
  for (auto &c : lower) c = towlower(c);
  size_t pos = lower.find(L"pid_");
  if (pos == std::wstring::npos || pos + 8 > lower.size()) {
    return false;
  }
  wchar_t *endp = nullptr;
  std::wstring hex = lower.substr(pos + 4, 4);
  unsigned long val = wcstoul(hex.c_str(), &endp, 16);
  if (!endp || *endp != L'\0') {
    return false;
  }
  pid_out = static_cast<uint16_t>(val);
  return true;
}

bool IsAppleMobileDevicePid(uint16_t pid)
{
  // AppleUsb.inf composite iOS/iPadOS devices (iPhone, iPad, iPod touch): 0x1290..0x12AE
  // Exclude 0x12A7 (Apple TV WinUSB); Watch (0x12AF), HomePod (0x12B0), iBoot (0x128x), DFU (0x122x..0x1250) are outside range.
  if (pid == 0x12A7) {
    return false;
  }
  return (pid >= 0x1290 && pid <= 0x12AE);
}

bool IsIPadPid(uint16_t pid)
{
  switch (pid) {
    case 0x129A:
    case 0x129F:
    case 0x12A2:
    case 0x12A3:
    case 0x12A4:
    case 0x12A5:
    case 0x12A6:
    case 0x12A9:
    case 0x12AA:
    case 0x12AB:
      return true;
    default:
      return false;
  }
}

bool IsAppleMobileCompositeId(const std::wstring &id)
{
  if (!CaseInsensitiveContains(id, L"VID_05AC")) return false;
  if (CaseInsensitiveContains(id, L"MI_")) return false;
  if (CaseInsensitiveContains(id, L"RESTORE_MODE")) return false;
  uint16_t pid = 0;
  return ExtractUsbPid(id, pid) && IsAppleMobileDevicePid(pid);
}

bool IsAppleMobileChildId(const std::wstring &id)
{
  if (!CaseInsensitiveContains(id, L"VID_05AC")) return false;
  if (CaseInsensitiveContains(id, L"RESTORE_MODE")) return false;
  uint16_t pid = 0;
  return ExtractUsbPid(id, pid) && IsAppleMobileDevicePid(pid);
}

bool RunHiddenCommand(const std::wstring &cmd)
{
  STARTUPINFOW si = {sizeof(si)};
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi = {};

  std::wstring fullCmd = cmd;
  if (fullCmd.rfind(L"pnputil", 0) == 0) {
    wchar_t sysDir[MAX_PATH] = {0};
    if (GetSystemDirectoryW(sysDir, MAX_PATH)) {
      fullCmd = std::wstring(sysDir) + L"\\" + cmd;
    }
  }

  std::vector<wchar_t> cmdLine(fullCmd.begin(), fullCmd.end());
  cmdLine.push_back(L'\0');

  if (CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE,
                     CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
  }
  return false;
}

void LogTether(const std::string &msg)
{
  std::string line = "[TetherManager] " + msg + "\n";
  OutputDebugStringA(line.c_str());
  wchar_t appdata[MAX_PATH] = {0};
  if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) {
    std::wstring dir = std::wstring(appdata) + L"\\obs-studio\\plugin_config\\obs-scrcpy-source";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring logPath = dir + L"\\tether_helper.log";
    FILE *f = _wfopen(logPath.c_str(), L"a");
    if (f) {
      fputs(line.c_str(), f);
      fclose(f);
    }
  }
}

} // namespace

std::string AppleUsbDeviceInfo::display_label() const
{
  std::ostringstream ss;
  ss << (friendly_name.empty() ? "Apple Device" : friendly_name)
     << " (PID_" << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << pid;
  if (!short_serial.empty()) {
    ss << " - ..." << short_serial;
  }
  ss << ")";
  return ss.str();
}

bool ClassifyAppleUsbInstanceId(const std::string &instance_id,
                                uint16_t &pid_out, bool &is_ipad_out,
                                std::string &short_serial_out)
{
  pid_out = 0;
  is_ipad_out = false;
  short_serial_out.clear();

  const std::wstring wide = Utf8ToWide(instance_id);
  if (!IsAppleMobileCompositeId(wide)) {
    return false;
  }
  if (!ExtractUsbPid(wide, pid_out)) {
    return false;
  }
  is_ipad_out = IsIPadPid(pid_out);
  short_serial_out = ExtractShortSerial(instance_id);
  return true;
}

uint32_t SelectAppleNcmConfigIndex(
    uint8_t num_configurations,
    const std::vector<uint8_t> &cdc_ncm_config_indices)
{
  // Stock iPhone/iPad mode exposes 4 configurations (indices 0..3), where
  // config index 2/3 can already contain a CDC-NCM / Apple Ethernet interface
  // for Personal Hotspot. SET_MODE 3 adds configuration 5 (0-based index 4)
  // for USB Reverse Tethering (UsbNcm Host Device / MI_04).
  // Never downgrade OriginalConfigurationValue below kNcmIndex (4).
  if (num_configurations < 5) {
    return kNcmIndex;
  }
  uint32_t chosen = kNcmIndex;
  for (uint8_t idx : cdc_ncm_config_indices) {
    if (idx >= kNcmIndex && idx < num_configurations) {
      chosen = idx;
    }
  }
  return chosen;
}

std::wstring BuildDriverSoftwareClassKeyPath(const std::wstring &driver_value)
{
  if (driver_value.empty()) {
    return {};
  }
  if (driver_value.find(L"..") != std::wstring::npos ||
      driver_value.find(L'/') != std::wstring::npos) {
    return {};
  }
  const size_t slash = driver_value.find(L'\\');
  if (slash == std::wstring::npos || slash == 0 || slash + 1 >= driver_value.size()) {
    return {};
  }
  // Reject multiple backslashes (must be strictly <ClassGuid>\<InstanceDigits>)
  if (driver_value.find(L'\\', slash + 1) != std::wstring::npos) {
    return {};
  }
  const std::wstring guid = driver_value.substr(0, slash);
  const std::wstring instance = driver_value.substr(slash + 1);
  if (guid.size() != 38 || guid.front() != L'{' || guid.back() != L'}') {
    return {};
  }
  for (size_t i = 1; i + 1 < guid.size(); ++i) {
    const wchar_t ch = guid[i];
    const bool is_hyphen_pos = (i == 9 || i == 14 || i == 19 || i == 24);
    if (is_hyphen_pos) {
      if (ch != L'-') return {};
    } else if (!iswxdigit(ch)) {
      return {};
    }
  }
  for (wchar_t ch : instance) {
    if (!iswdigit(ch)) {
      return {};
    }
  }
  return L"SYSTEM\\CurrentControlSet\\Control\\Class\\" + driver_value;
}

int ComputeAppleNcmAdapterScore(bool matches_pid, bool is_up, bool is_usbncm,
                                bool is_mi_04, int suffix_num)
{
  return (matches_pid ? 50000 : 0) + (is_up ? 10000 : 0) +
         (is_usbncm ? 5000 : 0) + (is_mi_04 ? 2500 : 0) + suffix_num;
}

static std::string NormalizeAppleSerial(const std::string &raw)
{
  std::string tail = raw;
  const size_t slash = tail.find_last_of('\\');
  if (slash != std::string::npos) {
    tail = tail.substr(slash + 1);
  }
  std::string norm;
  norm.reserve(tail.size());
  for (unsigned char c : tail) {
    if (c == '-' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      continue;
    }
    norm.push_back(static_cast<char>(tolower(c)));
  }
  return norm;
}

static std::string ExtractPlistStringForKey(const std::string &block, const std::string &key)
{
  const std::string needle = "<key>" + key + "</key>";
  const size_t kpos = block.find(needle);
  if (kpos == std::string::npos) {
    return {};
  }
  size_t pos = kpos + needle.size();
  while (pos < block.size() && (block[pos] == ' ' || block[pos] == '\t' || block[pos] == '\r' || block[pos] == '\n')) {
    ++pos;
  }
  const std::string open_tag = "<string>";
  const std::string close_tag = "</string>";
  if (block.compare(pos, open_tag.size(), open_tag) != 0) {
    return {};
  }
  pos += open_tag.size();
  const size_t end = block.find(close_tag, pos);
  if (end == std::string::npos) {
    return {};
  }
  return block.substr(pos, end - pos);
}

bool UsbmuxListDevicesContainsSerial(const std::string &plist_xml,
                                     const std::string &usb_instance_id)
{
  const std::string expected = NormalizeAppleSerial(usb_instance_id);
  const std::string props_key = "<key>Properties</key>";
  size_t search_pos = 0;
  while (true) {
    const size_t pk = plist_xml.find(props_key, search_pos);
    if (pk == std::string::npos) {
      break;
    }
    const size_t dict_start = plist_xml.find("<dict>", pk + props_key.size());
    if (dict_start == std::string::npos) {
      break;
    }
    const size_t dict_end = plist_xml.find("</dict>", dict_start);
    if (dict_end == std::string::npos) {
      break;
    }
    const std::string props_block = plist_xml.substr(dict_start, dict_end - dict_start);
    search_pos = dict_end + 7;

    const std::string conn_type = ExtractPlistStringForKey(props_block, "ConnectionType");
    if (conn_type != "USB") {
      continue;
    }
    const std::string serial = NormalizeAppleSerial(ExtractPlistStringForKey(props_block, "SerialNumber"));
    if (serial.empty()) {
      continue;
    }
    if (expected.empty() || serial == expected) {
      return true;
    }
  }
  return false;
}

class ScopedAmdsPause {
public:
  ScopedAmdsPause() = default;
  ~ScopedAmdsPause() { Restore(); }

  ScopedAmdsPause(const ScopedAmdsPause &) = delete;
  ScopedAmdsPause &operator=(const ScopedAmdsPause &) = delete;

  void Pause(const std::string &reason)
  {
    if (paused_) {
      return;
    }
    scm_ = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm_) {
      return;
    }
    svc_ = OpenServiceW(scm_, L"Apple Mobile Device Service",
                        SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS);
    if (!svc_) {
      CloseServiceHandle(scm_);
      scm_ = nullptr;
      return;
    }
    existed_ = true;
    SERVICE_STATUS_PROCESS ssp = {};
    DWORD bytesNeeded = 0;
    if (QueryServiceStatusEx(svc_, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &bytesNeeded) &&
        ssp.dwCurrentState != SERVICE_STOPPED) {
      LogTether(reason + ": temporarily pausing Apple Mobile Device Service to release MI_01 handle...");
      SERVICE_STATUS stopStatus = {};
      ControlService(svc_, SERVICE_CONTROL_STOP, &stopStatus);
      for (int waitIdx = 0; waitIdx < 35; ++waitIdx) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (QueryServiceStatusEx(svc_, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &bytesNeeded) &&
            ssp.dwCurrentState == SERVICE_STOPPED) {
          break;
        }
      }
      if (ssp.dwCurrentState != SERVICE_STOPPED) {
        RunHiddenCommand(L"taskkill.exe /F /IM AppleMobileDeviceService.exe");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
      }
      paused_ = true;
    }
  }

  void Restore()
  {
    if (svc_) {
      if (paused_) {
        SERVICE_STATUS_PROCESS ssp = {};
        DWORD bytesNeeded = 0;
        if (QueryServiceStatusEx(svc_, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &bytesNeeded) &&
            ssp.dwCurrentState != SERVICE_RUNNING && ssp.dwCurrentState != SERVICE_START_PENDING) {
          StartServiceW(svc_, 0, nullptr);
          for (int waitIdx = 0; waitIdx < 25; ++waitIdx) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (QueryServiceStatusEx(svc_, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &bytesNeeded) &&
                ssp.dwCurrentState == SERVICE_RUNNING) {
              break;
            }
          }
        }
      }
      CloseServiceHandle(svc_);
      svc_ = nullptr;
    }
    if (scm_) {
      CloseServiceHandle(scm_);
      scm_ = nullptr;
    }
    paused_ = false;
    existed_ = false;
  }

private:
  SC_HANDLE scm_ = nullptr;
  SC_HANDLE svc_ = nullptr;
  bool existed_ = false;
  bool paused_ = false;
};

std::string EscapeJsonString(const std::string &raw)
{
  std::string out;
  out.reserve(raw.size() + 8);
  for (unsigned char c : raw) {
    switch (c) {
    case '\\':
      out += "\\\\";
      break;
    case '"':
      out += "\\\"";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (c >= 0x20) {
        out.push_back(static_cast<char>(c));
      }
      break;
    }
  }
  return out;
}

std::string UnescapeJsonString(const std::string &escaped)
{
  std::string out;
  out.reserve(escaped.size());
  for (size_t i = 0; i < escaped.size(); ++i) {
    if (escaped[i] == '\\' && i + 1 < escaped.size()) {
      const char next = escaped[++i];
      switch (next) {
      case '\\':
        out.push_back('\\');
        break;
      case '"':
        out.push_back('"');
        break;
      case 'n':
        out.push_back('\n');
        break;
      case 'r':
        out.push_back('\r');
        break;
      case 't':
        out.push_back('\t');
        break;
      default:
        out.push_back(next);
        break;
      }
    } else {
      out.push_back(escaped[i]);
    }
  }
  return out;
}

std::vector<AppleUsbDeviceInfo> IPhoneTetherManager::EnumerateAppleDevices()
{
  std::vector<AppleUsbDeviceInfo> devices;
  ULONG len = 0;
  if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS || len <= 1) {
    return devices;
  }

  std::vector<wchar_t> buffer(len);
  if (CM_Get_Device_ID_ListW(L"USB", buffer.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS) {
    return devices;
  }

  for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
    std::wstring s = p;
    if (!IsAppleMobileCompositeId(s)) {
      continue;
    }
    DEVNODE dn = 0;
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)p, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
      continue;
    }
    ULONG devStatus = 0, devProblem = 0;
    if (CM_Get_DevNode_Status(&devStatus, &devProblem, dn, 0) != CR_SUCCESS) {
      continue;
    }

    uint16_t pid = 0;
    ExtractUsbPid(s, pid);
    std::wstring friendly;
    DEVPROPTYPE propType = 0;
    wchar_t busDesc[128] = {0};
    ULONG busDescLen = sizeof(busDesc);
    if (CM_Get_DevNode_PropertyW(dn, &DEVPKEY_Device_BusReportedDeviceDesc, &propType,
                                 (PBYTE)busDesc, &busDescLen, 0) == CR_SUCCESS &&
        propType == DEVPROP_TYPE_STRING && busDesc[0]) {
      std::wstring bd = busDesc;
      if (CaseInsensitiveContains(bd, L"iPad")) {
        friendly = L"Apple iPad";
      } else if (CaseInsensitiveContains(bd, L"iPhone")) {
        friendly = L"Apple iPhone";
      } else {
        friendly = L"Apple " + bd;
      }
    } else if (IsIPadPid(pid)) {
      friendly = L"Apple iPad";
    } else {
      friendly = L"Apple iPhone";
    }

    AppleUsbDeviceInfo info;
    info.instance_id = WideToUtf8(s);
    info.friendly_name = WideToUtf8(friendly);
    info.short_serial = ExtractShortSerial(info.instance_id);
    info.pid = pid;
    devices.push_back(std::move(info));
  }

  return devices;
}

void IPhoneTetherManager::SetTargetDevice(const std::string &target_instance_id)
{
  std::lock_guard<std::mutex> lock(state_mutex_);
  target_phone_id_ = Utf8ToWide(target_instance_id);
}

std::string IPhoneTetherManager::GetTargetDevice() const
{
  std::lock_guard<std::mutex> lock(state_mutex_);
  return WideToUtf8(target_phone_id_);
}

IPhoneTetherManager::IPhoneTetherManager()
{
  EnsureLibusbLoaded();
}

IPhoneTetherManager::~IPhoneTetherManager()
{
  monitor_running_ = false;
  if (monitor_thread_.joinable()) {
    monitor_thread_.join();
  }
  if (was_active_ || filter_attached_.load() || cdc_enumerator_active_.load()) {
    std::string err;
    StopShare(true, err);
  }
  if (libusb_module_) {
    FreeLibrary((HMODULE)libusb_module_);
    libusb_module_ = nullptr;
  }
}

bool IPhoneTetherManager::EnsureLibusbLoaded()
{
  if (libusb_module_ && fn_usb_control_msg) {
    return true;
  }

  // Check next to executable/dll first
  wchar_t modPath[MAX_PATH] = {0};
  HMODULE hCurrent = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     (LPCWSTR)&fn_usb_init, &hCurrent);
  if (hCurrent) {
    GetModuleFileNameW(hCurrent, modPath, MAX_PATH);
    wchar_t *lastSlash = wcsrchr(modPath, L'\\');
    if (lastSlash) {
      *(lastSlash + 1) = L'\0';
      std::wstring candidate = std::wstring(modPath) + L"libusb0.dll";
      libusb_module_ = LoadLibraryW(candidate.c_str());
    }
  }

  if (!libusb_module_) {
    libusb_module_ = LoadLibraryW(L"libusb0.dll");
  }

  if (!libusb_module_) {
    return false;
  }

  fn_usb_init = (usb_init_t)GetProcAddress((HMODULE)libusb_module_, "usb_init");
  fn_usb_find_busses = (usb_find_busses_t)GetProcAddress((HMODULE)libusb_module_, "usb_find_busses");
  fn_usb_find_devices = (usb_find_devices_t)GetProcAddress((HMODULE)libusb_module_, "usb_find_devices");
  fn_usb_get_busses = (usb_get_busses_t)GetProcAddress((HMODULE)libusb_module_, "usb_get_busses");
  fn_usb_open = (usb_open_t)GetProcAddress((HMODULE)libusb_module_, "usb_open");
  fn_usb_close = (usb_close_t)GetProcAddress((HMODULE)libusb_module_, "usb_close");
  fn_usb_control_msg = (usb_control_msg_t)GetProcAddress((HMODULE)libusb_module_, "usb_control_msg");
  fn_usb_reset = (usb_reset_t)GetProcAddress((HMODULE)libusb_module_, "usb_reset");

  if (!fn_usb_init || !fn_usb_control_msg || !fn_usb_open || !fn_usb_close) {
    FreeLibrary((HMODULE)libusb_module_);
    libusb_module_ = nullptr;
    return false;
  }

  fn_usb_init();
  return true;
}

bool IPhoneTetherManager::FindIPhoneDevice(std::wstring &instance_id, std::wstring &friendly_name)
{
  std::wstring pinned_target;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    pinned_target = target_phone_id_;
  }

  const auto devices = EnumerateAppleDevices();
  for (const auto &dev : devices) {
    const std::wstring id_wide = Utf8ToWide(dev.instance_id);
    if (!pinned_target.empty() && _wcsicmp(id_wide.c_str(), pinned_target.c_str()) != 0) {
      continue;
    }
    instance_id = id_wide;
    friendly_name = Utf8ToWide(dev.friendly_name);
    return true;
  }

  return false;
}

bool IPhoneTetherManager::EnsureDeviceHealthy(const std::wstring &phone_id)
{
  if (phone_id.empty()) {
    return false;
  }

  DEVNODE dn;
  if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)phone_id.c_str(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
    ULONG status = 0, problem = 0;
    if (CM_Get_DevNode_Status(&status, &problem, dn, 0) == CR_SUCCESS) {
      if ((status & DN_HAS_PROBLEM) || problem != 0) {
        LogTether("Composite devnode " + WideToUtf8(phone_id) + " has problem (code " +
                  std::to_string(problem) + "). Healing device to safe config 2...");
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          ++recovery_count_;
        }
        SetRegistryConfigIndex(phone_id, kSafeIndex, 0);
        std::wstring disCmd = L"pnputil.exe /disable-device \"" + phone_id + L"\"";
        RunHiddenCommand(disCmd);
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        std::wstring enCmd = L"pnputil.exe /enable-device \"" + phone_id + L"\"";
        RunHiddenCommand(enCmd);
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        return false;
      }
    }
  }
  return true;
}

bool IPhoneTetherManager::FindAllPtpInterfaces(std::vector<std::wstring> &ptp_ids)
{
  ULONG len = 0;
  if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS || len <= 1) {
    return false;
  }

  std::vector<wchar_t> buffer(len);
  if (CM_Get_Device_ID_ListW(L"USB", buffer.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS) {
    return false;
  }

  for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
    std::wstring s = p;
    if (IsAppleMobileChildId(s) && CaseInsensitiveContains(s, L"mi_00")) {
      ptp_ids.push_back(s);
    }
  }

  return !ptp_ids.empty();
}

bool IPhoneTetherManager::FindPtpInterface(std::wstring &ptp_instance_id)
{
  std::vector<std::wstring> ptp_ids;
  if (FindAllPtpInterfaces(ptp_ids) && !ptp_ids.empty()) {
    ptp_instance_id = ptp_ids.front();
    return true;
  }
  return false;
}

bool IPhoneTetherManager::DisablePhotoInterface()
{
  std::vector<std::wstring> ptp_ids;
  FindAllPtpInterfaces(ptp_ids);
  size_t disabled_live = 0;
  size_t disabled_phantom = 0;
  for (const auto &id : ptp_ids) {
    DEVNODE dn = 0;
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)id.c_str(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
      ULONG st = 0, prob = 0;
      if (CM_Get_DevNode_Status(&st, &prob, dn, 0) == CR_SUCCESS && prob != CM_PROB_DISABLED) {
        CM_Disable_DevNode(dn, CM_DISABLE_UI_NOT_OK);
        std::wstring cmd = L"pnputil.exe /disable-device \"" + id + L"\"";
        RunHiddenCommand(cmd);
        ++disabled_live;
      }
    } else if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)id.c_str(), CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS) {
      // Also pre-disable phantom MI_00 devnodes (e.g. REV_1404&MI_00 or stock MI_00) so Windows WPD
      // never opens a PTP session on arrival while AMDS is paused or before trust preflight finishes!
      ULONG cfgFlags = 0;
      ULONG cfgLen = sizeof(cfgFlags);
      if (CM_Get_DevNode_Registry_PropertyW(dn, CM_DRP_CONFIGFLAGS, nullptr, &cfgFlags, &cfgLen, 0) == CR_SUCCESS &&
          (cfgFlags & CONFIGFLAG_DISABLED) == 0) {
        cfgFlags |= CONFIGFLAG_DISABLED;
        if (CM_Set_DevNode_Registry_PropertyW(dn, CM_DRP_CONFIGFLAGS, &cfgFlags, sizeof(cfgFlags), 0) == CR_SUCCESS) {
          ++disabled_phantom;
        }
      }
    }
  }
  if (disabled_live > 0 || disabled_phantom > 0) {
    LogTether("DisablePhotoInterface: disabled " + std::to_string(disabled_live) +
              " live and " + std::to_string(disabled_phantom) + " phantom PTP devnodes.");
  }
  return (disabled_live + disabled_phantom) > 0;
}

void IPhoneTetherManager::RemoveAllRegistryConfigIndices(bool /*full_revert*/)
{
  HKEY hUsb = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\USB", 0, KEY_READ, &hUsb) != ERROR_SUCCESS) {
    return;
  }

  wchar_t subName[256] = {0};
  DWORD index = 0;
  while (RegEnumKeyW(hUsb, index++, subName, 256) == ERROR_SUCCESS) {
    std::wstring s = subName;
    if (IsAppleMobileCompositeId(s)) {
      std::wstring devKeyPath = L"SYSTEM\\CurrentControlSet\\Enum\\USB\\" + s;
      HKEY hDev = nullptr;
      if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, devKeyPath.c_str(), 0, KEY_READ, &hDev) == ERROR_SUCCESS) {
        wchar_t instName[256] = {0};
        DWORD instIdx = 0;
        while (RegEnumKeyW(hDev, instIdx++, instName, 256) == ERROR_SUCCESS) {
          std::wstring instKeyPath = devKeyPath + L"\\" + instName;

          // Device Parameters: always restore stock Apple defaults (OriginalConfigurationValue=2, AltConfigurationValue=0, UsbccgpCapabilities=0x10)
          std::wstring paramsPath = instKeyPath + L"\\Device Parameters";
          HKEY hParams = nullptr;
          if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, paramsPath.c_str(), 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &hParams) == ERROR_SUCCESS) {
            DWORD valOrig = kSafeIndex;
            DWORD valAlt = 0;
            DWORD valCaps = 0x10;
            RegSetValueExW(hParams, L"OriginalConfigurationValue", 0, REG_DWORD, (const BYTE *)&valOrig, sizeof(DWORD));
            RegSetValueExW(hParams, L"AltConfigurationValue", 0, REG_DWORD, (const BYTE *)&valAlt, sizeof(DWORD));
            DWORD existingCaps = 0, capsSize = sizeof(DWORD);
            if (RegQueryValueExW(hParams, L"UsbccgpCapabilities", nullptr, nullptr, (LPBYTE)&existingCaps, &capsSize) != ERROR_SUCCESS) {
              RegSetValueExW(hParams, L"UsbccgpCapabilities", 0, REG_DWORD, (const BYTE *)&valCaps, sizeof(DWORD));
            }
            RegCloseKey(hParams);
          }
        }
        RegCloseKey(hDev);
      }
    }
  }
  RegCloseKey(hUsb);
}

bool IPhoneTetherManager::EnablePhotoInterface()
{
  std::vector<std::wstring> ptp_ids;
  FindAllPtpInterfaces(ptp_ids);
  size_t enabled_count = 0;
  for (const auto &id : ptp_ids) {
    DEVNODE dn;
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)id.c_str(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
      ULONG st = 0, prob = 0;
      if (CM_Get_DevNode_Status(&st, &prob, dn, 0) == CR_SUCCESS && ((st & DN_HAS_PROBLEM) || prob != 0)) {
        CM_Enable_DevNode(dn, 0);
        std::wstring cmd = L"pnputil.exe /enable-device \"" + id + L"\"";
        RunHiddenCommand(cmd);
        ++enabled_count;
      }
    } else if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)id.c_str(), CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS) {
      ULONG cfgFlags = 0;
      ULONG cfgLen = sizeof(cfgFlags);
      if (CM_Get_DevNode_Registry_PropertyW(dn, CM_DRP_CONFIGFLAGS, nullptr, &cfgFlags, &cfgLen, 0) == CR_SUCCESS &&
          (cfgFlags & CONFIGFLAG_DISABLED)) {
        cfgFlags &= ~CONFIGFLAG_DISABLED;
        CM_Set_DevNode_Registry_PropertyW(dn, CM_DRP_CONFIGFLAGS, &cfgFlags, sizeof(cfgFlags), 0);
        ++enabled_count;
      }
    }
  }
  LogTether("EnablePhotoInterface: re-enabled " + std::to_string(enabled_count) + " PTP devnodes.");
  return true;
}

bool IPhoneTetherManager::ResetUsbDevice()
{
  if (!EnsureLibusbLoaded() || !fn_usb_reset) {
    return false;
  }

  fn_usb_find_busses();
  fn_usb_find_devices();
  struct usb_bus *busses = fn_usb_get_busses();

  struct usb_device *apple_dev = nullptr;
  for (struct usb_bus *bus = busses; bus && !apple_dev; bus = bus->next) {
    for (struct usb_device *dev = bus->devices; dev; dev = dev->next) {
      if (dev->descriptor.idVendor == 0x05AC && IsAppleMobileDevicePid(dev->descriptor.idProduct)) {
        apple_dev = dev;
        break;
      }
    }
  }

  if (!apple_dev) {
    return false;
  }

  usb_dev_handle *handle = fn_usb_open(apple_dev);
  if (!handle) {
    return false;
  }

  fn_usb_reset(handle);
  fn_usb_close(handle);
  return true;
}

bool IPhoneTetherManager::SetRegistryConfigIndex(const std::wstring &phone_id, uint32_t orig_idx, uint32_t alt_idx)
{
  std::wstring subkey = L"SYSTEM\\CurrentControlSet\\Enum\\" + phone_id + L"\\Device Parameters";
  HKEY hKey = nullptr;
  LSTATUS status = RegCreateKeyExW(HKEY_LOCAL_MACHINE, subkey.c_str(), 0, nullptr, 0,
                                   KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &hKey, nullptr);
  if (status != ERROR_SUCCESS) {
    return false;
  }

  DWORD valOrig = orig_idx;
  DWORD valAlt = alt_idx;
  RegSetValueExW(hKey, L"OriginalConfigurationValue", 0, REG_DWORD, (const BYTE *)&valOrig, sizeof(DWORD));
  RegSetValueExW(hKey, L"AltConfigurationValue", 0, REG_DWORD, (const BYTE *)&valAlt, sizeof(DWORD));
  RegCloseKey(hKey);
  return true;
}

bool IPhoneTetherManager::RemoveRegistryConfigIndex(const std::wstring &phone_id)
{
  return SetRegistryConfigIndex(phone_id, kSafeIndex, 0);
}

bool IPhoneTetherManager::RestartDeviceNode(const std::wstring &phone_id, bool manage_amds)
{
  if (phone_id.empty()) {
    return false;
  }

  // Temporarily stop Apple Mobile Device Service before restarting the composite parent devnode.
  // Otherwise AppleMobileDeviceService.exe holds an open handle to child MI_01 (AppleUsbMux) and
  // causes Windows Kernel-PnP (Event ID 225) to veto the devnode restart with DN_NEED_RESTART,
  // preventing libusb0.sys from loading into (or unloading from) the composite device stack.
  ScopedAmdsPause amdsPause;
  if (manage_amds) {
    amdsPause.Pause("RestartDeviceNode");
  }

  LogTether("RestartDeviceNode: restarting " + WideToUtf8(phone_id));
  std::wstring cmd = L"pnputil.exe /restart-device \"" + phone_id + L"\"";
  RunHiddenCommand(cmd);

  DEVNODE dn = 0;
  bool settled = false;
  ULONG lastStatus = 0, lastProblem = 0;
  for (int i = 0; i < 10; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)phone_id.c_str(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
      if (CM_Get_DevNode_Status(&lastStatus, &lastProblem, dn, 0) == CR_SUCCESS) {
        if ((lastStatus & DN_STARTED) && !(lastStatus & DN_HAS_PROBLEM) && !(lastStatus & DN_NEED_RESTART)) {
          LogTether("RestartDeviceNode: device node settled OK (status=0x" +
                    ([&]() { std::ostringstream hs; hs << std::hex << lastStatus; return hs.str(); })() + ").");
          settled = true;
          break;
        }
        if (i >= 3 && ((lastStatus & DN_NEED_RESTART) || (lastStatus & DN_HAS_PROBLEM))) {
          break;
        }
      }
    }
  }

  if (!settled) {
    LogTether("RestartDeviceNode: pnputil /restart-device left status=0x" +
              ([&]() { std::ostringstream hs; hs << std::hex << lastStatus; return hs.str(); })() +
              " problem=" + std::to_string(lastProblem) + "; performing explicit disable/enable cycle...");
    std::wstring disCmd = L"pnputil.exe /disable-device \"" + phone_id + L"\"";
    RunHiddenCommand(disCmd);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    std::wstring enCmd = L"pnputil.exe /enable-device \"" + phone_id + L"\"";
    RunHiddenCommand(enCmd);

    for (int i = 0; i < 16; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)phone_id.c_str(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
        if (CM_Get_DevNode_Status(&lastStatus, &lastProblem, dn, 0) == CR_SUCCESS &&
            (lastStatus & DN_STARTED) && !(lastStatus & DN_HAS_PROBLEM) && !(lastStatus & DN_NEED_RESTART)) {
          LogTether("RestartDeviceNode: device node settled OK after disable/enable cycle.");
          settled = true;
          break;
        }
      }
    }
  }

  if (manage_amds) {
    amdsPause.Restore();
  }
  return settled;
}

bool IPhoneTetherManager::EnsureLibusbFilterAttached(const std::wstring &phone_id, bool manage_amds)
{
  if (phone_id.empty()) {
    return false;
  }

  // Disable MI_00 Photo/PTP child first so WPD/Explorer neither blocks composite restart nor pops up Photos dialogs
  DisablePhotoInterface();

  // Locate helper directory where signed libusb0.sys lives
  std::wstring modDir;
  wchar_t modPath[MAX_PATH] = {0};
  HMODULE hCurrent = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     (LPCWSTR)&fn_usb_init, &hCurrent);
  if (hCurrent && GetModuleFileNameW(hCurrent, modPath, MAX_PATH)) {
    wchar_t *lastSlash = wcsrchr(modPath, L'\\');
    if (lastSlash) {
      *(lastSlash + 1) = L'\0';
      modDir = modPath;
    }
  }

  // 1. Ensure libusb0.sys is present in System32\drivers and registered as a DEMAND_START kernel driver
  //    (stays completely dormant unless a device explicitly references it during an active tethering session)
  wchar_t sysDir[MAX_PATH] = {0};
  if (GetSystemDirectoryW(sysDir, MAX_PATH)) {
    std::wstring targetSys = std::wstring(sysDir) + L"\\drivers\\libusb0.sys";
    if (GetFileAttributesW(targetSys.c_str()) == INVALID_FILE_ATTRIBUTES && !modDir.empty()) {
      std::wstring bundledSys = modDir + L"libusb0.sys";
      if (GetFileAttributesW(bundledSys.c_str()) != INVALID_FILE_ATTRIBUTES) {
        CopyFileW(bundledSys.c_str(), targetSys.c_str(), FALSE);
      }
    }

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (scm) {
      SC_HANDLE svc = OpenServiceW(scm, L"libusb0", SERVICE_QUERY_STATUS | SERVICE_START);
      if (!svc && GetFileAttributesW(targetSys.c_str()) != INVALID_FILE_ATTRIBUTES) {
        svc = CreateServiceW(
            scm,
            L"libusb0",
            L"libusb-win32 - Kernel Driver, Version 1.4.0.2",
            SERVICE_ALL_ACCESS,
            SERVICE_KERNEL_DRIVER,
            SERVICE_DEMAND_START,
            SERVICE_ERROR_NORMAL,
            L"system32\\drivers\\libusb0.sys",
            nullptr, nullptr, nullptr, nullptr, nullptr);
        if (svc) {
          LogTether("Registered libusb0 kernel driver service (DEMAND_START).");
        }
      }
      if (svc) {
        CloseServiceHandle(svc);
      }
      CloseServiceHandle(scm);
    }
  }

  // 2. Ensure SurpriseRemovalOK is absent from Device Parameters so libusb0.sys attaches in filter mode (is_filter=1)
  std::wstring paramsKeyPath = L"SYSTEM\\CurrentControlSet\\Enum\\" + phone_id + L"\\Device Parameters";
  HKEY hParams = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, paramsKeyPath.c_str(), 0, KEY_SET_VALUE, &hParams) == ERROR_SUCCESS) {
    RegDeleteValueW(hParams, L"SurpriseRemovalOK");
    RegCloseKey(hParams);
  }

  // 2b. Enable session-only usbccgp CDC Union Enumerator in the composite Driver Software Key BEFORE
  //     restarting the device node so usbccgp.sys pairs MI_04+MI_05 (and MI_02+MI_03) via CDC Union
  //     descriptors into UsbNcm-compatible CDC_0D PDOs once SET_MODE 3 activates Config 5.
  SetCdcUnionEnumerator(phone_id, true);

  // 3. Attach libusb0 ONLY to UpperFilters on the composite parent node (Enum\<phone_id>).
  //    NEVER run install-filter.exe, because install-filter.exe also attaches libusb0 to child
  //    interfaces (MI_00 Photos and MI_01 AppleUsbMux) and leaves them permanently modified.
  std::wstring enumKeyPath = L"SYSTEM\\CurrentControlSet\\Enum\\" + phone_id;
  auto hasLibusbUpperFilter = [&](std::vector<std::wstring> *existingOut) -> bool {
    if (existingOut) {
      existingOut->clear();
    }
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, enumKeyPath.c_str(), 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
      return false;
    }
    DWORD dwType = 0;
    DWORD cbData = 0;
    bool found = false;
    if (RegQueryValueExW(hKey, L"UpperFilters", nullptr, &dwType, nullptr, &cbData) == ERROR_SUCCESS &&
        (dwType == REG_MULTI_SZ || dwType == REG_SZ) && cbData >= sizeof(wchar_t)) {
      std::vector<wchar_t> buf((cbData / sizeof(wchar_t)) + 2, L'\0');
      if (RegQueryValueExW(hKey, L"UpperFilters", nullptr, &dwType, (LPBYTE)buf.data(), &cbData) == ERROR_SUCCESS) {
        const wchar_t *p = buf.data();
        while (*p) {
          std::wstring entry = p;
          if (_wcsicmp(entry.c_str(), L"libusb0") == 0) {
            found = true;
          }
          if (existingOut) {
            existingOut->push_back(entry);
          }
          p += entry.size() + 1;
        }
      }
    }
    RegCloseKey(hKey);
    return found;
  };

  std::vector<std::wstring> existingFilters;
  const bool alreadyInReg = hasLibusbUpperFilter(&existingFilters);
  if (!alreadyInReg) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, enumKeyPath.c_str(), 0, KEY_SET_VALUE | KEY_READ, &hKey) == ERROR_SUCCESS) {
      existingFilters.push_back(L"libusb0");
      std::vector<wchar_t> multiSz;
      for (const auto &item : existingFilters) {
        multiSz.insert(multiSz.end(), item.begin(), item.end());
        multiSz.push_back(L'\0');
      }
      multiSz.push_back(L'\0');
      if (RegSetValueExW(
              hKey,
              L"UpperFilters",
              0,
              REG_MULTI_SZ,
              (const BYTE *)multiSz.data(),
              (DWORD)(multiSz.size() * sizeof(wchar_t))) == ERROR_SUCCESS) {
        filter_attached_ = true;
      }
      RegCloseKey(hKey);
    }
  } else {
    filter_attached_ = true;
  }

  // Because EnsureLibusbFilterAttached is called when findAppleUsbDev() returned nullptr,
  // always restart the composite devnode so Windows PnP loads libusb0.sys into the live device stack.
  LogTether(std::string(alreadyInReg ? "UpperFilters=libusb0 already in registry for "
                                     : "Session-only UpperFilters=libusb0 attached to composite parent ") +
            WideToUtf8(phone_id) + "; restarting devnode to activate libusb0 filter...");
  RestartDeviceNode(phone_id, manage_amds);

  // Ensure libusb0 kernel service is started and poll briefly for libusb0 bus enumeration
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (scm) {
    SC_HANDLE svc = OpenServiceW(scm, L"libusb0", SERVICE_START | SERVICE_QUERY_STATUS);
    if (svc) {
      StartServiceW(svc, 0, nullptr);
      CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
  }

  for (int i = 0; i < 6; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    if (fn_usb_init) {
      fn_usb_init();
    }
    if (fn_usb_find_busses && fn_usb_find_devices && fn_usb_get_busses) {
      fn_usb_find_busses();
      fn_usb_find_devices();
      struct usb_bus *busses = fn_usb_get_busses();
      bool seen = false;
      for (struct usb_bus *bus = busses; bus && !seen; bus = bus->next) {
        for (struct usb_device *dev = bus->devices; dev; dev = dev->next) {
          if (dev->descriptor.idVendor == 0x05AC && IsAppleMobileDevicePid(dev->descriptor.idProduct)) {
            seen = true;
            break;
          }
        }
      }
      if (seen) {
        break;
      }
    }
  }

  return hasLibusbUpperFilter(nullptr);
}

bool IPhoneTetherManager::DetachAllLibusbFilters()
{
  bool any_modified = false;

  // Check if Apple's stock AppleLowerFilter service is registered on this system
  bool has_apple_lower_service = false;
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (scm) {
    SC_HANDLE svc = OpenServiceW(scm, L"AppleLowerFilter", SERVICE_QUERY_STATUS);
    if (svc) {
      has_apple_lower_service = true;
      CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
  }

  HKEY hUsb = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\USB", 0, KEY_READ, &hUsb) != ERROR_SUCCESS) {
    return false;
  }

  wchar_t subName[256] = {0};
  DWORD index = 0;
  while (RegEnumKeyW(hUsb, index++, subName, 256) == ERROR_SUCCESS) {
    std::wstring s = subName;
    uint16_t pid = 0;
    if (!CaseInsensitiveContains(s, L"VID_05AC") ||
        CaseInsensitiveContains(s, L"RESTORE_MODE") ||
        !ExtractUsbPid(s, pid) ||
        !IsAppleMobileDevicePid(pid)) {
      continue;
    }

    const bool is_composite_parent = !CaseInsensitiveContains(s, L"MI_");
    std::wstring devKeyPath = L"SYSTEM\\CurrentControlSet\\Enum\\USB\\" + s;
    HKEY hDev = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, devKeyPath.c_str(), 0, KEY_READ, &hDev) != ERROR_SUCCESS) {
      continue;
    }

    wchar_t instName[256] = {0};
    DWORD instIdx = 0;
    while (RegEnumKeyW(hDev, instIdx++, instName, 256) == ERROR_SUCCESS) {
      std::wstring instKeyPath = devKeyPath + L"\\" + instName;
      HKEY hInst = nullptr;
      if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, instKeyPath.c_str(), 0, KEY_READ | KEY_SET_VALUE, &hInst) != ERROR_SUCCESS) {
        continue;
      }

      // 1. Strip "libusb0" from UpperFilters while preserving stock Apple/Windows filters (e.g. WUDFRd, AppleKmdfFilter on MI_01)
      DWORD dwType = 0;
      DWORD cbData = 0;
      if (RegQueryValueExW(hInst, L"UpperFilters", nullptr, &dwType, nullptr, &cbData) == ERROR_SUCCESS &&
          (dwType == REG_MULTI_SZ || dwType == REG_SZ) && cbData >= sizeof(wchar_t)) {
        std::vector<wchar_t> buf((cbData / sizeof(wchar_t)) + 2, L'\0');
        if (RegQueryValueExW(hInst, L"UpperFilters", nullptr, &dwType, (LPBYTE)buf.data(), &cbData) == ERROR_SUCCESS) {
          std::vector<std::wstring> kept;
          bool had_libusb = false;
          const wchar_t *p = buf.data();
          while (*p) {
            std::wstring entry = p;
            if (_wcsicmp(entry.c_str(), L"libusb0") == 0) {
              had_libusb = true;
            } else {
              kept.push_back(entry);
            }
            p += entry.size() + 1;
          }

          if (had_libusb) {
            if (kept.empty()) {
              RegDeleteValueW(hInst, L"UpperFilters");
            } else {
              std::vector<wchar_t> multiSz;
              for (const auto &item : kept) {
                multiSz.insert(multiSz.end(), item.begin(), item.end());
                multiSz.push_back(L'\0');
              }
              multiSz.push_back(L'\0');
              RegSetValueExW(hInst, L"UpperFilters", 0, REG_MULTI_SZ,
                             (const BYTE *)multiSz.data(), (DWORD)(multiSz.size() * sizeof(wchar_t)));
            }
            any_modified = true;
            LogTether("Removed libusb0 UpperFilter from " + WideToUtf8(s + L"\\" + instName));
          }
        }
      }

      // 2. Ensure composite parent retains stock AppleLowerFilter per AppleUsb.inf
      if (is_composite_parent && has_apple_lower_service) {
        wchar_t svcBuf[128] = {0};
        DWORD svcSize = sizeof(svcBuf);
        DWORD svcType = 0;
        if (RegQueryValueExW(hInst, L"Service", nullptr, &svcType, (LPBYTE)svcBuf, &svcSize) == ERROR_SUCCESS &&
            _wcsicmp(svcBuf, L"usbccgp") == 0) {
          bool has_apple_lower = false;
          std::vector<std::wstring> lowerList;
          DWORD lowType = 0, lowSize = 0;
          if (RegQueryValueExW(hInst, L"LowerFilters", nullptr, &lowType, nullptr, &lowSize) == ERROR_SUCCESS &&
              (lowType == REG_MULTI_SZ || lowType == REG_SZ) && lowSize >= sizeof(wchar_t)) {
            std::vector<wchar_t> lbuf((lowSize / sizeof(wchar_t)) + 2, L'\0');
            if (RegQueryValueExW(hInst, L"LowerFilters", nullptr, &lowType, (LPBYTE)lbuf.data(), &lowSize) == ERROR_SUCCESS) {
              const wchar_t *lp = lbuf.data();
              while (*lp) {
                std::wstring entry = lp;
                if (_wcsicmp(entry.c_str(), L"AppleLowerFilter") == 0) {
                  has_apple_lower = true;
                }
                if (_wcsicmp(entry.c_str(), L"libusb0") != 0) {
                  lowerList.push_back(entry);
                }
                lp += entry.size() + 1;
              }
            }
          }
          if (!has_apple_lower) {
            lowerList.push_back(L"AppleLowerFilter");
            std::vector<wchar_t> multiSz;
            for (const auto &item : lowerList) {
              multiSz.insert(multiSz.end(), item.begin(), item.end());
              multiSz.push_back(L'\0');
            }
            multiSz.push_back(L'\0');
            RegSetValueExW(hInst, L"LowerFilters", 0, REG_MULTI_SZ,
                           (const BYTE *)multiSz.data(), (DWORD)(multiSz.size() * sizeof(wchar_t)));
            any_modified = true;
            LogTether("Restored stock AppleLowerFilter on " + WideToUtf8(s + L"\\" + instName));
          }
        }
      }

      // 3. Clear any leftover CONFIGFLAG_REINSTALL (0x20) on composite parent or MI_00/MI_01 children
      if (is_composite_parent || CaseInsensitiveContains(s, L"MI_00") || CaseInsensitiveContains(s, L"MI_01")) {
        DWORD cfgFlags = 0, cfgType = 0, cfgSize = sizeof(DWORD);
        if (RegQueryValueExW(hInst, L"ConfigFlags", nullptr, &cfgType, (LPBYTE)&cfgFlags, &cfgSize) == ERROR_SUCCESS &&
            cfgType == REG_DWORD && (cfgFlags & 0x20)) {
          cfgFlags &= ~0x20u;
          RegSetValueExW(hInst, L"ConfigFlags", 0, REG_DWORD, (const BYTE *)&cfgFlags, sizeof(DWORD));
        }
      }

      RegCloseKey(hInst);
    }
    RegCloseKey(hDev);
  }

  RegCloseKey(hUsb);
  return any_modified;
}

bool IPhoneTetherManager::SetCdcUnionEnumerator(const std::wstring &phone_id, bool enable, bool *changed_out)
{
  if (changed_out) {
    *changed_out = false;
  }
  if (phone_id.empty()) {
    return false;
  }

  std::wstring enumKeyPath = L"SYSTEM\\CurrentControlSet\\Enum\\" + phone_id;
  HKEY hEnum = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, enumKeyPath.c_str(), 0, KEY_READ, &hEnum) != ERROR_SUCCESS) {
    return false;
  }

  wchar_t driverBuf[256] = {0};
  DWORD cbDriver = sizeof(driverBuf);
  DWORD dwType = 0;
  LSTATUS qStatus = RegQueryValueExW(hEnum, L"Driver", nullptr, &dwType, (LPBYTE)driverBuf, &cbDriver);
  RegCloseKey(hEnum);

  if (qStatus != ERROR_SUCCESS || (dwType != REG_SZ && dwType != REG_EXPAND_SZ) || !driverBuf[0]) {
    return false;
  }

  const std::wstring classKeyPath = BuildDriverSoftwareClassKeyPath(driverBuf);
  if (classKeyPath.empty()) {
    LogTether("SetCdcUnionEnumerator: ignoring unexpected Driver value [" + WideToUtf8(driverBuf) +
              "] for " + WideToUtf8(phone_id));
    return false;
  }

  HKEY hClass = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, classKeyPath.c_str(), 0, KEY_READ | KEY_SET_VALUE, &hClass) != ERROR_SUCCESS) {
    LogTether("SetCdcUnionEnumerator: failed to open " + WideToUtf8(classKeyPath));
    return false;
  }

  bool any_changed = false;
  if (enable) {
    // Match Microsoft inbox wmbclass_wmc_union.inf so usbccgp.sys invokes CdcEnumerator
    // for CDC Union functional descriptors (0x24 / 0x06), grouping MI_04+MI_05 into CDC_0D&MI_04
    // while leaving MI_00 (PTP) and MI_01 (AppleUsbMux) untouched.
    const BYTE desiredClass[3] = {0x02, 0x00, 0x00};
    BYTE curClass[16] = {0};
    DWORD curClassType = 0, curClassSize = sizeof(curClass);
    if (RegQueryValueExW(hClass, L"EnumeratorClass", nullptr, &curClassType, curClass, &curClassSize) != ERROR_SUCCESS ||
        curClassType != REG_BINARY || curClassSize != sizeof(desiredClass) ||
        memcmp(curClass, desiredClass, sizeof(desiredClass)) != 0) {
      if (RegSetValueExW(hClass, L"EnumeratorClass", 0, REG_BINARY, desiredClass, sizeof(desiredClass)) == ERROR_SUCCESS) {
        any_changed = true;
      }
    }

    const DWORD desiredFlag = 0x00000001u;
    DWORD curFlag = 0, curFlagType = 0, curFlagSize = sizeof(DWORD);
    if (RegQueryValueExW(hClass, L"EnumeratorFlag", nullptr, &curFlagType, (LPBYTE)&curFlag, &curFlagSize) != ERROR_SUCCESS ||
        curFlagType != REG_DWORD || curFlag != desiredFlag) {
      if (RegSetValueExW(hClass, L"EnumeratorFlag", 0, REG_DWORD, (const BYTE *)&desiredFlag, sizeof(DWORD)) == ERROR_SUCCESS) {
        any_changed = true;
      }
    }

    const DWORD desiredCdcFlags = 0x00010001u;
    DWORD curCdcFlags = 0, curCdcType = 0, curCdcSize = sizeof(DWORD);
    if (RegQueryValueExW(hClass, L"CdcFlags", nullptr, &curCdcType, (LPBYTE)&curCdcFlags, &curCdcSize) != ERROR_SUCCESS ||
        curCdcType != REG_DWORD || curCdcFlags != desiredCdcFlags) {
      if (RegSetValueExW(hClass, L"CdcFlags", 0, REG_DWORD, (const BYTE *)&desiredCdcFlags, sizeof(DWORD)) == ERROR_SUCCESS) {
        any_changed = true;
      }
    }

    cdc_enumerator_active_ = true;
    if (any_changed) {
      LogTether("Enabled session-only usbccgp CDC Union Enumerator (EnumeratorClass=02 00 00, EnumeratorFlag=1, CdcFlags=0x10001) in " +
                WideToUtf8(classKeyPath) + " for " + WideToUtf8(phone_id));
    }
  } else {
    if (RegDeleteValueW(hClass, L"EnumeratorClass") == ERROR_SUCCESS) {
      any_changed = true;
    }
    if (RegDeleteValueW(hClass, L"EnumeratorFlag") == ERROR_SUCCESS) {
      any_changed = true;
    }
    if (RegDeleteValueW(hClass, L"CdcFlags") == ERROR_SUCCESS) {
      any_changed = true;
    }
    if (any_changed) {
      LogTether("Removed session-only usbccgp CDC Union Enumerator values from " +
                WideToUtf8(classKeyPath) + " for " + WideToUtf8(phone_id));
    }
  }

  RegCloseKey(hClass);
  if (changed_out) {
    *changed_out = any_changed;
  }
  return true;
}

bool IPhoneTetherManager::ClearAllCdcUnionEnumerators()
{
  bool any_cleared = false;
  HKEY hUsb = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\USB", 0, KEY_READ, &hUsb) != ERROR_SUCCESS) {
    cdc_enumerator_active_ = false;
    return false;
  }

  wchar_t subName[256] = {0};
  DWORD index = 0;
  while (RegEnumKeyW(hUsb, index++, subName, 256) == ERROR_SUCCESS) {
    std::wstring s = subName;
    if (!IsAppleMobileCompositeId(s)) {
      continue;
    }
    std::wstring devKeyPath = L"SYSTEM\\CurrentControlSet\\Enum\\USB\\" + s;
    HKEY hDev = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, devKeyPath.c_str(), 0, KEY_READ, &hDev) != ERROR_SUCCESS) {
      continue;
    }

    wchar_t instName[256] = {0};
    DWORD instIdx = 0;
    while (RegEnumKeyW(hDev, instIdx++, instName, 256) == ERROR_SUCCESS) {
      std::wstring instId = L"USB\\" + s + L"\\" + instName;
      bool changed = false;
      SetCdcUnionEnumerator(instId, false, &changed);
      if (changed) {
        any_cleared = true;
      }
    }
    RegCloseKey(hDev);
  }
  RegCloseKey(hUsb);
  cdc_enumerator_active_ = false;
  return any_cleared;
}

bool IPhoneTetherManager::HasPresentAppleCdcUnionChild(uint16_t target_pid)
{
  ULONG len = 0;
  if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS || len <= 1) {
    return false;
  }

  std::vector<wchar_t> buffer(len);
  if (CM_Get_Device_ID_ListW(L"USB", buffer.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS) {
    return false;
  }

  for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
    std::wstring s = p;
    if (!IsAppleMobileChildId(s) || !CaseInsensitiveContains(s, L"CDC_0D")) {
      continue;
    }
    uint16_t pid = 0;
    if (target_pid != 0 && ExtractUsbPid(s, pid) && pid != target_pid) {
      continue;
    }
    DEVNODE dn = 0;
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)p, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
      ULONG st = 0, prob = 0;
      if (CM_Get_DevNode_Status(&st, &prob, dn, 0) == CR_SUCCESS) {
        return true;
      }
    }
  }
  return false;
}

bool IPhoneTetherManager::HasPresentAppleExtraConfigChildren(uint16_t target_pid)
{
  ULONG len = 0;
  if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS || len <= 1) {
    return false;
  }

  std::vector<wchar_t> buffer(len);
  if (CM_Get_Device_ID_ListW(L"USB", buffer.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS) {
    return false;
  }

  for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
    std::wstring s = p;
    if (!IsAppleMobileChildId(s)) {
      continue;
    }
    uint16_t pid = 0;
    if (target_pid != 0 && ExtractUsbPid(s, pid) && pid != target_pid) {
      continue;
    }
    if (!CaseInsensitiveContains(s, L"MI_02") &&
        !CaseInsensitiveContains(s, L"MI_03") &&
        !CaseInsensitiveContains(s, L"MI_04") &&
        !CaseInsensitiveContains(s, L"MI_05") &&
        !CaseInsensitiveContains(s, L"CDC_0D")) {
      continue;
    }
    DEVNODE dn = 0;
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)p, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
      ULONG st = 0, prob = 0;
      if (CM_Get_DevNode_Status(&st, &prob, dn, 0) == CR_SUCCESS) {
        return true;
      }
    }
  }
  return false;
}

bool IPhoneTetherManager::IsAppleDeviceVisibleInLibusb(uint16_t target_pid)
{
  if (!EnsureLibusbLoaded() || !fn_usb_find_busses || !fn_usb_find_devices || !fn_usb_get_busses) {
    return false;
  }
  fn_usb_find_busses();
  fn_usb_find_devices();
  struct usb_bus *busses = fn_usb_get_busses();
  for (struct usb_bus *bus = busses; bus; bus = bus->next) {
    for (struct usb_device *dev = bus->devices; dev; dev = dev->next) {
      if (dev->descriptor.idVendor == 0x05AC && IsAppleMobileDevicePid(dev->descriptor.idProduct)) {
        if (target_pid == 0 || dev->descriptor.idProduct == target_pid) {
          return true;
        }
      }
    }
  }
  return false;
}

void IPhoneTetherManager::RestartPresentAppleUsbmuxChild(uint16_t target_pid)
{
  ULONG len = 0;
  if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS || len <= 1) {
    return;
  }

  std::vector<wchar_t> buffer(len);
  if (CM_Get_Device_ID_ListW(L"USB", buffer.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS) {
    return;
  }

  for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
    std::wstring s = p;
    if (!IsAppleMobileChildId(s) || !CaseInsensitiveContains(s, L"MI_01")) {
      continue;
    }
    uint16_t pid = 0;
    if (target_pid != 0 && ExtractUsbPid(s, pid) && pid != target_pid) {
      continue;
    }
    DEVNODE dn = 0;
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)p, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
      LogTether("Restarting MI_01 (AppleUsbMux) child so running AMDS receives arrival notification: " + WideToUtf8(s));
      std::wstring cmd = L"pnputil.exe /restart-device \"" + s + L"\"";
      RunHiddenCommand(cmd);
      break;
    }
  }
}

bool IPhoneTetherManager::WaitForAppleMobileDevicePreflight(const std::wstring &phone_id, int timeout_ms)
{
  // AppleMobileDeviceService (usbmuxd on 127.0.0.1:27015) runs AMDevicePreflightOperation
  // (ValidatePair + TLS StartSession + USBHeartbeat) on USB attach, and ONLY publishes the
  // device in ListDevices AFTER preflight succeeds and iOS marks TrustedHostAttached=true.
  // Waiting here before re-enabling MI_00 (PTP) stops Windows WPD from opening PTP on an
  // unvalidated USB session and triggering repeated "Trust This Computer?" prompts.
  WSADATA wsa = {};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    return false;
  }

  const std::string target_id_utf8 = WideToUtf8(phone_id);
  const std::string req_xml =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
      "<plist version=\"1.0\"><dict>"
      "<key>ClientVersionString</key><string>obs-scrcpy-source</string>"
      "<key>MessageType</key><string>ListDevices</string>"
      "<key>ProgName</key><string>obs-scrcpy-source</string>"
      "</dict></plist>";

  const uint32_t header[4] = {
      static_cast<uint32_t>(16 + req_xml.size()),
      1u, // version 1 (plist)
      8u, // message type plist
      1u  // tag
  };

  bool amds_running = false;
  {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm) {
      SC_HANDLE svc = OpenServiceW(scm, L"Apple Mobile Device Service", SERVICE_QUERY_STATUS);
      if (svc) {
        SERVICE_STATUS_PROCESS ssp = {};
        DWORD bytesNeeded = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &bytesNeeded) &&
            (ssp.dwCurrentState == SERVICE_RUNNING || ssp.dwCurrentState == SERVICE_START_PENDING)) {
          amds_running = true;
        }
        CloseServiceHandle(svc);
      }
      CloseServiceHandle(scm);
    }
  }

  if (!amds_running) {
    WSACleanup();
    return false;
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  bool preflight_ok = false;

  while (std::chrono::steady_clock::now() < deadline) {
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock != INVALID_SOCKET) {
      DWORD ioTimeout = 800;
      setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&ioTimeout), sizeof(ioTimeout));
      setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&ioTimeout), sizeof(ioTimeout));

      sockaddr_in addr = {};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(27015);
      inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

      if (connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
        auto sendAll = [&](const char *buf, size_t len) -> bool {
          size_t off = 0;
          while (off < len) {
            int n = send(sock, buf + off, static_cast<int>(len - off), 0);
            if (n <= 0) return false;
            off += static_cast<size_t>(n);
          }
          return true;
        };
        auto recvAll = [&](char *buf, size_t len) -> bool {
          size_t off = 0;
          while (off < len) {
            int n = recv(sock, buf + off, static_cast<int>(len - off), 0);
            if (n <= 0) return false;
            off += static_cast<size_t>(n);
          }
          return true;
        };

        if (sendAll(reinterpret_cast<const char *>(header), sizeof(header)) &&
            sendAll(req_xml.data(), req_xml.size())) {
          uint32_t resp_hdr[4] = {};
          if (recvAll(reinterpret_cast<char *>(resp_hdr), sizeof(resp_hdr)) &&
              resp_hdr[0] >= 16 && resp_hdr[0] <= 1048576) {
            std::string resp_xml(resp_hdr[0] - 16, '\0');
            if (resp_xml.empty() || recvAll(&resp_xml[0], resp_xml.size())) {
              if (UsbmuxListDevicesContainsSerial(resp_xml, target_id_utf8)) {
                preflight_ok = true;
              }
            }
          }
        }
      }
      closesocket(sock);
    }

    if (preflight_ok) {
      LogTether("WaitForAppleMobileDevicePreflight: AMDS completed USB trust preflight for " + target_id_utf8);
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }

  if (!preflight_ok) {
    LogTether("WaitForAppleMobileDevicePreflight: timed out waiting for AMDS USB preflight (" +
              std::to_string(timeout_ms) + "ms); continuing stock PTP restore.");
  }

  WSACleanup();
  return preflight_ok;
}

void IPhoneTetherManager::EnablePresentAppleNcmChildren(uint16_t target_pid, bool disabled_only)
{
  ULONG len = 0;
  if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS || len <= 1) {
    return;
  }

  std::vector<wchar_t> buffer(len);
  if (CM_Get_Device_ID_ListW(L"USB", buffer.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS) {
    return;
  }

  for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
    std::wstring s = p;
    if (!IsAppleMobileChildId(s)) {
      continue;
    }
    uint16_t pid = 0;
    if (target_pid != 0 && ExtractUsbPid(s, pid) && pid != target_pid) {
      continue;
    }
    if (!CaseInsensitiveContains(s, L"CDC_0D") &&
        !CaseInsensitiveContains(s, L"MI_02") &&
        !CaseInsensitiveContains(s, L"MI_04")) {
      continue;
    }

    DEVNODE dn = 0;
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)p, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
      ULONG st = 0, prob = 0;
      if (CM_Get_DevNode_Status(&st, &prob, dn, 0) == CR_SUCCESS) {
        const bool should_enable = disabled_only
            ? (prob == CM_PROB_DISABLED)
            : ((st & DN_HAS_PROBLEM) || prob != 0);
        if (should_enable) {
          LogTether("Enabling NCM child devnode: " + WideToUtf8(s) + " (prob=" + std::to_string(prob) + ")");
          CM_Enable_DevNode(dn, 0);
          std::wstring enCmd = L"pnputil.exe /enable-device \"" + s + L"\"";
          RunHiddenCommand(enCmd);
        }
      }
    }
  }
}

bool IPhoneTetherManager::PerformModeSwitch(int target_mode, const std::wstring &phone_id, std::string &error_msg)
{
  if (!EnsureLibusbLoaded()) {
    error_msg = "libusb0.dll or filter driver is not available";
    return false;
  }

  uint16_t target_pid = 0;
  ExtractUsbPid(phone_id, target_pid);

  auto findAppleUsbDev = [&]() -> struct usb_device * {
    fn_usb_find_busses();
    fn_usb_find_devices();
    struct usb_bus *busses = fn_usb_get_busses();
    struct usb_device *fallback_dev = nullptr;
    for (struct usb_bus *bus = busses; bus; bus = bus->next) {
      for (struct usb_device *dev = bus->devices; dev; dev = dev->next) {
        if (dev->descriptor.idVendor == 0x05AC && IsAppleMobileDevicePid(dev->descriptor.idProduct)) {
          if (target_pid != 0) {
            if (dev->descriptor.idProduct == target_pid) {
              return dev;
            }
          } else if (!fallback_dev) {
            fallback_dev = dev;
          }
        }
      }
    }
    return fallback_dev;
  };

  // Attach session-only libusb0 UpperFilter to composite parent BEFORE setting config 4,
  // keeping AMDS paused across RestartDeviceNode -> SET_MODE 3 so AMDS is never aborted
  // mid-TLS-handshake and only runs ONE clean preflight once Config 5 arrives.
  ScopedAmdsPause startAmdsPause;
  struct usb_device *apple_dev = findAppleUsbDev();
  if (!apple_dev && target_mode == 3 && !phone_id.empty()) {
    DisablePhotoInterface();
    startAmdsPause.Pause("PerformModeSwitch(3)");
    if (EnsureLibusbFilterAttached(phone_id, false)) {
      apple_dev = findAppleUsbDev();
    }
  }

  if (!apple_dev) {
    error_msg = "Apple USB device not found through libusb filter";
    return false;
  }

  // Detect CDC-NCM config index dynamically ONLY when the device already exposes >=5 configurations
  // (never downgrade below kNcmIndex=4 in normal 4-configuration mode, where stock Hotspot/Ethernet
  // interfaces at index 2/3 would otherwise overwrite OriginalConfigurationValue and prevent config 5!).
  std::vector<uint8_t> cdc_ncm_indices;
  if (apple_dev->config && apple_dev->descriptor.bNumConfigurations >= 5) {
    for (uint8_t c = static_cast<uint8_t>(kNcmIndex);
         c < apple_dev->descriptor.bNumConfigurations; ++c) {
      const struct usb_config_descriptor &cfg = apple_dev->config[c];
      if (!cfg.interface) continue;
      for (uint8_t i = 0; i < cfg.bNumInterfaces; ++i) {
        const struct usb_interface &iface = cfg.interface[i];
        if (!iface.altsetting) continue;
        for (int a = 0; a < iface.num_altsetting; ++a) {
          if (iface.altsetting[a].bInterfaceClass == 0x02 &&
              iface.altsetting[a].bInterfaceSubClass == 0x0D) {
            cdc_ncm_indices.push_back(c);
          }
        }
      }
    }
  }
  const uint32_t desired_ncm_index = SelectAppleNcmConfigIndex(
      apple_dev->descriptor.bNumConfigurations, cdc_ncm_indices);

  bool cdc_enumerator_changed = false;
  if (target_mode == 3 && !phone_id.empty()) {
    // Guarantee session-only usbccgp CDC Union Enumerator is present in the Driver Software Key
    // BEFORE SET_MODE 3 triggers USB re-enumeration into Config 5 (even if libusb0 was already attached).
    SetCdcUnionEnumerator(phone_id, true, &cdc_enumerator_changed);
    LogTether("Setting USB composite config index: OriginalConfigurationValue=" +
              std::to_string(desired_ncm_index) + ", AltConfigurationValue=" +
              std::to_string(kSafeIndex));
    SetRegistryConfigIndex(phone_id, desired_ncm_index, kSafeIndex);
  }

  usb_dev_handle *handle = fn_usb_open(apple_dev);
  if (!handle) {
    error_msg = "Failed to open Apple USB handle";
    return false;
  }

  // GET_MODE: 0xC0, 0x45, 0, 0, 4 bytes
  char mode_buf[8] = {0};
  int ret = fn_usb_control_msg(handle, 0xC0, 0x45, 0, 0, mode_buf, 4, 1000);
  if (ret < 4) {
    fn_usb_close(handle);
    error_msg = "GET_MODE control transfer failed (device may be locked with passcode)";
    return false;
  }
  LogTether("GET_MODE (PID=0x" +
            ([&]() { std::ostringstream hs; hs << std::hex << apple_dev->descriptor.idProduct; return hs.str(); })() +
            ", bNumConfigurations=" + std::to_string((int)apple_dev->descriptor.bNumConfigurations) +
            ") returned ret=" + std::to_string(ret) +
            " bytes=[" + std::to_string((unsigned char)mode_buf[0]) + "," +
            std::to_string((unsigned char)mode_buf[1]) + "," +
            std::to_string((unsigned char)mode_buf[2]) + "," +
            std::to_string((unsigned char)mode_buf[3]) + "]");

  // If hardware is already in 5-config mode, check whether Config 5 is actually active with a
  // CDC-Union grouped child (CDC_0D). Never call RestartDeviceNode while healthy Config 5 is active,
  // because restarting the composite parent drops iOS back to Config 3 (nCfg=4).
  if ((mode_buf[0] == 5 || apple_dev->descriptor.bNumConfigurations >= 5) && target_mode == 3) {
    unsigned char active_cfg = 0;
    const int cfg_ret = fn_usb_control_msg(
        handle, 0x80, 0x08, 0, 0, reinterpret_cast<char *>(&active_cfg), 1, 1000);
    const bool has_cdc_union = HasPresentAppleCdcUnionChild(target_pid);
    LogTether("Device already exposes 5-config mode: GET_CONFIGURATION ret=" + std::to_string(cfg_ret) +
              " active_cfg=" + std::to_string((int)active_cfg) +
              " cdc_changed=" + (cdc_enumerator_changed ? "true" : "false") +
              " has_cdc_union=" + (has_cdc_union ? "true" : "false"));

    if (cfg_ret == 1 && active_cfg >= 5 && !cdc_enumerator_changed && has_cdc_union) {
      fn_usb_close(handle);
      LogTether("Config 5 and CDC-NCM union child already present; enabling NCM child without restarting parent...");
      EnablePresentAppleNcmChildren(target_pid);
      return true;
    }

    // Either EnumeratorClass was just written (usbccgp started without it), active_cfg < 5, or
    // usbccgp split MI_04/MI_05 without CDC_0D grouping. Drop cleanly to initial stock 4-config
    // mode via SET_MODE 1 (mode 2 is Valeria 5-config mode!) so the next retry runs SET_MODE 3
    // from clean 4-config mode and triggers fresh Config 5 enumeration.
    char reset_buf[4] = {0};
    const int reset_ret = fn_usb_control_msg(handle, 0xC0, 0x52, 0, 1, reset_buf, 1, 2000);
    fn_usb_close(handle);
    LogTether("Sent SET_MODE 1 (ret=" + std::to_string(reset_ret) +
              ", byte=" + std::to_string((int)reset_buf[0]) +
              ") to re-enumerate Config 5 with usbccgp CDC Union Enumerator.");
    if (reset_ret != 1 && !phone_id.empty()) {
      RestartDeviceNode(phone_id);
    }
    error_msg = "Re-enumerating Apple USB device with CDC-NCM union support";
    return false;
  }

  // SET_MODE: 0xC0, 0x52, 0, mode, 1 byte
  char set_buf[4] = {0};
  ret = fn_usb_control_msg(handle, 0xC0, 0x52, 0, target_mode, set_buf, 1, 2000);
  fn_usb_close(handle);

  LogTether("SET_MODE " + std::to_string(target_mode) + " returned ret=" + std::to_string(ret) + " byte=" + std::to_string((int)set_buf[0]));

  if (target_mode == 3 && (ret != 1 || set_buf[0] != 0)) {
    error_msg = "SET_MODE request rejected by device (passcode lock or Trust required)";
    return false;
  }

  return true;
}

static bool QueryAdaptersAddressesSafe(std::vector<BYTE> &buffer)
{
  ULONG outLen = 0;
  const ULONG flags = GAA_FLAG_INCLUDE_ALL_INTERFACES | GAA_FLAG_INCLUDE_GATEWAYS;
  GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &outLen);
  if (outLen == 0) outLen = 65536;
  buffer.resize(outLen);
  DWORD ret = ERROR_BUFFER_OVERFLOW;
  for (int attempt = 0; attempt < 3; ++attempt) {
    ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                               (PIP_ADAPTER_ADDRESSES)buffer.data(), &outLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
      buffer.resize(outLen);
      continue;
    }
    break;
  }
  return ret == NO_ERROR;
}

static std::wstring ReadAdapterPnPInstanceId(const char *adapterGuidName)
{
  if (!adapterGuidName || !*adapterGuidName) {
    return {};
  }
  std::wstring guidStr;
  for (const char *p = adapterGuidName; *p; ++p) {
    guidStr.push_back(static_cast<wchar_t>(*p));
  }
  std::wstring regPath =
      L"SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}\\" +
      guidStr + L"\\Connection";
  HKEY hKey = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, regPath.c_str(), 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
    return {};
  }
  wchar_t pnpId[512] = {0};
  DWORD cbData = sizeof(pnpId);
  DWORD dwType = 0;
  std::wstring result;
  if (RegQueryValueExW(hKey, L"PnPInstanceId", nullptr, &dwType, (LPBYTE)pnpId, &cbData) == ERROR_SUCCESS &&
      pnpId[0]) {
    result = pnpId;
  }
  RegCloseKey(hKey);
  return result;
}

static bool ParseAdapterGuidString(const std::string &guid_utf8, GUID &out_guid)
{
  out_guid = {};
  if (guid_utf8.empty()) {
    return false;
  }
  const std::wstring wide = Utf8ToWide(guid_utf8);
  return SUCCEEDED(CLSIDFromString(wide.c_str(), &out_guid));
}

static bool AdapterHasRoutableIpv4(const IP_ADAPTER_ADDRESSES *adapter)
{
  if (!adapter) {
    return false;
  }
  for (const IP_ADAPTER_UNICAST_ADDRESS *ua = adapter->FirstUnicastAddress; ua; ua = ua->Next) {
    if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) {
      continue;
    }
    const auto *sin = reinterpret_cast<const sockaddr_in *>(ua->Address.lpSockaddr);
    const uint32_t ip = ntohl(sin->sin_addr.s_addr);
    if (ip == 0) {
      continue;
    }
    // Exclude loopback (127.0.0.0/8) and APIPA link-local (169.254.0.0/16)
    if ((ip & 0xFF000000u) == 0x7F000000u || (ip & 0xFFFF0000u) == 0xA9FE0000u) {
      continue;
    }
    return true;
  }
  return false;
}

static bool IsPresentAppleAdapter(const char *adapterGuidName, const std::wstring &desc, uint16_t expected_pid, bool &matches_pid_out, bool &is_usbncm_out, bool &is_mi_04_out)
{
  matches_pid_out = false;
  is_usbncm_out = false;
  is_mi_04_out = false;

  std::wstring descLower = desc;
  for (auto &c : descLower) c = towlower(c);
  if (descLower.find(L"usbncm") != std::wstring::npos ||
      descLower.find(L"cdc ncm") != std::wstring::npos) {
    is_usbncm_out = true;
  }

  const std::wstring pnpStr = ReadAdapterPnPInstanceId(adapterGuidName);
  if (!pnpStr.empty()) {
    if (!IsAppleMobileChildId(pnpStr)) {
      return false;
    }

    // Verify the underlying USB NCM interface is physically present right now (filters out unplugged ghost adapters!)
    DEVNODE dn = 0;
    if (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)pnpStr.c_str(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
      return false;
    }
    ULONG st = 0, prob = 0;
    if (CM_Get_DevNode_Status(&st, &prob, dn, 0) != CR_SUCCESS) {
      return false;
    }

    if (CaseInsensitiveContains(pnpStr, L"MI_04")) {
      is_mi_04_out = true;
      is_usbncm_out = true;
    }

    uint16_t adapter_pid = 0;
    if (ExtractUsbPid(pnpStr, adapter_pid) && expected_pid != 0 && adapter_pid == expected_pid) {
      matches_pid_out = true;
    }
    return true;
  }

  if (descLower.find(L"apple") != std::wstring::npos) {
    return true;
  }

  return false;
}

bool IPhoneTetherManager::FindNcmAdapter(std::wstring &adapter_name, std::wstring &adapter_desc, std::string &adapter_guid, uint32_t &if_index, bool &is_up, uint16_t expected_pid)
{
  is_up = false;
  adapter_guid.clear();
  std::vector<BYTE> buffer;
  if (!QueryAdaptersAddressesSafe(buffer)) {
    return false;
  }

  PIP_ADAPTER_ADDRESSES pAddresses = (PIP_ADAPTER_ADDRESSES)buffer.data();

  uint32_t best_if_index = 0;
  std::wstring best_name;
  std::wstring best_desc;
  std::string best_guid;
  bool best_is_up = false;
  int best_score = -1;

  for (PIP_ADAPTER_ADDRESSES cur = pAddresses; cur; cur = cur->Next) {
    if (cur->IfType != IF_TYPE_ETHERNET_CSMACD) {
      continue;
    }
    if (cur->OperStatus == IfOperStatusNotPresent) {
      continue;
    }

    std::wstring desc = cur->Description ? cur->Description : L"";
    std::wstring name = cur->FriendlyName ? cur->FriendlyName : L"";

    bool matches_pid = false;
    bool is_usbncm = false;
    bool is_mi_04 = false;
    if (!IsPresentAppleAdapter(cur->AdapterName, desc, expected_pid, matches_pid, is_usbncm, is_mi_04)) {
      continue;
    }

    const bool up = (cur->OperStatus == IfOperStatusUp);
    int num = 1;
    size_t last_delim = name.find_last_of(L" #");
    if (last_delim != std::wstring::npos && last_delim + 1 < name.size()) {
      try {
        num = std::stoi(name.substr(last_delim + 1));
      } catch (...) {}
    }
    const int candidate_score =
        ComputeAppleNcmAdapterScore(matches_pid, up, is_usbncm, is_mi_04, num);

    if (best_score == -1 || candidate_score > best_score) {
      best_score = candidate_score;
      best_if_index = cur->IfIndex;
      best_name = name;
      best_desc = desc;
      best_guid = cur->AdapterName ? cur->AdapterName : "";
      best_is_up = up;
    }
  }

  if (best_if_index > 0) {
    adapter_name = best_name;
    adapter_desc = best_desc;
    adapter_guid = best_guid;
    if_index = best_if_index;
    is_up = best_is_up;
    const std::string log_key = WideToUtf8(adapter_name) + "|" + WideToUtf8(adapter_desc) +
                                "|" + std::to_string(if_index) + "|" + (best_is_up ? "1" : "0");
    if (log_key != last_logged_ncm_key_) {
      last_logged_ncm_key_ = log_key;
      LogTether("FindNcmAdapter found present Apple adapter: [" + WideToUtf8(adapter_name) +
                "] (" + WideToUtf8(adapter_desc) + ") IfIndex=" + std::to_string(if_index) +
                " is_up=" + (best_is_up ? "true" : "false"));
    }
    return true;
  }

  last_logged_ncm_key_.clear();
  return false;
}

bool IsValidReverseTetherUplink(const std::wstring &friendly_name,
                                const std::wstring &description,
                                const std::wstring &pnp_instance_id,
                                uint32_t if_type, uint32_t if_index,
                                uint32_t exclude_if_index)
{
  if (exclude_if_index != 0 && if_index == exclude_if_index) {
    return false;
  }
  if (if_type != IF_TYPE_ETHERNET_CSMACD && if_type != IF_TYPE_IEEE80211) {
    return false;
  }
  // Exclude any Apple mobile USB Ethernet / CDC-NCM interface (VID_05AC) by PnP ID
  // so non-Apple USB-C Ethernet dongles, docks, and Android USB-NCM uplinks that also
  // use Microsoft's generic "UsbNcm Host Device" driver remain valid wired uplinks!
  if (!pnp_instance_id.empty() && IsAppleMobileChildId(pnp_instance_id)) {
    return false;
  }

  std::wstring fLower = friendly_name;
  for (auto &c : fLower) c = towlower(c);
  std::wstring dLower = description;
  for (auto &c : dLower) c = towlower(c);

  const std::wstring blacklist[] = {
      L"apple", L"tailscale", L"zerotier",
      L"wireguard", L"openvpn", L"tap-", L"wintun", L"cisco", L"anyconnect",
      L"nordvpn", L"proton", L"warp", L"virtual", L"hyper-v",
      L"vmware", L"virtualbox", L"bluetooth", L"wi-fi direct",
      L"wan miniport", L"loopback", L"kernel debug", L"npcap",
      L"wsl", L"docker", L"vethernet", L"teredo", L"isatap", L"6to4"
  };

  for (const auto &bad : blacklist) {
    if (fLower.find(bad) != std::wstring::npos || dLower.find(bad) != std::wstring::npos) {
      return false;
    }
  }

  return true;
}

bool IPhoneTetherManager::FindActiveUplink(std::wstring &uplink_name, std::string &uplink_guid, uint32_t &uplink_if_index, uint32_t exclude_if_index)
{
  uplink_guid.clear();
  // 1. Try GetBestRoute to 8.8.8.8 to find current primary internet uplink
  uint32_t target_if = 0;
  MIB_IPFORWARDROW route = {};
  in_addr destAddr = {};
  inet_pton(AF_INET, "8.8.8.8", &destAddr);
  if (GetBestRoute(destAddr.s_addr, 0, &route) == NO_ERROR) {
    target_if = route.dwForwardIfIndex;
  }

  std::vector<BYTE> buffer;
  if (!QueryAdaptersAddressesSafe(buffer)) {
    return false;
  }

  PIP_ADAPTER_ADDRESSES pAddresses = (PIP_ADAPTER_ADDRESSES)buffer.data();

  // 1. If best route points to a valid non-Apple physical/USB wired or Wi-Fi uplink, use it
  if (target_if > 0) {
    for (PIP_ADAPTER_ADDRESSES cur = pAddresses; cur; cur = cur->Next) {
      if (cur->IfIndex == target_if && cur->OperStatus == IfOperStatusUp) {
        std::wstring name = cur->FriendlyName ? cur->FriendlyName : L"";
        std::wstring desc = cur->Description ? cur->Description : L"";
        std::wstring pnp = ReadAdapterPnPInstanceId(cur->AdapterName);
        if (IsValidReverseTetherUplink(name, desc, pnp, cur->IfType, cur->IfIndex, exclude_if_index)) {
          uplink_name = name;
          uplink_guid = cur->AdapterName ? cur->AdapterName : "";
          uplink_if_index = target_if;
          const std::string ukey = "route|" + WideToUtf8(uplink_name) + "|" + std::to_string(target_if);
          if (ukey != last_logged_uplink_key_) {
            last_logged_uplink_key_ = ukey;
            LogTether("FindActiveUplink matched default route uplink: [" + WideToUtf8(uplink_name) +
                      "] (" + WideToUtf8(desc) + ") IfIndex=" + std::to_string(target_if));
          }
          return true;
        }
      }
    }
  }

  // 2. Fallback: Search all UP physical/USB wired & Wi-Fi adapters, prioritizing gateway + routable IPv4
  uint32_t best_if = 0;
  std::wstring best_name, best_desc;
  std::string best_guid;
  int best_score = -1;

  for (PIP_ADAPTER_ADDRESSES cur = pAddresses; cur; cur = cur->Next) {
    if (cur->OperStatus == IfOperStatusUp) {
      std::wstring name = cur->FriendlyName ? cur->FriendlyName : L"";
      std::wstring desc = cur->Description ? cur->Description : L"";
      std::wstring pnp = ReadAdapterPnPInstanceId(cur->AdapterName);
      if (IsValidReverseTetherUplink(name, desc, pnp, cur->IfType, cur->IfIndex, exclude_if_index)) {
        const bool has_gw = (cur->FirstGatewayAddress != nullptr);
        const bool has_routable_ip = AdapterHasRoutableIpv4(cur);
        if (!has_gw && !has_routable_ip) {
          continue;
        }
        int score = 0;
        if (has_gw) {
          score += 100;
        }
        if (has_routable_ip) {
          score += 50;
        }
        if (cur->IfType == IF_TYPE_ETHERNET_CSMACD) {
          score += 10;
        } else if (cur->IfType == IF_TYPE_IEEE80211) {
          score += 5;
        }
        if (score > best_score) {
          best_score = score;
          best_if = cur->IfIndex;
          best_name = name;
          best_desc = desc;
          best_guid = cur->AdapterName ? cur->AdapterName : "";
        }
      }
    }
  }

  if (best_if > 0) {
    uplink_name = best_name;
    uplink_guid = best_guid;
    uplink_if_index = best_if;
    const std::string ukey = "best|" + WideToUtf8(uplink_name) + "|" + std::to_string(best_if);
    if (ukey != last_logged_uplink_key_) {
      last_logged_uplink_key_ = ukey;
      LogTether("FindActiveUplink selected best physical uplink: [" + WideToUtf8(uplink_name) +
                "] (" + WideToUtf8(best_desc) + ") IfIndex=" + std::to_string(best_if) +
                " score=" + std::to_string(best_score));
    }
    return true;
  }

  last_logged_uplink_key_.clear();
  return false;
}

static CLSID GetHNetShareClsid()
{
  CLSID clsid = {};
  if (FAILED(CLSIDFromProgID(L"HNetCfg.HNetShare", &clsid))) {
    // Known CLSID {5C63C1AD-3956-4FF8-8486-40034758315B} for hnetcfg.dll
    clsid = {0x5C63C1AD, 0x3956, 0x4FF8, {0x84, 0x86, 0x40, 0x03, 0x47, 0x58, 0x31, 0x5B}};
  }
  return clsid;
}

bool IPhoneTetherManager::ConfigureIcs(const std::wstring &uplink_name, const std::string &uplink_guid, const std::wstring &ncm_name, const std::string &ncm_guid, std::string &error_msg)
{
  GUID desired_uplink_guid = {};
  GUID desired_ncm_guid = {};
  const bool has_uplink_guid = ParseAdapterGuidString(uplink_guid, desired_uplink_guid);
  const bool has_ncm_guid = ParseAdapterGuidString(ncm_guid, desired_ncm_guid);

  HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  bool co_inited = SUCCEEDED(hr);

  CoInitializeSecurity(
      nullptr,
      -1,
      nullptr,
      nullptr,
      RPC_C_AUTHN_LEVEL_DEFAULT,
      RPC_C_IMP_LEVEL_IMPERSONATE,
      nullptr,
      EOAC_NONE,
      nullptr);

  INetSharingManager *pNetShareMgr = nullptr;
  hr = CoCreateInstance(GetHNetShareClsid(), nullptr, CLSCTX_ALL, IID_INetSharingManager, (void **)&pNetShareMgr);
  if (FAILED(hr) || !pNetShareMgr) {
    error_msg = "CoCreateInstance(HNetCfg.HNetShare) failed (requires elevation)";
    if (co_inited) CoUninitialize();
    return false;
  }

  INetConnection *uplinkConn = nullptr;
  INetConnection *ncmConn = nullptr;
  std::wstring target_ncm_name = ncm_name;

  // ICS indexing can take a few seconds after NCM mode switch: retry up to 15 times
  for (int attempt = 0; attempt < 15; ++attempt) {
    if (attempt > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }

    INetSharingEveryConnectionCollection *pCollection = nullptr;
    hr = pNetShareMgr->get_EnumEveryConnection(&pCollection);
    if (FAILED(hr) || !pCollection) {
      continue;
    }

    IEnumVARIANT *pEnum = nullptr;
    hr = pCollection->get__NewEnum((IUnknown **)&pEnum);
    if (FAILED(hr) || !pEnum) {
      pCollection->Release();
      continue;
    }

    VARIANT var;
    VariantInit(&var);
    std::vector<std::pair<INetConnection *, NETCON_PROPERTIES *>> activeList;

    while (pEnum->Next(1, &var, nullptr) == S_OK) {
      if (var.vt == VT_UNKNOWN || var.vt == VT_DISPATCH) {
        INetConnection *pConn = nullptr;
        if (SUCCEEDED(var.punkVal->QueryInterface(IID_INetConnection, (void **)&pConn)) && pConn) {
          NETCON_PROPERTIES *pProps = nullptr;
          if (SUCCEEDED(pConn->GetProperties(&pProps)) && pProps) {
            activeList.push_back({pConn, pProps});
          } else {
            pConn->Release();
          }
        }
      }
      VariantClear(&var);
    }
    pEnum->Release();
    pCollection->Release();

    LogTether("ConfigureIcs attempt " + std::to_string(attempt + 1) + " scanning " +
              std::to_string(activeList.size()) + " ICS connections. Target uplink=[" +
              WideToUtf8(uplink_name) + "] (" + uplink_guid + "), target ncm=[" +
              WideToUtf8(ncm_name) + "] (" + ncm_guid + ")");
    for (auto &item : activeList) {
      std::wstring cName = item.second->pszwName ? item.second->pszwName : L"";
      std::wstring dName = item.second->pszwDeviceName ? item.second->pszwDeviceName : L"";
      LogTether("  ICS conn: [" + WideToUtf8(cName) + "] Device: [" + WideToUtf8(dName) + "]");
    }

    // Pass 1: Exact Adapter GUID Match (100% unambiguous even when both uplink and iPhone use UsbNcm)
    for (auto &item : activeList) {
      std::wstring cName = item.second->pszwName ? item.second->pszwName : L"";
      if (!uplinkConn && has_uplink_guid && IsEqualGUID(item.second->guidId, desired_uplink_guid)) {
        uplinkConn = item.first;
        uplinkConn->AddRef();
        LogTether("  Matched uplinkConn (GUID): [" + WideToUtf8(cName) + "]");
      }
      if (!ncmConn && has_ncm_guid && IsEqualGUID(item.second->guidId, desired_ncm_guid)) {
        ncmConn = item.first;
        ncmConn->AddRef();
        target_ncm_name = cName;
        LogTether("  Matched ncmConn (GUID): [" + WideToUtf8(cName) + "]");
      }
    }

    // Pass 2: Exact Name Match (never colliding uplinkConn and ncmConn)
    if (!uplinkConn || !ncmConn) {
      for (auto &item : activeList) {
        std::wstring cName = item.second->pszwName ? item.second->pszwName : L"";
        if (!uplinkConn && item.first != ncmConn && _wcsicmp(cName.c_str(), uplink_name.c_str()) == 0) {
          uplinkConn = item.first;
          uplinkConn->AddRef();
          LogTether("  Matched uplinkConn (exact name): [" + WideToUtf8(cName) + "]");
        }
        if (!ncmConn && item.first != uplinkConn && _wcsicmp(cName.c_str(), ncm_name.c_str()) == 0) {
          ncmConn = item.first;
          ncmConn->AddRef();
          target_ncm_name = cName;
          LogTether("  Matched ncmConn (exact name): [" + WideToUtf8(cName) + "]");
        }
      }
    }

    // Pass 3: Apple-only device fallback for ncmConn (never match generic non-Apple UsbNcm uplinks!)
    if (!ncmConn) {
      for (auto &item : activeList) {
        if (item.first == uplinkConn) {
          continue;
        }
        std::wstring cName = item.second->pszwName ? item.second->pszwName : L"";
        std::wstring dName = item.second->pszwDeviceName ? item.second->pszwDeviceName : L"";
        if (CaseInsensitiveContains(dName, L"apple mobile device ethernet") ||
            (CaseInsensitiveContains(dName, L"apple") && CaseInsensitiveContains(dName, L"ethernet"))) {
          ncmConn = item.first;
          ncmConn->AddRef();
          target_ncm_name = cName;
          LogTether("  Matched ncmConn (Apple device fallback): [" + WideToUtf8(cName) + "] (" + WideToUtf8(dName) + ")");
          break;
        }
      }
    }

    // Clean up properties and references in activeList
    for (auto &item : activeList) {
      CoTaskMemFree(item.second->pszwName);
      CoTaskMemFree(item.second->pszwDeviceName);
      CoTaskMemFree(item.second);
      item.first->Release();
    }

    if (uplinkConn && ncmConn && uplinkConn != ncmConn) {
      break;
    }

    if (uplinkConn) {
      uplinkConn->Release();
      uplinkConn = nullptr;
    }
    if (ncmConn) {
      ncmConn->Release();
      ncmConn = nullptr;
    }
  }

  if (!uplinkConn || !ncmConn || uplinkConn == ncmConn) {
    if (uplinkConn) uplinkConn->Release();
    if (ncmConn) ncmConn->Release();
    pNetShareMgr->Release();
    error_msg = "Could not locate matching network adapters in ICS";
    LogTether("ConfigureIcs failed: " + error_msg);
    if (co_inited) CoUninitialize();
    return false;
  }

  // Clear existing sharing on other connections
  INetSharingEveryConnectionCollection *pCheckCol = nullptr;
  if (SUCCEEDED(pNetShareMgr->get_EnumEveryConnection(&pCheckCol)) && pCheckCol) {
    IEnumVARIANT *pCheckEnum = nullptr;
    if (SUCCEEDED(pCheckCol->get__NewEnum((IUnknown **)&pCheckEnum)) && pCheckEnum) {
      VARIANT v;
      VariantInit(&v);
      while (pCheckEnum->Next(1, &v, nullptr) == S_OK) {
        if (v.vt == VT_UNKNOWN || v.vt == VT_DISPATCH) {
          INetConnection *pC = nullptr;
          if (SUCCEEDED(v.punkVal->QueryInterface(IID_INetConnection, (void **)&pC)) && pC) {
            INetSharingConfiguration *pCfg = nullptr;
            if (SUCCEEDED(pNetShareMgr->get_INetSharingConfigurationForINetConnection(pC, &pCfg)) && pCfg) {
              VARIANT_BOOL isShared = VARIANT_FALSE;
              if (SUCCEEDED(pCfg->get_SharingEnabled(&isShared)) && isShared == VARIANT_TRUE) {
                pCfg->DisableSharing();
              }
              pCfg->Release();
            }
            pC->Release();
          }
        }
        VariantClear(&v);
      }
      pCheckEnum->Release();
    }
    pCheckCol->Release();
  }

  auto hrToHex = [](HRESULT h) {
    std::ostringstream ss;
    ss << "0x" << std::uppercase << std::hex << static_cast<uint32_t>(h);
    return ss.str();
  };

  // Configure Public sharing on Uplink
  HRESULT hrPub = E_FAIL;
  INetSharingConfiguration *pUplinkConfig = nullptr;
  if (SUCCEEDED(pNetShareMgr->get_INetSharingConfigurationForINetConnection(uplinkConn, &pUplinkConfig)) && pUplinkConfig) {
    hrPub = pUplinkConfig->EnableSharing(tagSHARINGCONNECTIONTYPE::ICSSHARINGTYPE_PUBLIC);
    pUplinkConfig->Release();
  }

  // Configure Private sharing on iPhone NCM adapter
  HRESULT hrPriv = E_FAIL;
  INetSharingConfiguration *pNcmConfig = nullptr;
  if (SUCCEEDED(pNetShareMgr->get_INetSharingConfigurationForINetConnection(ncmConn, &pNcmConfig)) && pNcmConfig) {
    hrPriv = pNcmConfig->EnableSharing(tagSHARINGCONNECTIONTYPE::ICSSHARINGTYPE_PRIVATE);
    pNcmConfig->Release();
  }

  uplinkConn->Release();
  ncmConn->Release();
  pNetShareMgr->Release();

  if (FAILED(hrPub) || FAILED(hrPriv)) {
    error_msg = "Windows ICS EnableSharing failed (public=" + hrToHex(hrPub) +
                ", private=" + hrToHex(hrPriv) + ")";
    LogTether("ConfigureIcs failed for [" + WideToUtf8(uplink_name) + "] -> [" +
              WideToUtf8(target_ncm_name) + "]: " + error_msg);
    if (co_inited) CoUninitialize();
    return false;
  }

  LogTether("ConfigureIcs succeeded: shared [" + WideToUtf8(uplink_name) +
            "] -> [" + WideToUtf8(target_ncm_name) + "]");

  // Bounce link so iOS DHCP client re-requests lease immediately
  std::wstring bounceCmd = L"netsh.exe interface set interface name=\"" + target_ncm_name + L"\" admin=disable";
  RunHiddenCommand(bounceCmd);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  bounceCmd = L"netsh.exe interface set interface name=\"" + target_ncm_name + L"\" admin=enable";
  RunHiddenCommand(bounceCmd);

  if (co_inited) CoUninitialize();
  return true;
}

bool IPhoneTetherManager::DisableAllIcs(std::string &error_msg)
{
  HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  bool co_inited = SUCCEEDED(hr);

  INetSharingManager *pNetShareMgr = nullptr;
  hr = CoCreateInstance(GetHNetShareClsid(), nullptr, CLSCTX_ALL, IID_INetSharingManager, (void **)&pNetShareMgr);
  if (FAILED(hr) || !pNetShareMgr) {
    error_msg = "CoCreateInstance failed for ICS teardown";
    if (co_inited) CoUninitialize();
    return false;
  }

  INetSharingEveryConnectionCollection *pCollection = nullptr;
  if (SUCCEEDED(pNetShareMgr->get_EnumEveryConnection(&pCollection)) && pCollection) {
    IEnumVARIANT *pEnum = nullptr;
    if (SUCCEEDED(pCollection->get__NewEnum((IUnknown **)&pEnum)) && pEnum) {
      VARIANT var;
      VariantInit(&var);
      while (pEnum->Next(1, &var, nullptr) == S_OK) {
        if (var.vt == VT_UNKNOWN || var.vt == VT_DISPATCH) {
          INetConnection *pConn = nullptr;
          if (SUCCEEDED(var.punkVal->QueryInterface(IID_INetConnection, (void **)&pConn)) && pConn) {
            INetSharingConfiguration *pConfig = nullptr;
            if (SUCCEEDED(pNetShareMgr->get_INetSharingConfigurationForINetConnection(pConn, &pConfig)) && pConfig) {
              VARIANT_BOOL isEnabled = VARIANT_FALSE;
              if (SUCCEEDED(pConfig->get_SharingEnabled(&isEnabled)) && isEnabled == VARIANT_TRUE) {
                pConfig->DisableSharing();
              }
              pConfig->Release();
            }
            pConn->Release();
          }
        }
        VariantClear(&var);
      }
      pEnum->Release();
    }
    pCollection->Release();
  }
  pNetShareMgr->Release();

  if (co_inited) CoUninitialize();
  return true;
}

bool IPhoneTetherManager::QueryLease(uint32_t if_index, std::string &leased_ip)
{
  PMIB_IPNET_TABLE2 pTable = nullptr;
  if (GetIpNetTable2(AF_INET, &pTable) != NO_ERROR || !pTable) {
    return false;
  }

  for (ULONG i = 0; i < pTable->NumEntries; ++i) {
    const MIB_IPNET_ROW2 &row = pTable->Table[i];
    if (row.InterfaceIndex == if_index) {
      char ipStr[64] = {0};
      sockaddr_in *sin = (sockaddr_in *)&row.Address;
      inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr));

      // Check if address belongs to 192.168.137.x and is not .1 or .255
      std::string ip = ipStr;
      if (ip.rfind("192.168.137.", 0) == 0 && ip != "192.168.137.1" && ip != "192.168.137.255") {
        if (row.PhysicalAddressLength == 6 &&
            !(row.PhysicalAddress[0] == 0 && row.PhysicalAddress[1] == 0 &&
              row.PhysicalAddress[2] == 0 && row.PhysicalAddress[3] == 0)) {
          leased_ip = ip;
          FreeMibTable(pTable);
          return true;
        }
      }
    }
  }

  FreeMibTable(pTable);
  return false;
}

void IPhoneTetherManager::QueryLinkStats(uint32_t if_index, uint64_t &rx_bytes, uint64_t &tx_bytes)
{
  MIB_IF_ROW2 row = {};
  row.InterfaceIndex = if_index;
  if (GetIfEntry2(&row) == NO_ERROR) {
    rx_bytes = row.InOctets;
    tx_bytes = row.OutOctets;
  }
}

void IPhoneTetherManager::MonitorLoop()
{
  LogTether("Background monitor loop started.");
  int loop_count = 0;

  while (monitor_running_) {
    ++loop_count;

    // 1. Detect if an iPhone or iPad is physically connected via USB
    std::wstring phone_id, phone_name;
    if (!FindIPhoneDevice(phone_id, phone_name)) {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        monitor_state_ = TetherMonitorState::Disconnected;
        last_error_ = target_phone_id_.empty()
            ? "No iPhone or iPad detected on USB. Connect cable & unlock screen."
            : "Selected Apple device not detected on USB. Connect cable & unlock screen.";
        running_ = false;
        current_phone_id_.clear();
        current_phone_name_.clear();
        current_adapter_name_.clear();
        current_adapter_if_index_ = 0;
        configured_uplink_if_index_ = 0;
        configured_ncm_if_index_ = 0;
        current_leased_ip_.clear();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1000));
      continue;
    }

    uint16_t active_pid = 0;
    ExtractUsbPid(phone_id, active_pid);

    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      current_phone_id_ = phone_id;
      current_phone_name_ = phone_name;
    }

    // 1b. Ensure composite device is healthy (clear any Code 10 / CM_PROB_FAILED_START)
    if (!EnsureDeviceHealthy(phone_id)) {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        monitor_state_ = TetherMonitorState::SwitchingMode;
        last_error_ = "Recovering " + WideToUtf8(phone_name) + " USB device state...";
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1000));
      continue;
    }

    // 2. Check if Apple NCM adapter for this connected device is present AND active
    std::wstring ncm_name, ncm_desc;
    std::string ncm_guid;
    uint32_t ncm_if_index = 0;
    bool is_ncm_up = false;
    bool has_ncm = FindNcmAdapter(ncm_name, ncm_desc, ncm_guid, ncm_if_index, is_ncm_up, active_pid);

    if (!has_ncm || !is_ncm_up) {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        monitor_state_ = TetherMonitorState::SwitchingMode;
        last_error_.clear();
      }

      LogTether("Apple NCM adapter not active for " + WideToUtf8(phone_name) + " [" + WideToUtf8(phone_id) +
                "] (has_ncm=" + std::to_string(has_ncm) +
                ", is_up=" + std::to_string(is_ncm_up) + "). Performing mode switch sequence...");

      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        ++mode_switch_attempts_;
      }

      std::string mode_err;
      if (!PerformModeSwitch(3, phone_id, mode_err)) {
        LogTether("PerformModeSwitch(3) failed: " + mode_err);
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          if (mode_err.find("passcode") != std::string::npos || mode_err.find("rejected") != std::string::npos) {
            monitor_state_ = TetherMonitorState::WaitingTrust;
            last_error_ = "Action Required: Unlock " + WideToUtf8(phone_name) + " & tap 'Trust This Computer'";
          } else {
            monitor_state_ = TetherMonitorState::SwitchingMode;
            last_error_ = "USB Mode switch in progress (" + mode_err + ")...";
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        continue;
      }

      // Allow iPhone/iPad hardware to re-enumerate on USB and Windows PnP to install/start UsbNcm (up to 12 seconds).
      // Never restart the composite parent node while Config 5 is enumerating — doing so drops iOS out of Config 5
      // back to Config 3 (nCfg=4) and aborts first-time usbncm.inf binding on CDC_0D&MI_04.
      LogTether("SET_MODE 3 sent. Waiting up to 12s for Apple CDC-NCM (MI_04) adapter to enumerate and come Up...");
      for (int i = 0; i < 24 && monitor_running_; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (FindNcmAdapter(ncm_name, ncm_desc, ncm_guid, ncm_if_index, is_ncm_up, active_pid) && is_ncm_up) {
          has_ncm = true;
          break;
        }
        if (i == 8 && monitor_running_) {
          LogTether("Apple NCM adapter not yet Up after 4.5s; checking disabled NCM child devnodes...");
          EnablePresentAppleNcmChildren(active_pid, true);
        }
      }

      // If NCM adapter still not active, enable any problematic child NCM functions for this PID and poll 3s
      if ((!has_ncm || !is_ncm_up) && monitor_running_) {
        LogTether("Apple NCM adapter not yet Up after 12s. Checking any disabled/failed NCM child devnodes...");
        EnablePresentAppleNcmChildren(active_pid, false);
        for (int i = 0; i < 6 && monitor_running_; ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(500));
          if (FindNcmAdapter(ncm_name, ncm_desc, ncm_guid, ncm_if_index, is_ncm_up, active_pid) && is_ncm_up) {
            has_ncm = true;
            break;
          }
        }
      }

      if (!has_ncm || !is_ncm_up) {
        LogTether("Apple NCM adapter did not come up after 15s. Sending SET_MODE 1 (initial stock mode) and resetting registry to safe index 2.");
        std::string reset_err;
        PerformModeSwitch(1, phone_id, reset_err);
        SetRegistryConfigIndex(phone_id, kSafeIndex, 0);
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          monitor_state_ = TetherMonitorState::Error;
          last_error_ = "USB Ethernet did not respond on " + WideToUtf8(phone_name) + ". Please unlock screen & reconnect USB cable.";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        continue;
      }
    }

    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      current_adapter_name_ = ncm_name;
      current_adapter_if_index_ = ncm_if_index;
    }

    // Disable photo interface while tethering is active to suppress photo access popups completely!
    DisablePhotoInterface();

    // Ensure adapter is enabled
    std::wstring enableCmd = L"netsh.exe interface set interface name=\"" + ncm_name + L"\" admin=enable";
    RunHiddenCommand(enableCmd);

    // 4. Find active internet uplink (wired Ethernet, USB Ethernet/NCM, or Wi-Fi)
    std::wstring uplink_name;
    std::string uplink_guid;
    uint32_t uplink_if_index = 0;
    if (!FindActiveUplink(uplink_name, uplink_guid, uplink_if_index, ncm_if_index)) {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        monitor_state_ = TetherMonitorState::Error;
        last_error_ = "No active internet connection (Wi-Fi / Ethernet) found on PC to share";
        configured_uplink_if_index_ = 0;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2000));
      continue;
    }

    bool need_ics_configure = false;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      current_uplink_name_ = uplink_name;
      need_ics_configure = !running_ ||
                           uplink_if_index != configured_uplink_if_index_ ||
                           ncm_if_index != configured_ncm_if_index_;
    }

    // 5. Configure (or reconfigure on live uplink change) Windows ICS
    if (need_ics_configure) {
      if (running_) {
        LogTether("Active uplink or Apple NCM adapter changed (uplink " +
                  std::to_string(configured_uplink_if_index_) + " -> " +
                  std::to_string(uplink_if_index) + " [" + WideToUtf8(uplink_name) +
                  "], ncm " + std::to_string(configured_ncm_if_index_) + " -> " +
                  std::to_string(ncm_if_index) + "); reconfiguring ICS...");
      }
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        monitor_state_ = TetherMonitorState::ConfiguringIcs;
        current_leased_ip_.clear();
      }

      std::string ics_err;
      if (!ConfigureIcs(uplink_name, uplink_guid, ncm_name, ncm_guid, ics_err)) {
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          monitor_state_ = TetherMonitorState::Error;
          last_error_ = ics_err;
          running_ = false;
          configured_uplink_if_index_ = 0;
          configured_ncm_if_index_ = 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        continue;
      }

      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        running_ = true;
        was_active_ = true;
        configured_uplink_if_index_ = uplink_if_index;
        configured_ncm_if_index_ = ncm_if_index;
      }
    }

    // 6. Active state: query DHCP lease and link stats
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (current_leased_ip_.empty()) {
        monitor_state_ = TetherMonitorState::WaitingDhcp;
        QueryLease(ncm_if_index, current_leased_ip_);
      } else {
        monitor_state_ = TetherMonitorState::Active;
        last_error_.clear();
      }
    }

    // Update throughput stats
    uint64_t cur_rx = 0, cur_tx = 0;
    QueryLinkStats(ncm_if_index, cur_rx, cur_tx);
    uint64_t now_ns = GetCurrentTimeNs();
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (last_stats_time_ns_ > 0 && now_ns > last_stats_time_ns_) {
        double dt_sec = (now_ns - last_stats_time_ns_) / 1e9;
        if (dt_sec >= 0.5) {
          if (cur_rx >= last_rx_bytes_) {
            cur_rx_speed_kbps_ = (uint32_t)((cur_rx - last_rx_bytes_) / (dt_sec * 1024.0));
          }
          if (cur_tx >= last_tx_bytes_) {
            cur_tx_speed_kbps_ = (uint32_t)((cur_tx - last_tx_bytes_) / (dt_sec * 1024.0));
          }
          last_rx_bytes_ = cur_rx;
          last_tx_bytes_ = cur_tx;
          last_stats_time_ns_ = now_ns;
        }
      } else {
        last_rx_bytes_ = cur_rx;
        last_tx_bytes_ = cur_tx;
        last_stats_time_ns_ = now_ns;
      }
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
  }

  LogTether("Background monitor loop ended.");
}

bool IPhoneTetherManager::StartShare(std::string &error_msg)
{
  if (monitor_running_) {
    return true;
  }

  monitor_running_ = true;
  monitor_state_ = TetherMonitorState::SwitchingMode;
  last_error_.clear();

  if (monitor_thread_.joinable()) {
    monitor_thread_.join();
  }
  monitor_thread_ = std::thread(&IPhoneTetherManager::MonitorLoop, this);

  // Wait briefly (up to 2 seconds) for initial monitor loop status
  for (int i = 0; i < 20 && monitor_running_; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (monitor_state_ == TetherMonitorState::Active) {
      return true;
    }
    if (monitor_state_ == TetherMonitorState::WaitingTrust || monitor_state_ == TetherMonitorState::Disconnected) {
      break;
    }
  }

  return true;
}

bool IPhoneTetherManager::StopShare(bool full_revert, std::string &error_msg)
{
  LogTether("StopShare called. Reverting Apple USB stack to stock Apple defaults...");

  monitor_running_ = false;
  if (monitor_thread_.joinable()) {
    monitor_thread_.join();
  }

  std::wstring active_phone_id;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    active_phone_id = current_phone_id_;
  }
  if (active_phone_id.empty()) {
    std::wstring temp_name;
    FindIPhoneDevice(active_phone_id, temp_name);
  }

  uint16_t active_pid = 0;
  ExtractUsbPid(active_phone_id, active_pid);

  // 1. Disable all ICS network sharing
  DisableAllIcs(error_msg);

  // 2. Check if NCM adapter is currently active
  std::wstring ncm_name, ncm_desc;
  std::string ncm_guid;
  uint32_t ncm_if = 0;
  bool ncm_up = false;
  const bool had_ncm = FindNcmAdapter(ncm_name, ncm_desc, ncm_guid, ncm_if, ncm_up, active_pid);

  // 3. Keep ALL live & phantom MI_00 (PTP) devnodes disabled across SET_MODE 1 and
  //    stock USB re-enumeration so Windows WPD never opens a PTP session before AMDS
  //    completes trust validation (which otherwise triggers "Trust This Computer?" on disengage!).
  if (!active_phone_id.empty()) {
    DisablePhotoInterface();
  }

  // 4. Restore stock Apple Device Parameters (OriginalConfigurationValue=2, AltConfigurationValue=0),
  //    remove session-only usbccgp CDC Union Enumerator values, and remove libusb0 from UpperFilters
  //    BEFORE sending SET_MODE 1. Because libusb0.sys remains loaded in the currently running stack
  //    until USB bus disconnect, SET_MODE 1 (initial stock 4-config mode — NOT mode 2 Valeria!)
  //    triggers a clean hardware USB reconnect straight into 100% stock Apple mode with ZERO libusb0,
  //    ZERO extra Config 5 children (MI_02..MI_05), and WITHOUT stopping Apple Mobile Device Service!
  RemoveAllRegistryConfigIndices(full_revert);
  const bool cdc_cleared = ClearAllCdcUnionEnumerators();
  const bool filters_changed = DetachAllLibusbFilters();
  filter_attached_ = false;

  // 5. Send SET_MODE 1 (initial stock 4-config mode) while AMDS stays running!
  std::string mode_err;
  const bool mode_reset_ok = PerformModeSwitch(1, active_phone_id, mode_err);

  bool stock_reconnected_cleanly = false;
  if (!active_phone_id.empty() && mode_reset_ok) {
    // Poll up to 2.5s for the SET_MODE 1 hardware USB disconnect/reconnect to drop libusb0 & Config 5
    bool saw_detach = false;
    for (int i = 0; i < 15; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      const bool libusb_still_bound = IsAppleDeviceVisibleInLibusb(active_pid);
      if (!libusb_still_bound) {
        saw_detach = true;
      }
      DEVNODE dn = 0;
      ULONG st = 0, prob = 0;
      const bool parent_up =
          (CM_Locate_DevNodeW(&dn, (DEVINSTID_W)active_phone_id.c_str(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) &&
          (CM_Get_DevNode_Status(&st, &prob, dn, 0) == CR_SUCCESS) &&
          (st & DN_STARTED) && !(st & DN_HAS_PROBLEM);
      if (saw_detach && parent_up && !HasPresentAppleExtraConfigChildren(active_pid)) {
        stock_reconnected_cleanly = true;
        LogTether("SET_MODE 1 hardware reconnect completed cleanly into stock 4-config Apple mode (libusb0 unloaded, AMDS uninterrupted).");
        break;
      }
    }
  }

  // 5b. Fallback: if SET_MODE 1 didn't trigger a hardware USB reconnect (e.g. already in mode 1
  //     or libusb0 wasn't active), force a composite restart so libusb0.sys unloads completely.
  bool did_fallback_restart = false;
  if (!active_phone_id.empty() && !stock_reconnected_cleanly) {
    const bool still_bound = IsAppleDeviceVisibleInLibusb(active_pid);
    const bool still_extra = HasPresentAppleExtraConfigChildren(active_pid);
    if (still_bound || still_extra || filters_changed || cdc_cleared || had_ncm) {
      RemoveAllRegistryConfigIndices(full_revert);
      LogTether("Fallback stock reload (still_bound=" + std::to_string(still_bound) +
                ", still_extra=" + std::to_string(still_extra) +
                "); restarting composite devnode...");
      RestartDeviceNode(active_phone_id, true);
      did_fallback_restart = true;
    }
  }

  // 6. Wait for AMDS to finish USB trust preflight (TrustedHostAttached=true) BEFORE
  //    re-enabling MI_00 (PTP) so Windows Photos & File Explorer work normally without
  //    triggering a repeated "Trust This Computer?" dialog!
  if (!active_phone_id.empty()) {
    if (stock_reconnected_cleanly || did_fallback_restart) {
      if (!WaitForAppleMobileDevicePreflight(active_phone_id, 4000) && did_fallback_restart) {
        // If AMDS started slightly after MI_01 arrived during fallback restart, nudge only MI_01
        // (keeping MI_00 disabled) so running AMDS receives DBT_DEVICEARRIVAL and preflights cleanly.
        RestartPresentAppleUsbmuxChild(active_pid);
        WaitForAppleMobileDevicePreflight(active_phone_id, 3000);
      }
    }
    EnablePhotoInterface();
    EnsureDeviceHealthy(active_phone_id);
  } else {
    // Device unplugged while tethering was active: clear CONFIGFLAG_DISABLED on phantom MI_00 nodes
    EnablePhotoInterface();
  }

  // 7. Stop dormant libusb0 kernel service now that all UpperFilters are detached
  {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm) {
      SC_HANDLE svc = OpenServiceW(scm, L"libusb0", SERVICE_STOP | SERVICE_QUERY_STATUS);
      if (svc) {
        SERVICE_STATUS stopSt = {};
        ControlService(svc, SERVICE_CONTROL_STOP, &stopSt);
        CloseServiceHandle(svc);
      }
      CloseServiceHandle(scm);
    }
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    running_ = false;
    was_active_ = false;
    monitor_state_ = TetherMonitorState::Idle;
    current_phone_id_.clear();
    current_phone_name_.clear();
    current_adapter_name_.clear();
    current_adapter_if_index_ = 0;
    configured_uplink_if_index_ = 0;
    configured_ncm_if_index_ = 0;
    current_leased_ip_.clear();
    last_error_.clear();
  }
  return true;
}

IPhoneTetherStatus IPhoneTetherManager::GetStatus()
{
  std::lock_guard<std::mutex> lock(state_mutex_);
  IPhoneTetherStatus st;
  st.active = running_;
  st.connecting = monitor_running_ && !running_;
  st.phone_name = WideToUtf8(current_phone_name_);
  st.phone_id = WideToUtf8(current_phone_id_);
  st.target_device_id = WideToUtf8(target_phone_id_);
  st.adapter_name = WideToUtf8(current_adapter_name_);
  st.uplink_name = WideToUtf8(current_uplink_name_);
  st.leased_ip = current_leased_ip_;
  st.error_message = last_error_;
  st.rx_bytes = last_rx_bytes_;
  st.tx_bytes = last_tx_bytes_;
  st.rx_speed_kbps = cur_rx_speed_kbps_;
  st.tx_speed_kbps = cur_tx_speed_kbps_;
  st.mode_switch_attempts = mode_switch_attempts_;
  st.recovery_count = recovery_count_;

  const std::string dev_label = st.phone_name.empty() ? "iPhone/iPad" : st.phone_name;

  switch (monitor_state_) {
    case TetherMonitorState::Idle:
      st.state_text = "Disconnected (Cable idle)";
      break;
    case TetherMonitorState::Disconnected:
      st.state_text = "Disconnected: Connect iPhone or iPad via USB cable";
      break;
    case TetherMonitorState::WaitingTrust:
      st.state_text = "Action Required: Please unlock " + dev_label + " & tap 'Trust This Computer' on screen";
      break;
    case TetherMonitorState::SwitchingMode:
      st.state_text = "Switching " + dev_label + " to USB Ethernet (CDC-NCM) mode...";
      break;
    case TetherMonitorState::ConfiguringIcs:
      st.state_text = "Configuring Internet Connection Sharing (" + WideToUtf8(current_uplink_name_) + " -> " + dev_label + ")...";
      break;
    case TetherMonitorState::WaitingDhcp:
      st.state_text = "Waiting for " + dev_label + " IP lease (DHCP)...";
      break;
    case TetherMonitorState::Active: {
      std::ostringstream ss;
      ss << "Active: " << dev_label
         << " (" << (st.leased_ip.empty() ? "DHCP Negotiating..." : st.leased_ip)
         << " via " << st.uplink_name << ")";
      if (cur_rx_speed_kbps_ > 0 || cur_tx_speed_kbps_ > 0) {
        if (cur_rx_speed_kbps_ >= 1024) {
          ss << " | " << std::fixed << std::setprecision(1) << (cur_rx_speed_kbps_ / 1024.0) << " MB/s Rx";
        } else {
          ss << " | " << cur_rx_speed_kbps_ << " KB/s Rx";
        }
      }
      st.state_text = ss.str();
      break;
    }
    case TetherMonitorState::Error:
      st.state_text = "Error: " + last_error_;
      break;
  }

  return st;
}
