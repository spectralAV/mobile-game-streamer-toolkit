#include "airplay-dnssd.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cwctype>
#include <sstream>

namespace {

using DNSServiceRef = void *;
using DNSServiceFlags = uint32_t;
using DNSServiceErrorType = int32_t;
using DNSServiceRegisterReply = void(WINAPI *)(DNSServiceRef, DNSServiceFlags,
                                               DNSServiceErrorType,
                                               const char *, const char *,
                                               const char *, void *);

using DNSServiceRegisterFn = DNSServiceErrorType(WINAPI *)(
    DNSServiceRef *sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
    const char *name, const char *regtype, const char *domain,
    const char *host, uint16_t port, uint16_t txtLen, const void *txtRecord,
    DNSServiceRegisterReply callBack, void *context);

using DNSServiceRefDeallocateFn = void(WINAPI *)(DNSServiceRef sdRef);

std::string wide_to_utf8(const wchar_t *wstr)
{
  if (!wstr || !wstr[0]) {
    return {};
  }
  const int len =
      WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
  if (len <= 1) {
    return {};
  }
  std::string out(static_cast<size_t>(len - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len - 1, nullptr,
                      nullptr);
  return out;
}

std::string to_lower_ascii(std::string s)
{
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return s;
}

bool contains_ci(const std::string &haystack, const std::string &needle)
{
  return to_lower_ascii(haystack).find(to_lower_ascii(needle)) !=
         std::string::npos;
}

bool is_apple_usb_adapter_guid(const char *adapter_guid)
{
  if (!adapter_guid || !adapter_guid[0]) {
    return false;
  }
  std::wstring guid_wide;
  for (const char *p = adapter_guid; *p; ++p) {
    guid_wide.push_back(static_cast<wchar_t>(*p));
  }
  const std::wstring reg_path =
      L"SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}\\" +
      guid_wide + L"\\Connection";
  HKEY hKey = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, reg_path.c_str(), 0, KEY_READ, &hKey) !=
      ERROR_SUCCESS) {
    return false;
  }
  wchar_t pnp_id[512] = {};
  DWORD cb = sizeof(pnp_id);
  DWORD type = 0;
  bool is_apple = false;
  if (RegQueryValueExW(hKey, L"PnPInstanceId", nullptr, &type,
                       reinterpret_cast<LPBYTE>(pnp_id), &cb) == ERROR_SUCCESS &&
      pnp_id[0]) {
    const std::string pnp_utf8 = wide_to_utf8(pnp_id);
    is_apple = contains_ci(pnp_utf8, "vid_05ac");
  }
  RegCloseKey(hKey);
  return is_apple;
}

uint64_t fnv1a_64(const std::string &input)
{
  uint64_t hash = 14695981039346656037ull;
  for (unsigned char c : input) {
    hash ^= static_cast<uint64_t>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

} // namespace

std::vector<AirPlayNetworkInterface> enumerate_airplay_network_interfaces()
{
  std::vector<AirPlayNetworkInterface> result;
  ULONG out_len = 0;
  const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                      GAA_FLAG_SKIP_DNS_SERVER;
  GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &out_len);
  if (out_len == 0) {
    out_len = 65536;
  }

  std::vector<uint8_t> buffer(out_len);
  DWORD ret = ERROR_BUFFER_OVERFLOW;
  for (int attempt = 0; attempt < 3; ++attempt) {
    ret = GetAdaptersAddresses(
        AF_INET, flags, nullptr,
        reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &out_len);
    if (ret == ERROR_BUFFER_OVERFLOW) {
      buffer.resize(out_len);
      continue;
    }
    break;
  }
  if (ret != NO_ERROR) {
    return result;
  }

  for (auto *cur = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()); cur;
       cur = cur->Next) {
    if (cur->OperStatus != IfOperStatusUp) {
      continue;
    }
    if (cur->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
        cur->IfType == IF_TYPE_TUNNEL) {
      continue;
    }

    std::string ipv4;
    for (auto *ua = cur->FirstUnicastAddress; ua; ua = ua->Next) {
      if (!ua->Address.lpSockaddr ||
          ua->Address.lpSockaddr->sa_family != AF_INET) {
        continue;
      }
      auto *sin = reinterpret_cast<sockaddr_in *>(ua->Address.lpSockaddr);
      char ip_buf[64] = {};
      if (inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf))) {
        std::string candidate = ip_buf;
        if (!candidate.empty() && candidate != "0.0.0.0" &&
            candidate.rfind("127.", 0) != 0) {
          ipv4 = candidate;
          break;
        }
      }
    }
    if (ipv4.empty()) {
      continue;
    }

    AirPlayNetworkInterface iface;
    iface.id = cur->AdapterName ? cur->AdapterName : "";
    iface.friendly_name = wide_to_utf8(cur->FriendlyName);
    iface.description = wide_to_utf8(cur->Description);
    iface.ipv4 = ipv4;
    iface.if_index = cur->IfIndex;
    iface.is_apple_usb = contains_ci(iface.description, "apple") ||
                         is_apple_usb_adapter_guid(cur->AdapterName) ||
                         iface.ipv4 == "192.168.137.1";
    result.push_back(std::move(iface));
  }

  std::sort(result.begin(), result.end(),
            [](const AirPlayNetworkInterface &a,
               const AirPlayNetworkInterface &b) {
              if (a.is_apple_usb != b.is_apple_usb) {
                return a.is_apple_usb > b.is_apple_usb;
              }
              return to_lower_ascii(a.friendly_name) <
                     to_lower_ascii(b.friendly_name);
            });
  return result;
}

bool resolve_airplay_network_interface(const std::string &selector,
                                       AirPlayNetworkInterface &out)
{
  if (selector.empty() || to_lower_ascii(selector) == "auto") {
    return false;
  }

  const auto interfaces = enumerate_airplay_network_interfaces();
  const std::string lower_sel = to_lower_ascii(selector);
  for (const auto &iface : interfaces) {
    if (to_lower_ascii(iface.id) == lower_sel ||
        to_lower_ascii(iface.friendly_name) == lower_sel ||
        iface.ipv4 == selector) {
      out = iface;
      return true;
    }
  }
  return false;
}

AirPlayHardwareAddress compute_airplay_hardware_address(
    const std::string &receiver_name, int32_t raop_port, int32_t airplay_port,
    const std::string &interface_id)
{
  std::ostringstream seed;
  seed << receiver_name << '|' << raop_port << '|' << airplay_port << '|'
       << interface_id;
  const uint64_t h = fnv1a_64(seed.str());

  std::array<uint8_t, 6> mac = {};
  mac[0] = static_cast<uint8_t>(((h >> 0) & 0xFEu) | 0x02u); // local unicast
  mac[1] = static_cast<uint8_t>((h >> 8) & 0xFFu);
  mac[2] = static_cast<uint8_t>((h >> 16) & 0xFFu);
  mac[3] = static_cast<uint8_t>((h >> 24) & 0xFFu);
  mac[4] = static_cast<uint8_t>((h >> 32) & 0xFFu);
  mac[5] = static_cast<uint8_t>((h >> 40) & 0xFFu);

  AirPlayHardwareAddress addr;
  char hex_buf[16] = {};
  char colon_buf[24] = {};
  snprintf(hex_buf, sizeof(hex_buf), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
  snprintf(colon_buf, sizeof(colon_buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  addr.hex12 = hex_buf;
  addr.colon = colon_buf;
  return addr;
}

std::vector<uint8_t> encode_dnssd_txt_record(
    const std::vector<std::pair<std::string, std::string>> &entries)
{
  std::vector<uint8_t> wire;
  for (const auto &kv : entries) {
    if (kv.first.empty()) {
      continue;
    }
    const std::string item = kv.first + "=" + kv.second;
    if (item.size() > 255) {
      continue;
    }
    wire.push_back(static_cast<uint8_t>(item.size()));
    wire.insert(wire.end(), item.begin(), item.end());
  }
  return wire;
}

std::vector<std::pair<std::string, std::string>>
build_airplay_txt_entries(const std::string &colon_device_id,
                          bool password_required)
{
  return {
      {"srcvers", "845.5.1"},
      {"deviceid", colon_device_id},
      {"features", "0x5A7FFEE6,0x400"},
      {"model", "AppleTV14,1"},
      {"flags", "0x4"},
      {"pw", password_required ? "true" : "false"},
      {"vv", "2"},
  };
}

std::vector<std::pair<std::string, std::string>>
build_raop_txt_entries(bool password_required)
{
  return {
      {"txtvers", "1"},
      {"ch", "2"},
      {"cn", "0,1,3"},
      {"et", "0,3,5"},
      {"sv", "false"},
      {"da", "true"},
      {"sr", "44100"},
      {"ss", "16"},
      {"pw", password_required ? "true" : "false"},
      {"vn", "3"},
      {"tp", "TCP,UDP"},
      {"md", "0,1,2"},
      {"vs", "845.5.1"},
      {"sm", "false"},
      {"ek", "1"},
      {"sf", password_required ? "0x84" : "0x4"},
      {"ft", "0x5A7FFEE6,0x400"},
      {"am", "AppleTV14,1"},
  };
}

AirPlayDnssdAdvertiser::~AirPlayDnssdAdvertiser() { stop(); }

bool AirPlayDnssdAdvertiser::start(uint32_t interface_index,
                                   const std::string &receiver_name,
                                   uint16_t raop_port, uint16_t airplay_port,
                                   const AirPlayHardwareAddress &hw_addr,
                                   std::string *error_out)
{
  stop();

  HMODULE mod = LoadLibraryA("dnssd.dll");
  if (!mod) {
    if (error_out) {
      *error_out = "dnssd.dll (Apple Bonjour) could not be loaded";
    }
    return false;
  }

  auto fn_register = reinterpret_cast<DNSServiceRegisterFn>(
      GetProcAddress(mod, "DNSServiceRegister"));
  auto fn_dealloc = reinterpret_cast<DNSServiceRefDeallocateFn>(
      GetProcAddress(mod, "DNSServiceRefDeallocate"));
  if (!fn_register || !fn_dealloc) {
    FreeLibrary(mod);
    if (error_out) {
      *error_out = "dnssd.dll missing DNSServiceRegister / DNSServiceRefDeallocate";
    }
    return false;
  }

  const std::vector<uint8_t> raop_txt =
      encode_dnssd_txt_record(build_raop_txt_entries(false));
  const std::vector<uint8_t> airplay_txt =
      encode_dnssd_txt_record(build_airplay_txt_entries(hw_addr.colon, false));

  const std::string raop_name = hw_addr.hex12 + "@" + receiver_name;

  DNSServiceRef raop_ref = nullptr;
  DNSServiceErrorType err = fn_register(
      &raop_ref, 0, interface_index, raop_name.c_str(), "_raop._tcp", nullptr,
      nullptr, htons(raop_port), static_cast<uint16_t>(raop_txt.size()),
      raop_txt.data(), nullptr, nullptr);
  if (err != 0 || !raop_ref) {
    FreeLibrary(mod);
    if (error_out) {
      *error_out = "DNSServiceRegister(_raop._tcp) failed with error " +
                   std::to_string(err);
    }
    return false;
  }

  DNSServiceRef airplay_ref = nullptr;
  err = fn_register(&airplay_ref, 0, interface_index, receiver_name.c_str(),
                    "_airplay._tcp", nullptr, nullptr, htons(airplay_port),
                    static_cast<uint16_t>(airplay_txt.size()),
                    airplay_txt.data(), nullptr, nullptr);
  if (err != 0 || !airplay_ref) {
    fn_dealloc(raop_ref);
    FreeLibrary(mod);
    if (error_out) {
      *error_out = "DNSServiceRegister(_airplay._tcp) failed with error " +
                   std::to_string(err);
    }
    return false;
  }

  dnssd_module_ = mod;
  raop_ref_ = raop_ref;
  airplay_ref_ = airplay_ref;
  active_ = true;
  return true;
}

void AirPlayDnssdAdvertiser::stop()
{
  if (dnssd_module_) {
    auto fn_dealloc = reinterpret_cast<DNSServiceRefDeallocateFn>(
        GetProcAddress(static_cast<HMODULE>(dnssd_module_),
                       "DNSServiceRefDeallocate"));
    if (fn_dealloc) {
      if (airplay_ref_) {
        fn_dealloc(airplay_ref_);
        airplay_ref_ = nullptr;
      }
      if (raop_ref_) {
        fn_dealloc(raop_ref_);
        raop_ref_ = nullptr;
      }
    }
    FreeLibrary(static_cast<HMODULE>(dnssd_module_));
    dnssd_module_ = nullptr;
  }
  airplay_ref_ = nullptr;
  raop_ref_ = nullptr;
  active_ = false;
}
