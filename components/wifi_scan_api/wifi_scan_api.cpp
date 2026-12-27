#include "wifi_scan_api.h"
#include "esphome/core/log.h"
#include "esphome/core/application.h"
#include "esphome/components/network/ip_address.h"
#include <esp_system.h>
#include <cstring>

namespace esphome::wifi_scan_api {

static const char *const TAG = "wifi_scan_api";

void WiFiScanApiComponent::handle_scan_(AsyncWebServerRequest *request) {
  ESP_LOGD(TAG, "Scan endpoint called");

  // WiFi-Component-Status abrufen
  bool wifi_connected = wifi::global_wifi_component->is_connected();
  bool has_sta = wifi::global_wifi_component->has_sta();

  char mac_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  const char *mac_str = get_mac_address_pretty_into_buffer(mac_buf);

  // JSON-Stream erstellen
  AsyncResponseStream *stream = request->beginResponseStream(ESPHOME_F("application/json"));
  stream->addHeader(ESPHOME_F("cache-control"), ESPHOME_F("no-cache, no-store, must-revalidate"));

  // Basis-Struktur
  stream->printf(R"({"wifi_connected":%s,"has_sta":%s,"mac":"%s","scans":[)",
                 wifi_connected ? "true" : "false",
                 has_sta ? "true" : "false",
                 mac_str);

  // Scan-Ergebnisse ausgeben
  {
    wifi::ScanResultsLock lock(wifi::global_wifi_component);
    const auto &results = wifi::global_wifi_component->get_scan_result();

    if (results.empty()) {
      ESP_LOGD(TAG, "No scan results available");
      stream->print(ESPHOME_F("]}"));
      request->send(stream);
      return;
    }

    // Erstes Element ohne Komma
    bool first = true;
    
    for (const auto &scan : results) {
      char bssid_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
      auto bssid = scan.get_bssid();
      format_mac_addr_upper(bssid.data(), bssid_buf);

      char ssid_buf[33];
      auto ssid_ref = scan.get_ssid();
      size_t ssid_len = ssid_ref.length();
      if (ssid_len > 32) ssid_len = 32;
      ssid_ref.copy(ssid_buf, ssid_len);
      ssid_buf[ssid_len] = '\0';

      // JSON-Escaping für SSID (könnte Sonderzeichen enthalten)
      char escaped_ssid[32 * JSON_ESCAPE_MAX_EXPANSION + 1];
      json_escape_into_buffer(escaped_ssid, ssid_ref);

      if (!first) {
        stream->print(ESPHOME_F(","));
      }
      first = false;

      stream->printf(R"({"ssid":"%s","bssid":"%s","rssi":%d,"channel":%d,"auth":%s,"hidden":%s})",
                     escaped_ssid,
                     bssid_buf,
                     scan.get_rssi(),
                     scan.get_channel(),
                     scan.get_with_auth() ? "true" : "false",
                     scan.get_is_hidden() ? "true" : "false");
    }
  }

  stream->print(ESPHOME_F("]}"));
  request->send(stream);

  ESP_LOGI(TAG, "Scan results sent: %zu entries", wifi::global_wifi_component->get_scan_result().size());
}

void WiFiScanApiComponent::handle_index_(AsyncWebServerRequest *request) {
  ESP_LOGD(TAG, "Index endpoint called");

  // ESP32 keeps the page in flash: serve the progmem pointer directly, no RAM copy.
  // send() has no progmem overload; beginResponse does (AsyncWebServerResponseProgmem).
  request->send(request->beginResponse(200, ESPHOME_F("text/html"), WIFI_SCAN_API_INDEX_HTML,
                                       WIFI_SCAN_API_INDEX_HTML_SIZE));
}

bool WiFiScanApiComponent::parse_device(const ble_device_base::ESPBTDevice &device) {
  char addr_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  device.address_str_to(addr_buf);
  const uint32_t now = millis();
  auto name = device.get_name();
  size_t n = name.length();
  if (n > sizeof(this->ble_ring_[0].name))
    n = sizeof(this->ble_ring_[0].name);

  // existente Sichtung aktualisieren
  for (size_t i = 0; i < this->ble_ring_len_; i++) {
    if (strcmp(this->ble_ring_[i].addr, addr_buf) == 0) {
      auto &e = this->ble_ring_[i];
      e.rssi = device.get_rssi();
      e.last_seen_ms = now;
      if (n > 0) {
        name.copy(e.name, n);
        e.name_len = n;
      }
      return true;
    }
  }

  // neue Sichtung: freier Slot, sonst ältester Platz
  size_t slot;
  if (this->ble_ring_len_ < BLE_RING_SIZE) {
    slot = this->ble_ring_len_++;
  } else {
    slot = 0;
    for (size_t i = 1; i < BLE_RING_SIZE; i++) {
      if (this->ble_ring_[i].last_seen_ms < this->ble_ring_[slot].last_seen_ms)
        slot = i;
    }
  }
  auto &e = this->ble_ring_[slot];
  memcpy(e.addr, addr_buf, sizeof(e.addr));
  e.rssi = device.get_rssi();
  e.last_seen_ms = now;
  e.name_len = n;
  if (n > 0)
    name.copy(e.name, n);
  return true;
}

void WiFiScanApiComponent::handle_ble_(AsyncWebServerRequest *request) {
  ESP_LOGD(TAG, "BLE endpoint called");

  const bool ble_enabled = this->hub_ != nullptr;
  const bool tracker_running = ble_enabled && this->hub_->scan_running();
  const uint32_t now = millis();

  AsyncResponseStream *stream = request->beginResponseStream(ESPHOME_F("application/json"));
  stream->addHeader(ESPHOME_F("cache-control"), ESPHOME_F("no-cache, no-store, must-revalidate"));
  stream->printf(R"({"ble_enabled":%s,"scanning":%s,"devices":[)", ble_enabled ? "true" : "false",
                 tracker_running ? "true" : "false");

  bool first = true;
  for (size_t i = 0; i < this->ble_ring_len_; i++) {
    const auto &entry = this->ble_ring_[i];
    if (now - entry.last_seen_ms > BLE_STALE_MS)
      continue;

    // Name escapen (StringRef auf das Array, Länge name_len)
    char escaped_name[32 * JSON_ESCAPE_MAX_EXPANSION + 1];
    json_escape_into_buffer(escaped_name, StringRef(entry.name, entry.name_len));

    if (!first) {
      stream->print(ESPHOME_F(","));
    }
    first = false;
    stream->printf(R"({"address":"%s","name":"%s","rssi":%d,"age_s":%u})", entry.addr, escaped_name,
                   entry.rssi, (unsigned) ((now - entry.last_seen_ms) / 1000));
  }

  stream->print(ESPHOME_F("]}"));
  request->send(stream);
}

void WiFiScanApiComponent::handle_status_(AsyncWebServerRequest *request) {
  ESP_LOGD(TAG, "Status endpoint called");

  const bool wifi_connected = wifi::global_wifi_component->is_connected();
  // WiFiComponent nennt die Methode wifi_rssi(), get_rssi() gehört zu WiFiScanResult
  const int8_t rssi = wifi::global_wifi_component->wifi_rssi();

  // erste gesetzte IPv4-Adresse holen
  char ip_buf[network::IP_ADDRESS_BUFFER_SIZE] = {0};
  auto ips = wifi::global_wifi_component->get_ip_addresses();
  for (const auto &ip : ips) {
    if (ip.is_set() && ip.is_ip4()) {
      ip.str_to(ip_buf);
      break;
    }
  }

  char mac_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  const char *mac_str = get_mac_address_pretty_into_buffer(mac_buf);
  const uint32_t uptime_s = millis() / 1000u;
  const uint32_t free_heap = esp_get_free_heap_size();
  const uint32_t min_heap = esp_get_minimum_free_heap_size();

  AsyncResponseStream *stream = request->beginResponseStream(ESPHOME_F("application/json"));
  stream->addHeader(ESPHOME_F("cache-control"), ESPHOME_F("no-cache, no-store, must-revalidate"));

  // keine PRIu-Makros im Raw-String (expandieren dort nicht) — %u mit Cast
  stream->printf(R"({"uptime_s":%u,"free_heap":%u,"min_heap":%u,"config_hash":"0x%08x","mac":"%s",)",
                 (unsigned) uptime_s, (unsigned) free_heap, (unsigned) min_heap,
                 (unsigned) App.get_config_hash(), mac_str);
  stream->printf(R"("wifi_connected":%s,"rssi":%d,"ip":"%s",)", wifi_connected ? "true" : "false",
                 (int) rssi, ip_buf);
  stream->printf(R"("ble_enabled":%s,"ble_devices":%u})", this->hub_ != nullptr ? "true" : "false",
                 (unsigned) this->ble_ring_len_);

  request->send(stream);
}

}  // namespace esphome::wifi_scan_api