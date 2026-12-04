# AI Glasses: System Spec and Test Plan

> **Revision note:** the hardware has changed from an ESP32-WROOM-32 with separate camera and microphone modules to a **Seeed XIAO ESP32-S3 Sense** (built-in camera and microphone). This version supersedes all earlier hardware details, pin numbers and memory constraints. Anything in the project that still assumes the WROOM-32, an INMP441 microphone, a TP4056 charger or a 520 KB RAM limit is out of date and should be updated to match this document.

## 1. What the system does

The user presses a push-to-talk button on the glasses. The glasses take one photo, record the user's voice while the button is held, and send both to a relay server over Wi-Fi. The server sends the voice audio and photo together to a Google Gemini multimodal model (which understands speech directly, so no separate transcription step is needed), converts the text reply to speech, and streams that audio back. The glasses play it through a small speaker.

```
┌────────────────── GLASSES (Seeed XIAO ESP32-S3 Sense) ──────────────────┐
│  Camera (onboard, DVP interface) ──┐                                     │
│  PDM microphone (onboard, I2S0) ───┼──► ESP32-S3 ──Wi-Fi / WebSocket─┐   │
│  MAX98357A amp ◄── (I2S1 TX) ──────┘                                 │   │
│  Push-to-talk button                                                 │   │
└──────────────────────────────────────────────────────────────────────┼───┘
                                                                       ▼
┌──────────────────────────── RELAY SERVER (Python) ──────────────────────┐
│  1. Gemini multimodal model (voice audio + image → text reply)          │
│  →  2. Gemini text-to-speech  →  stream raw PCM audio back to glasses    │
└──────────────────────────────────────────────────────────────────────────┘
```

**Design rule:** the glasses only capture and play. All heavy work (AI calls, decoding, format conversion) happens on the server. Memory is no longer the reason for this (the XIAO has 8 MB of PSRAM); the reasons are simpler firmware, lower power use and heat on a wearable, keeping API keys off the device, and being able to change AI providers without re-flashing the glasses.

## 2. Hardware reference

| Part | Model | Interface | Power |
|---|---|---|---|
| Microcontroller | Seeed XIAO ESP32-S3 Sense (ESP32-S3, 8 MB OPI PSRAM, 8 MB flash, external Wi-Fi antenna) | — | Onboard regulation from USB-C or LiPo |
| Camera | Onboard Sense camera: OV2640 or OV3660 depending on batch (both 4:3) | Dedicated camera (DVP) interface; does not use I2S | From board |
| Microphone | Onboard Sense PDM microphone | I2S0 in PDM receive mode | From board |
| Amplifier | MAX98357A I2S breakout (Adafruit product 3006 or compatible clone) | I2S1 transmit | 3.3 V pin or battery directly; **not** 5 V |
| Speaker | 15 mm, 1 W, 8 Ω | Amp output | — |
| Battery | 3.7 V single-cell LiPo with protection board. 1000 mAh (803040) for bench testing; a smaller cell (e.g. 502535 or 602035) is planned for the wearable | Soldered to the XIAO's BAT pads via a JST 1.25 mm socket | — |
| Charging | Built into the XIAO; charges through its USB-C port | — | — |
| Other | Inline slide switch on battery +, 6×6 mm push button, 100 µF + 100 nF capacitors across amp power | — | — |

There is no separate charger board or voltage regulator. The ESP32-S3 has Bluetooth Low Energy only (no Bluetooth Classic), which does not matter because the design uses Wi-Fi.

### Pin assignment

All pins live in a single firmware file, `firmware/include/config.h`. All pins below are confirmed on the wired hardware.

| Signal | XIAO pin | Status / notes |
|---|---|---|
| Amp BCLK | D0 (GPIO 1) | Confirmed |
| Amp LRC / WS (word select) | D1 (GPIO 2) | Confirmed |
| Amp DIN | D3 (GPIO 4) | Confirmed |
| Push-to-talk button | D2 (GPIO 3), external 10k pull-down, pressed = HIGH | Confirmed |
| Camera pins | Onboard | `CAMERA_MODEL_XIAO_ESP32S3` values from Seeed's `camera_pins.h` |
| Microphone (PDM) | Onboard: clock GPIO 42, data GPIO 41 | Confirmed |
| D8, D9, D10 | — | Avoid: shared with the onboard microSD slot |

### Firmware notes

- PlatformIO with the Arduino framework, board `seeed_xiao_esp32s3`.
- The 8 MB **OPI PSRAM must be enabled** in `platformio.ini`; the camera will not start without it.
- Wi-Fi name, password, server address and device token go in `config.h`, with a committed `config.example.h` and the real `config.h` excluded from git.
- Cap playback volume in firmware so the 1 W speaker is not overdriven.
- The mic and amp use separate I2S controllers, so they do not share clocks or sample rates. Both run at 16 kHz.

### Audio and image formats the server must respect

- Images: JPEG, 320×240 (QVGA, 4:3), roughly 10–20 KB. Larger sizes (e.g. 640×480) are possible later thanks to PSRAM, but 320×240 is the default.
- Mic audio: 16 kHz, 16-bit, mono, little-endian PCM, sent in chunks of 2048 bytes (about 64 ms each). The firmware converts the PDM mic output to this format.
- Reply audio: **must be sent in exactly the same format** (16 kHz, 16-bit, mono, little-endian PCM), in chunks of at most 2048 bytes. The glasses do no decoding, resampling or format conversion.
- One persistent WebSocket connection per device. Streaming in chunks is kept for low latency, even though PSRAM could now hold a full reply.

## 3. Communication protocol (WebSocket)

Endpoint: `wss://<server>/ws` (plain `ws://` is acceptable for local testing). The device authenticates with a header `Authorization: Bearer <DEVICE_TOKEN>`.

Control messages are JSON **text** frames. Image and audio data are **binary** frames.

### Device → server

| Order | Frame | Content |
|---|---|---|
| 1 | text | `{"type":"hello","device_id":"glasses-01","fw":"0.1.0","audio":{"rate":16000,"bits":16,"channels":1}}` |
| 2 | text | `{"type":"image","format":"jpeg","bytes":<N>}` |
| 3 | binary | The JPEG, in one or more frames totalling N bytes |
| 4 | text | `{"type":"audio_start"}` |
| 5 | binary | PCM chunks, 2048 bytes each (last may be shorter) |
| 6 | text | `{"type":"audio_end"}` |

Steps 2–6 repeat for each button press. The image is optional; if absent, the AI answers from audio alone.

### Server → device

| Frame | Content |
|---|---|
| text | `{"type":"status","stage":"thinking" \| "speaking"}` |
| text | `{"type":"reply_text","text":"..."}` (for logging and debugging) |
| text | `{"type":"audio_start","rate":16000,"bits":16,"channels":1}` |
| binary | PCM chunks, ≤ 2048 bytes each |
| text | `{"type":"audio_end"}` |
| text | `{"type":"error","code":"...","message":"..."}` |

Error codes to support: `unauthorized`, `audio_too_short` (under 0.3 s of speech), `image_too_large` (over 100 KB), `bad_format`, `upstream_failure` (an AI API call failed, timed out or hit a quota).

## 4. Relay server

- Language: Python 3.11+, using `FastAPI` (or `websockets`) with `asyncio`.
- AI provider: **Google Gemini API, free tier**, via the official `google-genai` Python SDK.
- All secrets and model names come from environment variables (`.env`, loaded with `python-dotenv`); nothing is hard-coded:
  - `DEVICE_TOKEN`
  - `GEMINI_API_KEY`
  - `GEMINI_MODEL` (the multimodal model; check Google's current free-tier list, since model names change often)
  - `GEMINI_TTS_MODEL`
  - `LLM_PROVIDER` = `mock` | `gemini`
  - `TTS_PROVIDER` = `mock` | `local` | `gemini`
- Each AI stage sits behind a small interface so providers can be swapped:
  - `AssistantModel.respond(pcm_audio, rate, jpeg_bytes | None) -> str` (Gemini receives the audio, wrapped as WAV, plus the image in one request)
  - `TextToSpeech.synthesize(text) -> pcm_bytes` (16 kHz, 16-bit, mono)
- Implementations required:
  - **mock** for both stages, working fully offline with no API key (the model returns a fixed reply mentioning the image size and audio duration; TTS returns a short generated tone of plausible length).
  - **local** TTS using a free offline engine (e.g. `pyttsx3` or Piper), so most development does not spend the Gemini TTS quota.
  - **gemini** for both stages.
- Reuse the Gemini request code from the standalone test script (section 6, step 1) rather than writing it twice.
- Whatever audio format a TTS provider returns, the server converts it to 16 kHz 16-bit mono PCM before sending.
- Trim leading and trailing silence from mic audio before sending it to the model.
- Keep the system instruction short and tuned for spoken output: one to three sentences, no markdown, no lists, describe what is visible in the image when relevant.
- Log per-stage timings (receive, model, TTS, first audio byte sent, total).

### Free-tier quota handling

The free tier limits requests per day per Google Cloud project (resetting at midnight Pacific time), and text-to-speech has a much lower daily limit than the multimodal model.

- Keep a simple daily counter of Gemini calls per model, persisted to a small JSON file, and print it after each request.
- Allow optional caps via `GEMINI_DAILY_CAP` and `GEMINI_TTS_DAILY_CAP`; when a cap is reached, return `upstream_failure` with a message saying the daily quota is used up, instead of calling the API.
- Treat HTTP 429 from Gemini as `upstream_failure` with a clear "rate limit / quota exceeded" message. Do not retry automatically more than once.
- If `TTS_FALLBACK=local` is set, fall back to local TTS when Gemini TTS is over quota.
- Requests rejected for validation reasons (bad token, short audio, oversized image) must be rejected **before** any Gemini call, so they never use quota.

## 5. Testing without the glasses

### Hard-coded test folder

All Python test tools read their inputs from a fixed folder, with fixed file names defined as constants at the top of each script:

```
test_assets/
├── test_audio.wav    # ~3 seconds of speech, e.g. "What is wrong with this, how do I fix it?"
└── test_image.jpg    # 320×240 (4:3, the same shape the camera captures), under 20 KB
```

Required formats:

| File | Requirement |
|---|---|
| `test_audio.wav` | WAV, 16 kHz, 16-bit, mono PCM, 2.5–3.5 s long (about 96 KB) |
| `test_image.jpg` | JPEG, exactly 320×240 pixels (4:3 landscape), under 20 KB |

Scripts validate both files on startup (format, duration, dimensions, size) and exit with a clear message saying exactly what is wrong if either fails. They do **not** silently convert them, so every test run uses identical input.

Also provide `tools/make_test_assets.py`, which takes any audio recording and any photo and writes correctly formatted versions into `test_assets/`: it converts audio to 16 kHz mono 16-bit and trims or pads it to 3.0 s, and center-crops the photo to 4:3, resizes it to 320×240, and lowers JPEG quality until it is under 20 KB.

### Device simulator

A Python script that behaves exactly like the glasses from the server's point of view:

1. Validate the two files in `test_assets/`.
2. Connect to the server's WebSocket with the device token and send `hello`.
3. Send `test_image.jpg` as the image.
4. Send the audio from `test_audio.wav` in 2048-byte chunks, **paced in real time** (one chunk every ~64 ms) to mimic live recording.
5. Receive status messages, reply text and the audio stream.
6. Save the received audio as `output/reply_<n>.wav` and optionally play it.
7. Print the per-stage latency, the day's Gemini request counts, and confirm every reply chunk was ≤ 2048 bytes and in the agreed format.

Flags: `--no-image` (audio-only test), `--repeat N` (N requests on one connection), `--short-audio` (sends only the first 0.2 s, for the error test), `--bad-token`, `--big-image` (pads the image past 100 KB).

### Test cases

| # | Scenario | Providers | Gemini calls | Expected result |
|---|---|---|---|---|
| 1 | Image + question | mock / mock | 0 | Full round trip, reply WAV saved, correct format |
| 2 | Image + question | gemini / gemini | 1 model + 1 TTS | Spoken reply that describes the image correctly |
| 3 | Audio only, no image | gemini / local | 1 model | Reply based on audio alone |
| 4 | Under 0.3 s of audio | any | 0 | `audio_too_short` error |
| 5 | Wrong token | any | 0 | `unauthorized`, connection closed |
| 6 | Image over 100 KB | any | 0 | `image_too_large` error |
| 7 | Simulator disconnects mid-audio | any | 0 | Server discards the partial request, no crash |
| 8 | AI API timeout (simulated in mock) | mock | 0 | `upstream_failure` error within 15 s |
| 9 | Three requests in a row on one connection | mock / mock | 0 | All succeed on the same WebSocket |
| 10 | Daily cap reached (set cap to 0) | gemini | 0 | `upstream_failure` with quota message, no API call made |

A full pass of this table uses about 2 multimodal calls and 1 TTS call. Run case 9 against real providers only occasionally, since it uses 3 of each.

### Firmware testing

- **Wokwi** (browser or VS Code) can run the firmware logic (button, state machine, Wi-Fi, WebSocket) but cannot simulate the camera, microphone or amp. For Wokwi runs, a build flag may substitute the test image and audio, compiled into the firmware, for the camera and mic.
- The camera, microphone, amp and battery are tested on real hardware using the self-test firmware (section 6, step 2).

### Success criteria

- All test cases pass with mock providers, and cases 2, 3 and 10 pass with Gemini.
- With real providers, time from `audio_end` to the first reply audio chunk is under 3 seconds on a normal connection.
- Reply audio is never sent in chunks larger than 2048 bytes and always matches 16 kHz, 16-bit, mono.

## 6. Build order

1. **Standalone Gemini test script** (done): reads `test_assets/`, sends the image and audio to Gemini in one request, prints the text reply and timing. API key and model name from `.env`.
2. **Firmware hardware self-test** (current step): PlatformIO project in `firmware/` with all pins in `config.h`. On startup it reports PASS/FAIL over serial for PSRAM detection, camera init plus one test photo (size in bytes), microphone init plus one second of recording (peak level), and a short test tone through the amp. Must compile now; full testing happens once the hardware is wired.
3. Relay server with mock providers and the protocol above.
4. Test-asset tool, device simulator, and test cases 1 and 4–9.
5. Local TTS, then Gemini model and TTS with quota handling; test cases 2, 3 and 10.
6. Full glasses firmware (push-to-talk state machine, streaming, sleep, watchdog, Wi-Fi reconnect, OTA updates), replacing the simulator and using the same protocol.

## 7. Project layout

```
ai-glasses/
├── gemini_test.py         # step 1 standalone test (or wherever it was built)
├── server/
│   ├── main.py            # WebSocket endpoint and pipeline
│   ├── providers/         # assistant.py, tts.py (mock, local, gemini)
│   ├── quota.py           # daily request counter and caps
│   └── audio_utils.py     # resampling, silence trimming, chunking
├── simulator/
│   └── device_sim.py      # reads the hard-coded test_assets/ files
├── tools/
│   └── make_test_assets.py
├── test_assets/           # test_audio.wav (~3 s) and test_image.jpg (320×240)
├── output/                # saved reply audio
├── firmware/              # PlatformIO project for the XIAO ESP32-S3 Sense
│   ├── platformio.ini
│   ├── include/
│   │   ├── config.h           # all pins and audio settings
│   │   ├── secrets.h          # Wi-Fi and receiver address (not in git)
│   │   └── config.example.h
│   └── src/main.cpp
├── .env.example
├── .gitignore
└── README.md
```

Files that already exist from step 1 may be in different places; keep them where they are unless moving them clearly simplifies the layout.
