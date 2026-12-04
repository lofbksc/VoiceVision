// VoiceVision firmware - Seeed XIAO ESP32-S3 Sense
// Press the button: take a photo and start recording straight away.
// Release: upload the photo; if you held it for at least MIN_RECORD_MS, also
// upload the question and play the spoken answer that receiver.py sends back.
// Recording stops at MAX_RECORD_SECONDS.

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
static_assert(REPLY_VOLUME_PERCENT >= 0 && REPLY_VOLUME_PERCENT <= 100,
              "REPLY_VOLUME_PERCENT must be 0-100");
static_assert(BEEP_VOLUME_PERCENT >= 0 && BEEP_VOLUME_PERCENT <= 100,
              "BEEP_VOLUME_PERCENT must be 0-100");

// Spoken answers are 24 kHz 16-bit mono PCM, the rate Gemini's text-to-speech
// makes (TTS_SAMPLE_RATE in gemini_test.py), so the speaker always runs at it
const uint32_t SPEAKER_SAMPLE_RATE = 24000;
const uint32_t MAX_REPLY_SECONDS = 30;     // longer answers are cut off

const size_t MAX_AUDIO_BYTES = MIC_SAMPLE_RATE * sizeof(int16_t) * MAX_RECORD_SECONDS;
const size_t MIN_AUDIO_BYTES = MIC_SAMPLE_RATE * sizeof(int16_t) * MIN_RECORD_MS / 1000;
const size_t MAX_REPLY_BYTES = SPEAKER_SAMPLE_RATE * sizeof(int16_t) * MAX_REPLY_SECONDS;
const size_t MIC_CHUNK_BYTES = 512;        // 16 ms of audio
const size_t PLAY_FRAMES = 256;
const uint32_t DEBOUNCE_MS = 30;           // ignore button contact bounce
const uint16_t HTTP_TIMEOUT_MS = 60000;    // Gemini + text-to-speech take a few seconds (max 65535)
const uint32_t REPLY_STALL_MS = 5000;      // stop downloading if the answer stops arriving this long
const int32_t BEEP_LEVEL = 32767L * BEEP_VOLUME_PERCENT / 100;

I2SClass mic(I2S_NUM_0);      // PDM RX only works on port 0
I2SClass speaker(I2S_NUM_1);

uint8_t* audioBuffer = nullptr;
size_t audioBytesRecorded = 0;
int16_t* replyBuffer = nullptr;  // spoken answer, in PSRAM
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
  if (!mic.begin(I2S_MODE_PDM_RX, MIC_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO)) {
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
  Serial.printf("Recording stopped: %.2f seconds%s\n", audioBytesRecorded / (MIC_SAMPLE_RATE * 2.0f),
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

// Tone at BEEP_VOLUME_PERCENT: 440 Hz at power-up, 220 Hz when no answer comes
void playTone(float hz, uint32_t ms) {
  if (!speakerReady) return;
  int16_t stereo[PLAY_FRAMES * 2];
  size_t total = SPEAKER_SAMPLE_RATE * ms / 1000;
  for (size_t pos = 0; pos < total; pos += PLAY_FRAMES) {
    for (size_t i = 0; i < PLAY_FRAMES; i++) {
      int16_t s = BEEP_LEVEL * sinf(2 * PI * hz * (pos + i) / SPEAKER_SAMPLE_RATE);
      stereo[i * 2] = stereo[i * 2 + 1] = s;
    }
    writeStereo(stereo, PLAY_FRAMES);
  }
  writeSilence();
}

// Download the spoken answer (raw 24 kHz 16-bit mono PCM) into PSRAM, then play
// it. Downloading it all first means a Wi-Fi hiccup can't break up the speech.
bool playAnswer(HTTPClient& http) {
  int length = http.getSize();  // Content-Length, -1 if missing
  WiFiClient* stream = http.getStreamPtr();
  if (length <= 0 || !stream) {
    Serial.println("Empty answer: nothing to play.");
    return false;
  }
  if (!replyBuffer || !speakerReady) {
    Serial.println("ERROR: Can't play the answer (no PSRAM buffer or no speaker).");
    return false;
  }
  size_t wanted = min((size_t)length, MAX_REPLY_BYTES);
  if ((size_t)length > MAX_REPLY_BYTES)
    Serial.printf("Answer is over %u seconds; playing the start only.\n", (unsigned)MAX_REPLY_SECONDS);
  stream->setTimeout(REPLY_STALL_MS);
  size_t got = stream->readBytes((uint8_t*)replyBuffer, wanted) & ~((size_t)1);
  if (got < wanted) Serial.println("Answer download stopped early; playing what arrived.");

  size_t total = got / sizeof(int16_t);
  Serial.printf("Playing answer: %.1f seconds\n", total / (float)SPEAKER_SAMPLE_RATE);
  int16_t stereo[PLAY_FRAMES * 2];
  for (size_t pos = 0; pos < total; pos += PLAY_FRAMES) {
    size_t frames = min(PLAY_FRAMES, total - pos);
    for (size_t i = 0; i < frames; i++) {
      int16_t s = (int32_t)replyBuffer[pos + i] * REPLY_VOLUME_PERCENT / 100;
      stereo[i * 2] = stereo[i * 2 + 1] = s;
    }
    writeStereo(stereo, frames);
  }
  writeSilence();
  Serial.println("Answer finished.");
  return total > 0;
}

// Upload a photo or audio data to the Python receiver. With playReply, a 200
// response is the spoken answer and is played; otherwise the receiver's text
// response (status or error message) is printed. Returns true on success.
bool postBinary(const char* path, const uint8_t* data, size_t length, const char* contentType,
                bool playReply) {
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
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", contentType);
  int code = http.POST((uint8_t*)data, length);
  Serial.printf("POST %s -> HTTP %d\n", path, code);
  bool ok = code >= 200 && code < 300;
  if (ok && playReply) {
    ok = playAnswer(http);
  } else {
    if (code < 0) Serial.println("Is receiver.py running, and is RECEIVER_URL in secrets.h right?");
    String response = http.getString();
    if (response.length()) Serial.println(response);
  }
  http.end();
  return ok;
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
  speakerReady = speaker.begin(I2S_MODE_STD, SPEAKER_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT,
                               I2S_SLOT_MODE_STEREO);
  if (speakerReady) {
    Serial.println("Speaker ready.");
    playTone(440, 330);
  } else {
    Serial.println("WARNING: Speaker initialization failed.");
  }

  audioBuffer = (uint8_t*)(psramFound() ? ps_malloc(MAX_AUDIO_BYTES) : malloc(MAX_AUDIO_BYTES));
  if (!audioBuffer) Serial.println("WARNING: Audio buffer allocation failed.");
  replyBuffer = (int16_t*)ps_malloc(MAX_REPLY_BYTES);  // 1.4 MB: needs PSRAM
  if (!replyBuffer) Serial.println("WARNING: Answer buffer allocation failed. Enable PSRAM.");

  cameraReady = startCamera();

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  if (!ensureWiFi(WIFI_CONNECT_TIMEOUT_MS))
    Serial.println("Continuing offline; uploads will retry Wi-Fi.");

  Serial.printf("Receiver: %s\n", RECEIVER_URL);
  Serial.println("Ready! Tap: photo only. Hold and ask a question: hear the answer after you let go.");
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
    bool ok = postBinary("/upload", photo->buf, photo->len, "image/jpeg", false);
    Serial.println(ok ? "Photo uploaded." : "Photo upload failed.");
    esp_camera_fb_return(photo);
  }
  if (spoke) {
    Serial.println("Sending your question; the answer takes a few seconds...");
    if (!postBinary("/audio", audioBuffer, audioBytesRecorded, "application/octet-stream", true)) {
      Serial.println("No answer.");
      playTone(220, 400);  // low tone: something went wrong (see the messages above)
    }
  }

  while (buttonPressed()) delay(10);  // if the time limit hit while held, wait for release
  delay(DEBOUNCE_MS);
}
