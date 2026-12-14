#include "wifi_net.h"

#include <ESPmDNS.h>
#include <WiFi.h>
#include <atomic>
#include <esp_system.h>
#include <esp_wifi.h>

#include "log_queue.h"
#include "recorder.h"

namespace {
const char* s_hostname = "esp32-midi";
bool mdnsUp = false;
bool apActive = false;          // loop task only (see tick())
bool staticApplied = false;
String s_ssid;                  // for the reconnect kick (empty = unconfigured)
uint8_t s_txPower = Config::TX_POWER_DEFAULT;
// Station link state, written by the WiFi event task: up from GOT_IP until a
// disconnect or LOST_IP. Not WiFi.status(): the core leaves that reading
// WL_CONNECTED across an AUTH_EXPIRE disconnect.
std::atomic<bool> s_staUp{false};
bool s_wasUp = false;           // loop task: the state tick() last acted on

// ── WiFi health diagnostics (1.7.0) ─────────────────────────────────────────
// The pre-1.7.0 disconnect handler only changed the LED: no reason code, no
// counter, no history -- so a device that dropped off the network for minutes
// looked perfectly healthy once it was back. Everything here exists to make
// the NEXT dropout self-diagnosing from the status page / /diag.
struct WifiEv {
    uint32_t up_s;     // uptime when it happened
    uint8_t kind;      // 0 = disconnected, 1 = got IP, 2 = reconnect kick
    uint8_t reason;    // disconnect reason code (kind 0 only)
    int8_t rssi;       // last known RSSI before the event
};
constexpr uint8_t EV_RING = 16;
// Written from two tasks (the WiFi event task records connects/disconnects,
// the loop task its reconnect kicks), so every access holds s_evMux.
portMUX_TYPE s_evMux = portMUX_INITIALIZER_UNLOCKED;
WifiEv s_evRing[EV_RING];
// Total recorded; the ring keeps the newest EV_RING. A uint8_t that stopped
// at 255 until 1.7.2 -- after which every new event overwrote one slot and
// the log froze, oldest-first order broken, just when an unstable link had
// produced the most history worth reading.
std::atomic<uint32_t> s_evCount{0};
std::atomic<uint32_t> s_discCount{0};
uint32_t s_kickCount = 0;
std::atomic<uint8_t> s_lastReason{0};
std::atomic<int8_t> s_lastRssi{0};  // refreshed while connected (RSSI reads garbage
                                    // once the link is gone, so keep the last good one)
uint32_t s_lastRssiMs = 0;
uint32_t s_lastKickMs = 0;
uint32_t s_disconnectedSinceMs = 0;  // loop task; 0 = not currently disconnected

// ── Paced reconnects (1.7.3) ─────────────────────────────────────────────────
// The core's auto-reconnect retries the instant a disconnect is reported. An
// AP that still holds the old session (a Ruckus R750 after the board lost
// power) accepts each attempt and drops it within milliseconds, so that loop
// ran at up to 13 association attempts a second for 20-50 s: hundreds of
// join/leave events per outage, which bought nothing and loaded the AP. The
// loop task retries itself instead: 250 ms after a drop, then doubling to a
// 4 s ceiling (15 s while the setup AP is up, since every attempt that scans
// takes the AP off its channel). The delay resets once a link holds for 10 s.
constexpr uint32_t RETRY_FIRST_MS = 250;
constexpr uint32_t RETRY_MAX_MS = 4000;
constexpr uint32_t RETRY_MAX_PORTAL_MS = 15000;
constexpr uint32_t RETRY_RESET_MS = 10000;
std::atomic<uint32_t> s_failEvents{0};  // event task: disconnects that want a retry
uint32_t s_failSeen = 0;                // loop task from here down
uint32_t s_retryDelayMs = 0;            // 0 = the next retry is the first
uint32_t s_retryAtMs = 0;
bool s_retryPending = false;
uint32_t s_retryCount = 0;
uint32_t s_upSinceMs = 0;

// A WIFI record for the flight recorder: data[0] = reason, data[1] = RSSI.
void recordWifi(uint8_t what, uint8_t reason, int8_t rssi) {
    const uint8_t d[2] = {reason, (uint8_t)rssi};
    Recorder::put(Recorder::WIFI, what, d, 2);
}

void recordEv(uint8_t kind, uint8_t reason) {
    const WifiEv e = {(uint32_t)(millis() / 1000), kind, reason,
                      s_lastRssi.load(std::memory_order_relaxed)};
    portENTER_CRITICAL(&s_evMux);
    const uint32_t n = s_evCount.load(std::memory_order_relaxed);
    s_evRing[n % EV_RING] = e;
    s_evCount.store(n + 1, std::memory_order_relaxed);
    portEXIT_CRITICAL(&s_evMux);
}

// Names for the disconnect reasons this class of dropout actually produces
// (esp_wifi_types.h). Anything else prints as a number.
const char* reasonName(uint8_t r) {
    switch (r) {
        case 2: return "AUTH_EXPIRE";
        case 3: return "AUTH_LEAVE";
        case 4: return "ASSOC_EXPIRE";
        case 5: return "ASSOC_TOOMANY";
        case 8: return "STA_LEAVING";
        case 15: return "4WAY_HANDSHAKE_TIMEOUT";
        case 200: return "BEACON_TIMEOUT";
        case 201: return "NO_AP_FOUND";
        case 202: return "AUTH_FAIL";
        case 203: return "ASSOC_FAIL";
        case 204: return "HANDSHAKE_TIMEOUT";
        case 205: return "CONNECTION_FAIL";
        default: return nullptr;
    }
}

String reasonLabel(uint8_t r) {
    const char* n = reasonName(r);
    if (n) return String(n) + " (" + String(r) + ")";
    return String(r);
}

// If the station has been down this long, open a setup AP so the web config
// UI stays reachable (e.g. after a bad SSID/password was saved).
constexpr uint32_t AP_FALLBACK_MS = 30000;
constexpr const char* AP_SSID = "ESP32-MIDI-Setup";
// WPA2 minimum is 8 chars; "midi" alone is rejected by softAP()
constexpr const char* AP_PASSWORD = "midimidi";

void startMdns() {
    if (mdnsUp) return;
    if (!MDNS.begin(s_hostname)) {
        Serial.println("[net] mDNS start failed");
        return;
    }
    MDNS.addService("apple-midi", "udp", 5004);
    MDNS.addService("http", "tcp", 80);
    mdnsUp = true;
    Serial.printf("[net] mDNS up: %s.local\n", s_hostname);
}

void startPortal() {
    if (apActive) return;
    apActive = true;
    WiFi.mode(WIFI_AP_STA);  // keep retrying the station side if configured
    // Apply the configured TX power cap on AP startup too: on boards with a
    // weak 3.3 V regulator, booting into the setup AP at default 19.5 dBm can
    // brown out during recovery.
    WiFi.setTxPower((wifi_power_t)s_txPower);
    WiFi.softAP(AP_SSID, AP_PASSWORD);
    WiFi.setTxPower((wifi_power_t)s_txPower);
    Serial.printf("[net] setup AP \"%s\" up at %s (TX %.1f dBm)\n",
                  AP_SSID, WiFi.softAPIP().toString().c_str(), s_txPower / 4.0);
}

void closePortal() {
    if (!apActive) return;
    Serial.println("[net] station up, closing setup AP");
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setTxPower((wifi_power_t)s_txPower);
    apActive = false;
}

// Loop task. Books the next connection attempt one backoff step from now.
void scheduleRetry(uint32_t now) {
    const uint32_t cap = apActive ? RETRY_MAX_PORTAL_MS : RETRY_MAX_MS;
    if (!s_retryDelayMs) {
        s_retryDelayMs = RETRY_FIRST_MS;
    } else {
        s_retryDelayMs = s_retryDelayMs * 2 < cap ? s_retryDelayMs * 2 : cap;
    }
    s_retryAtMs = now + s_retryDelayMs;
    s_retryPending = true;
}

// Applies the configured static IP before WiFi.begin(). Any invalid value
// falls back to DHCP (with a log) rather than bricking connectivity -- the
// web UI validates on save, so this only triggers on hand-edited NVS.
// Gateway and DNS are optional: blank gateway = 0.0.0.0 (isolated LAN),
// blank DNS = use the gateway.
bool applyStaticIp(const Config::Values& cfg) {
    if (!cfg.staticIp.length()) return false;  // DHCP
    IPAddress ip, mask, gw, dns;
    if (!ip.fromString(cfg.staticIp) || ip == IPAddress()) {
        Serial.println("[net] invalid static IP -- using DHCP");
        return false;
    }
    if (!mask.fromString(cfg.staticMask) || mask == IPAddress()) {
        Serial.println("[net] invalid static netmask -- using DHCP");
        return false;
    }
    if (cfg.staticGw.length() && !gw.fromString(cfg.staticGw)) {
        Serial.println("[net] invalid static gateway -- using DHCP");
        return false;
    }
    if (cfg.staticDns.length()) {
        if (!dns.fromString(cfg.staticDns)) {
            Serial.println("[net] invalid static DNS -- using DHCP");
            return false;
        }
    } else {
        dns = gw;
    }
    if (!WiFi.config(ip, gw, mask, dns)) {
        Serial.println("[net] WiFi.config() failed -- using DHCP");
        return false;
    }
    Serial.printf("[net] static IP %s mask %s gw %s dns %s\n",
                  ip.toString().c_str(), mask.toString().c_str(),
                  gw.toString().c_str(), dns.toString().c_str());
    return true;
}

// Runs in the core's WiFi event task, NOT the loop task: it only records what
// happened. Everything that acts on it -- closing the setup AP, starting mDNS,
// the LED -- happens in the loop task (tick(), main.cpp). Until 1.7.2 this
// handler closed the AP itself, racing tick()'s decision to open it: a portal
// opened just after the station came up then stayed up while connected.
void onWifiEvent(WiFiEvent_t event, arduino_event_info_t info) {
    switch (event) {
        case ARDUINO_EVENT_WIFI_STA_GOT_IP: {
            const int8_t rssi = (int8_t)WiFi.RSSI();
            s_lastRssi.store(rssi, std::memory_order_relaxed);
            s_staUp.store(true, std::memory_order_relaxed);
            recordEv(1, 0);
            recordWifi(Recorder::WIFI_GOT_IP, 0, rssi);
            const IPAddress ip = WiFi.localIP();
            LogQueue::printf("[net] connected, IP %u.%u.%u.%u (RSSI %d dBm, TX %.1f dBm)",
                             ip[0], ip[1], ip[2], ip[3], (int)rssi, s_txPower / 4.0);
            break;
        }
        case ARDUINO_EVENT_WIFI_STA_LOST_IP:
            s_staUp.store(false, std::memory_order_relaxed);
            recordWifi(Recorder::WIFI_LOST_IP, 0, s_lastRssi.load(std::memory_order_relaxed));
            break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
            // The reason code is the single most diagnostic byte a dropout
            // produces: BEACON_TIMEOUT = RF/interference/power, NO_AP_FOUND =
            // the AP vanished or changed channel, AUTH_/ASSOC_FAIL = AP-side
            // refusal. Log it, count it, remember it.
            const uint8_t r = info.wifi_sta_disconnected.reason;
            const bool wasUp = s_staUp.exchange(false, std::memory_order_relaxed);
            const uint32_t discs = s_discCount.fetch_add(1, std::memory_order_relaxed) + 1;
            s_lastReason.store(r, std::memory_order_relaxed);
            // ASSOC_LEAVE is this station's own disconnect (the reconnect kick,
            // the core's one-off retry at boot), not a failure to act on.
            if (r != WIFI_REASON_ASSOC_LEAVE) {
                s_failEvents.fetch_add(1, std::memory_order_relaxed);
            }
            const int8_t rssi = s_lastRssi.load(std::memory_order_relaxed);
            recordEv(0, r);
            recordWifi(Recorder::WIFI_DISCONNECTED, r, rssi);
            // A link that was up and went down, not a failed attempt to join
            // or this station's own leave: worth freezing the recorder for.
            if (wasUp && r != WIFI_REASON_ASSOC_LEAVE) Recorder::trigger(Recorder::TRIG_WIFI);
            const char* rname = reasonName(r);
            if (rname) {
                LogQueue::printf("[net] station DISCONNECTED, reason %s (%u) (#%lu, RSSI %d dBm)",
                                 rname, (unsigned)r, (unsigned long)discs, (int)rssi);
            } else {
                LogQueue::printf("[net] station DISCONNECTED, reason %u (#%lu, RSSI %d dBm)",
                                 (unsigned)r, (unsigned long)discs, (int)rssi);
            }
            break;
        }
        default:
            break;
    }
}
}  // namespace

void WifiNet::begin(const Config::Values& cfg, const char* hostname) {
    s_hostname = hostname;
    s_ssid = cfg.wifiSsid;
    s_txPower = cfg.txPower;
    Serial.printf("[net] reset reason: %s\n", WifiNet::resetReasonName());
    if (!cfg.wifiSsid.length()) {
        Serial.println("[net] no WiFi configured -- starting setup portal");
        startPortal();
        return;
    }
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(hostname);
    WiFi.setSleep(false);  // modem sleep adds latency spikes -- unacceptable for MIDI
    WiFi.setAutoReconnect(false);  // tick() paces the retries (1.7.3)
    WiFi.onEvent(onWifiEvent);
    staticApplied = applyStaticIp(cfg);  // must precede WiFi.begin()
    // TX power comes from the config: 8.5 dBm by default, 11 dBm at most
    // (1.7.3; 1.7.0-1.7.2 defaulted to 19.5 dBm, and on a board whose supply
    // sags under transmit current that is what broke the link -- see config.h).
    // Set BEFORE begin() (1.5.4): some IDF versions re-apply the default power
    // during association, which would silently undo a post-begin() call.
    WiFi.setTxPower((wifi_power_t)s_txPower);
    WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
    Serial.printf("[net] connecting to \"%s\" (TX %.1f dBm)...\n",
                  cfg.wifiSsid.c_str(), s_txPower / 4.0);
}

void WifiNet::tick() {
    const uint32_t now = millis();
    const bool up = s_staUp.load(std::memory_order_relaxed);
    if (up != s_wasUp) {
        s_wasUp = up;
        if (up) {
            s_disconnectedSinceMs = 0;
            s_upSinceMs = now;
            s_retryPending = false;
            closePortal();
            startMdns();
        }
    }
    if (up) {
        // A link that has held earns a fast first retry after its next drop.
        if (s_retryDelayMs && now - s_upSinceMs > RETRY_RESET_MS) s_retryDelayMs = 0;
        // Keep a last-known-good RSSI for the diagnostics: once the link is
        // gone, WiFi.RSSI() no longer means anything.
        if (now - s_lastRssiMs > 2000) {
            s_lastRssiMs = now;
            const int8_t rssi = (int8_t)WiFi.RSSI();
            s_lastRssi.store(rssi, std::memory_order_relaxed);
            recordWifi(Recorder::WIFI_RSSI, 0, rssi);
        }
        return;
    }
    if (!s_ssid.length()) return;  // unconfigured: the portal is all there is
    if (!s_disconnectedSinceMs) {
        s_disconnectedSinceMs = now ? now : 1;
        s_lastKickMs = now;
    }
    const uint32_t down = now - s_disconnectedSinceMs;
    // Every failed attempt, the drop itself included, books the next one.
    const uint32_t fails = s_failEvents.load(std::memory_order_relaxed);
    if (fails != s_failSeen) {
        s_failSeen = fails;
        scheduleRetry(now);
    }
    if (s_retryPending && (int32_t)(now - s_retryAtMs) >= 0) {
        s_retryPending = false;
        s_retryCount++;
        s_lastKickMs = now;
        recordWifi(Recorder::WIFI_RETRY, 0, s_lastRssi.load(std::memory_order_relaxed));
        if (esp_wifi_connect() != ESP_OK) scheduleRetry(now);
    }
    // RECONNECT KICK (1.7.0): safety net for an attempt that never reports
    // back. Never fires while a paced retry is already booked; while the setup
    // AP is active, wait 60 s of silence (paced retries refresh s_lastKickMs
    // every 15 s, so this only trips if an attempt genuinely wedges).
    const uint32_t kickGap = apActive ? 60000 : 15000;
    if (!s_retryPending && down > kickGap && now - s_lastKickMs > kickGap) {
        s_lastKickMs = now;
        s_kickCount++;
        recordEv(2, 0);
        recordWifi(Recorder::WIFI_KICK, 0, s_lastRssi.load(std::memory_order_relaxed));
        Serial.printf("[net] still disconnected -- forcing reconnect (kick #%lu)\n",
                      (unsigned long)s_kickCount);
        WiFi.reconnect();
    }
    // Setup-AP fallback once the station has been down AP_FALLBACK_MS in a
    // row -- at boot (bad saved credentials) or any time later. Until 1.7.2
    // this counted from boot instead, so after the first 30 s of uptime ANY
    // momentary drop opened the AP at once: a switch to AP+STA mode in the
    // middle of the station's own reconnect.
    if (!apActive && down > AP_FALLBACK_MS) {
        Serial.println("[net] station connect timed out");
        startPortal();
    }
}

bool WifiNet::isConnected() {
    return s_staUp.load(std::memory_order_relaxed);
}

bool WifiNet::portalActive() {
    return apActive;
}

const char* WifiNet::hostname() {
    return s_hostname;
}

bool WifiNet::usingStaticIp() {
    return staticApplied;
}

uint32_t WifiNet::disconnectCount() { return s_discCount.load(std::memory_order_relaxed); }
uint32_t WifiNet::reconnectKicks() { return s_kickCount; }

const char* WifiNet::resetReasonName() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return "POWERON";
        case ESP_RST_SW: return "SW_RESTART";
        case ESP_RST_PANIC: return "PANIC";
        case ESP_RST_INT_WDT: return "INT_WDT";
        case ESP_RST_TASK_WDT: return "TASK_WDT";
        case ESP_RST_WDT: return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT: return "BROWNOUT";
        case ESP_RST_SDIO: return "SDIO";
        default: return "UNKNOWN";
    }
}

void WifiNet::appendDiag(String& s) {
    const uint32_t discs = s_discCount.load(std::memory_order_relaxed);
    const uint8_t reason = s_lastReason.load(std::memory_order_relaxed);
    s += "disconnects=";
    s += String(discs);
    s += " retries=";
    s += String(s_retryCount);
    s += " kicks=";
    s += String(s_kickCount);
    s += " last_reason=";
    s += discs ? reasonLabel(reason) : String("-");
    s += " reset=";
    s += resetReasonName();
    s += " txpwr_dbm=";
    s += String(s_txPower / 4.0, 1);
}

String WifiNet::eventLog() {
    WifiEv ring[EV_RING];
    portENTER_CRITICAL(&s_evMux);
    memcpy(ring, s_evRing, sizeof(ring));
    const uint32_t count = s_evCount.load(std::memory_order_relaxed);
    portEXIT_CRITICAL(&s_evMux);
    String out;
    const uint32_t n = count < EV_RING ? count : EV_RING;
    for (uint32_t i = 0; i < n; i++) {
        const WifiEv& e = ring[(count - n + i) % EV_RING];
        out += String(e.up_s) + "s ";
        if (e.kind == 1) {
            out += "connected";
        } else if (e.kind == 2) {
            out += "reconnect kick";
        } else {
            out += "DISCONNECTED reason " + reasonLabel(e.reason);
        }
        out += " (last RSSI " + String(e.rssi) + " dBm)\n";
    }
    return out;
}

uint32_t WifiNet::eventCount() {
    return s_evCount.load(std::memory_order_relaxed);
}

String WifiNet::reasonText(uint8_t reason) {
    return reasonLabel(reason);
}
