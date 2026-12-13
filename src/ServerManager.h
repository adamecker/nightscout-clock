#ifndef ServerManager_h
#define ServerManager_h

#include <Arduino.h>
#include <AsyncTCP.h>
#include <DNSServer.h>
#include <ESPAsyncWebServer.h>
#include <time.h>

class ServerManager_ {
private:
    AsyncWebServer* ws;
    ServerManager_() = default;
    unsigned long lastTimeSync = 0;

    IPAddress startWifi(bool allowAPMode);
    void setupWebServer(IPAddress ip);
    void addEmbeddedFileRoutes();
    IPAddress setAPmode(String ssid, String psk);
    void saveConfigHandler();
    bool initTimeIfNeeded();
    void keepWifiConnected();
    unsigned long wifiLostMs = 0;
    unsigned long wifiRetryMs = 0;
    void roamIfWeak();
    unsigned long roamCheckMs = 0;
    bool roamScanning = false;
    void setTimezone();
    String getHostname();
    bool isWebAuthEnabled() const;
    bool isRequestAuthenticated(AsyncWebServerRequest* request) const;
    String generateAuthToken();
    String webAuthToken;
    unsigned long webAuthTokenIssuedMs = 0;
    unsigned long wifiScanStartedMs = 0;

    void handleFacesGet(AsyncWebServerRequest* request);
    bool ensureDisplayControlAvailable(AsyncWebServerRequest* request);
    void handleFacePost(AsyncWebServerRequest* request, JsonVariant& json);
    void handleFaceNextPost(AsyncWebServerRequest* request);
    void handleFacePrevPost(AsyncWebServerRequest* request);
    void handleBrightnessNextPost(AsyncWebServerRequest* request);
    void handleBrightnessPrevPost(AsyncWebServerRequest* request);
    void handleBrightnessGet(AsyncWebServerRequest* request);
    void handleBrightnessPost(AsyncWebServerRequest* request, JsonVariant& json);
    // Status heartbeat: POST a small JSON status to the configured URL on a schedule.
    void tickAutoUpdate();
    void tickHeartbeat();
    // Pull-based self-update from the fork release manifest.
    enum class OtaPullState : uint8_t { IDLE, DOWNLOADING, VERIFYING, DONE, ERROR };
    OtaPullState otaPullState = OtaPullState::IDLE;
    int otaPullProgress = 0;
    String otaPullError;
    String otaPullUrl;
    String otaPullSha256;
    bool otaAutoBootCheckDone = false;
    unsigned long otaAutoBootMs = 0;
    int otaAutoLastCheckYday = -1;
    bool fetchUpdateManifest(String& body, String& error);
    bool startOtaPull(const String& url, const String& sha256, String& error);
    static void otaPullTask(void* param);
    void handleUpdateCheck(AsyncWebServerRequest* request);
    void handleUpdateApply(AsyncWebServerRequest* request);
    void handleUpdatePullStatus(AsyncWebServerRequest* request);
    void sendHeartbeatNow(const String& url);
    static void heartbeatTask(void* param);
    unsigned long healthcheckLastMs = 0;
    bool healthcheckBootSent = false;

public:
    static ServerManager_& getInstance();
    void setup();
    void tick();
    void stop();
    bool isConnected;
    bool isInAPMode;
    IPAddress myIP;
    DNSServer dnsServer;
    unsigned long getUtcEpoch();
    tm getTimezonedTime();
    bool tryGetTimezonedTime(tm& timeinfo);
    AsyncWebHandler addHandler(AsyncWebHandler* handler);
    bool enforceAuthentication(AsyncWebServerRequest* request);
    // Whether the request may change settings: no web password, or a valid login. Unlike
    // enforceAuthentication() it sends no answer, for handlers that answer later.
    bool isAuthorized(AsyncWebServerRequest* request) const;
    int failedAttempts = 0;
    void reconnectWifi();
};

extern ServerManager_& ServerManager;

#endif
