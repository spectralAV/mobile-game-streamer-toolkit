#include "iphone-tether.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <atomic>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>

namespace {

const wchar_t *kPipeName = L"\\\\.\\pipe\\obs-airplay-tether";
std::atomic<bool> g_keep_running{true};

void LogMsg(const std::string &msg)
{
  std::string line = "[Helper] " + msg + "\n";
  OutputDebugStringA(line.c_str());
  std::cout << line;

  wchar_t appdata[MAX_PATH] = {0};
  if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) {
    std::wstring dir = std::wstring(appdata) + L"\\obs-studio\\plugin_config\\obs-scrcpy-source";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring logPath = dir + L"\\tether_helper.log";
    std::ofstream ofs(logPath, std::ios::app);
    if (ofs.is_open()) {
      ofs << line;
    }
  }
}

void WriteStdout(const std::string &text)
{
  HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
  if (hOut && hOut != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    if (WriteFile(hOut, text.data(), static_cast<DWORD>(text.size()), &written,
                  nullptr)) {
      return;
    }
  }
  if (AttachConsole(ATTACH_PARENT_PROCESS)) {
    FILE *fp = nullptr;
    freopen_s(&fp, "CONOUT$", "w", stdout);
  }
  std::cout << text << std::flush;
}

std::string StatusToJson(const IPhoneTetherStatus &st)
{
  std::ostringstream ss;
  ss << "{"
     << "\"active\":" << (st.active ? "true" : "false") << ","
     << "\"connecting\":" << (st.connecting ? "true" : "false") << ","
     << "\"state\":\"" << EscapeJsonString(st.state_text) << "\","
     << "\"phone\":\"" << EscapeJsonString(st.phone_name) << "\","
     << "\"phone_id\":\"" << EscapeJsonString(st.phone_id) << "\","
     << "\"target_id\":\"" << EscapeJsonString(st.target_device_id) << "\","
     << "\"adapter\":\"" << EscapeJsonString(st.adapter_name) << "\","
     << "\"uplink\":\"" << EscapeJsonString(st.uplink_name) << "\","
     << "\"ip\":\"" << EscapeJsonString(st.leased_ip) << "\","
     << "\"rx_mb\":" << (st.rx_bytes / (1024 * 1024)) << ","
     << "\"tx_mb\":" << (st.tx_bytes / (1024 * 1024)) << ","
     << "\"rx_kbps\":" << st.rx_speed_kbps << ","
     << "\"tx_kbps\":" << st.tx_speed_kbps << ","
     << "\"switches\":" << st.mode_switch_attempts << ","
     << "\"recoveries\":" << st.recovery_count << ","
     << "\"error\":\"" << EscapeJsonString(st.error_message) << "\""
     << "}\n";
  return ss.str();
}

std::string DevicesToJson(const std::vector<AppleUsbDeviceInfo> &devices)
{
  std::ostringstream ss;
  ss << "{\"devices\":[";
  for (size_t i = 0; i < devices.size(); ++i) {
    if (i > 0) ss << ",";
    ss << "{\"id\":\"" << EscapeJsonString(devices[i].instance_id) << "\","
       << "\"name\":\"" << EscapeJsonString(devices[i].friendly_name) << "\","
       << "\"label\":\"" << EscapeJsonString(devices[i].display_label()) << "\","
       << "\"pid\":" << devices[i].pid << "}";
  }
  ss << "]}\n";
  return ss.str();
}

BOOL WINAPI ConsoleHandler(DWORD signal)
{
  if (signal == CTRL_C_EVENT || signal == CTRL_BREAK_EVENT || signal == CTRL_CLOSE_EVENT) {
    g_keep_running = false;
    return TRUE;
  }
  return FALSE;
}

int RunPipeServer()
{
  SetConsoleCtrlHandler(ConsoleHandler, TRUE);
  LogMsg("Starting background named pipe server...");

  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = FALSE;
  ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"D:(A;;GA;;;WD)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr);

  HANDLE hPipe = CreateNamedPipeW(
      kPipeName,
      PIPE_ACCESS_DUPLEX,
      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
      PIPE_UNLIMITED_INSTANCES,
      4096,
      4096,
      0,
      &sa);

  if (sa.lpSecurityDescriptor) {
    LocalFree(sa.lpSecurityDescriptor);
  }

  if (hPipe == INVALID_HANDLE_VALUE) {
    LogMsg("Failed to create named pipe: " + std::to_string(GetLastError()));
    return 1;
  }

  LogMsg("Named pipe server ready: \\\\.\\pipe\\obs-airplay-tether");

  IPhoneTetherManager manager;

  while (g_keep_running) {
    BOOL connected = ConnectNamedPipe(hPipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
    if (!connected) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      continue;
    }

    LogMsg("OBS client connected.");

    char inBuf[1024] = {0};
    DWORD bytesRead = 0;

    while (g_keep_running) {
      BOOL success = ReadFile(hPipe, inBuf, sizeof(inBuf) - 1, &bytesRead, nullptr);
      if (!success || bytesRead == 0) {
        LogMsg("Client disconnected.");
        if (manager.NeedsCleanup()) {
          LogMsg("Client disconnected while tethering active; reverting Apple device to stock drivers and exiting...");
          std::string err;
          manager.StopShare(true, err);
          DisconnectNamedPipe(hPipe);
          CloseHandle(hPipe);
          return 0;
        }
        break;
      }

      inBuf[bytesRead] = '\0';
      std::string cmd = inBuf;
      while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == '\n' || cmd.back() == ' ')) {
        cmd.pop_back();
      }

      if (cmd != "STATUS") {
        LogMsg("Received command: " + cmd);
      }

      std::string response;
      if (cmd == "START" || cmd.rfind("START ", 0) == 0) {
        std::string target_id;
        if (cmd.size() > 6) {
          target_id = cmd.substr(6);
        }
        if (manager.GetTargetDevice() != target_id && manager.NeedsCleanup()) {
          std::string stop_err;
          manager.StopShare(false, stop_err);
        }
        manager.SetTargetDevice(target_id);
        std::string err;
        bool ok = manager.StartShare(err);
        LogMsg(std::string("StartShare result: ") + (ok ? "SUCCESS" : ("FAILED: " + err)));
        response = StatusToJson(manager.GetStatus());
      } else if (cmd == "STOP") {
        std::string err;
        manager.StopShare(false, err);
        LogMsg("StopShare executed.");
        response = StatusToJson(manager.GetStatus());
      } else if (cmd == "STATUS") {
        response = StatusToJson(manager.GetStatus());
      } else if (cmd == "DEVICES") {
        response = DevicesToJson(IPhoneTetherManager::EnumerateAppleDevices());
      } else if (cmd == "EXIT") {
        std::string err;
        if (manager.NeedsCleanup()) {
          manager.StopShare(true, err);
        }
        LogMsg("EXIT received. Exiting helper.");
        response = "{\"status\":\"exiting\"}\n";
        DWORD written = 0;
        WriteFile(hPipe, response.c_str(), (DWORD)response.size(), &written, nullptr);
        FlushFileBuffers(hPipe);
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        return 0;
      } else {
        response = "{\"error\":\"unknown command\"}\n";
      }

      DWORD bytesWritten = 0;
      WriteFile(hPipe, response.c_str(), (DWORD)response.size(), &bytesWritten, nullptr);
      FlushFileBuffers(hPipe);
    }

    DisconnectNamedPipe(hPipe);
  }

  CloseHandle(hPipe);
  return 0;
}

} // namespace

int main(int argc, char *argv[])
{
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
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

  std::string mode = "--run";
  if (argc > 1) {
    mode = argv[1];
  }

  if (mode == "--start") {
    IPhoneTetherManager manager;
    if (argc > 2) {
      manager.SetTargetDevice(argv[2]);
    }
    std::string err;
    if (manager.StartShare(err)) {
      WriteStdout("SUCCESS: " + manager.GetStatus().state_text + "\n");
      return 0;
    } else {
      WriteStdout("FAILED: " + err + "\n");
      return 1;
    }
  } else if (mode == "--stop") {
    IPhoneTetherManager manager;
    std::string err;
    manager.StopShare(true, err);
    WriteStdout("STOPPED: Reverted Windows configuration to defaults.\n");
    return 0;
  } else if (mode == "--status") {
    IPhoneTetherManager manager;
    WriteStdout(StatusToJson(manager.GetStatus()));
    return 0;
  } else if (mode == "--devices") {
    WriteStdout(DevicesToJson(IPhoneTetherManager::EnumerateAppleDevices()));
    return 0;
  }

  return RunPipeServer();
}
