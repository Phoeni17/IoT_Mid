#pragma once

// ==========================================
// Wi-Fi Configuration (2.4 GHz Network)
// ==========================================
#define WIFI_SSID     "YOUR_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

// ==========================================
// EMQX Serverless MQTT Broker (TLS / SSL)
// ==========================================
#define MQTT_BROKER    "l0600bab.ala.asia-southeast1.emqxsl.com"
#define MQTT_PORT      8883
#define MQTT_USER      "Phonesy"
#define MQTT_PASSWORD  "okay"
#define MQTT_CLIENT_ID "esp32s3-cam-iot-mid"
#define MQTT_BUFFER_SIZE 32768

// ==========================================
// MQTT Topics (EMQX -> Node-RED -> InfluxDB3 -> Grafana)
// ==========================================
#define TOPIC_TEMPERATURE    "iot_mid/dht22/temperature"
#define TOPIC_HUMIDITY       "iot_mid/dht22/humidity"
#define TOPIC_GAS            "iot_mid/mq2/gas"
#define TOPIC_LDR            "iot_mid/ldr/light"
#define TOPIC_SERVO          "iot_mid/servo/angle"
#define TOPIC_RFID_STATUS    "iot_mid/rfid/status"
#define TOPIC_CAMERA_URL     "iot_mid/camera/stream_url"
#define TOPIC_CAMERA_CMD     "iot_mid/camera/command"
#define TOPIC_CAMERA_SNAP    "iot_mid/camera/snapshot"

// ==========================================
// Camera Pins (ESP32-S3-WROOM-1 N16R8 CAM / Freenove pinout)
// ==========================================
#define CAM_PIN_PWDN   -1
#define CAM_PIN_RESET  -1
#define CAM_PIN_XCLK   15
#define CAM_PIN_SIOD   4
#define CAM_PIN_SIOC   5
#define CAM_PIN_Y9     16
#define CAM_PIN_Y8     17
#define CAM_PIN_Y7     18
#define CAM_PIN_Y6     12
#define CAM_PIN_Y5     10
#define CAM_PIN_Y4     8
#define CAM_PIN_Y3     9
#define CAM_PIN_Y2     11
#define CAM_PIN_VSYNC  6
#define CAM_PIN_HREF   7
#define CAM_PIN_PCLK   13

// ==========================================
// Peripheral Pin Definitions (Remapped around Camera & OPI PSRAM)
// Reserved by Camera:     4-13, 15-18
// Reserved by OPI PSRAM:  33-37
// Reserved by UART0 USB:  43-44
// Note: Leave microSD slot empty (GPIOs 38-40 used for RFID SPI)
//       and plug into the UART USB-C port (GPIOs 19-20 used for RGB).
// ==========================================

// Analog Sensors (ADC1 only so they work reliably with Wi-Fi)
#define PIN_MQ2_AOUT   1   // ADC1_CH0
#define PIN_LDR_AO     3   // ADC1_CH2

// Digital Sensors & I2C OLED
#define PIN_DHT22      14
#define PIN_OLED_SDA   21
#define PIN_OLED_SCL   47

// Actuators
#define PIN_SERVO      2   // Uses LEDC channel 2 (camera XCLK uses timer 0)
#define PIN_BUZZER     45  // Connect passive buzzer between GPIO 45 and GND

// Common-Anode RGB LED (COM -> 3V3)
#define PIN_RGB_R      19
#define PIN_RGB_G      20
#define PIN_RGB_B      48

// MFRC522 RFID (SPI)
#define PIN_RFID_MOSI  38
#define PIN_RFID_SCK   39
#define PIN_RFID_MISO  40
#define PIN_RFID_SS    41
#define PIN_RFID_RST   42

// Authorized RFID Card UID (4 bytes)
// Every scanned UID is printed to Serial so you can update this for your physical card.
static const uint8_t AUTHORIZED_UID[4] = {0x01, 0x02, 0x03, 0x04};

#define OLED_WIDTH     128
#define OLED_HEIGHT    64
#define OLED_ADDR      0x3C

// Publish / read interval in milliseconds
#define SENSOR_INTERVAL_MS 2000
