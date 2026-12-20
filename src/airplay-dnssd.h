#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct AirPlayNetworkInterface {
  std::string id;            // Adapter GUID (stable across IP changes)
  std::string friendly_name; // e.g., "Wi-Fi", "Ethernet", "Ethernet 3"
  std::string description;   // e.g., "Apple Mobile Device Ethernet"
  std::string ipv4;          // e.g., "192.168.137.1"
  uint32_t if_index = 0;     // Windows NET_IFINDEX for DNSServiceRegister
  bool is_apple_usb = false;
};

struct AirPlayHardwareAddress {
  std::string hex12; // e.g., "02A1B2C3D4E5" (for MIRRORSIM_HARDWARE_ADDRESS)
  std::string colon; // e.g., "02:A1:B2:C3:D4:E5" (for AirPlay deviceid TXT)
};

// Enumerates active IPv4 Windows network adapters eligible for AirPlay binding.
std::vector<AirPlayNetworkInterface> enumerate_airplay_network_interfaces();

// Resolves a saved interface selector (GUID, friendly name, or IPv4) to a live
// adapter. Returns false if empty/"auto" or not currently present/up.
bool resolve_airplay_network_interface(const std::string &selector,
                                       AirPlayNetworkInterface &out);

// Deterministically derives a locally-administered unicast MAC address from the
// source configuration so multiple AirPlay sources never collide on Bonjour.
AirPlayHardwareAddress compute_airplay_hardware_address(
    const std::string &receiver_name, int32_t raop_port, int32_t airplay_port,
    const std::string &interface_id);

// Builds RFC 6763 DNS-SD TXT wire bytes ([len][key=value]...) for AirPlay 2.
std::vector<uint8_t>
encode_dnssd_txt_record(const std::vector<std::pair<std::string, std::string>> &entries);

std::vector<std::pair<std::string, std::string>>
build_airplay_txt_entries(const std::string &colon_device_id,
                          bool password_required = false);

std::vector<std::pair<std::string, std::string>>
build_raop_txt_entries(bool password_required = false);

// Advertises _airplay._tcp and _raop._tcp on a specific Windows interface index
// via Apple Bonjour's dnssd.dll. Used when a user binds an AirPlay source to a
// specific network adapter (e.g., Wi-Fi, Ethernet, or USB NCM 192.168.137.1).
class AirPlayDnssdAdvertiser {
public:
  AirPlayDnssdAdvertiser() = default;
  ~AirPlayDnssdAdvertiser();

  AirPlayDnssdAdvertiser(const AirPlayDnssdAdvertiser &) = delete;
  AirPlayDnssdAdvertiser &operator=(const AirPlayDnssdAdvertiser &) = delete;

  bool start(uint32_t interface_index, const std::string &receiver_name,
             uint16_t raop_port, uint16_t airplay_port,
             const AirPlayHardwareAddress &hw_addr,
             std::string *error_out = nullptr);
  void stop();

  bool is_active() const { return active_; }

private:
  void *dnssd_module_ = nullptr;
  void *raop_ref_ = nullptr;
  void *airplay_ref_ = nullptr;
  bool active_ = false;
};
