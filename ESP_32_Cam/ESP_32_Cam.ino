#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ESP32QRCodeReader.h>

// ======================================================
// WIFI
// ======================================================

const char* WIFI_SSID = "NAQ";
const char* WIFI_PASS = "12356789";

// ======================================================
// SERVER
// ======================================================

// Không thêm dấu "/" ở cuối.
const char* SERVER_BASE_URL = "https://api.quocnguyeniuh.io.vn";

// Phải giống ESP32_CAM_KEY trong file .env của server.
const char* ESP32_CAM_KEY = "SMARTDOOR_CAM_SECRET_2026";
const char* DEVICE_ID = "ESP32_CAM_01";

String makeUrl(const char* path) {
  String base = String(SERVER_BASE_URL);
  while (base.endsWith("/")) {
    base.remove(base.length() - 1);
  }
  return base + path;
}

// ======================================================
// QR DỰ PHÒNG KHI MẤT LIÊN LẠC SERVER
// ======================================================

const char* OFFLINE_QR_TOKEN = "SMARTDOOR-OFFLINE-2026";
const unsigned long OFFLINE_AFTER_MS = 30000;

/*
  UART sang ESP32 DevKit:
    ESP32-CAM GPIO14 (TX) -> DevKit GPIO16 (RX2)
    ESP32-CAM GND         -> DevKit GND
*/
#define OFFLINE_TX_PIN 14

// ======================================================
// QR READER
// ======================================================

ESP32QRCodeReader reader(CAMERA_MODEL_AI_THINKER);

const unsigned long SCAN_INTERVAL_MS = 300;
const unsigned long SAME_QR_COOLDOWN_MS = 10000;
const unsigned long WIFI_RETRY_INTERVAL_MS = 10000;
const unsigned long HTTP_CONNECT_TIMEOUT_MS = 5000;
const unsigned long HTTP_TIMEOUT_MS = 10000;

String lastSuccessfulToken = "";
unsigned long lastSuccessfulTokenTime = 0;
unsigned long lastScanTime = 0;
unsigned long lastWiFiRetryTime = 0;
unsigned long lastServerOkTime = 0;

// ======================================================
// WIFI
// ======================================================

void beginWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  Serial.print("Dang ket noi WiFi: ");
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false, false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  lastWiFiRetryTime = millis();
}

void updateWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  if (millis() - lastWiFiRetryTime >= WIFI_RETRY_INTERVAL_MS) {
    beginWiFi();
  }
}

// ======================================================
// KHỞI TẠO QR CAMERA
// ======================================================

bool startQrMode() {
  QRCodeReaderSetupErr setupErr = reader.setup();

  if (setupErr != SETUP_OK) {
    Serial.print("Loi setup camera QR: ");
    Serial.println(setupErr);
    return false;
  }

  reader.beginOnCore(1);
  lastScanTime = millis();

  Serial.println("QRCode Reader Ready - QR SCAN ONLY");
  return true;
}

// ======================================================
// KIỂM TRA TRẠNG THÁI QR
// ======================================================

bool isRecentlySentToken(const String& token) {
  return (
    token == lastSuccessfulToken &&
    millis() - lastSuccessfulTokenTime < SAME_QR_COOLDOWN_MS
  );
}

bool isServerOffline() {
  // Mất WiFi hoặc đã quá lâu không nhận được phản hồi thành công từ server.
  return (
    WiFi.status() != WL_CONNECTED ||
    (lastServerOkTime > 0 &&
     millis() - lastServerOkTime > OFFLINE_AFTER_MS)
  );
}

void handleOfflineToken(const String& token) {
  if (token != OFFLINE_QR_TOKEN) {
    Serial.println("Offline: QR khong phai ma du phong, bo qua");
    return;
  }

  if (isRecentlySentToken(token)) {
    Serial.println("Offline: ma vua dung, tam bo qua");
    return;
  }

  Serial.println("Offline: MA DU PHONG HOP LE -> gui lenh mo cua sang DevKit");
  Serial1.println("$OFFOPEN");

  lastSuccessfulToken = token;
  lastSuccessfulTokenTime = millis();
}

// ======================================================
// GỬI QR TOKEN LÊN SERVER
// ======================================================

bool sendTokenToServer(const String& token) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi chua ket noi, khong gui QR");
    return false;
  }

  WiFiClientSecure secureClient;
  HTTPClient http;

  // Demo: bỏ xác minh chứng chỉ HTTPS.
  secureClient.setInsecure();

  String url = makeUrl("/qr/verify");

  Serial.print("POST: ");
  Serial.println(url);

  if (!http.begin(secureClient, url)) {
    Serial.println("Khong khoi tao duoc HTTPS");
    return false;
  }

  http.setConnectTimeout(HTTP_CONNECT_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);

  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
  http.addHeader("X-Device-Key", ESP32_CAM_KEY);

  StaticJsonDocument<256> requestDoc;
  requestDoc["token"] = token;
  requestDoc["device_id"] = DEVICE_ID;

  String requestBody;
  serializeJson(requestDoc, requestBody);

  Serial.print("Body: ");
  Serial.println(requestBody);

  int httpCode = http.POST(requestBody);

  Serial.print("HTTP Code: ");
  Serial.println(httpCode);

  if (httpCode <= 0) {
    Serial.print("Loi HTTP: ");
    Serial.println(http.errorToString(httpCode));
    http.end();
    return false;
  }

  String response = http.getString();

  Serial.print("Server Response: ");
  Serial.println(response);

  bool requestAccepted = (httpCode >= 200 && httpCode < 300);

  if (requestAccepted) {
    // Ghi nhận server còn phản hồi, kể cả QR bị từ chối.
    lastServerOkTime = millis();
  }

  StaticJsonDocument<512> responseDoc;
  DeserializationError error = deserializeJson(responseDoc, response);

  if (error) {
    Serial.print("Loi JSON response: ");
    Serial.println(error.c_str());
  } else {
    bool success = responseDoc["success"] | false;
    String message = responseDoc["message"] | "Khong co thong bao";
    String command = responseDoc["command"] | "DENY";

    Serial.print("Success: ");
    Serial.println(success ? "true" : "false");

    Serial.print("Message: ");
    Serial.println(message);

    Serial.print("Command: ");
    Serial.println(command);
  }

  http.end();
  return requestAccepted;
}

// ======================================================
// QUÉT VÀ XỬ LÝ QR
// ======================================================

void qrScanTick() {
  unsigned long now = millis();

  if (now - lastScanTime < SCAN_INTERVAL_MS) {
    delay(5);
    return;
  }

  lastScanTime = now;

  QRCodeData qrCodeData;

  // Chờ tối đa 100 ms để không làm treo vòng lặp quá lâu.
  if (!reader.receiveQrCode(&qrCodeData, 100)) {
    delay(5);
    return;
  }

  if (!qrCodeData.valid) {
    Serial.println("Phat hien QR nhung du lieu khong hop le");
    return;
  }

  String token = String((const char*)qrCodeData.payload);
  token.trim();

  if (token.length() == 0) {
    Serial.println("QR rong");
    return;
  }

  if (token.length() > 255) {
    Serial.println("QR token qua dai");
    return;
  }

  Serial.println();
  Serial.println("------------------------------");
  Serial.print("QR Token: ");
  Serial.println(token);

  // Nếu server mất liên lạc, chỉ chấp nhận QR dự phòng.
  if (isServerOffline()) {
    handleOfflineToken(token);
    Serial.println("------------------------------");
    return;
  }

  if (isRecentlySentToken(token)) {
    Serial.println("QR vua duoc xu ly, tam bo qua");
    Serial.println("------------------------------");
    return;
  }

  bool sent = sendTokenToServer(token);

  if (sent) {
    lastSuccessfulToken = token;
    lastSuccessfulTokenTime = millis();
    Serial.println("Server da tiep nhan request QR");
  } else {
    // Không lưu token khi lỗi mạng để lần quét sau có thể gửi lại.
    Serial.println("Gui QR that bai, se cho phep thu lai");
  }

  Serial.println("------------------------------");
}

// ======================================================
// SETUP / LOOP
// ======================================================

void setup() {
  Serial.begin(115200);
  delay(1000);

  // UART1 chỉ dùng TX GPIO14 để gửi lệnh mở cửa offline sang DevKit.
  Serial1.begin(9600, SERIAL_8N1, -1, OFFLINE_TX_PIN);

  Serial.println();
  Serial.println("==============================");
  Serial.println("ESP32-CAM: QR SCANNER ONLY");
  Serial.println("Camera surveillance: DISABLED");
  Serial.println("==============================");

  beginWiFi();

  unsigned long wifiWaitStart = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - wifiWaitStart < 10000
  ) {
    delay(300);
    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("WiFi connected");
    Serial.print("ESP32-CAM IP: ");
    Serial.println(WiFi.localIP());
    Serial.print("RSSI: ");
    Serial.println(WiFi.RSSI());

    // Cho phép thiết bị thử gửi QR lên server ngay sau khi khởi động.
    // Nếu server không phản hồi, cơ chế offline sẽ kích hoạt sau 30 giây.
    lastServerOkTime = millis();
  } else {
    Serial.println("WiFi chua ket noi, se thu lai trong loop");
  }

  if (!startQrMode()) {
    Serial.println("Camera QR loi, khoi dong lai sau 5 giay...");
    delay(5000);
    ESP.restart();
  }
}

void loop() {
  updateWiFi();
  qrScanTick();
}
