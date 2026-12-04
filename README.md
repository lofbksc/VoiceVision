# VoiceVision

DIY AI smart glasses: a Seeed XIAO ESP32-S3 Sense (onboard camera and PDM
microphone) plus a MAX98357A I2S amplifier and a small speaker. See
`ai-glasses-spec (2).md` for the full design.

So far this repo has:

1. **`gemini_test.py`**: sends one photo and one spoken question to Google
   Gemini and prints the answer.
2. **`firmware/`**: a hardware self-test for the glasses that reports PASS/FAIL
   for PSRAM, camera, microphone and amplifier.

---

## 1. Gemini test script

### Files

| File | What it is |
|---|---|
| `gemini_test.py` | The test script (its Gemini code will be reused by the relay server) |
| `test_assets/test_image.jpg` | Photo sent to Gemini |
| `test_assets/test_audio.wav` | Spoken question about the photo |
| `.env.example` | Template for your API key and model name |

The test files must match what the glasses produce. The script checks them
before calling the API and stops with a clear message if they're wrong. It
never converts them, so every run uses identical input.

| File | Requirement |
|---|---|
| `test_audio.wav` | WAV, 16 kHz, 16-bit, mono PCM, 2.5 to 3.5 s long |
| `test_image.jpg` | JPEG, exactly 320x240 pixels, under 20 KB |

The included files are a simple drawn house and a computer voice asking
"What am I looking at? What color is the house?" (3.0 s). Replace them with
your own (same names and formats) whenever you like.

### Setup (once)

You need Python 3.11 or newer and a free Gemini API key from
<https://aistudio.google.com/apikey>.

**Windows (PowerShell)**

```powershell
cd path\to\voicevision
python -m venv .venv
.\.venv\Scripts\Activate.ps1
pip install -r requirements.txt
copy .env.example .env
notepad .env
```

If PowerShell refuses to run `Activate.ps1`, run
`Set-ExecutionPolicy -Scope CurrentUser RemoteSigned` once and try again.

**Mac (Terminal)**

```bash
cd path/to/voicevision
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
cp .env.example .env
open -e .env
```

In `.env`, replace `your-api-key-here` with your key. `GEMINI_MODEL` can stay
as the default.

### Run

Activate the virtual environment (the `Activate.ps1` / `source` line above),
then run:

```
python gemini_test.py          # newest button press saved in captures/ by receiver.py
python gemini_test.py --test   # the fixed files in test_assets/
```

With no option, it uses the newest recording in `captures/` and the photo
from the same button press. Recordings may be 0.5 to 8 s long (the firmware's
limits). If your last press was a short tap (photo only), it says so and uses
the newest press that had a question.

Example output (the answer wording and timing will differ):

```
Image: test_image.jpg  OK (5,706 bytes, 320x240)
Audio: test_audio.wav  OK (96,044 bytes, 16 kHz 16-bit mono)

Sending to gemini-3.5-flash-lite ...

--- Gemini response ---
You're looking at a simple drawing of a red house with a brown roof ...
-----------------------
Request took 1.84 s
```

### When something goes wrong

The script prints one clear `ERROR:` line instead of a stack trace:

- **Bad test file**: it names the file and what's wrong (missing, wrong size,
  wrong sample rate, too long, and so on).
- **Missing `.env`, key, or model name**: it says which one, and where.
- **HTTP 429 (rate limit / quota)**: it says whether you hit the per-minute or
  the daily free-tier limit, if Google reports which. Daily limits reset at
  midnight Pacific time. The script never retries by itself, so it can't burn
  through your quota.
- **HTTP 404**: the model name is out of date. Pick a current one from
  <https://ai.google.dev/gemini-api/docs/models> and update `GEMINI_MODEL`.

---

## 2. Firmware hardware self-test

A PlatformIO project (Arduino framework) for the XIAO ESP32-S3 Sense.

| File | What it is |
|---|---|
| `firmware/platformio.ini` | Board settings, including the 8 MB OPI PSRAM |
| `firmware/include/config.example.h` | Template for every pin, plus Wi-Fi and server settings (in git) |
| `firmware/include/config.h` | Your real copy (not in git) |
| `firmware/src/main.cpp` | The self-test |

### Setup

1. Copy `firmware/include/config.example.h` to `firmware/include/config.h`.
   It's already been done once; edit `config.h`, not the example.
2. Check the pins marked `TODO: confirm pin` (amp BCLK/LRC/DIN and the button)
   against how you actually wired them.
3. Open the `firmware` folder in VS Code with the PlatformIO extension. Opening
   `voicevision` itself won't work, because PlatformIO looks for
   `platformio.ini` in the folder you open.

### Build, upload, watch

Use the PlatformIO toolbar buttons (check mark = build, arrow = upload,
plug = serial monitor), or from a terminal in `firmware/`:

```
pio run                  # build
pio run -t upload        # upload to the board over USB-C
pio device monitor       # watch the results (115200 baud)
```

On power-up the board tests each part and prints a summary:

```
[PASS] PSRAM: 8192 KB total, 8xxx KB free
[PASS] Camera init: OV2640
[PASS] Camera photo: 9876 bytes, 320x240
[PASS] Microphone init: PDM mic on I2S0, 16 kHz 16-bit mono
       Recording 1 second now - speak or clap!
[PASS] Microphone record: peak level 5120 of 32767 (15%)
[PASS] Amplifier init: I2S1 standard mode, 16 kHz
[PASS] Amplifier tone: 1 kHz beep sent at 30% volume - did you hear it?
```

After the summary, pressing the button prints `Button pressed` / `Button
released`. Press the XIAO's RESET button to run the tests again.

Notes:

- **Amplifier PASS** only means the audio was sent. The board can't hear the
  speaker, so listen for the beep. If you hear nothing, check the amp wiring
  and the `TODO` pins.
- **Volume** is capped by `MAX_VOLUME_PERCENT` in `config.h` (30 %) to protect
  the 1 W speaker. Raise it slowly if the beep is too quiet.
- If the serial monitor shows nothing, press RESET after opening the monitor.
