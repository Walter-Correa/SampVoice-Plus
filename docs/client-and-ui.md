# Client & In-Game Settings (`sampvoice.asi`)

**SampVoice Plus** bundles everything players need into a single drop-in Windows file (**`sampvoice.asi`**) — no external `bass_fx.dll` or loose asset folders — with support across **SA-MP 0.3.7-R1 through R5-2-MP, 0.3.DL-R1, and the open.mp launcher**.

*(Looking for technical architecture details such as threading, PE build offsets, jitter buffer mechanics, or spatial math? See [Under the Hood — Client Internals](under-the-hood.md#4-client-internals-sampvoiceasi).)*

---

## 1. In-Game Panel (`F11`) & 15 Live Languages

Press **`F11`** (or your custom rebound hotkey) while connected or disconnected to open the settings window. On the first run without a `sampvoice.ini` (manual installs) the menu starts in the Windows display language when it is one of the 15 (`1.8.0+`). Chat and server dialogs keep working while it is open (`1.8.0+`): typing goes to them (`ESC` closes them first, then the menu) and the menu keeps the mouse. Your voice keys also work with the menu open (`1.8.0+`), except while you type in one of its fields or choose a hotkey. The panel automatically measures its content so tabs fit cleanly without scrollbars, and can also be dragged to resize manually (click **"Auto size"** in the bottom-right footer to return to automatic sizing).

**New version notice (`1.7.0+`):** About 20 s after the game starts, the client asks GitHub once whether a newer SampVoice Plus was released (only the public "latest release" page is read; nothing about you is sent; `check_updates = 0` turns it off). When there is one, the panel shows *"New version available: X.Y.Z"* at the top right (or in the footer on narrow windows) with **Download**, which opens the download page in your browser and minimizes the game, and **Copy link**, which copies the page address for pasting in a browser if opening it does not work. Without internet, or when GitHub cannot be reached, nothing is shown.

### General Tab
* **Status Banner:** Shows connection diagnostics across 9 states (`Connected` with control latency, `Not connected`, port blocked warning, missing/disabled mic, server mute, or server-disabled listener).
* **Menu Hotkey:** Click to rebind `F11` to another key or mouse button, or reset to default.
* **Language:** Switch between all **15 built-in languages** immediately without restarting.
* **HUD Overlays & Drag Positioning:** Toggle and scale the **Speaking now** speaker list (with optional header row, background toggle, opacity `0–100%`, max visible speakers `1–15`, scale `0.75–2.0`), local **Microphone icon** (`0.5–2.5`), and **3D Overhead icons** above players' heads (`0–60 px` vertical offset, `0–100%` backdrop disc opacity, scale `0.5–2.5`), or reset positions back to default. When connected to a server with wall occlusion active, an informational notice is shown.

### Audio Tab
* **Incoming Sound (`sound_enable`) & Master Volume (`0–100%`):** Master toggle and level for all incoming voices *(leaves GTA radio and `PlayAudioStreamForPlayer` stereo music untouched)*.
* **Proximity (`0–200%`) & Global (`0–200%`) Volumes:** Independently boost or lower local 3D voices vs global radio/announcement channels.
* **DSP Clarity Tools:** Optional **80 Hz Speech Clarity Filter** (`sound_filter`, removes rumble, wind and breath pops below 80 Hz) and **Audio Leveler** (`sound_balancer`): brings every voice towards the same level, raising quiet microphones up to `+9 dB` and lowering loud ones up to `-6 dB`, with a gain that glides (since `1.6.0`, without clicks), while quiet room noise is never raised.
* **Noise Suppression on Incoming Voices (`sound_noise_suppress`, default on, `1.6.0+`):** RNNoise on the voices you hear, engaged only for a voice whose noise floor shows real background noise (older clients and Android launchers send unfiltered audio): hiss, fans and hum go away, while voices that arrive clean (Plus players with `Noise suppression`, quiet rooms) pass untouched and cost nothing. It is on from the first words of every sentence and switches off for a clean voice after about half a second. From a player's second sentence on, the noise is gone from the first word; the first sentence of a session needs about a second while RNNoise learns that microphone. Adds a constant `10 ms` to every voice. Also applies to **"Listen to my microphone"**.
* **Loud Voice Protection (`sound_loud_guard`, default on, `1.6.0+`):** A limiter at the end of every voice you hear. Normal speech passes untouched; shouting into a clipping microphone, distorted audio and loud music are held near the level of loud speech, and the first millisecond of a sudden blast is rounded off below full scale. It works for every speaker (legacy and Android clients included), also applies to **"Listen to my microphone"**, and acts before your volume settings, so a player you boost to `200%` stays boosted.
* **Realistic 3D Audio (`sound_realistic_3d`, default off, `1.6.0+`):** Made for headphones. Positional voices behind your camera sound muffled and about `2 dB` quieter, distant voices lose treble the farther they are, and left/right panning is wider (up to `75%` instead of `50%`). Global channels (radio, phone, admin) are not affected, and wall occlusion still applies on top.
* **Deafen & Deafen Hotkey:** Session-only mute of all decoded incoming audio without affecting your microphone or clearing the `"Speaking now"` activity list *(displays the muted-speaker HUD indicator while active; never saved as stuck across restarts)*.

### Microphone Tab
* **Enable Microphone (`micro_enable`) & Input Device:** Toggle microphone transmission and choose any Windows recording device (with hot-plug detection when plugging or unplugging USB headsets).
* **Microphone Gain (`0–200%`, default `100%`) & Soft Limiter:** Boost quiet microphones smoothly above `100%` without harsh clipping, plus optional **Noise Suppression** (`micro_noise_suppress`, RNNoise since `1.6.0`: removes fans, keyboard clicks, and background hiss while you talk, with `20 ms` of added latency), live level bar, and a local **"Listen to my mic"** loopback self-test (automatically stops when switching tabs, closing the menu, or changing/disabling the mic). Since `1.6.0` the self-test goes through the same `Audio leveler`, `Speech clarity filter`, and `Master volume` (Audio tab) as other players' voices, so it is as loud as they are.
* **Talk Mode (`Push-to-Talk` vs `Toggle`):** Hold the server's key to transmit or tap once to latch ON/OFF. In push-to-talk, **Key release delay** (`0.00`–`1.00 s`, default `0.50 s`, `1.8.0+`) keeps transmitting for a moment after you let go, so the last word is not cut off; it also applies to keys you press by hand in voice detection. Since `1.8.0` opening chat or a dialog keeps the latch and a key you are already holding (keys pressed meanwhile are typing, so they do nothing), and with `F11` open your voice keys work as usual (except while you type in one of its fields or choose a hotkey; a voice key on a mouse button stays a click there); only the pause menu or alt-tabbing / minimizing clears the latch and releases the keys, so tap again to resume (`1.5.0`–`1.7.x` also cleared it for chat and dialogs). Since `1.6.0` servers decide per player whether you may use **Toggle** and **Voice detection** (push-to-talk always works); a mode the server has not allowed appears grayed out with a tooltip, push-to-talk is used meanwhile, and your saved preference is kept for servers that allow it.
* **Voice Detection (`1.6.0+`):** A third talk mode, available where the server allows it for you (also in Android launchers built on the `1.6.0` SDK). When RNNoise hears you speak, the client holds the voice key you chose for this server down for you (**Key held while you speak**) and releases it `3 s` after your last word by default, so pauses to think or breathe do not cut you off (`600 ms` before `1.7.0`; adjustable since `1.8.0`). The list shows the keys this server gave you that have already opened a channel, each with its channels (`X - LOCAL CHAT, PHONE`); a key shows up after you use it once, and since `1.7.0` that is remembered per server, so it stays listed after a relog; keys the server bound with `SvBindKeyToStream` show up right away (`1.8.0+` servers). Each server keeps its own choice, and nothing is picked for you (`1.7.0+`): each key usually opens a different channel, so voice detection waits until you choose. The server sees a normal key press, so its scripts work unchanged, and your physical keys keep working as push-to-talk: holding any voice key by hand takes over (`1.7.0+`), the voice detection key included: the key follows your hand (the microphone closes the moment you let go), and voice detection ignores your speech while you hold it and for half a second after, so the end of that sentence never opens the voice key; new speech after that uses it again. **Detection sensitivity** (`0`–`100`, default `50`) sets how quiet and how certain speech must be: raise it if words get cut, lower it if noise opens the microphone. **Calibrate** (`1.8.0+`) sets it for you: stay quiet for 3 seconds, then talk normally for 4 seconds (the button counts down, nothing is sent meanwhile, and clicking it again cancels). Since `1.8.0` the microphone level bar shows it: in this mode the bar uses a dB scale with a mark on the level the detection needs and turns green while your voice is detected. **Release the key after** (`1.00`–`5.00 s`, default `3.00 s`) sets how long the key stays held after your last word. Both rows have a **Reset** button that brings back the default (`1.8.0+`). The audio from about `150 ms` before the detection is sent too, so first words are not lost (the start is sent `150 ms` late, giving the server script time to attach your stream). The status beside the key list shows *Waiting for your voice* / *Voice detected: transmitting*, or warns (amber) while no key is chosen, when the chosen key is not available on this server (detection pauses until the server registers it again or you choose another), or when the server has not registered any voice key. Since `1.8.0` it keeps working while chat, a dialog or `F11` is open (you are still in the game; `F11` since `1.7.0`, so you can try the sensitivity there) and pauses only while the game is paused (pause menu) or minimized / alt-tabbed. It plays no beeps. Use headphones so game sound does not open the microphone.
* **Your Voice Keys on This Server (`1.6.0+`):** A box to the right of the microphone settings lists the voice keys the server gave you (`SvAddKey` / `SvBindKeyToStream`); a key the server removes (`SvRemoveKey` / `SvRemoveAllKeys`) disappears with what it opened. After you press a key, it shows every channel it opened in this session, one row per channel with the key repeated on each row (name in the stream color, with *Global* or *Local*), learned from the speaker streams the server reports right after each press, so a key used for local chat, phone and interior chat lists all three. Channels are matched by name and type (a channel the script recreates with the same name stays one row), up to `8` per key. A key that opened nothing shows *no voice channel* (the server uses it for something else, such as a menu), and a key not pressed yet shows *not used yet*. Only channels you have spoken on appear, never the server's other channels. In **Voice detection** mode, the key it holds is marked. The window widens to make room for the box when the screen allows it; on very narrow screens the box is hidden.
* **Microphone Beep (`micro_beep`, default off, `1.6.0+`):** A short local beep when your microphone starts transmitting (two rising tones) and when it stops (two falling tones), at the **Master volume**. Only you hear it; it also sounds when a server script opens your microphone, but not in **Voice detection** mode.
* **Voice Effect (`1.6.0+` servers):** Choose one of 18 effects for your own voice (Robot, Radio, Telephone, Megaphone, Cave, Hall, Alien, Muffled, Deep voice, High voice, Monster, Chipmunk, Demon, Giant, Ghost, Underwater, Cyborg, Astronaut). Every Plus `1.6.0+` player hears it on any channel. The list is enabled only when the server grants you permission (VIP, admin, event...); otherwise it stays disabled with *"You do not have permission to apply effects to your voice on this server yet."* Effects the server has not unlocked for you appear grayed out, and if the server applies an effect to you itself (for example a gas mask) the list shows it locked. Use **"Listen to my microphone"** to hear exactly what others hear. The choice lasts for the current session only: it is never saved, every connection starts with *None*, and it returns to *None* the moment the server blocks that effect or all effects.
* **Disable Voice Effects on Other Players (`disable_others_voice_effects`, default off):** Hear everyone with their normal voice, without player voice effects and without the server's channel effects (voice effect presets, radio filter, megaphone distortion...). Stream volume, panning, occlusion, and radio clicks are not affected.

### Players Tab
* **Current Server Online List (**All / Nearby / Recent**):** View online players (or switch to **Nearby** when enabled by the server to sort streamed-in neighbors closest first).
* **Recent (`1.6.0+`):** Up to 10 players heard on this server in the last 10 minutes, newest first, with *speaking* (green) or the time since they last spoke. Names are captured while they speak, so a player who already left stays listed (marked *left*, without the outdated ID) and can still be blocked or have the volume changed. The list starts empty on every connection. The **Nearby** list shows the same status next to players who spoke recently.
* **Voice-Status Indicators:** When enabled by the server (`sampvoice.voice_status`), players missing a mic or with listening disabled show discrete *"No mic"* / *"Can't hear"* badges in the Players list and 3D icons above heads (subject to the visibility rules below).
* **Per-Player Volume (`0–200%`):** Click the percentage button next to any player to boost or quiet them specifically on that server (highlighted when changed from `100%`, saved under `[player_volume]`).
* **Block / Unblock Controls:** Block a player on **This server only** or across **All servers**, and inspect/remove all saved blocks anytime (even when disconnected) under **All blocked players**.

---

## 2. HUD Elements ("Speaking now", Mic & 3D Icons)

* **Microphone Icon:** Stays hidden until your player spawns (always visible while the `F11` menu is open for dragging/scaling). On `1.8.0+` servers with a talk time cap, a ring around it fills while you talk, from the first moment to the cap, shading from green through yellow, amber and orange to red; during a timed server mute the ring empties until the mute ends, red back to green. In voice detection mode (`1.8.0+`) a small badge in its corner shows the state: three teal bars = waiting for your voice, green bars = voice detected and transmitting, amber pause = paused (a voice key held by hand, or the game paused or minimized), amber `!` = no key chosen or the key is not available on this server.
* **Channel Box (`1.8.0+`):** While you talk on a Plus server, a small box above the microphone icon shows the names of the channels you are heard on, in their colors (`CHAT LOCAL · RADIO`), handy when the speaker list is off. It is off by default: **`F11` → General** → **Show the channel above the microphone** turns it on and sets its opacity and scale. It always keeps clear of the ring around the microphone icon (with a small gap, ring shown or not); in its default place and scale it follows the icon and grows and shrinks with it. With `F11` open it shows a sample you can drag anywhere except into that space around the icon, and **Reset box position** puts it back above the microphone. Things you can drag with `F11` open (microphone icon, speaker list, channel box) show a small four-arrow badge on their corner.
* **New Version Notice (`1.8.0+`):** When a newer release exists, a short line appears near the top of the screen once per session after you spawn (*"SampVoice Plus X is available: press F11 to download it"*, with your own menu key); `F11` has the **Download** and **Copy link** buttons.
* **Speaking Now List:** Displays active speakers cleanly as `(icon) [ID] Name [CHANNEL TAG]`, using SA-MP player colors and stream tag colors. Local player rows show active positional streams plus joined global channels.
* **3D Overhead Voice-Status Icons ("No mic" / "Can't hear"):** When enabled by the server (`sampvoice.voice_status`), these 3D badges appear above other players' heads only when:
  * you are actively transmitting voice (plus **3 seconds** afterward);
  * the player is within **30 m**;
  * that player's **SA-MP nametag** is visible (servers can hide nametags via `ShowNameTags`, `ShowPlayerNameTagForPlayer`, nametag distance, or line-of-sight).
* **Channel Icon:** Each row and overhead icon uses the icon the server gave the channel (speaker, radio, phone, megaphone, police, admin, global). A speaker heard on several channels with different icons shows the plain speaker icon (`1.7.0+`).
* **Blocked Players:** Locally blocked speakers produce zero audio while remaining visible with a red channel icon and localized `[BLOCKED]` tag so you always know someone is speaking nearby.

---

## 3. Supported Languages (15)

| Code | Language | Code | Language | Code | Language |
| :---: | :--- | :---: | :--- | :---: | :--- |
| `id` | Bahasa Indonesia | `it` | Italiano | `vi` | Tiếng Việt |
| `de` | Deutsch | `hu` | Magyar | `tr` | Türkçe |
| `en` | English *(default)* | `pl` | Polski | `bg` | Български |
| `es` | Español | `pt` | Português | `ru` | Русский |
| `fr` | Français | `ro` | Română | `uk` | Українська |

---

## 4. `sampvoice.ini` Reference & Log Location

Configuration and logs are saved inside **`Documents\GTA San Andreas User Files\SAMP\sampvoice\`** (`sampvoice.ini`, plus `sampvoice_plus_v<version>_log.txt`, multi-instance numbered logs, and `[ERROR] ...` archives of sessions that recorded an error; a session that ended without closing its log and recorded no error is replaced like any other). Line 1 of every session log records the SHA-256 hash of `sampvoice.asi` for verification.

### `[general]`

| Key | Default | Range / Values | Description |
| :--- | :---: | :---: | :--- |
| `menu_hotkey` | `0x7A` (`F11`) | `0x01`–`0xFE` | Virtual key code to toggle the settings window |
| `language` | `en` | 15 language codes | Active UI language |
| `check_updates` | `1` | `0` / `1` | Once per game session, ask GitHub (the public "latest release" page, nothing sent) whether a newer SampVoice Plus exists and show it in `F11` (`1.7.0+`) |
| `menu_x` / `menu_y` | `-1` | `-1` or `0.0`–`1.0` | Saved menu position (`-1` = centered) |
| `menu_w` / `menu_h` | `-1` | `-1` or `0.05`–`1.0` | Saved manual menu size (used only when `menu_size_manual = 1`) |
| `menu_size_manual` | `0` | `0` / `1` | `0` = automatic fit size; `1` = keep user drag-resized dimensions |
| `show_speaker_list` | `1` | `0` / `1` | Show `"Speaking now"` list overlay |
| `speaker_list_header` | `1` | `0` / `1` | Show `"Speaking now"` header line |
| `speaker_list_bg` | `1` | `0` / `1` | Draw background behind speaker list |
| `speaker_list_bg_opacity` | `45` | `0`–`100` | Speaker list background opacity (%) |
| `speaker_list_max` | `5` | `1`–`15` | Maximum visible speaker rows |
| `speaker_list_scale` | `1.0` | `0.75`–`2.0` | Speaker list text/layout scale |
| `speaker_list_x` / `speaker_list_y` | `0.0219` / `0.3944` | `0.0`–`1.0` | Normalized screen position of speaker list |
| `show_micro_icon` | `1` | `0` / `1` | Show local microphone status sprite |
| `micro_icon_scale` | `1.25` | `0.5`–`2.5` | Microphone icon scale |
| `micro_icon_x` / `micro_icon_y` | `0.1516` / `0.6907` | `0.0`–`1.0` | Normalized screen position of mic icon |
| `show_overhead_icons` | `1` | `0` / `1` | Show 3D voice sprites above players' heads |
| `overhead_icon_bg_opacity` | `55` | `0`–`100` | Backdrop disc opacity (%) behind 3D overhead icons (`0` = off) |
| `overhead_icon_height` | `0` | `0`–`60` | Extra vertical pixel offset above SA-MP nametags |
| `speaker_icon_scale` | `1.0` | `0.5`–`2.5` | 3D overhead icon scale |
| `show_channel_box` | `0` | `0` / `1` | While you talk, the channels you are heard on in a box above the microphone icon (`1.8.0+`) |
| `channel_box_bg_opacity` | `45` | `0`–`100` | Channel box background opacity |
| `channel_box_scale` | `1.0` | `0.75`–`2.0` | Channel box scale |
| `channel_box_x` / `channel_box_y` | `-1` | `-1` or `0.0`–`1.0` | `-1`: above the microphone icon; otherwise where you dragged it (screen fraction) |

### `[sound]`

| Key | Default | Range / Values | Description |
| :--- | :---: | :---: | :--- |
| `sound_enable` | `1` | `0` / `1` | Enable incoming voice audio playback |
| `sound_volume` | `100` | `0`–`100` | Master incoming voice volume (%) |
| `local_volume` | `100` | `0`–`200` | Volume multiplier (%) for positional / proximity streams |
| `global_volume` | `100` | `0`–`200` | Volume multiplier (%) for global streams |
| `sound_balancer` | `0` | `0` / `1` | Enable RMS volume balancer / compressor |
| `sound_filter` | `0` | `0` / `1` | Enable 80 Hz speech clarity high-pass filter |
| `sound_noise_suppress` | `1` | `0` / `1` | RNNoise on incoming voices that carry background noise (`1.6.0+`) |
| `sound_loud_guard` | `1` | `0` / `1` | Loud voice protection: per-voice limiter for shouting, clipping microphones and loud music (`1.6.0+`) |
| `sound_realistic_3d` | `0` | `0` / `1` | Realistic 3D audio for headphones: muffles voices behind and far away, wider panning (`1.6.0+`) |
| `deafen_hotkey` | `0` | `0` or `0x01`–`0xFE` | Optional toggle hotkey for client Deafen (`0` = none) |

### `[microphone]`

| Key | Default | Range / Values | Description |
| :--- | :---: | :---: | :--- |
| `micro_enable` | `1` | `0` / `1` | Enable microphone capture |
| `micro_gain` | `100` | `0`–`200` | Mic input gain (`100` = unity; soft limiter above `100`; old `micro_volume` migrates automatically) |
| `micro_device` | *(empty)* | Device name | Windows input device name (empty = System Default) |
| `micro_noise_suppress` | `1` | `0` / `1` | Enable microphone noise suppression (RNNoise since `1.6.0`) |
| `micro_beep` | `0` | `0` / `1` | Local beep when the microphone starts and stops transmitting (`1.6.0+`) |
| `talk_mode` | `push` | `push`, `ptt`, `0` / `toggle`, `1` / `voice`, `2` | Activation key mode (Push-to-Talk, Toggle, or Voice detection since `1.6.0`) |
| `voice_activation_sensitivity` | `50` | `0`–`100` | Voice detection sensitivity (higher reacts to quieter speech) (`1.6.0+`) |
| `voice_activation_hold_ms` | `3000` | `1000`–`5000` | How long voice detection keeps the key after your last word (`1.8.0+`) |
| `push_to_talk_release_ms` | `500` | `0`–`1000` | Push-to-talk keeps transmitting this long after you let go (`1.8.0+`) |
| `disable_others_voice_effects` | `0` | `0` / `1` | Play other players without voice effects or stream effects (presets and DX8) (`1.6.0+`) |

### `[blacklist]`, `[player_volume]`, `[voice_activation_key]` & `[voice_key_channels]`
* **`[blacklist]`:** `<player> | <server name> | <IP>:<port> | <server|all>`.
* **`[player_volume]`:** `<player> | <server name> | <IP>:<port> | <0-200>` *(default `100` entries are omitted)*.
* **`[voice_activation_key]` (`1.7.0+`):** `<server name> | <IP>:<port> | <key>` (`0x01`–`0xFE`): the key voice detection holds on that server. The `1.6.0` `voice_activation_key` line under `[microphone]` (one key for every server) is ignored.
* **`[voice_key_channels]` (`1.7.0+`):** `<server name> | <IP>:<port> | <key> | <local|global|none> | <color> | <channel>`, one line per channel (`none` = the key opened no voice channel). Written by the client: what each key opened on that server, so after a relog the key lists show it without pressing the keys again. The first use of a key in a session replaces what was saved for it.
