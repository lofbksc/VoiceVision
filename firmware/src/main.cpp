// VoiceVision firmware - Seeed XIAO ESP32-S3 Sense
// Press the button: take a photo and start recording straight away.
// Release: upload the photo; if you held it for at least MIN_RECORD_MS,
// also upload the audio and play it back. Recording stops at MAX_RECORD_SECONDS.

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ESP_I2S.h>
#include "esp_camera.h"
#include "config.h"

#if !__has_include("secrets.h")
#error "Copy include/secrets.example.h to include/secrets.h and fill it in."
#endif
#include "secrets.h"

// ---- Compile-time pin checks: a bad pin choice in config.h fails the build ----
// Onboard camera, onboard mic, and the microSD slot (D8/D9/D10 = GPIO 7/8/9, CS = 21)
constexpr int RESERVED_PINS[] = {
    XCLK_GPIO_NUM, SIOD_GPIO_NUM, SIOC_GPIO_NUM, Y9_GPIO_NUM, Y8_GPIO_NUM,
    Y7_GPIO_NUM,   Y6_GPIO_NUM,   Y5_GPIO_NUM,   Y4_GPIO_NUM, Y3_GPIO_NUM,
    Y2_GPIO_NUM,   VSYNC_GPIO_NUM, HREF_GPIO_NUM, PCLK_GPIO_NUM,
    MIC_CLK_PIN,   MIC_DATA_PIN,  7, 8, 9, 21};
constexpr bool isReserved(int pin) {
  for (int r : RESERVED_PINS)
    if (r == pin) return true;
  return false;
}
static_assert(!isReserved(AMP_BCLK_PIN), "AMP_BCLK_PIN clashes with the camera, mic or microSD");
static_assert(!isReserved(AMP_LRC_PIN),  "AMP_LRC_PIN clashes with the camera, mic or microSD");
static_assert(!isReserved(AMP_DIN_PIN),  "AMP_DIN_PIN clashes with the camera, mic or microSD");
static_assert(!isReserved(BUTTON_PIN),   "BUTTON_PIN clashes with the camera, mic or microSD");
static_assert(AMP_BCLK_PIN != AMP_LRC_PIN && AMP_BCLK_PIN != AMP_DIN_PIN &&
              AMP_BCLK_PIN != BUTTON_PIN && AMP_LRC_PIN != AMP_DIN_PIN &&
              AMP_LRC_PIN != BUTTON_PIN && AMP_DIN_PIN != BUTTON_PIN,
              "Two signals in config.h are assigned to the same pin");
static_assert(MAX_VOLUME_PERCENT >= 0 && MAX_VOLUME_PERCENT <= 100,
              "MAX_VOLUME_PERCENT must be 0-100");

const size_t MAX_AUDIO_BYTES = SAMPLE_RATE * sizeof(int16_t) * MAX_RECORD_SECONDS;
const size_t MIN_AUDIO_BYTES = SAMPLE_RATE * sizeof(int16_t) * MIN_RECORD_MS / 1000;
const size_t MIC_CHUNK_BYTES = 512;        // 16 ms of audio
const size_t PLAY_FRAMES = 256;
const uint32_t DEBOUNCE_MS = 30;           // ignore button contact bounce
const int32_t VOLUME_LIMIT = 32767L * MAX_VOLUME_PERCENT / 100;

I2SClass mic(I2S_NUM_0);      // PDM RX only works on port 0
I2SClass speaker(I2S_NUM_1);

uint8_t* audioBuffer = nullptr;
size_t audioBytesRecorded = 0;
bool cameraReady = false;
bool speakerReady = false;

bool buttonPressed() {
  return digitalRead(BUTTON_PIN) == (BUTTON_ACTIVE_HIGH ? HIGH : LOW);
}

// Wait up to timeoutMs for Wi-Fi; restarts the connection attempt if it is down
bool ensureWiFi(uint32_t timeoutMs) {
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.print("Connecting to Wi-Fi");
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(250);
    Serial.print(".");
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("\nWi-Fi not connected.");
    return false;
  }
  Serial.print("\nWi-Fi connected. Device IP: ");
  Serial.println(WiFi.localIP());
  return true;
}

// Upload a photo or audio data to the Python receiver
bool postBinary(const char* path, const uint8_t* data, size_t length, const char* contentType) {
  if (!ensureWiFi(WIFI_RETRY_TIMEOUT_MS)) {
    Serial.printf("Upload to %s skipped: no Wi-Fi.\n", path);
    return false;
  }
  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, String(RECEIVER_URL) + path)) {
    Serial.println("Could not connect to receiver.");
    return false;
  }
  http.setTimeout(20000);
  http.addHeader("Content-Type", contentType);
  int code = http.POST((uint8_t*)data, length);
  String response = http.getString();
  Serial.printf("POST %s -> HTTP %d\n", path, code);
  if (code < 0) Serial.println("Is receiver.py running, and is RECEIVER_URL in secrets.h right?");
  if (response.length()) Serial.println(response);
  http.end();
  return code >= 200 && code < 300;
}

// Grab a photo; the caller uploads it and must call esp_camera_fb_return()
camera_fb_t* capturePhoto() {
  if (!cameraReady) return nullptr;
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) Serial.println("ERROR: Camera capture failed.");
  else Serial.printf("Photo captured: %u bytes\n", (unsigned)fb->len);
  return fb;
}

// Record until the button is released (debounced) or MAX_RECORD_SECONDS is reached
void recordWhileButtonHeld() {
  audioBytesRecorded = 0;
  if (!audioBuffer) {
    Serial.println("ERROR: No audio buffer. Enable PSRAM.");
    return;
  }
  mic.setPinsPdmRx(MIC_CLK_PIN, MIC_DATA_PIN);
  if (!mic.begin(I2S_MODE_PDM_RX, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO)) {
    Serial.println("ERROR: Microphone initialization failed.");
    return;
  }
  Serial.println("Recording... release button to stop.");
  bool releasing = false;
  uint32_t releaseStart = 0;
  while (audioBytesRecorded < MAX_AUDIO_BYTES) {
    if (buttonPressed()) {
      releasing = false;
    } else if (!releasing) {
      releasing = true;
      releaseStart = millis();
    } else if (millis() - releaseStart >= DEBOUNCE_MS) {
      break;
    }
    size_t wanted = min(MAX_AUDIO_BYTES - audioBytesRecorded, MIC_CHUNK_BYTES);
    size_t got = mic.readBytes((char*)audioBuffer + audioBytesRecorded, wanted);
    if (got > 0) audioBytesRecorded += got;
    else delay(1);
  }
  mic.end();
  audioBytesRecorded &= ~((size_t)1);  // keep whole 16-bit samples
  Serial.printf("Recording stopped: %.2f seconds%s\n", audioBytesRecorded / (SAMPLE_RATE * 2.0f),
                audioBytesRecorded >= MAX_AUDIO_BYTES ? " (time limit reached)" : "");
}

// Send stereo frames to the amp, waiting until all bytes are accepted
void writeStereo(const int16_t* stereo, size_t frames) {
  const uint8_t* ptr = (const uint8_t*)stereo;
  size_t bytes = frames * 2 * sizeof(int16_t);
  size_t sent = 0;
  while (sent < bytes) {
    size_t n = speaker.write(ptr + sent, bytes - sent);
    if (n == 0) delay(1);
    else sent += n;
  }
}

// A little silence after each sound avoids a click
void writeSilence() {
  int16_t stereo[PLAY_FRAMES * 2] = {};
  writeStereo(stereo, PLAY_FRAMES);
}

// Short 440 Hz beep at the volume cap: confirms the amp and speaker work
void playBeep() {
  int16_t stereo[PLAY_FRAMES * 2];
  for (size_t pos = 0; pos < SAMPLE_RATE / 3; pos += PLAY_FRAMES) {
    for (size_t i = 0; i < PLAY_FRAMES; i++) {
      int16_t s = VOLUME_LIMIT * sinf(2 * PI * 440 * (pos + i) / SAMPLE_RATE);
      stereo[i * 2] = stereo[i * 2 + 1] = s;
    }
    writeStereo(stereo, PLAY_FRAMES);
  }
  writeSilence();
}

// Play the recorded mono audio: boost by PLAYBACK_GAIN, then scale to the volume cap
void playRecordedAudio() {
  if (!speakerReady) return;
  Serial.println("Playing recorded audio...");
  const int16_t* samples = (const int16_t*)audioBuffer;
  size_t total = audioBytesRecorded / sizeof(int16_t);
  int16_t stereo[PLAY_FRAMES * 2];
  for (size_t pos = 0; pos < total; pos += PLAY_FRAMES) {
    size_t frames = min(PLAY_FRAMES, total - pos);
    for (size_t i = 0; i < frames; i++) {
      int32_t s = constrain((int32_t)samples[pos + i] * PLAYBACK_GAIN, -32768, 32767);
      stereo[i * 2] = stereo[i * 2 + 1] = s * MAX_VOLUME_PERCENT / 100;
    }
    writeStereo(stereo, frames);
  }
  writeSilence();
  Serial.println("Playback finished.");
}

bool startCamera() {
  camera_config_t config = {};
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
  config.frame_size = FRAMESIZE_UXGA;
  config.pixel_format = PIXFORMAT_JPEG;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.jpeg_quality = 12;
  config.fb_count = 1;
  if (psramFound()) {
    config.jpeg_quality = 10;
    config.fb_count = 2;
    config.grab_mode = CAMERA_GRAB_LATEST;
  } else {
    config.frame_size = FRAMESIZE_SVGA;
    config.fb_location = CAMERA_FB_IN_DRAM;
  }
  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("ERROR: Camera initialization failed: 0x%x (continuing without photos)\n", err);
    return false;
  }
  sensor_t* s = esp_camera_sensor_get();
  if (s && s->id.PID == OV3660_PID) {
    s->set_vflip(s, 1);
    s->set_brightness(s, 1);
    s->set_saturation(s, -2);
  }
  if (s) s->set_framesize(s, FRAMESIZE_QVGA);  // 320x240
  Serial.println("Camera ready.");
  return true;
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nVoiceVision starting...");
  pinMode(BUTTON_PIN, BUTTON_ACTIVE_HIGH ? INPUT : INPUT_PULLUP);

  // Speaker first, so the beep plays even if the camera or Wi-Fi fails
  speaker.setPins(AMP_BCLK_PIN, AMP_LRC_PIN, AMP_DIN_PIN);
  speakerReady = speaker.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT,
                               I2S_SLOT_MODE_STEREO);
  if (speakerReady) {
    Serial.println("Speaker ready.");
    playBeep();
  } else {
    Serial.println("WARNING: Speaker initialization failed.");
  }

  audioBuffer = (uint8_t*)(psramFound() ? ps_malloc(MAX_AUDIO_BYTES) : malloc(MAX_AUDIO_BYTES));
  if (!audioBuffer) Serial.println("WARNING: Audio buffer allocation failed.");

  cameraReady = startCamera();

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  if (!ensureWiFi(WIFI_CONNECT_TIMEOUT_MS))
    Serial.println("Continuing offline; uploads will retry Wi-Fi.");

  Serial.printf("Receiver: %s\n", RECEIVER_URL);
  Serial.println("Ready! Tap: photo only. Hold and talk: photo + voice, played back on release.");
}

void loop() {
  if (!buttonPressed()) {
    delay(5);
    return;
  }
  delay(DEBOUNCE_MS);
  if (!buttonPressed()) return;  // just a glitch

  Serial.println("\nButton pressed.");
  camera_fb_t* photo = capturePhoto();
  recordWhileButtonHeld();
  bool spoke = audioBytesRecorded >= MIN_AUDIO_BYTES;
  if (!spoke) Serial.println("Short tap: photo only.");

  if (photo) {
    bool ok = postBinary("/upload", photo->buf, photo->len, "image/jpeg");
    Serial.println(ok ? "Photo uploaded." : "Photo upload failed.");
    esp_camera_fb_return(photo);
  }
  if (spoke) {
    bool ok = postBinary("/audio", audioBuffer, audioBytesRecorded, "application/octet-stream");
    Serial.println(ok ? "Audio uploaded." : "Audio upload failed.");
    playRecordedAudio();
  }

  while (buttonPressed()) delay(10);  // if the time limit hit while held, wait for release
  delay(DEBOUNCE_MS);
}
