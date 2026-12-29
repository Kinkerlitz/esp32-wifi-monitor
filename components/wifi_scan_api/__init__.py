import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import ble_device_base
from esphome.const import CONF_ID
from esphome.core import CORE

CODEOWNERS = ["@kai"]
DEPENDENCIES = ["wifi", "web_server", "esp32_ble_tracker"]

CONF_WIFI_SCAN_API_ID = "wifi_scan_api_id"
CONF_KNOWN_DEVICES = "known_devices"
CONF_CONNECT_PROBE = "connect_probe"

wifi_scan_api_ns = cg.esphome_ns.namespace("wifi_scan_api")
WiFiScanApiComponent = wifi_scan_api_ns.class_("WiFiScanApiComponent", cg.Component)

CONFIG_SCHEMA = cv.Schema(
    {
        # Eigenständige Komponente: die Instanz wird von uns selbst erzeugt
        # (to_code), nicht von einer anderen Komponente bereitgestellt.
        cv.GenerateID(CONF_WIFI_SCAN_API_ID): cv.declare_id(WiFiScanApiComponent),
        # MACs, die als "anwesend" gemeldet werden (/presence) — Karte
        # MAC -> Klartextname; rotationsscheue Geräte brauchen ihre feste oder
        # zeitweilige MAC (die geworbene, nicht zwingend die Cloud-ID).
        cv.Optional(CONF_KNOWN_DEVICES, default={}): {cv.mac_address: cv.string},
        # VERSUCHS-ZWEIG: echte BLE-Connect-Versuche pro Apple-Sichtung;
        # pausiert den Scan kurz. /probe liefert die Ergebnisse je Gerät.
        cv.Optional(CONF_CONNECT_PROBE, default=False): cv.boolean,
    }
).extend(ble_device_base.BLE_DEVICE_SCHEMA)


async def to_code(config):
    # Request WiFi scan results be kept in memory (for scan endpoint)
    from esphome.components.wifi import request_wifi_scan_results, request_wifi_scan_results_lock

    request_wifi_scan_results()
    request_wifi_scan_results_lock()

    # Request log listener slot (for raw log endpoint)
    from esphome.components.logger import request_log_listener

    request_log_listener()

    var = cg.new_Pvariable(config[CONF_WIFI_SCAN_API_ID])
    await cg.register_component(var, config)

    # bekannte Geräte (Presence) — as_hex ist ein 0x…-Literal für uint64
    for mac, label in config[CONF_KNOWN_DEVICES].items():
        cg.add(var.add_known_device(mac.as_hex, label))

    # Versuchs-Zweig: eigener GATC-Client, in setup() registriert
    if config[CONF_CONNECT_PROBE]:
        cg.add(var.set_connect_probe(True))

    # BLE: als gelauschter Werbung-Listener am konfigurierten Tracker anmelden
    # (ble_device_base übernimmt Hub-Bindung und Listener-Slot-Zähler)
    hub = await cg.get_variable(config[ble_device_base.CONF_BLE_HUB_ID])
    cg.add(var.set_hub(hub))
    await ble_device_base.register_ble_device(var, config)

    # Our dashboard page: web_server has no files:/index: option, its index
    # page is always the built-in build_index_html(). We embed index.html
    # from the config directory as progmem and serve it via our / handler.
    index_path = CORE.config_path.parent / "index.html"
    if not index_path.is_file():
        raise cv.Invalid(f"index.html not found next to the config: {index_path}")
    content = index_path.read_bytes()
    cg.extern_progmem_array("WIFI_SCAN_API_INDEX_HTML", cg.uint8, list(content))
    cg.add_global(
        cg.RawExpression(
            f"constexpr size_t WIFI_SCAN_API_INDEX_HTML_SIZE = {len(content)}"
        )
    )
