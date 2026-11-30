// ================= UART2 RECEIVER + OLED + WIFI + SPREADSHEET LOGGING =================
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_task_wdt.h>

// ================= WIFI CONFIG =================
const char* ssid = "DPhone";
const char* password = "12345678";
const char* scriptURL = "https://script.google.com/macros/s/AKfycbyU1M2sU_9DnGU3o2FY5jMvl5DK1ZMy7NqgRv9iOBJZJeY12tylTrnuCzskVUp1Y0OLrA/exec";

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
#define WIFI_RESTART_AFTER   60000UL    // full WiFi restart after 60 s down
#define DUPLICATE_WINDOW     4000UL     // ignore repeated copies within 4 s (normal mode sends 3 copies 1.5 s apart)
#define RETRY_BACKOFF        5000UL     // wait 5 s before retrying a failed log
#define MAX_LOG_ATTEMPTS     3          // drop a message after 3 failed attempts
#define NO_CONTACT_REBOOT    900000UL   // reboot after 15 min without a successful HTTP call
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
void maintainWiFi();
void readUART();
void handleLine();
bool queuePush(const char* msg);
void queuePop();
int httpGet(const String& url);
void processQueue();
void sendHeartbeat();
String urlEncode(const char* str);
void updateDisplay();

// ================= SETUP =================
void setup() {
  Serial.begin(9600);
  delay(500);

  setupWatchdog();

  // UART2 with larger RX buffer so data is not lost during HTTP calls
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

  // WiFi
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 15000) {
    delay(500);
    Serial.print(".");
    esp_task_wdt_reset();
  }

  display.clearDisplay();
  display.setCursor(0, 0);
  if (WiFi.status() == WL_CONNECTED) {
    display.println("WiFi Connected");
    display.setCursor(0, 16);
    display.println(WiFi.localIP());
    Serial.println("\nWiFi Connected");
    Serial.println(WiFi.localIP());
  } else {
    display.println("WiFi Failed");
    Serial.println("\nWiFi Connection Failed");
    wifiDownSince = millis();
  }
  display.display();
  delay(2000);

  lastMessageTime = millis();
  lastHeartbeatAttempt = millis();
  lastSuccessfulContact = millis();
  lastDisplayUpdate = millis();
  lastWifiCheck = millis();
}

// ================= LOOP =================
void loop() {
  esp_task_wdt_reset();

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
  if (millis() - lastSuccessfulContact >= NO_CONTACT_REBOOT) {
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

// ================= WIFI MAINTENANCE =================
void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiDownSince = 0;
    return;
  }

  if (millis() - lastWifiCheck < WIFI_CHECK_INTERVAL) {
    return;
  }
  lastWifiCheck = millis();

  if (wifiDownSince == 0) {
    wifiDownSince = millis();
  }

  if (millis() - wifiDownSince >= WIFI_RESTART_AFTER) {
    Serial.println("[WIFI] Full restart");
    WiFi.disconnect(true);
    delay(200);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(ssid, password);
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
  display.print(WiFi.status() == WL_CONNECTED ? "OK" : "--");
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

  // ===== LINE 3: SHEET STATUS + AGE =====
  display.setCursor(0, 24);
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

  display.display();
}
