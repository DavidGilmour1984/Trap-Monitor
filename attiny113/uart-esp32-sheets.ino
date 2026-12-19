// ================= UART2 RECEIVER + OLED + WIFI + SPREADSHEET LOGGING =================
//
// WIFI SETUP
// ----------
// Up to MAX_NETWORKS Wi-Fi networks are saved in flash and survive reboots.
// At start-up (and whenever Wi-Fi has been down for 60 s) the ESP32 scans and
// joins the strongest saved network it can see, so it moves between places
// on its own.
//
// If none of the saved networks can be joined, it opens an access point:
//     Trap Wifi Setup   (no password)
// Join it on your phone. The setup page should pop up by itself; if not,
// open http://192.168.4.1 in a browser. Pick or type the Wi-Fi name, enter
// the password, and press Save. The page also lists saved networks so you
// can delete old ones.
//
// While the setup hotspot is open, the ESP32 keeps receiving trap messages
// and keeps them queued. If nobody is connected to the hotspot it retries the
// saved networks every 60 s, and closes the hotspot once one connects.
//
// When connected to Wi-Fi, the same page is available at the IP address
// shown on the OLED at boot, so networks can be added or removed any time.
//
// Hidden networks (ones that don't broadcast their name) are not supported.
// =====================================================================================

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <esp_task_wdt.h>

// ================= WIFI CONFIG =================
// Added to the saved list on first boot only (when nothing is saved yet).
// Set DEFAULT_SSID to "" to start with an empty list.
const char* DEFAULT_SSID = "DPhone";
const char* DEFAULT_PASS = "12345678";

const char* scriptURL = "https://script.google.com/macros/s/AKfycbzxSi_oOYHXwZlPhzjjgjvwTatvlG53rUE-5QQ0__Z4xyO-CbRaBcGR7TTLc4EcLJDGNQ/exec";

#define AP_SSID              "Trap Wifi Setup"
#define MAX_NETWORKS         5
#define MAX_SCAN_RESULTS     15
#define CONNECT_TIMEOUT      12000UL    // per network attempt
#define PORTAL_RETRY_INTERVAL 60000UL   // retry saved networks while hotspot is open and nobody is on it

// ================= OLED =================
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 32
#define OLED_RESET -1
#define OLED_ADDR 0x3C
#define I2C_SDA 21
#define I2C_SCL 22
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// ================= UART =================
#define UART2_TX 17
#define UART2_RX 16
#define BAUD 9600

// ================= TIMINGS =================
#define DISPLAY_INTERVAL     1000UL     // 1 s display update
#define HEARTBEAT_INTERVAL   300000UL   // 5 min heartbeat, only when no data has been logged
#define WIFI_CHECK_INTERVAL  10000UL    // check WiFi every 10 s
#define WIFI_RESTART_AFTER   60000UL    // rescan saved networks after 60 s down
#define DUPLICATE_WINDOW     8000UL     // ignore repeat copies within 8 s (trap sends 4 copies over 6 s; start-up messages are 10 s apart)
#define RETRY_BACKOFF        5000UL     // wait 5 s before retrying a failed log
#define MAX_LOG_ATTEMPTS     3          // drop a message after 3 failed attempts
#define NO_CONTACT_REBOOT    900000UL   // reboot after 15 min without a successful HTTP call (not while hotspot is open)
#define HTTP_CONNECT_TIMEOUT 5000       // ms
#define HTTP_READ_TIMEOUT    8000       // ms
#define TLS_HANDSHAKE_S      15         // s
#define WDT_TIMEOUT_S        60         // hardware task watchdog

// ================= QUEUE =================
#define QUEUE_SIZE 8
#define MSG_MAX    32

char msgQueue[QUEUE_SIZE][MSG_MAX];
uint8_t qHead = 0;
uint8_t qTail = 0;
uint8_t qCount = 0;
uint8_t headAttempts = 0;

// ================= SAVED NETWORKS =================
struct WifiCred {
  char ssid[33];
  char pass[65];
};

WifiCred nets[MAX_NETWORKS];
uint8_t netCount = 0;
Preferences prefs;

// ================= SCAN RESULTS =================
String scanSsid[MAX_SCAN_RESULTS];
int scanRssi[MAX_SCAN_RESULTS];
bool scanOpen[MAX_SCAN_RESULTS];
int scanCount = 0;

// ================= SETUP PORTAL =================
WebServer server(80);
DNSServer dnsServer;
bool portalActive = false;
bool pendingConnect = false;
unsigned long pendingConnectAt = 0;
unsigned long lastPortalRetry = 0;

// ================= VARIABLES =================
char lineBuf[MSG_MAX];
uint8_t lineLen = 0;
bool lineOverflow = false;

char lastMessage[MSG_MAX] = "";
unsigned long lastMessageTime = 0;
unsigned long lastDisplayUpdate = 0;
unsigned long lastHeartbeatAttempt = 0;
unsigned long lastSuccessfulContact = 0;
unsigned long lastLogAttempt = 0;
unsigned long lastWifiCheck = 0;
unsigned long wifiDownSince = 0;
uint32_t totalMessages = 0;
uint32_t duplicateMessages = 0;
uint32_t droppedMessages = 0;
int lastHttpCode = 0;
bool httpInProgress = false;

// ================= FORWARD DECLARATIONS =================
void setupWatchdog();
void loadNetworks();
void saveNetworks();
void addNetwork(const String& ssid, const String& pass);
void removeNetwork(uint8_t idx);
void scanForNetworks();
bool tryConnect(uint8_t idx);
bool connectToKnown();
void startPortal();
void stopPortal();
void setupWebServer();
void maintainWiFi();
void readUART();
void handleLine();
bool queuePush(const char* msg);
void queuePop();
int httpGet(const String& url);
void processQueue();
void sendHeartbeat();
String urlEncode(const char* str);
String htmlEscape(const String& s);
void updateDisplay();

// ================= SETUP =================
void setup() {
  Serial.begin(9600);
  delay(500);

  setupWatchdog();

  // UART2 with larger RX buffer so data is not lost during HTTP calls / WiFi scans
  Serial2.setRxBufferSize(1024);
  Serial2.begin(BAUD, SERIAL_8N1, UART2_RX, UART2_TX);

  // OLED
  Wire.begin(I2C_SDA, I2C_SCL);
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("SSD1306 allocation failed");
    while (1) {
      delay(1000);
    }
  }

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println("Connecting WiFi...");
  display.display();

  // Saved networks
  loadNetworks();
  if (netCount == 0 && DEFAULT_SSID[0] != '\0') {
    addNetwork(DEFAULT_SSID, DEFAULT_PASS);
  }
  Serial.printf("[WIFI] %u saved network(s)\n", netCount);

  // WiFi
  WiFi.persistent(false);      // we store networks ourselves
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);

  bool connected = connectToKnown();

  setupWebServer();

  display.clearDisplay();
  display.setCursor(0, 0);
  if (connected) {
    display.print("WiFi: ");
    display.println(WiFi.SSID());
    display.setCursor(0, 16);
    display.println(WiFi.localIP());
    Serial.println("\nWiFi Connected");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\nWiFi Connection Failed");
    startPortal();
    display.println("Join WiFi:");
    display.setCursor(0, 12);
    display.println(AP_SSID);
    display.setCursor(0, 24);
    display.println("then 192.168.4.1");
    wifiDownSince = millis();
  }
  display.display();
  delay(3000);

  lastMessageTime = millis();
  lastHeartbeatAttempt = millis();
  lastSuccessfulContact = millis();
  lastDisplayUpdate = millis();
  lastWifiCheck = millis();
}

// ================= LOOP =================
void loop() {
  esp_task_wdt_reset();

  if (portalActive) {
    dnsServer.processNextRequest();
  }
  server.handleClient();

  maintainWiFi();

  readUART();

  processQueue();

  // ================= HEARTBEAT (ONLY WHEN IDLE) =================
  if (qCount == 0 &&
      WiFi.status() == WL_CONNECTED &&
      millis() - lastSuccessfulContact >= HEARTBEAT_INTERVAL &&
      millis() - lastHeartbeatAttempt >= HEARTBEAT_INTERVAL) {
    lastHeartbeatAttempt = millis();
    sendHeartbeat();
  }

  // ================= SELF-RECOVERY =================
  // Not while the setup hotspot is open, or it would reboot while you are using it
  if (!portalActive && millis() - lastSuccessfulContact >= NO_CONTACT_REBOOT) {
    Serial.println("[SYS] No successful contact for 15 min, restarting");
    delay(200);
    ESP.restart();
  }

  // ================= UPDATE DISPLAY =================
  if (millis() - lastDisplayUpdate >= DISPLAY_INTERVAL) {
    lastDisplayUpdate = millis();
    updateDisplay();
  }

  delay(5);
}

// ================= TASK WATCHDOG =================
void setupWatchdog() {
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_task_wdt_config_t wdtConfig = {
    .timeout_ms = WDT_TIMEOUT_S * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  if (esp_task_wdt_reconfigure(&wdtConfig) != ESP_OK) {
    esp_task_wdt_init(&wdtConfig);
  }
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
  esp_task_wdt_add(NULL);
}

// ================= SAVED NETWORKS (FLASH) =================
void loadNetworks() {
  prefs.begin("wifi", true);
  netCount = prefs.getUChar("n", 0);
  if (netCount > MAX_NETWORKS) netCount = MAX_NETWORKS;
  for (uint8_t i = 0; i < netCount; i++) {
    String s = prefs.getString(("s" + String(i)).c_str(), "");
    String p = prefs.getString(("p" + String(i)).c_str(), "");
    strlcpy(nets[i].ssid, s.c_str(), sizeof(nets[i].ssid));
    strlcpy(nets[i].pass, p.c_str(), sizeof(nets[i].pass));
  }
  prefs.end();
}

void saveNetworks() {
  prefs.begin("wifi", false);
  prefs.clear();
  prefs.putUChar("n", netCount);
  for (uint8_t i = 0; i < netCount; i++) {
    prefs.putString(("s" + String(i)).c_str(), nets[i].ssid);
    prefs.putString(("p" + String(i)).c_str(), nets[i].pass);
  }
  prefs.end();
}

// Newest network goes to the top. If the name already exists its password is
// updated. If the list is full, the oldest entry is removed.
void addNetwork(const String& ssid, const String& pass) {
  int existing = -1;
  for (uint8_t i = 0; i < netCount; i++) {
    if (ssid == nets[i].ssid) {
      existing = i;
      break;
    }
  }

  uint8_t shiftFrom;
  if (existing >= 0) {
    shiftFrom = existing;
  } else {
    if (netCount < MAX_NETWORKS) netCount++;
    shiftFrom = netCount - 1;
  }

  for (int i = shiftFrom; i > 0; i--) {
    nets[i] = nets[i - 1];
  }

  strlcpy(nets[0].ssid, ssid.c_str(), sizeof(nets[0].ssid));
  strlcpy(nets[0].pass, pass.c_str(), sizeof(nets[0].pass));
  saveNetworks();
  Serial.printf("[WIFI] Saved network \"%s\"\n", nets[0].ssid);
}

void removeNetwork(uint8_t idx) {
  if (idx >= netCount) return;
  Serial.printf("[WIFI] Removed network \"%s\"\n", nets[idx].ssid);
  for (uint8_t i = idx; i + 1 < netCount; i++) {
    nets[i] = nets[i + 1];
  }
  netCount--;
  saveNetworks();
}

// ================= SCAN =================
void scanForNetworks() {
  esp_task_wdt_reset();
  Serial.println("[WIFI] Scanning...");
  int n = WiFi.scanNetworks();
  esp_task_wdt_reset();

  scanCount = 0;
  for (int i = 0; i < n && scanCount < MAX_SCAN_RESULTS; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;

    // Skip duplicates (same name on several access points); keep the strongest
    bool dup = false;
    for (int j = 0; j < scanCount; j++) {
      if (scanSsid[j] == s) {
        if (WiFi.RSSI(i) > scanRssi[j]) scanRssi[j] = WiFi.RSSI(i);
        dup = true;
        break;
      }
    }
    if (dup) continue;

    scanSsid[scanCount] = s;
    scanRssi[scanCount] = WiFi.RSSI(i);
    scanOpen[scanCount] = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
    scanCount++;
  }
  WiFi.scanDelete();

  // Sort strongest first
  for (int i = 1; i < scanCount; i++) {
    for (int j = i; j > 0 && scanRssi[j] > scanRssi[j - 1]; j--) {
      String ts = scanSsid[j]; scanSsid[j] = scanSsid[j - 1]; scanSsid[j - 1] = ts;
      int tr = scanRssi[j];    scanRssi[j] = scanRssi[j - 1]; scanRssi[j - 1] = tr;
      bool to = scanOpen[j];   scanOpen[j] = scanOpen[j - 1]; scanOpen[j - 1] = to;
    }
  }

  Serial.printf("[WIFI] Found %d network(s)\n", scanCount);
}

// ================= CONNECT =================
bool tryConnect(uint8_t idx) {
  Serial.printf("[WIFI] Trying \"%s\"\n", nets[idx].ssid);

  display.clearDisplay();
  display.setCursor(0, 0);
  display.println("Trying WiFi:");
  display.setCursor(0, 12);
  display.println(nets[idx].ssid);
  display.display();

  WiFi.begin(nets[idx].ssid, nets[idx].pass);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < CONNECT_TIMEOUT) {
    delay(100);
    esp_task_wdt_reset();
    readUART();   // keep trap messages flowing into the queue
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[WIFI] Connected to \"%s\", IP %s\n",
                  nets[idx].ssid, WiFi.localIP().toString().c_str());
    return true;
  }

  WiFi.disconnect(false);
  delay(100);
  return false;
}

// Scan, then try every saved network that is in range, strongest first
bool connectToKnown() {
  if (netCount == 0) {
    Serial.println("[WIFI] No saved networks");
    return false;
  }

  WiFi.mode(portalActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.disconnect(false);
  delay(100);

  scanForNetworks();

  bool tried[MAX_NETWORKS] = { false };
  for (int s = 0; s < scanCount; s++) {
    for (uint8_t k = 0; k < netCount; k++) {
      if (!tried[k] && scanSsid[s] == nets[k].ssid) {
        tried[k] = true;
        if (tryConnect(k)) {
          WiFi.setAutoReconnect(true);
          wifiDownSince = 0;
          lastSuccessfulContact = millis();   // give it a fresh 15 min before any reboot
          return true;
        }
      }
    }
  }

  Serial.println("[WIFI] No saved network could be joined");
  return false;
}

// ================= SETUP HOTSPOT =================
void startPortal() {
  if (portalActive) return;
  Serial.println("[WIFI] Opening setup hotspot \"" AP_SSID "\"");

  // Stop the station from hopping channels in the background, which would
  // kick your phone off the hotspot
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false);

  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID);
  delay(200);

  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", WiFi.softAPIP());   // sends every web address to the setup page

  portalActive = true;
  lastPortalRetry = millis();

  if (scanCount == 0) scanForNetworks();

  Serial.print("[WIFI] Setup page at http://");
  Serial.println(WiFi.softAPIP());
}

void stopPortal() {
  if (!portalActive) return;
  Serial.println("[WIFI] Closing setup hotspot");
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  portalActive = false;
  pendingConnect = false;
  lastSuccessfulContact = millis();
}

// ================= WEB PAGES =================
String htmlEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '&':  out += "&amp;";  break;
      case '<':  out += "&lt;";   break;
      case '>':  out += "&gt;";   break;
      case '"':  out += "&quot;"; break;
      case '\'': out += "&#39;";  break;
      default:   out += c;
    }
  }
  return out;
}

String pageHeader() {
  return F("<!DOCTYPE html><html><head><meta charset='utf-8'>"
           "<meta name='viewport' content='width=device-width,initial-scale=1'>"
           "<title>Trap WiFi Setup</title><style>"
           "body{font-family:sans-serif;max-width:480px;margin:0 auto;padding:16px;background:#f4f4f4;color:#222}"
           "h2{margin-top:0}h3{margin:24px 0 8px}"
           ".card{background:#fff;border-radius:8px;padding:14px;margin-bottom:12px;box-shadow:0 1px 3px #0002}"
           "label{display:block;margin:10px 0 4px;font-weight:bold}"
           "input{width:100%;padding:10px;font-size:16px;box-sizing:border-box;border:1px solid #bbb;border-radius:6px}"
           "button,.btn{display:inline-block;padding:10px 14px;font-size:16px;border:0;border-radius:6px;background:#1a73e8;color:#fff;text-decoration:none;cursor:pointer}"
           ".full{width:100%;margin-top:14px}.del{background:#d93025;padding:6px 10px;font-size:14px}"
           ".net{display:flex;justify-content:space-between;align-items:center;padding:8px 0;border-bottom:1px solid #eee}"
           ".pick{background:none;color:#1a73e8;padding:4px 0;text-align:left}"
           ".muted{color:#777;font-size:14px}.ok{color:#188038}.bad{color:#d93025}"
           "</style></head><body>");
}

void handleRoot() {
  String page = pageHeader();
  page += F("<h2>Trap WiFi Setup</h2><div class='card'>");

  if (WiFi.status() == WL_CONNECTED) {
    page += "<span class='ok'>Connected to <b>" + htmlEscape(WiFi.SSID()) +
            "</b></span><br><span class='muted'>IP " + WiFi.localIP().toString() + "</span>";
  } else {
    page += F("<span class='bad'>Not connected to WiFi</span>");
  }
  page += F("</div>");

  // Add network form
  page += F("<h3>Add a network</h3><div class='card'><form method='POST' action='/save'>"
            "<label for='ssid'>WiFi name</label>"
            "<input id='ssid' name='ssid' maxlength='32' required autocapitalize='none' autocorrect='off'>"
            "<label for='pass'>Password</label>"
            "<input id='pass' name='pass' type='password' maxlength='64'>"
            "<label style='font-weight:normal'><input type='checkbox' style='width:auto' "
            "onclick=\"pass.type=this.checked?'text':'password'\"> Show password</label>"
            "<button class='full' type='submit'>Save and connect</button></form></div>");

  // Nearby networks
  page += F("<h3>Nearby networks</h3><div class='card'>");
  if (scanCount == 0) {
    page += F("<span class='muted'>None found yet.</span>");
  }
  for (int i = 0; i < scanCount; i++) {
    String esc = htmlEscape(scanSsid[i]);
    page += "<div class='net'><button type='button' class='pick' data-s=\"" + esc +
            "\" onclick=\"ssid.value=this.dataset.s;pass.focus()\">" + esc +
            (scanOpen[i] ? " <span class='muted'>(open)</span>" : "") +
            "</button><span class='muted'>" + String(scanRssi[i]) + " dBm</span></div>";
  }
  page += F("<p><a class='btn' href='/scan'>Scan again</a></p>"
            "<p class='muted'>Tap a name to fill it in above.</p></div>");

  // Saved networks
  page += "<h3>Saved networks (" + String(netCount) + "/" + String(MAX_NETWORKS) + ")</h3><div class='card'>";
  if (netCount == 0) {
    page += F("<span class='muted'>No networks saved.</span>");
  }
  for (uint8_t i = 0; i < netCount; i++) {
    page += "<div class='net'><span>" + htmlEscape(nets[i].ssid) + "</span>"
            "<form method='POST' action='/delete' style='margin:0'>"
            "<input type='hidden' name='i' value='" + String(i) + "'>"
            "<button class='del' type='submit'>Delete</button></form></div>";
  }
  page += F("<p class='muted'>When the list is full, adding a new network removes the oldest one.</p></div>");

  page += F("</body></html>");
  server.send(200, "text/html", page);
}

void handleSave() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");

  String error = "";
  if (ssid.length() == 0 || ssid.length() > 32) {
    error = "The WiFi name must be 1 to 32 characters.";
  } else if (pass.length() > 0 && pass.length() < 8) {
    error = "WiFi passwords are at least 8 characters. Leave it blank for an open network.";
  } else if (pass.length() > 64) {
    error = "The password is too long.";
  }

  String page = pageHeader();
  if (error.length()) {
    page += "<h2>Not saved</h2><div class='card'><span class='bad'>" + error +
            "</span></div><a class='btn' href='/'>Back</a></body></html>";
    server.send(200, "text/html", page);
    return;
  }

  addNetwork(ssid, pass);

  page += "<h2>Saved</h2><div class='card'><b>" + htmlEscape(ssid) + "</b> has been saved.";
  if (WiFi.status() != WL_CONNECTED) {
    page += F("<p>The trap receiver will now try to connect. If it works, the "
              "<b>" AP_SSID "</b> network will disappear and the screen will show <b>WiFi OK</b>.</p>"
              "<p>If <b>" AP_SSID "</b> comes back, the name or password was probably wrong. "
              "Join it again and re-enter them.</p>");
    pendingConnect = true;
    pendingConnectAt = millis();
  } else {
    page += F("<p>It will be used automatically when the receiver is in range of it.</p>");
  }
  page += F("</div><a class='btn' href='/'>Back</a></body></html>");
  server.send(200, "text/html", page);
}

void handleDelete() {
  int idx = server.arg("i").toInt();
  if (idx >= 0 && idx < netCount) {
    removeNetwork((uint8_t)idx);
  }
  server.sendHeader("Location", "/", true);
  server.send(303, "text/plain", "");
}

void handleScan() {
  scanForNetworks();
  server.sendHeader("Location", "/", true);
  server.send(303, "text/plain", "");
}

// Any other address (including the phone's "is there internet?" checks)
// goes to the setup page, which makes it pop up automatically
void handleNotFound() {
  if (portalActive) {
    server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

void setupWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/delete", HTTP_POST, handleDelete);
  server.on("/scan", HTTP_GET, handleScan);
  server.onNotFound(handleNotFound);
  server.begin();
}

// ================= WIFI MAINTENANCE =================
void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiDownSince = 0;
    if (portalActive) {
      stopPortal();
    }
    return;
  }

  // A network was just entered on the setup page: try it (after the reply page has been sent)
  if (pendingConnect && millis() - pendingConnectAt >= 2000) {
    pendingConnect = false;
    lastPortalRetry = millis();
    if (connectToKnown()) {
      stopPortal();
      return;
    }
    // Failed: make sure the hotspot is still up for another go
    WiFi.mode(WIFI_AP_STA);
    WiFi.setAutoReconnect(false);
    return;
  }

  if (millis() - lastWifiCheck < WIFI_CHECK_INTERVAL) {
    return;
  }
  lastWifiCheck = millis();

  if (wifiDownSince == 0) {
    wifiDownSince = millis();
  }

  // Hotspot open: retry saved networks now and then, but only while nobody is
  // on the hotspot (trying to connect would drop your phone)
  if (portalActive) {
    if (WiFi.softAPgetStationNum() == 0 &&
        millis() - lastPortalRetry >= PORTAL_RETRY_INTERVAL) {
      lastPortalRetry = millis();
      if (connectToKnown()) {
        stopPortal();
      } else {
        WiFi.mode(WIFI_AP_STA);
        WiFi.setAutoReconnect(false);
      }
    }
    return;
  }

  if (millis() - wifiDownSince >= WIFI_RESTART_AFTER) {
    // Down for a while: maybe we moved. Scan and join any saved network in range,
    // otherwise open the setup hotspot.
    Serial.println("[WIFI] Down for 60 s, looking for saved networks");
    if (!connectToKnown()) {
      startPortal();
    }
    wifiDownSince = millis();
  } else {
    Serial.println("[WIFI] Reconnecting...");
    WiFi.reconnect();
  }
}

// ================= RECEIVE UART =================
void readUART() {
  while (Serial2.available()) {
    char c = Serial2.read();
    Serial.write(c);

    if (c == '\n') {
      if (!lineOverflow && lineLen > 0) {
        lineBuf[lineLen] = '\0';
        handleLine();
      }
      lineLen = 0;
      lineOverflow = false;
    } else if (c == '\r') {
      // ignore
    } else if (c >= 32 && c <= 126) {
      if (lineLen < MSG_MAX - 1) {
        lineBuf[lineLen++] = c;
      } else {
        lineOverflow = true;
      }
    }
  }
}

void handleLine() {
  // Ignore the repeated retry copies sent by the trap within the window
  if (strcmp(lineBuf, lastMessage) == 0 && millis() - lastMessageTime < DUPLICATE_WINDOW) {
    duplicateMessages++;
    return;
  }

  strncpy(lastMessage, lineBuf, MSG_MAX - 1);
  lastMessage[MSG_MAX - 1] = '\0';
  lastMessageTime = millis();
  totalMessages++;

  queuePush(lineBuf);
  Serial.print("\n[RX] Queued: ");
  Serial.println(lineBuf);
}

// ================= QUEUE =================
bool queuePush(const char* msg) {
  if (qCount == QUEUE_SIZE) {
    // Drop oldest to make room for newest
    queuePop();
    droppedMessages++;
  }
  strncpy(msgQueue[qTail], msg, MSG_MAX - 1);
  msgQueue[qTail][MSG_MAX - 1] = '\0';
  qTail = (qTail + 1) % QUEUE_SIZE;
  qCount++;
  return true;
}

void queuePop() {
  if (qCount == 0) return;
  qHead = (qHead + 1) % QUEUE_SIZE;
  qCount--;
  headAttempts = 0;
}

// ================= SINGLE HTTP GET =================
int httpGet(const String& url) {
  esp_task_wdt_reset();
  httpInProgress = true;
  updateDisplay();

  WiFiClientSecure client;
  client.setInsecure();
  client.setHandshakeTimeout(TLS_HANDSHAKE_S);

  HTTPClient http;
  http.setReuse(false);
  http.setConnectTimeout(HTTP_CONNECT_TIMEOUT);
  http.setTimeout(HTTP_READ_TIMEOUT);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  int httpCode = -1;

  if (http.begin(client, url)) {
    httpCode = http.GET();
    http.end();
  } else {
    Serial.println("[HTTP] begin() failed");
  }

  client.stop();

  httpInProgress = false;
  lastHttpCode = httpCode;
  esp_task_wdt_reset();

  if (httpCode == 200) {
    lastSuccessfulContact = millis();
  } else if (httpCode < 0) {
    Serial.println("[HTTP] Error: " + HTTPClient::errorToString(httpCode));
  } else {
    Serial.println("[HTTP] Code " + String(httpCode));
  }

  return httpCode;
}

// ================= LOG DATA TO SPREADSHEET =================
void processQueue() {
  if (qCount == 0) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (headAttempts > 0 && millis() - lastLogAttempt < RETRY_BACKOFF) return;

  lastLogAttempt = millis();
  headAttempts++;

  String url = String(scriptURL) + "?type=log&data=" + urlEncode(msgQueue[qHead]);

  Serial.print("[LOG] Sending: ");
  Serial.println(msgQueue[qHead]);

  int httpCode = httpGet(url);

  if (httpCode == 200) {
    Serial.println("[LOG] HTTP 200 OK - data logged");
    queuePop();
  } else if (headAttempts >= MAX_LOG_ATTEMPTS) {
    Serial.println("[LOG] Giving up on message after retries");
    queuePop();
    droppedMessages++;
  }
}

// ================= SEND HEARTBEAT =================
void sendHeartbeat() {
  Serial.println("[HEARTBEAT] Sending");
  int httpCode = httpGet(String(scriptURL) + "?type=status");
  if (httpCode == 200) {
    Serial.println("[HEARTBEAT] HTTP 200 OK");
  }
}

// ================= URL ENCODE =================
String urlEncode(const char* str) {
  const char hex[] = "0123456789ABCDEF";
  String encoded;
  encoded.reserve(strlen(str) * 3 + 1);
  for (size_t i = 0; str[i] != '\0'; i++) {
    uint8_t c = (uint8_t)str[i];
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
        (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.' || c == '~') {
      encoded += (char)c;
    } else {
      encoded += '%';
      encoded += hex[c >> 4];
      encoded += hex[c & 0x0F];
    }
  }
  return encoded;
}

// ================= OLED UPDATE =================
void updateDisplay() {
  unsigned long secondsSinceLastMsg = (millis() - lastMessageTime) / 1000;
  unsigned long secondsSinceContact = (millis() - lastSuccessfulContact) / 1000;

  display.clearDisplay();
  display.setTextSize(1);

  // ===== LINE 1: WIFI + MESSAGE COUNT =====
  display.setCursor(0, 0);
  display.print("WiFi ");
  if (WiFi.status() == WL_CONNECTED) {
    display.print("OK");
  } else if (portalActive) {
    display.print("SETUP");
  } else {
    display.print("--");
  }
  display.setCursor(72, 0);
  display.print("Msgs ");
  display.print(totalMessages);

  // ===== LINE 2: LAST MESSAGE + AGE =====
  display.setCursor(0, 12);
  char shortMsg[11];
  strncpy(shortMsg, lastMessage[0] ? lastMessage : "----", 10);
  shortMsg[10] = '\0';
  display.print(shortMsg);
  display.setCursor(72, 12);
  display.print(secondsSinceLastMsg);
  display.print("s ago");

  // ===== LINE 3: SHEET STATUS + AGE (or setup address) =====
  display.setCursor(0, 24);
  if (portalActive) {
    display.print("Setup 192.168.4.1");
    if (qCount > 0) {
      display.print(" P");
      display.print(qCount);
    }
  } else {
    if (httpInProgress) {
      display.print("Sheet BUSY");
    } else if (qCount > 0) {
      display.print("Sheet PEND ");
      display.print(qCount);
    } else {
      display.print("Sheet OK");
    }
    display.setCursor(72, 24);
    display.print(secondsSinceContact);
    display.print("s ago");
  }

  display.display();
}
