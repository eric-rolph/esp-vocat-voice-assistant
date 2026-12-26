# AI Agent Development Guide — ESP-VoCat Voice Assistant

Read this before modifying the repository.

## Project Overview

Direct ESP32-S3 voice assistant for Espressif's **ESP-VoCat v1.2** (EchoEar) that connects directly to OpenAI's Realtime API over TLS WebSocket (`wss://api.openai.com/v1/realtime`) with no proxy server.

- **Active firmware:** `firmware/echoear_brookesia/` (the only active target).
- **Legacy directories (kept intact, do not modify unless asked):**
  - `firmware/echoear_pio/` — experimental PlatformIO/Arduino client (requires relay proxy)
  - `firmware/echoear_proxy/` — legacy ESP-IDF client (requires relay proxy)
  - `firmware/src/` — early M5Stack Atom Echo push-to-talk prototype
  - `server-micropython/` — placeholder relay server (`app.py` is empty)
- **Repository:** `https://github.com/eric-rolph/esp-vocat-voice-assistant.git`

## Hardware (ESP-VoCat v1.2 / EchoEar)

- **Module:** `ESP32-S3-WROOM-1-N16R16VA` (dual-core 240 MHz, Wi-Fi + BLE)
- **Memory:** **16 MB Flash** + **16 MB Octal PSRAM** (large audio rings and WS/JSON buffers live in PSRAM)
- **USB:** Native USB-Serial/JTAG (typically `COM4` on Windows; VID:PID `303A:1001`)
- **Display & Touch:** 1.85-inch round 360×360 ST77916 QSPI LCD + CST816S capacitive touch
- **Audio:**
  - `ES8311` DAC + 3 W speaker (`PA` GPIO 15, `6.0 dB` amp gain)
  - `ES7210` ADC with two microphones + speaker loopback reference (`RMNN` layout)
- **IMU:** `BMI270` motion sensor (`motion/bmi270_setup.h`)
- **Wake Word:** ESP-SR MultiNet7 English (`mn7_en`, `"Hey Mango"` / `"Hi Mango"`, `3500K` `model` partition)

## Architecture

### Framework: ESP-Brookesia (`1d1a735`)
The build expects `esp-brookesia` checked out next to this repository (`../esp-brookesia` relative to the repo root) at commit `1d1a735`.

`RealTimeAgent` extends `esp_brookesia::agent::Base` (`on_activate`, `on_startup`, `on_shutdown`, `on_sleep`, `on_wakeup`, `on_encoder_data_ready`) and registers via `BROOKESIA_PLUGIN_REGISTER_SINGLETON`.

### Audio Pipeline & Full-Duplex Barge-In
```
Mics + Ref (RMNN) → ES7210 (12 dB gain) → AFE (FD AEC, High Perf, AGGR NLP, VAD_MODE_4)
  → VoiceInput (8× post-AEC boost) → IdleSleepTimer → BargeInGate (HPF, echo floor, pre-roll)
  → ByteRing (PSRAM) → SendVoice task → Base64 + JSON → WebSocket (TLS) → OpenAI

OpenAI → WebSocket → WsTextFrameAccumulator → sound_message::decode (PSRAM)
  → SpeechBuffer (40 s, PSRAM) → PlaySpeech task → VoicePitch (120% default)
  → FacePlayer::voice() (full lip-sync) → BargeInGate::limit_playback_for_aec()
  → ES8311 / Speaker (feeder task pinned to Core 0)
```

Key modules under `firmware/echoear_brookesia/main/modules/`:

| File | Responsibility |
| --- | --- |
| `agent_realtime.cpp` / `.hpp` | Direct OpenAI Realtime WebSocket, audio tasks (`PlaySpeech`, `SendVoice`), `IdleSleepTimer` wiring, fatal error shutdown, `conversation.item.truncate`, `show_feeling` tool handling |
| `realtime_protocol_utils.hpp` | Pure C++ helpers (host-tested): `WsTextFrameAccumulator`, `PlaybackWatchdog`, `ResponseStreamTracker`, `SpeechReminder`, `IdleSleepTimer`, error classification, AEC/barge-in gating |
| `wake_word.hpp` / `.cpp` | Offline `"Hey Mango"` / `"Hi Mango"` / `"Okay Mango"` / `"Wake up Mango"` wake-word engine on ESP-SR MultiNet7 English (`mn7_en`), with host-tested `WakeChunkBuffer` |
| `device_tools.hpp` | Pure C++ helpers (host-tested): percentage clamping, idle sleep & voice pitch clamping, timezone parsing, fur coat parsing (`apricot`/`midnight`/`blossom`/`snow`/`mint`/`rainbow`), 14 custom hero costume colors (`auto`, `red`..`black`, `rainbow`), duration formatting, `CountdownTimerQueue` (up to 4 timers), expanded `MemoryStore` (up to 64 facts in `/storage` FATFS), `CustomToolStore` (up to 12 user-defined macros/counters in `/storage` FATFS), and `Stopwatch` (up to 8 laps) |
| `sound_chime.hpp` | Pure C++ procedural 24 kHz chimes (`wake_chime`, `timer_chime`, `confirm_chime`, `pet_chime`, `cancel_chime`, `hero_chime`) pitch- and tempo-compensated for `VoicePitch`, played with zero buffering delay via `SpeechBuffer::push_immediate()` |
| `echo_canceller.cpp` | Full-duplex AFE setup (`AFE_TYPE_FD`, `AEC_MODE_FD_HIGH_PERF`, `AEC_NLP_LEVEL_AGGR`, `VAD_MODE_2`, `vad_min_speech_ms = 96`, `se/ns/agc = false`) |
| `barge_in_gate.hpp` | Pure C++ playback barge-in gate (120 Hz HPF + core-voice LF ratio, 480 ms tail, `live_v2` dual-regime Verify-Before-Send Duck-Gate: `confirm_frames_loud=3` when speaker > 1200 RMS, `quiet_barge_in_rms=480` in pauses, `hold_audio_until_cancel`, 720 ms pre-roll, 650 ms hard start hold, 900 ms / 1.90× soft start hold, 260 ms DMA drain settle, 550 ms post-unduck cooldown, live post-duck Stage-2 cancel, 1-frame dip grace, 3-frame fast un-duck) + fused `limit_duck_and_rms()` (`scale = 0.55`, `knee = 12000`, `ceiling = 16000`) |
| `voice_input.hpp` / `voice_pitch.hpp` | Post-AEC gain boost (`8×`) and pitch shifter (default `120%` with speech-rate compensation) |
| `speech_buffer.hpp` / `byte_ring.hpp` / `sound_message.hpp` | PSRAM ring buffers and fast Base64/JSON audio-delta reader |
| `face/` (`face.c`, `face.h`, `face_mind.hpp`, `face_player.cpp/.hpp`, `voice_mouth.hpp`) | Procedural kitten face renderer (21 expressions, lip-sync, touch/motion reactions) split across `FaceDraw` (Core 0), `FaceHelp` (Core 1), and `FaceSend` (Core 1) |
| `motion/` (`motion_sense.hpp`, `motion_sensor.cpp/.hpp`, `bmi270_setup.h`) | BMI270 gesture detection (pickup, putdown, rock, shake, spin, upside down, knock, fall) |
| `general_services.cpp` | Service initialization and audio decoder feeder task pinned to Core 0 |
| `ai_agents.cpp` / `display/display.cpp` | Agent/emote glue, touch gestures (center resets idle timer and interacts with face; edge swipe opens settings) |

### Auto-Sleep, Nightlight Dimming & `"Hey Mango"` Wake
- `esp-brookesia`'s built-in WakeNet hook is disabled so its 10 s `afe_wakeup_end_task_` never conflicts with `IdleSleepTimer`.
- `IdleSleepTimer` in `RealTimeAgent` arms in `on_startup()` and `on_wakeup()`, resets on speech, assistant audio, touches, and deliberate handling movements, and triggers `GeneralAction::Sleep` after `CONFIG_EXAMPLE_AGENTS_REALTIME_IDLE_SLEEP_SECONDS` (default `90 s`; `0` disables).
- While asleep, `on_encoder_data_ready()` and `encode_and_send_audio()` stop sending microphone audio to OpenAI, queued frames are cleared, the screen dims to `15%` like a nightlight (restoring the previous brightness on wake, and recovering `<= 20%` brightness on boot), and `SendVoice` feeds raw 16 kHz PCM into `WakeWord` (`mn7_en`, `"HEY MANGO"` / `"HI MANGO"`).
- Say `"Hey Mango"`, tap the screen (suppressed from emitting a stray poke note), or let a countdown timer expire to wake it back up.
- The Settings screen hides the Factory Reset button (`ScreenSettings::init_reset()`) so Wi-Fi credentials cannot be wiped accidentally.

### Voice Device Tools, Chimes, Persistence & Tactile UX
- `ASSISTANT_TOOLS` registers 18 tools in `session.update` (`silence_duration_ms = 850`, `server_vad.threshold = 0.65`): `show_feeling`, `set_volume`, `set_brightness`, `set_coat` (incl. `rainbow`), `set_costume` (action + 14 spectrum colors), `set_timer`, `cancel_timer`, `go_to_sleep`, `get_device_status`, `get_current_time`, `set_timezone`, `set_sleep_timeout`, `set_voice_pitch`, `remember_fact` (64 facts in lazy-mounted `/storage` FATFS), `forget_fact`, `list_memories`, `stopwatch`, and `custom_tool` (`create`/`run`/`list`/`delete`, up to 12 user-defined macros/counters in `/storage/tools.txt`).
- Fur coat (`apricot`/`midnight`/`blossom`/`snow`/`mint`/`rainbow`), hero costume (`casual` / `solar hero` / `cyber hero` / `ribbon hero` / `frost hero` / `emerald hero` / `prism hero`), custom costume color (`cost_col` in `"mango"`), timezone (re-applied lazily in `format_current_time()` if `SvcSNTP` resets `TZ`), idle sleep timeout, and voice pitch (`100–140%`) persist in NVS `"mango"`; expanded memories (`64` facts) and custom user tools (`12` macros) persist on the `500 KB` FATFS `storage` partition (lazy mount/unmount -> `0 B` runtime SRAM overhead, with NVS fallback).
- Only swiping **down from the top edge** opens Settings; swiping **up from the bottom edge** cycles the hero costume & coat (including Rainbow); swiping **left/right** (center or side edge) steps custom hero costume colors across the full spectrum.
- Smart dual-regime barge-in uses `confirm_frames_loud = 3` (`180 ms`) during active loud playback, `quiet_barge_in_rms = 480` (`120 ms`) during pauses, core-voice LF ratio (`>= 0.20`), and a gentle `-12 dB` (`0.25F`) probe-duck (no false listening-ring flash, smooth `~215 ms` ramp-up) while **holding mic audio in a 720 ms pre-roll** until live post-duck Stage-2 confirms speech. Intentional touch interruption while talking requires a **double-tap** or **`>= 400 ms` hold** so accidental brushes never cut Mango off.
- Multi-hour hardening clears `pending_tool_outputs_` on non-completed/interrupted turns, wraps `face.c` animation clock `S.t` every 12 h, and guards against severe SRAM fragmentation after repeated WS errors.
- Countdown timers run via `esp_timer`, draw an analytical glowing rim arc via `face_timer()` (pulsing coral in the last 10 s), play `sound_chime::timer_chime()` on expiry, and post expiry announcements to `get_task_scheduler()`, waking the assistant from sleep if needed.
- Chimes skip `FacePlayer::voice()` via `chime_bytes_remaining_` so they never flap the mouth. A rotating cyan rim arc (`face_status(1)`) shows while connecting.
- Waking plays `sound_chime::wake_chime()` and shows an excited greeting (`WAKE_GREET_MS = 1200`). Pick-up/shake wakes from sleep; gentle rocking for 13 s puts it to sleep. While asleep, `FacePlayer` paces rendering at ~10–13 fps so Core 1 stays open for `mn7_en`.
- `WifiProvisioning` retries saved STA connection 3× before falling back to SoftAP provisioning.
- Settings brightness/volume `+`/`-` buttons step by `5%` per tap.
- Screen petting (with soft `pet_chime()`) and poking send rate-limited `[square bracket]` context notes while awake (never while sleeping or speaking).

### Audio Format & OpenAI Realtime Protocol
- **Format:** 24 kHz, 16-bit signed mono PCM, Base64-encoded in 60 ms frames (`input_audio_buffer.append`).
- **Endpoint:** `wss://api.openai.com/v1/realtime?model=MODEL` with `Authorization: Bearer <KEY>`. Do **not** send the deprecated `OpenAI-Beta: realtime=v1` header.
- **Key events:** `session.update`, `session.created`/`session.updated`, `response.output_audio.delta`/`.done`, `response.output_item.done`, `response.done`, `input_audio_buffer.speech_started`/`.speech_stopped`, `conversation.item.truncate`, `error`.
- **TLS:** Certificate verification uses `esp_crt_bundle_attach` (requires SNTP time sync). Never enable `CONFIG_ESP_TLS_INSECURE` or `CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY`.

## Configuration (Kconfig)

| Kconfig Key | Default | Notes |
| --- | --- | --- |
| `EXAMPLE_AGENTS_ENABLE_REALTIME` | `y` | Direct OpenAI Realtime agent |
| `EXAMPLE_AGENTS_REALTIME_API_KEY` | `""` | Saved only in gitignored `sdkconfig`; never commit |
| `EXAMPLE_AGENTS_REALTIME_MODEL` | `gpt-realtime-1.5` | Update old `sdkconfig` files off retired `gpt-4o-realtime-preview` |
| `EXAMPLE_AGENTS_REALTIME_VOICE` | `marin` (or `alloy`) | `marin` suits the kitten voice |
| `EXAMPLE_AGENTS_REALTIME_SYSTEM_PROMPT` | concise IoT prompt | Extended at runtime with face/kitten instructions |
| `EXAMPLE_KITTEN_VOICE` / `_PITCH` | `y` / `120` | Range `100`–`140%` |
| `EXAMPLE_AGENTS_REALTIME_ENABLE_BARGE_IN` | `y` | Keeps mic gated/active during playback when HW AEC is present |
| `EXAMPLE_AGENTS_REALTIME_IDLE_SLEEP_SECONDS` | `90` | Range `0`–`3600`; `0` disables auto-sleep from boot |
| `EXAMPLE_LIVE_FACE` / `_MOTION` / `_COAT` | `y` / `y` / `0` | Apricot (`0`), Midnight (`1`), Blossom (`2`), Snow (`3`), Mint (`4`), Rainbow (`5`) |
| `EXAMPLE_AGENTS_ENABLE_XIAOZHI` | `n` | Must remain disabled (`CONFIG_BROOKESIA_AGENT_XIAOZHI_ENABLE_AUTO_REGISTER=n`) |

## Build, Flash & Host Tests

### ESP-IDF v5.5 Build & Flash
```powershell
# Export ESP-IDF v5.5 first, then:
cd firmware\echoear_brookesia
idf.py gen-bmgr-config -b esp_vocat_board_v1_2   # once per clone before sdkconfig exists
idf.py build                                     # or .\build.ps1

# Fast app-only flash (adjust COM port as needed; factory partition starts at 0x380000 with 3500K model partition):
python -m esptool --chip esp32s3 -p COM4 -b 460800 --before default_reset --after hard_reset write_flash --flash_mode dio --flash_size 16MB --flash_freq 80m 0x380000 build\example_agent_chatbot.bin

# Full flash:
idf.py -p COM4 flash

# Serial monitor (non-TTY safe):
python -m serial.tools.miniterm COM4 115200 --raw
```

`sdkconfig`, `build/`, and `managed_components/` are gitignored. Never commit API keys or Wi-Fi credentials.

### Host Unit Tests & CI
`.github/workflows/ci.yml` compiles and runs pure C/C++ unit tests under **ASan + UBSan** plus Python syntax, JSON, TLS-defaults, and secret checks:
- `tests/test_base64.cpp`
- `tests/test_realtime_protocol.cpp` (includes `IdleSleepTimer`, `PlaybackWatchdog`, `WsTextFrameAccumulator`, `SpeechReminder`, fatal-error & barge-in gating)
- `tests/test_device_tools.cpp` (volume/brightness clamping, coat parsing, duration formatting, `CountdownTimerQueue`)
- `tests/test_voice_pitch.cpp`
- `tests/test_sound_message.cpp`
- `tests/test_voice_input.cpp`
- `tests/test_barge_in_gate.cpp` (includes `limit_playback_for_aec()`)
- `tests/test_speech_buffer.cpp`
- `tests/test_motion.cpp`
- `tests/test_face.cpp` (compiled against `face.c` with `gcc -std=gnu11`)

## Current Verified Status
- **Live face speed:** ~`23–25 fps` at rest (`36–39 ms/frame`), `14–15 fps` on full talking turns.
- **Full-duplex audio:** Soft playback limiter (`-5.2 dB`, soft knee `12000`, ceiling `16000`) keeps the 3 W speaker linear at volume `98/100` (cutting measured playback echo by ~83–86% avg); `BargeInGate` rejects knocks, thumps, clicks, and echo while allowing sustained human barge-in.
- **Auto-sleep & `"Hey Mango"` wake:** `IdleSleepTimer` sleeps after idle silence from boot (stopping uplink mic streaming) and offline MultiNet7 English (`mn7_en`) wakes on `"Hey Mango"` / `"Hi Mango"`.
- **Reconnect hardening:** On WebSocket disconnect/close, `RealTimeAgent` clears `is_user_speaking_`, sets `playback_cancelled_`, resets `SpeechReminder`, clears buffered `heard_` mic frames, and guards `reset_speaking_state()` so a disconnect while asleep never re-enables listening.
- **Known caveat — internal SRAM headroom:** Steady-state connected free internal SRAM is ~`24–26 KB` (~8–9%) at idle and dips to ~`20.8 KB` (~7%, ~`9.2 KB` largest contiguous block) during TLS bursts (with `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=0`, AEC3, TLS, MultiNet7 EN (`~6.2 KB` internal + `~3.2 MB` PSRAM), and 3×5.7 KB SPI DMA face buffers). Profiler thresholds in `main.cpp` are set to `5%` / `8 KB` to avoid false-alarm log spam while still catching real memory pressure.
