#include "ServerManager.h"

#include <AsyncJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <HTTPClient.h>
#include <Update.h>
#include <mbedtls/sha256.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp32/rom/crc.h>
#include <esp_system.h>
#include <esp_wifi.h>

#include "BGDisplayManager.h"
#include "BGSourceManager.h"
#include "DisplayManager.h"
#include "EmbeddedFiles.h"
#include "FirmwareUpdateManager.h"
#include "PeripheryManager.h"
#include "SettingsManager.h"
#include "globals.h"
#include "time.h"

// The settings page, built into the firmware (platformio.ini).
DECLARE_EMBEDDED_FILE(indexHtml, data_index_html_gz)
DECLARE_EMBEDDED_FILE(clockEmuJs, data_clockemu_js_gz)
DECLARE_EMBEDDED_FILE(faviconIco, data_favicon_ico_gz)
DECLARE_EMBEDDED_FILE(tzdataJson, data_tzdata_json_gz)
DECLARE_EMBEDDED_FILE(hotspotDetectHtml, data_hotspot_detect_html)

// The WiFi driver copies every frame it receives into a buffer of about 2.3 KB, whatever the
// frame's size, and holds it until the network stack has taken the frame. Frames often come in
// bursts, such as the broadcast and multicast frames the access point sends together after a
// beacon: 10 to 17 frames within a few milliseconds. The Arduino core lets the driver hold 32, up to
// 74 KB, and a burst during a TLS handshake, which needs about 45 KB, used up the memory. With 12,
// a burst takes at most 28 KB; the driver drops the frames beyond that, and TCP sends lost data
// again.
static constexpr int WIFI_DYNAMIC_RX_BUFFERS = 12;
// Each frame sent takes a buffer of about 1.6 KB until it is out. Serving the web UI fills them
// quickly, and the Arduino core allows 32, up to 52 KB. When they are all in use, TCP sends again
// a little later.
static constexpr int WIFI_DYNAMIC_TX_BUFFERS = 12;

extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t* config);

// WiFi.mode() initializes the driver with fixed buffer numbers, so -Wl,--wrap=esp_wifi_init in
// platformio.ini sends its call here.
extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t* config) {
    wifi_init_config_t limited = *config;
    limited.dynamic_rx_buf_num = WIFI_DYNAMIC_RX_BUFFERS;
    limited.dynamic_tx_buf_num = WIFI_DYNAMIC_TX_BUFFERS;
    return __real_esp_wifi_init(&limited);
}

// The getter for the instantiated singleton instance
ServerManager_& ServerManager_::getInstance() {
    static ServerManager_ instance;
    return instance;
}

// Web authentication constants, cookie set for 10 minutes
static constexpr unsigned long WEB_AUTH_TOKEN_TTL_MS = 10UL * 60UL * 1000UL;
static constexpr int WEB_AUTH_COOKIE_MAX_AGE_SEC = 10 * 60;
static const char* WEB_AUTH_COOKIE_NAME = "auth_token";

// Scan results older than this are discarded instead of being returned to the page
static constexpr unsigned long WIFI_SCAN_RESULTS_TTL_MS = 30UL * 1000UL;

static String getCookieValue(const String& cookieHeader, const String& name) {
    int pos = 0;
    while (pos < cookieHeader.length()) {
        int end = cookieHeader.indexOf(';', pos);
        if (end < 0) {
            end = cookieHeader.length();
        }
        String pair = cookieHeader.substring(pos, end);
        pair.trim();
        int eq = pair.indexOf('=');
        if (eq > 0) {
            String key = pair.substring(0, eq);
            key.trim();
            if (key == name) {
                return pair.substring(eq + 1);
            }
        }
        pos = end + 1;
    }
    return "";
}

static String buildAuthCookie(const String& token, int maxAgeSeconds) {
    String cookie = String(WEB_AUTH_COOKIE_NAME) + "=" + token;
    if (maxAgeSeconds >= 0) {
        cookie += "; Max-Age=" + String(maxAgeSeconds);
    }
    cookie += "; Path=/; SameSite=Strict; HttpOnly";
    return cookie;
}

// Initialize the global shared instance
ServerManager_& ServerManager = ServerManager.getInstance();

String ServerManager_::getHostname() {
    if (SettingsManager.settings.hostname != "") {
        return SettingsManager.settings.hostname;
    }

    String hostname = HOSTNAME_PREFIX;

    if (SettingsManager.settings.custom_hostname_enable) {
        hostname = SettingsManager.settings.custom_hostname;
    }

    SettingsManager.settings.hostname = hostname;

    DEBUG_PRINTF("Hostname: %s\n", hostname.c_str());

    return hostname;
}

bool ServerManager_::isAuthorized(AsyncWebServerRequest* request) const {
    return !isWebAuthEnabled() || isRequestAuthenticated(request);
}

bool ServerManager_::isWebAuthEnabled() const {
    return SettingsManager.settings.web_auth_enable &&
           SettingsManager.settings.web_auth_password.length() > 0;
}

bool ServerManager_::isRequestAuthenticated(AsyncWebServerRequest* request) const {
    if (!isWebAuthEnabled()) {
        return false;
    }

    if (webAuthToken.length() == 0) {
        return false;
    }

    if (webAuthTokenIssuedMs == 0 || (millis() - webAuthTokenIssuedMs) > WEB_AUTH_TOKEN_TTL_MS) {
        const_cast<ServerManager_*>(this)->webAuthToken = "";
        const_cast<ServerManager_*>(this)->webAuthTokenIssuedMs = 0;
        return false;
    }

    String requestToken = "";
    if (request->hasHeader("Cookie")) {
        requestToken = getCookieValue(request->getHeader("Cookie")->value(), WEB_AUTH_COOKIE_NAME);
    }

    return requestToken.length() > 0 && requestToken == webAuthToken;
}

String ServerManager_::generateAuthToken() {
    uint32_t part1 = esp_random();
    uint32_t part2 = esp_random();
    uint32_t part3 = millis();
    return String(part1, HEX) + String(part2, HEX) + String(part3, HEX);
}

bool ServerManager_::enforceAuthentication(AsyncWebServerRequest* request) {
    if (!isWebAuthEnabled()) {
        return true;
    }

    if (isRequestAuthenticated(request)) {
        return true;
    }

    request->send(401, "application/json", "{\"status\": \"unauthorized\"}");
    return false;
}

IPAddress ServerManager_::setAPmode(String ssid, String psk) {
    auto ipAP = IPAddress();
    auto netmaskAP = IPAddress();
    auto gatewayAP = IPAddress();
    ipAP.fromString(AP_IP);
    netmaskAP.fromString(AP_NETMASK);
    gatewayAP.fromString(AP_GATEWAY);

    WiFi.mode(WIFI_AP_STA);
    WiFi.persistent(false);
    WiFi.softAPConfig(ipAP, gatewayAP, netmaskAP);
    WiFi.softAP(ssid, psk);
    /* Setup the DNS server redirecting all the domains to the apIP */
    dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
    dnsServer.start(53, "*", WiFi.softAPIP());
    return WiFi.softAPIP();
}

void initiateWiFiConnection(String wifi_type, String ssid, String username, String password) {
    if (wifi_type == "wpa_eap") {
        WiFi.begin(ssid, WPA2_AUTH_PEAP, username, username, password);
    } else if (password == "") {
        WiFi.begin(ssid);
    } else {
        WiFi.begin(ssid, password);
    }
}

bool tryConnectToWiFi(String wifi_type, String ssid, String username, String password) {
    if (ssid == "") {
        DEBUG_PRINTLN("SSID is empty, cannot connect to WiFi");
        return false;
    }
    int timeout = WIFI_CONNECT_TIMEOUT;

    WiFi.mode(WIFI_STA);
    // A network can have several access points with the same name. By default the WiFi library joins
    // the first one it finds, which after an outage was a distant one (-80 dBm instead of -60). This
    // scans all channels first and joins the strongest; reconnects use the same setting.
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);

    // Apply a custom MAC address if one is configured (stored like any other setting).
    String customMac = SettingsManager.settings.custom_mac;
    if (customMac.length() > 0) {
        uint8_t macBuf[6];
        if (SettingsManager.parseCustomMac(customMac, macBuf)) {
            esp_err_t err = esp_wifi_set_mac(WIFI_IF_STA, macBuf);
            if (err == ESP_OK) {
                DEBUG_PRINTF("Successfully spoofed MAC: %s\n", customMac.c_str());
            } else {
                DEBUG_PRINTF("Failed to set MAC: %d\n", err);
            }
        }
    }

    DEBUG_PRINTF("Connecting to %s (%s)\n", ssid.c_str(), wifi_type.c_str());

    initiateWiFiConnection(wifi_type, ssid, username, password);

    auto startTime = millis();
    while (WiFi.status() != WL_CONNECTED) {
        delay(300);
        Serial.print(".");
        if (WiFi.status() == WL_CONNECTED) {
            return true;
        }
        // If no connection after a while go in Access Point mode
        if (millis() - startTime > timeout)
            break;
    }

    Serial.println();

    return false;
}

IPAddress ServerManager_::startWifi(bool allowAPMode) {
    this->isInAPMode = false;

    IPAddress ip;

    bool connected = tryConnectToWiFi(
        "wpa_psk", SettingsManager.settings.ssid, "", SettingsManager.settings.wifi_password);
    if (!connected && SettingsManager.settings.additional_wifi_enable) {
        connected = tryConnectToWiFi(
            SettingsManager.settings.additional_wifi_type, SettingsManager.settings.additional_wifi_ssid,
            SettingsManager.settings.additional_wifi_username,
            SettingsManager.settings.additional_wifi_password);
    }

    if (connected) {
        WiFi.setAutoReconnect(true);
        WiFi.persistent(false);
        ip = WiFi.localIP();
        DEBUG_PRINTLN("Connected");
        failedAttempts = 0;  // Reset failed API call attempts counter
        return ip;
    }

    if (!allowAPMode) {
        // The clock was connected before: stay a station and keep retrying instead of opening the
        // setup access point, which would stay up after the network comes back.
        DEBUG_PRINTLN("Failed to reconnect to WiFi, will keep retrying");
        WiFi.begin();
        return myIP;
    }

    DEBUG_PRINTLN("Failed to connect to WiFi, starting AP mode");

    ip = setAPmode(getHostname(), AP_MODE_PASSWORD);
    this->isInAPMode = true;
    WiFi.begin();
    return ip;
}

// When we cannot get BG for some time, we want to reconnect to wifi. This only runs once the clock has
// connected since start-up, so it never falls back to the setup access point.
void ServerManager_::reconnectWifi() {
    DEBUG_PRINTLN("Reconnecting to WiFi...");
    WiFi.disconnect();
    delay(1000);
    myIP = startWifi(false);
    failedAttempts = 0;
}

AsyncWebHandler ServerManager_::addHandler(AsyncWebHandler* handler) {
    if (ws != nullptr) {
        ws->addHandler(handler);
    }
    return *handler;
}

bool canReachInternet() {
    if (WiFi.status() != WL_CONNECTED) {
        return false;
    }

    if (WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA) {
        return false;
    }

    WiFiClient client;
    const char* host = "www.google.com";
    const uint16_t port = 80;
    if (!client.connect(host, port, 2000)) {
        DEBUG_PRINTLN("Internet not reachable (connect failed)");
        client.stop();
        return false;
    }

    // Send a simple HTTP GET request
    client.print("GET /generate_204 HTTP/1.1\r\nHost: www.google.com\r\nConnection: close\r\n\r\n");

    unsigned long start = millis();
    while (client.connected() && !client.available() && millis() - start < 2000) {
        delay(10);
    }

    if (!client.available()) {
        DEBUG_PRINTLN("Internet not reachable (no response)");
        client.stop();
        return false;
    }

    // Optionally, check for HTTP/1.1 204 No Content response
    String line = client.readStringUntil('\n');
    if (line.indexOf("204") > 0 || line.indexOf("200") > 0) {
        // DEBUG_PRINTLN("Internet reachable");
        client.stop();
        return true;
    }

    DEBUG_PRINTLN("Internet not reachable (bad response)");
    client.stop();
    return false;
}

// The internet probe can block for about 19 s on a failing network: up to 15 s for the DNS lookup,
// then 2 s each to connect and to wait for the answer. It runs in its own task, because the task
// watchdog aborts the async web server task after 5 s, and the main loop drives the display and
// the alarms. /api/status only reads the result and asks for a new one when it is more than a
// minute old, so the clock probes only while the settings page is open, and once after connecting.
static volatile bool cachedInternetReachable = false;
static volatile unsigned long lastInternetCheckMs = 0;
static TaskHandle_t internetProbeTask = nullptr;

static void internetProbeLoop(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        // Stamped before the probe, so status requests during it do not ask for another one.
        lastInternetCheckMs = millis();
        cachedInternetReachable = canReachInternet();
#ifdef DEBUG_MEMORY
        DEBUG_PRINTF(
            "[mem] internet probe: %s, stack never used %u",
            cachedInternetReachable ? "reachable" : "unreachable", uxTaskGetStackHighWaterMark(NULL));
#endif
    }
}

static void startInternetProbe() {
    // Created once, while memory is not yet fragmented, and woken only when a probe is needed.
    xTaskCreate(internetProbeLoop, "internet_probe", 4096, nullptr, 1, &internetProbeTask);
    if (internetProbeTask != nullptr) {
        xTaskNotifyGive(internetProbeTask);
    }
}

bool cachedCanReachInternet() {
    if (internetProbeTask != nullptr && millis() - lastInternetCheckMs > 60000) {
        xTaskNotifyGive(internetProbeTask);
    }
    return cachedInternetReachable;
}

void ServerManager_::handleFacesGet(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }

    JsonDocument doc;
    JsonArray faces = doc.to<JsonArray>();
    const std::vector<RegisteredClockFace>& allFaces = bgDisplayManager.getFaces();
    for (size_t index = 0; index < allFaces.size(); index++) {
        JsonObject item = faces.add<JsonObject>();
        item["id"] = allFaces[index].id;
        item["name"] = allFaces[index].name;
        item["active"] = bgDisplayManager.isFaceActive(static_cast<int>(index));
    }
    String body;
    serializeJson(doc, body);
    request->send(200, "application/json", body);
}

bool ServerManager_::ensureDisplayControlAvailable(AsyncWebServerRequest* request) {
    if (!isInAPMode) {
        return true;
    }

    request->send(
        503, "application/json",
        "{\"status\": \"error\", \"error\": \"display control unavailable in AP mode\"}");
    return false;
}

void ServerManager_::handleFacePost(AsyncWebServerRequest* request, JsonVariant& json) {
    if (!enforceAuthentication(request)) {
        return;
    }
    if (!ensureDisplayControlAvailable(request)) {
        return;
    }
    if (!json.is<JsonObject>() || !json.as<JsonObject>()["face"].is<String>()) {
        request->send(
            400, "application/json", "{\"status\": \"error\", \"error\": \"face must be a face id\"}");
        return;
    }

    String id = json.as<JsonObject>()["face"].as<String>();
    if (!bgDisplayManager.requestFace(id)) {
        request->send(
            400, "application/json", "{\"status\": \"error\", \"error\": \"unknown face id\"}");
        return;
    }
    String body = "{\"status\": \"ok\", \"face\": \"" + id + "\"}";
    request->send(200, "application/json", body);
}

void ServerManager_::handleFaceNextPost(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }
    if (!ensureDisplayControlAvailable(request)) {
        return;
    }
    bgDisplayManager.requestNextFace();
    request->send(200, "application/json", "{\"status\": \"ok\"}");
}

void ServerManager_::handleFacePrevPost(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }
    if (!ensureDisplayControlAvailable(request)) {
        return;
    }
    bgDisplayManager.requestPreviousFace();
    request->send(200, "application/json", "{\"status\": \"ok\"}");
}

void ServerManager_::handleBrightnessNextPost(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }
    if (!ensureDisplayControlAvailable(request)) {
        return;
    }
    DisplayManager.requestBrightnessStep();
    request->send(200, "application/json", "{\"status\": \"ok\"}");
}

void ServerManager_::handleBrightnessPrevPost(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }
    if (!ensureDisplayControlAvailable(request)) {
        return;
    }
    DisplayManager.requestPreviousBrightnessStep();
    request->send(200, "application/json", "{\"status\": \"ok\"}");
}

void ServerManager_::handleBrightnessGet(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }

    const std::string value = brightnessValueName(DisplayManager.getBrightnessValue());
    request->send(200, "application/json", String("{\"value\": \"") + value.c_str() + "\"}");
}

void ServerManager_::handleBrightnessPost(AsyncWebServerRequest* request, JsonVariant& json) {
    if (!enforceAuthentication(request)) {
        return;
    }
    if (!ensureDisplayControlAvailable(request)) {
        return;
    }
    BrightnessValue value;
    if (!json.is<JsonObject>() || !json.as<JsonObject>()["value"].is<const char*>() ||
        !parseBrightnessValue(json.as<JsonObject>()["value"].as<const char*>(), value)) {
        request->send(
            400, "application/json",
            "{\"status\": \"error\", \"error\": \"value must be off, red, min, 10 to 100 in steps "
            "of 10, auto_linear or auto_dimmed\"}");
        return;
    }
    DisplayManager.requestBrightnessValue(value);
    request->send(200, "application/json", "{\"status\": \"ok\"}");
}

void ServerManager_::setupWebServer(IPAddress ip) {
#ifdef DEBUG_BG_SOURCE
    DEBUG_PRINTLN("ServerManager::setupWebServer");
#endif
    ws = new AsyncWebServer(80);

    DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
    DefaultHeaders::Instance().addHeader("Access-Control-Allow-Methods", "GET, POST, PUT");
    DefaultHeaders::Instance().addHeader("Access-Control-Allow-Headers", "Content-Type");

    ws->on("/api/auth/status", HTTP_GET, [this](AsyncWebServerRequest* request) {
        String jsonResponse = "{\"enabled\": ";
        jsonResponse += isWebAuthEnabled() ? "true" : "false";
        jsonResponse += ", \"authenticated\": ";
        jsonResponse += isRequestAuthenticated(request) ? "true" : "false";
        jsonResponse += ", \"hasPassword\": ";
        jsonResponse += SettingsManager.settings.web_auth_password.length() > 0 ? "true" : "false";
        jsonResponse += "}";
        request->send(200, "application/json", jsonResponse);
    });

    ws->addHandler(new AsyncCallbackJsonWebHandler(
        "/api/auth/login", [this](AsyncWebServerRequest* request, JsonVariant& json) {
            if (not json.is<JsonObject>()) {
                request->send(400, "application/json", "{\"status\": \"json parsing error\"}");
                return;
            }
            if (!isWebAuthEnabled()) {
                request->send(200, "application/json", "{\"status\": \"disabled\"}");
                return;
            }

            auto&& data = json.as<JsonObject>();
            String password = data["password"].as<String>();
            if (password != SettingsManager.settings.web_auth_password) {
                request->send(401, "application/json", "{\"status\": \"invalid\"}");
                return;
            }

            webAuthToken = generateAuthToken();
            webAuthTokenIssuedMs = millis();
            String jsonResponse = "{\"status\": \"ok\"}";
            auto response = request->beginResponse(200, "application/json", jsonResponse);
            response->addHeader(
                "Set-Cookie", buildAuthCookie(webAuthToken, WEB_AUTH_COOKIE_MAX_AGE_SEC));
            request->send(response);
        }));

    ws->on("/api/auth/logout", HTTP_POST, [this](AsyncWebServerRequest* request) {
        if (!isWebAuthEnabled()) {
            request->send(200, "application/json", "{\"status\": \"disabled\"}");
            return;
        }
        if (!isRequestAuthenticated(request)) {
            request->send(401, "application/json", "{\"status\": \"unauthorized\"}");
            return;
        }
        webAuthToken = "";
        webAuthTokenIssuedMs = 0;
        auto response = request->beginResponse(200, "application/json", "{\"status\": \"ok\"}");
        response->addHeader("Set-Cookie", buildAuthCookie("", 0));
        request->send(response);
    });

    ws->addHandler(new AsyncCallbackJsonWebHandler(
        "/api/save", [this](AsyncWebServerRequest* request, JsonVariant& json) {
            if (!enforceAuthentication(request)) {
                return;
            }
            if (not json.is<JsonObject>()) {
                request->send(200, "application/json", "{\"status\": \"json parsing error\"}");
                return;
            }
            auto&& data = json.as<JsonObject>();
            auto sendSaveValidationError = [request](const char* error) {
                String response = "{\"status\": \"error\", \"error\": \"";
                response += error;
                response += "\"}";
                request->send(400, "application/json", response);
            };

            if (SettingsManager.trySaveJsonAsSettings(data)) {
                request->send(200, "application/json", "{\"status\": \"ok\"}");
            } else {
                request->send(200, "application/json", "{\"status\": \"Settings save error\"}");
            }
        }));

    ws->addHandler(new AsyncCallbackJsonWebHandler(
        "/api/alarm", [](AsyncWebServerRequest* request, JsonVariant& json) {
            if (!ServerManager.enforceAuthentication(request)) {
                return;
            }
            if (not json.is<JsonObject>()) {
                request->send(400, "application/json", "{\"status\": \"json parsing error\"}");
                return;
            }

            auto&& data = json.as<JsonObject>();
            if (!data["rtttl"].is<String>()) {
                request->send(400, "application/json", "{\"status\": \"rtttl key not found\"}");
                return;
            }

            auto melody = data["rtttl"].as<String>();
            melody.trim();

            if (melody.length() == 0 || melody.indexOf(':') < 0) {
                request->send(400, "application/json", "{\"status\": \"invalid melody\"}");
                return;
            }

            int volume = data["volume"] | DEFAULT_ALARM_VOLUME;
            if (volume != ALARM_VOLUME_LOW && volume != ALARM_VOLUME_MEDIUM &&
                volume != ALARM_VOLUME_HIGH) {
                volume = DEFAULT_ALARM_VOLUME;
            }
            PeripheryManager.playRTTTLString(melody, volume);
            request->send(200, "application/json", "{\"status\": \"ok\"}");
        }));

    // Manual heartbeat test ping: POST an optional {"url"} to ping that URL,
    // otherwise the saved heartbeat URL. The ping runs in the background.
    ws->addHandler(new AsyncCallbackJsonWebHandler(
        "/api/heartbeat/test", [this](AsyncWebServerRequest* request, JsonVariant& json) {
            if (!enforceAuthentication(request)) {
                return;
            }
            String url;
            if (json.is<JsonObject>() && json.as<JsonObject>()["url"].is<String>()) {
                url = json.as<JsonObject>()["url"].as<String>();
            }
            url.trim();
            if (url.length() == 0) {
                url = SettingsManager.settings.healthcheck_url;
            }
            url.trim();
            if (url.length() == 0) {
                request->send(
                    400, "application/json",
                    "{\"status\": \"error\", \"error\": \"no heartbeat URL configured\"}");
                return;
            }
            sendHeartbeatNow(url);
            request->send(200, "application/json", "{\"status\": \"ok\"}");
        }));

    // Pull-based self-update: the clock checks the fork release manifest and
    // downloads the firmware itself. Status is separate from the settings-page
    // upload installer's /api/update/status.
    ws->on("/api/update/check", HTTP_POST, [this](AsyncWebServerRequest* request) {
        handleUpdateCheck(request);
    });
    ws->on("/api/update/apply", HTTP_POST, [this](AsyncWebServerRequest* request) {
        handleUpdateApply(request);
    });
    ws->on("/api/update/pull-status", HTTP_GET, [this](AsyncWebServerRequest* request) {
        handleUpdatePullStatus(request);
    });

    ws->on("/api/reset", HTTP_POST, [this](AsyncWebServerRequest* request) {
        if (!enforceAuthentication(request)) {
            return;
        }
        request->send(200, "application/json", "{\"status\": \"ok\"}");
        delay(1000);
        ESP.restart();
    });

    ws->addHandler(new AsyncCallbackJsonWebHandler(
        "/api/displaypower", [this](AsyncWebServerRequest* request, JsonVariant& json) {
            if (!enforceAuthentication(request)) {
                return;
            }
            if (not json.is<JsonObject>()) {
                request->send(400, "application/json", "{\"status\": \"json parsing error\"}");
                return;
            }
            auto&& data = json.as<JsonObject>();
            if (data["power"].is<String>()) {
                auto powerState = data["power"].as<String>();
                if (powerState == "on") {
                    DisplayManager.setPower(true);
                } else if (powerState == "off") {
                    DisplayManager.setPower(false);
                } else {
                    request->send(400, "application/json", "{\"status\": \"Invalid power state\"}");
                    return;
                }

                request->send(200, "application/json", "{\"status\": \"ok\"}");
            } else {
                request->send(400, "application/json", "{\"status\": \"power key not found\"}");
            }
        }));

    // Face and brightness control. Like the buttons, these change only what the clock shows now:
    // not the default face, schedule, cycling, or the brightness configured in the settings.
    // The JSON handlers match their path exactly; by default they would also take the
    // /next and /prev requests below that are sent with a JSON content type.
    ws->on("/api/faces", HTTP_GET, [this](AsyncWebServerRequest* request) { handleFacesGet(request); });
    ws->addHandler(new AsyncCallbackJsonWebHandler(
        AsyncURIMatcher::exact("/api/face"),
        [this](AsyncWebServerRequest* request, JsonVariant& json) { handleFacePost(request, json); }));
    ws->on("/api/face/next", HTTP_POST, [this](AsyncWebServerRequest* request) {
        handleFaceNextPost(request);
    });
    ws->on("/api/face/prev", HTTP_POST, [this](AsyncWebServerRequest* request) {
        handleFacePrevPost(request);
    });
    ws->on("/api/brightness/next", HTTP_POST, [this](AsyncWebServerRequest* request) {
        handleBrightnessNextPost(request);
    });
    ws->on("/api/brightness/prev", HTTP_POST, [this](AsyncWebServerRequest* request) {
        handleBrightnessPrevPost(request);
    });
    ws->on("/api/brightness", HTTP_GET, [this](AsyncWebServerRequest* request) {
        handleBrightnessGet(request);
    });
    ws->addHandler(new AsyncCallbackJsonWebHandler(
        AsyncURIMatcher::exact("/api/brightness"),
        [this](AsyncWebServerRequest* request, JsonVariant& json) {
            handleBrightnessPost(request, json);
        }));
    ws->on("/api/factory-reset", HTTP_POST, [this](AsyncWebServerRequest* request) {
        if (!enforceAuthentication(request)) {
            return;
        }
        request->send(200, "application/json", "{\"status\": \"ok\"}");
        delay(1000);
        SettingsManager.factoryReset();
    });

    // api call which returns status (isConnected, internet is reacheable, is in AP mode, bg source type
    // and status)
    ws->on("/api/status", HTTP_GET, [this](AsyncWebServerRequest* request) {
        String jsonResponse = "{\"isConnected\": ";
        jsonResponse += this->isConnected ? "true" : "false";
        jsonResponse += ", \"hasInternet\": ";
        jsonResponse += cachedCanReachInternet() ? "true" : "false";
        jsonResponse += ", \"isInAPMode\": ";
        jsonResponse += this->isInAPMode ? "true" : "false";
        // Signal strength of the home network in dBm; 0 when the clock is not connected to one.
        jsonResponse += ", \"rssi\": ";
        jsonResponse += this->isConnected && !this->isInAPMode ? String(WiFi.RSSI()) : "0";
        jsonResponse += ", \"bgSource\": \"";
        jsonResponse += toString(bgSourceManager.getCurrentSourceType());
        jsonResponse += "\", \"bgSourceStatus\": \"";
        jsonResponse += bgSourceManager.getSourceStatus();
        jsonResponse += "\", \"sgv\": ";
        // This runs in the web server task, so it reads the main loop's snapshot, not the list.
        auto latest = bgSourceManager.getLatestReading();
        jsonResponse += String(latest.sgv);
        jsonResponse += ", \"hasRecentData\": ";
        jsonResponse +=
            !latest.isEmpty() && latest.getSecondsAgo() <=
                                     60 * SettingsManager.settings.bg_data_too_old_threshold_minutes
                ? "true"
                : "false";
        jsonResponse += ", \"faceId\": \"";
        jsonResponse += bgDisplayManager.getCurrentFaceId();
        // Which kind of firmware runs, so the settings page offers the matching update.
#ifdef DEBUG
        jsonResponse += "\", \"debug\": true}";
#else
        jsonResponse += "\", \"debug\": false}";
#endif
        request->send(200, "application/json", jsonResponse);
    });

#ifdef DEBUG
    // Download the in-memory debug log buffer (see LogBuffer). Requires
    // authentication, same as /api/save, since logs may contain network
    // details. Release builds keep no log, so the route answers 404 there.
    // The buffer wraps and loses the boot lines, so the version heads every download.
    ws->on("/api/logs", HTTP_GET, [this](AsyncWebServerRequest* request) {
        if (!enforceAuthentication(request)) {
            return;
        }
        request->send(200, "text/plain", "Nightscout clock " VERSION "\n" + LogBuffer::get());
    });
#endif

    // Nearby WiFi networks for the settings page. A blocking scan would stall the web server for
    // seconds, so the first call starts a background scan and answers 202, and the page polls until
    // the list arrives with 200. Results are dropped once sent, so every scan starts fresh.
    ws->on("/api/wifi/scan", HTTP_GET, [this](AsyncWebServerRequest* request) {
        if (!enforceAuthentication(request)) {
            return;
        }
        int16_t count = WiFi.scanComplete();
        if (count == WIFI_SCAN_RUNNING) {
            request->send(202, "application/json", "{\"status\": \"scanning\"}");
            return;
        }
        // Old results belong to a scan whose page never collected them.
        if (count < 0 || millis() - wifiScanStartedMs > WIFI_SCAN_RESULTS_TTL_MS) {
            // In setup mode the station keeps retrying the saved network, and the radio refuses to
            // scan while it is connecting. The station is not needed until the restart after saving.
            if (isInAPMode) {
                WiFi.disconnect();
            }
            if (WiFi.scanNetworks(true) != WIFI_SCAN_RUNNING) {
                request->send(
                    503, "application/json", "{\"status\": \"error\", \"error\": \"scan failed\"}");
                return;
            }
            wifiScanStartedMs = millis();
            request->send(202, "application/json", "{\"status\": \"scanning\"}");
            return;
        }

        JsonDocument doc;
        JsonArray networks = doc.to<JsonArray>();
        for (int i = 0; i < count; i++) {
            String ssid = WiFi.SSID(i);
            if (ssid.isEmpty()) {
                continue;  // hidden network
            }
            JsonObject network = networks.add<JsonObject>();
            network["ssid"] = ssid;
            network["rssi"] = WiFi.RSSI(i);
            network["open"] = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
        }
        WiFi.scanDelete();
        String body;
        serializeJson(doc, body);
        request->send(200, "application/json", body);
    });

    ws->on("/config.json", HTTP_GET, [this](AsyncWebServerRequest* request) {
        if (!enforceAuthentication(request)) {
            return;
        }
        String json;
        if (!SettingsManager.readConfigJson(json)) {
            request->send(
                500, "application/json", "{\"status\": \"error\", \"error\": \"settings unreadable\"}");
            return;
        }
        request->send(200, "application/json", json);
    });

    FirmwareUpdateManager.addRoutes(ws);
    addEmbeddedFileRoutes();

    // Captive portal detection endpoints
    // Android: responds with HTTP 204 so the device opens the portal
    ws->on("/generate_204", HTTP_GET, [](AsyncWebServerRequest* request) { request->redirect("/"); });
    // Windows: redirect NCSI probe to the settings page
    ws->on("/connecttest.txt", HTTP_GET, [](AsyncWebServerRequest* request) { request->redirect("/"); });

    ws->onNotFound([](AsyncWebServerRequest* request) {
        if (request->method() == HTTP_OPTIONS) {
            request->send(200);
        } else {
            request->send(404);
        }
    });

    ws->begin();
}

// Answers with a file built into the firmware. The ETag is the file's CRC, so a browser checks each
// time (no-cache) but downloads the file again only after a firmware update changed it.
static void addEmbeddedFileRoute(
    AsyncWebServer* ws, const char* path, EmbeddedFile file, const char* contentType, bool gzipped) {
    String etag = "\"" + String(crc32_le(0, file.data, file.size), HEX) + "\"";
    ws->on(
        AsyncURIMatcher::exact(path), HTTP_GET,
        [file, contentType, gzipped, etag](AsyncWebServerRequest* request) {
            AsyncWebServerResponse* response;
            if (request->hasHeader("If-None-Match") &&
                request->getHeader("If-None-Match")->value() == etag) {
                response = request->beginResponse(304);
            } else {
                response = request->beginResponse(200, contentType, file.data, file.size);
                if (gzipped) {
                    response->addHeader("Content-Encoding", "gzip");
                }
            }
            response->addHeader("Cache-Control", "no-cache");
            response->addHeader("ETag", etag);
            request->send(response);
        });
}

void ServerManager_::addEmbeddedFileRoutes() {
    EmbeddedFile index = embeddedFile(indexHtml_start, indexHtml_end);
    addEmbeddedFileRoute(ws, "/", index, "text/html", true);
    addEmbeddedFileRoute(ws, "/index.html", index, "text/html", true);
    addEmbeddedFileRoute(
        ws, "/clockemu.js", embeddedFile(clockEmuJs_start, clockEmuJs_end), "application/javascript",
        true);
    addEmbeddedFileRoute(
        ws, "/favicon.ico", embeddedFile(faviconIco_start, faviconIco_end), "image/x-icon", true);
    addEmbeddedFileRoute(
        ws, "/tzdata.json", embeddedFile(tzdataJson_start, tzdataJson_end), "application/json", true);
    // iOS opens the setup page from this captive portal check.
    addEmbeddedFileRoute(
        ws, "/hotspot-detect.html", embeddedFile(hotspotDetectHtml_start, hotspotDetectHtml_end),
        "text/html", false);
    ws->on(AsyncURIMatcher::exact("/version.txt"), HTTP_GET, [](AsyncWebServerRequest* request) {
        AsyncWebServerResponse* response = request->beginResponse(200, "text/plain", VERSION);
        response->addHeader("Cache-Control", "no-store");
        request->send(response);
    });
}

bool ServerManager_::initTimeIfNeeded() {
    struct tm timeinfo;

    if (!getLocalTime(&timeinfo) || getUtcEpoch() - lastTimeSync > TIME_SYNC_INTERVAL) {
        configTime(0, 0, "pool.ntp.org");  // Connect to NTP server, with 0 TZ offset
        if (!getLocalTime(&timeinfo)) {
            DEBUG_PRINTLN("Failed to obtain time");
            return false;
        }

        lastTimeSync = getUtcEpoch();

        setTimezone();

        timeinfo = getTimezonedTime();

        DEBUG_PRINTF(
            "Timezone is: %s, local time is: %02d.%02d.%d %02d:%02d:%02d\n",
            SettingsManager.settings.tz_libc_value.c_str(), timeinfo.tm_mday, timeinfo.tm_mon + 1,
            timeinfo.tm_year + 1900, timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
        Serial.printf(
            "Local time is: %02d.%02d.%d %02d:%02d:%02d\n", timeinfo.tm_mday, timeinfo.tm_mon + 1,
            timeinfo.tm_year + 1900, timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    }

    return true;
}

void ServerManager_::setTimezone() {
    setenv("TZ", SettingsManager.settings.tz_libc_value.c_str(), 1);
    tzset();
}

unsigned long ServerManager_::getUtcEpoch() {
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo)) {
        DEBUG_PRINTLN("Failed to obtain time");
        return 0;
    } else {
        auto utc = time(nullptr);
        return utc;
    }
}

tm ServerManager_::getTimezonedTime() {
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo)) {
        DEBUG_PRINTLN("Failed to obtain time");
    }
    return timeinfo;
}

// Like getTimezonedTime(), but reports whether the clock actually knows the time. Reads the
// clock directly: getLocalTime() waits up to 5 s when it is unset, and can skip the read on a zero
// timeout.
bool ServerManager_::tryGetTimezonedTime(tm& timeinfo) {
    time_t now;
    time(&now);
    localtime_r(&now, &timeinfo);
    return timeinfo.tm_year > (2016 - 1900);
}

void ServerManager_::stop() {
    ws->end();
    delete ws;
    if (isInAPMode) {
        dnsServer.stop();
    }
    WiFi.disconnect();
}

void ServerManager_::setup() {
    WiFi.setHostname(getHostname().c_str());  // define hostname

    myIP = startWifi(true);

    auto ipAP = IPAddress();
    ipAP.fromString(AP_IP);
    DEBUG_PRINTF("My IP: %d.%d.%d.%d", myIP[0], myIP[1], myIP[2], myIP[3]);

    setupWebServer(myIP);
    setTimezone();

    isConnected = myIP != ipAP;
    if (isConnected) {
        startInternetProbe();
    }
}

void ServerManager_::tick() {
    if (isInAPMode) {
        dnsServer.processNextRequest();
    } else {
        initTimeIfNeeded();
        keepWifiConnected();
        tickAutoUpdate();
        tickHeartbeat();
    }
}

// The WiFi library reconnects by itself only after some disconnect reasons. When the access points
// were switched off and on, a connection attempt ended in a timeout (reason 39), and the clock stayed
// off the network for 9 minutes, until 10 failed data requests made it reconnect. So while it is not
// connected, this asks again every 30 seconds.
void ServerManager_::keepWifiConnected() {
    if (WiFi.status() == WL_CONNECTED) {
        wifiLostMs = 0;
        roamIfWeak();
        return;
    }
    unsigned long now = millis();
    if (wifiLostMs == 0) {
        wifiLostMs = now;
        wifiRetryMs = now;
        return;
    }
    if (now - wifiRetryMs < 30000 || WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
        return;
    }
    wifiRetryMs = now;
    DEBUG_PRINTF("WiFi lost %lu s ago, reconnecting", (now - wifiLostMs) / 1000);
    WiFi.reconnect();
}

// The WiFi library does not roam: when the nearest access point was off for a while, the clock moved
// to a far one (-77 dBm instead of -59) and stayed there after the near one came back. So while the
// signal is weak, every 5 minutes this scans for the network's other access points in the background,
// and reconnects when one is 10 dB stronger; a connection joins the strongest.
void ServerManager_::roamIfWeak() {
    if (roamScanning) {
        int16_t count = WiFi.scanComplete();
        if (count == WIFI_SCAN_RUNNING) {
            return;
        }
        roamScanning = false;
        if (count < 0 || WiFi.status() != WL_CONNECTED) {
            return;
        }
        String ssid = WiFi.SSID();
        uint8_t* current = WiFi.BSSID();
        int32_t rssi = WiFi.RSSI();
        int32_t best = -127;
        for (int i = 0; i < count; i++) {
            if (WiFi.SSID(i) == ssid && memcmp(WiFi.BSSID(i), current, 6) != 0) {
                best = max(best, WiFi.RSSI(i));
            }
        }
        // The settings page starts a new scan when it finds no results.
        WiFi.scanDelete();
        if (best >= rssi + 10) {
            DEBUG_PRINTF(
                "WiFi signal %d dBm, another access point has %d dBm, reconnecting", (int)rssi,
                (int)best);
            WiFi.reconnect();
        }
        return;
    }
    unsigned long now = millis();
    if (now - roamCheckMs < 5 * 60 * 1000) {
        return;
    }
    roamCheckMs = now;
    if (WiFi.RSSI() >= -70 || WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
        return;
    }
    roamScanning = WiFi.scanNetworks(true) == WIFI_SCAN_RUNNING;
}

namespace {
// Map BG_SOURCE to a short human-readable name for the heartbeat payload.
const char* bgSourceName(BG_SOURCE source) {
    switch (source) {
        case BG_SOURCE::NIGHTSCOUT: return "nightscout";
        case BG_SOURCE::DEXCOM: return "dexcom";
        case BG_SOURCE::API: return "api";
        case BG_SOURCE::LIBRELINKUP: return "librelinkup";
        case BG_SOURCE::MEDTRUM: return "medtrum";
        case BG_SOURCE::NO_SOURCE:
        default: return "none";
    }
}
}  // namespace

/**
 * Status heartbeat: POST a small JSON blob to the configured URL on a
 * schedule so the clock can be watched from anywhere. Works with
 * healthchecks.io (dead-man's-switch alerting), ntfy.sh (phone push), or
 * any webhook receiver.
 */
void ServerManager_::tickHeartbeat() {
    String url = SettingsManager.settings.healthcheck_url;
    url.trim();
    if (url.length() == 0 || WiFi.status() != WL_CONNECTED) {
        return;
    }
    unsigned long now = millis();
    if (healthcheckLastMs == 0) {
        healthcheckLastMs = now;
    }
    int intervalH = SettingsManager.settings.healthcheck_interval_hours;
    if (intervalH < 1) {
        intervalH = 1;
    } else if (intervalH > 168) {
        intervalH = 168;
    }
    bool bootDue = !healthcheckBootSent && now > 120000;
    bool intervalDue = now - healthcheckLastMs >= (unsigned long)intervalH * 3600000UL;
    if (!bootDue && !intervalDue) {
        return;
    }
    if (bootDue) {
        healthcheckBootSent = true;
    }
    healthcheckLastMs = now;
    sendHeartbeatNow(SettingsManager.settings.healthcheck_url);
}

void ServerManager_::sendHeartbeatNow(const String& url) {
    // The task takes ownership of the heap-allocated URL and deletes it.
    xTaskCreate(heartbeatTask, "heartbeat", 8192, new String(url), 1, NULL);
}

void ServerManager_::heartbeatTask(void* param) {
    String* urlPtr = static_cast<String*>(param);
    String url = urlPtr ? *urlPtr : String();
    delete urlPtr;
    url.trim();
    if (url.length() == 0) {
        vTaskDelete(NULL);
        return;
    }
    JsonDocument doc;
    doc["version"] = VERSION;
    doc["uptime_s"] = (int)(millis() / 1000);
    doc["rssi_dbm"] = WiFi.RSSI();
    doc["ip"] = WiFi.localIP().toString();
    doc["face"] = SettingsManager.settings.default_clockface;
    doc["display_on"] = !MATRIX_OFF;
    doc["heap_free"] = (int)ESP.getFreeHeap();
    // Battery (BATTERY_PERCENT/BATTERY_RAW are refreshed by PeripheryManager).
    doc["battery_pct"] = BATTERY_PERCENT;
    doc["battery_raw"] = BATTERY_RAW;
    // BG data freshness: the most useful remote diagnostic on a BG clock.
    doc["bg_source"] = bgSourceName(bgSourceManager.getCurrentSourceType());
    doc["bg_status"] = bgSourceManager.getSourceStatus();
    const GlucoseReading* lastReading = bgDisplayManager.getLastDisplayedGlucoseReading();
    if (lastReading != NULL && lastReading->epoch > 0) {
        long long age = (long long)ServerManager.getUtcEpoch() - (long long)lastReading->epoch;
        doc["bg_sgv"] = lastReading->sgv;
        doc["bg_age_s"] = (int)(age > 0 ? age : 0);
    } else {
        doc["bg_age_s"] = -1;
    }
    String body;
    serializeJson(doc, body);
    bool useTls = url.startsWith("https://");
    WiFiClient* client = useTls ? new WiFiClientSecure() : new WiFiClient();
    if (useTls) {
        static_cast<WiFiClientSecure*>(client)->setInsecure();
    }
    HTTPClient http;
    http.setTimeout(15000);
    if (http.begin(*client, url)) {
        http.addHeader("Content-Type", "application/json");
        int code = http.POST(body);
        DEBUG_PRINTF("Heartbeat -> %s: HTTP %d\n", url.c_str(), code);
        http.end();
    } else {
        DEBUG_PRINTF("Heartbeat -> %s: begin failed\n", url.c_str());
    }
    delete client;
    vTaskDelete(NULL);
}

// --- Self-update (pull) ----------------------------------------------------
// The clock fetches a small manifest from the fork release site, compares
// versions, and downloads the firmware itself. This works anywhere the clock
// has outbound internet (e.g. a school network), with no inbound connection
// needed, and complements the settings-page upload installer: the manifest
// carries a SHA-256 hash so a tampered or truncated download is rejected
// before the image is marked valid, and the image must carry the same
// NSCLOCK-OTA-1 marker the upload installer requires. Settings live in the
// NVS config partition, so a firmware-only update keeps them.

static const char* UPDATE_SITE_URL = "https://adamecker.github.io/nightscout-clock";
static const char* UPDATE_MANIFEST_URL = "https://adamecker.github.io/nightscout-clock/update.json";

// Human-readable text for the negative error codes HTTPClient::GET returns.
static const char* updateHttpErrorText(int code) {
    switch (code) {
        case HTTPC_ERROR_CONNECTION_REFUSED: return "connection refused";
        case HTTPC_ERROR_SEND_HEADER_FAILED: return "send header failed";
        case HTTPC_ERROR_SEND_PAYLOAD_FAILED: return "send payload failed";
        case HTTPC_ERROR_NOT_CONNECTED: return "not connected";
        case HTTPC_ERROR_CONNECTION_LOST: return "connection lost";
        case HTTPC_ERROR_NO_STREAM: return "no stream";
        case HTTPC_ERROR_NO_HTTP_SERVER: return "no HTTP server";
        case HTTPC_ERROR_TOO_LESS_RAM: return "too little RAM";
        case HTTPC_ERROR_ENCODING: return "encoding error";
        case HTTPC_ERROR_STREAM_WRITE: return "stream write failed";
        case HTTPC_ERROR_READ_TIMEOUT: return "read timeout";
        default: return "unknown error";
    }
}

bool ServerManager_::fetchUpdateManifest(String& body, String& error) {
    // The ESP32's network stack drops HTTPS fetches transiently (DNS hiccups,
    // TLS handshakes under heap pressure). Retry a few times before giving up.
    for (int attempt = 1; attempt <= 3; attempt++) {
        WiFiClientSecure client;
        client.setInsecure();
        HTTPClient http;
        http.setTimeout(10000);
        http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        if (!http.begin(client, UPDATE_MANIFEST_URL)) {
            error = "cannot start request";
            return false;
        }
        int code = http.GET();
        if (code == HTTP_CODE_OK) {
            body = http.getString();
            http.end();
            return true;
        }
        if (code < 0) {
            error = String("manifest request failed: ") + updateHttpErrorText(code) + " (" +
                    String(code) + ")";
        } else {
            error = "manifest request failed with HTTP " + String(code);
        }
        http.end();
        if (code > 0 && code < 500) {
            return false;  // a 4xx won't fix itself by retrying
        }
        DEBUG_PRINTF("Update manifest attempt %d/3 failed: %s\n", attempt, error.c_str());
        delay(500);
    }
    return false;
}

void ServerManager_::handleUpdateCheck(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }
    String manifest, error;
    if (!fetchUpdateManifest(manifest, error)) {
        request->send(502, "application/json",
                      "{\"status\": \"error\", \"error\": \"" + error + "\"}");
        return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, manifest) || !doc["version"].is<const char*>()) {
        request->send(502, "application/json",
                      "{\"status\": \"error\", \"error\": \"invalid manifest\"}");
        return;
    }
    String latest = doc["version"].as<const char*>();
    bool updateAvailable = latest.length() > 0 && latest != VERSION;
    String body = "{\"status\": \"ok\", \"current\": \"" VERSION "\", \"latest\": \"";
    body += latest;
    body += "\", \"updateAvailable\": ";
    body += updateAvailable ? "true" : "false";
    body += "}";
    request->send(200, "application/json", body);
}

void ServerManager_::handleUpdateApply(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }
    if (otaPullState == OtaPullState::DOWNLOADING || otaPullState == OtaPullState::VERIFYING) {
        request->send(409, "application/json",
                      "{\"status\": \"error\", \"error\": \"an update is already in progress\"}");
        return;
    }
    String manifest, error;
    if (!fetchUpdateManifest(manifest, error)) {
        request->send(502, "application/json",
                      "{\"status\": \"error\", \"error\": \"" + error + "\"}");
        return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, manifest) || !doc["firmware"]["url"].is<const char*>() ||
        !doc["firmware"]["sha256"].is<const char*>()) {
        request->send(502, "application/json",
                      "{\"status\": \"error\", \"error\": \"invalid manifest\"}");
        return;
    }
    String url = String(UPDATE_SITE_URL) + "/" + doc["firmware"]["url"].as<const char*>();
    String sha256 = doc["firmware"]["sha256"].as<const char*>();
    String startError;
    if (!startOtaPull(url, sha256, startError)) {
        request->send(409, "application/json",
                      "{\"status\": \"error\", \"error\": \"" + startError + "\"}");
        return;
    }
    request->send(202, "application/json", "{\"status\": \"started\"}");
}

/**
 * Begin a pull update if none is running. The download task validates the
 * image and flashes it; on success it reboots.
 */
bool ServerManager_::startOtaPull(const String& url, const String& sha256, String& error) {
    if (otaPullState == OtaPullState::DOWNLOADING || otaPullState == OtaPullState::VERIFYING) {
        error = "an update is already in progress";
        return false;
    }
    if (!FirmwareUpdateManager.beginExternalInstall()) {
        error = "an update is already in progress";
        return false;
    }
    otaPullUrl = url;
    otaPullSha256 = sha256;
    otaPullState = OtaPullState::DOWNLOADING;
    otaPullProgress = 0;
    otaPullError = "";
    xTaskCreate(otaPullTask, "ota_pull", 8192, this, 1, NULL);
    return true;
}

void ServerManager_::handleUpdatePullStatus(AsyncWebServerRequest* request) {
    if (!enforceAuthentication(request)) {
        return;
    }
    const char* state = "idle";
    switch (otaPullState) {
        case OtaPullState::DOWNLOADING: state = "downloading"; break;
        case OtaPullState::VERIFYING: state = "verifying"; break;
        case OtaPullState::DONE: state = "done"; break;
        case OtaPullState::ERROR: state = "error"; break;
        case OtaPullState::IDLE: break;
    }
    String body = "{\"status\": \"ok\", \"state\": \"";
    body += state;
    body += "\", \"progress\": ";
    body += otaPullProgress;
    body += ", \"error\": \"";
    body += otaPullError;
    body += "\"}";
    request->send(200, "application/json", body);
}

static void sha256Hex(const uint8_t* hash, char* out) {
    static const char* digits = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = digits[hash[i] >> 4];
        out[i * 2 + 1] = digits[hash[i] & 0xF];
    }
    out[64] = '\0';
}

void ServerManager_::otaPullTask(void* param) {
    auto* self = static_cast<ServerManager_*>(param);
    String error;
    size_t totalWritten = 0;

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(30000);
    if (!http.begin(client, self->otaPullUrl)) {
        error = "cannot start download";
    } else {
        int code = http.GET();
        if (code != HTTP_CODE_OK) {
            error = "download failed: " + String(code);
            http.end();
        } else {
            int total = http.getSize();
            if (!Update.begin(total > 0 ? (size_t)total : UPDATE_SIZE_UNKNOWN, U_FLASH)) {
                error = Update.errorString();
            }
            if (error.isEmpty()) {
                mbedtls_sha256_context sha;
                mbedtls_sha256_init(&sha);
                mbedtls_sha256_starts(&sha, 0);
                WiFiClient* stream = http.getStreamPtr();
                uint8_t buf[1024];
                bool firstChunk = true;
                // The marker the upload installer requires, searched across chunk boundaries.
                static const char marker[] = "NSCLOCK-OTA-1:";
                size_t markerMatched = 0;
                bool markerFound = false;
                unsigned long lastReadMs = millis();
                while (error.isEmpty() && (total <= 0 || totalWritten < (size_t)total)) {
                    size_t avail = stream->available();
                    if (avail > 0) {
                        size_t n = stream->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
                        if (n == 0) {
                            break;
                        }
                        if (firstChunk && buf[0] != 0xE9) {
                            error = "not a firmware image";
                            break;
                        }
                        firstChunk = false;
                        if (!markerFound) {
                            for (size_t i = 0; i < n && !markerFound; i++) {
                                if (buf[i] == (uint8_t)marker[markerMatched]) {
                                    if (++markerMatched == sizeof(marker) - 1) {
                                        markerFound = true;
                                    }
                                } else {
                                    markerMatched = buf[i] == (uint8_t)marker[0] ? 1 : 0;
                                }
                            }
                        }
                        mbedtls_sha256_update(&sha, buf, n);
                        if (Update.write(buf, n) != n) {
                            error = Update.errorString();
                            break;
                        }
                        totalWritten += n;
                        lastReadMs = millis();
                        if (total > 0) {
                            self->otaPullProgress = (int)(totalWritten * 100 / (size_t)total);
                        }
                    } else if (!stream->connected()) {
                        break;
                    } else {
                        if (millis() - lastReadMs > 60000) {
                            error = "download stalled";
                            break;
                        }
                        vTaskDelay(pdMS_TO_TICKS(20));
                    }
                }
                uint8_t hash[32];
                mbedtls_sha256_finish(&sha, hash);
                mbedtls_sha256_free(&sha);
                if (error.isEmpty()) {
                    if (total > 0 && totalWritten != (size_t)total) {
                        error = "truncated download";
                    } else if (!markerFound) {
                        error = "not NSClock firmware";
                    } else {
                        char hex[65];
                        sha256Hex(hash, hex);
                        self->otaPullState = OtaPullState::VERIFYING;
                        if (self->otaPullSha256.equalsIgnoreCase(hex)) {
                            if (Update.end(true)) {
                                DEBUG_PRINTF("OTA pull complete: %u bytes\n", totalWritten);
                            } else {
                                error = Update.errorString();
                            }
                        } else {
                            error = "checksum mismatch";
                        }
                    }
                }
                if (!error.isEmpty()) {
                    Update.abort();
                }
            }
            http.end();
        }
    }

    if (error.isEmpty()) {
        self->otaPullProgress = 100;
        self->otaPullState = OtaPullState::DONE;
        // Let the status poll observe "done" before rebooting.
        vTaskDelay(pdMS_TO_TICKS(1500));
        ESP.restart();
    } else {
        self->otaPullError = error;
        self->otaPullState = OtaPullState::ERROR;
        DEBUG_PRINTF("OTA pull failed: %s\n", error.c_str());
        FirmwareUpdateManager.endExternalInstall();
    }
    vTaskDelete(NULL);
}

/**
 * Automatic self-update: once shortly after boot (catches anything missed
 * while offline) and then once a day at the configured local hour, the clock
 * checks the fork release manifest and applies new firmware itself.
 */
void ServerManager_::tickAutoUpdate() {
    if (!SettingsManager.settings.ota_auto_update || WiFi.status() != WL_CONNECTED) {
        return;
    }
    if (otaAutoBootMs == 0) {
        otaAutoBootMs = millis();
    }
    bool due = false;
    bool bootCheck = false;
    if (!otaAutoBootCheckDone) {
        bootCheck = true;
        due = millis() - otaAutoBootMs > 180000;
    } else if (time(nullptr) > 1700000000) {
        tm t = getTimezonedTime();
        int hour = SettingsManager.settings.ota_auto_update_hour;
        if (hour < 0) {
            hour = 0;
        } else if (hour > 23) {
            hour = 23;
        }
        due = t.tm_hour == hour && otaAutoLastCheckYday != t.tm_yday;
        if (due) {
            otaAutoLastCheckYday = t.tm_yday;
        }
    }
    if (!due) {
        return;
    }
    if (bootCheck) {
        otaAutoBootCheckDone = true;
    }
    String manifest, error;
    if (!fetchUpdateManifest(manifest, error)) {
        DEBUG_PRINTF("Auto-update check failed: %s\n", error.c_str());
        return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, manifest) || !doc["version"].is<const char*>()) {
        DEBUG_PRINTLN("Auto-update check failed: bad manifest");
        return;
    }
    String latest = doc["version"].as<const char*>();
    if (latest.length() == 0 || latest == VERSION || !doc["firmware"]["url"] ||
        !doc["firmware"]["sha256"]) {
        return;  // up to date, or nothing installable published
    }
    String url = String(UPDATE_SITE_URL) + "/" + doc["firmware"]["url"].as<const char*>();
    String sha256 = doc["firmware"]["sha256"].as<const char*>();
    if (startOtaPull(url, sha256, error)) {
        DEBUG_PRINTF("Auto-update started: %s\n", latest.c_str());
    } else {
        DEBUG_PRINTF("Auto-update not started: %s\n", error.c_str());
    }
}
