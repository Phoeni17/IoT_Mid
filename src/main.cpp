#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <SPI.h>
#include <MFRC522.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <DHT.h>
#include "esp_camera.h"
#include "esp_http_server.h"
#include "mbedtls/base64.h"
#include "config.h"

#define DHTTYPE DHT22

DHT dht(PIN_DHT22, DHTTYPE);
Adafruit_SSD1306 display(OLED_WIDTH, OLED_HEIGHT, &Wire, -1);
MFRC522 mfrc522(PIN_RFID_SS, PIN_RFID_RST);

WiFiClientSecure espClient;
PubSubClient mqttClient(espClient);

httpd_handle_t cameraHttpd = nullptr;
httpd_handle_t streamHttpd = nullptr;

bool oledReady = false;
bool cameraReady = false;
bool isUnlocked = false;
unsigned long lastSensorReadMs = 0;
unsigned long lastMqttReconnectAttemptMs = 0;
unsigned long feedbackUntilMs = 0;
bool showingWrongCard = false;
bool showingGrantedBanner = false;

float currentTemp = NAN;
float currentHumidity = NAN;
int currentGas = 0;
int currentLdr = 0;

// ==========================================
// Servo (LEDC Channel 2 / Timer 1 to avoid Camera XCLK on Timer 0)
// ==========================================
static constexpr uint8_t SERVO_LEDC_CHANNEL = 2;

void writeServoAngle(int angle) {
  angle = constrain(angle, 0, 180);
  uint32_t pulseUs = map(angle, 0, 180, 500, 2400);
  uint32_t duty = (pulseUs * 16384UL) / 20000UL;
  ledcWriteChannel(SERVO_LEDC_CHANNEL, duty);
}

// ==========================================
// Common-Anode RGB LED (LOW = ON, HIGH = OFF)
// ==========================================
void setRGB(bool red, bool green, bool blue) {
  digitalWrite(PIN_RGB_R, red ? LOW : HIGH);
  digitalWrite(PIN_RGB_G, green ? LOW : HIGH);
  digitalWrite(PIN_RGB_B, blue ? LOW : HIGH);
}

// ==========================================
// Camera Setup & HTTP Server (Port 80: /capture, Port 81: /stream)
// ==========================================
bool initCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = CAM_PIN_Y2;
  config.pin_d1 = CAM_PIN_Y3;
  config.pin_d2 = CAM_PIN_Y4;
  config.pin_d3 = CAM_PIN_Y5;
  config.pin_d4 = CAM_PIN_Y6;
  config.pin_d5 = CAM_PIN_Y7;
  config.pin_d6 = CAM_PIN_Y8;
  config.pin_d7 = CAM_PIN_Y9;
  config.pin_xclk = CAM_PIN_XCLK;
  config.pin_pclk = CAM_PIN_PCLK;
  config.pin_vsync = CAM_PIN_VSYNC;
  config.pin_href = CAM_PIN_HREF;
  config.pin_sccb_sda = CAM_PIN_SIOD;
  config.pin_sccb_scl = CAM_PIN_SIOC;
  config.pin_pwdn = CAM_PIN_PWDN;
  config.pin_reset = CAM_PIN_RESET;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;

  if (psramFound()) {
    config.frame_size = FRAMESIZE_QVGA; // 320x240: fast streaming & small MQTT snapshots
    config.jpeg_quality = 12;
    config.fb_count = 2;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;
    Serial.println("PSRAM detected -> using PSRAM framebuffers.");
  } else {
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 16;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
    Serial.println("WARNING: PSRAM not found -> using DRAM framebuffer.");
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed with error 0x%x\n", err);
    return false;
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s != nullptr && s->id.PID == OV3660_PID) {
    s->set_vflip(s, 1);
    s->set_brightness(s, 1);
    s->set_saturation(s, -2);
  }

  Serial.println("Camera initialized successfully.");
  return true;
}

static esp_err_t indexHandler(httpd_req_t* req) {
  static const char html[] =
      "<!DOCTYPE html><html><head><title>ESP32-S3 CAM</title></head>"
      "<body style='font-family:sans-serif;background:#111;color:#eee;text-align:center'>"
      "<h2>ESP32-S3 IoT_Mid Camera</h2>"
      "<p><a style='color:#4fc3f7' href='/capture'>Single JPEG Snapshot (/capture)</a></p>"
      "<img id='stream' style='max-width:100%;border:1px solid #444' />"
      "<script>document.getElementById('stream').src='http://'+location.hostname+':81/stream';</script>"
      "</body></html>";
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t captureHandler(httpd_req_t* req) {
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  esp_err_t res = httpd_resp_send(req, reinterpret_cast<const char*>(fb->buf), fb->len);
  esp_camera_fb_return(fb);
  return res;
}

static esp_err_t streamHandler(httpd_req_t* req) {
  static const char* STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=frame";
  static const char* STREAM_BOUNDARY = "\r\n--frame\r\n";
  static const char* STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

  char partBuf[64];
  esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  while (true) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) {
      Serial.println("Camera capture failed during stream");
      res = ESP_FAIL;
      break;
    }

    size_t hlen = snprintf(partBuf, sizeof(partBuf), STREAM_PART, fb->len);
    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) {
      res = httpd_resp_send_chunk(req, partBuf, hlen);
    }
    if (res == ESP_OK) {
      res = httpd_resp_send_chunk(req, reinterpret_cast<const char*>(fb->buf), fb->len);
    }

    esp_camera_fb_return(fb);
    if (res != ESP_OK) break;
  }
  return res;
}

void startCameraServer() {
  if (!cameraReady) return;

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port = 32768;

  httpd_uri_t indexUri = {.uri = "/", .method = HTTP_GET, .handler = indexHandler, .user_ctx = nullptr};
  httpd_uri_t captureUri = {.uri = "/capture", .method = HTTP_GET, .handler = captureHandler, .user_ctx = nullptr};

  if (httpd_start(&cameraHttpd, &config) == ESP_OK) {
    httpd_register_uri_handler(cameraHttpd, &indexUri);
    httpd_register_uri_handler(cameraHttpd, &captureUri);
  }

  httpd_config_t streamConfig = HTTPD_DEFAULT_CONFIG();
  streamConfig.server_port = 81;
  streamConfig.ctrl_port = 32769;

  httpd_uri_t streamUri = {.uri = "/stream", .method = HTTP_GET, .handler = streamHandler, .user_ctx = nullptr};

  if (httpd_start(&streamHttpd, &streamConfig) == ESP_OK) {
    httpd_register_uri_handler(streamHttpd, &streamUri);
  }

  Serial.printf("Camera web page:  http://%s/\n", WiFi.localIP().toString().c_str());
  Serial.printf("Camera snapshot:  http://%s/capture\n", WiFi.localIP().toString().c_str());
  Serial.printf("Camera stream:    http://%s:81/stream\n", WiFi.localIP().toString().c_str());
}

void publishCameraSnapshot() {
  if (!cameraReady || !mqttClient.connected()) return;

  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("Snapshot capture failed.");
    return;
  }

  size_t b64MaxLen = ((fb->len + 2) / 3) * 4 + 1;
  if (b64MaxLen + 64 > MQTT_BUFFER_SIZE) {
    Serial.printf("Snapshot too large for MQTT buffer (%u bytes raw).\n", fb->len);
    esp_camera_fb_return(fb);
    return;
  }

  uint8_t* b64Buf = static_cast<uint8_t*>(ps_malloc(b64MaxLen));
  if (!b64Buf) {
    b64Buf = static_cast<uint8_t*>(malloc(b64MaxLen));
  }
  if (!b64Buf) {
    Serial.println("Failed to allocate base64 buffer.");
    esp_camera_fb_return(fb);
    return;
  }

  size_t outLen = 0;
  if (mbedtls_base64_encode(b64Buf, b64MaxLen, &outLen, fb->buf, fb->len) == 0) {
    b64Buf[outLen] = '\0';
    bool ok = mqttClient.publish(TOPIC_CAMERA_SNAP, reinterpret_cast<const char*>(b64Buf), false);
    Serial.printf("Published MQTT snapshot (%u raw -> %u b64 bytes): %s\n",
                  fb->len, outLen, ok ? "OK" : "FAILED");
  }

  free(b64Buf);
  esp_camera_fb_return(fb);
}

// ==========================================
// OLED Display
// ==========================================
void updateOLED() {
  if (!oledReady) return;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.print("IoT_Mid");

  display.setCursor(74, 0);
  if (WiFi.status() != WL_CONNECTED) {
    display.print("No WiFi");
  } else if (!mqttClient.connected()) {
    display.print("MQTT:OFF");
  } else {
    display.print("MQTT:ON");
  }

  display.drawLine(0, 10, OLED_WIDTH - 1, 10, SSD1306_WHITE);

  if (!isUnlocked) {
    if (showingWrongCard) {
      display.setTextSize(1);
      display.setCursor(0, 22);
      display.println("WRONG CARD!");
      display.setCursor(0, 38);
      display.println("Access Denied");
    } else {
      display.setTextSize(2);
      display.setCursor(0, 20);
      display.println("LOCKED");
      display.setTextSize(1);
      display.setCursor(0, 44);
      display.println("Scan RFID Card...");
    }
    display.display();
    return;
  }

  if (showingGrantedBanner) {
    display.setTextSize(1);
    display.setCursor(0, 22);
    display.println("CARD ACCEPTED!");
    display.setCursor(0, 38);
    display.println("System Unlocked");
    display.display();
    return;
  }

  display.setCursor(0, 14);
  display.print("Temp: ");
  if (isnan(currentTemp)) {
    display.print("--.- C");
  } else {
    display.print(currentTemp, 1);
    display.print(" C");
  }

  display.setCursor(0, 26);
  display.print("Hum : ");
  if (isnan(currentHumidity)) {
    display.print("--.- %");
  } else {
    display.print(currentHumidity, 1);
    display.print(" %");
  }

  display.setCursor(0, 38);
  display.print("Gas : ");
  display.print(currentGas);

  display.setCursor(0, 50);
  display.print("LDR : ");
  display.print(currentLdr);

  display.display();
}

// ==========================================
// MQTT & Wi-Fi
// ==========================================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg;
  msg.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    msg += static_cast<char>(payload[i]);
  }
  msg.trim();
  msg.toLowerCase();

  Serial.printf("MQTT [%s]: %s\n", topic, msg.c_str());

  if (String(topic) == TOPIC_CAMERA_CMD) {
    if (msg == "capture" || msg == "snap") {
      publishCameraSnapshot();
    }
    return;
  }

  if (String(topic) == TOPIC_SERVO) {
    if (!isUnlocked) {
      Serial.println("System LOCKED - ignoring servo command.");
      return;
    }

    if (msg == "open") {
      writeServoAngle(0);
      Serial.println("Servo -> OPEN (0 deg)");
    } else if (msg == "close") {
      writeServoAngle(180);
      Serial.println("Servo -> CLOSE (180 deg)");
    } else {
      int angle = msg.toInt();
      if (angle >= 0 && angle <= 180 && (msg == "0" || angle > 0)) {
        writeServoAngle(angle);
        Serial.printf("Servo -> %d deg\n", angle);
      } else {
        Serial.println("Unknown servo payload (use 'open', 'close', or 0-180).");
      }
    }
  }
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  Serial.printf("Connecting to Wi-Fi (%s)", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long startMs = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startMs < 15000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Wi-Fi connected. IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("Wi-Fi connection timed out; will retry in loop.");
  }
}

bool reconnectMQTT() {
  Serial.print("Connecting to EMQX TLS broker...");
  if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASSWORD)) {
    Serial.println(" connected!");
    mqttClient.subscribe(TOPIC_SERVO);
    mqttClient.subscribe(TOPIC_CAMERA_CMD);

    mqttClient.publish(TOPIC_RFID_STATUS, isUnlocked ? "unlocked" : "locked", true);
    if (cameraReady) {
      String streamUrl = "http://" + WiFi.localIP().toString() + ":81/stream";
      mqttClient.publish(TOPIC_CAMERA_URL, streamUrl.c_str(), true);
    }
    return true;
  }
  Serial.print(" failed, rc=");
  Serial.println(mqttClient.state());
  return false;
}

// ==========================================
// RFID & Sensors
// ==========================================
bool isAuthorizedUID(const byte* uid, byte uidSize) {
  if (uidSize != sizeof(AUTHORIZED_UID)) return false;
  for (byte i = 0; i < uidSize; i++) {
    if (uid[i] != AUTHORIZED_UID[i]) return false;
  }
  return true;
}

void checkRFID() {
  if (isUnlocked) return;
  if (!mfrc522.PICC_IsNewCardPresent() || !mfrc522.PICC_ReadCardSerial()) {
    return;
  }

  Serial.print("Scanned Card UID:");
  for (byte i = 0; i < mfrc522.uid.size; i++) {
    Serial.printf(" %02X", mfrc522.uid.uidByte[i]);
  }
  Serial.println();

  if (isAuthorizedUID(mfrc522.uid.uidByte, mfrc522.uid.size)) {
    Serial.println("Card AUTHORIZED! Unlocking system...");
    isUnlocked = true;
    showingWrongCard = false;
    showingGrantedBanner = true;
    feedbackUntilMs = millis() + 1200;

    setRGB(false, true, false); // Hold Green
    tone(PIN_BUZZER, 1600, 250);
    if (mqttClient.connected()) {
      mqttClient.publish(TOPIC_RFID_STATUS, "unlocked", true);
    }
    publishCameraSnapshot();
    updateOLED();
  } else {
    Serial.println("Card UNAUTHORIZED! Access denied.");
    showingWrongCard = true;
    feedbackUntilMs = millis() + 1500;

    setRGB(true, false, false); // Red
    tone(PIN_BUZZER, 300, 400);
    if (mqttClient.connected()) {
      mqttClient.publish(TOPIC_RFID_STATUS, "denied", false);
    }
    publishCameraSnapshot();
    updateOLED();
  }

  mfrc522.PICC_HaltA();
  mfrc522.PCD_StopCrypto1();
}

void readAndPublishSensors() {
  float h = dht.readHumidity();
  float t = dht.readTemperature();
  int gasRaw = analogRead(PIN_MQ2_AOUT);
  int ldrRaw = analogRead(PIN_LDR_AO);

  currentGas = gasRaw;
  currentLdr = ldrRaw;

  if (isnan(h) || isnan(t)) {
    Serial.println("Failed to read from DHT22 sensor!");
  } else {
    currentTemp = t;
    currentHumidity = h;
  }

  Serial.printf("Temp: %.1f C | Hum: %.1f %% | Gas: %d | LDR: %d\n",
                currentTemp, currentHumidity, currentGas, currentLdr);

  if (mqttClient.connected()) {
    char buf[16];

    if (!isnan(currentTemp)) {
      dtostrf(currentTemp, 1, 2, buf);
      mqttClient.publish(TOPIC_TEMPERATURE, buf);
    }
    if (!isnan(currentHumidity)) {
      dtostrf(currentHumidity, 1, 2, buf);
      mqttClient.publish(TOPIC_HUMIDITY, buf);
    }

    snprintf(buf, sizeof(buf), "%d", currentGas);
    mqttClient.publish(TOPIC_GAS, buf);

    snprintf(buf, sizeof(buf), "%d", currentLdr);
    mqttClient.publish(TOPIC_LDR, buf);
  }

  updateOLED();
}

// ==========================================
// Setup & Main Loop
// ==========================================
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== IoT_Mid ESP32-S3-CAM Booting ===");

  // Initialize Camera first so LEDC Timer 0 / Channel 0 is reserved for XCLK
  cameraReady = initCamera();

  // RGB LED (Common Anode) -> start Blue (locked, waiting for card)
  pinMode(PIN_RGB_R, OUTPUT);
  pinMode(PIN_RGB_G, OUTPUT);
  pinMode(PIN_RGB_B, OUTPUT);
  setRGB(false, false, true);

  pinMode(PIN_BUZZER, OUTPUT);

  // Servo (50 Hz, 14-bit LEDC PWM on Channel 2 -> separate from Camera XCLK)
  ledcAttachChannel(PIN_SERVO, 50, 14, SERVO_LEDC_CHANNEL);
  writeServoAngle(0);
  Serial.println("Servo initialized (0 deg).");

  // I2C & SSD1306 OLED (non-fatal if OLED is not wired yet)
  Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL);
  if (display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    oledReady = true;
    updateOLED();
  } else {
    Serial.println("WARNING: SSD1306 OLED not detected (continuing without OLED).");
  }

  // SPI & MFRC522 RFID
  SPI.begin(PIN_RFID_SCK, PIN_RFID_MISO, PIN_RFID_MOSI);
  delay(50);
  mfrc522.PCD_Init();
  mfrc522.PCD_DumpVersionToSerial();
  Serial.println("RFID Reader initialized. Waiting for authorized card...");

  // Sensors
  dht.begin();
  analogReadResolution(12); // 0 - 4095 for ESP32-S3 ADC1

  // Wi-Fi, Camera HTTP Server & EMQX TLS MQTT
  connectWiFi();
  if (WiFi.status() == WL_CONNECTED) {
    startCameraServer();
  }

  espClient.setInsecure();
  mqttClient.setBufferSize(MQTT_BUFFER_SIZE);
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);

  updateOLED();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
    if (WiFi.status() == WL_CONNECTED && cameraReady && cameraHttpd == nullptr) {
      startCameraServer();
    }
  }

  if (WiFi.status() == WL_CONNECTED && !mqttClient.connected()) {
    unsigned long now = millis();
    if (now - lastMqttReconnectAttemptMs >= 5000) {
      lastMqttReconnectAttemptMs = now;
      if (reconnectMQTT()) {
        lastMqttReconnectAttemptMs = 0;
        updateOLED();
      }
    }
  } else if (mqttClient.connected()) {
    mqttClient.loop();
  }

  unsigned long now = millis();
  if (showingWrongCard && now >= feedbackUntilMs) {
    showingWrongCard = false;
    setRGB(false, false, true);
    updateOLED();
  }
  if (showingGrantedBanner && now >= feedbackUntilMs) {
    showingGrantedBanner = false;
    lastSensorReadMs = now - SENSOR_INTERVAL_MS;
  }

  checkRFID();

  if (isUnlocked && !showingGrantedBanner) {
    if (now - lastSensorReadMs >= SENSOR_INTERVAL_MS) {
      lastSensorReadMs = now;
      readAndPublishSensors();
    }
  }
}
