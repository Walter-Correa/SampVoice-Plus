# SampVoice Plus — Troubleshooting Guide

This guide helps players and server owners diagnose and solve the most common setup, firewall/UDP, microphone, hotkey, audio, and script issues in **SampVoice Plus**. For supported game/server versions, see **[Supported Platforms](../README.md#supported-platforms)**.

---

## 1. Reading the In-Game `F11` Status Line

Press **`F11`** (or your custom menu key) in-game and check the color-coded **`Status:`** banner right below the top title:

| Status Text (English UI) | Color | Meaning & How to Fix |
| :--- | :---: | :--- |
| **Not connected** | Red | You are not connected to a SA-MP or open.mp server yet. |
| **Connecting…** | Light gray | Game client just joined; waiting for the voice handshake. |
| **Not connected: this server does not have SampVoice** | Red | No SampVoice server plugin/component responded. On servers you own, confirm `components/sampvoice.dll` (`.so`) on open.mp or `plugins sampvoice` on SA-MP is loaded. |
| **Not connected: voice port `<port>` is blocked** | Red | The game connection reached the server, but UDP audio packets to `<port>` could not get through. Open **UDP** port `<port>` in your server firewall/router and configure a fixed `sampvoice.port` (see Section 2). |
| **Connection to the server lost: reconnecting…** | Yellow | SA-MP lost the connection to the server (server shut down or restarting, or your network dropped) and is reconnecting; voice comes back with it. Nothing to fix in the voice settings (`1.8.0+`). |
| **Connected, but microphone is disabled** | Yellow | You can **hear** others, but **Enable microphone** is unchecked under `F11` → Microphone. |
| **Connected, but no microphone is enabled or available** | Yellow | You can **hear** others, but Windows denied mic access or no capture device is ready (`F11` → Microphone → **Refresh devices**). |
| **Connected, but muted by the server** | Yellow | A server script muted your microphone (`SvMutePlayerEnable`). |
| **Connected, but listening is disabled by the server** | Yellow | A server script suppressed incoming voice audio for you (`SvDisableListener`). |
| **Connected** | Green | Voice send/receive channels are active (`Voice RTT` shows control latency in `F11` → General). |

---

## 2. Firewall, Fixed UDP Port & Server Configuration

By default (`sampvoice.port = 0`), the OS picks a random UDP port every restart. Behind a VPS firewall, NAT router, or container, clients fail the UDP check until a fixed UDP port is configured and allowed:

### open.mp (`config.json`)
```json
{
  "sampvoice": {
    "port": 7778,
    "bind": "0.0.0.0",
    "threads": 4,
    "updaterate": 30,
    "legacy_color_format": false,
    "voice_status": true,
    "nearby_list": true,
    "voice_occlusion": true
  }
}
```

### SA-MP (`server.cfg`)
```cfg
sampvoice.port 7778
sampvoice.bind 0.0.0.0
sampvoice.threads 4
sampvoice.updaterate 30
sampvoice.legacy_color_format 0
sampvoice.voice_status 1
sampvoice.nearby_list 1
sampvoice.voice_occlusion 1
```

See the **[Server Configuration Reference](getting-started.md#server-configuration-reference)** for the default, range, and effect of every option.

* **Check Startup & Voice Connection Logs:** Look in the server console or `server_log.txt`:
  ```text
  [sv+:INF] SampVoice Plus <version> voice server running on UDP port 7778
  [sv+:INF] Player <id> voice connected: SampVoice Plus <version> (wire v11, proto v12, mic=yes|no[, mobile])
  ```
  If `sampvoice.port` is `0` or omitted, it logs `[sv+:WRN] SampVoice Plus <version> voice server running on automatic ... (changes on every restart); set sampvoice.port to a fixed value and open it as UDP in your firewall`. Calling `SvDebug(true)` prints the full resolved `Effective config:` summary once.
* **Client Has Plugin (`SvGetVersion(playerid) != 0`), but `SvIsPlayerVoiceReady` Stays `false`:**
  * The player joined with the plugin installed, so `SvGetVersion` returns `11`, **however** UDP voice traffic to `sampvoice.port` is blocked by a firewall/NAT rule or port-forward mismatch.
  * You can warn players from Pawn using `SvIsPlayerVoiceReady` on a short timer or listen for `OnPlayerVoiceReady(playerid)`:
    ```pawn
    public OnPlayerConnect(playerid)
    {
        if (SvGetVersion(playerid) != SV_NULL)
        {
            SetTimerEx("CheckVoiceReady", 5000, false, "d", playerid);
        }
        return 1;
    }

    forward CheckVoiceReady(playerid);
    public CheckVoiceReady(playerid)
    {
        if (IsPlayerConnected(playerid) && SvGetVersion(playerid) != SV_NULL && !SvIsPlayerVoiceReady(playerid))
        {
            SendClientMessage(playerid, 0xE67E22FF,
                "[Voice] Plugin detected, but UDP voice connection timed out. Check UDP port / firewall.");
        }
        return 1;
    }

    public SV_VOID:OnPlayerVoiceReady(SV_UINT:playerid)
    {
        SendClientMessage(playerid, 0x2ECC71FF, "[Voice] Voice UDP connection ready!");
    }
    ```
* **Explicit Port Safety:** If an explicit `sampvoice.port` is out of range or already used by another program, SampVoice Plus logs an error and refuses to start on a random port.
* **No Duplicate `svplus.log`:** Messages go straight into SA-MP / open.mp logs without creating a separate `svplus.log`.

---

## 3. Microphone Not Working or Disconnected Mid-Game

1. **Hot-Plug & Disconnect Recovery:** USB microphones are scanned every `2` seconds (and right away if an active mic unplugs), falling back cleanly or reopening your preferred device automatically when reconnected.
2. **In-Game Check:** Open **`F11` → Microphone**, ensure **Enable microphone** is checked, select your device (or **Default System Device**), click **Refresh devices** if needed, and verify movement on **Microphone level** (or test with **Listen to my mic**).
3. **Windows Privacy Permissions:** In Windows Settings → *Privacy & security* → *Microphone*, allow desktop apps (`gta_sa.exe`) to use the microphone.

---

## 4. Keys, Talk Modes & Android `B` Key

* **Push-to-Talk vs Toggle:** Switch under **`F11` → Microphone → Talk mode**. Toggle resets automatically on disconnect and when you open the pause menu or alt-tab / minimize (since `1.8.0` chat, dialogs and `F11` keep it on; `1.5.0`–`1.7.x` reset it there too).
* **Voice Detection (`1.6.0+`):**
  * *It is grayed out:* the server has not allowed voice detection for you (servers grant it per player with `SvSetPlayerTalkModes`); push-to-talk is used meanwhile and your choice is kept.
  * *Which key does what on this server?* **`F11` → Microphone → Your voice keys on this server** shows each key the server gave you and, after you use it, every channel it opened (one row per channel).
  * *Words get cut or the microphone does not open:* raise **Detection sensitivity**, check the microphone level bar, and make sure the status beside **Key held while you speak** does not ask you to choose a key, say the key is not available on this server, or say the server has no voice key.
  * *The key I want is not in the list:* the list shows only keys that have already opened a channel on this server; press the key once (push-to-talk) and it shows up with its channels. Since `1.7.0` this is remembered per server (`[voice_key_channels]`), so it is needed only the first time. Each server keeps its own choice.
  * *Noise, music or game sound opens the microphone:* lower the sensitivity, keep `Noise suppression` on, and use headphones.
  * *The key stays held after I stop talking:* that is expected: voice detection releases it `3 s` after your last word, so short pauses do not cut you off (`1.7.0+`). Use push-to-talk for an instant release.
  * *Nothing is transmitted although "Voice detected" shows:* the chosen key may not open the channel you expect; its channels are listed beside it, so pick another key from the list. Voice detection pauses only while the game is paused (pause menu) or minimized; since `1.8.0` it keeps working with chat or a dialog open, and since `1.7.0` with `F11` open, so you can test it there.
  * The client log shows `Microphone transmission started (mode=voice, trigger=voice)` and key transitions with `reason=voice_detection`.
* **"Toggle" Is Grayed Out / Disabled:** The server has not allowed toggle for you: since `1.6.0` servers grant toggle and voice detection per player with `SvSetPlayerTalkModes` (push-to-talk only by default; older Plus servers used `sampvoice.allow_toggle_mode`). Your saved preference in `sampvoice.ini` is **not** modified and returns automatically where it is allowed. *(Android launchers built on the SampVoice Plus SDK follow the same permission; legacy `v11` Android launchers and older clients cannot be restricted by it, so server scripts can cap forgotten holds with `OnPlayerActivationKeyPress` + timed `SvMutePlayerEnable`.)*
* **Menu Hotkey Conflict:** If the server binds `F11` (`0x7A`), SampVoice Plus ignores that key for transmission and shows a conflict banner so you can rebind your menu hotkey under **`F11` → General**.
* **Typing in Chat or Dialogs:** Voice PTT keys and the menu hotkey are paused while SA-MP chat, dialogs (`0.3.7-R1`–`0.3.DL-R1`), or the pause menu are open.
* **Android Players Hear Others, Show Mic Active, Cannot Speak (`0x42` / `B`):**
  * Android launchers with embedded SampVoice ignore server `SvAddKey` bindings and always transmit key `0x42` (`B`). Always include `0x42` (`'B'`) in your key bindings/callbacks if mobile players connect.

---

## 5. Audio Quality, Occlusion, Colors & Client Logs

* **Voice Sounds Muffled Behind Walls:** Servers enable **`sampvoice.voice_occlusion`** by default, muffling local positional voices behind solid buildings/walls on Plus `1.2.0+` clients (radios/global channels and chain-link fences remain clear). Server owners who prefer open voice through walls can set **`sampvoice.voice_occlusion 0`** (`"voice_occlusion": false` in `config.json`).
* **Connected, Can't Hear Anyone:**
  * Check whether client **Deafen** is active (`F11` → Audio → **Deafen** / `deafen_hotkey` — red speaker icon on HUD).
  * Verify **Enable incoming sound**, **Master volume**, **Proximity voice volume**, **Global channels**, and the player's individual `%` mix / Block toggle in **`F11` → Players**.
  * Check the banner for *"listening is disabled by the server"* (`SvDisableListener`).
* **Radio Streams (`PlayAudioStreamForPlayer`) Sound Mono/Quiet?** Not with SampVoice Plus — it preserves SA-MP's global stereo audio configuration intact.
* **A Loud Player Sounds Quieter Than Before (`1.6.0+`):** **Loud voice protection** (`F11` → Audio, on by default) holds shouting, clipping microphones and loud music near the level of loud speech. `Speaker ended` lines in the client log show how much it reduced that player (`loudGuard=-7.5dB`; `-0.0dB` means untouched). Turn it off there if you prefer the raw level.
* **Voices Behind Me Sound Muffled (`1.6.0+`):** That is **Realistic 3D audio** (`F11` → Audio, off by default), made for headphones; turn it off for the classic flat sound.
* **Wrong Stream Tag Colors on Migrated Scripts:** Enable `sampvoice.legacy_color_format 1` (`"legacy_color_format": true` in `config.json`) if your existing gamemode passes colors as `0xAARRGGBB` instead of `0xRRGGBBAA`.
* **Adjusting 3D Overhead Icons:** Open **`F11` → General** to toggle **Show 3D overhead icons**, adjust **Overhead icon background opacity**, or adjust **Overhead Icon Height** (`0–60 px`).
* **Client Log & Config Folder:** Saved under `Documents\GTA San Andreas User Files\SAMP\sampvoice\` (`sampvoice.ini` and `sampvoice_plus_v<version>_log.txt`; line 1 logs the loaded `sampvoice.asi` SHA-256). Since `1.6.0`, a session log becomes an `[ERROR] ...` archive only when it recorded an error (the 10 newest are kept), so an `[ERROR]` file always has an `[ERR:...]` line to look for; a session that ended without closing its log and recorded no error is simply replaced. Voice that never connects logs `Voice server ... unreachable over UDP after 15s (UDP port blocked on server or firewall)` as an error; since `1.7.0` voice that worked and then stops (server shut down or restarting, network drop) logs only a warning, `Voice server ... stopped answering for 30s`, and `answering again over UDP` when it is back.
* **Game Froze (`1.6.0+`):** The log says `Game not responding for 5 s` (warning) and `Game frozen for 30 s` (error) with `game thread at <module>+0x<offset>` and an approximate call stack: the module tells which mod or file froze the game (`gta_sa.exe`, `samp.dll`, a `.asi`/`.cleo` plugin, a graphics mod...). Include the log when reporting it. `Game responding again after N s` means it recovered.
* **Game Comes Back Black or Windowed After Alt+Tab (fixed in `1.8.1`):** With fullscreen compatibility settings on `gta_sa.exe` (*Reduced color mode*, *Override high DPI scaling*, Windows' own `DWM8And16BitMitigation`), `1.8.0` and older could leave the game windowed, black and stuck after Alt+Tab, `Win+D` or a minimize; update the client. Since `1.8.1` the log shows `Game window left the front` / `back in front`, `D3D9 device lost (0x…)` / `usable again` and `D3D9 Reset OK` / `D3D9 Reset failed (0x…)` lines: if the screen still stays black, those lines (and a `Game not responding` stack) tell which module is involved.
* **Other Players Sound Noisy (hiss, fan, hum):** Keep **`F11` → Audio → Noise suppression on incoming voices** on (default since `1.6.0`): it cleans voices that carry background noise from their first words and leaves clean ones untouched. `Speaker ended` lines show `denoise=100%` for a voice that was cleaned the whole time, `0%` (or a small share) for a clean voice, and `off` when the option is off.
* **Clicks or Crackle on Voices With the Audio Leveler On (Plus before `1.6.0`):** the old leveler jumped in gain and could clip loud voices, on other players and on **"Listen to my microphone"**; update the client. Since `1.6.0` the leveler glides and never clips.

---

## 6. Frequently Asked Server & Scripting Questions

### "`[sv+:WRN] SvXxx: rejected non-finite …`" in the server log
A Pawn script passed `NaN` or `±Infinity` into a SampVoice native — almost always from dividing by `0.0`, multiplying an uninitialized float, or taking `floatsqroot` of a negative number before calling `SvCreate*LocalStream*`, `SvUpdate*`, `SvStreamParameter*`, or `SvEffect*`. The native name (`SvXxx`) printed right in the warning tells you which call received the bad value (logged at most once per native and script every 60 s so the console is never flooded).

### A stream attached to an object is silent
`SvCreateSLStreamAtObject` and `SvCreateDLStreamAtObject` accept **only standard GTA global objects** created with `CreateObject`. If you passed an ID from the Streamer plugin (`CreateDynamicObject`), replace it with **`SvCreateDLStreamAtPoint`** at the object's coordinates (`worldid`, `interiorid`). See [Standard GTA Objects vs Streamer Objects](audio-streams-and-effects.md#4-position-movement--standard-vs-streamer-objects).

### Voice arrives as active speaker, but no audio is heard
When the listener HUD shows an active speaker name (`Speaker started: ...`) yet nothing is audible, compare the TX and RX diagnostic telemetry logged when speech stops:

* **Sender TX telemetry (`Microphone transmission stopped` / mobile `TX ended:`):**
  * `pre peak=-inf rms=-inf`: no signal arrived from the capture device — check microphone permission, OS/hardware mute, device selection, or whether the mobile launcher's legacy native `VOICE CHAT` option is still open alongside SampVoice Plus.
  * `pre` shows normal dBFS (`>-50 dB`) while `post` is `-inf` (or extremely low): noise suppression removed the input (`micro_noise_suppress`; RNNoise since `1.6.0` treats steady hiss or a very quiet voice as noise), or `micro_gain` is `0%`.
  * `encErr > 0` or `frames == 0`: capture frames failed to encode or flush before transmission ended.
* **Listener RX telemetry (`Speaker ended: [id] name (stream=..., pkts=..., dec=..., decErr=..., plc=..., stalls=..., flush=..., peak=..., rms=..., played=yes|no, vol=..., freq=..., fresh=yes|no)`):**
  * `pkts == 0` while sender has `frames > 0`: packets were not decoded locally (speaker muted/blocked on client, `sound_enable = 0`, or server forwarding/UDP drop).
  * `dec > 0` with `peak`/`rms` `-inf` (silence decoded): TX sent silent PCM (see sender `pre`/`post` levels above).
  * `dec > 0` with audible `peak`/`rms` and `played=no`: BASS never started or stayed stalled (verify audio initialization / BASS errors in logs).
  * `stalls > 0` / `flush > 0` or `freq != 48000`: indicates mid-speech buffer underruns (`stalls`), `> 800 ms` backlog flushes (`flush`), or active catch-up resampling (`freq`); `fresh=yes|no` confirms whether the utterance started on a newly created BASS channel.
  * `played=yes` and `vol=0.00`: attenuated to silence on the listener (`sound_volume = 0`, channel `local_volume`/`global_volume = 0`, per-player volume `0%`, `SvStreamSetListenerVolume`, or a positional stream with `0` gain/out of range).

### The voice effect list in `F11` → Microphone is disabled
* *"This server does not offer voice effects."*: the server runs SampVoice Plus older than `1.6.0` (or is not Plus).
* *"You do not have permission to apply effects to your voice on this server yet."*: the server has not called `SvSetPlayerVoiceEffectsAllowed` for you (VIP, admin, event... it is up to each server).
* *"The server applied the ... effect to your voice."*: a script forced (and locked) an effect, for example a gas mask; it ends when the script releases it.
* Grayed-out entries are effects the server has not unlocked for you (`mask`).

### My voice effect went back to "None"
That is expected in two cases: the choice lasts for the current session only (it is never saved, so every connection starts with *None*), and the server resets it the moment it blocks that effect or all effects (for example when a VIP permission ends). Pick it again when the server allows it.

### Other players do not hear my voice effect
Only Plus `1.6.0+` listeners (PC `sampvoice.asi` and launchers built on the Android SDK `1.6.0`) apply player voice effects; older clients hear your normal voice. Players who enabled *"Disable voice effects on other players"* also hear you normally. Use `"Listen to my microphone"` to check what the effect sounds like.

### A voice effect makes the speaker's background noise louder
Since `1.6.0`, Plus `1.6.0+` listeners clean background noise (hiss, fans, hum) from a voice before applying a player effect or stream preset, whenever that voice carries noise. The cleanup engages within the first moments of a transmission and, if noise starts in the middle of a long transmission, within about `3 s`. Very loud or irregular noise (traffic, music, people talking) cannot be removed completely; the speaker can also enable `Noise suppression` on their own client.

### A channel effect is not heard on Android or older clients
Stream voice effect presets (`SvStreamSetVoiceEffect`) need Plus `1.6.0+` listeners (PC `sampvoice.asi`, or launchers built on the Android SDK `1.6.0`). Older clients, including Android launchers still on the legacy `3.x` voice, only hear the stream's DX8 effects: attach a DX8 filter as well (for example `SvEffectCreateParameq` on a radio channel) so they get an effect too. Plus `1.6.0+` listeners hear the preset instead of the DX8 filter.

### My voice sounds quiet in "Listen to my microphone"
Since `1.6.0` the self-test uses the same `Audio leveler`, `Speech clarity filter`, and `Master volume` as other players' voices (Audio tab). With the leveler on, raising the microphone gain changes the loudness only a little: the leveler brings speech to the same target level for everyone. Check `Master volume` and the Windows volume of your headset.

### Some voice or channel effect is annoying
Enable `F11` → **Microphone** → *"Disable voice effects on other players"* (`disable_others_voice_effects = 1`): everyone is heard without player voice effects and without the server's channel effects (voice effect presets and DX8). Radio clicks, volume, panning, and occlusion stay.

### Players with older clients don't see live names, colors, or icons
* **Stream icons (`SvStreamSetIcon`):** require **SampVoice Plus `1.0.0+`** on the player's PC (`v11` and Android clients keep the default speaker sprite).
* **Live metadata & effects (`SvStreamSetName`, `SvStreamSetColor`, `SvEffectUpdate*`):** update live in place for **SampVoice Plus `1.3.0+`** players; legacy `v11` and `1.0.x`–`1.2.x` Plus players still see the new name, color, and effect, updated automatically during stream silence. Use `SvGetPlusClientVersion(playerid) < SV_PLUS_VERSION_NUMBER` inside `OnPlayerVoiceReady` to notify players with outdated clients.

### 3D voice-status icons ("No mic" / "Can't hear") don't show above players
Check these four conditions when a player isn't showing a 3D status icon:
1. **`sampvoice.voice_status`** must be `1` (enabled by default on the server).
2. **Active transmission window:** 3D voice-status icons appear **only while you are transmitting voice and for 3 seconds afterward**.
3. **Range & SA-MP nametag visibility:** The target player must be within **30 m** with their **SA-MP nametag visible** (servers can hide nametags via `ShowNameTags`, `ShowPlayerNameTagForPlayer`, nametag draw distance, or line-of-sight).

### How do I test everything quickly?
Load the pre-compiled **`filterscripts/FS_SampVoicePlus_Demo.amx`** included **ready in both server zips and in the repository** (`filterscripts FS_SampVoicePlus_Demo` in `server.cfg`, `"filterscripts/FS_SampVoicePlus_Demo"` in `config.json` `pawn.side_scripts`, or `rcon loadfs FS_SampVoicePlus_Demo`), then run **`/voice`** or **`/voip`** in-game to test every feature live.

---

## 7. Server Coexistence & Unsupported Clients

* **`Pawn.RakNet` / `YSF` Coexistence:** Fully compatible on SA-MP `0.3.7-R2`, `0.3.7-R3`, and `0.3.DL-R1` (Windows & Linux) in either plugin load order.
* **CyberMor `4.x` Clients:** Rejected cleanly with an informational log because `4.x` uses an incompatible protocol; players using `4.x` should install **SampVoice Plus** (`sampvoice.asi`). Android 3.x launchers connect normally.

*(For protocol internals, anti-flood limits, spatial math, and SA-MP PE offsets, see **[Under the Hood](under-the-hood.md)**.)*
