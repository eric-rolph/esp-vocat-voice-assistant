#!/usr/bin/env python3
"""Multi-backend SOTA expressive voice renderer & Spacebar Live YouTube Cue Director for EchoEar.

Backends:
  - openai      : gpt-4o-mini-tts (director-style `instructions`, commercial-ready)
  - elevenlabs  : eleven_v3 / eleven_multilingual_v2 (inline emotion tags, commercial-ready)
  - gemini      : gemini-2.5-flash-preview-tts / gemini-2.5-pro-preview-tts (commercial-ready)
  - fish_local  : local Fish Audio S2 Pro HTTP server (http://127.0.0.1:8080/v1/tts, research license)
  - fish_cloud  : Fish Audio commercial API (https://api.fish.audio/v1/tts)

Never prints or logs API keys. Always reads secrets from environment variables or optional
--sdkconfig-key (parsed strictly in-memory)."""
from __future__ import annotations

import argparse
import io
import json
import os
import queue
import re
import sys
import threading
import time
import urllib.error
import urllib.request
import wave
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np

DEFAULT_SCRIPT = Path(__file__).with_name("marketing_script.json")
TARGET_SR = 48000


def load_key_from_sdkconfig(path: str) -> str:
    txt = Path(path).read_text(encoding="utf-8", errors="ignore")
    m = re.search(r'^\s*CONFIG_EXAMPLE_AGENTS_REALTIME_API_KEY\s*=\s*"([^"]+)"\s*$', txt, re.M)
    if not m:
        raise SystemExit(f"Key setting not found in {path}")
    return m.group(1).strip()


def wav_bytes_to_mono48k(raw: bytes, fallback_sr: int = 24000) -> np.ndarray:
    """Decode WAV/PCM bytes into float32 mono normalized audio at 48 kHz."""
    try:
        import soundfile as sf
        audio, sr = sf.read(io.BytesIO(raw), dtype="float32", always_2d=False)
    except Exception:
        with wave.open(io.BytesIO(raw), "rb") as wf:
            sr = wf.getframerate()
            ch = wf.getnchannels()
            sw = wf.getsampwidth()
            frames = wf.readframes(wf.getnframes())
        if sw != 2:
            raise ValueError(f"Unsupported WAV sample width: {sw}")
        arr = np.frombuffer(frames, dtype="<i2").astype(np.float32) / 32768.0
        audio = arr.reshape(-1, ch).mean(axis=1) if ch > 1 else arr
    if audio.ndim > 1:
        audio = audio.mean(axis=1)
    if sr != TARGET_SR and len(audio) > 0:
        n_out = int(round(len(audio) * (TARGET_SR / float(sr))))
        x_old = np.linspace(0.0, 1.0, len(audio), endpoint=False)
        x_new = np.linspace(0.0, 1.0, n_out, endpoint=False)
        audio = np.interp(x_new, x_old, audio).astype(np.float32)
    return np.clip(audio, -1.0, 1.0)


def save_wav48k(path: Path, audio: np.ndarray) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    audio = np.asarray(audio, dtype=np.float32)
    rms = float(np.sqrt(np.mean(audio * audio))) if len(audio) > 0 else 0.0
    max_abs = float(np.max(np.abs(audio))) if len(audio) > 0 else 0.0
    if rms > 1e-4 and max_abs > 1e-4:
        scale = min(0.16 / rms, 0.92 / max_abs)
        audio = audio * scale
    pcm = (np.clip(audio, -1.0, 1.0) * 32767.0).astype("<i2")
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(TARGET_SR)
        wf.writeframes(pcm.tobytes())


def load_wav48k(path: Path) -> np.ndarray:
    return wav_bytes_to_mono48k(path.read_bytes())


def synth_openai(beat: Dict, args: argparse.Namespace) -> np.ndarray:
    from openai import OpenAI
    api_key = os.environ.get("OPENAI_API_KEY", "").strip()
    if not api_key and args.sdkconfig_key:
        api_key = load_key_from_sdkconfig(args.sdkconfig_key)
    if not api_key:
        raise SystemExit("Set OPENAI_API_KEY or pass --sdkconfig-key <path>.")
    client = OpenAI(api_key=api_key)
    resp = client.audio.speech.create(
        model=args.model or "gpt-4o-mini-tts",
        voice=args.voice or "coral",
        input=beat["text"],
        instructions=beat.get("emotion_instruction", "Natural, warm, expressive YouTube creator voice."),
        response_format="wav",
    )
    return wav_bytes_to_mono48k(resp.read())


def synth_elevenlabs(beat: Dict, args: argparse.Namespace) -> np.ndarray:
    api_key = os.environ.get("ELEVENLABS_API_KEY", "").strip()
    if not api_key:
        raise SystemExit("Set ELEVENLABS_API_KEY in your environment.")
    voice_id = args.voice_id or args.voice
    if not voice_id:
        raise SystemExit("Pass --voice-id <elevenlabs_voice_id>.")
    url = f"https://api.elevenlabs.io/v1/text-to-speech/{voice_id}?output_format=pcm_24000"
    payload = {
        "text": beat.get("eleven_text") or beat["text"],
        "model_id": args.model or "eleven_v3",
        "voice_settings": {"stability": 0.45, "similarity_boost": 0.80, "style": 0.55, "use_speaker_boost": True},
    }
    req = urllib.request.Request(
        url,
        data=json.dumps(payload).encode("utf-8"),
        headers={"xi-api-key": api_key, "Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=60) as r:
        pcm = r.read()
    arr = np.frombuffer(pcm, dtype="<i2").astype(np.float32) / 32768.0
    n_out = int(round(len(arr) * (TARGET_SR / 24000.0)))
    audio = np.interp(np.linspace(0, 1, n_out, endpoint=False), np.linspace(0, 1, len(arr), endpoint=False), arr)
    return np.clip(audio.astype(np.float32), -1.0, 1.0)


def synth_gemini(beat: Dict, args: argparse.Namespace) -> np.ndarray:
    from google import genai
    from google.genai import types
    api_key = os.environ.get("GEMINI_API_KEY", "").strip()
    if not api_key:
        raise SystemExit("Set GEMINI_API_KEY in your environment.")
    client = genai.Client(api_key=api_key)
    prompt = f"Director note: {beat.get('emotion_instruction', 'Warm expressive voice.')}\nSay aloud: {beat['text']}"
    resp = client.models.generate_content(
        model=args.model or "gemini-2.5-flash-preview-tts",
        contents=prompt,
        config=types.GenerateContentConfig(
            response_modalities=["AUDIO"],
            speech_config=types.SpeechConfig(
                voice_config=types.VoiceConfig(
                    prebuilt_voice_config=types.PrebuiltVoiceConfig(voice_name=args.voice or "Kore")
                )
            ),
        ),
    )
    part = resp.candidates[0].content.parts[0].inline_data
    raw = part.data
    if raw[:4] == b"RIFF":
        return wav_bytes_to_mono48k(raw)
    arr = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0
    n_out = int(round(len(arr) * (TARGET_SR / 24000.0)))
    audio = np.interp(np.linspace(0, 1, n_out, endpoint=False), np.linspace(0, 1, len(arr), endpoint=False), arr)
    return np.clip(audio.astype(np.float32), -1.0, 1.0)


def _synth_fish_http(beat: Dict, url: str, api_key: str, args: argparse.Namespace) -> np.ndarray:
    body: Dict = {
        "text": beat.get("fish_text") or beat["text"],
        "format": "wav",
        "normalize": True,
        "latency": "normal",
    }
    if args.voice_id:
        body["reference_id"] = args.voice_id
    if args.ref_audio:
        import base64
        body["references"] = [{
            "audio": base64.b64encode(Path(args.ref_audio).read_bytes()).decode("ascii"),
            "text": args.ref_text or "",
        }]
    headers = {"Content-Type": "application/json"}
    if api_key:
        headers["Authorization"] = f"Bearer {api_key}"
    if args.model:
        headers["model"] = args.model
    req = urllib.request.Request(url, data=json.dumps(body).encode("utf-8"), headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=180) as r:
        return wav_bytes_to_mono48k(r.read())


def synth_fish_local(beat: Dict, args: argparse.Namespace) -> np.ndarray:
    url = args.fish_url or "http://127.0.0.1:8080/v1/tts"
    return _synth_fish_http(beat, url, "", args)


def synth_fish_cloud(beat: Dict, args: argparse.Namespace) -> np.ndarray:
    api_key = os.environ.get("FISH_API_KEY", "").strip()
    if not api_key:
        raise SystemExit("Set FISH_API_KEY in your environment.")
    return _synth_fish_http(beat, "https://api.fish.audio/v1/tts", api_key, args)


BACKENDS = {
    "openai": synth_openai,
    "elevenlabs": synth_elevenlabs,
    "gemini": synth_gemini,
    "fish_local": synth_fish_local,
    "fish_cloud": synth_fish_cloud,
}


def find_audio_device(query: str, is_input: bool) -> int:
    import sounddevice as sd
    devs = sd.query_devices()
    q = query.lower()
    # Prefer WASAPI on Windows for clean low-latency 48 kHz matching.
    wasapi = [
        i for i, d in enumerate(devs)
        if q in d["name"].lower()
        and (d["max_input_channels"] > 0 if is_input else d["max_output_channels"] > 0)
        and "WASAPI" in sd.query_hostapis(d["hostapi"])["name"]
    ]
    if wasapi:
        return wasapi[0]
    fallback = [
        i for i, d in enumerate(devs)
        if q in d["name"].lower()
        and (d["max_input_channels"] > 0 if is_input else d["max_output_channels"] > 0)
    ]
    if not fallback:
        raise SystemExit(f"Audio device matching '{query}' ({'in' if is_input else 'out'}) not found.")
    return fallback[0]


def play_mono48k(dev: int, audio: np.ndarray, gain: float = 0.85) -> None:
    import sounddevice as sd
    data = np.clip(audio * gain, -0.98, 0.98).astype(np.float32)
    sd.play(data, TARGET_SR, device=dev, blocking=True)


def parse_only(spec: Optional[str]) -> Optional[set]:
    if not spec:
        return None
    return {int(x.strip()) for x in spec.split(",") if x.strip()}


def render_takes(beats: List[Dict], args: argparse.Namespace) -> Path:
    voice_tag = (args.voice or args.voice_id or "default").replace("/", "_")
    take_dir = Path(args.out_dir) / f"{args.backend}_{voice_tag}"
    only = parse_only(args.only)
    fn = BACKENDS[args.backend]
    for beat in beats:
        if only and beat["id"] not in only:
            continue
        out_path = take_dir / f"beat_{beat['id']:02d}.wav"
        print(f"[render] {args.backend}/{voice_tag} beat {beat['id']}: {beat['title']} -> {out_path.name}", flush=True)
        audio = fn(beat, args)
        save_wav48k(out_path, audio)
        print(f"         saved {len(audio) / TARGET_SR:.2f}s (48 kHz mono)", flush=True)
    return take_dir


def audition_takes(beats: List[Dict], take_dir: Path, args: argparse.Namespace) -> None:
    out_dev = find_audio_device(args.out_device, is_input=False)
    only = parse_only(args.only)
    for beat in beats:
        if only and beat["id"] not in only:
            continue
        p = take_dir / f"beat_{beat['id']:02d}.wav"
        if not p.exists():
            continue
        print(f"\n[audition] Beat {beat['id']}: {beat['title']}\n           \"{beat['text']}\"", flush=True)
        play_mono48k(out_dev, load_wav48k(p), gain=args.gain)
        time.sleep(0.7)


def live_director(beats: List[Dict], take_dir: Path, args: argparse.Namespace) -> None:
    import msvcrt
    import sounddevice as sd

    out_dev = find_audio_device(args.out_device, is_input=False)
    in_dev = find_audio_device(args.in_device, is_input=True)
    session_dir = Path(args.out_dir) / f"live_{time.strftime('%Y%m%d_%H%M%S')}"
    session_dir.mkdir(parents=True, exist_ok=True)
    rode_chunks: List[np.ndarray] = []
    markers: List[Tuple[float, int, str, str]] = []
    stop_evt = threading.Event()
    rec_q: "queue.Queue[np.ndarray]" = queue.Queue()

    def in_cb(indata, frames, time_info, status):
        rec_q.put(indata[:, 0].copy())

    def drain_rec():
        while not stop_evt.is_set() or not rec_q.empty():
            try:
                rode_chunks.append(rec_q.get(timeout=0.1))
            except queue.Empty:
                continue

    ser_stop = threading.Event()
    ser_thread = None
    if not args.no_serial:
        import serial

        def ser_loop():
            try:
                with serial.Serial(args.port, 115200, timeout=0.2) as sp, open(
                    session_dir / "echoear_serial.log", "w", encoding="utf-8"
                ) as lf:
                    while not ser_stop.is_set():
                        line = sp.readline().decode("utf-8", errors="ignore").strip()
                        if line:
                            lf.write(line + "\n")
                            lf.flush()
                            if any(k in line for k in ("Tool ", "Wake word", "Barge-in", "Sustained", "Face:")):
                                print(f"  [ECHOEAR] {line}", flush=True)
            except Exception as exc:
                print(f"  [serial] stopped: {exc}", flush=True)

        ser_thread = threading.Thread(target=ser_loop, daemon=True)
        ser_thread.start()

    stream = sd.InputStream(samplerate=TARGET_SR, channels=1, dtype="float32", device=in_dev, callback=in_cb)
    stream.start()
    drainer = threading.Thread(target=drain_rec, daemon=True)
    drainer.start()
    t0 = time.monotonic()
    idx = 0

    print("\n=== LIVE YOUTUBE CUE DIRECTOR ===", flush=True)
    print("Keys: [SPACE] Play next | [R] Replay | [S] Skip | [1-9] Jump | [Q] Quit & Save", flush=True)
    print(f"Takes: {take_dir} | Recording RODE -> {session_dir / 'session_rode_live.wav'}\n", flush=True)

    def show_prompt(i: int):
        b = beats[i]
        print(f"\nNEXT -> Beat {b['id']}: {b['title']}", flush=True)
        print(f"  Line   : \"{b['text']}\"", flush=True)
        print(f"  Camera : {b.get('camera_tip', '')}", flush=True)
        print(f"  Gesture: {b.get('gesture_tip', '')}", flush=True)

    show_prompt(idx)
    try:
        while True:
            ch = msvcrt.getwch()
            if ch in ("q", "Q"):
                break
            if ch in ("s", "S"):
                idx = min(len(beats) - 1, idx + 1)
                show_prompt(idx)
                continue
            if ch in "123456789":
                target = int(ch) - 1
                if 0 <= target < len(beats):
                    idx = target
                    show_prompt(idx)
                continue
            if ch in (" ", "r", "R"):
                play_idx = idx if ch == " " else max(0, idx - 1)
                b = beats[play_idx]
                wav_path = take_dir / f"beat_{b['id']:02d}.wav"
                if not wav_path.exists():
                    print(f"  [missing] {wav_path} — run --render first!", flush=True)
                    continue
                t_rel = time.monotonic() - t0
                markers.append((t_rel, b["id"], b["title"], wav_path.name))
                print(f"\n[PLAY @{t_rel:6.2f}s] Beat {b['id']}: \"{b['text']}\"", flush=True)
                play_mono48k(out_dev, load_wav48k(wav_path), gain=args.gain)
                if ch == " " and idx + 1 < len(beats):
                    idx += 1
                    show_prompt(idx)
    finally:
        stop_evt.set()
        ser_stop.set()
        stream.stop()
        stream.close()
        drainer.join(timeout=2.0)
        if ser_thread:
            ser_thread.join(timeout=1.0)

    if rode_chunks:
        full = np.concatenate(rode_chunks)
        save_wav48k(session_dir / "session_rode_live.wav", full)
    with open(session_dir / "edl_markers.txt", "w", encoding="utf-8") as mf:
        mf.write("# time_sec\tbeat_id\ttitle\twav_file\n")
        for t_rel, bid, title, wname in markers:
            mf.write(f"{t_rel:.3f}\t{bid}\t{title}\t{wname}\n")
    print(f"\n[saved] {session_dir / 'session_rode_live.wav'} & {session_dir / 'edl_markers.txt'}", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser(description="EchoEar YouTube Expressive Voice & Live Cue Director")
    ap.add_argument("--script", default=str(DEFAULT_SCRIPT))
    ap.add_argument("--backend", choices=sorted(BACKENDS.keys()), default="openai")
    ap.add_argument("--model", default="")
    ap.add_argument("--voice", default="")
    ap.add_argument("--voice-id", default="")
    ap.add_argument("--ref-audio", default="")
    ap.add_argument("--ref-text", default="")
    ap.add_argument("--fish-url", default="http://127.0.0.1:8080/v1/tts")
    ap.add_argument("--sdkconfig-key", default="", help="Optional path to sdkconfig (read in-memory only)")
    ap.add_argument("--out-dir", default="scratch/youtube_demo/takes")
    ap.add_argument("--take-dir", default="", help="Override take directory for --audition / --live")
    ap.add_argument("--only", default="", help="Comma-separated beat IDs (e.g. 1,4,5)")
    ap.add_argument("--out-device", default="ADAM Audio")
    ap.add_argument("--in-device", default="RØDE NT-USB")
    ap.add_argument("--gain", type=float, default=0.85)
    ap.add_argument("--port", default="COM4")
    ap.add_argument("--no-serial", action="store_true")
    ap.add_argument("--render", action="store_true")
    ap.add_argument("--audition", action="store_true")
    ap.add_argument("--live", action="store_true")
    args = ap.parse_args()

    data = json.loads(Path(args.script).read_text(encoding="utf-8"))
    beats = data["beats"]
    voice_tag = (args.voice or args.voice_id or "default").replace("/", "_")
    take_dir = Path(args.take_dir) if args.take_dir else Path(args.out_dir) / f"{args.backend}_{voice_tag}"

    if not (args.render or args.audition or args.live):
        ap.error("Specify at least one of --render, --audition, or --live.")
    if args.render:
        take_dir = render_takes(beats, args)
    if args.audition:
        audition_takes(beats, take_dir, args)
    if args.live:
        live_director(beats, take_dir, args)


if __name__ == "__main__":
    main()
