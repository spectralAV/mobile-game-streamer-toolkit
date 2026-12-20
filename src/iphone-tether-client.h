#pragma once

#include "iphone-tether.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class IPhoneTetherClient {
public:
  static IPhoneTetherClient &Instance();

  IPhoneTetherClient();
  ~IPhoneTetherClient();

  IPhoneTetherClient(const IPhoneTetherClient &) = delete;
  IPhoneTetherClient &operator=(const IPhoneTetherClient &) = delete;

  // Read-only enumeration of connected Apple USB devices without spawning helper
  static std::vector<AppleUsbDeviceInfo> EnumerateAppleDevices();

  // Requests reverse tethering to start for a specific Apple USB instance ID
  // (empty string = auto-select first connected iPhone/iPad).
  bool StartTethering(const std::string &target_device_id,
                      std::string &error_msg);
  bool StartTethering(std::string &error_msg);

  // Requests reverse tethering to stop and restore Windows defaults
  bool StopTethering(bool full_revert, std::string &error_msg);

  // Queries status (cached or live from helper/in-process)
  IPhoneTetherStatus GetStatus();

  bool IsActive() const { return is_active_; }

  // Called when OBS exits or plugin unloads
  void OnObsShutdown();

private:
  bool EnsureConnected(bool allow_launch, std::string &error_msg);
  bool SendPipeCommand(const std::string &cmd, bool allow_launch,
                       std::string &response, std::string &error_msg);
  bool LaunchHelperElevated();

  std::mutex mutex_;
  std::atomic<bool> is_active_{false};
  void *pipe_handle_ = nullptr;
  std::unique_ptr<IPhoneTetherManager> in_process_manager_;
  bool use_in_process_ = false;
  IPhoneTetherStatus last_status_;
};
