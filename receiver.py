"""Minimal receiver for the glasses: saves photos and audio into captures/.

Run:  python receiver.py   (listens on port 5000)
"""
import wave
from datetime import datetime
from pathlib import Path

from flask import Flask, request

CAPTURES = Path(__file__).parent / "captures"
CAPTURES.mkdir(exist_ok=True)

app = Flask(__name__)


def new_path(prefix, ext):
    """Timestamped file name; adds _1, _2... if two arrive in the same second."""
    stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    path = CAPTURES / f"{prefix}_{stamp}.{ext}"
    n = 1
    while path.exists():
        path = CAPTURES / f"{prefix}_{stamp}_{n}.{ext}"
        n += 1
    return path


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
    return f"Saved {path.name}"


if __name__ == "__main__":
    app.run(host="0.0.0.0", port=5000)
