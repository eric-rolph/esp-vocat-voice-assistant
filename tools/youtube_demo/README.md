# EchoEar YouTube Expressive Voice & Live Cue Director

Pre-render studio-quality, emotionally acted questions with your choice of SOTA voice model, audition them on your **ADAM Audio** speakers, then film live with a Spacebar-driven Cue Director that records your **RØDE** microphone and writes exact edit markers (`edl_markers.txt`) for DaVinci Resolve / Premiere.

## Voice Backends & Licensing

| Backend | Model | Expression Control | Commercial YouTube OK? | Env Var |
| --- | --- | --- | --- | --- |
| `openai` | `gpt-4o-mini-tts` | Director `instructions` per beat (`coral`, `ballad`, `sage`, `ash`, `marin`) | Yes | `OPENAI_API_KEY` (or `--sdkconfig-key`) |
| `elevenlabs` | `eleven_v3` | Inline emotion tags (`[excited]`, `[chuckling]`, `[warm]`) | Yes (paid tier) | `ELEVENLABS_API_KEY` |
| `gemini` | `gemini-2.5-flash-preview-tts` | Director note + natural prosody (`Kore`, `Puck`, `Aoede`, `Charon`) | Yes | `GEMINI_API_KEY` |
| `fish_cloud` | Fish Audio API | Inline natural-language acting tags + voice cloning | Yes (paid tier) | `FISH_API_KEY` |
| `fish_local` | Fish Audio S2 Pro (local GPU) | Fine-grained inline tags (`[super happy]`, `[laugh]`, `[whisper]`) | **Check license:** Fish Audio S2 Pro weights carry the Fish Audio Research License | Local server on `127.0.0.1:8080` |

## Quick Commands

### 1. Pre-render expressive takes (`48 kHz` mono WAV)
```powershell
# OpenAI gpt-4o-mini-tts (director-style emotions)
C:\Python313\python.exe tools\youtube_demo\demo_director.py --backend openai --voice coral --render

# ElevenLabs v3 (inline acting tags)
$env:ELEVENLABS_API_KEY = "..."
C:\Python313\python.exe tools\youtube_demo\demo_director.py --backend elevenlabs --voice-id YOUR_VOICE_ID --render

# Gemini 2.5 TTS
$env:GEMINI_API_KEY = "..."
C:\Python313\python.exe tools\youtube_demo\demo_director.py --backend gemini --voice Kore --render

# Local Fish Audio S2 Pro (research/audition server)
C:\Python313\python.exe tools\youtube_demo\demo_director.py --backend fish_local --ref-audio my_ref.wav --ref-text "transcript" --render
```

### 2. Audition side-by-side
```powershell
C:\Python313\python.exe tools\youtube_demo\demo_director.py --backend openai --voice coral --audition
```

### 3. Film live (Spacebar Cue Director + RØDE capture + EDL markers)
```powershell
C:\Python313\python.exe tools\youtube_demo\demo_director.py --take-dir scratch\youtube_demo\takes\openai_coral --live
```
Add `--no-serial` when filming wirelessly without USB-C attached.

## Camera & Lighting Tips
- Say **"Turn on studio demo mode"** (`set_demo_mode(true)`) before rolling: sets backlight to camera-friendly **50%**, volume to **85%**, pauses auto-sleep, and flashes the **STUDIO** badge.
- Lock shutter to **1/50 s** (24 fps) or **1/60 s** (30 fps) to match EchoEar's `2000 Hz` PWM cleanly.
- Lock camera focus and exposure manually on the round bezel so rainbow halos don't cause exposure pumping.
- In your video editor, drop `session_rode_live.wav` on Track 2 for Mango's live voice/chimes and align the lossless host beat WAVs using `edl_markers.txt`.
