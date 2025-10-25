#include <WiFi.h>
#include "time.h"
#include "Adafruit_MQTT.h"
#include "Adafruit_MQTT_Client.h"

// ====== WiFi ======
#define WIFI_SSID "Wokwi-GUEST"
#define WIFI_PASS ""

// ====== Adafruit IO ======
#define IO_SERVER      "io.adafruit.com"
#define IO_SERVERPORT  1883
#define IO_USERNAME    "YOUR_USENAME"
#define IO_KEY         "YOUR_KEY"

// ====== Feed names (viết thường) ======
#define FEED_RELAY       IO_USERNAME "/feeds/relay"
#define FEED_STATE       IO_USERNAME "/feeds/relay-state"
#define FEED_LOG         IO_USERNAME "/feeds/log"
#define FEED_ON_TIME     IO_USERNAME "/feeds/relay-on-time"
#define FEED_OFF_TIME    IO_USERNAME "/feeds/relay-off-time"
#define FEED_MODE        IO_USERNAME "/feeds/relay-mode"

WiFiClient client;
Adafruit_MQTT_Client mqtt(&client, IO_SERVER, IO_SERVERPORT, IO_USERNAME, IO_KEY);

// Sub/Pub
Adafruit_MQTT_Subscribe subRelay(&mqtt, FEED_RELAY);
Adafruit_MQTT_Subscribe subOnTime(&mqtt, FEED_ON_TIME);
Adafruit_MQTT_Subscribe subOffTime(&mqtt, FEED_OFF_TIME);
Adafruit_MQTT_Subscribe subMode(&mqtt, FEED_MODE);

Adafruit_MQTT_Publish   pubState(&mqtt, FEED_STATE);
Adafruit_MQTT_Publish   pubLog(&mqtt,   FEED_LOG);
Adafruit_MQTT_Publish   pubMode(&mqtt,  FEED_MODE);   // echo mode về dashboard

// Relay
const int RELAY_PIN = 26;
bool relayState = false;

// NTP / VN
const char* ntpServer = "pool.ntp.org";
const long  gmtOffset_sec = 7 * 3600;
const int   daylightOffset_sec = 0;

// Lịch mốc giờ (độc lập hằng ngày)
int onHour = 7,  onMin = 0;    // 07:00 -> bật
int offHour= 22, offMin = 30;  // 22:30 -> tắt

// Chế độ
bool autoMode = false;
bool waitNextMinuteAfterAuto = true; // đợi sang phút mới khi vừa chuyển AUTO (mượt hơn)

// Giữ kết nối
unsigned long lastPing = 0;

// AUTO chỉ check khi đổi phút
int lastCheckedMinute = -1;

// Debounce lệnh tay sau khi đổi mode
unsigned long suppressManualUntil = 0;
const unsigned long MODE_SWITCH_GUARD_MS = 1500; // 1.5s

// Chống bắn lặp trong cùng phút
int lastOnFireDay  = -1, lastOnFireMinute  = -1;
int lastOffFireDay = -1, lastOffFireMinute = -1;

// ---------- Helper ----------
void logLine(const String &s) {
  Serial.println(s);
  pubLog.publish(s.c_str());
}

void publishStateIfChanged(bool desired, const char* src = nullptr) {
  if (desired != relayState) {
    relayState = desired;
    digitalWrite(RELAY_PIN, desired ? HIGH : LOW);
    pubState.publish(desired ? "1" : "0");
    if (src) logLine(String(desired ? "Relay=ON" : "Relay=OFF") + " SRC=" + src);
    else     logLine(desired ? "Relay=ON" : "Relay=OFF");
  }
}

void setRelay(bool on, const char* src = nullptr) {
  publishStateIfChanged(on, src);
}

// parse "HH:MM", "HH-MM", "HH.MM", hoặc "HMM"/"HHMM"
bool parseHHMM(const String &inp, int &h, int &m) {
  String s = inp; s.trim();
  int sep = s.indexOf(':'); if (sep < 0) sep = s.indexOf('-'); if (sep < 0) sep = s.indexOf('.');
  if (sep > 0) {
    String sh = s.substring(0, sep), sm = s.substring(sep + 1);
    sh.trim(); sm.trim();
    int hh = sh.toInt(), mm = sm.toInt();
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
    h = hh; m = mm; return true;
  }
  for (int i = 0; i < (int)s.length(); i++) if (!isDigit(s[i])) return false;
  if (s.length() == 3) { // HMM
    int hh = s.substring(0,1).toInt();
    int mm = s.substring(1).toInt();
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
    h = hh; m = mm; return true;
  } else if (s.length() == 4) { // HHMM
    int hh = s.substring(0,2).toInt();
    int mm = s.substring(2).toInt();
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
    h = hh; m = mm; return true;
  }
  return false;
}

void printSchedule() {
  char buf[64];
  snprintf(buf, sizeof(buf), "ON at %02d:%02d | OFF at %02d:%02d (daily)", onHour, onMin, offHour, offMin);
  logLine(String(buf));
}

void printMode() {
  logLine(String("Mode=") + (autoMode ? "AUTO" : "MANUAL"));
}

void connectWiFi() {
  Serial.print("Connecting WiFi");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 60) {
    delay(300); Serial.print(".");
    tries++;
  }
  if (WiFi.status() == WL_CONNECTED) Serial.println("\nWiFi connected");
  else                               Serial.println("\nWiFi connect timeout (will retry in loop)");
}

void connectMQTT() {
  int8_t ret;
  Serial.print("Connecting MQTT");
  while ((ret = mqtt.connect()) != 0) {
    Serial.printf("\nMQTT connect failed: %s\n", mqtt.connectErrorString(ret));
    mqtt.disconnect();
    delay(2000);
    Serial.print("Retrying MQTT...");
  }
  Serial.println("\nMQTT connected!");

  mqtt.subscribe(&subRelay);
  mqtt.subscribe(&subOnTime);
  mqtt.subscribe(&subOffTime);
  mqtt.subscribe(&subMode);

  // Báo trạng thái hiện tại
  pubState.publish(relayState ? "1" : "0");
  printMode();
  printSchedule();
  pubMode.publish(autoMode ? "auto" : "manual"); // echo để dashboard sync
}

void ensureTimeSynced() {
  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
  struct tm timeinfo;
  int tries = 0;
  while (!getLocalTime(&timeinfo) && tries < 20) { delay(100); tries++; }
  if (tries >= 20) logLine("NTP not ready yet (will keep trying in AUTO)");
  else {
    char buf[48];
    strftime(buf, sizeof(buf), "Time synced: %H:%M:%S %d/%m/%Y", &timeinfo);
    logLine(String(buf));
  }
}

// ======= TRIGGER ĐỘC LẬP: tới giờ thì bật/tắt =======
void checkAndFireDailyTriggers(const char* reasonPrefix = "AUTO") {
  struct tm t;
  if (!getLocalTime(&t)) {
    logLine("Time not set yet");
    return;
  }
  int curH = t.tm_hour, curM = t.tm_min;
  int day  = t.tm_yday; // 0..365

  bool isOnMoment  = (curH == onHour  && curM == onMin);
  bool isOffMoment = (curH == offHour && curM == offMin);

  if (isOnMoment && !(lastOnFireDay == day && lastOnFireMinute == curM)) {
    // Nếu trùng cả ON & OFF cùng phút, ưu tiên OFF để tránh bật rồi tắt liền.
    if (!isOffMoment) {
      lastOnFireDay = day; lastOnFireMinute = curM;
      String tag = String(reasonPrefix) + "(ON-TIME)";
      publishStateIfChanged(true, tag.c_str());
    }
  }

  if (isOffMoment && !(lastOffFireDay == day && lastOffFireMinute == curM)) {
    lastOffFireDay = day; lastOffFireMinute = curM;
    String tag = String(reasonPrefix) + "(OFF-TIME)";
    publishStateIfChanged(false, tag.c_str());
  }
}

// ---------- Arduino ----------
void setup() {
  Serial.begin(115200);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW);
  relayState = false;

  connectWiFi();
  ensureTimeSynced();
  if (WiFi.status() == WL_CONNECTED) connectMQTT();
}

void loop() {
  // Giữ kết nối
  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  if (!mqtt.connected() && WiFi.status() == WL_CONNECTED) connectMQTT();

  mqtt.processPackets(10);

  // Ping giữ kết nối
  if (millis() - lastPing > 5000) {
    if (!mqtt.ping()) mqtt.disconnect();
    lastPing = millis();
  }

  // Nhận lệnh từ feed
  Adafruit_MQTT_Subscribe *sub;
  while ((sub = mqtt.readSubscription(10))) {
    if (sub->lastread == nullptr) continue;
    String v = (char*)sub->lastread;
    v.trim();

    if (sub == &subMode) {
      String low = v; low.toLowerCase();
      bool newAuto = (low == "auto" || low == "1" || low == "on");
      bool changed = (newAuto != autoMode);

      // Cho phép refresh: gửi "auto" lặp vẫn xử lý (kiểm tra ngay 2 mốc)
      if (!changed && autoMode && (low == "auto" || low == "1" || low == "on")) {
        checkAndFireDailyTriggers("AUTO(REFRESH)");
      }

      autoMode = newAuto;
      printMode();

      // Debounce lệnh tay sau khi đổi mode
      suppressManualUntil = millis() + MODE_SWITCH_GUARD_MS;

      if (changed) pubMode.publish(autoMode ? "auto" : "manual");

      // Chuyển sang AUTO → chờ sang phút mới cho mượt
      if (changed && autoMode) {
        waitNextMinuteAfterAuto = true;
        logLine("Switched to AUTO — will fire at next minute boundary.");
      }

    } else if (sub == &subOnTime) {
      int h, m;
      if (parseHHMM(v, h, m)) {
        onHour = h; onMin = m; printSchedule();
        if (autoMode) checkAndFireDailyTriggers("AUTO(NOW-ON-TIME)");
      } else {
        logLine(String("Invalid ON time: ") + v + " (use HH:MM, HHMM, or HMM)");
      }

    } else if (sub == &subOffTime) {
      int h, m;
      if (parseHHMM(v, h, m)) {
        offHour = h; offMin = m; printSchedule();
        if (autoMode) checkAndFireDailyTriggers("AUTO(NOW-OFF-TIME)");
      } else {
        logLine(String("Invalid OFF time: ") + v + " (use HH:MM, HHMM, or HMM)");
      }

    } else if (sub == &subRelay) {
      if (millis() < suppressManualUntil) {
        logLine("Guard: ignore relay cmd right after MODE change");
        continue;
      }
      if (!autoMode) {
        if (v == "1" || v.equalsIgnoreCase("ON")) setRelay(true,  "MANUAL");
        else if (v == "0" || v.equalsIgnoreCase("OFF")) setRelay(false, "MANUAL");
        else logLine(String("Invalid relay cmd: ") + v + " (use 1/0)");
      } else {
        logLine("Ignored manual cmd because MODE=AUTO");
      }
    }
  }

  // ===== AUTO: chạy khi đổi phút =====
  if (autoMode) {
    struct tm timeinfo;
    if (getLocalTime(&timeinfo)) {
      int nowMin = timeinfo.tm_min;

      // Chờ qua ranh giới phút lần đầu sau khi chuyển AUTO
      static int firstMinute = -1;
      if (waitNextMinuteAfterAuto) {
        if (firstMinute == -1) firstMinute = nowMin;
        else if (nowMin != firstMinute) {
          waitNextMinuteAfterAuto = false;
          firstMinute = -1;
          checkAndFireDailyTriggers("AUTO(FIRST-MINUTE)");
          lastCheckedMinute = nowMin;
        }
      } else if (nowMin != lastCheckedMinute) {
        lastCheckedMinute = nowMin;
        checkAndFireDailyTriggers("AUTO");
      }
    } else {
      static unsigned long lastTry = 0;
      if (millis() - lastTry > 3000) { ensureTimeSynced(); lastTry = millis(); }
    }
  }
}
