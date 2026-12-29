# Übergabe — ESP32 WiFi Monitor (Watch_others), 29.12.2026 ~21:45

## Versuchs-Zweig: BLE-Connect-Sonde `/probe` (gemessen 29.12.)
- `connect_probe: true` (Default aus) — echte GATC-Connect-Versuche
  (`esp_ble_gattc_open`) gegen jede neue Apple-Sichtung, einer nach dem
  andern, max 12 Ziele; Scan wird je Versuch ~2–15 s pausiert und läuft
  danach weiter (gemessen: `scanning=True` wieder, Ring füllt sich).
- **Zwei Fallen beim Bau:** (1) IDF 6.1 hat kein `esp_ble_gap_connect` mehr —
  der Weg ist GATC open + `ESP_GATTC_OPEN_EVT`; (2) GATC-App nicht in
  `setup()` registrieren — BT-Stack läuft da noch nicht, REG_EVT bleibt aus,
  Maschine blockierte mit angehaltenem Scan. Jetzt: späte Registrierung im
  ersten erfolgreichen loop() + Phasen-Wächter.
- **Ergebnis live (12 Apple-Sichtungen angegangen): 5 antworten** (Link
  steht, hci=0x00), **7 bleiben still** (Timeout), 0 aktiv abgelehnt.
  Antworter-Adressen (rotierende Zufalls-MACs) bewusst nicht notiert —
  fremde Geräte-IDs bleiben aus dem Repo draußen. Nach dem letzten
  Versuch: `scanning=True`, Ring 21, Heap 79 kB — kein Festhängen, kein
  Leck. Repo-Default `connect_probe: false`.
- Board-Historie der DHCP-Adresse: .23 (27.12.) → .15 (29.12.) — Adresse
  driftet weiter, also stets über UART (`IP Address:` im Boot-Log) oder
  ARP gegen die Board-MAC neu messen; konkrete IP bewusst nicht notiert.

## Klarnamen + Churn-Fix (27.12. ~22:10 gemessen)
- `known_devices:` ist jetzt eine Karte `MAC: Klartextname` (`secrets.yaml`,
  git-ignoriert — Heimnetz-Namen/-MACs bleiben draußen). `/ble` (bei bekannten)
  und `/presence` geben `label` aus; Seite führt Klartname fett, Werbe-Name klein.
- **Wichtig:** die KARTE nutzt die **geworbene** MAC — bei den zwei H6008 ist
  das cloud+1 (`CE:9F:F3`, `BD:7A:29`), sonst trifft der Abgleich nie.
- **Churn-Fix:** Verdrängung opfert zuerst den ältesten UNBEKANNTEN Ringplatz;
  bekannter weicht nur wenn der ganze Ring bekannt ist. Ring 16→24.
  Bewiesen: 5 Sonden über 2,5 min, durchgehend 6/6 anwesend (Decke flackerte
  zuvor ständig). `config_hash` bleibt gleich, Build 22:08:59.

## BLE-Ausbau: Roh-Advertising, Präsenz, Sensor-Decode (gemessen 21:18)
- **`/ble` pro Gerät erweitert:** `kind` (bthome/xiaomi/ruuvi/victron/
  apple/google/samsung/govee), `company` (Manufacturer-CI-IDs), `svcs`
  (16-bit-Service-UUIDs), `xpid` (Xiaomi-Produkt-ID), `known`, und entschlüsselte
  `temp/hum/batt/mv` (Sentinel: fehlt). Framing aus den ESPHome-Quellen
  (`bthome_ble.cpp`: adv_info-Bits Verschlüsselt/MAC/Version, 0x2-Objekte;
  `xiaomi_ble.cpp`: 0x40-Datenflag, Offset 11/12, Typen 0x1004/06/0A/0D).
  Bewusst NICHT dekodiert: Govee — Skalen nicht sicher belegt, nur Kennung.
- **`/presence` neu:** `known_devices:` (MAC-Liste, max 8) in der YAML →
  `{configured, devices:[{address,name,present,rssi,age_s}]}`. Bewiesen war es
  live mit einer im Scan gesehenen Nachbar-MAC (`present:true, rssi:-78`); im
  Repo steht nur das kommentierte Beispiel — **eigene Geräte eintragen** und
  neu flashen (auf dem Board läuft bis dahin die Platzhalter-Fassung).
- **Rohmitschnitt im Log:** neue Sichtung → `BLE neu: <mac> <name> <rssi> art=n`
  (uart_ble3.log, 30+ Zeilen im ersten Fenster).
- Seite: BLE-Tabelle mit Spalte „Art & Werte" (Badges + T/H/B/W), Abschnitt
  „Bekannte Geräte" (Präsenz-Tabelle, nur bei konfigurierter Liste).
- Gemessen: fünf Endpunkte → 200; Apple-/Samsung-Kennungen und CI-IDs real;
  **kein BTHome/Xiaomi/Ruuvi/Victron-Sensor in Reichweite** — deren Decoder
  sind code-getestet gegen die ESPHome-Quelle, aber nicht am Live-Funk belegt.

## `/status` + Workflow (gemessen 20:33)
- **`GET /status`** (Handle in `wifi_scan_api.cpp`): `uptime_s` (millis),
  `free_heap`/`min_heap` (`esp_get_free_heap_size`,
  `esp_get_minimum_free_heap_size`), `config_hash` (`App.get_config_hash()`),
  `mac`, `wifi_connected`, `rssi` (`WiFiComponent::wifi_rssi()` — NICHT
  `get_rssi()`, das gehört zu `WiFiScanResult`), `ip`
  (`get_ip_addresses()` + `network::IPAddress::str_to`, Puffer
  `network::IP_ADDRESS_BUFFER_SIZE`), `ble_enabled`, `ble_devices`.
  Nachgemessen: `{"uptime_s":130,"free_heap":86756,...,"ip":"<board-ip>",
  "ble_devices":16}`, alle vier Endpunkte → 200 + valides JSON.
- Seite zeigt Systemblock (`/status`, 12 207 B ausgeliefert).
- **Workflow `/flash-verify`** gespeichert unter
  `.qwen/workflows/flash-verify.js`: Phasen Bauen → Flashen → Prüfen, drei
  agent() mit Schema, Early-return bei Fehler, Board-IP über mDNS/uart-Logs.
  `args`: `{config, device, ip}` (Defaults: esphome.yaml,
  /dev/cu.usbserial-01910418). Syntax als async-Body geprüft (node --check
  verbietet Top-Level-return, der Runner bettet es ein — erwartet).

## BLE-Umgebung (gemessen 20:20)
- `esp32_ble_tracker:` in `esphome.yaml`; Komponente lauscht über
  `ble_device_base.register_ble_device()` (neutraler Hub-Pfad, Slot-Zähler
  inklusive) und sammelt die letzten 16 MACs in einem Ring (2 min gültig).
- Neuer Endpunkt `GET /ble` → `{"ble_enabled":true,"scanning":true,"devices":[{address,name,rssi,age_s}]}`;
  nachgemessen: valides JSON, 16 Geräte (Nachbarschaft ist voll).
- **Zwei Fallen beim Bau:** (1) `PRIu32` expandiert nicht in einem C++-Raw-String —
  wörtlich als `%" PRIu32 "` ausgegeben; jetzt `%u` mit Cast. (2) Die MAC steckt
  im `ESPBTDevice` LSB-first im uint64 — für die Anzeige direkt
  `address_str_to()` in den Ring kopieren, kein Rückcast.
- Seite (`/`, jetzt 10 472 B) zeigt eine BLE-Tabelle (Name, MAC, RSSI,
  Alter); Auto-Refresh hängt `fetchBle()` an.

## Erledigt und gemessen
- **Eigene Startseite `/`** in `components/wifi_scan_api` eingebaut:
  - `__init__.py`: `index.html` neben der Config wird als Progmem-Array
    `WIFI_SCAN_API_INDEX_HTML` + `WIFI_SCAN_API_INDEX_HTML_SIZE` emittiert
    (`cg.extern_progmem_array`). web_server hat kein `files:`/`index:` —
    seine Startseite ist immer `build_index_html()`.
  - `wifi_scan_api.h/.cpp`: Handler auf `/` (zusätzlich zu `/scan`), liefert
    die Seite über `beginResponse(200, "text/html", …)` (Progmem-Pointer,
    keine RAM-Kopie). `send()` hat keine Progmem-Überladung.
  - extern-Deklaration muss **global** stehen (nach dem Namespace), weil
    `extern_progmem_array` unqualifiziert in main.cpp emittiert.
- **Echte WLAN-Zugangsdaten** (SSID + Passwort) liegen in `secrets.yaml`
  (git-ignoriert), `esphome.yaml` bindet sie per `!secret`. Board verbindet
  sich: `Connected`, `IP Address: <board-ip>` (`logs/uart_boot9.log`).
- **`/scan`-JSON-Fix**: die Elemente wurden ohne `{ }` ausgegeben
  (ungültiges JSON). Jetzt je Element `{"ssid":…,"hidden":false}` —
  nachgemessen: `json.load` OK, 7 Scans (`/tmp/esp_scan3.json`, 794 B).
- **HTTP-Beweis (gegen die Board-IP, gemessen):**
  - `GET /` → 200, 7947 B, `<title>ESP32 WiFi Monitor</title>` — unsere
    Seite, nicht die web_server-Indexseite.
  - `GET /scan` → 200, valides JSON mit 7 Scans.

## Offener Punkt
- Der AP-Fallback (`192.168.4.1`) läuft weiter im Retry-Zyklus mit; er ist
  nur bei WLAN-Ausfall relevant. Bei LAN-Verbindung ist die DHCP-Adresse des
  Boards maßgeblich (kann driftieren; neu messen via
  `arp -n -a | grep <MAC>` oder mDNS `esp32-monitor.local`).
- **Weitere Netzwerktypen, die dieses Board NICHT kann:** 5-GHz-WLAN (nur
  2,4-GHz-Radio), klassisches Bluetooth-Inquiry/BR-EDR-Gerätesuche (nur
  BLE-Werbung), Ethernet (kein PHY auf esp32dev), Zigbee/Thread/LoRa (kein
  Radio). BLE-Werbung ist die einzige zuschaltbare Funkstrecke — gebaut.
- **Noch nicht gebaut, aber möglich:** `/history` (Zeitreihe pro MAC, damit
  der RSSI-Verlauf über den Ring hinaus hält) — Kai wählte ihn nicht.
  Verschlüsselte BTHome/Ruuvi-Frames brauchen Bindkey je Gerät.

## Messwerkzeuge (im Repo)
- UART-Capture: `.venv/bin/python` + pyserial, Port `/dev/cu.usbserial-01910418`,
  Reset per RTS-Puls (`s.rts=True; sleep 0.1; s.rts=False`), Baud 115200.
- Compile-Logs: `logs/compile*.log`; Boot-Captures: `logs/uart_boot*.log`.
- Build-Verzeichnis: `.esphome/build/esp32-monitor/`, generierte main.cpp
  enthält das eingebettete HTML ab Zeile 31.
