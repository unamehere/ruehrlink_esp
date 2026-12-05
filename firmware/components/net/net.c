#include "net.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs.h"

#include "diag.h"
#include "net_priv.h"

static const char *TAG = "net";

static const char WPS_RUNNING[] = "running";
static const char WPS_OK[] = "ok";
static const char WPS_TIMEOUT[] = "timeout";
static const char WPS_FAILED[] = "failed";
static const char WPS_OVERLAP[] = "overlap";

#define NVS_NS "net"
#define AP_PASS_LEN 12
#define RECONNECT_MIN_MS 2000
#define RECONNECT_MAX_MS 60000

static char s_id[5];               // "98C0"
static char s_ap_ssid[33];         // aktuell aktiv (Entwicklung: evtl. Überschreibung)
static char s_ap_ssid_fixed[33];   // festgeschrieben im NVS, z. B. "Ruehrlink-98C0" (F18)
static char s_ap_pass[64];
static char s_hostname[20];        // "ruehrlink-98c0"

static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static esp_timer_handle_t s_reconnect_timer;
static uint32_t s_backoff_ms = RECONNECT_MIN_MS;
static volatile bool s_home_connected;
// WPS (Taste am Router, feat-004): NULL = nie gestartet, sonst running | ok | timeout | failed | overlap
static const char *volatile s_wps;
static volatile bool s_home_paused;
static volatile uint8_t s_last_reason;  // letzter Trennungsgrund Heim-WLAN (0 = keiner)
static bool s_temp_active;          // STA steckt gerade in einem fremden WLAN (Kopplung)
static wifi_config_t s_home_saved;
static char s_home_pass[65];      // nur zum Maskieren im Diagnose-Log (diag)

// ---------------------------------------------------------------------------
// Identität und AP-Passwort

static void init_identity(void)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_id, sizeof(s_id), "%02X%02X", mac[4], mac[5]);
    snprintf(s_hostname, sizeof(s_hostname), "ruehrlink-%02x%02x", mac[4], mac[5]);
}

// Name des Maschinen-WLANs: nur beim allerersten Start aus Produktname + MAC gebildet, danach immer
// aus dem NVS. Die Maschine kennt ihn seit der Kopplung – ein Update (z. B. eine Umbenennung des
// Produkts) darf ihn deshalb nie ändern (F18). Boxen ohne Eintrag (bis 0.4.0) schreiben beim ersten
// Start mit dieser Firmware den bisherigen Namen fest – das ist genau der, den die Maschine kennt.
// Nur ein Werksreset löscht ihn (Namensraum "net"), danach muss die Maschine ohnehin neu gekoppelt werden.
static void load_ap_ssid(void)
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open(NVS_NS, NVS_READWRITE, &h));
    size_t len = sizeof(s_ap_ssid_fixed);
    if (nvs_get_str(h, "ap_ssid", s_ap_ssid_fixed, &len) != ESP_OK || !s_ap_ssid_fixed[0]) {
        snprintf(s_ap_ssid_fixed, sizeof(s_ap_ssid_fixed), "Ruehrlink-%s", s_id);
        ESP_ERROR_CHECK(nvs_set_str(h, "ap_ssid", s_ap_ssid_fixed));
        ESP_ERROR_CHECK(nvs_commit(h));
        ESP_LOGI(TAG, "Name des Maschinen-WLANs festgeschrieben: %s", s_ap_ssid_fixed);
    }
    nvs_close(h);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s", s_ap_ssid_fixed);
}

// Pro Gerät zufällig, beim ersten Start erzeugt (siehe docs/architektur.md).
static void load_ap_password(void)
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open(NVS_NS, NVS_READWRITE, &h));
    size_t len = sizeof(s_ap_pass);
    if (nvs_get_str(h, "ap_pass", s_ap_pass, &len) != ESP_OK) {
        static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";  // ohne l/1/o/0
        for (int i = 0; i < AP_PASS_LEN; i++) {
            s_ap_pass[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
        }
        s_ap_pass[AP_PASS_LEN] = '\0';
        ESP_ERROR_CHECK(nvs_set_str(h, "ap_pass", s_ap_pass));
        ESP_ERROR_CHECK(nvs_commit(h));
        ESP_LOGI(TAG, "neues AP-Passwort erzeugt");
    }
    nvs_close(h);
}

// Entwicklung: Zugangsdaten, die tools/dev_nvs.py direkt in den NVS des Geräts geschrieben hat.
// Sie liegen nie in einer Datei im Repo. Ab der Bluetooth-Einrichtung nicht mehr nötig.
//   dev_ap_ssid / dev_ap_pass     Maschinen-WLAN überschreiben (Maschine schon anders gekoppelt)
//   dev_home_ssid / dev_home_pass Heim-WLAN einmalig übernehmen (danach gelöscht)
#if CONFIG_RL_DEVELOPER_MODE
static void load_dev_overrides(char *home_ssid, size_t ssid_len, char *home_pass, size_t pass_len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    char ssid[33];
    size_t len = sizeof(ssid);
    if (nvs_get_str(h, "dev_ap_ssid", ssid, &len) == ESP_OK && ssid[0]) {
        size_t plen = sizeof(s_ap_pass);
        if (nvs_get_str(h, "dev_ap_pass", s_ap_pass, &plen) == ESP_OK) {
            snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s", ssid);
            ESP_LOGW(TAG, "Entwicklung: Maschinen-WLAN aus NVS (%s)", s_ap_ssid);
        }
    }
    len = ssid_len;
    if (nvs_get_str(h, "dev_home_ssid", home_ssid, &len) == ESP_OK) {
        len = pass_len;
        if (nvs_get_str(h, "dev_home_pass", home_pass, &len) != ESP_OK) home_pass[0] = '\0';
        nvs_erase_key(h, "dev_home_ssid");
        nvs_erase_key(h, "dev_home_pass");
        nvs_commit(h);
    }
    nvs_close(h);
}
#endif

// ---------------------------------------------------------------------------
// Heim-WLAN: Verbinden mit Backoff, Pause für die Maschinen-Kopplung

static void connect_home(void)
{
    if (s_home_paused || s_wps == WPS_RUNNING || !net_home_configured()) return;
    esp_wifi_connect();
}

static void reconnect_cb(void *arg)
{
    s_home_paused = false;
    connect_home();
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_STA_START:
        connect_home();
        break;
    case WIFI_EVENT_STA_DISCONNECTED: {
        wifi_event_sta_disconnected_t *e = data;
        s_home_connected = false;
        if (!s_temp_active) s_last_reason = e->reason;
        // Während WPS trennt der Supplicant selbst – nicht dazwischen neu verbinden.
        if (s_home_paused || s_wps == WPS_RUNNING) break;
        ESP_LOGW(TAG, "Heim-WLAN getrennt (Grund %d), neuer Versuch in %lu s", e->reason,
                 (unsigned long)(s_backoff_ms / 1000));
        esp_timer_stop(s_reconnect_timer);
        esp_timer_start_once(s_reconnect_timer, (uint64_t)s_backoff_ms * 1000);
        s_backoff_ms = s_backoff_ms * 2 > RECONNECT_MAX_MS ? RECONNECT_MAX_MS : s_backoff_ms * 2;
        break;
    }
    case WIFI_EVENT_STA_WPS_ER_SUCCESS: {
        // Zugangsdaten vom Router: wie rl-wifi weiter (speichern, verbinden). Ohne Liste hat der Supplicant sie
        // schon in die Station-Konfiguration geschrieben.
        const wifi_event_sta_wps_er_success_t *e = data;
        esp_timer_stop(s_reconnect_timer);
        s_backoff_ms = RECONNECT_MIN_MS;
        s_last_reason = 0;  // alter Fehler (z. B. falsches Passwort vorher) gilt nicht mehr
        esp_err_t err = ESP_OK;
        if (e && e->ap_cred_cnt > 1) {
            // Mehrere Netze (oft 2,4 + 5 GHz): erstes nehmen. Der C6 kann nur 2,4 GHz – passt es nicht, meldet
            // rl-info not_found; am Gerät mit Dualband-Router prüfen (feat-004).
            char ssid[33] = {0}, pass[65] = {0};
            memcpy(ssid, e->ap_cred[0].ssid, sizeof(e->ap_cred[0].ssid));
            memcpy(pass, e->ap_cred[0].passphrase, sizeof(e->ap_cred[0].passphrase));
            esp_wifi_wps_disable();
            s_wps = WPS_OK;  // vor net_home_set: connect_home verbindet sonst nicht (WPS-Sperre)
            err = net_home_set(ssid, pass);
            memset(pass, 0, sizeof(pass));
        } else {
            // Ein Netz: der Supplicant hat die Station schon konfiguriert (inkl. passender Sicherheit, z. B.
            // WPA statt WPA2) und verbindet selbst – nicht noch einmal trennen/überschreiben.
            wifi_config_t cfg = {0};
            esp_wifi_get_config(WIFI_IF_STA, &cfg);
            memset(s_home_pass, 0, sizeof(s_home_pass));
            memcpy(s_home_pass, cfg.sta.password, sizeof(cfg.sta.password));
            esp_wifi_wps_disable();
        }
        s_wps = err == ESP_OK ? WPS_OK : WPS_FAILED;
        ESP_LOGI(TAG, "WPS: Zugangsdaten erhalten (%u Netz(e))", e ? e->ap_cred_cnt : 0);
        // Der Supplicant verbindet schon vor diesem Ereignis (1 s Verzögerung); scheiterte das in der Zwischenzeit,
        // wurde DISCONNECTED wegen der WPS-Sperre ignoriert – dann jetzt selbst neu versuchen.
        if (err == ESP_OK && !s_home_connected) connect_home();
        break;
    }
    case WIFI_EVENT_STA_WPS_ER_TIMEOUT:
    case WIFI_EVENT_STA_WPS_ER_FAILED:
    case WIFI_EVENT_STA_WPS_ER_PBC_OVERLAP:
        esp_wifi_wps_disable();
        s_wps = id == WIFI_EVENT_STA_WPS_ER_TIMEOUT       ? WPS_TIMEOUT
                : id == WIFI_EVENT_STA_WPS_ER_PBC_OVERLAP ? WPS_OVERLAP
                                                          : WPS_FAILED;
        ESP_LOGW(TAG, "WPS beendet: %s", s_wps);
        s_backoff_ms = RECONNECT_MIN_MS;
        connect_home();  // war schon ein Heim-WLAN gespeichert, wieder damit versuchen
        break;
    case WIFI_EVENT_AP_STACONNECTED: {
        wifi_event_ap_staconnected_t *e = data;
        ESP_LOGI(TAG, "Geraet im Maschinen-WLAN: " MACSTR, MAC2STR(e->mac));
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        wifi_event_ap_stadisconnected_t *e = data;
        ESP_LOGI(TAG, "Geraet hat Maschinen-WLAN verlassen: " MACSTR, MAC2STR(e->mac));
        break;
    }
    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        s_home_connected = true;
        if (s_temp_active) {
            ESP_LOGI(TAG, "im fremden WLAN: " IPSTR, IP2STR(&e->ip_info.ip));
            return;
        }
        s_backoff_ms = RECONNECT_MIN_MS;
        s_last_reason = 0;
        ESP_LOGI(TAG, "Heim-WLAN verbunden: " IPSTR " (%s.local)", IP2STR(&e->ip_info.ip), s_hostname);
    } else if (id == IP_EVENT_ASSIGNED_IP_TO_CLIENT) {
        ip_event_assigned_ip_to_client_t *e = data;
        ESP_LOGI(TAG, "Maschinen-WLAN vergibt " IPSTR, IP2STR(&e->ip));
    }
}

bool net_home_configured(void)
{
    if (s_temp_active) return s_home_saved.sta.ssid[0] != '\0';
    wifi_config_t cfg = {0};
    return esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK && cfg.sta.ssid[0] != '\0';
}

// ---------------------------------------------------------------------------
// Vorübergehend in ein fremdes, offenes WLAN (Setup-WLAN des Geräts bei der Kopplung)

esp_err_t net_temp_join(const char *prefix, char *ssid_out, size_t ssid_len, uint32_t timeout_s)
{
    // Heim-WLAN merken und trennen; die neue STA-Konfiguration nur im RAM halten
    esp_wifi_get_config(WIFI_IF_STA, &s_home_saved);
    s_temp_active = true;
    s_home_paused = true;
    esp_timer_stop(s_reconnect_timer);
    esp_wifi_disconnect();

    wifi_ap_record_t best = {0};
    bool found = false;
    for (int attempt = 0; attempt < 5 && !found; attempt++) {
        wifi_scan_config_t sc = {.show_hidden = false};
        if (esp_wifi_scan_start(&sc, true) != ESP_OK) continue;
        uint16_t n = 20;
        wifi_ap_record_t recs[20];
        esp_wifi_scan_get_ap_records(&n, recs);
        for (int i = 0; i < n; i++) {
            if (strncmp((char *)recs[i].ssid, prefix, strlen(prefix)) == 0 && (!found || recs[i].rssi > best.rssi)) {
                best = recs[i];
                found = true;
            }
        }
        if (!found) vTaskDelay(pdMS_TO_TICKS(2000));
    }
    if (!found) {
        ESP_LOGW(TAG, "kein WLAN \"%s...\" gefunden", prefix);
        return ESP_ERR_NOT_FOUND;
    }
    snprintf(ssid_out, ssid_len, "%s", (char *)best.ssid);
    ESP_LOGI(TAG, "verbinde mit %s (Kanal %d, %d dBm)", ssid_out, best.primary, best.rssi);

    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, best.ssid, sizeof(cfg.sta.ssid));
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    s_home_connected = false;
    esp_wifi_connect();
    for (uint32_t i = 0; i < timeout_s * 10 && !s_home_connected; i++) vTaskDelay(pdMS_TO_TICKS(100));
    return s_home_connected ? ESP_OK : ESP_ERR_TIMEOUT;
}

void net_temp_leave(uint32_t hold_s)
{
    if (!s_temp_active) return;
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &s_home_saved);  // nur RAM, im Flash steht das Heim-WLAN noch
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    s_temp_active = false;
    s_home_connected = false;
    // Kanal halten, damit sich das Gerät mit unserem AP verbinden kann (sonst E34)
    net_home_pause(hold_s);
}

// Name und Passwort aus s_ap_ssid/s_ap_pass in den laufenden AP übernehmen.
static void apply_ap_config(void)
{
    wifi_config_t ap = {0};
    esp_wifi_get_config(WIFI_IF_AP, &ap);
    memset(ap.ap.ssid, 0, sizeof(ap.ap.ssid));
    memset(ap.ap.password, 0, sizeof(ap.ap.password));
    strcpy((char *)ap.ap.ssid, s_ap_ssid);
    ap.ap.ssid_len = strlen(s_ap_ssid);
    strcpy((char *)ap.ap.password, s_ap_pass);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
}

// Entwickler-Überschreibung löschen; true, wenn eine da war.
static bool erase_dev_ap(nvs_handle_t h)
{
    bool had = nvs_erase_key(h, "dev_ap_ssid") == ESP_OK;
    nvs_erase_key(h, "dev_ap_pass");
    return had;
}

void net_ap_use_default(void)
{
    nvs_handle_t h;
    bool had = false;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        had = erase_dev_ap(h);
        nvs_commit(h);
        nvs_close(h);
    }
    if (!had) return;
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s", s_ap_ssid_fixed);
    load_ap_password();
    apply_ap_config();
    ESP_LOGW(TAG, "Entwickler-Maschinen-WLAN entfernt, jetzt %s", s_ap_ssid);
}

void net_ap_renew_password(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        erase_dev_ap(h);
        nvs_erase_key(h, "ap_pass");
        nvs_commit(h);
        nvs_close(h);
    }
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s", s_ap_ssid_fixed);  // Name bleibt
    load_ap_password();  // erzeugt ein neues
    apply_ap_config();
    esp_wifi_deauth_sta(0);  // verbundene Maschine sofort trennen
    ESP_LOGW(TAG, "Maschinen-WLAN %s: neues Passwort, Maschine muss neu gekoppelt werden", s_ap_ssid);
}

bool net_home_connected(void) { return s_home_connected; }

bool net_home_rssi(int *rssi)
{
    wifi_ap_record_t ap;
    if (!s_home_connected || s_temp_active || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return false;
    *rssi = ap.rssi;
    return true;
}

const char *net_home_error(void)
{
    switch (s_last_reason) {
    case 0: return NULL;
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_CONNECTION_FAIL: return "auth";
    case WIFI_REASON_NO_AP_FOUND: return "not_found";
    default: return "other";
    }
}

void net_home_ssid(char *out, size_t len)
{
    wifi_config_t cfg = s_temp_active ? s_home_saved : (wifi_config_t){0};
    if (!s_temp_active) esp_wifi_get_config(WIFI_IF_STA, &cfg);
    snprintf(out, len, "%.32s", (char *)cfg.sta.ssid);  // SSID kann 32 Byte ohne Null sein
}

esp_err_t net_wps_start(void)
{
    if (s_wps == WPS_RUNNING) return ESP_OK;
    s_wps = WPS_RUNNING;  // vor dem Trennen: das DISCONNECTED-Ereignis darf keinen Neuversuch planen
    esp_timer_stop(s_reconnect_timer);
    esp_wifi_disconnect();
    esp_wps_config_t cfg = WPS_CONFIG_INIT_DEFAULT(WPS_TYPE_PBC);
    snprintf(cfg.factory_info.manufacturer, sizeof(cfg.factory_info.manufacturer), "Ruehrlink");
    snprintf(cfg.factory_info.model_name, sizeof(cfg.factory_info.model_name), "Ruehrlink");
    snprintf(cfg.factory_info.device_name, sizeof(cfg.factory_info.device_name), "%s", s_hostname);
    // AP+STA ist erlaubt (wps_check_wifi_mode lehnt nur AP und NULL ab); das Maschinen-WLAN läuft weiter.
    esp_err_t err = esp_wifi_wps_enable(&cfg);
    if (err == ESP_OK) err = esp_wifi_wps_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WPS nicht gestartet: %s", esp_err_to_name(err));
        esp_wifi_wps_disable();
        s_wps = WPS_FAILED;
        connect_home();
        return err;
    }
    ESP_LOGI(TAG, "WPS laeuft - jetzt die WPS-Taste am Router druecken (2 min)");
    return ESP_OK;
}

const char *net_wps_state(void) { return s_wps ? s_wps : "idle"; }

esp_err_t net_home_set(const char *ssid, const char *password)
{
    wifi_config_t cfg = {0};
    size_t ls = strnlen(ssid, sizeof(cfg.sta.ssid) + 1), lp = strnlen(password, sizeof(cfg.sta.password) + 1);
    // SSID bis 32 Byte, Passwort bis 63 Zeichen bzw. 64 Hex-Zeichen (PSK) – ohne abschließende Null erlaubt.
    if (ls == 0 || ls > sizeof(cfg.sta.ssid) || lp > sizeof(cfg.sta.password)) return ESP_ERR_INVALID_ARG;
    memcpy(cfg.sta.ssid, ssid, ls);
    memcpy(cfg.sta.password, password, lp);
    snprintf(s_home_pass, sizeof(s_home_pass), "%s", password);
    cfg.sta.threshold.authmode = password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    esp_wifi_disconnect();
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);  // wird in NVS gespeichert
    if (err != ESP_OK) return err;
    s_backoff_ms = RECONNECT_MIN_MS;
    s_last_reason = 0;
    connect_home();
    return ESP_OK;
}

void net_home_pause(uint32_t seconds)
{
    esp_timer_stop(s_reconnect_timer);
    if (seconds == 0) {
        s_home_paused = false;
        connect_home();
        return;
    }
    ESP_LOGI(TAG, "Heim-WLAN pausiert fuer max. %lu s (Kanal halten)", (unsigned long)seconds);
    s_home_paused = true;
    esp_wifi_disconnect();
    esp_timer_start_once(s_reconnect_timer, (uint64_t)seconds * 1000000);
}

// ---------------------------------------------------------------------------
// Start

static void start_ap_netif(void)
{
    s_ap_netif = esp_netif_create_default_wifi_ap();
    esp_netif_ip_info_t ip = {0};
    ip.ip.addr = ipaddr_addr(NET_AP_IP);
    ip.gw.addr = ip.ip.addr;
    ip.netmask.addr = ipaddr_addr("255.255.255.0");
    ESP_ERROR_CHECK(esp_netif_dhcps_stop(s_ap_netif));
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_ap_netif, &ip));

    // DHCP soll uns selbst als DNS-Server anbieten
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ip.ip.addr;
    ESP_ERROR_CHECK(esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns));
    uint8_t offer_dns = 1;
    ESP_ERROR_CHECK(esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                                           &offer_dns, sizeof(offer_dns)));
    ESP_ERROR_CHECK(esp_netif_dhcps_start(s_ap_netif));
}

static void start_mdns(void)
{
    ESP_ERROR_CHECK(mdns_init());
    mdns_hostname_set(s_hostname);
    mdns_instance_name_set("Ruehrlink");
    mdns_txt_item_t txt[] = {
        {"id", s_id},
        {"fw", esp_app_get_description()->version},
        {"api", "1"},
    };
    mdns_service_add(NULL, "_ruehrlink", "_tcp", 80, txt, sizeof(txt) / sizeof(txt[0]));
}

void net_mdns_set_txt(const char *key, const char *value)
{
    mdns_service_txt_item_set("_ruehrlink", "_tcp", key, value);
}

esp_err_t net_start(void)
{
    init_identity();
    load_ap_ssid();
    load_ap_password();
    diag_add_secret(s_ap_pass);
    diag_add_secret(s_home_pass);
    char dev_ssid[33] = "", dev_pass[65] = "";
#if CONFIG_RL_DEVELOPER_MODE
    load_dev_overrides(dev_ssid, sizeof(dev_ssid), dev_pass, sizeof(dev_pass));
#endif

    ESP_ERROR_CHECK(esp_netif_init());
    start_ap_netif();
    s_sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(s_sta_netif, s_hostname);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, NULL));

    const esp_timer_create_args_t targs = {.callback = reconnect_cb, .name = "wifi_reconn"};
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_reconnect_timer));

    wifi_config_t ap = {
        .ap = {
            .channel = 1,
            .max_connection = 2,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = {.capable = true},
        },
    };
    strcpy((char *)ap.ap.ssid, s_ap_ssid);
    ap.ap.ssid_len = strlen(s_ap_ssid);
    strcpy((char *)ap.ap.password, s_ap_pass);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));

    if (dev_ssid[0]) {
        ESP_LOGW(TAG, "Entwicklung: Heim-WLAN aus NVS uebernommen");
        net_home_set(dev_ssid, dev_pass);
    }

    wifi_config_t sta = {0};
    if (s_home_pass[0] == '\0' && esp_wifi_get_config(WIFI_IF_STA, &sta) == ESP_OK) {
        snprintf(s_home_pass, sizeof(s_home_pass), "%s", (char *)sta.sta.password);
    }

    ESP_ERROR_CHECK(esp_wifi_start());
    dns_start(ipaddr_addr(NET_AP_IP));
    start_mdns();

    ESP_LOGI(TAG, "Maschinen-WLAN %s (IP %s), Heim-WLAN %s", s_ap_ssid, NET_AP_IP,
             net_home_configured() ? "eingerichtet" : "noch nicht eingerichtet");
    return ESP_OK;
}

const char *net_device_id(void) { return s_id; }
const char *net_ap_ssid(void) { return s_ap_ssid; }
const char *net_ap_password(void) { return s_ap_pass; }

bool net_sock_is_ap(int sockfd)
{
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    if (getsockname(sockfd, (struct sockaddr *)&local, &len) != 0) return false;
    uint32_t ap = ipaddr_addr(NET_AP_IP);
    if (local.ss_family == AF_INET) return ((struct sockaddr_in *)&local)->sin_addr.s_addr == ap;
#if CONFIG_LWIP_IPV6
    // httpd lauscht mit IPv6 auf beiden Protokollen: IPv4 kommt dann als ::ffff:a.b.c.d
    if (local.ss_family == AF_INET6) {
        const uint8_t *b = ((struct sockaddr_in6 *)&local)->sin6_addr.s6_addr;
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        return memcmp(b, mapped, sizeof(mapped)) == 0 && memcmp(b + 12, &ap, 4) == 0;
    }
#endif
    return false;
}
