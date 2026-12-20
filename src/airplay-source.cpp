#include "airplay-source.h"
#include "airplay-dnssd.h"
#include "iphone-tether-client.h"

#include <obs-module.h>

#include <algorithm>
#include <cstring>
#include <sstream>
#include <thread>

namespace {

const char *obs_data_get_string_or_default(obs_data_t *data, const char *name,
                                           const char *fallback)
{
  const char *value = obs_data_get_string(data, name);
  return value && value[0] ? value : fallback;
}

bool obs_data_get_bool_with_default(obs_data_t *data, const char *name,
                                    bool fallback)
{
  if (obs_data_has_user_value(data, name) ||
      obs_data_has_default_value(data, name)) {
    return obs_data_get_bool(data, name);
  }
  return fallback;
}

int32_t read_port(obs_data_t *data, const char *name, int32_t fallback)
{
  const int32_t value = static_cast<int32_t>(obs_data_get_int(data, name));
  return value >= 1 && value <= 65535 ? value : fallback;
}

std::string trim_string(std::string value)
{
  while (!value.empty() &&
         (value.back() == ' ' || value.back() == '\t' ||
          value.back() == '\r' || value.back() == '\n')) {
    value.pop_back();
  }
  size_t first = 0;
  while (first < value.size() &&
         (value[first] == ' ' || value[first] == '\t')) {
    ++first;
  }
  return first ? value.substr(first) : value;
}

AirPlaySettings read_settings(obs_data_t *data)
{
  AirPlaySettings settings;
  settings.enabled = obs_data_get_bool(data, "airplay_enabled");
  settings.usb_tether_enabled =
      obs_data_get_bool(data, "airplay_usb_tether_enabled");
  settings.usb_tether_device = trim_string(
      obs_data_get_string_or_default(data, "airplay_usb_tether_device", ""));
  settings.network_interface = trim_string(
      obs_data_get_string_or_default(data, "airplay_network_interface", ""));
  settings.receiver_name = trim_string(obs_data_get_string_or_default(
      data, "airplay_receiver_name", kDefaultAirPlayReceiverName));
  if (settings.receiver_name.empty()) {
    settings.receiver_name = kDefaultAirPlayReceiverName;
  }
  settings.dll_path =
      obs_data_get_string_or_default(data, "airplay_dll_path", "");
  settings.raop_port =
      read_port(data, "airplay_raop_port", kDefaultAirPlayRaopPort);
  settings.airplay_port =
      read_port(data, "airplay_port", kDefaultAirPlayPort);

  settings.resolution =
      obs_data_get_string_or_default(data, "airplay_resolution", "1440p");
  if (settings.resolution == "4k" || settings.resolution == "2160p") {
    settings.resolution = "4k";
    settings.display_width = 3840;
    settings.display_height = 2160;
  } else if (settings.resolution == "portrait_2k") {
    settings.resolution = "portrait_2k";
    settings.display_width = 1440;
    settings.display_height = 2560;
  } else if (settings.resolution == "portrait_4k") {
    settings.resolution = "portrait_4k";
    settings.display_width = 2160;
    settings.display_height = 3840;
  } else if (settings.resolution == "1080p") {
    settings.resolution = "1080p";
    settings.display_width = 1920;
    settings.display_height = 1080;
  } else {
    settings.resolution = "1440p";
    settings.display_width = 2560;
    settings.display_height = 1440;
  }

  settings.gpu_zero_copy =
      obs_data_get_bool_with_default(data, "airplay_gpu_zero_copy", true);
  settings.show_disconnected_frame =
      obs_data_get_bool_with_default(data, "show_disconnected_frame", true);

  return settings;
}

std::string settings_signature(const AirPlaySettings &settings)
{
  std::ostringstream out;
  out << (settings.enabled ? "1" : "0") << '|'
      << settings.receiver_name << '|'
      << settings.network_interface << '|'
      << settings.dll_path << '|'
      << settings.raop_port << '|'
      << settings.airplay_port << '|'
      << settings.resolution << '|'
      << (settings.usb_tether_enabled ? "1" : "0") << '|'
      << settings.usb_tether_device << '|'
      << (settings.gpu_zero_copy ? "1" : "0") << '|'
      << (settings.show_disconnected_frame ? "1" : "0");
  return out.str();
}

void populate_apple_usb_device_list(obs_property_t *list,
                                    const std::string &selected)
{
  if (!list) {
    return;
  }
  obs_property_list_clear(list);
  obs_property_list_add_string(
      list, obs_module_text("AirPlaySource.UsbTetherDeviceAuto"), "");

  bool selected_found = selected.empty();
  for (const auto &dev : IPhoneTetherClient::EnumerateAppleDevices()) {
    const std::string label = dev.display_label();
    obs_property_list_add_string(list, label.c_str(), dev.instance_id.c_str());
    if (_stricmp(dev.instance_id.c_str(), selected.c_str()) == 0) {
      selected_found = true;
    }
  }
  if (!selected_found) {
    std::string label = selected + " (not currently connected)";
    obs_property_list_add_string(list, label.c_str(), selected.c_str());
  }
}

void populate_network_interface_list(obs_property_t *list,
                                     const std::string &selected)
{
  if (!list) {
    return;
  }
  obs_property_list_clear(list);
  obs_property_list_add_string(
      list, obs_module_text("AirPlaySource.NetworkInterfaceAuto"), "");

  bool selected_found = selected.empty();
  for (const auto &iface : enumerate_airplay_network_interfaces()) {
    std::string label = iface.friendly_name + " (" + iface.ipv4 + ")";
    if (iface.is_apple_usb) {
      label += " [Apple USB]";
    }
    obs_property_list_add_string(list, label.c_str(), iface.id.c_str());
    if (_stricmp(iface.id.c_str(), selected.c_str()) == 0 ||
        _stricmp(iface.friendly_name.c_str(), selected.c_str()) == 0 ||
        iface.ipv4 == selected) {
      selected_found = true;
    }
  }
  if (!selected_found) {
    std::string label = selected + " (offline)";
    obs_property_list_add_string(list, label.c_str(), selected.c_str());
  }
}

std::string format_tether_status_line(const IPhoneTetherStatus &st)
{
  std::string status_line =
      st.state_text.empty() ? "Disconnected (Cable idle)" : st.state_text;
  if (st.mode_switch_attempts > 0 || st.recovery_count > 0) {
    status_line += " | Switches: " + std::to_string(st.mode_switch_attempts) +
                   ", Recoveries: " + std::to_string(st.recovery_count);
  }
  return "USB Status: " + status_line;
}

bool restart_clicked(obs_properties_t *, obs_property_t *, void *data)
{
  auto *source = static_cast<AirPlaySource *>(data);
  if (source) {
    source->request_restart();
  }
  return true;
}

bool refresh_interfaces_clicked(obs_properties_t *props, obs_property_t *,
                                void *data)
{
  auto *source = static_cast<AirPlaySource *>(data);
  const std::string selected =
      source ? source->settings_snapshot().network_interface : "";
  obs_property_t *iface_list =
      obs_properties_get(props, "airplay_network_interface");
  populate_network_interface_list(iface_list, selected);
  return true;
}

bool refresh_diagnostics_clicked(obs_properties_t *props, obs_property_t *,
                                 void *data)
{
  auto *source = static_cast<AirPlaySource *>(data);
  obs_property_t *p_diag = obs_properties_get(props, "airplay_telemetry");
  if (p_diag && source) {
    const std::string summary =
        format_stream_telemetry_summary(source->telemetry_snapshot());
    obs_property_set_description(
        p_diag,
        (std::string(obs_module_text("AirPlaySource.TelemetryPrefix")) + " " +
         summary)
            .c_str());
  }
  return true;
}

bool tether_toggle_modified(obs_properties_t *props, obs_property_t *,
                            obs_data_t *settings)
{
  const bool enabled =
      obs_data_get_bool(settings, "airplay_usb_tether_enabled");
  obs_property_t *p_status =
      obs_properties_get(props, "airplay_usb_tether_status");
  if (p_status) {
    if (enabled) {
      obs_property_set_description(
          p_status,
          "USB Status: Activating USB Reverse Tethering... (click Refresh in 3s)");
    } else {
      obs_property_set_description(
          p_status,
          "USB Status: Disconnecting (reverting Windows defaults)...");
    }
  }
  return true;
}

bool tether_refresh_clicked(obs_properties_t *props, obs_property_t *,
                            void *data)
{
  auto *source = static_cast<AirPlaySource *>(data);
  const std::string selected_dev =
      source ? source->settings_snapshot().usb_tether_device : "";
  obs_property_t *p_dev =
      obs_properties_get(props, "airplay_usb_tether_device");
  populate_apple_usb_device_list(p_dev, selected_dev);

  const IPhoneTetherStatus st = IPhoneTetherClient::Instance().GetStatus();
  obs_property_t *p_status =
      obs_properties_get(props, "airplay_usb_tether_status");
  if (p_status) {
    obs_property_set_description(p_status,
                                 format_tether_status_line(st).c_str());
  }

  refresh_diagnostics_clicked(props, nullptr, data);
  return true;
}

bool tether_restart_clicked(obs_properties_t *props, obs_property_t *,
                            void *data)
{
  auto *source = static_cast<AirPlaySource *>(data);
  obs_property_t *p_status =
      obs_properties_get(props, "airplay_usb_tether_status");
  if (!source || !source->settings_snapshot().usb_tether_enabled) {
    std::string err;
    IPhoneTetherClient::Instance().StopTethering(false, err);
    if (p_status) {
      obs_property_set_description(
          p_status,
          "USB Status: Disconnected (Enable 'iPhone / iPad USB Reverse Tethering' checkbox first)");
    }
    return true;
  }

  const std::string target_dev = source->settings_snapshot().usb_tether_device;
  std::string err;
  IPhoneTetherClient::Instance().StopTethering(false, err);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  IPhoneTetherClient::Instance().StartTethering(target_dev, err);
  const IPhoneTetherStatus st = IPhoneTetherClient::Instance().GetStatus();
  if (p_status) {
    obs_property_set_description(p_status,
                                 format_tether_status_line(st).c_str());
  }
  return true;
}

} // namespace

AirPlaySource::AirPlaySource(obs_source_t *source)
    : source_(source), runtime_(std::make_unique<AirPlayRuntime>(source))
{
  if (runtime_) {
    runtime_->initialize_obs_graphics();
  }
}

AirPlaySource::~AirPlaySource()
{
  if (runtime_) {
    runtime_->destroy_obs_resources();
  }
  if (IPhoneTetherClient::Instance().IsActive()) {
    std::string err;
    IPhoneTetherClient::Instance().StopTethering(false, err);
  }
}

void AirPlaySource::update(obs_data_t *settings)
{
  bool changed = false;
  bool tether_changed = false;
  bool tether_enabled = false;
  std::string target_device;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    AirPlaySettings next_settings = read_settings(settings);
    tether_changed =
        next_settings.usb_tether_enabled != settings_.usb_tether_enabled ||
        (next_settings.usb_tether_enabled &&
         next_settings.usb_tether_device != settings_.usb_tether_device);
    tether_enabled = next_settings.usb_tether_enabled;
    target_device = next_settings.usb_tether_device;
    const std::string next_signature = settings_signature(next_settings);
    changed = next_signature != last_signature_;
    settings_ = next_settings;
    last_signature_ = next_signature;
  }

  if (tether_changed) {
    if (tether_enabled) {
      blog(LOG_INFO,
           "[obs-airplay-source] activating USB reverse tethering (target=%s)...",
           target_device.empty() ? "auto" : target_device.c_str());
      std::thread([target_device]() {
        std::string err;
        if (!IPhoneTetherClient::Instance().StartTethering(target_device,
                                                           err)) {
          blog(LOG_WARNING,
               "[obs-airplay-source] USB reverse tethering failed: %s",
               err.c_str());
        }
      }).detach();
    } else {
      blog(LOG_INFO,
           "[obs-airplay-source] stopping USB reverse tethering and reverting Windows defaults...");
      std::thread([]() {
        std::string err;
        IPhoneTetherClient::Instance().StopTethering(false, err);
      }).detach();
    }
  }

  if (changed) {
    restart();
  }
}

AirPlaySettings AirPlaySource::settings_snapshot() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return settings_;
}

StreamTelemetrySnapshot AirPlaySource::telemetry_snapshot() const
{
  return runtime_ ? runtime_->telemetry_snapshot() : StreamTelemetrySnapshot{};
}

uint32_t AirPlaySource::width() const
{
  const uint32_t w = runtime_ ? runtime_->width() : 0;
  return w > 0 ? w : 1920;
}

uint32_t AirPlaySource::height() const
{
  const uint32_t h = runtime_ ? runtime_->height() : 0;
  return h > 0 ? h : 1080;
}

void AirPlaySource::render(gs_effect_t *effect)
{
  if (runtime_) {
    runtime_->render(effect);
  }
}

void AirPlaySource::request_restart() { restart(); }

void AirPlaySource::restart()
{
  AirPlaySettings settings;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    settings = settings_;
  }

  blog(LOG_INFO,
       "[obs-airplay-source] starting receiver '%s' on ports %d/%d",
       settings.receiver_name.c_str(), settings.raop_port,
       settings.airplay_port);
  if (!settings.enabled) {
    blog(LOG_INFO, "[obs-airplay-source] receiver disabled; not starting");
    stop();
    return;
  }
  runtime_->start(settings);
}

void AirPlaySource::stop()
{
  if (runtime_) {
    runtime_->stop();
  }
}

void airplay_source_get_defaults(obs_data_t *settings)
{
  obs_data_set_default_int(settings, "settings_schema_version",
                           kToolkitSettingsSchemaVersion);
  obs_data_set_default_bool(settings, "airplay_enabled", false);
  obs_data_set_default_bool(settings, "airplay_usb_tether_enabled", false);
  obs_data_set_default_string(settings, "airplay_usb_tether_device", "");
  obs_data_set_default_string(settings, "airplay_network_interface", "");
  obs_data_set_default_string(settings, "airplay_receiver_name",
                              kDefaultAirPlayReceiverName);
  obs_data_set_default_string(settings, "airplay_dll_path", "");
  obs_data_set_default_int(settings, "airplay_raop_port",
                           kDefaultAirPlayRaopPort);
  obs_data_set_default_int(settings, "airplay_port", kDefaultAirPlayPort);
  obs_data_set_default_string(settings, "airplay_resolution", "1440p");
  obs_data_set_default_bool(settings, "airplay_gpu_zero_copy", true);
  obs_data_set_default_bool(settings, "show_disconnected_frame", true);
}

obs_properties_t *airplay_source_get_properties(void *data)
{
  obs_properties_t *props = obs_properties_create();
  auto *source = static_cast<AirPlaySource *>(data);
  const AirPlaySettings current =
      source ? source->settings_snapshot() : AirPlaySettings{};

  obs_properties_add_bool(props, "airplay_enabled",
                          obs_module_text("AirPlaySource.Enabled"));

  obs_property_t *p_tether = obs_properties_add_bool(
      props, "airplay_usb_tether_enabled",
      obs_module_text("AirPlaySource.UsbTetherEnabled"));
  obs_property_set_modified_callback(p_tether, tether_toggle_modified);

  obs_property_t *p_usb_dev = obs_properties_add_list(
      props, "airplay_usb_tether_device",
      obs_module_text("AirPlaySource.UsbTetherDevice"), OBS_COMBO_TYPE_LIST,
      OBS_COMBO_FORMAT_STRING);
  populate_apple_usb_device_list(p_usb_dev, current.usb_tether_device);

  const IPhoneTetherStatus st = IPhoneTetherClient::Instance().GetStatus();
  obs_properties_add_text(props, "airplay_usb_tether_status",
                          format_tether_status_line(st).c_str(), OBS_TEXT_INFO);

  obs_properties_add_button2(props, "airplay_usb_tether_refresh",
                             obs_module_text("AirPlaySource.UsbTetherRefresh"),
                             tether_refresh_clicked, data);
  obs_properties_add_button2(props, "airplay_usb_tether_restart",
                             obs_module_text("AirPlaySource.UsbTetherRestart"),
                             tether_restart_clicked, data);

  obs_properties_add_text(props, "airplay_receiver_name",
                          obs_module_text("AirPlaySource.ReceiverName"),
                          OBS_TEXT_DEFAULT);

  obs_property_t *p_iface = obs_properties_add_list(
      props, "airplay_network_interface",
      obs_module_text("AirPlaySource.NetworkInterface"), OBS_COMBO_TYPE_LIST,
      OBS_COMBO_FORMAT_STRING);
  populate_network_interface_list(p_iface, current.network_interface);
  obs_properties_add_button2(
      props, "airplay_refresh_interfaces",
      obs_module_text("AirPlaySource.RefreshInterfaces"),
      refresh_interfaces_clicked, data);

  obs_property_t *res_list = obs_properties_add_list(
      props, "airplay_resolution",
      obs_module_text("AirPlaySource.Resolution"), OBS_COMBO_TYPE_LIST,
      OBS_COMBO_FORMAT_STRING);
  obs_property_list_add_string(
      res_list, obs_module_text("AirPlaySource.Resolution.1440p"), "1440p");
  obs_property_list_add_string(
      res_list, obs_module_text("AirPlaySource.Resolution.4k"), "4k");
  obs_property_list_add_string(
      res_list, obs_module_text("AirPlaySource.Resolution.Portrait2k"),
      "portrait_2k");
  obs_property_list_add_string(
      res_list, obs_module_text("AirPlaySource.Resolution.Portrait4k"),
      "portrait_4k");
  obs_property_list_add_string(
      res_list, obs_module_text("AirPlaySource.Resolution.1080p"), "1080p");

  obs_properties_add_bool(props, "airplay_gpu_zero_copy",
                          obs_module_text("AirPlaySource.GpuZeroCopy"));
  obs_properties_add_bool(
      props, "show_disconnected_frame",
      obs_module_text("AirPlaySource.ShowDisconnectedFrame"));

  obs_properties_add_path(props, "airplay_dll_path",
                          obs_module_text("AirPlaySource.DllPath"),
                          OBS_PATH_FILE, "airplay2dll.dll (*.dll)", nullptr);
  obs_properties_add_int(props, "airplay_raop_port",
                         obs_module_text("AirPlaySource.RaopPort"), 1, 65535,
                         1);
  obs_properties_add_int(props, "airplay_port",
                         obs_module_text("AirPlaySource.AirPlayPort"), 1, 65535,
                         1);
  obs_properties_add_button2(props, "airplay_restart",
                             obs_module_text("AirPlaySource.RestartReceiver"),
                             restart_clicked, data);

  const std::string diag_summary =
      source ? format_stream_telemetry_summary(source->telemetry_snapshot())
             : "Idle";
  obs_properties_add_text(
      props, "airplay_telemetry",
      (std::string(obs_module_text("AirPlaySource.TelemetryPrefix")) + " " +
       diag_summary)
          .c_str(),
      OBS_TEXT_INFO);
  obs_properties_add_button2(
      props, "airplay_refresh_diagnostics",
      obs_module_text("AirPlaySource.RefreshDiagnostics"),
      refresh_diagnostics_clicked, data);

  obs_properties_add_text(props, "airplay_help",
                          obs_module_text("AirPlaySource.Help"), OBS_TEXT_INFO);

  return props;
}
