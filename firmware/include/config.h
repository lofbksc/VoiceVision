// VoiceVision pin and audio settings (Seeed XIAO ESP32-S3 Sense).
// Wi-Fi and receiver address live in secrets.h, not here.
#pragma once

// Onboard camera: CAMERA_MODEL_XIAO_ESP32S3 values from Seeed's camera_pins.h
#define PWDN_GPIO_NUM   -1
#define RESET_GPIO_NUM  -1
#define XCLK_GPIO_NUM   10
#define SIOD_GPIO_NUM   40
#define SIOC_GPIO_NUM   39
#define Y9_GPIO_NUM     48
#define Y8_GPIO_NUM     11
#define Y7_GPIO_NUM     12
#define Y6_GPIO_NUM     14
#define Y5_GPIO_NUM     16
#define Y4_GPIO_NUM     18
#define Y3_GPIO_NUM     17
#define Y2_GPIO_NUM     15
#define VSYNC_GPIO_NUM  38
#define HREF_GPIO_NUM   47
#define PCLK_GPIO_NUM   13

// Onboard PDM microphone (I2S port 0)
#define MIC_CLK_PIN     42
#define MIC_DATA_PIN    41

// MAX98357A amplifier (I2S port 1)
#define AMP_BCLK_PIN    D0   // GPIO 1
#define AMP_LRC_PIN     D1   // GPIO 2 (LRC / WS)
#define AMP_DIN_PIN     D3   // GPIO 4

// Push-to-talk button
#define BUTTON_PIN      D2   // GPIO 3
// How the button is wired:
//   1 = button to 3V3 with an external 10k pull-down (pressed reads HIGH)
//   0 = button to GND, no resistor; the internal pull-up is used (pressed reads LOW)
#define BUTTON_ACTIVE_HIGH  1

// Free XIAO pins for the amp and button: D0-D7 (GPIO 1-6, 43, 44).
// Do NOT use D8, D9, D10 (microSD) - the build fails if you do.

// Audio
#define MIC_SAMPLE_RATE       16000  // Hz (the speaker runs at 24 kHz, the rate of Gemini's speech)
#define MAX_RECORD_SECONDS    8
#define MIN_RECORD_MS         500    // a press shorter than this is a photo-only tap
// Spoken answers. How loud they arrive is set by REPLY_BOOST_DB in receiver.py.
// Speech at 100% stays well under the 1 W speaker's rating with the amp on
// 3.3 V or the battery (not 5 V).
#define REPLY_VOLUME_PERCENT  100
#define BEEP_VOLUME_PERCENT   30     // start-up and error tones

// Wi-Fi
#define WIFI_CONNECT_TIMEOUT_MS  20000  // at power-up; the glasses still work offline after this
#define WIFI_RETRY_TIMEOUT_MS    5000   // before each upload, if Wi-Fi dropped
