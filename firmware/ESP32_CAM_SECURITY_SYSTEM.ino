/*
 * JB CAM SECURITY - AI-Thinker ESP32-CAM + OV2640
 * Camera-only motion detection and authenticated Render WebSocket control.
 * No HC-SR04, PIR sensor, TRIG/ECHO wiring, or resistor divider is used.
 *
 * Arduino libraries to install:
 *   1) WebSockets by Markus Sattler (Links2004)
 *   2) ArduinoJson by Benoit Blanchon (v7)
 * ESP32 board package supplies esp_camera and img_converters.
 */
#include "esp_camera.h"
#include "img_converters.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include "esp_http_server.h"

// -------------------- EDIT THESE SETTINGS --------------------
const char* WIFI_SSID = "Jb";
const char* WIFI_PASSWORD = "32323qwerty";
const char* RENDER_HOST = "jb-camera-v1.onrender.com"; // hostname only; no https://
const uint16_t RENDER_PORT = 443;
const char* DEVICE_TOKEN = "iYCW.lzc5COzK2r6kc_kW2ZBR1kcv1ghNLKQS-fE8gFYcq2BM";
const char* TELEGRAM_BOT_TOKEN = "9250266722:AAG_-loDv4HRsngRVHiZkW9_Rs592ZzPdiA"; // optional; blank disables Telegram
const char* TELEGRAM_CHAT_ID = "9260933788a";   // optional; blank disables Telegram

// -------------------- AI-THINKER CAMERA PINS --------------------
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
#define FLASH_LED_GPIO     4

static const uint32_t WIFI_RETRY_MS = 10000;
static const uint32_t FRAME_INTERVAL_MS = 90;      // was 120 — target ~11 fps
static const uint32_t MOTION_INTERVAL_MS = 500;    // was 450 — keep decode out of the stream's way
static const uint32_t WS_RETRY_MS = 5000;
static const uint8_t SAMPLE_STEP = 4;              // leave at 4 — lowering it slows every motion pass

WebServer localServer(80);
httpd_handle_t streamHttpServer = nullptr;
WebSocketsClient renderSocket;
Preferences wifiPrefs;
String activeWifiSsid, activeWifiPassword;
String setupApPassword;
bool recoveryApActive = false;
SemaphoreHandle_t cameraMutex;

bool wsStarted = false;
bool dnsApplied = false;
bool wsConnected = false;
bool wsAuthenticated = false;
bool streamEnabled = true;
bool forceSnapshot = false;
bool motionEnabled = true;
bool telegramEnabled = true;
bool flashOn = false;
bool autoFlashOnMotion = false;
uint32_t dynamicFrameIntervalMs = 250;
bool motionLatched = false;
bool havePreviousFrame = false;
uint8_t motionSensitivity = 9; // percent of sampled pixels changed
uint8_t motionConfirmFrames = 3;
uint16_t motionCooldownSeconds = 20;
uint8_t motionConfirmCount = 0;
uint8_t stableFrameCount = 0;
float deviceZoom = 1.0f;
int currentBrightness = 0, currentContrast = 0, currentSaturation = 0;
int currentQuality = 12;
framesize_t currentFrameSize = FRAMESIZE_QVGA;
uint8_t* previousGray = nullptr;
size_t previousGrayCount = 0;
uint32_t lastFrameMs = 0, lastMotionMs = 0, lastMotionAnalysisMs = 0, lastTelegramMs = 0, lastWifiRetryMs = 0, lastWsRetryMs = 0, lastStatusMs = 0;
uint32_t motionEventCount = 0;
String lastMotionMessage = "Monitoring";
String lastAlertMessage = "Telegram not configured";

struct TelegramJob { uint8_t* jpeg; size_t length; };
void telegramTask(void* parameter);

void* largeAlloc(size_t n) {
  return psramFound() ? (void*)ps_malloc(n) : (void*)malloc(n);
}

void setFlashLed(bool on) {
  digitalWrite(FLASH_LED_GPIO, on ? HIGH : LOW);
  flashOn = on;
}

void sendAck(const String& commandId, const String& message, bool ok = true) {
  if (!wsConnected || !wsAuthenticated) return;
  StaticJsonDocument<256> doc;
  doc["type"] = "ack";
  doc["command_id"] = commandId;
  doc["ok"] = ok;
  doc["message"] = message;
  String out;
  serializeJson(doc, out);
  renderSocket.sendTXT(out);
}

void sendStatus(const String& message) {
  if (!wsConnected || !wsAuthenticated) return;
  StaticJsonDocument<192> doc;
  doc["type"] = "status";
  doc["message"] = message;
  String out;
  serializeJson(doc, out);
  renderSocket.sendTXT(out);
}

framesize_t parseFrameSize(const String& name, bool& valid) {
  valid = true;
  if (name == "QQVGA") return FRAMESIZE_QQVGA;
  if (name == "QVGA") return FRAMESIZE_QVGA;
  if (name == "VGA") return FRAMESIZE_VGA;
  if (name == "SVGA") return FRAMESIZE_SVGA;
  valid = false;
  return currentFrameSize;
}

bool connectToNetwork(const String& ssid, const String& password, uint32_t timeoutMs) {
  if (!ssid.length()) return false;
  WiFi.disconnect(true, false);
  recoveryApActive = false;
  delay(250);
  WiFi.mode(WIFI_STA);
  dnsApplied = false;
  WiFi.config(IPAddress((uint32_t)0), IPAddress((uint32_t)0), IPAddress((uint32_t)0)); // DHCP
  WiFi.begin(ssid.c_str(), password.c_str());
  uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < timeoutMs) delay(250);
  return WiFi.status() == WL_CONNECTED;
}

void startRecoveryAccessPoint() {
  if (recoveryApActive) return;
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_AP);
  String mac = WiFi.macAddress(); mac.replace(":", "");
  setupApPassword = "JBcam-" + mac.substring(mac.length() - 6);
  String apName = "JB-CAM-SETUP-" + mac.substring(mac.length() - 4);
  recoveryApActive = WiFi.softAP(apName.c_str(), setupApPassword.c_str());
  Serial.println("Wi-Fi recovery mode enabled");
  Serial.print("Connect to hotspot: "); Serial.println(apName);
  Serial.print("Hotspot password: "); Serial.println(setupApPassword);
  Serial.println("Then open http://192.168.4.1");
}

bool applyWifiCredentials(const String& ssid, const String& password) {
  if (!connectToNetwork(ssid, password, 18000)) return false;
  activeWifiSsid = ssid; activeWifiPassword = password;
  wifiPrefs.putString("ssid", activeWifiSsid);
  wifiPrefs.putString("pass", activeWifiPassword);
  recoveryApActive = false;
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  wsStarted = false; wsConnected = false; wsAuthenticated = false;
  lastWsRetryMs = millis() - WS_RETRY_MS;
  Serial.print("Connected to new Wi-Fi: "); Serial.println(activeWifiSsid);
  Serial.print("New camera IP: "); Serial.println(WiFi.localIP());
  return true;
}

void handleLocalWifiPage() {
  String html = "<!doctype html><html><meta name='viewport' content='width=device-width'><title>JB CAM Wi-Fi setup</title><body style='font:17px Arial;background:#101827;color:white;padding:24px'><h2>JB CAM Wi-Fi recovery</h2><form method='post' action='/wifi'><p>Wi-Fi name (SSID)<br><input name='ssid' required style='padding:10px;width:95%'></p><p>Password<br><input name='password' type='password' style='padding:10px;width:95%'></p><button style='padding:12px'>Connect camera</button></form><p>Camera will restart its network connection after you submit.</p></body></html>";
  localServer.send(200, "text/html", html);
}

void handleLocalWifiSave() {
  String ssid = localServer.arg("ssid");
  String password = localServer.arg("password");
  if (!ssid.length() || ssid.length() > 32 || password.length() > 63) {
    localServer.send(400, "text/plain", "Invalid Wi-Fi name or password length"); return;
  }
  if (applyWifiCredentials(ssid, password)) localServer.send(200, "text/html", "<h2>Connected. You can close this page.</h2>");
  else { startRecoveryAccessPoint(); localServer.send(400, "text/html", "<h2>Could not connect to that Wi-Fi.</h2><p>Recovery hotspot restarted. Reconnect to it and try again.</p>"); }
}

void handleCameraCommand(JsonDocument& doc) {
  String command = doc["command"] | "";
  String commandId = doc["command_id"] | "";
  if (command == "wifi") {
    String ssid = doc["ssid"] | "";
    String password = doc["password"] | "";
    if (!ssid.length() || ssid.length() > 32 || password.length() > 63) {
      sendAck(commandId, "Invalid Wi-Fi credentials", false); return;
    }
    String oldSsid = activeWifiSsid, oldPassword = activeWifiPassword;
    sendStatus("Applying new Wi-Fi settings; camera will reconnect shortly");
    if (applyWifiCredentials(ssid, password)) sendAck(commandId, "New Wi-Fi connected and saved");
    else {
      Serial.println("New Wi-Fi failed; restoring previous network");
      if (oldSsid.length() && connectToNetwork(oldSsid, oldPassword, 18000)) {
        activeWifiSsid = oldSsid; activeWifiPassword = oldPassword;
        sendAck(commandId, "New Wi-Fi failed; previous network restored", false);
        lastWsRetryMs = millis() - WS_RETRY_MS;
      } else {
        sendAck(commandId, "New Wi-Fi failed; recovery hotspot starting", false);
        startRecoveryAccessPoint();
      }
    }
    return;
  }
  sensor_t* sensor = esp_camera_sensor_get();
  if (!sensor) { sendAck(commandId, "Camera sensor unavailable", false); return; }

  if (command == "stream") {
    streamEnabled = doc["enabled"] | true;
    sendAck(commandId, streamEnabled ? "Live stream enabled" : "Live stream paused");
    return;
  }
  if (command == "snapshot") {
    forceSnapshot = true;
    sendAck(commandId, "Snapshot queued");
    return;
  }
  if (command == "image") {
    int b = doc["brightness"] | currentBrightness;
    int c = doc["contrast"] | currentContrast;
    int s = doc["saturation"] | currentSaturation;
    int q = doc["quality"] | currentQuality;
    String resolution = doc["resolution"] | "QVGA";
    bool valid = false;
    framesize_t fs = parseFrameSize(resolution, valid);
    if (!valid || b < -2 || b > 2 || c < -2 || c > 2 || s < -2 || s > 2 || q < 10 || q > 63) {
      sendAck(commandId, "Invalid image settings", false); return;
    }
    bool ok = sensor->set_brightness(sensor, b) == 0 &&
              sensor->set_contrast(sensor, c) == 0 &&
              sensor->set_saturation(sensor, s) == 0 &&
              sensor->set_quality(sensor, q) == 0 &&
              sensor->set_framesize(sensor, fs) == 0;
    if (ok) {
      currentBrightness = b; currentContrast = c; currentSaturation = s;
      currentQuality = q; currentFrameSize = fs;
      havePreviousFrame = false;
      sendAck(commandId, "Image settings applied");
    } else sendAck(commandId, "One or more sensor settings failed", false);
    return;
  }
  if (command == "zoom") {
    float z = doc["factor"] | 1.0f;
    if (z < 1.0f || z > 3.0f) { sendAck(commandId, "Zoom must be 1.0x to 3.0x", false); return; }
    deviceZoom = z;
    sendAck(commandId, String("Camera-side digital crop set to ") + String(deviceZoom, 1) + "x");
    return;
  }
  if (command == "motion") {
    bool enabled = doc["enabled"] | true;
    int sensitivity = doc["sensitivity"] | 9;
    int confirm = doc["confirm_frames"] | 3;
    int cooldown = doc["cooldown_seconds"] | 20;
    if (sensitivity < 3 || sensitivity > 30 || confirm < 1 || confirm > 8 || cooldown < 5 || cooldown > 600) {
      sendAck(commandId, "Invalid motion settings", false); return;
    }
    motionEnabled = enabled;
    motionSensitivity = (uint8_t)sensitivity;
    motionConfirmFrames = (uint8_t)confirm;
    motionCooldownSeconds = (uint16_t)cooldown;
    motionConfirmCount = 0;
    if (!motionEnabled) { motionLatched = false; lastMotionMessage = "Motion detection disabled"; if (flashOn && autoFlashOnMotion) setFlashLed(false); }
    else lastMotionMessage = "Motion monitoring armed";
    sendAck(commandId, "Motion settings applied");
    return;
  }
  if (command == "telegram") {
    telegramEnabled = doc["enabled"] | true;
    sendAck(commandId, telegramEnabled ? "Telegram alerts enabled" : "Telegram alerts disabled");
    return;
  }
  if (command == "flash") {
    autoFlashOnMotion = doc["auto_motion"] | autoFlashOnMotion;
    if (doc["enabled"].is<bool>()) {
      bool enabled = doc["enabled"] | false;
      setFlashLed(enabled);
      sendAck(commandId, enabled ? "Flash light on" : "Flash light off");
    } else {
      sendAck(commandId, autoFlashOnMotion ? "Automatic motion flash enabled" : "Automatic motion flash disabled");
    }
    return;
  }
  sendAck(commandId, "Unknown command", false);
}

void onRenderEvent(WStype_t type, uint8_t* payload, size_t length) {
  if (type == WStype_CONNECTED) {
    wsConnected = true;
    wsAuthenticated = false;
    StaticJsonDocument<256> auth;
    auth["type"] = "auth";
    auth["token"] = DEVICE_TOKEN;
    String out; serializeJson(auth, out);
    renderSocket.sendTXT(out);
    Serial.println("Render socket connected; authenticating device...");
  } else if (type == WStype_DISCONNECTED) {
    wsConnected = false; wsAuthenticated = false;
    Serial.println("Render socket disconnected");
  } else if (type == WStype_TEXT) {
    String message;
    for (size_t i = 0; i < length; ++i) message += (char)payload[i];
    StaticJsonDocument<768> doc;
    DeserializationError err = deserializeJson(doc, message);
    if (err) return;
    if (doc["authenticated"] | false) {
      wsAuthenticated = true;
      dynamicFrameIntervalMs = 250;
      Serial.println("Render device authentication successful");
      sendStatus("ESP32-CAM authenticated and ready");
      return;
    }
    if (doc["type"] == "command") handleCameraCommand(doc);
    if (doc["error"].is<const char*>()) Serial.println((const char*)doc["error"]);
  }
}

void connectRender() {
  if (WiFi.status() != WL_CONNECTED || wsStarted || millis() - lastWsRetryMs < WS_RETRY_MS) return;
  lastWsRetryMs = millis();
  renderSocket.onEvent(onRenderEvent);
  renderSocket.setReconnectInterval(WS_RETRY_MS);
  renderSocket.enableHeartbeat(15000, 3000, 2);
  renderSocket.beginSSL(RENDER_HOST, RENDER_PORT, "/ws/device");
  wsStarted = true;
}

bool decodeRgb(camera_fb_t* fb, uint8_t** rgbOut, size_t* bytesOut) {
  if (!fb || fb->format != PIXFORMAT_JPEG) return false;
  size_t bytes = (size_t)fb->width * fb->height * 3;
  uint8_t* rgb = (uint8_t*)largeAlloc(bytes);
  if (!rgb) return false;
  if (!fmt2rgb888(fb->buf, fb->len, PIXFORMAT_JPEG, rgb)) { free(rgb); return false; }
  *rgbOut = rgb; *bytesOut = bytes;
  return true;
}

void updateMotion(camera_fb_t* fb) {
  if (!motionEnabled) return;
  uint8_t* rgb = nullptr; size_t rgbBytes = 0;
  if (!decodeRgb(fb, &rgb, &rgbBytes)) return;
  const uint16_t w = fb->width, h = fb->height;
  size_t cols = (w + SAMPLE_STEP - 1) / SAMPLE_STEP;
  size_t rows = (h + SAMPLE_STEP - 1) / SAMPLE_STEP;
  size_t count = cols * rows;
  uint8_t* gray = (uint8_t*)largeAlloc(count);
  if (!gray) { free(rgb); return; }
  size_t idx = 0, changed = 0;
  for (uint16_t y = 0; y < h; y += SAMPLE_STEP) {
    for (uint16_t x = 0; x < w; x += SAMPLE_STEP) {
      size_t p = ((size_t)y * w + x) * 3;
      uint8_t lum = (uint8_t)((77U * rgb[p] + 150U * rgb[p + 1] + 29U * rgb[p + 2]) >> 8);
      gray[idx] = lum;
      if (havePreviousFrame && count == previousGrayCount && abs((int)lum - (int)previousGray[idx]) > 24) changed++;
      idx++;
    }
  }
  free(rgb);
  uint8_t changedPercent = 0;
  if (havePreviousFrame && count == previousGrayCount && count) changedPercent = (uint8_t)(changed * 100 / count);
  if (previousGray) free(previousGray);
  previousGray = gray; previousGrayCount = count; havePreviousFrame = true;

  if (!motionLatched) {
    if (changedPercent >= motionSensitivity) {
      if (motionConfirmCount < 255) motionConfirmCount++;
    } else motionConfirmCount = 0;
    if (motionConfirmCount >= motionConfirmFrames) {
      motionLatched = true; motionConfirmCount = 0; stableFrameCount = 0;
      motionEventCount++; lastMotionMs = millis();
      lastMotionMessage = "Motion detected";
      if (autoFlashOnMotion) setFlashLed(true);
      if (wsConnected && wsAuthenticated) {
        StaticJsonDocument<192> event;
        event["type"] = "motion"; event["detected"] = true;
        event["message"] = "Motion detected"; event["event_count"] = motionEventCount;
        String out; serializeJson(event, out); renderSocket.sendTXT(out);
      }
      Serial.printf("Motion detected; event %lu\n", (unsigned long)motionEventCount);
      if (telegramEnabled && TELEGRAM_BOT_TOKEN[0] && TELEGRAM_CHAT_ID[0]) {
        bool cooldownReady = (lastTelegramMs == 0) || (millis() - lastTelegramMs >= (uint32_t)motionCooldownSeconds * 1000UL);
        if (cooldownReady) {
          lastTelegramMs = millis();
          // Snapshot is copied while the camera frame is still valid.
          uint8_t* copy = (uint8_t*)largeAlloc(fb->len);
          if (copy) {
            memcpy(copy, fb->buf, fb->len);
            TelegramJob* job = (TelegramJob*)malloc(sizeof(TelegramJob));
            if (job) {
              job->jpeg = copy; job->length = fb->len;
              if (xTaskCreatePinnedToCore(telegramTask, "telegramAlert", 8192, job, 1, nullptr, 1) != pdPASS) {
                free(copy); free(job); lastAlertMessage = "Telegram task could not start";
              }
            } else free(copy);
          }
        } else Serial.println("Telegram alert skipped by configured cooldown");
      }
    }
  } else {
    if (changedPercent < max(2, motionSensitivity / 2)) {
      if (++stableFrameCount >= 12) {
        motionLatched = false; stableFrameCount = 0; motionConfirmCount = 0;
        lastMotionMessage = "Area clear; monitoring";
        if (autoFlashOnMotion && flashOn) setFlashLed(false);
        if (wsConnected && wsAuthenticated) renderSocket.sendTXT("{\"type\":\"motion\",\"detected\":false,\"message\":\"Area clear; monitoring\"}");
      }
    } else stableFrameCount = 0;
  }
}

bool makeCroppedJpeg(camera_fb_t* fb, uint8_t** out, size_t* outLen) {
  if (deviceZoom <= 1.01f) return false;
  uint8_t* rgb = nullptr; size_t rgbBytes = 0;
  if (!decodeRgb(fb, &rgb, &rgbBytes)) return false;
  uint16_t cropW = (uint16_t)(fb->width / deviceZoom);
  uint16_t cropH = (uint16_t)(fb->height / deviceZoom);
  if (cropW < 32 || cropH < 32) { free(rgb); return false; }
  uint16_t left = (fb->width - cropW) / 2;
  uint16_t top = (fb->height - cropH) / 2;
  size_t cropBytes = (size_t)cropW * cropH * 3;
  uint8_t* crop = (uint8_t*)largeAlloc(cropBytes);
  if (!crop) { free(rgb); return false; }
  for (uint16_t y = 0; y < cropH; ++y) {
    size_t src = ((size_t)(top + y) * fb->width + left) * 3;
    size_t dst = (size_t)y * cropW * 3;
    memcpy(crop + dst, rgb + src, (size_t)cropW * 3);
  }
  free(rgb);
  bool ok = fmt2jpg(crop, cropBytes, cropW, cropH, PIXFORMAT_RGB888, currentQuality, out, outLen);
  free(crop);
  return ok;
}

void sendFrame(camera_fb_t* fb) {
  if (!wsConnected || !wsAuthenticated || !fb) return;
  if (deviceZoom <= 1.01f) {
    renderSocket.sendBIN(fb->buf, fb->len);
  } else {
    uint8_t* cropped = nullptr; size_t croppedLen = 0;
    if (makeCroppedJpeg(fb, &cropped, &croppedLen)) {
      renderSocket.sendBIN(cropped, croppedLen);
      free(cropped);
    } else {
      // Keep the feed alive if crop allocation/encoding is unavailable.
      renderSocket.sendBIN(fb->buf, fb->len);
    }
  }
}

void telegramTask(void* parameter) {
  TelegramJob* job = (TelegramJob*)parameter;
  if (!job || !job->jpeg) { vTaskDelete(nullptr); return; }
  WiFiClientSecure client; client.setInsecure();
  HTTPClient https;
  String url = String("https://api.telegram.org/bot") + TELEGRAM_BOT_TOKEN + "/sendPhoto";
  if (https.begin(client, url)) {
    String boundary = "----JBcamBoundaryA1B2C3";
    String head = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"chat_id\"\r\n\r\n" + String(TELEGRAM_CHAT_ID) +
                  "\r\n--" + boundary + "\r\nContent-Disposition: form-data; name=\"photo\"; filename=\"motion.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n";
    String tail = "\r\n--" + boundary + "--\r\n";
    size_t total = head.length() + job->length + tail.length();
    uint8_t* body = (uint8_t*)largeAlloc(total);
    if (body) {
      memcpy(body, head.c_str(), head.length());
      memcpy(body + head.length(), job->jpeg, job->length);
      memcpy(body + head.length() + job->length, tail.c_str(), tail.length());
      https.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
      https.setTimeout(12000);
      int code = https.POST(body, total);
      lastAlertMessage = (code >= 200 && code < 300) ? "Telegram photo delivered" : String("Telegram HTTP ") + code;
      free(body);
    } else lastAlertMessage = "Telegram: insufficient memory";
    https.end();
  } else lastAlertMessage = "Telegram connection failed";
  free(job->jpeg); free(job);
  Serial.println(lastAlertMessage);
  vTaskDelete(nullptr);
}

void handleLocalRoot() {
  String html = "<!doctype html><html><meta name='viewport' content='width=device-width'><title>JB CAM</title><body style='font:18px Arial;background:#101827;color:white;padding:24px'><h2>JB CAM SECURITY</h2><p>Device is running. Open your private Render dashboard for remote controls.</p><p><a style='color:#7dd3fc' href='/status'>Device status JSON</a> &nbsp; <a style='color:#7dd3fc' href='/capture'>Capture JPEG</a></p><p><a style='color:#7dd3fc' href='http://";
  html += WiFi.localIP().toString() + ":81/'>Local live view (dashboard style, same Wi-Fi only)</a></p></body></html>";
  localServer.send(200, "text/html", html);
}
void handleLocalStatus() {
  StaticJsonDocument<320> d;
  d["wifi"] = WiFi.status() == WL_CONNECTED ? "connected" : "disconnected";
  d["render"] = wsAuthenticated ? "connected" : "disconnected";
  d["motion_enabled"] = motionEnabled; d["motion_events"] = motionEventCount;
  d["last_motion"] = lastMotionMessage; d["last_alert"] = lastAlertMessage;
  d["flash_on"] = flashOn; d["auto_flash"] = autoFlashOnMotion;
  String out; serializeJson(d, out); localServer.send(200, "application/json", out);
}
void handleLocalCapture() {
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) { localServer.send(503, "text/plain", "Camera busy"); return; }
  WiFiClient client = localServer.client();
  localServer.setContentLength(fb->len); localServer.send(200, "image/jpeg", "");
  client.write(fb->buf, fb->len); esp_camera_fb_return(fb);
}

#define LOCAL_STREAM_BOUNDARY "JBcamStreamBoundary"
static const char* LOCAL_STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" LOCAL_STREAM_BOUNDARY;
static const char* LOCAL_STREAM_PART_BOUNDARY = "\r\n--" LOCAL_STREAM_BOUNDARY "\r\n";
static const char* LOCAL_STREAM_PART_HEADER = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

esp_err_t localStreamHandler(httpd_req_t* req) {
  httpd_resp_set_type(req, LOCAL_STREAM_CONTENT_TYPE);
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  char partHeader[64];
  while (true) {
    if (xSemaphoreTake(cameraMutex, pdMS_TO_TICKS(2000)) != pdTRUE) { delay(10); continue; }
    camera_fb_t* fb = esp_camera_fb_get();
    xSemaphoreGive(cameraMutex);
    if (!fb) { delay(10); continue; }
    size_t headerLen = snprintf(partHeader, sizeof(partHeader), LOCAL_STREAM_PART_HEADER, fb->len);
    bool clientGone = httpd_resp_send_chunk(req, LOCAL_STREAM_PART_BOUNDARY, strlen(LOCAL_STREAM_PART_BOUNDARY)) != ESP_OK ||
                      httpd_resp_send_chunk(req, partHeader, headerLen) != ESP_OK ||
                      httpd_resp_send_chunk(req, (const char*)fb->buf, fb->len) != ESP_OK;
    esp_camera_fb_return(fb);
    if (clientGone) break;
  }
  return ESP_OK;
}

static const char LOCAL_VIEW_PAGE[] PROGMEM = R"rawliteral(<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>JB CAM · LOCAL LIVE</title><style>body{margin:0;background:radial-gradient(ellipse at 15% 0%,#102746 0,transparent 32%),#080d18;color:#e8f0ff;font:14px Inter,system-ui,Segoe UI,Arial}header{height:64px;display:flex;align-items:center;justify-content:space-between;padding:0 20px;border-bottom:1px solid #1d2c42;background:#0b1423;position:sticky;top:0}.brand{display:flex;align-items:center;gap:12px;font-weight:850;letter-spacing:.09em}.logo{width:36px;height:36px;display:grid;place-items:center;border-radius:12px;background:linear-gradient(140deg,#2563eb,#0891b2);font-size:19px}.brand small{display:block;font-size:9px;color:#8fa2bd;letter-spacing:.18em;margin-top:2px}.pill{display:inline-flex;align-items:center;gap:7px;border:1px solid #263951;background:#122039;padding:7px 10px;border-radius:99px;font-size:11px;color:#c9d8ec}.dot{width:7px;height:7px;border-radius:50%;background:#22d3ee;box-shadow:0 0 12px #22d3ee77}.wrap{max-width:1100px;margin:24px auto;padding:0 16px 30px}.panel{background:linear-gradient(155deg,#14233a,#101a2b);border:1px solid #263951;border-radius:15px;overflow:hidden;box-shadow:0 14px 38px #0002}.panelhead{padding:13px 16px;border-bottom:1px solid #24364e;font-size:13px;letter-spacing:.06em;display:flex;justify-content:space-between;align-items:center}.panelbody{padding:14px}.camera-wrap{position:relative;background:#030712;aspect-ratio:4/3;border-radius:10px;display:grid;place-items:center;overflow:hidden}.camera-wrap img{width:100%;height:100%;object-fit:contain}.tag{font-size:10px;background:#020617bb;border:1px solid #ffffff22;padding:6px 8px;border-radius:7px;color:#dbeafe;position:absolute}.live{left:12px;top:12px}.clock{right:12px;top:12px}.foot{color:#657991;text-align:center;font-size:10px;margin-top:18px}</style></head><body><header><div class='brand'><div class='logo'>◉</div><div>JB CAM<small>LOCAL LIVE VIEW · SAME WI-FI</small></div></div><span class='pill'><i class='dot'></i>LAN STREAM</span></header><main class='wrap'><section class='panel'><div class='panelhead'><span>◉ &nbsp; LIVE CAMERA FEED</span><span class='pill'>MJPEG · PORT 81</span></div><div class='panelbody'><div class='camera-wrap'><img id='live' src='/stream' alt='Live feed'><span class='tag live'>● LIVE</span><span class='tag clock' id='clock'>--:--:--</span></div></div></section><p class='foot'>JB CAM SECURITY · ESP32-CAM LOCAL STREAM · NOT EXPOSED TO INTERNET</p></main><script>setInterval(()=>{document.getElementById('clock').textContent=new Date().toLocaleTimeString()},1000);document.getElementById('live').onerror=()=>{setTimeout(()=>{document.getElementById('live').src='/stream?r='+Date.now()},2000)};</script></body></html>)rawliteral";

esp_err_t localStreamPageHandler(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, LOCAL_VIEW_PAGE, strlen(LOCAL_VIEW_PAGE));
}

void startStreamServer() {
  if (streamHttpServer) return;
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 81;
  if (httpd_start(&streamHttpServer, &config) == ESP_OK) {
    httpd_uri_t streamUri = {};
    streamUri.uri = "/stream";
    streamUri.method = HTTP_GET;
    streamUri.handler = localStreamHandler;
    httpd_uri_t pageUri = {};
    pageUri.uri = "/";
    pageUri.method = HTTP_GET;
    pageUri.handler = localStreamPageHandler;
    if (httpd_register_uri_handler(streamHttpServer, &streamUri) != ESP_OK ||
        httpd_register_uri_handler(streamHttpServer, &pageUri) != ESP_OK) {
      Serial.println("Local stream endpoint registration failed");
      httpd_stop(streamHttpServer);
      streamHttpServer = nullptr;
    } else {
      Serial.print("Local live view: http://");
      Serial.print(WiFi.localIP());
      Serial.println(":81/");
    }
  }
}

bool initializeCamera() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0; config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM; config.pin_d1 = Y3_GPIO_NUM; config.pin_d2 = Y4_GPIO_NUM; config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM; config.pin_d5 = Y7_GPIO_NUM; config.pin_d6 = Y8_GPIO_NUM; config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM; config.pin_pclk = PCLK_GPIO_NUM; config.pin_vsync = VSYNC_GPIO_NUM; config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM; config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM; config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 37000000; config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_QVGA; config.jpeg_quality = 12;
  config.fb_count = psramFound() ? 4 : 1;
  config.grab_mode = CAMERA_GRAB_LATEST;
  config.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) { Serial.printf("Camera init failed: 0x%x\n", err); return false; }
  // OV2640 CLKRC internal clock doubler for higher sensor fps. If the camera
  // becomes unstable, revert xclk to 20000000 and remove the set_reg line.
  sensor_t* boostedSensor = esp_camera_sensor_get();
  if (boostedSensor) boostedSensor->set_reg(boostedSensor, 0x11, 0xFF, 0x80);
  return true;
}

void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!streamHttpServer) startStreamServer();
    return;
  }
  if (millis() - lastWifiRetryMs >= WIFI_RETRY_MS) {
    lastWifiRetryMs = millis(); Serial.println("Wi-Fi disconnected; reconnecting...");
    WiFi.disconnect(); WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

void setup() {
  Serial.begin(115200); delay(500);
  Serial.println("\nJB CAM SECURITY starting - camera-only motion detection");
  cameraMutex = xSemaphoreCreateMutex();
  if (!cameraMutex) { Serial.println("Camera mutex allocation failed"); while (true) delay(1000); }
  if (!initializeCamera()) { Serial.println("Check OV2640 ribbon cable and stable 5V supply"); while (true) delay(1000); }
  pinMode(FLASH_LED_GPIO, OUTPUT); setFlashLed(false);

  WiFi.mode(WIFI_STA); WiFi.setSleep(false); WiFi.setAutoReconnect(true); WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to Wi-Fi"); uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) { delay(350); Serial.print('.'); }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) { Serial.print("Local device page: http://"); Serial.println(WiFi.localIP()); }
  localServer.on("/", HTTP_GET, handleLocalRoot); localServer.on("/status", HTTP_GET, handleLocalStatus);
  localServer.on("/capture", HTTP_GET, handleLocalCapture); localServer.begin();
  if (WiFi.status() == WL_CONNECTED) startStreamServer();
  lastWifiRetryMs = millis(); lastWsRetryMs = millis() - WS_RETRY_MS;
  Serial.printf("PSRAM: %s | Telegram configured: %s\n", psramFound() ? "yes" : "no", (TELEGRAM_BOT_TOKEN[0] && TELEGRAM_CHAT_ID[0]) ? "yes" : "no");
}

void loop() {
  maintainWiFi(); localServer.handleClient();
  if (WiFi.status() == WL_CONNECTED) { connectRender(); renderSocket.loop(); }

  uint32_t now = millis();
  if (wsAuthenticated && now - lastStatusMs >= 10000UL) {
    lastStatusMs = now;
    sendStatus(String("Telegram: ") + lastAlertMessage);
  }
  if (now - lastFrameMs >= dynamicFrameIntervalMs) {
    lastFrameMs = now;
    if (xSemaphoreTake(cameraMutex, pdMS_TO_TICKS(800)) == pdTRUE) {
      camera_fb_t* fb = esp_camera_fb_get();
      if (fb) {
        if (now - lastMotionAnalysisMs >= MOTION_INTERVAL_MS) {
          lastMotionAnalysisMs = now;
          updateMotion(fb);
        }
        if ((streamEnabled && wsAuthenticated) || (forceSnapshot && wsAuthenticated)) {
          uint32_t sendStarted = millis();
          sendFrame(fb);
          uint32_t sendMs = millis() - sendStarted;
          if (sendMs > 60) {
            dynamicFrameIntervalMs = min(dynamicFrameIntervalMs + 30, (uint32_t)350);
          } else if (sendMs < 30 && dynamicFrameIntervalMs > FRAME_INTERVAL_MS) {
            dynamicFrameIntervalMs -= 10;
          }
        }
        forceSnapshot = false;
        esp_camera_fb_return(fb);
      }
      xSemaphoreGive(cameraMutex);
    }
  }
  delay(2);
}
