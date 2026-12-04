"""Receiver for the glasses: saves photos and audio into captures/ and answers
each spoken question out loud.

Run:  python receiver.py   (listens on port 5000)

/upload  a photo (JPEG), saved as captures/photo_<time>.jpg
/audio   a question (raw 16 kHz 16-bit mono PCM), saved as captures/audio_<time>.wav.
         It goes to Gemini with the photo from the same button press. The answer
         is turned into speech, made louder for the glasses' small speaker,
         saved as reply_<time>.wav (the text as reply_<time>.txt) and sent back
         as raw 24 kHz 16-bit mono PCM, which the glasses play.
"""
import array
import math
import os
import time
import wave
from datetime import datetime

from flask import Flask, Response, request

# Gemini code shared with gemini_test.py
from gemini_test import (
    CAPTURES_DIR,
    TTS_DEFAULT_MODEL,
    TTS_SAMPLE_RATE,
    GeminiError,
    ask_gemini,
    load_settings,
    make_client,
    photo_for,
    text_to_speech,
)

# How loud spoken answers are. Gemini's speech already peaks close to full
# scale, so just turning it up would clip. Instead louder() boosts it and turns
# each loud moment back down to REPLY_CEILING, which raises the quieter parts.
REPLY_BOOST_DB = 12           # how much louder; 0 = as Gemini made it. Past 12
                              # the voice gets squashed for little extra volume.
REPLY_HIGH_PASS_HZ = 450      # the 15 mm speaker can't play deeper sound, so it
                              # is removed to leave more room for the rest
REPLY_CEILING = 0.89          # loudest allowed peak (0.89 = 1 dB below full scale)
REPLY_RELEASE_SECONDS = 0.08  # how quickly the volume comes back after a loud moment

CAPTURES_DIR.mkdir(exist_ok=True)
app = Flask(__name__)

# Set when the script starts (bottom of this file)
client = None
model = None
tts_model = None


def new_path(prefix, ext):
    """Timestamped file name; adds _1, _2... if two arrive in the same second."""
    stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    path = CAPTURES_DIR / f"{prefix}_{stamp}.{ext}"
    n = 1
    while path.exists():
        path = CAPTURES_DIR / f"{prefix}_{stamp}_{n}.{ext}"
        n += 1
    return path


def high_pass(samples, rate, cutoff_hz):
    """Second-order Butterworth high-pass filter (a standard biquad)."""
    w = 2 * math.pi * cutoff_hz / rate
    alpha = math.sin(w) / math.sqrt(2)
    cos_w = math.cos(w)
    a0 = 1 + alpha
    b0 = (1 + cos_w) / 2 / a0
    b1 = -(1 + cos_w) / a0
    a1 = -2 * cos_w / a0
    a2 = (1 - alpha) / a0
    out = []
    x1 = x2 = y1 = y2 = 0.0
    for x in samples:
        y = b0 * (x + x2) + b1 * x1 - a1 * y1 - a2 * y2
        x2, x1 = x1, x
        y2, y1 = y1, y
        out.append(y)
    return out


def louder(pcm, rate):
    """
    Make 16-bit mono PCM speech louder without clipping: remove the bass the
    speaker can't play, boost by REPLY_BOOST_DB, and turn the gain down around
    each loud moment just enough that no peak passes REPLY_CEILING.
    """
    samples = array.array("h", pcm[: len(pcm) // 2 * 2])
    if not samples:
        return b""
    x = high_pass([s / 32768 for s in samples], rate, REPLY_HIGH_PASS_HZ)
    boost = 10 ** (REPLY_BOOST_DB / 20)
    block = rate // 500  # 2 ms

    # The most gain each 2 ms block can take before its peak passes the ceiling
    allowed = []
    for start in range(0, len(x), block):
        peak = max(map(abs, x[start:start + block])) * boost
        allowed.append(min(1.0, REPLY_CEILING / peak) if peak else 1.0)

    # Gain at the start of each block: no more than the blocks on either side
    # allow (so it turns down just before a loud sound), then back up gradually
    recover = 1 - math.exp(-block / (rate * REPLY_RELEASE_SECONDS))
    gains = []
    gain = 1.0
    for k in range(len(allowed) + 1):
        limit = min(allowed[max(k - 1, 0)], allowed[min(k, len(allowed) - 1)])
        gain = min(limit, gain + (1 - gain) * recover)
        gains.append(gain)

    # Apply it, sliding smoothly from each block's gain to the next one's
    out = array.array("h")
    for k, start in enumerate(range(0, len(x), block)):
        g = gains[k] * boost * 32767
        step = (gains[k + 1] - gains[k]) * boost * 32767 / block
        out.extend(int(v * (g + step * j)) for j, v in enumerate(x[start:start + block]))
    return out.tobytes()


def answer_out_loud(audio_path):
    """
    Ask Gemini the recorded question about the photo from the same button press.
    Returns the answer as speech for the glasses, or an error message (HTTP 500).
    """
    photo = photo_for(audio_path)
    if photo is None:
        print("No photo from this button press; answering from the audio alone.")
    try:
        start = time.perf_counter()
        answer = ask_gemini(
            client, model, audio_path.read_bytes(), photo.read_bytes() if photo else None
        )
        print(f"Answer ({time.perf_counter() - start:.1f} s): {answer}")
        start = time.perf_counter()
        speech = louder(text_to_speech(client, tts_model, answer), TTS_SAMPLE_RATE)
    except GeminiError as error:
        print(f"Gemini error: {error}")
        return "No answer: " + str(error).splitlines()[0], 500

    reply_path = audio_path.with_name(audio_path.name.replace("audio_", "reply_", 1))
    with wave.open(str(reply_path), "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(TTS_SAMPLE_RATE)
        wav.writeframes(speech)
    reply_path.with_suffix(".txt").write_text(answer, encoding="utf-8")
    seconds = len(speech) / (TTS_SAMPLE_RATE * 2)
    print(f"Speech ({time.perf_counter() - start:.1f} s): {seconds:.1f} s long, "
          f"saved as {reply_path.name}")
    return Response(speech, mimetype="application/octet-stream")


@app.post("/upload")
def upload_photo():
    path = new_path("photo", "jpg")
    path.write_bytes(request.get_data())
    print(f"Saved {path.name}")
    return f"Saved {path.name}"


@app.post("/audio")
def upload_audio():
    path = new_path("audio", "wav")
    with wave.open(str(path), "wb") as wav:
        wav.setnchannels(1)       # mono
        wav.setsampwidth(2)       # 16-bit
        wav.setframerate(16000)   # 16 kHz
        wav.writeframes(request.get_data())
    print(f"Saved {path.name}")
    return answer_out_loud(path)


if __name__ == "__main__":
    # GEMINI_API_KEY, GEMINI_MODEL and (optional) GEMINI_TTS_MODEL come from .env
    api_key, model = load_settings()
    tts_model = os.getenv("GEMINI_TTS_MODEL", "").strip() or TTS_DEFAULT_MODEL
    client = make_client(api_key)
    print(f"Gemini model: {model}   Speech model: {tts_model}")
    app.run(host="0.0.0.0", port=5000)
