"""
VoiceVision - Gemini test script.

Sends one photo and one spoken question (WAV) to Google Gemini in a single
request, then prints the text answer and how long the request took.

Run:  python gemini_test.py          latest press saved by receiver.py in captures/
      python gemini_test.py --test   the fixed files in test_assets/

receiver.py and smartspecs_receiver.py import make_client(), ask_gemini(),
text_to_speech() and more from this file, so the Gemini code exists only once.
"""

import base64
import os
import sys
import time
import wave
from pathlib import Path

# ---------------------------------------------------------------------------
# Fixed test inputs (relative to this script's folder, so it works no matter
# which directory you run it from).
# ---------------------------------------------------------------------------
PROJECT_DIR = Path(__file__).resolve().parent
TEST_ASSETS_DIR = PROJECT_DIR / "test_assets"
IMAGE_FILE = TEST_ASSETS_DIR / "test_image.jpg"
AUDIO_FILE = TEST_ASSETS_DIR / "test_audio.wav"
ENV_FILE = PROJECT_DIR / ".env"

# Photos and recordings saved by receiver.py (photo_<time>.jpg, audio_<time>.wav)
CAPTURES_DIR = PROJECT_DIR / "captures"
# Real recordings are as long as the button was held: firmware MIN_RECORD_MS
# to MAX_RECORD_SECONDS in config.h.
CAPTURE_AUDIO_MIN_SECONDS = 0.5
CAPTURE_AUDIO_MAX_SECONDS = 8.0
# The glasses upload the photo and then the audio of one press within seconds.
PAIR_WINDOW_SECONDS = 30

# Required test file formats (same as what the glasses produce).
IMAGE_WIDTH = 320
IMAGE_HEIGHT = 240
IMAGE_MAX_BYTES = 20 * 1024
AUDIO_RATE = 16000          # Hz
AUDIO_BITS = 16
AUDIO_CHANNELS = 1
AUDIO_MIN_SECONDS = 2.5
AUDIO_MAX_SECONDS = 3.5

REQUEST_TIMEOUT_SECONDS = 60

SYSTEM_INSTRUCTION = (
    "You are the voice of a pair of smart glasses. The user asks a question out "
    "loud; when a photo is attached, it shows what they are looking at. Answer "
    "in one to three plain spoken sentences. Do not use markdown, lists, "
    "headings or emojis. When it is relevant, describe what is in the image."
)

# Short text sent alongside the audio so the model knows what to do.
PROMPT_WITH_IMAGE = "Listen to the spoken question in the audio and answer it using the photo."
PROMPT_AUDIO_ONLY = "Listen to the spoken question in the audio and answer it."
# Short press on the glasses: a photo with no question.
PROMPT_DESCRIBE = "Briefly describe what I am looking at in one or two sentences."

# Text-to-speech for the spoken replies (used by smartspecs_receiver.py).
# Checked December 2026: https://ai.google.dev/gemini-api/docs/speech-generation
# TTS models take text only and are called through the Interactions API.
TTS_DEFAULT_MODEL = "gemini-3.8-flash-lite-tts"   # or set GEMINI_TTS_MODEL in .env
TTS_VOICE = "Kore"
# TTS audio is 24 kHz 16-bit mono. By default the API wraps it in a WAV file;
# we ask for headerless PCM ("audio/l16") instead, which the glasses stream
# straight to the speaker at this rate. (16000 Hz is rejected with HTTP 400.)
TTS_SAMPLE_RATE = 24000


def fail(message: str) -> None:
    """Print a clear error message and exit with a non-zero status."""
    sys.stdout.flush()  # keep normal output and the error in the right order
    print(f"\nERROR: {message}", file=sys.stderr)
    sys.exit(1)


# ---------------------------------------------------------------------------
# Imports that need packages from requirements.txt. Checked here so a missing
# install gives a helpful message instead of a stack trace.
# ---------------------------------------------------------------------------
try:
    import httpx
    from dotenv import load_dotenv
    from google import genai
    from google.genai import errors, types
except ImportError as e:
    fail(
        f"A required package is not installed ({e.name}).\n"
        "Activate your virtual environment and run:  pip install -r requirements.txt"
    )


class GeminiError(Exception):
    """A Gemini request failed. quota_exceeded is True for HTTP 429."""

    def __init__(self, message: str, quota_exceeded: bool = False):
        super().__init__(message)
        self.quota_exceeded = quota_exceeded


# ---------------------------------------------------------------------------
# Test file validation. These raise ValueError with a message saying exactly
# what is wrong. Files are never converted, so every run uses identical input.
# ---------------------------------------------------------------------------
def jpeg_dimensions(data: bytes) -> tuple[int, int]:
    """Return (width, height) of a JPEG by reading its frame header."""
    if not data.startswith(b"\xff\xd8"):
        raise ValueError("not a JPEG file (wrong file header)")
    i = 2
    while i + 9 < len(data):
        if data[i] != 0xFF:
            raise ValueError("JPEG file is corrupt")
        marker = data[i + 1]
        if marker == 0xFF:                      # padding byte, skip it
            i += 1
            continue
        if 0xD0 <= marker <= 0xD9 or marker == 0x01:   # markers with no length
            i += 2
            continue
        # SOF0-SOF15 (except DHT/JPG/DAC) hold the image size.
        if 0xC0 <= marker <= 0xCF and marker not in (0xC4, 0xC8, 0xCC):
            height = int.from_bytes(data[i + 5:i + 7], "big")
            width = int.from_bytes(data[i + 7:i + 9], "big")
            return width, height
        i += 2 + int.from_bytes(data[i + 2:i + 4], "big")
    raise ValueError("JPEG file has no image size header")


def validate_image(path: Path) -> bytes:
    """Check the image exists, is a 320x240 JPEG and under 20 KB."""
    if not path.exists():
        raise ValueError(f"Image not found: {path}")
    data = path.read_bytes()
    try:
        width, height = jpeg_dimensions(data)
    except ValueError as e:
        raise ValueError(f"{path.name}: {e}") from None
    if (width, height) != (IMAGE_WIDTH, IMAGE_HEIGHT):
        raise ValueError(
            f"{path.name} is {width}x{height}; it must be exactly "
            f"{IMAGE_WIDTH}x{IMAGE_HEIGHT}."
        )
    if len(data) >= IMAGE_MAX_BYTES:
        raise ValueError(
            f"{path.name} is {len(data):,} bytes; it must be under "
            f"{IMAGE_MAX_BYTES:,} bytes (20 KB)."
        )
    return data


def validate_audio(
    path: Path,
    min_seconds: float = AUDIO_MIN_SECONDS,
    max_seconds: float = AUDIO_MAX_SECONDS,
) -> bytes:
    """Check the audio is a 16 kHz, 16-bit, mono PCM WAV of min-max seconds."""
    if not path.exists():
        raise ValueError(f"Audio not found: {path}")
    try:
        with wave.open(str(path), "rb") as wav:
            rate = wav.getframerate()
            bits = wav.getsampwidth() * 8
            channels = wav.getnchannels()
            seconds = wav.getnframes() / rate
    except (wave.Error, EOFError) as e:
        raise ValueError(f"{path.name} is not a valid PCM WAV file ({e}).") from None

    problems = []
    if rate != AUDIO_RATE:
        problems.append(f"sample rate is {rate} Hz (need {AUDIO_RATE})")
    if bits != AUDIO_BITS:
        problems.append(f"sample size is {bits}-bit (need {AUDIO_BITS})")
    if channels != AUDIO_CHANNELS:
        problems.append(f"it has {channels} channels (need mono)")
    if not min_seconds <= seconds <= max_seconds:
        problems.append(f"it is {seconds:.2f} s long (need {min_seconds}-{max_seconds} s)")
    if problems:
        raise ValueError(f"{path.name}: " + "; ".join(problems) + ".")
    return path.read_bytes()


# ---------------------------------------------------------------------------
# Gemini request
# ---------------------------------------------------------------------------
def make_client(api_key: str, timeout_seconds: float = REQUEST_TIMEOUT_SECONDS) -> "genai.Client":
    """Create a Gemini client that never retries automatically."""
    return genai.Client(
        api_key=api_key,
        http_options=types.HttpOptions(
            timeout=int(timeout_seconds * 1000),               # milliseconds
            retry_options=types.HttpRetryOptions(attempts=1),  # try once only
        ),
    )


def describe_429(error: "errors.APIError") -> str:
    """Build a friendly explanation of a 429 rate-limit / quota error."""
    lines = ["Rate limit or quota exceeded (HTTP 429). The request was NOT retried."]

    # Google usually includes details saying which quota was hit and how long
    # to wait. Dig them out if present, but don't rely on them.
    details = error.details if isinstance(error.details, dict) else {}
    for item in details.get("error", {}).get("details", []) or []:
        if not isinstance(item, dict):
            continue
        for violation in item.get("violations", []) or []:
            quota_id = violation.get("quotaId", "")
            if quota_id:
                lines.append(f"Quota hit: {quota_id}")
                if "PerDay" in quota_id:
                    lines.append(
                        "This is the DAILY free-tier limit. It resets at midnight "
                        "Pacific time."
                    )
                elif "PerMinute" in quota_id:
                    lines.append("This is a PER-MINUTE limit. Wait a minute and try again.")
        if item.get("retryDelay"):
            lines.append(f"Google suggests waiting {item['retryDelay']} before retrying.")

    lines.append("Check your limits at https://aistudio.google.com/rate-limit")
    return "\n".join(lines)


def describe_api_error(error: "errors.APIError", model: str) -> str:
    """Turn an API error into a short, clear explanation."""
    code = error.code
    text = f"{error.status or ''} {error.message or ''}".strip()

    if code == 429:
        return describe_429(error)
    if code == 400 and "API key not valid" in (error.message or ""):
        return "Your GEMINI_API_KEY was rejected as invalid. Check it in .env."
    if code in (401, 403):
        return (
            f"Permission denied (HTTP {code}). Your API key may be invalid, "
            f"restricted, or not allowed to use this model.\nDetails: {text}"
        )
    if code == 404:
        return (
            f"Model '{model}' was not found (HTTP 404). Model names change often; "
            "check https://ai.google.dev/gemini-api/docs/models and update "
            f"GEMINI_MODEL in .env.\nDetails: {text}"
        )
    if code == 400:
        return f"The request was rejected as invalid (HTTP 400).\nDetails: {text}"
    if code >= 500:
        return (
            f"Google's server had a problem (HTTP {code}). This is usually "
            f"temporary (e.g. the model is overloaded); try again shortly.\nDetails: {text}"
        )
    return f"Gemini API error (HTTP {code}).\nDetails: {text}"


def generate_text(client: "genai.Client", model: str, contents: list) -> str:
    """Send contents to Gemini and return the text answer. Raises GeminiError on any failure."""
    try:
        response = client.models.generate_content(
            model=model,
            contents=contents,
            config=types.GenerateContentConfig(system_instruction=SYSTEM_INSTRUCTION),
        )
    except errors.APIError as e:
        raise GeminiError(describe_api_error(e, model), quota_exceeded=e.code == 429) from e
    except httpx.TimeoutException as e:
        raise GeminiError("The request to Gemini timed out.") from e
    except httpx.HTTPError as e:
        raise GeminiError(f"Network error, could not reach the Gemini API: {e}") from e

    answer = (response.text or "").strip()
    if not answer:
        # No text usually means the response was blocked or cut off.
        reason = "unknown"
        if response.prompt_feedback and response.prompt_feedback.block_reason:
            reason = f"prompt blocked ({response.prompt_feedback.block_reason})"
        elif response.candidates and response.candidates[0].finish_reason:
            reason = f"finish reason {response.candidates[0].finish_reason}"
        raise GeminiError(f"The model returned no text ({reason}).")
    return answer


def ask_gemini(
    client: "genai.Client", model: str, wav_bytes: bytes, jpeg_bytes: bytes | None = None
) -> str:
    """
    Send a spoken question (WAV) and an optional photo (JPEG) to Gemini in one
    request and return the text answer. Raises GeminiError on any failure.
    """
    contents: list = []
    if jpeg_bytes is not None:
        contents.append(types.Part.from_bytes(data=jpeg_bytes, mime_type="image/jpeg"))
    contents.append(types.Part.from_bytes(data=wav_bytes, mime_type="audio/wav"))
    contents.append(PROMPT_WITH_IMAGE if jpeg_bytes is not None else PROMPT_AUDIO_ONLY)
    return generate_text(client, model, contents)


def describe_image(client: "genai.Client", model: str, jpeg_bytes: bytes) -> str:
    """Ask Gemini to briefly describe a photo (JPEG). Raises GeminiError on any failure."""
    image = types.Part.from_bytes(data=jpeg_bytes, mime_type="image/jpeg")
    return generate_text(client, model, [image, PROMPT_DESCRIBE])


def text_to_speech(client: "genai.Client", model: str, text: str) -> bytes:
    """
    Turn text into speech with a Gemini TTS model. Returns headerless 16-bit
    little-endian mono PCM at TTS_SAMPLE_RATE. Raises GeminiError on any failure.
    """
    try:
        interaction = client.interactions.create(
            model=model,
            input=text,
            response_format={
                "type": "audio",
                "mime_type": "audio/l16",
                "sample_rate": TTS_SAMPLE_RATE,
            },
            generation_config={"speech_config": [{"voice": TTS_VOICE}]},
        )
    except Exception as e:
        # client.interactions raises its own error classes, not errors.APIError.
        # It also reads make_client()'s attempts=1 as "one retry", so the SDK
        # retries a failed TTS call (HTTP 408/409/429/5xx or network) once.
        code = getattr(e, "status_code", None)
        reason = f"HTTP {code}" if code else type(e).__name__
        raise GeminiError(
            f"Text-to-speech failed ({reason}): {e}", quota_exceeded=code == 429
        ) from e

    audio = interaction.output_audio
    if audio is None or not audio.data:
        raise GeminiError(f"The TTS model returned no audio (status: {interaction.status}).")
    if audio.sample_rate not in (None, TTS_SAMPLE_RATE):
        raise GeminiError(
            f"TTS audio is {audio.sample_rate} Hz; the glasses expect {TTS_SAMPLE_RATE} Hz."
        )
    return base64.b64decode(audio.data)


# ---------------------------------------------------------------------------
# Standalone test
# ---------------------------------------------------------------------------
def load_settings() -> tuple[str, str]:
    """Read GEMINI_API_KEY and GEMINI_MODEL from .env (or the environment)."""
    if not ENV_FILE.exists():
        fail(
            f"No .env file found at {ENV_FILE}\n"
            "Copy .env.example to .env and put your Gemini API key in it."
        )
    load_dotenv(ENV_FILE)

    api_key = os.getenv("GEMINI_API_KEY", "").strip()
    model = os.getenv("GEMINI_MODEL", "").strip()

    if not api_key or api_key == "your-api-key-here":
        fail(
            f"GEMINI_API_KEY is missing or still the placeholder in {ENV_FILE}\n"
            "Get a free key at https://aistudio.google.com/apikey and paste it in."
        )
    if not model:
        fail(
            f"GEMINI_MODEL is missing in {ENV_FILE}\n"
            "Set it to a model name, e.g. GEMINI_MODEL=gemini-3.5-flash-lite"
        )
    return api_key, model


def newest_first(pattern: str) -> list[Path]:
    """Files in captures/ matching pattern, newest first."""
    return sorted(CAPTURES_DIR.glob(pattern), key=lambda p: p.stat().st_mtime, reverse=True)


def photo_for(audio: Path) -> Path | None:
    """
    The photo from the same button press as this recording: the newest one
    saved up to PAIR_WINDOW_SECONDS before it. None if there is none.
    """
    audio_time = audio.stat().st_mtime
    for photo in newest_first("photo_*.jpg"):
        if 0 <= audio_time - photo.stat().st_mtime <= PAIR_WINDOW_SECONDS:
            return photo
    return None


def latest_capture() -> tuple[Path, Path]:
    """
    Return (photo, audio) from the newest button press in captures/ that had a
    spoken question. Raises ValueError if there is no such pair.
    """
    if not CAPTURES_DIR.is_dir():
        raise ValueError(
            f"No captures folder yet ({CAPTURES_DIR}).\n"
            "Run receiver.py, then hold the glasses' button and speak."
        )

    recordings = newest_first("audio_*.wav")
    if not recordings:
        raise ValueError(
            f"No recordings in {CAPTURES_DIR} yet.\n"
            "Hold the glasses' button and speak (a short tap saves only a photo)."
        )
    audio = recordings[0]

    # A photo newer than the audio came from a later short tap, which has no question.
    later_taps = [p for p in newest_first("photo_*.jpg") if p.stat().st_mtime > audio.stat().st_mtime]
    if later_taps:
        print(f"Note: {later_taps[0].name} was a short tap (photo only); "
              "using the newest press that had a question.")

    photo = photo_for(audio)
    if photo is None:
        raise ValueError(
            f"{audio.name} has no photo saved within {PAIR_WINDOW_SECONDS} s before it.\n"
            "Was the camera working? Check the glasses' serial monitor."
        )
    return photo, audio


def main() -> None:
    # Check the files first, so a bad file never costs an API request.
    try:
        if "--test" in sys.argv[1:]:
            image_file, audio_file = IMAGE_FILE, AUDIO_FILE
            image_bytes = validate_image(image_file)
            audio_bytes = validate_audio(audio_file)
        else:
            image_file, audio_file = latest_capture()
            image_bytes = validate_image(image_file)
            audio_bytes = validate_audio(
                audio_file, CAPTURE_AUDIO_MIN_SECONDS, CAPTURE_AUDIO_MAX_SECONDS
            )
    except ValueError as e:
        fail(str(e))
    seconds = (len(audio_bytes) - 44) / (AUDIO_RATE * 2)  # minus the 44-byte WAV header
    print(f"Image: {image_file.name}  OK ({len(image_bytes):,} bytes, {IMAGE_WIDTH}x{IMAGE_HEIGHT})")
    print(f"Audio: {audio_file.name}  OK ({seconds:.1f} s, 16 kHz 16-bit mono)")

    api_key, model = load_settings()
    client = make_client(api_key)

    print(f"\nSending to {model} ...")
    start = time.perf_counter()
    try:
        answer = ask_gemini(client, model, audio_bytes, image_bytes)
    except GeminiError as e:
        fail(f"{e}\n(Request took {time.perf_counter() - start:.2f} s.)")
    elapsed = time.perf_counter() - start

    print("\n--- Gemini response ---")
    print(answer)
    print("-----------------------")
    print(f"Request took {elapsed:.2f} s")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nCancelled.")
        sys.exit(130)
