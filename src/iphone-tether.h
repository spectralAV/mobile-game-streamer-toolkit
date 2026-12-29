#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct AppleUsbDeviceInfo {
  std::string instance_id;
  std::string friendly_name;
  std::string short_serial;
  uint16_t pid = 0;

  std::string display_label() const;
};

struct IPhoneTetherStatus {
  bool active = false;
  bool connecting = false;
  std::string state_text;
  std::string phone_name;
  std::string phone_id;
  std::string target_device_id;
  std::string adapter_name;
  std::string uplink_name;
  std::string leased_ip;
  uint64_t rx_bytes = 0;
  uint64_t tx_bytes = 0;
  uint32_t rx_speed_kbps = 0;
  uint32_t tx_speed_kbps = 0;
  uint32_t mode_switch_attempts = 0;
  uint32_t recovery_count = 0;
  std::string error_message;
};

// Pure helpers exposed for unit testing and protocol serialization:
bool ClassifyAppleUsbInstanceId(const std::string &instance_id,
                                uint16_t &pid_out, bool &is_ipad_out,
                                std::string &short_serial_out);
uint32_t SelectAppleNcmConfigIndex(
    uint8_t num_configurations,
    const std::vector<uint8_t> &cdc_ncm_config_indices);
std::wstring BuildDriverSoftwareClassKeyPath(const std::wstring &driver_value);
int ComputeAppleNcmAdapterScore(bool matches_pid, bool is_up, bool is_usbncm,
                                bool is_mi_04, int suffix_num);
bool IsValidReverseTetherUplink(const std::wstring &friendly_name,
                                const std::wstring &description,
                                const std::wstring &pnp_instance_id,
                                uint32_t if_type, uint32_t if_index,
                                uint32_t exclude_if_index);
bool UsbmuxListDevicesContainsSerial(const std::string &plist_xml,
                                     const std::string &usb_instance_id);
std::string EscapeJsonString(const std::string &raw);
std::string UnescapeJsonString(const std::string &escaped);

enum class TetherMonitorState {
  Idle,
  Disconnected,
  WaitingTrust,
  SwitchingMode,
  ConfiguringIcs,
  WaitingDhcp,
  Active,
  Error
};

class IPhoneTetherManager {
public:
  IPhoneTetherManager();
  ~IPhoneTetherManager();

  IPhoneTetherManager(const IPhoneTetherManager &) = delete;
  IPhoneTetherManager &operator=(const IPhoneTetherManager &) = delete;

  // Read-only enumeration of currently connected Apple iPhone/iPad USB composite
  // devices. Safe to call from non-elevated OBS UI processes without launching
  // the helper or touching any drivers.
  static std::vector<AppleUsbDeviceInfo> EnumerateAppleDevices();

  // Pins reverse tethering to a specific Apple USB instance ID (empty = auto).
  void SetTargetDevice(const std::string &target_instance_id);
  std::string GetTargetDevice() const;

  // Starts reverse tethering (mode switch, CDC-NCM enumeration, ICS sharing)
  bool StartShare(std::string &error_msg);

  // Stops reverse tethering (disables ICS, restores registry defaults, re-enables PTP)
  bool StopShare(bool full_revert, std::string &error_msg);

  // Queries current live status, link rates, and DHCP lease
  IPhoneTetherStatus GetStatus();

  bool IsRunning() const { return running_; }
  bool WasActive() const { return was_active_; }
  bool NeedsCleanup() const
  {
    return monitor_running_.load() || running_ || was_active_ ||
           filter_attached_.load() || cdc_enumerator_active_.load();
  }

private:
  void MonitorLoop();
  bool EnsureLibusbLoaded();
  bool FindIPhoneDevice(std::wstring &instance_id, std::wstring &friendly_name);
  bool EnsureDeviceHealthy(const std::wstring &phone_id);
  bool FindAllPtpInterfaces(std::vector<std::wstring> &ptp_ids);
  bool FindPtpInterface(std::wstring &ptp_instance_id);
  bool DisablePhotoInterface();
  bool EnablePhotoInterface();
  bool ResetUsbDevice();
  bool SetRegistryConfigIndex(const std::wstring &phone_id, uint32_t orig_idx, uint32_t alt_idx);
  bool RemoveRegistryConfigIndex(const std::wstring &phone_id);
  void RemoveAllRegistryConfigIndices(bool full_revert);
  bool RestartDeviceNode(const std::wstring &phone_id, bool manage_amds = true);
  bool EnsureLibusbFilterAttached(const std::wstring &phone_id, bool manage_amds = true);
  bool DetachAllLibusbFilters();
  bool SetCdcUnionEnumerator(const std::wstring &phone_id, bool enable, bool *changed_out = nullptr);
  bool ClearAllCdcUnionEnumerators();
  bool HasPresentAppleCdcUnionChild(uint16_t target_pid);
  bool HasPresentAppleExtraConfigChildren(uint16_t target_pid);
  bool IsAppleDeviceVisibleInLibusb(uint16_t target_pid);
  void RestartPresentAppleUsbmuxChild(uint16_t target_pid);
  bool WaitForAppleMobileDevicePreflight(const std::wstring &phone_id, int timeout_ms);
  void EnablePresentAppleNcmChildren(uint16_t target_pid, bool disabled_only = false);
  bool PerformModeSwitch(int target_mode, const std::wstring &phone_id, std::string &error_msg);
  bool FindNcmAdapter(std::wstring &adapter_name, std::wstring &adapter_desc, std::string &adapter_guid, uint32_t &if_index, bool &is_up, uint16_t expected_pid = 0);
  bool FindActiveUplink(std::wstring &uplink_name, std::string &uplink_guid, uint32_t &uplink_if_index, uint32_t exclude_if_index = 0);
  bool ConfigureIcs(const std::wstring &uplink_name, const std::string &uplink_guid, const std::wstring &ncm_name, const std::string &ncm_guid, std::string &error_msg);
  bool DisableAllIcs(std::string &error_msg);
  bool QueryLease(uint32_t if_index, std::string &leased_ip);
  void QueryLinkStats(uint32_t if_index, uint64_t &rx_bytes, uint64_t &tx_bytes);

  std::atomic<bool> monitor_running_{false};
  std::atomic<bool> filter_attached_{false};
  std::atomic<bool> cdc_enumerator_active_{false};
  std::thread monitor_thread_;
  mutable std::mutex state_mutex_;
  TetherMonitorState monitor_state_ = TetherMonitorState::Idle;

  bool running_ = false;
  bool was_active_ = false;
  std::wstring target_phone_id_;
  std::wstring current_phone_id_;
  std::wstring current_phone_name_;
  std::wstring current_adapter_name_;
  std::wstring current_uplink_name_;
  uint32_t current_adapter_if_index_ = 0;
  uint32_t configured_uplink_if_index_ = 0;
  uint32_t configured_ncm_if_index_ = 0;
  std::string current_leased_ip_;
  std::string last_error_;
  std::string last_logged_ncm_key_;
  std::string last_logged_uplink_key_;

  uint64_t last_rx_bytes_ = 0;
  uint64_t last_tx_bytes_ = 0;
  uint64_t last_stats_time_ns_ = 0;
  uint32_t cur_rx_speed_kbps_ = 0;
  uint32_t cur_tx_speed_kbps_ = 0;
  uint32_t mode_switch_attempts_ = 0;
  uint32_t recovery_count_ = 0;

  void *libusb_module_ = nullptr;
};
