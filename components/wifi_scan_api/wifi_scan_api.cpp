#include "wifi_scan_api.h"
#include "esphome/core/log.h"
#include "esphome/core/application.h"
#include "esphome/components/network/ip_address.h"
#include <esp_gap_ble_api.h>
#include <esp_gattc_api.h>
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
  const uint64_t addr64 = device.address_uint64();
  const uint32_t now = millis();
  auto name = device.get_name();
  size_t n = name.length();
  if (n > sizeof(this->ble_ring_[0].name))
    n = sizeof(this->ble_ring_[0].name);

  // Frame einmal entschlüsseln (Sentinels vorab)
  BleSeen fresh{};
  fresh.temp_x100 = 0x7FFF;
  fresh.hum_x100 = 0xFFFF;
  fresh.batt = 0xFF;
  fresh.mv = 0xFFFF;

  // Hersteller-CI-IDs (0xFF-AD, uuid = uint16 company) + Decoder
  for (const auto &md : device.get_manufacturer_datas()) {
    if (md.uuid.type() == ble_device_base::ESPBTUUID::Type::UUID16) {
      const uint16_t ci = md.uuid.uuid16();
      if (fresh.n_company < 3)
        fresh.company[fresh.n_company++] = ci;
      switch (ci) {
        case 0x004C:
          if (fresh.kind == 0)
            fresh.kind = 5;  // Apple
          break;
        case 0x0075:
          if (fresh.kind == 0)
            fresh.kind = 7;  // Samsung
          break;
        case 0x0499:
          fresh.kind = 3;
          decode_ruuvi_(fresh, md.data);  // nur RAWv5, sonst bleibt es bei der Kennung
          break;
        case 0x02E5:
          fresh.kind = 4;
          decode_victron_(fresh, md.data);
          break;
        case 0x8801:
          if (fresh.kind == 0)
            fresh.kind = 8;  // Govee — nur Kennung, Skalen nicht sicher belegt
          break;
        default:
          break;
      }
    }
  }

  // beworbene Service-UUIDs (16-bit)
  for (const auto &u : device.get_service_uuids()) {
    if (u.type() == ble_device_base::ESPBTUUID::Type::UUID16 && fresh.n_svc < 4)
      fresh.svc[fresh.n_svc++] = u.uuid16();
  }

  // Service Data: BTHome (0xFCD2), Xiaomi (0xFE95), Google FastPair (0xFE2C)
  for (const auto &sd : device.get_service_datas()) {
    if (sd.uuid.type() != ble_device_base::ESPBTUUID::Type::UUID16)
      continue;
    switch (sd.uuid.uuid16()) {
      case 0xFCD2:
        fresh.kind = 1;
        decode_bthome_(fresh, sd.data);
        break;
      case 0xFE95:
        fresh.kind = 2;
        decode_xiaomi_(fresh, sd.data);
        break;
      case 0xFE2C:
        if (fresh.kind == 0)
          fresh.kind = 6;  // Google FastPair
        break;
      default:
        break;
    }
  }

  // known-Abgleich (uint64-Wert == MAC in Druckreihenfolge) + Klartextname
  for (size_t i = 0; i < this->n_known_; i++) {
    if (this->known_devs_[i].mac == addr64) {
      fresh.known = true;
      memcpy(fresh.label, this->known_devs_[i].label, sizeof(fresh.label));
      break;
    }
  }

  // VERSUCH: neue Apple-Sichtung in die Connect-Warteschlange (einmal je MAC)
  if (this->connect_probe_ && fresh.kind == 5 && this->probe_count_ < PROBE_MAX) {
    bool seen = false;
    for (size_t i = 0; i < this->probe_count_; i++) {
      uint64_t m = 0;
      for (int b = 0; b < 6; b++)
        m = (m << 8) | this->probe_pool_[i].bda[b];
      if (m == addr64) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      auto &p = this->probe_pool_[this->probe_count_++];
      for (int b = 0; b < 6; b++)
        p.bda[b] = (uint8_t) ((addr64 >> ((5 - b) * 8)) & 0xFF);
      p.addr_type = (uint8_t) device.get_address_type();
      p.state = 0;
      p.status = 0;
      p.started_ms = 0;
      p.done_ms = 0;
    }
  }

  // existente Sichtung aktualisieren
  for (size_t i = 0; i < this->ble_ring_len_; i++) {
    if (this->ble_ring_[i].addr64 == addr64) {
      auto &e = this->ble_ring_[i];
      e.rssi = device.get_rssi();
      e.last_seen_ms = now;
      if (n > 0) {
        name.copy(e.name, n);
        e.name_len = n;
      }
      if (fresh.kind != 0)
        e.kind = fresh.kind;
      e.n_company = fresh.n_company;
      memcpy(e.company, fresh.company, sizeof(e.company));
      e.n_svc = fresh.n_svc;
      memcpy(e.svc, fresh.svc, sizeof(e.svc));
      if (fresh.xpid != 0)
        e.xpid = fresh.xpid;
      e.temp_x100 = fresh.temp_x100;
      e.hum_x100 = fresh.hum_x100;
      e.batt = fresh.batt;
      e.mv = fresh.mv;
      e.known = e.known || fresh.known;
      if (fresh.label[0] != '\0')
        memcpy(e.label, fresh.label, sizeof(e.label));
      return true;
    }
  }

  // neue Sichtung: freier Slot, sonst ältester Platz
  size_t slot;
  if (this->ble_ring_len_ < BLE_RING_SIZE) {
    slot = this->ble_ring_len_++;
  } else {
    // Verdrängung opfert zuerst den ältesten UNBEKANNTEN Platz — eigene (known)
    // Geräte dürfen durch Handy-Churn nicht aus /presence flackern. Nur wenn der
    // ganze Ring bekannt ist, weicht der älteste bekannte Platz.
    size_t best_unknown = SIZE_MAX, best_any = 0;
    for (size_t i = 0; i < BLE_RING_SIZE; i++) {
      if (this->ble_ring_[i].last_seen_ms < this->ble_ring_[best_any].last_seen_ms)
        best_any = i;
      if (!this->ble_ring_[i].known &&
          (best_unknown == SIZE_MAX || this->ble_ring_[i].last_seen_ms < this->ble_ring_[best_unknown].last_seen_ms))
        best_unknown = i;
    }
    slot = (best_unknown != SIZE_MAX) ? best_unknown : best_any;
  }
  auto &e = this->ble_ring_[slot];
  e = fresh;
  memcpy(e.addr, addr_buf, sizeof(e.addr));
  e.addr64 = addr64;
  e.rssi = device.get_rssi();
  e.last_seen_ms = now;
  e.name_len = n;
  if (n > 0)
    name.copy(e.name, n);
  // Rohmitschnitt: neue Sichtung im Log (Adresse, Name, Signal, Art)
  ESP_LOGI(TAG, "BLE neu: %s '%s' %d dBm art=%u", addr_buf, n ? e.name : "-", e.rssi, (unsigned) e.kind);
  return true;
}

// BTHome v2 (Service Data 0xFCD2): Framing wie bthome_ble.cpp — d[0]=adv_info
// (bit0 verschlüsselt, bit1 MAC, Version = bits5..7 == 2), dann Objekte
// [typ][wert]. Gelauscht wird nur die sicher belegte Teilmenge.
void WiFiScanApiComponent::decode_bthome_(BleSeen &e, const std::vector<uint8_t> &d) {
  if (d.size() < 2)
    return;
  const uint8_t adv = d[0];
  if (adv & 0x01)
    return;  // verschlüsselt — ohne Bindkey nicht lesbar
  if (((adv >> 5) & 0x07) != 0x02)
    return;  // nur v2
  size_t off = 1;
  if (adv & 0x02)
    off += 6;  // mitgelieferte MAC überspringen
  while (off < d.size()) {
    const uint8_t t = d[off++];
    size_t len = 0;
    switch (t) {
      case 0x00:
      case 0x01:
      case 0x2E:
      case 0x57:
        len = 1;
        break;
      case 0x02:
      case 0x03:
      case 0x0C:
      case 0x45:
        len = 2;
        break;
      default:
        return;  // unbekanntes Objekt: Schleife abbrechen (wie im Original)
    }
    if (off + len > d.size())
      return;
    const uint8_t *v = &d[off];
    off += len;
    switch (t) {
      case 0x01:  // Batterie %
        e.batt = v[0];
        break;
      case 0x02:  // Temperatur 0,01 °C, s16 LE
        e.temp_x100 = (int16_t) ((uint16_t) v[0] | ((uint16_t) v[1] << 8));
        break;
      case 0x03:  // Feuchte 0,01 %, u16 LE
        e.hum_x100 = (uint16_t) v[0] | ((uint16_t) v[1] << 8);
        break;
      case 0x2E:  // Feuchte u8 %
        e.hum_x100 = (uint16_t) v[0] * 100u;
        break;
      case 0x45:  // Temperatur 0,1 °C, s16 LE
        e.temp_x100 = (int16_t) ((int16_t) ((uint16_t) v[0] | ((uint16_t) v[1] << 8))) * 10;
        break;
      case 0x57:  // Temperatur s8 °C
        e.temp_x100 = (int16_t) (int8_t) v[0] * 100;
        break;
      case 0x0C:  // Batterie-/Quellspannung mV, u16 LE
        e.mv = (uint16_t) v[0] | ((uint16_t) v[1] << 8);
        break;
      default:
        break;
    }
  }
}

// Xiaomi (Service Data 0xFE95): d[0]-Bits — 0x40 Datenflag nötig, 0x08
// verschlüsselt (übersprungen), 0x20 -> Objektstart 12 statt 11; pid =
// d[2..3] little-endian; Objekte [typ_lo][typ_hi][len][wert]; Teiler wie
// xiaomi_ble.cpp (0x1004 /10, 0x1006 /10, 0x100A, 0x100D).
void WiFiScanApiComponent::decode_xiaomi_(BleSeen &e, const std::vector<uint8_t> &d) {
  if (d.size() < 5 || !(d[0] & 0x40) || (d[0] & 0x08))
    return;
  size_t off = (d[0] & 0x20) ? 12 : 11;
  e.xpid = (uint16_t) d[3] | ((uint16_t) d[2] << 8);
  while (off + 3 <= d.size()) {
    const uint16_t vt = (uint16_t) d[off] | ((uint16_t) d[off + 1] << 8);
    const uint8_t len = d[off + 2];
    off += 3;
    if (len < 1 || len > 4 || off + len > d.size())
      return;
    const uint8_t *v = &d[off];
    off += len;
    switch (vt) {
      case 0x1004:  // Temperatur s16 LE /10 °C
        if (len == 2)
          e.temp_x100 = (int16_t) ((int16_t) ((uint16_t) v[0] | ((uint16_t) v[1] << 8))) * 10;
        break;
      case 0x1006:  // Feuchte u16 LE /10 %
        if (len == 2)
          e.hum_x100 = (uint16_t) ((uint16_t) v[0] | ((uint16_t) v[1] << 8)) * 10;
        break;
      case 0x100A:  // Batterie u8 %
        if (len == 1)
          e.batt = v[0];
        break;
      case 0x100D:  // Temp s16 /10 + Hum u16 /10
        if (len == 4) {
          e.temp_x100 = (int16_t) ((int16_t) ((uint16_t) v[0] | ((uint16_t) v[1] << 8))) * 10;
          e.hum_x100 = (uint16_t) ((uint16_t) v[2] | ((uint16_t) v[3] << 8)) * 10;
        }
        break;
      default:
        break;
    }
  }
}

// Ruuvi RAWv5 (Manufacturer 0x0499, Byte 0 = 5): T s16 BE 0,01 °C
// (0x8000 = fehlt), H u16 BE 0,005 % (0xFFFF = fehlt),
// Spannung = 1500 mV + (u16 BE [15..16] >> 5) mV.
void WiFiScanApiComponent::decode_ruuvi_(BleSeen &e, const std::vector<uint8_t> &d) {
  if (d.size() < 17 || d[0] != 0x05)
    return;
  const int16_t t = (int16_t) ((uint16_t) d[1] << 8 | d[2]);
  if (t != (int16_t) 0x8000)
    e.temp_x100 = t;
  const uint16_t h = (uint16_t) d[3] << 8 | d[4];
  if (h != 0xFFFF)
    e.hum_x100 = h / 2;  // 0,005 % → 0,01 %-Schritte
  const uint16_t volt = (uint16_t) d[15] << 8 | d[16];
  e.mv = 1500 + (volt >> 5);
}

// Victron (Manufacturer 0x02E5, Payload 0x0C): Batterie % u24 BE, DC1 mV u16 LE.
void WiFiScanApiComponent::decode_victron_(BleSeen &e, const std::vector<uint8_t> &d) {
  if (d.size() < 4 || d[0] != 0x0C)
    return;
  const uint32_t bat = ((uint32_t) d[1] << 16) | ((uint32_t) d[2] << 8) | d[3];
  if (bat <= 100)
    e.batt = (uint8_t) bat;
  if (d.size() >= 6)
    e.mv = (uint16_t) d[4] | ((uint16_t) d[5] << 8);
}

void WiFiScanApiComponent::handle_ble_(AsyncWebServerRequest *request) {
  ESP_LOGD(TAG, "BLE endpoint called");

  const bool ble_enabled = this->hub_ != nullptr;
  const bool tracker_running = ble_enabled && this->hub_->scan_running();
  const uint32_t now = millis();

  static const char *const KINDS[] = {"",      "bthome", "xiaomi", "ruuvi",   "victron",
                                      "apple", "google", "samsung", "govee"};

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
    stream->printf(R"({"address":"%s","name":"%s","rssi":%d,"age_s":%u,"kind":"%s","known":%s)", entry.addr,
                   escaped_name, entry.rssi, (unsigned) ((now - entry.last_seen_ms) / 1000),
                   KINDS[entry.kind <= 8 ? entry.kind : 0], entry.known ? "true" : "false");
    if (entry.n_company != 0) {
      stream->print(ESPHOME_F(",\"company\":["));
      for (uint8_t c = 0; c < entry.n_company; c++)
        stream->printf("%s\"0x%04x\"", c ? "," : "", entry.company[c]);
      stream->print(ESPHOME_F("]"));
    }
    if (entry.n_svc != 0) {
      stream->print(ESPHOME_F(",\"svcs\":["));
      for (uint8_t s = 0; s < entry.n_svc; s++)
        stream->printf("%s\"0x%04x\"", s ? "," : "", entry.svc[s]);
      stream->print(ESPHOME_F("]"));
    }
    if (entry.xpid != 0)
      stream->printf(",\"xpid\":\"0x%04x\"", entry.xpid);
    if (entry.label[0] != '\0') {
      char escaped_label[28 * JSON_ESCAPE_MAX_EXPANSION + 1];
      json_escape_into_buffer(escaped_label, StringRef(entry.label));
      stream->printf(",\"label\":\"%s\"", escaped_label);
    }
    if (entry.temp_x100 != (int16_t) 0x7FFF) {
      // negatives Vorzeichen manuell (Ganzzahldivision rundet zur Null)
      if (entry.temp_x100 < 0)
        stream->printf(",\"temp\":-%u.%02u", (unsigned) (-entry.temp_x100 / 100),
                       (unsigned) (-entry.temp_x100 % 100));
      else
        stream->printf(",\"temp\":%u.%02u", (unsigned) (entry.temp_x100 / 100),
                       (unsigned) (entry.temp_x100 % 100));
    }
    if (entry.hum_x100 != (uint16_t) 0xFFFF)
      stream->printf(",\"hum\":%u.%02u", (unsigned) (entry.hum_x100 / 100), (unsigned) entry.hum_x100 % 100);
    if (entry.batt != 0xFF)
      stream->printf(",\"batt\":%u", (unsigned) entry.batt);
    if (entry.mv != (uint16_t) 0xFFFF)
      stream->printf(",\"mv\":%u", (unsigned) entry.mv);
    stream->print(ESPHOME_F("}"));
  }

  stream->print(ESPHOME_F("]}"));
  request->send(stream);
}

void WiFiScanApiComponent::handle_presence_(AsyncWebServerRequest *request) {
  ESP_LOGD(TAG, "Presence endpoint called");
  const uint32_t now = millis();

  AsyncResponseStream *stream = request->beginResponseStream(ESPHOME_F("application/json"));
  stream->addHeader(ESPHOME_F("cache-control"), ESPHOME_F("no-cache, no-store, must-revalidate"));
  stream->printf(R"({"configured":%u,"devices":[)", (unsigned) this->n_known_);

  for (size_t k = 0; k < this->n_known_; k++) {
    char addr_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
    // uint64 in Druckreihenfolge → von oben nach unten extrahieren
    uint8_t raw[6];
    for (int b = 0; b < 6; b++)
      raw[b] = (uint8_t) ((this->known_devs_[k].mac >> ((5 - b) * 8)) & 0xFF);
    format_mac_addr_upper(raw, addr_buf);

    char escaped_label[28 * JSON_ESCAPE_MAX_EXPANSION + 1];
    json_escape_into_buffer(escaped_label, StringRef(this->known_devs_[k].label));

    bool present = false;
    int32_t rssi = 0;
    uint32_t age_s = 0;
    char name[33] = {0};
    for (size_t i = 0; i < this->ble_ring_len_; i++) {
      const auto &e = this->ble_ring_[i];
      if (e.addr64 == this->known_devs_[k].mac && now - e.last_seen_ms <= BLE_STALE_MS) {
        present = true;
        rssi = e.rssi;
        age_s = (now - e.last_seen_ms) / 1000;
        memcpy(name, e.name, e.name_len);
        break;
      }
    }
    stream->printf(R"(%s{"address":"%s","label":"%s","name":"%s","present":%s,"rssi":%d,"age_s":%u})", k ? "," : "",
                   addr_buf, escaped_label, name, present ? "true" : "false", (int) rssi, (unsigned) age_s);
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

// --- VERSUCHS-ZWEIG: Connect-Sonde -------------------------------------------------
// Bluedroid erlaubt nicht Scan und Connect gleichzeitig; die Maschine pausiert
// dafür den Tracker-Scan kurz. Ereignisse laufen über esp32_ble-Callback im
// Haupt-Loop — gleiche Hand wie loop(), kein Lock nötig.
void WiFiScanApiComponent::loop() {
  if (!this->connect_probe_)
    return;
  const uint32_t now = millis();

  // GATC-App erst registrieren, wenn der BT-Stack hochgefahren ist (setup()
  // läuft zu früh). REG_EVT setzt dann probe_gatt_if_.
  if (!this->probe_registered_) {
    if (esp_ble_gattc_register_callback(&WiFiScanApiComponent::probe_gattc_cb) == ESP_OK) {
      esp_ble_gattc_app_register(PROBE_APP_ID);
      this->probe_registered_ = true;  // REG_EVT liefert probe_gatt_if_
    }
  }

  switch (this->probe_phase_) {
    case 0: {  // idle: nächstes wartendes Ziel suchen
      size_t idx = PROBE_MAX;
      for (size_t i = 0; i < this->probe_count_; i++) {
        if (this->probe_pool_[i].state == 0) {
          idx = i;
          break;
        }
      }
      if (idx == PROBE_MAX)
        return;
      this->probe_active_idx_ = idx;
      this->probe_pool_[idx].state = 1;
      this->probe_pool_[idx].started_ms = now;
      this->probe_phase_ = 1;
      this->probe_phase_ms_ = now;
      if (this->hub_ != nullptr && this->hub_->scan_running())
        this->hub_->stop_scan();
      ESP_LOGI(TAG, "probe: verbinde %02X:%02X:%02X:%02X:%02X:%02X (typ %u)", this->probe_pool_[idx].bda[0],
               this->probe_pool_[idx].bda[1], this->probe_pool_[idx].bda[2], this->probe_pool_[idx].bda[3],
               this->probe_pool_[idx].bda[4], this->probe_pool_[idx].bda[5], (unsigned) this->probe_pool_[idx].addr_type);
      break;
    }
    case 1: {  // Scan-Pause + REG_EVT abwarten, dann GATC-open anstoßen
      // Timeout: wenn nach 6 s kein gatt_if (REG_EVT ausblieb), nicht blockieren
      if (now - this->probe_phase_ms_ > 6000 && this->probe_gatt_if_ == 0xFF) {
        auto &p = this->probe_pool_[this->probe_active_idx_];
        p.state = 5;
        p.status = 0xEE;  // kein GATC-interface
        p.done_ms = now;
        this->probe_phase_ = 4;
        this->probe_phase_ms_ = now;
        if (this->hub_ != nullptr)
          this->hub_->start_scan_if_idle();
        break;
      }
      if (now - this->probe_phase_ms_ < 800 || this->probe_gatt_if_ == 0xFF)
        break;
      auto &p = this->probe_pool_[this->probe_active_idx_];
      esp_err_t err = esp_ble_gattc_open(this->probe_gatt_if_, p.bda, (esp_ble_addr_type_t) p.addr_type, true);
      if (err != ESP_OK) {
        p.state = 5;
        p.status = (uint8_t) (-err > 0xFF ? 0xFF : -err);
        p.done_ms = now;
        this->probe_phase_ = 4;
        this->probe_phase_ms_ = now;
        ESP_LOGW(TAG, "probe: gattc-open aufruf fehler %d", err);
        if (this->hub_ != nullptr)
          this->hub_->start_scan_if_idle();
      } else {
        this->probe_phase_ = 2;
        this->probe_phase_ms_ = now;
      }
      break;
    }
    case 2: {  // auf OPEN_EVT warten oder eigenen Timeout setzen
      auto &p = this->probe_pool_[this->probe_active_idx_];
      if (p.state != 1) {  // Event war schneller (2/3)
        this->probe_phase_ = (p.state == 2) ? 3 : 4;
        this->probe_phase_ms_ = now;
        break;
      }
      if (now - this->probe_phase_ms_ > PROBE_TIMEOUT_MS) {
        p.state = 4;  // Timeout — Gerät antwortet nicht auf CONNECT_IND
        p.done_ms = now;
        esp_ble_gattc_cancel_open_params_t cancel = {};
        cancel.gattc_if = this->probe_gatt_if_;
        memcpy(cancel.remote_bda, p.bda, 6);
        esp_ble_gattc_cancel_open(&cancel);
        this->probe_phase_ = 4;
        this->probe_phase_ms_ = now;
        if (this->hub_ != nullptr)
          this->hub_->start_scan_if_idle();
      }
      break;
    }
    case 3: {  // verbunden gewesen: Link schließen, dann Abkühlen
      auto &p = this->probe_pool_[this->probe_active_idx_];
      esp_ble_gattc_close(this->probe_gatt_if_, p.conn_id);
      this->probe_phase_ = 4;
      this->probe_phase_ms_ = now;
      if (this->hub_ != nullptr)
        this->hub_->start_scan_if_idle();
      break;
    }
    case 4:  // Abkühlphase
      if (now - this->probe_phase_ms_ > PROBE_COOLDOWN_MS) {
        this->probe_phase_ = 0;
        this->probe_active_idx_ = PROBE_MAX;
      }
      break;
    default:
      this->probe_phase_ = 0;
      break;
  }
}

WiFiScanApiComponent *WiFiScanApiComponent::probe_self_ = nullptr;

void WiFiScanApiComponent::probe_gattc_cb(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                          esp_ble_gattc_cb_param_t *param) {
  if (probe_self_ != nullptr)
    probe_self_->probe_gattc_event(event, gattc_if, param);
}

// Läuft im BT-Task (Bluedroid-Callback), nicht im Haupt-Loop — die Maschine
// liest die Zustandsbyte nur; für einen Versuchs-Zweig ohne Lock tragbar.
void WiFiScanApiComponent::probe_gattc_event(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                             esp_ble_gattc_cb_param_t *param) {
  if (event == ESP_GATTC_REG_EVT) {
    if (param->reg.app_id == PROBE_APP_ID && param->reg.status == ESP_GATT_OK) {
      this->probe_gatt_if_ = gattc_if;
      ESP_LOGI(TAG, "probe: gatc-app %u registriert (versuchszweig)", (unsigned) PROBE_APP_ID);
    }
    return;
  }
  if (!this->connect_probe_ || this->probe_phase_ != 2)
    return;
  auto &p = this->probe_pool_[this->probe_active_idx_];
  if (event == ESP_GATTC_OPEN_EVT) {
    if (memcmp(param->open.remote_bda, p.bda, 6) != 0)
      return;
    if (param->open.status == ESP_GATT_OK) {
      p.state = 2;  // ANTWORT: Link steht
      p.status = 0;
      p.conn_id = param->open.conn_id;
      ESP_LOGI(TAG, "probe: %02X:%02X:%02X:%02X:%02X:%02X ANTWORTET (verbunden)", p.bda[0], p.bda[1], p.bda[2],
               p.bda[3], p.bda[4], p.bda[5]);
    } else {
      p.state = 3;  // Antwort mit Ablehnung
      p.status = (uint8_t) param->open.status;
      ESP_LOGI(TAG, "probe: %02X:%02X:%02X:%02X:%02X:%02X abgelehnt status=0x%02X", p.bda[0], p.bda[1], p.bda[2],
               p.bda[3], p.bda[4], p.bda[5], (unsigned) p.status);
    }
    p.done_ms = millis();
  }
}

void WiFiScanApiComponent::handle_probe_(AsyncWebServerRequest *request) {
  const uint32_t now = millis();
  size_t answered = 0, rejected = 0, silent = 0, pending = 0;
  for (size_t i = 0; i < this->probe_count_; i++) {
    switch (this->probe_pool_[i].state) {
      case 0:
        pending++;
        break;
      case 1:
        break;
      case 2:
        answered++;
        break;
      case 3:
      case 5:
        rejected++;
        break;
      default:
        silent++;
        break;
    }
  }

  AsyncResponseStream *stream = request->beginResponseStream(ESPHOME_F("application/json"));
  stream->addHeader(ESPHOME_F("cache-control"), ESPHOME_F("no-cache, no-store, must-revalidate"));
  stream->printf(R"({"enabled":%s,"versuch":true,"antworten":%u,"abgelehnt":%u,"still":%u,"wartend":%u,"ziele":[)",
                 this->connect_probe_ ? "true" : "false", (unsigned) answered, (unsigned) rejected,
                 (unsigned) silent, (unsigned) pending);
  static const char *const STATES[] = {"wartend", "laeuft", "antwortet", "abgelehnt", "timeout", "fehler"};
  for (size_t i = 0; i < this->probe_count_; i++) {
    const auto &p = this->probe_pool_[i];
    char addr_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
    format_mac_addr_upper(p.bda, addr_buf);
    if (i != 0)
      stream->print(ESPHOME_F(","));
    stream->printf(R"({"address":"%s","state":"%s","hci":"0x%02x"})", addr_buf,
                   STATES[p.state <= 5 ? p.state : 0], (unsigned) p.status);
  }
  stream->print(ESPHOME_F("]}"));
  request->send(stream);
}

}  // namespace esphome::wifi_scan_api