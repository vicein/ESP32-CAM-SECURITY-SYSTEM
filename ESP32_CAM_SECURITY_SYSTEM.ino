/*
  DIY ESP32-CAM Security Camera
  Board: AI-Thinker ESP32-CAM + OV2640
  Features:
    - Camera-only motion detection (no HC-SR04, no external resistors)
    - Local status and snapshot endpoints
    - Outbound secure WebSocket connection to Render
    - JPEG frame relay to Render dashboard
    - Telegram photo alerts

  Arduino libraries:
    - WebSockets by Markus Sattler (Links2004)
    - ESP32 Arduino core (includes esp_camera, WiFi, HTTPClient)
  Select board: AI Thinker ESP32-CAM
*/

#include "esp_camera.h"
#include "img_converters.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <WebSocketsClient.h>

// ------------------------- USER SETTINGS -------------------------
const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

// Render host only, without https:// or trailing slash.
const char* RENDER_HOST = "YOUR-SERVICE.onrender.com";
const uint16_t RENDER_PORT = 443;
const char* DEVICE_TOKEN = "REPLACE_WITH_LONG_RANDOM_DEVICE_TOKEN";

// Telegram bot token and chat ID. Leave blank to disable Telegram.
const char* TELEGRAM_BOT_TOKEN = "";
const char* TELEGRAM_CHAT_ID = "";

// Motion tuning:
static const uint8_t MOTION_PIXEL_STEP = 4;       // sample every 4 pixels
static const uint8_t MOTION_DELTA_THRESHOLD = 22; // per-sample brightness change
static const uint8_t MOTION_PERCENT_THRESHOLD = 9; // percent of sampled pixels changed
static const uint8_t MOTION_CONFIRM_FRAMES = 3;   // consecutive changed frames
static const uint32_t MOTION_COOLDOWN_MS = 20000;
static const uint32_t FRAME_SEND_INTERVAL_MS = 350; // ~2.8 fps to Render
static const uint32_t WIFI_RETRY_MS = 10000;
static const uint32_t WS_RETRY_MS = 5000;

// ------------------------- AI-THINKER CAMERA PINS -------------------------
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

WebServer localServer(80);
WebSocketsClient renderSocket;

uint8_t* previousGray = nullptr;
size_t graySampleCount = 0;
bool havePreviousFrame = false;
bool motionLatched = false;
uint8_t motionConfirmCount = 0;
uint32_t lastMotionAlertMs = 0;
uint32_t lastFrameSendMs = 0;
uint32_t lastWifiRetryMs = 0;
uint32_t lastWsRetryMs = 0;
bool wsAuthenticated = false;
bool wsConnected = false;
bool wsStarted = false;
bool pendingTelegramAlert = false;
String lastMotionText = "No motion detected";
String lastAlertText = "No alert sent";
uint32_t motionEvents = 0;

bool cameraReady = false;

// Capture access is serialized because the camera driver has a finite frame-buffer pool.
SemaphoreHandle_t cameraMutex = nullptr;

String jsonEscape(const String& input) {
  String out;
  for (size_t i = 0; i < input.length(); i++) {
    char c = input[i];
    if (c == '"' || c == '\\') out += '\\';
    if (c >= 32) out += c;
  }
  return out;
}

bool initializeCamera() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 12;
  config.fb_count = psramFound() ? 2 : 1;
  config.grab_mode = CAMERA_GRAB_LATEST;
  config.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x\n", err);
    return false;
  }

  sensor_t* sensor = esp_camera_sensor_get();
  if (sensor) {
    sensor->set_brightness(sensor, 0);
    sensor->set_contrast(sensor, 0);
    sensor->set_saturation(sensor, 0);
  }
  Serial.printf("Camera ready. PSRAM: %s\n", psramFound() ? "yes" : "no");
  return true;
}

camera_fb_t* acquireFrame(uint32_t waitMs = 1500) {
  if (!cameraMutex || xSemaphoreTake(cameraMutex, pdMS_TO_TICKS(waitMs)) != pdTRUE) {
    return nullptr;
  }
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) xSemaphoreGive(cameraMutex);
  return fb;
}

void releaseFrame(camera_fb_t* fb) {
  if (fb) esp_camera_fb_return(fb);
  if (cameraMutex) xSemaphoreGive(cameraMutex);
}

bool sendTelegramPhoto(const uint8_t* jpeg, size_t jpegLen) {
  if (!TELEGRAM_BOT_TOKEN[0] || !TELEGRAM_CHAT_ID[0] || WiFi.status() != WL_CONNECTED) {
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient https;
  String url = String("https://api.telegram.org/bot") + TELEGRAM_BOT_TOKEN + "/sendPhoto";
  if (!https.begin(client, url)) return false;

  String boundary = "----JBcamBoundary7MA4YWxk";
  String head = "--" + boundary + "\r\n"
                "Content-Disposition: form-data; name=\"chat_id\"\r\n\r\n" +
                String(TELEGRAM_CHAT_ID) + "\r\n--" + boundary + "\r\n"
                "Content-Disposition: form-data; name=\"photo\"; filename=\"motion.jpg\"\r\n"
                "Content-Type: image/jpeg\r\n\r\n";
  String tail = "\r\n--" + boundary + "--\r\n";
  size_t totalLen = head.length() + jpegLen + tail.length();
  uint8_t* body = (uint8_t*)malloc(totalLen);
  if (!body) {
    https.end();
    return false;
  }
  memcpy(body, head.c_str(), head.length());
  memcpy(body + head.length(), jpeg, jpegLen);
  memcpy(body + head.length() + jpegLen, tail.c_str(), tail.length());

  https.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
  https.setTimeout(15000);
  int code = https.POST(body, totalLen);
  free(body);
  https.end();
  Serial.printf("Telegram sendPhoto HTTP status: %d\n", code);
  return code >= 200 && code < 300;
}

void sendMotionAlert() {
  camera_fb_t* fb = acquireFrame(2500);
  if (!fb) {
    lastAlertText = "Motion detected; camera snapshot unavailable";
    Serial.println(lastAlertText);
    return;
  }

  // Copy before releasing the camera frame buffer.
  uint8_t* copy = (uint8_t*)malloc(fb->len);
  size_t len = fb->len;
  if (copy) memcpy(copy, fb->buf, len);
  releaseFrame(fb);

  if (!copy) {
    lastAlertText = "Motion detected; insufficient memory for snapshot";
    return;
  }

  bool ok = sendTelegramPhoto(copy, len);
  free(copy);
  lastAlertText = ok ? "Telegram photo sent" : "Telegram not configured or send failed";
  Serial.println(lastAlertText);
}

bool calculateMotion(camera_fb_t* fb, uint8_t*& currentGray, size_t& sampleCount,
                     uint8_t& changedPercent) {
  currentGray = nullptr;
  sampleCount = 0;
  changedPercent = 0;
  if (!fb || fb->format != PIXFORMAT_JPEG) return false;

  const uint16_t w = fb->width;
  const uint16_t h = fb->height;
  const size_t rgbBytes = (size_t)w * h * 3;
  uint8_t* rgb = (uint8_t*)malloc(rgbBytes);
  if (!rgb) return false;

  if (!fmt2rgb888(fb->buf, fb->len, PIXFORMAT_JPEG, rgb)) {
    free(rgb);
    return false;
  }

  const uint16_t cols = (w + MOTION_PIXEL_STEP - 1) / MOTION_PIXEL_STEP;
  const uint16_t rows = (h + MOTION_PIXEL_STEP - 1) / MOTION_PIXEL_STEP;
  sampleCount = (size_t)cols * rows;
  currentGray = (uint8_t*)malloc(sampleCount);
  if (!currentGray) {
    free(rgb);
    return false;
  }

  size_t idx = 0;
  size_t changed = 0;
  for (uint16_t y = 0; y < h; y += MOTION_PIXEL_STEP) {
    for (uint16_t x = 0; x < w; x += MOTION_PIXEL_STEP) {
      size_t p = ((size_t)y * w + x) * 3;
      // Integer luma approximation.
      uint8_t lum = (uint8_t)((77U * rgb[p] + 150U * rgb[p + 1] + 29U * rgb[p + 2]) >> 8);
      currentGray[idx] = lum;
      if (havePreviousFrame && idx < graySampleCount) {
        int diff = (int)lum - (int)previousGray[idx];
        if (abs(diff) >= MOTION_DELTA_THRESHOLD) changed++;
      }
      idx++;
    }
  }
  free(rgb);

  if (havePreviousFrame && graySampleCount == sampleCount) {
    changedPercent = (uint8_t)((changed * 100U) / sampleCount);
  }
  return true;
}

void reportMotionToRender() {
  if (wsConnected && wsAuthenticated) {
    String payload = "{\"type\":\"motion\",\"detected\":true,\"message\":\"Motion detected\",\"event_count\":" +
                     String(motionEvents) + "}";
    renderSocket.sendTXT(payload);
  }
}

void processMotionFrame(camera_fb_t* fb) {
  uint8_t* current = nullptr;
  size_t count = 0;
  uint8_t changedPercent = 0;
  bool ok = calculateMotion(fb, current, count, changedPercent);
  if (!ok || !current) return;

  if (havePreviousFrame && count == graySampleCount &&
      changedPercent >= MOTION_PERCENT_THRESHOLD) {
    if (motionConfirmCount < 255) motionConfirmCount++;
  } else {
    motionConfirmCount = 0;
  }

  if (previousGray) free(previousGray);
  previousGray = current;
  graySampleCount = count;
  havePreviousFrame = true;

  if (!motionLatched && motionConfirmCount >= MOTION_CONFIRM_FRAMES) {
    motionLatched = true;
    motionConfirmCount = 0;
    motionEvents++;
    lastMotionText = "Motion detected";
    Serial.printf("MOTION DETECTED (%lu)\n", (unsigned long)motionEvents);
    reportMotionToRender();

    uint32_t now = millis();
    if (lastMotionAlertMs == 0 || now - lastMotionAlertMs >= MOTION_COOLDOWN_MS) {
      lastMotionAlertMs = now;
      sendMotionAlert();
    } else {
      Serial.println("Telegram alert suppressed by cooldown.");
    }
  }

  // Rearm after several stable frames.
  if (motionLatched && changedPercent < (MOTION_PERCENT_THRESHOLD / 2)) {
    static uint8_t stableFrames = 0;
    if (++stableFrames >= 12) {
      motionLatched = false;
      stableFrames = 0;
      lastMotionText = "Area clear; monitoring";
      Serial.println("Area stable; motion detector rearmed.");
      if (wsConnected && wsAuthenticated) {
        renderSocket.sendTXT("{\"type\":\"motion\",\"detected\":false,\"message\":\"Area clear; monitoring\"}");
      }
    }
  }
}

void sendFrameToRender() {
  if (!wsConnected || !wsAuthenticated || millis() - lastFrameSendMs < FRAME_SEND_INTERVAL_MS) return;
  lastFrameSendMs = millis();

  camera_fb_t* fb = acquireFrame(1200);
  if (!fb) return;

  // The WebSocket library sends synchronously; release the camera only after send.
  bool sent = renderSocket.sendBIN(fb->buf, fb->len);
  releaseFrame(fb);
  if (!sent) Serial.println("Render frame send failed.");
}

void onRenderWebSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      wsConnected = true;
      wsAuthenticated = false;
      Serial.println("Connected to Render WebSocket; authenticating...");
      renderSocket.sendTXT(String("{\"type\":\"auth\",\"token\":\"") + DEVICE_TOKEN + "\"}");
      break;
    case WStype_DISCONNECTED:
      wsConnected = false;
      wsAuthenticated = false;
      Serial.println("Render WebSocket disconnected.");
      break;
    case WStype_TEXT: {
      String msg;
      for (size_t i = 0; i < length; i++) msg += (char)payload[i];
      if (msg.indexOf("\"authenticated\":true") >= 0) {
        wsAuthenticated = true;
        Serial.println("Render device authenticated.");
      } else if (msg.indexOf("\"error\"") >= 0) {
        Serial.printf("Render response: %s\n", msg.c_str());
      }
      break;
    }
    default:
      break;
  }
}

void connectRenderSocket() {
  if (WiFi.status() != WL_CONNECTED || wsStarted) return;
  if (millis() - lastWsRetryMs < WS_RETRY_MS) return;
  lastWsRetryMs = millis();

  renderSocket.onEvent(onRenderWebSocketEvent);
  renderSocket.setReconnectInterval(WS_RETRY_MS);
  renderSocket.enableHeartbeat(15000, 3000, 2);
  renderSocket.beginSSL(RENDER_HOST, RENDER_PORT, "/ws/device");
  wsStarted = true;
}

void handleLocalRoot() {
  String html = R"HTML(
<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-CAM Status</title><style>body{font:16px Arial;background:#101827;color:#eef2ff;margin:24px}
.card{max-width:620px;margin:auto;background:#1e293b;padding:22px;border-radius:14px}
a{color:#7dd3fc}button{padding:10px 14px}</style></head><body><div class="card">
<h2>DIY Security Camera</h2><p>Local device status page.</p>
<p><a href="/capture">Open snapshot</a></p><p><a href="/status">View JSON status</a></p>
<p>Remote live dashboard is hosted on your Render service.</p></div></body></html>)HTML";
  localServer.send(200, "text/html", html);
}

void handleLocalCapture() {
  camera_fb_t* fb = acquireFrame(2000);
  if (!fb) {
    localServer.send(503, "text/plain", "Camera busy");
    return;
  }
  WiFiClient client = localServer.client();
  localServer.setContentLength(fb->len);
  localServer.send(200, "image/jpeg", "");
  client.write(fb->buf, fb->len);
  releaseFrame(fb);
}

void handleLocalStatus() {
  String json = "{\"wifi\":\"" + String(WiFi.status() == WL_CONNECTED ? "connected" : "disconnected") +
    "\",\"render\":\"" + String(wsAuthenticated ? "connected" : "disconnected") +
    "\",\"motion\":\"" + jsonEscape(lastMotionText) +
    "\",\"last_alert\":\"" + jsonEscape(lastAlertText) +
    "\",\"motion_events\":" + String(motionEvents) + "}";
  localServer.send(200, "application/json", json);
}

void startLocalServer() {
  localServer.on("/", HTTP_GET, handleLocalRoot);
  localServer.on("/capture", HTTP_GET, handleLocalCapture);
  localServer.on("/status", HTTP_GET, handleLocalStatus);
  localServer.begin();
}

void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  if (millis() - lastWifiRetryMs >= WIFI_RETRY_MS) {
    lastWifiRetryMs = millis();
    Serial.println("Wi-Fi disconnected; reconnecting...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nStarting camera-only DIY Security Camera...");

  cameraMutex = xSemaphoreCreateMutex();
  if (!cameraMutex) {
    Serial.println("Could not create camera mutex.");
    while (true) delay(1000);
  }

  if (!initializeCamera()) {
    Serial.println("Camera initialization failed. Check ribbon cable and power.");
    while (true) delay(1000);
  }
  cameraReady = true;

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to Wi-Fi");
  uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) {
    delay(400);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Local status page: http://");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("Wi-Fi not connected yet; reconnect will continue.");
  }

  startLocalServer();
  lastWifiRetryMs = millis();
  lastWsRetryMs = millis() - WS_RETRY_MS;
  Serial.println("Camera motion detection active. No ultrasonic sensor required.");
}

void loop() {
  maintainWiFi();
  localServer.handleClient();

  if (WiFi.status() == WL_CONNECTED) {
    connectRenderSocket();
    renderSocket.loop();
    sendFrameToRender();
  }

  // Separate camera capture for motion analysis.
  static uint32_t lastAnalysisMs = 0;
  if (cameraReady && millis() - lastAnalysisMs >= 450) {
    lastAnalysisMs = millis();
    camera_fb_t* fb = acquireFrame(1000);
    if (fb) {
      processMotionFrame(fb);
      releaseFrame(fb);
    }
    if (pendingTelegramAlert) {
      pendingTelegramAlert = false;
      sendMotionAlert();
    }
  }
  delay(2);
}
