#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ESP_I2S.h>
#include <esp_heap_caps.h>
#include <string.h>
#include "esp_camera.h"

#define CAMERA_MODEL_XIAO_ESP32S3
#include "camera_pins.h"

// Wi-Fi credentials
const char* ssid = "YOUR_HOTSPOT_NAME";
const char* password = "YOUR_HOTSPOT_PASSWORD";

// Your computer's IP address on the phone hotspot
const char* receiverBaseURL = "http://172.20.10.7:5000";

// Button: D2 with external 10k pull-down resistor
const int BUTTON_PIN = D2;
const uint32_t LONG_PRESS_MS = 2000;

const uint32_t SAMPLE_RATE = 16000;  // microphone, 16-bit mono
const uint32_t MAX_RECORD_SECONDS = 8;
const size_t MAX_AUDIO_BYTES =
    SAMPLE_RATE * sizeof(int16_t) * MAX_RECORD_SECONDS;

const size_t MIC_CHUNK_BYTES = 512;
const size_t PLAY_FRAMES = 256;

// Spoken replies are 24 kHz 16-bit mono PCM, the rate Gemini TTS
// produces (TTS_SAMPLE_RATE in gemini_test.py); the speaker runs at it
const uint32_t REPLY_SAMPLE_RATE = 24000;

// Gemini + text-to-speech can be slow (setTimeout() max is 65535 ms)
const uint16_t HTTP_TIMEOUT_MS = 60000;

// Stop playing if the reply stops arriving for this long
const uint32_t REPLY_STALL_MS = 5000;

// XIAO onboard PDM microphone
I2SClass mic(I2S_NUM_0);

// MAX98357A speaker: BCLK D0, WS D1, DIN D3
I2SClass speaker(I2S_NUM_1);

uint8_t* audioBuffer = nullptr;
size_t audioBytesRecorded = 0;

int lastButtonState = LOW;
bool longPressHandled = false;
uint32_t pressStartTime = 0;

void startCameraServer();
void setupLedFlash(int pin);

// Stream the spoken reply (raw 16-bit mono PCM in the HTTP response
// body) to the MAX98357A as it arrives, without storing it in RAM
void playReplyStream(HTTPClient& http) {

  int remaining = http.getSize();  // Content-Length, -1 if missing
  WiFiClient* stream = http.getStreamPtr();

  if (remaining <= 0 || !stream) {
    Serial.println("Empty reply: nothing to play.");
    return;
  }

  Serial.printf("Playing reply: %d bytes, %.2f seconds\n",
                remaining,
                (float)remaining / (REPLY_SAMPLE_RATE * 2.0f));

  // readBytes() waits for a whole chunk, so samples are never split
  stream->setTimeout(REPLY_STALL_MS);

  uint8_t mono[PLAY_FRAMES * sizeof(int16_t)];
  int16_t stereo[PLAY_FRAMES * 2];

  while (remaining > 0) {

    size_t wanted = (size_t)remaining < sizeof(mono)
                        ? (size_t)remaining
                        : sizeof(mono);

    size_t got = stream->readBytes(mono, wanted);
    size_t frames = got / sizeof(int16_t);

    // Duplicate mono samples into left and right channels
    for (size_t i = 0; i < frames; i++) {

      int16_t sample;

      memcpy(
          &sample,
          mono + i * sizeof(int16_t),
          sizeof(sample));

      stereo[i * 2] = sample;
      stereo[i * 2 + 1] = sample;
    }

    const uint8_t* ptr = (const uint8_t*)stereo;

    size_t bytesToWrite =
        frames * 2 * sizeof(int16_t);

    size_t sent = 0;

    while (sent < bytesToWrite) {

      size_t n = speaker.write(
          ptr + sent,
          bytesToWrite - sent);

      if (n == 0) {
        delay(1);
      } else {
        sent += n;
      }
    }

    if (got < wanted) {
      Serial.println("Reply stream ended early.");
      break;
    }

    remaining -= got;
  }

  Serial.println("Playback finished.");
}

// Upload photo or audio to Python receiver. With playReply, a 200
// response is the spoken answer and is played; otherwise the server's
// text response (status or error message) is printed.
bool postBinary(const String& path,
                const uint8_t* data,
                size_t length,
                const char* contentType,
                bool playReply) {

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Upload failed: Wi-Fi disconnected.");
    return false;
  }

  WiFiClient client;
  HTTPClient http;

  String url = String(receiverBaseURL) + path;

  if (!http.begin(client, url)) {
    Serial.println("Could not connect to receiver.");
    return false;
  }

  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", contentType);

  int code = http.POST((uint8_t*)data, length);

  Serial.printf("POST %s -> HTTP %d\n", path.c_str(), code);

  if (code == HTTP_CODE_OK && playReply) {
    playReplyStream(http);
  } else if (code > 0) {
    String response = http.getString();

    if (response.length()) {
      Serial.println(response);
    }
  } else {
    Serial.printf("Request failed: %s\n",
                  http.errorToString(code).c_str());
  }

  http.end();

  return code >= 200 && code < 300;
}

// Capture and upload photo. Short press (describe = true): the server
// describes the scene out loud. Long press (describe = false): the
// server only saves the photo for the spoken question that follows.
bool captureAndUploadPhoto(bool describe) {

  Serial.println("Capturing photo...");

  camera_fb_t* fb = esp_camera_fb_get();

  if (!fb) {
    Serial.println("ERROR: Camera capture failed.");
    return false;
  }

  Serial.printf("Photo captured: %u bytes\n",
                (unsigned int)fb->len);

  bool ok = postBinary(
      describe ? "/upload" : "/upload?describe=0",
      fb->buf, fb->len, "image/jpeg", describe);

  esp_camera_fb_return(fb);

  if (ok) {
    Serial.println("Photo uploaded.");
  } else {
    Serial.println("Photo upload failed.");
  }

  return ok;
}

// Initialize onboard microphone
bool startMic() {

  mic.setPinsPdmRx(42, 41);

  if (!mic.begin(
          I2S_MODE_PDM_RX,
          SAMPLE_RATE,
          I2S_DATA_BIT_WIDTH_16BIT,
          I2S_SLOT_MODE_MONO)) {

    Serial.println("ERROR: Microphone initialization failed.");
    return false;
  }

  return true;
}

// Record while button remains pressed
void recordWhileButtonHeld() {

  audioBytesRecorded = 0;

  if (!audioBuffer) {
    Serial.println("ERROR: No audio buffer. Enable PSRAM.");
    return;
  }

  if (!startMic()) {
    return;
  }

  Serial.println("Recording... release button to stop.");

  while (digitalRead(BUTTON_PIN) == HIGH &&
         audioBytesRecorded < MAX_AUDIO_BYTES) {

    size_t remaining =
        MAX_AUDIO_BYTES - audioBytesRecorded;

    size_t wanted = remaining < MIC_CHUNK_BYTES
                        ? remaining
                        : MIC_CHUNK_BYTES;

    size_t got = mic.readBytes(
        (char*)audioBuffer + audioBytesRecorded,
        wanted);

    if (got > 0) {
      audioBytesRecorded += got;
    } else {
      delay(1);
    }
  }

  mic.end();

  // Keep complete 16-bit samples only
  audioBytesRecorded &= ~((size_t)1);

  Serial.printf(
      "Recording stopped: %u bytes, %.2f seconds\n",
      (unsigned int)audioBytesRecorded,
      (float)audioBytesRecorded / (SAMPLE_RATE * 2.0f));
}

// Upload recorded audio, then play the spoken answer
bool uploadAudioAsWav() {

  if (audioBytesRecorded < 1000) {
    Serial.println("Recording too short to upload.");
    return false;
  }

  Serial.println("Uploading audio...");

  return postBinary(
      "/audio",
      audioBuffer,
      audioBytesRecorded,
      "application/octet-stream",
      true);
}

// Main setup
void setup() {

  Serial.begin(115200);
  delay(500);

  Serial.println(
      "\nSmartSpecs camera and audio starting...");

  pinMode(BUTTON_PIN, INPUT);

  // Allocate memory for audio
  if (psramFound()) {
    audioBuffer = (uint8_t*)ps_malloc(MAX_AUDIO_BYTES);
  }

  if (!audioBuffer) {
    audioBuffer = (uint8_t*)malloc(MAX_AUDIO_BYTES);
  }

  if (!audioBuffer) {
    Serial.println("WARNING: Audio buffer allocation failed.");
  }

  // Camera configuration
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

    Serial.printf(
        "Camera initialization failed: 0x%x\n", err);

    return;
  }

  sensor_t* s = esp_camera_sensor_get();

  if (s && s->id.PID == OV3660_PID) {
    s->set_vflip(s, 1);
    s->set_brightness(s, 1);
    s->set_saturation(s, -2);
  }

  if (s) {
    s->set_framesize(s, FRAMESIZE_QVGA);
  }

#if defined(LED_GPIO_NUM)
  setupLedFlash(LED_GPIO_NUM);
#endif

  // Connect to Wi-Fi
  WiFi.begin(ssid, password);
  WiFi.setSleep(false);

  Serial.print("Connecting to Wi-Fi");

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println("\nWi-Fi connected.");

  Serial.print("Camera live feed: http://");
  Serial.println(WiFi.localIP());

  Serial.print("Receiver: ");
  Serial.println(receiverBaseURL);

  // Start existing live camera server
  startCameraServer();

  // Initialize speaker output (mono replies are sent to both channels)
  speaker.setPins(D0, D1, D3);

  if (!speaker.begin(
          I2S_MODE_STD,
          REPLY_SAMPLE_RATE,
          I2S_DATA_BIT_WIDTH_16BIT,
          I2S_SLOT_MODE_STEREO)) {

    Serial.println(
        "WARNING: Speaker initialization failed.");

  } else {

    Serial.println("Speaker I2S ready.");
  }

  Serial.println("Ready!");
  Serial.println("Short press: take a photo and hear a description.");
  Serial.println(
      "Hold for 2 seconds: take photo, record your question until "
      "release (maximum 8 seconds), then hear the answer.");
}

// Main loop
void loop() {

  int state = digitalRead(BUTTON_PIN);

  // Detect beginning of button press
  if (state == HIGH && lastButtonState == LOW) {

    pressStartTime = millis();
    longPressHandled = false;
  }

  // Holding for 2 seconds starts audio operation
  if (state == HIGH &&
      !longPressHandled &&
      (millis() - pressStartTime >= LONG_PRESS_MS)) {

    longPressHandled = true;

    Serial.println("Long press detected.");

    captureAndUploadPhoto(false);

    recordWhileButtonHeld();

    if (audioBytesRecorded > 0) {
      uploadAudioAsWav();
    }
  }

  // Releasing before 2 seconds takes photo only
  if (state == LOW && lastButtonState == HIGH) {

    if (!longPressHandled) {

      Serial.println("Short press detected.");

      captureAndUploadPhoto(true);
    }

    longPressHandled = false;
  }

  lastButtonState = state;

  delay(5);
}
