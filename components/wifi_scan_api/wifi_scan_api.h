#pragma once

#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"
#include "esphome/core/progmem.h"
#include "esphome/components/ble_device_base/ble_device.h"
#include "esphome/components/ble_device_base/ble_hub_impl.h"
#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/components/wifi/wifi_component.h"
#include <esp_gap_ble_api.h>
#include <esp_gattc_api.h>
#include <esp_wifi.h>
#include <vector>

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
    if (this->connect_probe_) {
      // Versuchs-Zweig: Callback/App-Registrierung erfolgt spaeter (ersten
      // Sichtung), denn hier laeuft der BT-Stack noch nicht.
      probe_self_ = this;
    }
  }

  float get_setup_priority() const override {
    // Nach wifi (WIFI=250) aber vor web_server (WIFI-1)
    return setup_priority::WIFI - 0.5f;
  }

  bool canHandle(AsyncWebServerRequest *request) const override {
    char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
    StringRef url = request->url_to(url_buf);
    return url == ESPHOME_F("/scan") || url == ESPHOME_F("/ble") || url == ESPHOME_F("/presence") ||
           url == ESPHOME_F("/status") || url == ESPHOME_F("/probe") || url == ESPHOME_F("/");
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
    StringRef url = request->url_to(url_buf);

    if (url == ESPHOME_F("/scan")) {
      this->handle_scan_(request);
    } else if (url == ESPHOME_F("/ble")) {
      this->handle_ble_(request);
    } else if (url == ESPHOME_F("/presence")) {
      this->handle_presence_(request);
    } else if (url == ESPHOME_F("/probe")) {
      this->handle_probe_(request);
    } else if (url == ESPHOME_F("/status")) {
      this->handle_status_(request);
    } else if (url == ESPHOME_F("/")) {
      this->handle_index_(request);
    }
  }

  // Liefert true: alle Werbung passiert ungefiltert, der Ring wird gefüllt.
  bool parse_device(const ble_device_base::ESPBTDevice &device) override;

  // VERSUCHS-ZWEIG (connect_probe: in der YAML, Default aus):
  // Verbindungsaufbau zu jedem gesehenen Apple-Gerät, einer nach dem andern;
  // der Tracker-Scan wird dafür kurz pausiert. Ergebnis pro Gerät unter /probe.
  // nutze den freien GATC-Callback-Platz (BLE-Stack registriert ihn nur, wenn
  // ble_client mitbaut wird — dann würde dieser Zweig kollidieren; Versuchs-Status!)
  void set_connect_probe(bool on) { this->connect_probe_ = on; }
  void loop() override;

  // Bekannte Geräte (Presence) — MAC als uint64 wie address_uint64() plus
  // Klartextname, gesetzt von __init__.py aus known_devices: (YAML-Karte).
  void add_known_device(uint64_t mac, const char *label) {
    if (this->n_known_ >= KNOWN_MAX)
      return;
    auto &k = this->known_devs_[this->n_known_++];
    k.mac = mac;
    size_t i = 0;
    for (; i + 1 < sizeof(k.label) && label[i] != '\0'; i++)
      k.label[i] = label[i];
    k.label[i] = '\0';
  }

  // Hub wird von __init__.py gesetzt (cg.add(var.set_hub(...))), damit
  // /ble den Scan-Zustand melden kann, ohne esp32-blutig zu sein.
  void set_hub(ble_device_base::BLEHub *hub) { this->hub_ = hub; }

 protected:
  void handle_scan_(AsyncWebServerRequest *request);
  void handle_index_(AsyncWebServerRequest *request);
  void handle_ble_(AsyncWebServerRequest *request);
  void handle_status_(AsyncWebServerRequest *request);
  void handle_presence_(AsyncWebServerRequest *request);
  void handle_probe_(AsyncWebServerRequest *request);

  ble_device_base::BLEHub *hub_{nullptr};

  // Ring der letzten BLE-Sichtungen: max. 24 eindeutige MACs, ältester
  // UNBEKANNTER Platz wird zuerst verdrängt (siehe parse_device). parse_device
  // ruft der Tracker aus seiner loop(), der HTTP-Handler läuft im App-Loop —
  // gleicher Thread, kein Lock nötig.
  static const size_t BLE_RING_SIZE = 24;
  static const uint32_t BLE_STALE_MS = 120000;  // 2 min ohne Werbung -> verwerfen
  static const size_t KNOWN_MAX = 8;            // known_devices-Grenze der YAML
  struct BleSeen {
    // Format direkt bei der Sichtung (address_str_to): address_uint64()
    // invertiert auf LE-Speicher die Byte-Reihenfolge für Roh-Casts.
    char addr[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
    uint64_t addr64;  // zum Abgleich mit known_devices (druckreihenwert)
    int32_t rssi;
    uint32_t last_seen_ms;
    uint8_t name_len;
    char name[32];
    // Roh-Advertising-Kennung
    uint8_t kind;           // 0 unbekannt, 1 BTHome, 2 Xiaomi, 3 Ruuvi, 4 Victron,
                            // 5 Apple, 6 Google/FastPair, 7 Samsung, 8 Govee
    uint8_t n_company;      // Hersteller-CI-IDs (Manufacturer Data)
    uint16_t company[3];
    uint8_t n_svc;          // 16-bit-Service-UUIDs aus den AD-Listen
    uint16_t svc[4];
    uint16_t xpid;          // Xiaomi Product-ID (sonst 0)
    // entschlüsselte Sensorwerte, Sentinel = nicht vorhanden
    int16_t temp_x100;      // 0x7FFF
    uint16_t hum_x100;      // 0xFFFF
    uint8_t batt;           // 0xFF
    uint16_t mv;            // Batterie-/Gleichspannung in mV, 0xFFFF
    bool known;
    char label[28];         // Klartextname (für eigene Geräte), sonst ''
  };
  BleSeen ble_ring_[BLE_RING_SIZE]{};
  size_t ble_ring_len_{0};
  struct KnownDev {
    uint64_t mac;
    char label[28];
  };
  KnownDev known_devs_[KNOWN_MAX]{};
  size_t n_known_{0};

  // --- VERSUCHS-ZWEIG: GAP-Connect pro Apple-Sichtung -----------------------
  // Zustände pro Ziel: 0 wartend, 1 verbindung läuft, 2 ANTWORT (verbunden),
  // 3 abgelehnt (status!=0 im Complete-Event), 4 eigener Timeout,
  // 5 Connect-Aufruf fehlgeschlagen (busy, code in status).
  static const size_t PROBE_MAX = 12;
  static const uint32_t PROBE_CONNECT_MS = 12000;  // Bluedroid-Dauer je Versuch
  static const uint32_t PROBE_TIMEOUT_MS = 15000;  // eigener Abbruch
  static const uint32_t PROBE_COOLDOWN_MS = 3000;  // Pause zwischen Versuchen
  struct ProbeSlot {
    uint8_t bda[6];  // MSB-first, wie esp_bd_addr_t
    uint8_t addr_type;
    uint8_t state;
    uint8_t status;  // HCI/esp_err-Code bei 3/4/5
    uint16_t conn_id;
    uint32_t started_ms;
    uint32_t done_ms;
  };
  bool connect_probe_{false};
  ProbeSlot probe_pool_[PROBE_MAX]{};
  size_t probe_count_{0};
  // Maschinenzustand: 0 idle, 1 Scan gestoppt (Warten), 2 connect läuft,
  // 3 trenne, 4 Abkühlphase
  uint8_t probe_phase_{0};
  size_t probe_active_idx_{PROBE_MAX};
  uint32_t probe_phase_ms_{0};
  // eigener GATC-Client (nur im Versuchs-Zweig registriert)
  static constexpr uint8_t PROBE_APP_ID = 42;
  static WiFiScanApiComponent *probe_self_;
  static void probe_gattc_cb(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                             esp_ble_gattc_cb_param_t *param);
  void probe_gattc_event(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if, esp_ble_gattc_cb_param_t *param);
  esp_gatt_if_t probe_gatt_if_{0xFF};
  bool probe_registered_{false};

  // Decodierer (Service Data / Manufacturer Data), Framing aus den
  // ESPHome-Quellen bthome_ble.cpp / xiaomi_ble.cpp; Govee/Samsung/Apple nur
  // Klassifikation (Skalen nicht sicher belegt) — daher kein decode_govee_.
  static void decode_bthome_(BleSeen &e, const std::vector<uint8_t> &d);
  static void decode_xiaomi_(BleSeen &e, const std::vector<uint8_t> &d);
  static void decode_ruuvi_(BleSeen &e, const std::vector<uint8_t> &d);
  static void decode_victron_(BleSeen &e, const std::vector<uint8_t> &d);
};

}  // namespace esphome::wifi_scan_api

// Our dashboard page, compiled into progmem by __init__.py
// (extern_progmem_array emits the definition unqualified into the global
// namespace of main.cpp, so the extern declaration must stay global too).
extern const uint8_t WIFI_SCAN_API_INDEX_HTML[] PROGMEM;
extern const size_t WIFI_SCAN_API_INDEX_HTML_SIZE;
