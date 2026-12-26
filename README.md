# ESP-VoCat Voice Assistant

[![CI](https://github.com/eric-rolph/esp-vocat-voice-assistant/actions/workflows/ci.yml/badge.svg)](https://github.com/eric-rolph/esp-vocat-voice-assistant/actions/workflows/ci.yml)
[![Platform: ESP32-S3](https://img.shields.io/badge/ESP32--S3-ESP--IDF%205.5-2dd4bf)](firmware/echoear_brookesia)
[![API: OpenAI Realtime](https://img.shields.io/badge/OpenAI-Realtime%20WSS%20(No%20Proxy)-38bdf8)](firmware/echoear_brookesia/main/modules/agent_realtime.cpp)
[![License: MIT](https://img.shields.io/badge/license-MIT-34d399)](LICENSE)

Firmware that turns Espressif's ESP-VoCat v1.2 board (also called Echo Ear) into a voice assistant. You talk to it, it answers through its own speaker, and the kitten on its round screen moves its mouth along with the voice.

![Eight faces: talking happily, listening, thinking, in love, excited, surprised, grumpy and asleep](docs/face.webp)

The board talks straight to OpenAI's Realtime API. You don't need a server or proxy, but you do need Wi-Fi and an OpenAI API key.

> [!IMPORTANT]
> **This is not an offline assistant.** It starts sending microphone audio to OpenAI as soon as it connects, without waiting for a wake word. After 90 seconds of silence it goes to sleep and stops sending until "Hey Mango" wakes it (or you tap the screen).
>
> **Your API key is stored on the board** as part of the firmware. Use a separate key that you can revoke, and don't share the board or its `build` files.

**Project status:** still being worked on. On a real ESP-VoCat v1.2, this version connects to OpenAI, holds a conversation, finishes its answers and stops when you interrupt it. Its connection did not drop in our tests, which lasted a few minutes each. The face draws about 25 to 27 frames a second at rest, 14 to 18 while it talks, and ~10–13 while asleep. Full-duplex echo cancellation (`AEC_NLP_LEVEL_AGGR`, `vad_min_speech_ms = 96`), the linear AEC-safe playback limiter (`scale = 0.55`), and the `-12 dB` **adaptive dual-regime Verify-Before-Send Duck-Gate** (ambient room-noise tracking + voice-selectable `normal` / `sensitive` / `strict` / `off` modes, `confirm_frames_loud = 3` during loud speech, `480 RMS` pause sensitivity, core-voice LF ratio, `720 ms` pre-roll hold, `650 ms` hard start hold, `260 ms` DMA drain settle, `550 ms` post-unduck cooldown, smooth `~215 ms` ramp-up, no false listening-ring flash), `server_vad` (`0.65` / `850 ms`), and double-tap or `400 ms` hold interrupt stop false cutouts while keeping speech barge-in crisp. The live face includes 6 fur coats (including animated **Rainbow** with smooth coat crossfades), original hero suits with 14 spectrum custom colors (voice or side-swipes with pentatonic musical notes and fading color-swatch rim halos), volume/brightness rim gauges, calm **breathing** (`4-4-6`) and warm **nightlight** ambient modes, an on-demand **curved cat collar & hanging engraved locket** (`on_demand` default — completely hidden awake *and* asleep until you ask for info, run a timer, or roll dice; optional `bedside` / `always` via `set_clock_mode`, bespoke per-coat strap craft including stitched leather, velvet+gold studs, pink ribbon bow, frosted silk, woven jade-gold, and rainbow ribbon, smooth Swiss-dial SDF numerals with crisp `°` degree ring, engraved weather/AQI/date/battery icons, live Open-Meteo temp/AQI/humidity via `get_weather` with no API key, `show_locket` for any short readout up to 8 chars, and orbiting bezel pearls), a comet-tipped **chronograph countdown ring** (`MM:SS` / `H:MM` / pulsing final-10s digits), **silky 35–55 FPS turbo 3D hardware-seeded polyhedral D&D dice showing ALL rolled dice up to 20 simultaneously** (`coin`, `d4`, `d6` with 3D-projected pips, `d8`, `d10`, twin `d100`/`d%`, `d12`, `d20` with Nat 20 starburst & Nat 1 effect, elastic collisions, kept-vs-dropped dimming, full `NdS+M` / `adv` / `dis` / `kh`/`kl`/`dh`/`dl` / `stat` engine, and randomized clatter chimes), 64 searchable persistent memories, and 12 rich custom user tools/macros stored in the `500 KB` FATFS `storage` partition with single-mount boot loading and internal-stack NVS/FAT safety.

## What you need

- **ESP-VoCat v1.2.** Everything is on the board, so there is nothing to wire
- A USB-C data cable
- 2.4 GHz Wi-Fi
- An OpenAI API key with Realtime API access
- **ESP-IDF v5.5,** Espressif's build tools

| On the board | Details |
| --- | --- |
| **Module** | ESP32-S3-WROOM-1-N16R16VA, with 16 MB flash and 16 MB octal PSRAM |
| **Microphones** | Two `LMA3729T381-OY3S`, for echo cancellation, wake word and sound direction |
| **Speaker** | 3 W, with a built-in Class-D I2S amplifier |
| **Display** | 1.85-inch round touchscreen, 360×360, ST77916 over QSPI |
| **Connections** | 2.4 GHz Wi-Fi 802.11 b/g/n, Bluetooth 5 LE, USB-C and a charger for a 3.7 V Li-ion battery |

Espressif's [ESP-VoCat v1.2 user guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp-vocat/user_guide_v1.2.html) has the schematics and GPIO pins.

## Build and flash

### 1. Get the code and Espressif's framework

The build looks for ESP-Brookesia in a folder right next to this one. Use commit `1d1a735`, the version this firmware was last built with. The latest version has moved parts that this firmware needs.

```bash
git clone https://github.com/espressif/esp-brookesia.git
git -C esp-brookesia checkout 1d1a735
git clone https://github.com/eric-rolph/esp-vocat-voice-assistant.git
cd esp-vocat-voice-assistant/firmware/echoear_brookesia
```

### 2. Open an ESP-IDF terminal

Run ESP-IDF's `export` script first, so that `idf.py` works.

### 3. Select the board

```bash
idf.py gen-bmgr-config -b esp_vocat_board_v1_2
```

Do this once, before you choose your settings. For a v1.0 board, use `esp_vocat_board_v1_0` instead.

### 4. Choose your settings

```bash
idf.py menuconfig
```

Open **Example Configuration**. Under **Enable OpenAI Realtime agent**, set:

| Setting | What to enter | Kconfig key |
| --- | --- | --- |
| **OpenAI API Key** | Your key. Required | `EXAMPLE_AGENTS_REALTIME_API_KEY` |
| **Realtime model** | Default `gpt-realtime-1.5` | `EXAMPLE_AGENTS_REALTIME_MODEL` |
| **Voice** | Default `marin`, or `alloy` without the kitten voice | `EXAMPLE_AGENTS_REALTIME_VOICE` |
| **Kitten voice** | On by default. See [The face and voice](#the-face-and-voice) | `EXAMPLE_KITTEN_VOICE` |
| **System prompt** | Default is a short prompt for a helpful, concise assistant | `EXAMPLE_AGENTS_REALTIME_SYSTEM_PROMPT` |
| **Allow mic streaming during playback** | On by default, so you can interrupt it. Turn it off if it interrupts itself | `EXAMPLE_AGENTS_REALTIME_ENABLE_BARGE_IN` |
| **Idle sleep timeout** | Default `90` seconds (`0` stays awake). Stops sending audio until "Hey Mango" wakes it | `EXAMPLE_AGENTS_REALTIME_IDLE_SLEEP_SECONDS` |

**If you already have an `sdkconfig` from an earlier build, change the model yourself.** That file keeps the old default, `gpt-4o-realtime-preview`, which OpenAI [shut down on 7 May 2026](https://developers.openai.com/api/docs/deprecations).

Then turn **off** the **Enable Xiaozhi agent** setting. It is on by default and competes for the connection.

These settings, including your key, are saved in `sdkconfig`. Git ignores that file. Never commit it.

### 5. Build and flash

Replace `COM4` with your own port.

```bash
idf.py build
idf.py -p COM4 flash
python -m serial.tools.miniterm COM4 115200 --raw
```

The last command shows the serial log. On Windows, you can run `.\build.ps1` instead of `idf.py build`.

### 6. Connect it to Wi-Fi

The first time it starts, the board opens its own Wi-Fi hotspot. The serial log shows the hotspot's name and password. Join it from your phone, then enter your home Wi-Fi details on the page it opens. The board remembers them.

## If something goes wrong

| What the serial log or build says | What to do |
| --- | --- |
| The build can't find a `brookesia_` component | Check that `esp-brookesia` is next to this repository and on commit `1d1a735` |
| `OpenAI API key is not configured!` | Set the key in `menuconfig`, then build and flash again |
| `The model ... does not exist or you do not have access to it` | Choose a current model that your OpenAI account can use. An older `sdkconfig` may still name the retired one |
| `Fatal non-retryable OpenAI error` | OpenAI rejected the key, model, access or quota. The assistant stops on purpose so it doesn't keep retrying |
| Many `Websocket client is not connected` lines | Check that the Xiaozhi agent is off |
| Certificate or TLS errors | The board needs the right time. Check that your network allows internet time (NTP) |

[AGENTS.md](AGENTS.md) has deeper debugging notes, written for AI coding assistants. Some of its paths and hardware details are from an earlier setup.

## The face and voice

The board draws the face live from shapes, so there are no video clips to store.

- **It talks.** Loud sounds open the mouth wide, "oo" makes it round and "ee" makes it wide. It closes between words.
- **It has feelings.** The assistant picks one of 21 for each answer, by calling a function named `show_feeling`.
- **It listens.** A smooth glowing ring around the rim moves with your voice (and a rotating cyan radar arc shows when it is connecting). Then it looks up and thinks until the answer starts.
- **It feels touch.** Stroke it (with a cozy procedural **purr**), **boop its nose** (playful sneeze + recoil), poke it, or **drag a finger across the face** to lead a glowing **red laser dot** Mango chases with dilated pupils. Tap the screen, pick it up, or gently shake it to wake it from sleep (with a soft rising chime and excited face), or rock it gently to put it back to sleep. If you leave it alone, it dims down like a nightlight and falls asleep (rendering slows to ~10–13 fps while asleep to leave CPU open for wake-word detection).
- **Fun Buddy & Utility Pack.** Toss animated treats (`give_treat`: `fish`, `cookie`, `berry` arcing into a double-crunch chomp), slip on vector accessories (`set_accessory`: `sunglasses`, gold reading `glasses`, striped `party` hat), run stunts (`fun_buddy`: `purr`, `laser`, `disco`, `focus` [glasses + breathing + timer], `sunbeams`, `rain`, `snow`, `sneeze`, `trick`), play **Bezel Simon Says** (`simon_game`: 4 glowing bezel quadrants, musical tones, persistent high score in NVS), or save your home city (`set_location`) for instant current weather, AQI, and **daily hi/lo forecast** (`get_weather` `kind="forecast"`) with matching rain/snow/sunbeams particles on the face.
- **It controls itself and remembers things by voice.** Ask it to change volume, screen brightness (with animated radial rim gauges), voice pitch (`100–140%`), fur colour (`apricot`, `midnight`, `blossom`, `snow`, `mint`, `rainbow`, with smooth `0.45 s` crossfades), hero costume (`casual`, `solar hero`, `cyber hero`, `ribbon hero`, `frost hero`, `emerald hero`, `prism hero`, plus 14 spectrum colors via voice or left/right swipe with pentatonic musical chimes and fading color-swatch rim halos), ambient glow mode (`normal`, `breathing` calm 4-4-6 guide, or warm `nightlight`), **Studio / Demo Mode** (`set_demo_mode`: camera-friendly 50% brightness, 85% volume, auto-sleep paused, `STUDIO` chin badge), interruption sensitivity (`normal`, `sensitive`, `strict`, `off`), roll dice / flip a coin (`coin`, `d6`, `d20`, `1-100`, with marimba roll chime and crisp chin badge), set or cancel countdown timers (up to 4, shown as a glowing arc around the rim that pulses coral with large **final-10s chin countdown digits** and rings with a chime when done), use the stopwatch, check the time, set your timezone, tune the auto-sleep timeout, remember/forget/search up to 64 persistent facts, create/run/list/delete up to 12 custom user tools (`volume`/`brightness` +/-N, `timer=sec:label`, `feeling`, `remember`, `chime`, `ambient`, `barge_in`, `studio`, `roll`, `accessory`, `treat`, `buddy`, `counter`, `stopwatch`, `sleep`, `say`), check device status (including live FATFS usage, barge-in telemetry, min free SRAM, boot reason, accessory, home city, Simon best score, and battery when present), or go to sleep after saying goodnight with a soft lullaby chime and an on-demand **12-hour bedside clock** while asleep. Settings persist in NVS, and memories + custom tools persist in the `500 KB` FATFS `storage` partition with single-mount boot loading, deferred dirty flushing, and unplug-proof NVS shadow migration.
- **Living idle moments.** When relaxed, Mango occasionally tracks a glowing drifting firefly with its eyes (`0` extra polygon points, `0 B` added IRAM).
- **YouTube live demo director.** See [`tools/youtube_demo/`](tools/youtube_demo/) for a 5-backend expressive voice renderer (`openai` `gpt-4o-mini-tts`, `elevenlabs`, `gemini`, `fish_cloud`, and local `fish_local`) plus a Spacebar-driven live Cue Director with RØDE recording and EDL marker export.
- **Adaptive Verify-Before-Send Duck-Gate.** Tracks ambient room noise while listening, supports voice-selectable sensitivity modes (`normal` / `sensitive` / `strict` / `off`), smoothly ducks playback by `-12 dB` while holding mic audio in a 720 ms pre-roll (sending silence to OpenAI so zero residual echo triggers cloud interrupts). After a 260 ms DMA drain settle, false echo un-ducks smoothly, while real speech commits an immediate local stop + `response.cancel` + `conversation.item.truncate` and flushes the full pre-roll. Double-tap or hold (`>= 400 ms`) on the face while talking interrupts playback immediately.
- **Multiple wake phrases.** Say `"Hey Mango"`, `"Hi Mango"`, `"Okay Mango"`, `"Wake up Mango"`, or `"Hello Mango"` while it sleeps.
- **It feels movement.** The board's motion sensor tells it what you do, and it reacts to each movement in its own way:

| What you do | What the kitten does |
| --- | --- |
| Pick it up | Surprised, then excited |
| Put it down | Happy |
| Rock it gently | Content, then sleepy, then asleep |
| Shake it | Dizzy, then grumpy |
| Spin it around | Dizzy, then silly |
| Hold it upside down | Worried, then in tears until you turn it back |
| Knock it | Startled, then curious. Grumpy if you keep doing it |
| Drop it | Surprised, then in tears |

Its eyes slide to the side you tilt it to. The assistant also gets a short note about the bigger movements, so it can mention them in its next answer.

To open the settings, swipe **down from the top edge** of the screen. Swipe **up from the bottom edge** to cycle the hero costume and coat (`casual -> hero suit -> next coats' hero suits -> apricot casual`). Swipes that start in the middle stroke the face, and a single tap while Mango is talking interrupts immediately. Volume and brightness buttons step by 5% per tap, and the factory reset button is hidden from Settings so Wi-Fi credentials and settings cannot be wiped by accident.

Choose the fur colour in `idf.py menuconfig` under **Example Configuration**: Apricot, Midnight, Blossom, Snow, or Mint. You can also switch off **React to movement** there, or the whole live face, which brings back Espressif's animated expressions. Those also stay in use on boards without a 360×360 SPI screen, and for messages about Wi-Fi and errors.

**The voice** is one of OpenAI's, asked to talk like a playful kitten. The board then raises its pitch by 20%, for a smaller and brighter voice at a normal talking speed. Change the amount with **Pitch of the kitten voice** in `menuconfig`, from 100% (unchanged) to 140%, or turn **Kitten voice** off.

An `sdkconfig` from an earlier build keeps its old voice. `marin` suits the kitten better than `alloy`.

## How it works

1. The board removes its own voice from the microphone sound with Espressif's full duplex echo canceller, so it can listen while it talks.
2. It sends the audio to OpenAI over an encrypted WebSocket (TLS), as 24 kHz, 16-bit mono PCM in Base64.
3. OpenAI's server decides when you have finished talking.
4. The reply comes back faster than it is spoken, so the board keeps up to 40 seconds of it and plays it from there. The same audio moves the mouth on the screen. If you interrupt it, the board drops the rest and tells OpenAI how much you heard.

By default the microphone stays on while it talks, so you can interrupt it. With that setting off, the firmware ignores the microphone until playback ends. The large audio buffers are in PSRAM, and the server's certificate is checked against the clock set over SNTP.

## What is in this repository

| Folder | What it is |
| --- | --- |
| [`firmware/echoear_brookesia/`](firmware/echoear_brookesia/) | **The one to use.** ESP-IDF 5.5 and ESP-Brookesia, based on Espressif's chatbot example. The README inside is Espressif's own |
| [`firmware/echoear_pio/`](firmware/echoear_pio/) | Experimental PlatformIO and Arduino port. It needs a relay server |
| [`firmware/echoear_proxy/`](firmware/echoear_proxy/) | Legacy ESP-IDF client. It also needs a relay server |
| `firmware/src/` | Early push-to-talk code for the M5Stack Atom Echo |
| [`server-micropython/`](server-micropython/) | Placeholder for the relay server. Its `app.py` is empty |
| `tests/` | C++ tests for audio Base64, the Realtime message handling, device tools and timers, the voice pitch, the barge-in gate, the movements and the face |
| `tools/pdm_diagnostics/` | PDM microphone test scripts |

## License

MIT License. See [LICENSE](LICENSE). The setup data for the motion sensor, in `bmi270_setup.h`, comes from Bosch under the BSD 3-Clause License.
