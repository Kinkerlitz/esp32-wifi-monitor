#pragma once

#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"
#include "esphome/core/progmem.h"
#include "esphome/components/ble_device_base/ble_device.h"
#include "esphome/components/ble_device_base/ble_hub_impl.h"
#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/components/wifi/wifi_component.h"
#include <esp_wifi.h>

namespace esphome::wifi_scan_api {

/**
 * WiFi-Scan-API: HTTP-Endpunkte für drahtlose Netzwerk-Scans.
 *
 * Bietet Endpunkte:
 *   GET /           - Our own dashboard (index.html from progmem),
 *                     registered before the web_server built-in index handler
 *   GET /scan       - WiFi-Scan-Ergebnisse (SSID, BSSID, RSSI, Kanal, Auth)
 *   GET /ble        - zuletzt gesehene BLE-Werbung (MAC, Name, RSSI, Alter)
 *   GET /status     - Heap, Uptime, Signal, IP, Konfig-Hash
 *
 * Setup-Priorität: nach wifi, aber VOR web_server (WIFI-1), damit unser
 * /-Handler beim Handler-Scan vor dem web_server-eigenen Index-Handler steht.
 *
 * Der Index-Handler liefert eine Progmem-Seite aus, die __init__.py als
 * WIFI_SCAN_API_INDEX_HTML einbettet (aus index.html neben der Config).
 *
 * BLE: esp32_ble_tracker ist die einzige Funkstrecke, die dieses Board außer
 * WLAN noch scannen kann (BLE-Werbung, kein klassisches Inquiry). Die
 * gelauschten Geräte landen in einem kleinen Ring aus letzten Treffern pro
 * MAC — der Tracker liefert nur Werbung, keine Verbundliste.
 */
class WiFiScanApiComponent : public Component, public AsyncWebHandler, public ble_device_base::ESPBTDeviceListener {
 public:
  WiFiScanApiComponent() = default;

  void setup() override {
    // Scan-Ergebnisse behalten, auch wenn keine Station konfiguriert ist
    wifi::global_wifi_component->set_keep_scan_results(true);
    // /scan-Endpunkt registrieren; auch unser /, das vor dem
    // web_server-eigenen Index-Handler greifen muss
    web_server_base::global_web_server_base->add_handler(this);
    // BLE-Zuhörung geschieht per codegen (ble_device_base.register_ble_device),
    // nicht hier — sonst doppelte Registrierung
  }

  float get_setup_priority() const override {
    // Nach wifi (WIFI=250) aber vor web_server (WIFI-1)
    return setup_priority::WIFI - 0.5f;
  }

  bool canHandle(AsyncWebServerRequest *request) const override {
    char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
    StringRef url = request->url_to(url_buf);
    return url == ESPHOME_F("/scan") || url == ESPHOME_F("/ble") || url == ESPHOME_F("/status") ||
           url == ESPHOME_F("/");
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
    StringRef url = request->url_to(url_buf);

    if (url == ESPHOME_F("/scan")) {
      this->handle_scan_(request);
    } else if (url == ESPHOME_F("/ble")) {
      this->handle_ble_(request);
    } else if (url == ESPHOME_F("/status")) {
      this->handle_status_(request);
    } else if (url == ESPHOME_F("/")) {
      this->handle_index_(request);
    }
  }

  // Liefert true: alle Werbung passiert ungefiltert, der Ring wird gefüllt.
  bool parse_device(const ble_device_base::ESPBTDevice &device) override;

  // Hub wird von __init__.py gesetzt (cg.add(var.set_hub(...))), damit
  // /ble den Scan-Zustand melden kann, ohne esp32-blutig zu sein.
  void set_hub(ble_device_base::BLEHub *hub) { this->hub_ = hub; }

 protected:
  void handle_scan_(AsyncWebServerRequest *request);
  void handle_index_(AsyncWebServerRequest *request);
  void handle_ble_(AsyncWebServerRequest *request);
  void handle_status_(AsyncWebServerRequest *request);

  ble_device_base::BLEHub *hub_{nullptr};

  // Ring der letzten BLE-Sichtungen: max. 16 eindeutige MACs, ältester Platz
  // wird verdrängt. parse_device ruft der Tracker aus seiner loop(), der
  // HTTP-Handler läuft im App-Loop — gleicher Thread, kein Lock nötig.
  static const size_t BLE_RING_SIZE = 16;
  static const uint32_t BLE_STALE_MS = 120000;  // 2 min ohne Werbung -> verwerfen
  struct BleSeen {
    // Format direkt bei der Sichtung (address_str_to): address_uint64()
    // invertiert auf LE-Speicher die Byte-Reihenfolge für Roh-Casts.
    char addr[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
    int32_t rssi;
    uint32_t last_seen_ms;
    uint8_t name_len;
    char name[32];
  };
  BleSeen ble_ring_[BLE_RING_SIZE]{};
  size_t ble_ring_len_{0};
};

}  // namespace esphome::wifi_scan_api

// Our dashboard page, compiled into progmem by __init__.py
// (extern_progmem_array emits the definition unqualified into the global
// namespace of main.cpp, so the extern declaration must stay global too).
extern const uint8_t WIFI_SCAN_API_INDEX_HTML[] PROGMEM;
extern const size_t WIFI_SCAN_API_INDEX_HTML_SIZE;
