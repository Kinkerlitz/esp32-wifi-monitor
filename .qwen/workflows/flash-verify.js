export const meta = {
  name: 'flash-verify',
  description: 'ESP32-Monitor: Config bauen, aufs Board flashen und alle HTTP-Endpunkte prüfen',
  whenToUse: 'Nach Änderungen an esphome.yaml oder components/wifi_scan_api: bauen → flashen → /, /scan, /ble, /status, /presence gegenprüfen',
  phases: [
    { title: 'Bauen', detail: 'esphome compile, Fehler aus dem Log melden' },
    { title: 'Flashen', detail: 'esphome upload über den seriellen Port, Hash prüfen' },
    { title: 'Prüfen', detail: 'Board-IP ermitteln, fünf HTTP-Endpunkte sondieren und JSON validieren' },
  ],
};

const ROOT = '/Users/kai/Watch_others';
const config = args?.config ?? 'esphome.yaml';
const device = args?.device ?? '/dev/cu.usbserial-01910418';
const knownIp = args?.ip;

const STEP = {
  type: 'object',
  properties: { ok: { type: 'boolean' }, note: { type: 'string' } },
  required: ['ok', 'note'],
};

phase('Bauen');
log(`Compile ${config} …`);
const build = await agent(
  `Arbeitsverzeichnis ${ROOT}. Führe aus: .venv/bin/esphome compile ${config} ` +
    `als EINEN foreground run_shell_command mit timeout 600000 (der Lauf braucht 3-6 Minuten). ` +
    `Bei Fehler: lies logs aus dem Kommandoausgang bzw. .esphome/build/*/build und zitiere die ` +
    `erste "error:"-Zeile. Ändere keine Dateien. Melde ok=true nur bei "Successfully compiled".`,
  { label: 'compile', schema: STEP },
);
if (!build || !build.ok) {
  return { phase: 'Bauen', ok: false, note: build ? build.note : 'compile-agent lieferte kein Ergebnis' };
}

phase('Flashen');
log(`Upload auf ${device} …`);
const flash = await agent(
  `Arbeitsverzeichnis ${ROOT}. Führe aus: .venv/bin/esphome upload ${config} --device ${device} ` +
    `als EINEN foreground run_shell_command mit timeout 300000. Gilt als ok nur bei "Hash of data ` +
    `verified" und "Successfully uploaded". Bei "Failed to connect" einmal wiederholen. Keine Dateien ` +
    `ändern. note: kurze Meldung inkl. Firmware-Größe falls sichtbar.`,
  { label: 'upload', schema: STEP },
);
if (!flash || !flash.ok) {
  return { phase: 'Flashen', ok: false, note: flash ? flash.note : 'upload-agent lieferte kein Ergebnis' };
}

phase('Prüfen');
log('Board-IP suchen, Endpunkte sonden …');
const verify = await agent(
  `Arbeitsverzeichnis ${ROOT}. Ein geflashtes ESP32 (ESPHome, Web-Server Port 80) braucht ~20-40 s ` +
    `zum Booten. Board-IP ermitteln: erst${knownIp ? ` die übergebene ${knownIp} versuchen, sonst` : ''}` +
    ` curl -m 5 -s http://esp32-monitor.local/status; wenn das scheitert, in ${ROOT}/logs/uart_boot*.log ` +
    `(neueste zuerst) nach "IP Address: 192.168." grepen. Dann fünf Sonden gegen http://<ip>/ ` +
    `(curl -m 10): "/" erwartet HTTP 200 und "<title>ESP32 WiFi Monitor</title>"; "/scan", "/ble", ` +
    `"/status", "/presence" erwartet HTTP 200 und mit python3 json-validierbares JSON (/scan: Feld "scans" Liste, ` +
    `/ble: Feld "devices", /status: Felder uptime_s, free_heap, ip, /presence: Feld "devices" mit "present"). ` +
    `Nichts ändern, nur messen. ` +
    `Melde ip und pro Pfad status(code), ok und note (Bsp: "7 scans").`,
  {
    label: 'probe',
    schema: {
      type: 'object',
      properties: {
        ip: { type: 'string' },
        results: {
          type: 'array',
          items: {
            type: 'object',
            properties: {
              path: { type: 'string' },
              status: { type: 'number' },
              ok: { type: 'boolean' },
              note: { type: 'string' },
            },
            required: ['path', 'status', 'ok', 'note'],
          },
        },
      },
      required: ['ip', 'results'],
    },
  },
);
if (!verify) {
  return { phase: 'Prüfen', ok: false, note: 'probe-agent lieferte kein Ergebnis' };
}

const failed = verify.results.filter((r) => !r.ok);
log(`${verify.results.length - failed.length}/${verify.results.length} Endpunkte ok, Board ${verify.ip}`);
return { ok: failed.length === 0, ip: verify.ip, results: verify.results };
