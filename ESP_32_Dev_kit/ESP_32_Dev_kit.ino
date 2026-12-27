#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <SPI.h>
#include <MFRC522.h>
#include <Preferences.h>
#include "esp_system.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// ======================================================
// WIFI
// ======================================================

const char* WIFI_SSID = "NAQ";
const char* WIFI_PASS = "12356789";

// Công suất phát WiFi. Công suất cao -> dòng đỉnh lớn -> dễ sụt áp reset.
// Nếu vẫn reset: hạ xuống WIFI_POWER_11dBm hoặc WIFI_POWER_8_5dBm.
const wifi_power_t WIFI_TX_POWER = WIFI_POWER_15dBm;

// Chờ sau khi có WiFi rồi mới gọi HTTPS đầu tiên (để nguồn ổn định).
const unsigned long NET_START_DELAY_MS = 2000;

/*
  Tắt brownout detector (CHỈ để thử nghiệm).
  Nó không sửa được nguồn yếu, chỉ che lỗi; chip có thể treo/chạy sai.
  Hãy sửa nguồn (adapter 5V >= 2A, tụ 470-1000uF) rồi để 0.
*/
#define DISABLE_BROWNOUT_DETECTOR 0

// ======================================================
// SERVER
// ======================================================

// Không thêm "/" ở cuối.
const char* SERVER_BASE_URL =
  "https://api.quocnguyeniuh.io.vn/";

// Phải giống ESP32_DEVKIT_KEY trong .env server.
const char* ESP32_DEVKIT_KEY =
  "SMARTDOOR_DEVKIT_SECRET_2026";

const char* DEVICE_ID =
  "ESP32_DEVKIT_01";

// ======================================================
// OLED SSD1306
// ======================================================

#define OLED_SDA 21
#define OLED_SCL 22

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_ADDR 0x3C

Adafruit_SSD1306 display(
  SCREEN_WIDTH,
  SCREEN_HEIGHT,
  &Wire,
  -1
);

bool oledAvailable = false;

// ======================================================
// GPIO
// ======================================================

#define RELAY_PIN        25
#define DOOR_SENSOR_PIN  26
#define EXIT_BUTTON_PIN  27

/*
  RFID RC522 (SPI mặc định VSPI):
    SDA/SS -> GPIO5      SCK  -> GPIO18
    MOSI   -> GPIO23     MISO -> GPIO19
    RST    -> GPIO32     IRQ  -> không nối (thư viện không cần)
    3.3V   -> 3V3 (TUYỆT ĐỐI không nối 5V)     GND -> GND
*/
#define RFID_SS_PIN   5
#define RFID_RST_PIN  32

/*
  CỬA CUỐN: động cơ bước 28BYJ-48 + driver ULN2003
    ULN2003 IN1 -> GPIO13     ULN2003 IN2 -> GPIO33
    ULN2003 IN3 -> GPIO17     ULN2003 IN4 -> GPIO4
    ULN2003 (+) -> 5V riêng cho động cơ, (-) -> GND (nối chung GND với ESP32)

  Nút bấm đóng/mở cửa cuốn:
    GPIO14 -> nút -> GND   (INPUT_PULLUP, nhấn = LOW)
*/
#define GARAGE_IN1_PIN     13
#define GARAGE_IN2_PIN     33
#define GARAGE_IN3_PIN     17
#define GARAGE_IN4_PIN     4
#define GARAGE_BUTTON_PIN  14
#define GARAGE_BUTTON_PRESSED LOW

// 28BYJ-48 half-step: 4096 bước = 1 vòng trục ra.
// Điều chỉnh cho vừa hành trình cửa cuốn của mô hình.
const long GARAGE_TRAVEL_STEPS = 4096;            // = 1 vòng trục ra
const unsigned long GARAGE_STEP_INTERVAL_US = 1500;   // nhỏ = nhanh (không dưới ~1000)

// Nếu cửa chạy ngược chiều (mở lại thành đóng), đổi 1 thành -1.
const int8_t GARAGE_OPEN_DIRECTION = 1;

/*
  Relay module hiện tại kích HIGH.

  Nếu relay của bạn kích LOW thì đổi thành false.
*/
#define RELAY_ACTIVE_HIGH true

/*
  Nút Exit:
  - INPUT_PULLUP
  - nhấn nối GPIO27 xuống GND
*/
#define EXIT_BUTTON_PRESSED LOW

/*
  MC-38:

  Cửa đóng, nam châm gần:
  GPIO26 nối GND → LOW.

  Nếu thực tế hiển thị ngược,
  đổi LOW thành HIGH.
*/
#define DOOR_CLOSED_LEVEL LOW

// ======================================================
// TIME CONFIG
// ======================================================

// Khóa chỉ được cấp điện tối đa 10 giây.
const unsigned long UNLOCK_TIME_MS = 10000;

// Poll command mặc định mỗi 1 giây.
unsigned long commandPollMs = 1000;

// Heartbeat mặc định mỗi 30 giây.
unsigned long heartbeatIntervalMs = 30000;

// Timeout Internet.
const unsigned long HTTP_CONNECT_TIMEOUT_MS = 5000;
const unsigned long HTTP_TIMEOUT_MS = 8000;

// Debounce.
const unsigned long BUTTON_DEBOUNCE_MS = 50;
const unsigned long SENSOR_DEBOUNCE_MS = 50;

// Wi-Fi reconnect.
const unsigned long WIFI_RETRY_INTERVAL_MS = 10000;

// Thời gian thông báo OLED tạm.
const unsigned long OLED_MESSAGE_TIME_MS = 2000;

// Khi report lỗi, chờ 3 giây mới thử lại.
const unsigned long REPORT_RETRY_MS = 3000;

// ======================================================
// TIME STATE
// ======================================================

unsigned long lastCommandMs = 0;
unsigned long lastHeartbeatMs = 0;
unsigned long lastWiFiRetryMs = 0;
unsigned long lastReportAttemptMs = 0;

volatile unsigned long unlockStartMs = 0;
unsigned long temporaryMessageStartMs = 0;

// ======================================================
// SYSTEM STATE
// ======================================================

volatile bool relayOpening = false;
bool temporaryMessageActive = false;   // chỉ luồng chính (loop) dùng

bool pendingServerReport = false;

/*
  Khi relay đóng/ngắt, nguồn 3.3V bị nhiễu làm RC522 tự reset:
  VersionReg vẫn đọc OK nhưng ăng-ten (TxControlReg) bị tắt -> không thấy thẻ.
  Mỗi lần relay đổi trạng thái ta yêu cầu khởi tạo lại RC522.
  Chỉ accessTask gọi requestRfidReinit() và thực hiện reinit nên không
  có tranh chấp SPI giữa các luồng.
*/
volatile bool rfidReinitRequested = false;
volatile unsigned long rfidReinitAtMs = 0;

// Gọi mỗi khi relay đóng/ngắt: RC522 sẽ được khởi tạo lại sau ~50ms
// (chờ nhiễu lắng xuống).
void requestRfidReinit() {
  rfidReinitAtMs = millis() + 50;
  rfidReinitRequested = true;
}

/*
  Nguồn mở khóa dùng mã số thay vì String để hai luồng
  không đọc/ghi String cùng lúc (String không an toàn đa luồng).
*/
enum UnlockSource : uint8_t {
  SRC_NONE = 0,
  SRC_SERVER,
  SRC_EXIT,
  SRC_OFFLINE_QR,
  SRC_RFID
};

volatile uint8_t unlockSourceCode = SRC_NONE;

uint8_t unlockSourceFromString(const String& s) {
  if (s == "SERVER")     return SRC_SERVER;
  if (s == "EXIT")       return SRC_EXIT;
  if (s == "OFFLINE_QR") return SRC_OFFLINE_QR;
  if (s == "RFID")       return SRC_RFID;
  return SRC_NONE;
}

const char* unlockSourceText(uint8_t code) {
  switch (code) {
    case SRC_EXIT:       return "Exit button";
    case SRC_OFFLINE_QR: return "Emergency QR";
    case SRC_RFID:       return "RFID card";
    default:             return "Face / QR";
  }
}
String pendingReportMessage = "";

/*
  Mạng chạy ở một luồng riêng (networkTask, lõi 0) để các cuộc gọi HTTPS
  chậm không chặn vòng lặp phần cứng (nút bấm, RFID, cảm biến cửa).
  Hai luồng chia sẻ dữ liệu qua mutex và cờ dưới đây.
*/
SemaphoreHandle_t reportMutex = nullptr;

// Server yêu cầu mở khóa: luồng mạng đặt cờ, vòng lặp chính thực hiện.
volatile bool serverOpenRequested = false;
volatile bool serverGateRequested = false;
volatile bool serverGateCloseRequested = false;

// Thẻ RFID yêu cầu đóng/mở cửa cuốn: accessTask đặt cờ, loop() thực hiện.
volatile bool rfidGarageToggleRequested = false;

String pendingAccessEvent = "";
bool hasPendingAccessEvent = false;

void queueReport(const String& message) {
  if (reportMutex) {
    xSemaphoreTake(reportMutex, portMAX_DELAY);
  }

  pendingReportMessage = message;
  pendingServerReport = true;

  if (reportMutex) {
    xSemaphoreGive(reportMutex);
  }
}

void queueAccessEvent(const String& result, const String& message) {
  if (reportMutex) xSemaphoreTake(reportMutex, portMAX_DELAY);
  pendingAccessEvent = "{\"method\":\"RFID\",\"result\":\"" + result + "\",\"message\":\"" + message + "\"}";
  hasPendingAccessEvent = true;
  if (reportMutex) xSemaphoreGive(reportMutex);
}

// Exit debounce.
bool exitLastRaw = HIGH;
bool exitStableState = HIGH;
unsigned long exitLastChangeMs = 0;

// MC-38 debounce.
bool doorLastRawClosed = false;
volatile bool doorStableClosed = false;
unsigned long doorLastChangeMs = 0;

// OLED cache.
String lastOLEDLine1 = "";
String lastOLEDLine2 = "";
String lastOLEDLine3 = "";

// ======================================================
// TRẠNG THÁI CỬA CUỐN
// ======================================================

enum GarageState {
  GARAGE_CLOSED,
  GARAGE_OPEN,
  GARAGE_OPENING,
  GARAGE_CLOSING
};

volatile GarageState garageState = GARAGE_CLOSED;

long garageStepsRemaining = 0;
int8_t garageDir = 0;
int garagePhase = 0;
unsigned long garageLastStepUs = 0;

// Nút cửa cuốn (debounce).
bool garageBtnLastRaw = HIGH;
bool garageBtnStable = HIGH;
unsigned long garageBtnLastChangeMs = 0;

bool garageMoving() {
  return (
    garageState == GARAGE_OPENING ||
    garageState == GARAGE_CLOSING
  );
}

String garageShortText() {
  switch (garageState) {
    case GARAGE_OPEN:    return "OPEN";
    case GARAGE_OPENING: return "OPENING";
    case GARAGE_CLOSING: return "CLOSING";
    default:             return "CLOSED";
  }
}

// ======================================================
// URL
// ======================================================

String makeUrl(const String& path) {
  String base = String(SERVER_BASE_URL);

  // Bỏ dấu "/" thừa ở cuối để không thành "//esp32/..." (404).
  while (base.endsWith("/")) {
    base.remove(base.length() - 1);
  }

  return base + path;
}

// ======================================================
// OLED
// ======================================================

void drawOLED(
  const String& line1,
  const String& line2,
  const String& line3 = ""
) {
  if (!oledAvailable) {
    return;
  }

  if (
    line1 == lastOLEDLine1 &&
    line2 == lastOLEDLine2 &&
    line3 == lastOLEDLine3
  ) {
    return;
  }

  lastOLEDLine1 = line1;
  lastOLEDLine2 = line2;
  lastOLEDLine3 = line3;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println(line1);

  display.setTextSize(2);
  display.setCursor(0, 20);
  display.println(line2);

  display.setTextSize(1);
  display.setCursor(0, 54);
  display.println(line3);

  display.display();
}

void showTemporaryOLED(
  const String& line1,
  const String& line2,
  const String& line3 = ""
) {
  temporaryMessageActive = true;

  temporaryMessageStartMs =
    millis();

  drawOLED(
    line1,
    line2,
    line3
  );
}

void showNormalOLED() {
  if (relayOpening) {
    unsigned long elapsed =
      millis() - unlockStartMs;

    unsigned long remainMs =
      elapsed < UNLOCK_TIME_MS
        ? UNLOCK_TIME_MS - elapsed
        : 0;

    unsigned long remainSeconds =
      (remainMs + 999) / 1000;

    String sourceText =
      unlockSourceText(unlockSourceCode);

    drawOLED(
      "ACCESS GRANTED",
      "UNLOCK",
      sourceText + " " +
        String(remainSeconds) + "s"
    );

    return;
  }

  if (garageMoving()) {
    drawOLED(
      "GARAGE DOOR",
      garageState == GARAGE_OPENING ? "OPENING" : "CLOSING",
      "Please wait"
    );

    return;
  }

  if (!doorStableClosed) {
    drawOLED(
      "SMART DOOR",
      "DOOR OPEN",
      "Please close"
    );

    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    drawOLED(
      "SMART DOOR",
      "LOCKED",
      String("Net online G:") + garageShortText()
    );
  } else {
    drawOLED(
      "SMART DOOR",
      "LOCKED",
      String("Net offline G:") + garageShortText()
    );
  }
}

/*
  OLED chỉ do luồng chính (loop) vẽ. Luồng truy cập (RFID/Exit/cảm biến)
  không đụng vào I2C, chỉ để lại yêu cầu ở đây rồi loop sẽ vẽ.
  Nhờ vậy RFID không bao giờ phải chờ OLED.
*/
SemaphoreHandle_t oledMutex = nullptr;
volatile bool oledClearTemp = false;
bool tempRequestPending = false;
String reqLine1, reqLine2, reqLine3;

void requestTemporaryOLED(
  const String& line1,
  const String& line2,
  const String& line3 = ""
) {
  if (!oledMutex) {
    return;
  }

  xSemaphoreTake(oledMutex, portMAX_DELAY);

  reqLine1 = line1;
  reqLine2 = line2;
  reqLine3 = line3;
  tempRequestPending = true;

  xSemaphoreGive(oledMutex);
}

void updateOLED() {
  if (oledClearTemp) {
    oledClearTemp = false;
    temporaryMessageActive = false;
  }

  if (oledMutex) {
    String a, b, c;
    bool have = false;

    xSemaphoreTake(oledMutex, portMAX_DELAY);

    if (tempRequestPending) {
      a = reqLine1;
      b = reqLine2;
      c = reqLine3;
      tempRequestPending = false;
      have = true;
    }

    xSemaphoreGive(oledMutex);

    if (have) {
      showTemporaryOLED(a, b, c);
      return;
    }
  }

  if (temporaryMessageActive) {
    if (
      millis() - temporaryMessageStartMs <
      OLED_MESSAGE_TIME_MS
    ) {
      return;
    }

    temporaryMessageActive = false;
  }

  showNormalOLED();
}

// ======================================================
// RELAY
// ======================================================

void setRelay(bool on) {
  if (RELAY_ACTIVE_HIGH) {
    digitalWrite(
      RELAY_PIN,
      on ? HIGH : LOW
    );
  } else {
    digitalWrite(
      RELAY_PIN,
      on ? LOW : HIGH
    );
  }
}

void openDoor(const String& source) {
  if (relayOpening) {
    Serial.println(
      "Bo qua lenh mo moi: relay dang bat"
    );

    return;
  }

  // Ghi đủ thông tin trước, rồi mới đặt cờ relayOpening.
  unlockStartMs =
    millis();

  unlockSourceCode =
    unlockSourceFromString(source);

  oledClearTemp = true;

  setRelay(true);

  relayOpening = true;

  // Relay vừa đóng -> RC522 có thể bị reset bởi nhiễu nguồn.
  requestRfidReinit();

  Serial.print("MO KHOA - nguon: ");
  Serial.println(source);
}

void closeDoorRelay() {
  /*
    Ngắt relay ngay trước khi thực hiện bất kỳ
    công việc nào khác.
  */
  setRelay(false);

  relayOpening = false;

  // Relay vừa ngắt (xung ngược từ khóa điện từ) -> khởi tạo lại RC522.
  requestRfidReinit();

  Serial.println(
    "HET 10 GIAY -> TAT RELAY"
  );

  String message;

  switch (unlockSourceCode) {
    case SRC_SERVER:
      message = "Door unlocked by server for 10 seconds";
      break;
    case SRC_EXIT:
      message = "Door unlocked by exit button for 10 seconds";
      break;
    case SRC_OFFLINE_QR:
      message = "Door unlocked by emergency QR for 10 seconds";
      break;
    case SRC_RFID:
      message = "Door unlocked by RFID card for 10 seconds";
      break;
    default:
      message = "Door unlocked for 10 seconds";
      break;
  }

  queueReport(message);

  unlockSourceCode = SRC_NONE;
}

void updateRelay() {
  if (!relayOpening) {
    return;
  }

  if (
    millis() - unlockStartMs >=
    UNLOCK_TIME_MS
  ) {
    closeDoorRelay();
  }
}

// ======================================================
// RFID RC522 (CHẠY CỤC BỘ, KHÔNG CẦN WI-FI)
// ======================================================

/*
  Hai thẻ, hai chức năng (ghi cứng trong code).
  Cách lấy UID thẻ mới: nạp code, mở Serial Monitor (115200), quét thẻ,
  chép dòng "[RFID] UID: AA:BB:CC:DD" vào bên dưới.
*/

// Thẻ mở khóa điện từ (cửa chính, relay 10 giây).
const char* RFID_LOCK_UID   = "10:AF:2A:53";

// Thẻ đóng/mở cửa cuốn (quẹt 1 lần: đang đóng thì mở, đang mở thì đóng).
const char* RFID_GARAGE_UID = "B1:40:52:0A";

const unsigned long RFID_POLL_MS = 40;

// 1 = in log chẩn đoán RFID ra Serial mỗi 5 giây (đặt 0 khi đã chạy ổn).
#define RFID_DEBUG 1

// Gain anten: 0x40 = 33dB (mặc định thư viện), 0x70 = 48dB (tối đa).
// Gain quá cao khi nguồn nhiễu có thể làm đọc lỗi -> dùng mặc định trước.
const byte RFID_GAIN = 0x40;

unsigned long dbgPolls = 0, dbgCards = 0, dbgReadFail = 0;
unsigned long dbgLastPrintMs = 0;
const unsigned long RFID_SAME_CARD_COOLDOWN_MS = 1500;

// Kiểm tra RC522 (VersionReg + ăng-ten) mỗi 0.5 giây (trước là 10 giây).
const unsigned long RFID_HEALTH_CHECK_MS = 500;

MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);

bool rfidReady = false;

String lastRfidUid = "";
unsigned long lastRfidTimeMs = 0;
unsigned long lastRfidPollMs = 0;
unsigned long lastRfidHealthMs = 0;

// Trạng thái thẻ vật lý đang nằm trên đầu đọc.
bool rfidCardStillPresent = false;

bool rfidVersionValid() {
  byte v = rfid.PCD_ReadRegister(MFRC522::VersionReg);

  // 0x00 hoặc 0xFF: không giao tiếp được với chip RC522.
  return v != 0x00 && v != 0xFF;
}

void setupRfid() {
  SPI.begin(18, 19, 23, RFID_SS_PIN);   // SCK, MISO, MOSI, SS (VSPI)

  rfid.PCD_Init();
  rfid.PCD_SetAntennaGain(RFID_GAIN);
  delay(50);

  rfidReady = rfidVersionValid();

  if (rfidReady) {
    Serial.println("RFID RC522 san sang");
  } else {
    Serial.println("RFID RC522 KHONG PHAT HIEN - kiem tra day noi va nguon 3.3V");
  }
}

/*
  Khởi tạo lại SPI + RC522 (hard reset qua chân RST, bật lại ăng-ten).
  Chỉ gọi từ accessTask (hoặc setup trước khi tạo task).
*/
void rfidReinit(const char* why) {
  Serial.printf("[RFID] Khoi tao lai RC522 (%s)\n", why);

  SPI.begin(18, 19, 23, RFID_SS_PIN);

  rfid.PCD_Init();
  rfid.PCD_SetAntennaGain(RFID_GAIN);
  delay(10);

  rfidReady = rfidVersionValid();

  // Thẻ đang nằm trên đầu đọc sẽ được nhận lại như thẻ mới;
  // cooldown cùng UID vẫn chống mở khóa lặp.
  rfidCardStillPresent = false;

#if RFID_DEBUG
  Serial.printf(
    "[RFID] Sau reinit: ready=%d VersionReg=0x%02X TxControl=0x%02X\n",
    (int)rfidReady,
    rfid.PCD_ReadRegister(MFRC522::VersionReg),
    rfid.PCD_ReadRegister(MFRC522::TxControlReg)
  );
#endif
}

/*
  Kiểm tra sức khỏe RC522:
    1. Relay vừa đóng/ngắt -> khởi tạo lại sau ~50ms.
    2. VersionReg = 0x00/0xFF -> mất kết nối SPI -> reinit.
    3. Ăng-ten bị tắt (TxControlReg & 0x03 != 0x03) -> chip vừa tự reset
       (VersionReg vẫn đọc OK nên cách kiểm tra cũ không phát hiện được).
*/
void checkRfidHealth() {
  unsigned long now = millis();

  if (rfidReinitRequested && (long)(now - rfidReinitAtMs) >= 0) {
    rfidReinitRequested = false;

    rfidReinit("sau relay");

    lastRfidHealthMs = millis();

    return;
  }

  if (now - lastRfidHealthMs < RFID_HEALTH_CHECK_MS) {
    return;
  }

  lastRfidHealthMs = now;

  byte version =
    rfid.PCD_ReadRegister(MFRC522::VersionReg);

  if (version == 0x00 || version == 0xFF) {
    rfidReady = false;

    Serial.printf(
      "[RFID ERROR] RC522 mat ket noi, VersionReg=0x%02X\n",
      version
    );

    rfidReinit("mat ket noi SPI");

    return;
  }

  byte tx =
    rfid.PCD_ReadRegister(MFRC522::TxControlReg);

  if ((tx & 0x03) != 0x03) {
    Serial.printf(
      "[RFID ERROR] Ang-ten bi tat, TxControl=0x%02X\n",
      tx
    );

    rfidReinit("ang-ten bi tat");

    return;
  }

  rfidReady = true;
}


String rfidUidToString(const MFRC522::Uid& uid) {
  String text = "";

  for (byte i = 0; i < uid.size; i++) {
    if (i > 0) {
      text += ":";
    }

    if (uid.uidByte[i] < 0x10) {
      text += "0";
    }

    text += String(uid.uidByte[i], HEX);
  }

  text.toUpperCase();

  return text;
}

bool isLockCard(const String& uid) {
  return uid.equalsIgnoreCase(RFID_LOCK_UID);
}

bool isGarageCard(const String& uid) {
  return uid.equalsIgnoreCase(RFID_GARAGE_UID);
}



void updateRfid() {
  // ==========================================
  // 1. KIỂM TRA TRẠNG THÁI RC522
  // ==========================================

  checkRfidHealth();

  if (!rfidReady) {
#if RFID_DEBUG
    static unsigned long lastNotReadyMs = 0;

    if (millis() - lastNotReadyMs >= 5000) {
      lastNotReadyMs = millis();

      Serial.println(
        "[RFID DBG] RC522 chua san sang"
      );
    }
#endif

    return;
  }

  // ==========================================
  // 2. GIỚI HẠN TẦN SUẤT POLLING
  // ==========================================

  unsigned long now = millis();

  if (now - lastRfidPollMs < RFID_POLL_MS) {
    return;
  }

  lastRfidPollMs = now;

#if RFID_DEBUG
  dbgPolls++;

  if (now - dbgLastPrintMs >= 5000) {
    dbgLastPrintMs = now;

    Serial.printf(
      "[RFID DBG] ver=0x%02X tx=0x%02X polls=%lu cards=%lu readFail=%lu ready=%d present=%d\n",
      rfid.PCD_ReadRegister(MFRC522::VersionReg),
      rfid.PCD_ReadRegister(MFRC522::TxControlReg),
      dbgPolls,
      dbgCards,
      dbgReadFail,
      (int)rfidReady,
      (int)rfidCardStillPresent
    );
  }
#endif

  // ==========================================
  // 3. ĐÁNH THỨC VÀ PHÁT HIỆN THẺ BẰNG WUPA
  // ==========================================

  byte atqa[2];
  byte atqaSize = sizeof(atqa);

  MFRC522::StatusCode status =
    rfid.PICC_WakeupA(atqa, &atqaSize);

  if (status != MFRC522::STATUS_OK) {
    // Không nhận được phản hồi -> thẻ đã được nhấc ra.
    rfidCardStillPresent = false;
    return;
  }

  // Thẻ vẫn nằm trên đầu đọc, không đọc lại.
  if (rfidCardStillPresent) {
    return;
  }

  Serial.println(
    "[RFID TEST] Phat hien the thanh cong"
  );

#if RFID_DEBUG
  dbgCards++;

  Serial.println(
    "[RFID] Phat hien the moi!"
  );
#endif

  // ==========================================
  // 4. ĐỌC UID
  // ==========================================

  if (!rfid.PICC_ReadCardSerial()) {
    Serial.println(
      "[RFID TEST] Phat hien the NHUNG doc UID THAT BAI"
    );

#if RFID_DEBUG
    dbgReadFail++;

    Serial.println(
      "[RFID ERROR] Khong doc duoc UID"
    );
#endif

    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();

    return;
  }

  // Đã phát hiện và đọc UID thành công.
  rfidCardStillPresent = true;

  String uid = rfidUidToString(rfid.uid);

  Serial.println(
    "[RFID TEST] Doc UID thanh cong"
  );

  Serial.println(
    "================================"
  );

  Serial.print("[RFID] UID: ");
  Serial.println(uid);

  // ==========================================
  // 5. KẾT THÚC PHIÊN GIAO TIẾP
  // ==========================================

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  // ==========================================
  // 6. CHỐNG QUÉT LẶP
  // ==========================================

  now = millis();

  if (
    uid == lastRfidUid &&
    now - lastRfidTimeMs < RFID_SAME_CARD_COOLDOWN_MS
  ) {
    Serial.println(
      "[RFID] Bo qua - dang trong cooldown"
    );

    Serial.println(
      "================================"
    );

    return;
  }

  lastRfidUid = uid;
  lastRfidTimeMs = now;

  // ==========================================
  // 7. KIỂM TRA QUYỀN TRUY CẬP
  // ==========================================

  if (isLockCard(uid)) {
    // ---- Thẻ khóa điện từ ----
    Serial.println(
      "[RFID] ACCESS GRANTED - khoa dien tu"
    );

    queueAccessEvent(
      "SUCCESS",
      "UID " + uid + " mo khoa dien tu"
    );

    openDoor("RFID");

  } else if (isGarageCard(uid)) {
    // ---- Thẻ cửa cuốn ----
    if (garageMoving()) {
      Serial.println(
        "[RFID] The cua cuon: bo qua, cua cuon dang chay"
      );

      requestTemporaryOLED(
        "GARAGE DOOR",
        "BUSY",
        "Please wait"
      );
    } else {
      Serial.println(
        "[RFID] ACCESS GRANTED - cua cuon"
      );

      queueAccessEvent(
        "SUCCESS",
        "UID " + uid + " dong/mo cua cuon"
      );

      // Không gọi startGarage() ở đây: loop() mới là nơi điều khiển động cơ.
      rfidGarageToggleRequested = true;
    }

  } else {
    // ---- Thẻ lạ ----
    Serial.println(
      "[RFID] ACCESS DENIED"
    );

    queueAccessEvent(
      "FAIL",
      "UID " + uid + " bi tu choi"
    );

    requestTemporaryOLED(
      "ACCESS DENIED",
      "Unknown card",
      uid
    );
  }

  Serial.println(
    "================================"
  );
}




// ======================================================
// EXIT BUTTON
// ======================================================

void updateExitButton() {
  bool raw =
    digitalRead(EXIT_BUTTON_PIN);

  if (raw != exitLastRaw) {
    exitLastRaw = raw;

    exitLastChangeMs =
      millis();
  }

  if (
    millis() - exitLastChangeMs <
    BUTTON_DEBOUNCE_MS
  ) {
    return;
  }

  if (raw == exitStableState) {
    return;
  }

  exitStableState = raw;

  if (
    exitStableState ==
    EXIT_BUTTON_PRESSED
  ) {
    Serial.println(
      "DA NHAN NUT EXIT"
    );

    /*
      Nút Exit hoạt động cục bộ,
      không phụ thuộc Wi-Fi/server.
    */
    openDoor("EXIT");
  }
}

// ======================================================
// CỬA CUỐN: ĐỘNG CƠ BƯỚC + NÚT BẤM
// ======================================================

const uint8_t GARAGE_PINS[4] = {
  GARAGE_IN1_PIN,
  GARAGE_IN2_PIN,
  GARAGE_IN3_PIN,
  GARAGE_IN4_PIN
};

// Chuỗi half-step cho 28BYJ-48 (IN1..IN4 nối đúng thứ tự trên).
const uint8_t GARAGE_HALF_STEP[8][4] = {
  {1, 0, 0, 0},
  {1, 1, 0, 0},
  {0, 1, 0, 0},
  {0, 1, 1, 0},
  {0, 0, 1, 0},
  {0, 0, 1, 1},
  {0, 0, 0, 1},
  {1, 0, 0, 1}
};

Preferences prefs;

void garageWriteCoils(int phase) {
  for (int i = 0; i < 4; i++) {
    digitalWrite(GARAGE_PINS[i], GARAGE_HALF_STEP[phase][i]);
  }
}

// Nhả cuộn dây khi dừng để động cơ và ULN2003 không nóng.
void garageReleaseCoils() {
  for (int i = 0; i < 4; i++) {
    digitalWrite(GARAGE_PINS[i], LOW);
  }
}

void setupGarage() {
  for (int i = 0; i < 4; i++) {
    pinMode(GARAGE_PINS[i], OUTPUT);
    digitalWrite(GARAGE_PINS[i], LOW);
  }

  pinMode(GARAGE_BUTTON_PIN, INPUT_PULLUP);

  garageBtnLastRaw = digitalRead(GARAGE_BUTTON_PIN);
  garageBtnStable = garageBtnLastRaw;

  /*
    Nhớ trạng thái cửa cuốn qua lần khởi động lại.
    Lưu ý: nếu mất điện đúng lúc cửa đang chạy thì trạng thái lưu có
    thể lệch so với vị trí thật (mô hình không có công tắc hành trình).
  */
  prefs.begin("smartdoor", false);

  bool wasOpen = prefs.getBool("garage_v2", false);

  /*
    Giữ nút cửa cuốn (GPIO14) lúc cấp nguồn/reset -> đặt lại trạng thái
    = ĐÃ ĐÓNG mà không chạy động cơ. Dùng khi vị trí thật của cửa lệch với
    trạng thái lưu (mô hình không có công tắc hành trình).
    Hãy đưa cửa về vị trí đóng bằng tay trước.
  */
  if (digitalRead(GARAGE_BUTTON_PIN) == GARAGE_BUTTON_PRESSED) {
    wasOpen = false;
    prefs.putBool("garage_v2", false);
    Serial.println("Cua cuon: GIU NUT luc khoi dong -> dat lai trang thai = DA DONG");
  }

  garageState = wasOpen ? GARAGE_OPEN : GARAGE_CLOSED;

  Serial.print("Cua cuon: trang thai da luu = ");
  Serial.println(garageShortText());
}

void startGarage(bool opening) {
  garageState = opening ? GARAGE_OPENING : GARAGE_CLOSING;

  garageDir = opening
    ? GARAGE_OPEN_DIRECTION
    : (int8_t)(-GARAGE_OPEN_DIRECTION);

  garageStepsRemaining = GARAGE_TRAVEL_STEPS;
  garageLastStepUs = micros();

  Serial.println(
    opening
      ? "CUA CUON: DANG MO"
      : "CUA CUON: DANG DONG"
  );
}

void finishGarage() {
  bool opened = (garageState == GARAGE_OPENING);

  garageState = opened ? GARAGE_OPEN : GARAGE_CLOSED;

  garageReleaseCoils();

  prefs.putBool("garage_v2", opened);

  Serial.println(
    opened
      ? "CUA CUON: DA MO"
      : "CUA CUON: DA DONG"
  );

  // Báo lên server khi có mạng.
  queueReport(
    opened
      ? "Garage door opened"
      : "Garage door closed"
  );
}

// Nhấn 1 lần: đang đóng thì mở, đang mở thì đóng.
void toggleGarage() {
  if (garageMoving()) {
    Serial.println("Cua cuon dang chay, bo qua lenh bam");
    return;
  }

  startGarage(garageState == GARAGE_CLOSED);
}

// Chạy từng bước, không chặn vòng lặp (không dùng delay).
void updateGarage() {
  if (!garageMoving()) {
    return;
  }

  unsigned long nowUs = micros();

  if (nowUs - garageLastStepUs < GARAGE_STEP_INTERVAL_US) {
    return;
  }

  garageLastStepUs = nowUs;

  garagePhase = (garagePhase + garageDir + 8) % 8;

  garageWriteCoils(garagePhase);

  garageStepsRemaining--;

  if (garageStepsRemaining <= 0) {
    finishGarage();
  }
}

void updateGarageButton() {
  bool raw = digitalRead(GARAGE_BUTTON_PIN);

  if (raw != garageBtnLastRaw) {
    garageBtnLastRaw = raw;
    garageBtnLastChangeMs = millis();
  }

  if (millis() - garageBtnLastChangeMs < BUTTON_DEBOUNCE_MS) {
    return;
  }

  if (raw == garageBtnStable) {
    return;
  }

  garageBtnStable = raw;

  if (garageBtnStable == GARAGE_BUTTON_PRESSED) {
    Serial.println("DA NHAN NUT CUA CUON");
    toggleGarage();
  }
}

// ======================================================
// MC-38
// ======================================================

bool readDoorClosedRaw() {
  return (
    digitalRead(DOOR_SENSOR_PIN) ==
    DOOR_CLOSED_LEVEL
  );
}

void updateDoorSensor() {
  bool rawClosed =
    readDoorClosedRaw();

  if (
    rawClosed !=
    doorLastRawClosed
  ) {
    doorLastRawClosed =
      rawClosed;

    doorLastChangeMs =
      millis();
  }

  if (
    millis() - doorLastChangeMs <
    SENSOR_DEBOUNCE_MS
  ) {
    return;
  }

  if (
    rawClosed ==
    doorStableClosed
  ) {
    return;
  }

  doorStableClosed =
    rawClosed;

  if (doorStableClosed) {
    Serial.println(
      "MC38: CUA DA DONG"
    );
  } else {
    Serial.println(
      "MC38: CUA DANG MO"
    );
  }

  /*
    Gửi trạng thái cửa lên server khi có thay đổi.

    Report chỉ được gửi sau, ngoài hàm này,
    để không làm nghẽn xử lý cảm biến.
  */
  queueReport(
    doorStableClosed
      ? "Physical door closed"
      : "Physical door opened"
  );

}

// ======================================================
// WIFI
// ======================================================

void beginWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  Serial.print("Dang ket noi WiFi: ");
  Serial.println(WIFI_SSID);

  WiFi.persistent(false);      // không ghi flash mỗi lần kết nối
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);

  WiFi.disconnect(
    false,
    false
  );

  WiFi.begin(
    WIFI_SSID,
    WIFI_PASS
  );

  // Giảm công suất phát để giảm dòng đỉnh.
  WiFi.setTxPower(WIFI_TX_POWER);

  // Tắt modem-sleep: mặc định ESP32 ngủ giữa các beacon nên mỗi gói
  // tin bị trễ thêm 100-300ms. (Tăng ~20-30mA dòng tiêu thụ.)
  WiFi.setSleep(false);

  lastWiFiRetryMs =
    millis();
}

void updateWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  if (
    millis() - lastWiFiRetryMs >=
    WIFI_RETRY_INTERVAL_MS
  ) {
    beginWiFi();
  }
}

// ======================================================
// HTTP HELPERS
// ======================================================

void configureHttp(
  HTTPClient& http
) {
  http.setConnectTimeout(
    HTTP_CONNECT_TIMEOUT_MS
  );

  http.setTimeout(
    HTTP_TIMEOUT_MS
  );
}

void addDeviceHeaders(
  HTTPClient& http,
  bool jsonContent
) {
  http.addHeader(
    "Accept",
    "application/json"
  );

  http.addHeader(
    "X-Device-Key",
    ESP32_DEVKIT_KEY
  );

  if (jsonContent) {
    http.addHeader(
      "Content-Type",
      "application/json"
    );
  }
}

// ======================================================
// SERVER CONFIG
// ======================================================

void getConfigFromServer() {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }

  WiFiClientSecure secureClient;
  HTTPClient http;

  secureClient.setInsecure();

  String url =
    makeUrl("/esp32/config");

  if (!http.begin(secureClient, url)) {
    Serial.println(
      "Khong khoi tao duoc config HTTPS"
    );

    return;
  }

  configureHttp(http);
  addDeviceHeaders(http, false);

  unsigned long requestStart = millis();

  int httpCode =
    http.GET();
  Serial.printf(
    "[COMMAND] HTTP request took %lu ms, code=%d\n",
    millis() - requestStart,
    httpCode
  );

  Serial.print("Config HTTP Code: ");
  Serial.println(httpCode);

  if (httpCode == 200) {
    String response =
      http.getString();
    Serial.println("========== SERVER COMMAND ==========");
    Serial.print("Response: ");
    Serial.println(response);

    StaticJsonDocument<512> doc;

    DeserializationError error =
      deserializeJson(
        doc,
        response
      );

    if (
      !error &&
      doc["success"] == true
    ) {
      commandPollMs =
        doc["command_poll_ms"] |
        1000;

      heartbeatIntervalMs =
        doc["heartbeat_interval_ms"] |
        30000;

      /*
        Giới hạn an toàn.

        Không cho server yêu cầu poll quá nhanh
        hoặc heartbeat quá thường xuyên.
      */
      if (commandPollMs < 500) {
        commandPollMs = 500;
      }

      if (commandPollMs > 10000) {
        commandPollMs = 10000;
      }

      if (heartbeatIntervalMs < 10000) {
        heartbeatIntervalMs = 10000;
      }

      Serial.print("commandPollMs: ");
      Serial.println(commandPollMs);

      Serial.print("heartbeatIntervalMs: ");
      Serial.println(
        heartbeatIntervalMs
      );
    }
  }

  http.end();
}

// ======================================================
// HEARTBEAT
// ======================================================

bool sendHeartbeat() {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  WiFiClientSecure secureClient;
  HTTPClient http;

  secureClient.setInsecure();

  String url =
    makeUrl("/esp32/heartbeat");

  if (!http.begin(secureClient, url)) {
    Serial.println(
      "Khong khoi tao duoc heartbeat HTTPS"
    );

    return false;
  }

  configureHttp(http);
  addDeviceHeaders(http, true);

  StaticJsonDocument<384> doc;

  doc["device"] = DEVICE_ID;
  doc["ip"] = WiFi.localIP().toString();
  doc["rssi"] = WiFi.RSSI();
  doc["uptime"] = millis() / 1000;

  doc["door_status"] =
    doorStableClosed
      ? "closed"
      : "open";

  doc["relay_status"] =
    relayOpening
      ? "ON"
      : "OFF";

  String body;

  serializeJson(
    doc,
    body
  );

  int httpCode =
    http.POST(body);

  Serial.print("Heartbeat HTTP Code: ");
  Serial.println(httpCode);

  if (httpCode > 0) {
    String response =
      http.getString();

    Serial.print("Heartbeat Response: ");
    Serial.println(response);
  } else {
    Serial.print("Heartbeat Error: ");
    Serial.println(
      http.errorToString(httpCode)
    );
  }

  http.end();

  return (
    httpCode >= 200 &&
    httpCode < 300
  );
}

// ======================================================
// REPORT
// ======================================================

bool sendReport(
  const String& message
) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  WiFiClientSecure secureClient;
  HTTPClient http;

  secureClient.setInsecure();

  String url =
    makeUrl("/esp32/report");

  if (!http.begin(secureClient, url)) {
    Serial.println(
      "Khong khoi tao duoc report HTTPS"
    );

    return false;
  }

  configureHttp(http);
  addDeviceHeaders(http, true);

  StaticJsonDocument<384> doc;

  doc["device"] =
    DEVICE_ID;

  doc["door_status"] =
    doorStableClosed
      ? "closed"
      : "open";

  doc["relay_status"] =
    relayOpening
      ? "ON"
      : "OFF";

  doc["message"] =
    message;

  String body;

  serializeJson(
    doc,
    body
  );

  int httpCode =
    http.POST(body);

  Serial.print("Report HTTP Code: ");
  Serial.println(httpCode);

  if (httpCode > 0) {
    String response =
      http.getString();

    Serial.print("Report Response: ");
    Serial.println(response);
  } else {
    Serial.print("Report Error: ");
    Serial.println(
      http.errorToString(httpCode)
    );
  }

  bool success =
    httpCode >= 200 &&
    httpCode < 300;

  http.end();

  return success;
}

// ======================================================
// COMMAND
// ======================================================

// Kết nối HTTPS dùng lại giữa các lần poll lệnh (chỉ networkTask dùng).
// Trước đây mỗi lần poll tạo kết nối TLS mới (bắt tay TLS mất 1-3 giây).
WiFiClientSecure cmdClient;
HTTPClient cmdHttp;
bool cmdHttpInit = false;

/*
  Long-poll: server giữ yêu cầu tối đa 5 giây cho tới khi có lệnh nên lệnh tới
  ngay lập tức. HTTP_TIMEOUT_MS (8s) phải lớn hơn thời gian chờ này.
  Server cũ chưa hỗ trợ ?wait= vẫn chạy bình thường (trả ngay như trước).
*/
void checkServerCommand() {
  if (
    WiFi.status() != WL_CONNECTED ||
    relayOpening
  ) {
    return;
  }

  if (!cmdHttpInit) {
    cmdClient.setInsecure();
    cmdHttp.setReuse(true);
    cmdHttpInit = true;
  }

  unsigned long t0 = millis();

  if (!cmdHttp.begin(cmdClient, makeUrl("/esp32/command?wait=5"))) {
    Serial.println(
      "Khong khoi tao duoc command HTTPS"
    );

    return;
  }

  configureHttp(cmdHttp);
  addDeviceHeaders(cmdHttp, false);

  int httpCode =
    cmdHttp.GET();

  unsigned long reqMs = millis() - t0;

  if (httpCode != 200) {
    if (httpCode <= 0) {
      Serial.print("Command Error: ");
      Serial.println(
        cmdHttp.errorToString(httpCode)
      );
    } else {
      Serial.print("Command HTTP Code: ");
      Serial.println(httpCode);

      Serial.print("Response: ");
      Serial.println(cmdHttp.getString());
    }

    cmdHttp.end();
    cmdClient.stop();   // bỏ kết nối hỏng, lần sau bắt tay lại

    return;
  }

  String response =
    cmdHttp.getString();

  cmdHttp.end();        // reuse=true: giữ kết nối TLS còn sống

  StaticJsonDocument<384> doc;

  DeserializationError error =
    deserializeJson(
      doc,
      response
    );

  if (error) {
    Serial.print("Loi JSON command: ");
    Serial.println(error.c_str());

    return;
  }

  bool success =
    doc["success"] | false;

  String command =
    doc["command"] | "NONE";

  // Chỉ in khi có lệnh hoặc request chậm (tránh spam Serial).
  if (command != "NONE" || reqMs > 1500) {
    Serial.printf(
      "[COMMAND] %s | request mat %lu ms | t=%lu ms\n",
      command.c_str(),
      reqMs,
      millis()
    );
  }

  if (!success) {
    Serial.print(
      "Server command khong thanh cong: "
    );

    Serial.println(response);

    return;
  }

  /*
    Lệnh điều khiển đã được backend phân loại theo cơ cấu cửa.
  */
  if (command == "OPEN_LOCK_DOOR" || command == "OPEN_DOOR") {
    serverOpenRequested = true;
  } else if (command == "OPEN_GATE") {
    serverGateRequested = true;
  } else if (command == "CLOSE_GATE") {
    serverGateCloseRequested = true;
  } else if (command != "NONE") {
    Serial.printf(
      "[COMMAND] Lenh KHONG nhan dien: %s (firmware chi biet OPEN_LOCK_DOOR/OPEN_DOOR/OPEN_GATE/CLOSE_GATE)\n",
      command.c_str()
    );
  }
}

// ======================================================
// LUỒNG MẠNG (CHẠY RIÊNG, KHÔNG CHẶN PHẦN CỨNG)
// ======================================================

bool sendAccessEvent(const String& payload) {
  WiFiClientSecure client;
  HTTPClient http;
  client.setInsecure();
  if (!http.begin(client, makeUrl("/esp32/access-event"))) return false;
  configureHttp(http);
  addDeviceHeaders(http, true);
  int code = http.POST(payload);
  http.end();
  return code >= 200 && code < 300;
}

void networkTask(void* param) {
  unsigned long lastCommand = 0;
  unsigned long lastHeartbeat = 0;
  unsigned long lastReportAttempt = 0;
  unsigned long lastAccessEventAttempt = 0;

  const unsigned long ACCESS_EVENT_RETRY_MS = 3000;

  bool firstSyncDone = false;
  unsigned long connectedSince = 0;

  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      unsigned long now = millis();

      if (connectedSince == 0) {
        connectedSince = now;
      }

      if (
        now - connectedSince < NET_START_DELAY_MS ||
        garageMoving()
      ) {
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }

      // Đồng bộ cấu hình và heartbeat lần đầu.
      if (!firstSyncDone) {
        getConfigFromServer();
        sendHeartbeat();

        lastHeartbeat = millis();
        firstSyncDone = true;
      }

      // 1. ƯU TIÊN KIỂM TRA LỆNH TỪ SERVER.
      now = millis();

      if (now - lastCommand >= commandPollMs) {
        lastCommand = now;
        checkServerCommand();
      }

      // 2. GỬI SỰ KIỆN RFID ĐANG CHỜ.
      now = millis();

      if (
        now - lastAccessEventAttempt >= ACCESS_EVENT_RETRY_MS
      ) {
        String accessPayload = "";
        bool hasAccessEvent = false;

        xSemaphoreTake(reportMutex, portMAX_DELAY);

        if (hasPendingAccessEvent) {
          accessPayload = pendingAccessEvent;
          hasAccessEvent = true;
        }

        xSemaphoreGive(reportMutex);

        if (hasAccessEvent) {
          lastAccessEventAttempt = now;

          if (sendAccessEvent(accessPayload)) {
            xSemaphoreTake(reportMutex, portMAX_DELAY);

            if (pendingAccessEvent == accessPayload) {
              pendingAccessEvent = "";
              hasPendingAccessEvent = false;
            }

            xSemaphoreGive(reportMutex);
          }
        }
      }

      // 3. GỬI REPORT ĐANG CHỜ.
      now = millis();

      if (
        pendingServerReport &&
        now - lastReportAttempt >= REPORT_RETRY_MS
      ) {
        String message = "";
        bool hasReport = false;

        xSemaphoreTake(reportMutex, portMAX_DELAY);

        if (pendingServerReport) {
          message = pendingReportMessage;
          hasReport = true;
        }

        xSemaphoreGive(reportMutex);

        if (hasReport) {
          lastReportAttempt = now;

          if (sendReport(message)) {
            xSemaphoreTake(reportMutex, portMAX_DELAY);

            if (pendingReportMessage == message) {
              pendingServerReport = false;
              pendingReportMessage = "";
            }

            xSemaphoreGive(reportMutex);
          }
        }
      }

      // 4. HEARTBEAT.
      now = millis();

      if (now - lastHeartbeat >= heartbeatIntervalMs) {
        lastHeartbeat = now;
        sendHeartbeat();
      }

    } else {
      firstSyncDone = false;
      connectedSince = 0;
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// ======================================================
// LUỒNG TRUY CẬP (EXIT + MC-38 + RFID + RELAY)
// ======================================================

/*
  Luồng riêng cho phần "khóa cửa", chạy lõi 1, ưu tiên cao hơn loop().
  Sở hữu: RFID (SPI), nút Exit, cảm biến cửa MC-38, relay, thiết bị ngoại vi.
  Không dùng OLED/I2C, không gọi mạng -> luôn phản hồi nhanh.
*/
void accessTask(void* param) {
  TickType_t tick = pdMS_TO_TICKS(2);

  if (tick < 1) {
    tick = 1;
  }

  for (;;) {
    updateRfid();
    updateExitButton();
    updateDoorSensor();
    updateRelay();

    // Lệnh từ máy chủ được tách riêng cho khóa điện và cửa cuốn.
    if (serverOpenRequested) {
      serverOpenRequested = false;

      Serial.println("[ACCESS] Nhan lenh mo khoa tu Server");

      openDoor("SERVER");
    }
    vTaskDelay(tick);
  }
}

// ======================================================
// SETUP
// ======================================================

const char* resetReasonText(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    default:                return "OTHER";
  }
}

void setup() {
#if DISABLE_BROWNOUT_DETECTOR
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
#endif

  Serial.begin(115200);
  delay(300);

  esp_reset_reason_t resetReason = esp_reset_reason();

  reportMutex = xSemaphoreCreateMutex();
  oledMutex = xSemaphoreCreateMutex();


  Serial.println();
  Serial.println("==============================");
  Serial.println("ESP32 DEVKIT SMART DOOR");
  Serial.println("==============================");

  Serial.print("Ly do reset: ");
  Serial.println(resetReasonText(resetReason));

  if (resetReason == ESP_RST_BROWNOUT) {
    Serial.println("!!! SUT AP NGUON (BROWNOUT) - kiem tra nguon/cap USB/tu loc");
  }

  // Relay mặc định tắt.
  pinMode(
    RELAY_PIN,
    OUTPUT
  );

  setRelay(false);

  pinMode(
    EXIT_BUTTON_PIN,
    INPUT_PULLUP
  );

  pinMode(
    DOOR_SENSOR_PIN,
    INPUT_PULLUP
  );

  exitLastRaw =
    digitalRead(EXIT_BUTTON_PIN);

  exitStableState =
    exitLastRaw;

  doorLastRawClosed =
    readDoorClosedRaw();

  doorStableClosed =
    doorLastRawClosed;

  Wire.begin(
    OLED_SDA,
    OLED_SCL
  );

  // Tránh treo vô hạn nếu OLED/I2C có sự cố.
  Wire.setTimeOut(100);

  // I2C 400kHz: vẽ OLED nhanh gấp ~4 lần, không chặn vòng lặp RFID lâu.
  Wire.setClock(400000);

  oledAvailable =
    display.begin(
      SSD1306_SWITCHCAPVCC,
      OLED_ADDR
    );

  if (oledAvailable) {
    drawOLED(
      "SMART DOOR",
      "START",
      String("Rst:") + resetReasonText(resetReason)
    );
  } else {
    Serial.println(
      "OLED FAIL - he thong van chay"
    );
  }

  setupGarage();
  setupRfid();

  // Cho nguồn ổn định trước khi bật radio WiFi (đỉnh dòng lớn).
  delay(300);

  beginWiFi();

  /*
    Chờ Wi-Fi tối đa 5 giây.

    Trong lúc chờ vẫn xử lý Exit,
    MC-38 và relay.
  */
  unsigned long waitStart =
    millis();

  while (
    millis() - waitStart < 5000 &&
    WiFi.status() != WL_CONNECTED
  ) {
    updateRfid();
    updateExitButton();
    updateDoorSensor();
    updateRelay();
    updateGarageButton();
    updateGarage();

    // Thẻ cửa cuốn quẹt trong lúc chờ WiFi: xử lý luôn tại đây
    // (accessTask/loop chưa chạy).
    if (rfidGarageToggleRequested) {
      rfidGarageToggleRequested = false;
      toggleGarage();
    }

    // Hiện tiến trình lên OLED (nếu đang mở khóa/có thông báo thì ưu tiên).
    if (relayOpening || tempRequestPending || oledClearTemp) {
      updateOLED();
    } else {
      drawOLED(
        "SMART DOOR",
        "WIFI...",
        String("Connecting ") +
          String((millis() - waitStart) / 1000) + "s"
      );
    }

    delay(5);
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("WiFi OK: ");
    Serial.println(WiFi.localIP());

    Serial.print("RSSI: ");
    Serial.println(WiFi.RSSI());

    showTemporaryOLED(
      "SMART DOOR",
      "WIFI OK",
      WiFi.localIP().toString()
    );

    // Cấu hình và heartbeat đầu tiên do networkTask đảm nhiệm.
  } else {
    Serial.println(
      "WiFi offline - Exit van hoat dong"
    );

    showTemporaryOLED(
      "SMART DOOR",
      "OFFLINE",
      "Exit still works"
    );
  }

  /*
    Luồng mạng chạy trên lõi 0 (cùng lõi với Wi-Fi), vòng lặp chính
    ở lõi 1. Ngăn xếp 16 KB vì TLS cần nhiều bộ nhớ.
  */
  xTaskCreatePinnedToCore(
    networkTask,
    "network",
    16384,
    NULL,
    1,
    NULL,
    0
  );

  /*
    Luồng truy cập (Exit + MC-38 + RFID + relay) chạy lõi 1,
    ưu tiên 2 (cao hơn loop) để quẹt thẻ/nhấn nút phản hồi tức thì.
  */
  xTaskCreatePinnedToCore(
    accessTask,
    "access",
    6144,
    NULL,
    2,
    NULL,
    1
  );
}

// ======================================================
// LOOP
// ======================================================

void loop() {
  /*
    Phân chia luồng:
      - networkTask (lõi 0): mọi cuộc gọi HTTPS tới server.
      - accessTask  (lõi 1): RFID, nút Exit, MC-38 và relay.
      - loop()      (lõi 1): cửa cuốn (động cơ bước), OLED, WiFi reconnect.
  */
  if (serverGateRequested) {
    serverGateRequested = false;

    if (garageMoving()) {
      Serial.println("[GATE] Bo qua OPEN_GATE: cua cuon dang chay");
      queueReport("Gate: OPEN_GATE IGNORED, garage is moving");
    } else if (garageState == GARAGE_OPEN) {
      // Trạng thái lưu = đã mở (không có công tắc hành trình nên không
      // biết vị trí thật). Nếu thực tế cửa đang đóng, bấm nút cửa cuốn
      // một lần để đồng bộ lại.
      Serial.println("[GATE] Bo qua OPEN_GATE: trang thai luu la DA MO");
      queueReport("Gate: OPEN_GATE IGNORED, saved state is OPEN");
    } else {
      Serial.println("[GATE] Nhan OPEN_GATE tu server -> mo cua cuon");
      queueReport("Gate: OPEN_GATE received, opening");
      startGarage(true);
    }
  }

  if (serverGateCloseRequested) {
    serverGateCloseRequested = false;

    if (garageMoving()) {
      Serial.println("[GATE] Bo qua CLOSE_GATE: cua cuon dang chay");
    } else if (garageState == GARAGE_CLOSED) {
      Serial.println("[GATE] Bo qua CLOSE_GATE: trang thai luu la DA DONG");
      queueReport("Gate: CLOSE_GATE IGNORED, saved state is CLOSED");
    } else {
      Serial.println("[GATE] Nhan CLOSE_GATE tu server -> dong cua cuon");
      queueReport("Gate: CLOSE_GATE received, closing");
      startGarage(false);
    }
  }

  // Thẻ RFID dành cho cửa cuốn: hành vi giống nhấn nút cửa cuốn.
  if (rfidGarageToggleRequested) {
    rfidGarageToggleRequested = false;
    toggleGarage();   // tự bỏ qua nếu cửa cuốn đang chạy
  }

  updateGarageButton();
  updateGarage();

  updateOLED();
  updateWiFi();

  // Khi cửa cuốn chạy, không delay để giữ nhịp bước chính xác.
  if (garageMoving()) {
    yield();
  } else {
    delay(2);
  }
}
