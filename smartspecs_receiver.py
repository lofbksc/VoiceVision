import json
import os
import threading
import time
import wave
import shutil
import subprocess

from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

# Gemini code shared with the test script in this folder
from gemini_test import (
    TTS_DEFAULT_MODEL,
    TTS_SAMPLE_RATE,
    TTS_VOICE,
    GeminiError,
    ask_gemini,
    describe_image,
    load_settings,
    make_client,
    text_to_speech,
)


HOST = "0.0.0.0"
PORT = 5000

BASE_DIR = Path(__file__).resolve().parent
SESSIONS_DIR = BASE_DIR / "Sessions"

PAIRING_WINDOW_SECONDS = 120

SAMPLE_RATE = 16000
CHANNELS = 1
SAMPLE_WIDTH = 2

latest_image_session = None
latest_image_time = None

session_lock = threading.Lock()

# Set in main()
gemini_client = None
gemini_model = None
tts_model = None


def create_session():
    timestamp = datetime.now().strftime("%Y%m%d_%H%M%S")

    session_dir = SESSIONS_DIR / f"Session_{timestamp}"
    session_dir.mkdir(parents=True, exist_ok=True)

    return session_dir


def save_metadata(session_dir, data):
    metadata_path = session_dir / "metadata.json"

    with open(metadata_path, "w", encoding="utf-8") as file:
        json.dump(data, file, indent=4)


def update_metadata(session_dir, **fields):
    metadata_path = session_dir / "metadata.json"

    with open(metadata_path, "r", encoding="utf-8") as file:
        metadata = json.load(file)

    metadata.update(fields)
    save_metadata(session_dir, metadata)


def save_reply_wav(session_dir, pcm):
    with wave.open(str(session_dir / "reply.wav"), "wb") as reply_file:
        reply_file.setnchannels(CHANNELS)
        reply_file.setsampwidth(SAMPLE_WIDTH)
        reply_file.setframerate(TTS_SAMPLE_RATE)
        reply_file.writeframes(pcm)


def create_video(session_dir):
    image_path = session_dir / "image.jpg"
    audio_path = session_dir / "audio.wav"
    video_path = session_dir / "session.mp4"

    ffmpeg = shutil.which("ffmpeg")

    if ffmpeg is None:
        print("\nFFmpeg was not found.")
        print("The image and audio were saved, but the video was not created.")
        return False

    if not image_path.exists() or not audio_path.exists():
        print("Cannot create video: image or audio file is missing.")
        return False

    command = [
        ffmpeg,
        "-y",
        "-loop", "1",
        "-framerate", "30",
        "-i", str(image_path),
        "-i", str(audio_path),
        "-c:v", "libx264",
        "-tune", "stillimage",
        "-pix_fmt", "yuv420p",
        "-c:a", "aac",
        "-b:a", "128k",
        "-shortest",
        "-movflags", "+faststart",
        str(video_path)
    ]

    try:
        result = subprocess.run(
            command,
            capture_output=True,
            text=True
        )

        if result.returncode == 0 and video_path.exists():
            print(f"\nVideo created successfully: {video_path}")

            metadata_path = session_dir / "metadata.json"

            metadata = {}

            if metadata_path.exists():
                with open(metadata_path, "r", encoding="utf-8") as file:
                    metadata = json.load(file)

            metadata["video"] = "session.mp4"
            metadata["video_created"] = True

            save_metadata(session_dir, metadata)

            return True

        print("\nFFmpeg could not create the video.")
        print(result.stderr)

        return False

    except Exception as error:
        print(f"Video creation error: {error}")
        return False


class SmartSpecsHandler(BaseHTTPRequestHandler):

    def do_POST(self):
        global latest_image_session
        global latest_image_time

        url = urlparse(self.path)
        path = url.path

        content_length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(content_length)

        if path == "/upload":
            # Short press: /upload -> the scene is described out loud.
            # Long press: /upload?describe=0 -> just saved; the question follows.
            describe = parse_qs(url.query).get("describe") != ["0"]
            self.handle_image_upload(body, describe)

        elif path == "/audio":
            self.handle_audio_upload(body)

        else:
            self.send_text(404, "Endpoint not found")

    def handle_image_upload(self, image_data, describe):
        global latest_image_session
        global latest_image_time

        try:
            with session_lock:
                session_dir = create_session()

                image_path = session_dir / "image.jpg"
                image_path.write_bytes(image_data)

                metadata = {
                    "created": datetime.now().isoformat(),
                    "image": "image.jpg",
                    "audio": None,
                    "video": None,
                    "video_created": False
                }

                save_metadata(session_dir, metadata)

                # Only a long-press photo waits for its question audio;
                # a short-press photo is answered right away.
                if not describe:
                    latest_image_session = session_dir
                    latest_image_time = datetime.now()

            print("\nPhoto received successfully!")
            print(f"Saved to: {image_path}")

            if describe:
                self.send_spoken_reply(session_dir)
            else:
                self.send_text(200, "Image saved successfully")

        except Exception as error:
            print(f"Image upload error: {error}")
            self.send_text(500, "Image upload failed")

    def handle_audio_upload(self, audio_data):
        global latest_image_session
        global latest_image_time

        try:
            with session_lock:

                if latest_image_session is None:
                    self.send_text(400, "No image session available")
                    return

                elapsed = (
                    datetime.now() - latest_image_time
                ).total_seconds()

                if elapsed > PAIRING_WINDOW_SECONDS:
                    self.send_text(400, "Image session expired")
                    return

                session_dir = latest_image_session

                audio_path = session_dir / "audio.wav"

                with wave.open(str(audio_path), "wb") as audio_file:
                    audio_file.setnchannels(CHANNELS)
                    audio_file.setsampwidth(SAMPLE_WIDTH)
                    audio_file.setframerate(SAMPLE_RATE)
                    audio_file.writeframes(audio_data)

                metadata_path = session_dir / "metadata.json"

                with open(metadata_path, "r", encoding="utf-8") as file:
                    metadata = json.load(file)

                metadata["audio"] = "audio.wav"
                metadata["audio_received"] = datetime.now().isoformat()

                save_metadata(session_dir, metadata)

                print("\nAudio received successfully!")
                print(f"Saved to: {audio_path}")

                latest_image_session = None
                latest_image_time = None

            self.send_spoken_reply(session_dir, audio_path.read_bytes())

            # Build the MP4 in the background, after the reply went out
            threading.Thread(target=create_video, args=(session_dir,)).start()

        except Exception as error:
            print(f"Audio upload error: {error}")
            self.send_text(500, "Audio upload failed")

    def send_spoken_reply(self, session_dir, question_wav=None):
        """
        Ask Gemini about the session photo (plus the spoken question, if
        given), turn the answer into speech and send it back as raw 16-bit
        little-endian mono PCM. If Gemini or TTS fails, send HTTP 500 with a
        short message instead. The session files are saved either way.
        """
        image = (session_dir / "image.jpg").read_bytes()

        try:
            start = time.perf_counter()

            if question_wav is None:
                print(f"Asking {gemini_model} to describe the scene...")
                answer = describe_image(gemini_client, gemini_model, image)
            else:
                print(f"Question sent to {gemini_model} (photo + audio)...")
                answer = ask_gemini(gemini_client, gemini_model, question_wav, image)

            print(f"Answer ({time.perf_counter() - start:.2f} s): {answer}")
            update_metadata(session_dir, answer=answer)

            start = time.perf_counter()
            pcm = text_to_speech(gemini_client, tts_model, answer)

        except GeminiError as error:
            print(f"\nGemini error: {error}")
            update_metadata(session_dir, error=str(error))
            self.send_text(500, "AI reply failed: " + str(error).splitlines()[0])
            return

        seconds = len(pcm) / (TTS_SAMPLE_RATE * SAMPLE_WIDTH)
        print(f"TTS done ({time.perf_counter() - start:.2f} s): {seconds:.1f} s of speech")

        save_reply_wav(session_dir, pcm)
        update_metadata(session_dir, reply_audio="reply.wav")

        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(pcm)))
        self.end_headers()

        try:
            self.wfile.write(pcm)
            print(f"Reply sent: {len(pcm):,} bytes")
        except ConnectionError:
            print("The glasses disconnected before the whole reply was sent.")

    def send_text(self, code, text):
        """Send a short plain-text reply; the glasses print it to Serial."""
        body = text.encode("utf-8")

        self.send_response(code)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, format, *args):
        print(f"[{self.log_date_time_string()}] {format % args}")


def main():
    global gemini_client
    global gemini_model
    global tts_model

    SESSIONS_DIR.mkdir(parents=True, exist_ok=True)

    print("--------------------------------------")
    print("       SMARTSPECS RECEIVER")
    print("--------------------------------------")

    # GEMINI_API_KEY and GEMINI_MODEL come from .env (or the environment),
    # read the same way as in gemini_test.py
    api_key, gemini_model = load_settings()
    tts_model = os.getenv("GEMINI_TTS_MODEL", "").strip() or TTS_DEFAULT_MODEL
    gemini_client = make_client(api_key)

    print(f"Gemini model: {gemini_model}")
    print(f"TTS model: {tts_model} (voice {TTS_VOICE}, {TTS_SAMPLE_RATE} Hz)")

    ffmpeg = shutil.which("ffmpeg")

    if ffmpeg:
        print(f"FFmpeg found: {ffmpeg}")
    else:
        print("WARNING: FFmpeg was not found in PATH.")
        print("Photos and audio will still be saved.")
        print("MP4 creation will work after FFmpeg is accessible.")

    server = ThreadingHTTPServer((HOST, PORT), SmartSpecsHandler)

    print(f"\nServer running on port {PORT}")
    print(f"Listening on: {HOST}")
    print(f"Saving sessions to: {SESSIONS_DIR}")
    print("\nWaiting for SmartSpecs uploads...")
    print("--------------------------------------")

    try:
        server.serve_forever()

    except KeyboardInterrupt:
        print("\nStopping SmartSpecs receiver...")
        server.server_close()


if __name__ == "__main__":
    main()
