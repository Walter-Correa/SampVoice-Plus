# SampVoice Plus — Under the Hood

> [!NOTE]
> This technical reference is written for auditors, plugin developers, contributors, and advanced server administrators who want to inspect wire formats, threading, safety mechanisms, memory hooks, and installer internals. **You do not need this document to install, configure, or script SampVoice Plus.** For setup and scripting, see [Getting Started](getting-started.md), [Audio Streams & Effects](audio-streams-and-effects.md), and the [API Reference](api-reference.md).

---

## 1. System Overview

```text
+-------------------+      WSAPoll/poll + recvmmsg    +--------------------+
| UDP Socket Layer  | ------------------------------> |  Worker Thread(s)  |
| Non-blocking I/O  | <------------------------------ |  TX/RX Forwarding  |
+-------------------+       Pre-allocated Pool        +---------+----------+
                                                                |
                                 Lock-Free SPSC / MPMC + COW Listener Snapshots
                                                                |
+-------------------+      Main Server Tick           +---------v----------+
| SA-MP / open.mp   | <-----------------------------> |     ServerCore     |
| Adapter & Pawn    |                                 |  O(1) SpatialGrid  |
+-------------------+                                 +--------------------+

+-------------------+      SA-MP Render / Game Thread   +--------------------+
| ProxyRakClient    | ---- RPC 25 + Packet 222 -------> | Background Audio   |
| + D3D9 / WndProc  | <--- Game Spatial Snapshot (SEH)  | Thread (~10 ms):   |
| (F11 Menu & HUD)  |                                   | Opus / BASS / UDP  |
+-------------------+                                   +--------------------+
```

---

## 2. Server Internals

### Threading, UDP Layer & Lock-Free Fan-Out
* **Non-Blocking UDP (`UdpSocket`):** Uses `WSAPoll` on Windows and `poll` with `recvmmsg` batching on Linux (`SO_EXCLUSIVEADDRUSE` on Windows fixed ports).
* **Lock-Free Worker Fan-Out:** Audio forwarding reads copy-on-write (`std::atomic_load_explicit`) `Stream::GetListenersSnapshot()` vectors, avoiding listener mutex contention on UDP worker threads.
* **$O(1)$ Spatial Hash Grid:** Dynamic local streams (`DLStream`) track connected players in a spatial hash grid synchronized on `sampvoice.updaterate` (clamped `[10..1000]` ms). In `Stream::TickDynamic`, `maxplayers` limits the **maximum concurrent listeners attached to that stream** (`0` = none, `-1` / `SV_INFINITY` = unlimited, positive = nearest $K$ preserving existing in-range listeners while they remain inside radius, interior, and virtual world filters).

### Generational 32-Bit Handles (`HandlePool`)
* Every `Stream` and `Effect` receives an opaque **32-bit handle** combining slot index and generation counter (`0` = `kInvalidHandle` / `SV_NULL`), eliminating dangling-pointer and ABA bugs across gamemode/filterscript reloads.
* Validates handles in $O(1)$ and tracks `ownerAmx` per resource, reclaiming leaked streams/effects automatically in `ServerCore::CleanupAmxResources(amx)`.

### Safe & Cached Callback Delivery (`PawnBindings::InvokeCallback`)
* **Tick-Only Dispatch:** Callbacks never fire synchronously inside natives; they execute sequentially on the server's main game tick (`OnPlayerActivationKeyPress`, `OnPlayerActivationKeyRelease`, `OnPlayerMicroStateChange`, `OnPlayerVoiceMute`, `OnPlayerVoiceUnmute`, `OnPlayerVoiceReady`, `OnPlayerVoiceStart`, `OnPlayerVoiceStop`).
* **Unload Re-Verification:** Because one AMX script can trigger unloading of another during callback delivery, `PawnBindings::InvokeCallback` snapshots loaded scripts onto a stack buffer and re-verifies under mutex that each `AMX*` pointer is still registered immediately prior to `amx_Push` / `amx_Exec`.
* **Public Index Caching & Log Rate-Limiting:** Per-`(AMX*, callbackId)` `public` indices are cached cleanly and invalidated on script load/unload (avoiding repeated `amx_FindPublic` lookups on hot audio callbacks while preserving optional `y_hooks` forwards). Runtime `AMX execution error` warnings are rate-limited per callback and script to at most one log every `60 s` (reporting suppressed counts).

### Anti-Flood Protection & Key-Edge Guarantees (`PlayerVoiceSlot`)
* **UDP Voice Bucket:** `30 pkt/s` sustained, burst `10` per player (`~3×` headroom over `10 pkt/s` 100 ms Opus frames).
* **Control Packet Buckets (per player, isolated mutex):**
  * `PressKey` / `ReleaseKey` (`17`, `18`): **`20/s`, burst `20`**. Held-key tracking (`pressedKeyBits`) guarantees that releasing a physically held key (`ReleaseKey`) always passes even when under flood throttling so keys never stick latched.
  * `PlusMicroState` (`105`): **`4/s`, burst `4`**.
  * `PlusTelemetryPing` (`101`): **`2/s`, burst `2`**.
  * `PlusVoiceLatency` (`111`): **`1/s`, burst `2`** (excess dropped, with `Debug` logging summarized per player every `5 s`).
  * `PlusVoiceEffectSelect` (`114`): **`4/s`, burst `4`** (excess dropped silently; every accepted selection is answered with `PlusVoiceEffectState` so the client UI stays in sync). Clients `1.6.0+` send only the latest choice, at most every `260 ms`, so normal use never hits the limit.
* **NAT Port Migration:** Upon valid `serverKey` + `CRC32C` + matching IPv4, the server binds the client's UDP source port dynamically and permits NAT rebinding with a **2-second** rate limit (`TryIdentifyUdpEndpoint`).

### Pawn Native Validation & Rate-Limited Diagnostics
* Float inputs (`distance`, coordinates, stream parameters, slide deltas, DX8 effect parameters) check `std::isfinite` (rejecting `NaN` / `±Inf`). `distance`, `SV_PARAMETER_VOLUME`, and `SV_PARAMETER_FREQUENCY` reject negative values (`< 0.0`), while `SV_PARAMETER_FREQUENCY = 0.0` restores the original `48000 Hz` sample rate and `SvStreamParameterSlide` requires finite `deltavalue` and finite `current + deltavalue`.
* Rejections return `0` / `false` (`SV_NULL`) without altering state or emitting packets, logging at most one `[sv+:WRN]` per `(amx, nativeName)` every `60 s` with suppressed-count summaries.

### Lock-Free Voice Worker Pipeline & Statistics Counters
* **Voice Forwarding Fast Path (`ProcessVoicePacket`):** Rejects muted speakers, pair-mutes (`1000 × 1024` atomic bit matrix), disabled listeners, and per-listener `voicePausedMask_` flags cleanly via lock-free atomic loads before `SendTo`.
* **Per-Worker Cache-Aligned Counters:** Each worker thread accumulates TX packet/byte counts locally per packet and flushes them with a single `relaxed` atomic add into cache-line-aligned (`alignas(64)`) per-worker slots (`workerVoiceCounters_`), updating `perPlayerTxPackets[listenerId]` inside the worker's own array to eliminate cross-core cache bouncing.
* **1-Second Rates & 60-Second Tick Profiling:** `ServerCore::Tick()` computes RX/TX packet and byte rates once per second from counter deltas, and buckets `steady_clock` tick durations into a 60-slot ring (`TickSecondBucket`) to report 60-second average and maximum microseconds cleanly via `SvGetServerStats` (`SV_STAT_*`). Player stats (`SvGetPlayerStats`, `SV_PSTAT_*`) combine `PlayerVoiceSlot` counters with per-worker listener TX sums offset at disconnect/connect.

### Player Voice Effect State (`1.6.0+`)
* **Per-Player State (`PlayerVoiceSlot`):** `voiceFxAllowed` + `voiceFxMask` (script permission), `voiceFxRequested` (the player's own choice, kept only while that effect is allowed: a selection outside the permission or `mask` is stored as `none`, and revoking the permission or removing the chosen effect from `mask` resets it to `none`), `voiceFxCurrent` (what listeners hear), and `voiceFxFromServer` / `voiceFxLocked` (script-applied effect). All reset on disconnect.
* **Resolution:** With no script effect active, `current = requested` when `allowed` and `requested` is inside `mask`, else `none`. `SvSetPlayerVoiceEffect` sets `current` directly (`locked` blocks player changes); `SV_VOICE_EFFECT_NONE` + `locked = false` drops the script effect and re-resolves the player's choice.
* **Replication:** Every change of `current` broadcasts one `PlusPlayerVoiceEffects` (`113`) entry to Plus clients advertising `VoiceEffects` and queues `OnPlayerVoiceEffectChange` for the next tick (no re-entrancy). New clients receive `PlusVoiceEffectState` (`112`) plus a chunked snapshot of non-`none` effects after `PluginInit`; disconnects broadcast `(playerId, none)`. Zero packets are sent while no player has an effect.

### Channel Priority & Ducking Evaluation
* **Zero Cost When Unused:** Only streams with `priority > 0` enter `prioritizedStreams_`. When no prioritized stream exists, the `50 ms` speaking scan skips ducking work entirely (`0` packets, byte-identical to `1.3.0`).
* **Active Priority Scan (`UpdatePriorityDucking`):** Runs at the end of the `50 ms` speaking scan (`speaking_[]` with `1000 ms` silence hold). For each listener `L`, computes `bestActivePrio[L]` = smallest `p > 0` across streams containing an unmuted speaker `X != L` who is actively speaking and not pair-muted for `L` (same priority and self-speech do not duck; no stacking).
* **Packet Delivery & State Separation:** Changes in `bestActivePrio[L]` update lower-priority (`0` or `> bestPrio`) listener streams via `SlideStreamParameter` (`150 ms` down, `400 ms` restore after `1 s` silence) scaling `scriptVolume * listenerFactor * priorityFactor` — starting any interrupted transition linearly from the current interpolated duck factor so volume never jumps back to `100%` mid-slide — or apply immediately on ongoing volume slides and late `AttachListener` / `TickDynamic` entries, while keeping script-queried `SvStreamGetListenerVolume` and `SvStreamParameterGet` untouched.

### Configuration Resolution & Logging
* **Explicit Bind & Port Fail-Fast:** When a non-zero `sampvoice.port` is outside `1..65535` or occupied (`SO_EXCLUSIVEADDRUSE`), startup logs `[sv+:ERR]` and aborts rather than binding a random ephemeral port. When `sampvoice.bind` is omitted, it inherits host `bind` / `network.bind` when non-wildcard.
* **Legacy Key Aliases (dotted `sampvoice.*` wins with `[WRN]` on conflict):** `sampvoice_port`, `sv_voice_port`, `sampvoice_bind`, `sampvoice_threads`, `sampvoice.update_rate`, `sampvoice_updaterate`, `legacy_color_format`.
* **Logger Integration:** When `logprintf` (SA-MP) or `ILogger` (open.mp) sink is active, logs go directly to the host log without creating `svplus.log`. `SvDebug(true)` enables verbose `[sv+:DBG]` logging and emits the resolved `Effective config:` summary once.

---

## 3. Wire Protocol (`v11` & `v12`)

### Handshake & Protocol Negotiation (SA-MP RPC 25 `PlayerConnect`)

| Protocol | Signature / Magic | Negotiated Behavior |
| :--- | :--- | :--- |
| **`v11`** (`kLegacyVersion`) | `0xDeadBeef`, `version = 11` | Standard CyberMor v3.x / AmyrAhmady control opcodes (`0..22`) and 100 ms (4800-sample) Opus UDP frames. |
| **`v12`** (`kPlusVersion`) | `0xDeadBeef` (`version = 11`) + `ConnectPlusExtension` (`0x53565031` `'SVP1'`) | Advertises `PlusCapabilityFlags` (`AdaptiveJitter = 1<<1`, `Telemetry = 1<<2`, `VoiceLatency = 1<<3`, `Mobile = 1<<4`, `VoiceEffects = 1<<5`, `RadioClicks = 1<<6`) and packed 16-bit `clientBuild` (`((major & 0xF) << 12) \| ((minor & 0x3F) << 6) \| (patch & 0x3F)`, e.g. `0x1000` for `1.0.0`, `0x10C0` / `4288` for `1.3.0`, `0x1100` / `4352` for `1.4.0`, `0x1180` / `4480` for `1.6.0`). |
| **CyberMor v4.x** | `0xDEADC0DE` | Incompatible architecture; logged once per connection via `PlayerStore::RegisterUnsupportedV4` and ignored cleanly. |

`SvGetVersion(playerid)` returns `ConnectPacket.version` (`11` for both legacy `v11` and current Plus `v12`), whereas `SvGetClientProtocol(playerid)` returns `12` once upgraded via `SVP1`.

### Control Packets (RakNet Packet ID `222`)

#### Legacy `v11` Control Opcodes (`0..22`)
* `0`: `ServerInfo` (`serverKey`, `serverPort`)
* `1`: `PluginInit` (`bitrate`, `mute`)
* `2` / `3`: `MuteEnable` / `MuteDisable`
* `4` / `5`: `StartRecord` / `StopRecord`
* `6` / `7` / `8`: `AddKey` / `RemoveKey` / `RemoveAllKeys`
* `9..13`: `CreateGStream` / `CreateLPStream` / `CreateLStreamAtVehicle` / `CreateLStreamAtPlayer` / `CreateLStreamAtObject`
* `14` / `15`: `UpdateLStreamDistance` / `UpdateLPStreamPosition`
* `16`: `DeleteStream`
* `17` / `18`: `PressKey` / `ReleaseKey` *(client -> server)*
* `19` / `20`: `SetStreamParameter` / `SlideStreamParameter` *(when all listeners use volume factor `1.0`, identical packets are sent; per-listener `factor != 1.0` sends individualized `streamBaseVolume * factor` scaled packets. For `SV_PARAMETER_FREQUENCY`, the server always emits `48000.0` (`kFrequency`) on the wire and in slide math whenever the logical endpoint/default is `0.0`, preventing older Plus `1.0`–`1.2` clients (`max(100, v)`) from clamping `0` down to `100 Hz`, while `SvStreamParameterGet`/`GetEx` continue returning `0.0` at rest)*
* `21` / `22`: `CreateEffect` / `DeleteEffect`

#### SampVoice Plus `v12` Extensions (`100..116`, Never Sent to `v11`)

| Opcode | Name | Direction | Payload & Wire Rules |
| :---: | :--- | :---: | :--- |
| `100` | `PlusCapabilities` | S -> C | `{ uint32_t serverCapabilities; uint32_t recommendedFrameMs; }`. `VoiceLatency` (`1 << 3`) signals that `111` reports are accepted; `VoiceEffects` (`1 << 5`) and `RadioClicks` (`1 << 6`) mark `1.6.0+` servers. |
| `101` / `102` | `PlusTelemetryPing` / `Pong` | C <-> S | Fixed `uint64_t clientTimestampUs` (`Pong` appends `uint32_t serverQueueDepth`). Client measures SA-MP control-channel RTT (including server tick wait). |
| `103` | `PlusListenerState` | S -> C | `{ uint8_t enabled; }` — notifies F11 banner of `SvDisableListener` / `SvEnableListener`. |
| `104` | `PlusStreamIcon` | S -> C | `{ uint32_t stream; uint8_t iconId; }` (`0..6`). |
| `105` | `PlusMicroState` | C -> S | `{ uint8_t hasMicro; }` — updates live `SvHasMicro` & `OnPlayerMicroStateChange`. |
| `106` | `PlusSpeakerStreams` | S -> C | `{ uint16_t count; }` + `count` records (`PlusSpeakerStreamEntryHeader { uint32_t streamId; uint32_t color; uint16_t nameLen; uint8_t kind; }` + `name[nameLen]`, where `kind: 0=global, 1=positional`). |
| `107` | `PlusMuteKeyLatch` | S -> C | Zero payload alongside `MuteEnable` when `releasekeys = true`; latches keys until physical release + re-press (`1.1.0+`). |
| `108` | `PlusServerOptions` | S -> C | Packed 5-byte layout `{ uint8_t voiceStatus; uint8_t nearbyList; uint8_t allowToggleMode; uint8_t voiceOcclusion; uint8_t talkModes; }`, sent per player at voice init and again whenever `SvSetPlayerTalkModes` changes the player's modes. `talkModes` (`1.6.0+`) holds the `kTalkMode*` bits (`1` push, `2` toggle, `4` voice detection; push always set) and byte 2 mirrors its toggle bit for `1.2.0`–`1.5.x` clients. Plus `1.1.0` reads bytes `0..1`; `1.2.0+` reads 2/3/4/5 bytes safely, defaulting missing trailing bytes (`allowToggleMode=true`, `voiceOcclusion=false`, voice detection off). |
| `109` | `PlusPlayerVoiceState` | S -> C | Chunked initial snapshot + deltas (`{ uint16_t count; }` + `{ uint16_t playerId; uint8_t state; }`: `0=ok`, `1=no micro`, `2=cannot hear`). Never sent if `voice_status = false`. |
| `110` | `PlusStreamInfo` | S -> C | `{ uint32_t stream; uint32_t color; }` + trailing NUL-terminated UTF-8 name (up to `128` bytes). Sent only to Plus `1.3.0+` for live metadata updates. |
| `111` | `PlusVoiceLatency` | C -> S | `{ uint32_t latencyMs; }`. Sent by Plus `1.3.0+` every `2 s` when `PlusCapabilityFlags::VoiceLatency` is advertised. Plus `1.5.0+` clients keep only the newest queued report per drain, so a stalled game thread sends a single latency update on resume (while `1.3.x` and `1.4.x` flush accumulated reports and the server rate-limits excess). |
| `112` | `PlusVoiceEffectState` | S -> C | `{ uint8_t allowed; uint8_t locked; uint8_t current; uint8_t requested; uint32_t allowedMask; }`. The local player's permission and effect, sent after `PluginInit` and on every change. Only to clients advertising `VoiceEffects`. |
| `113` | `PlusPlayerVoiceEffects` | S -> C | Chunked snapshot (non-`none` effects only) + single-entry deltas: `{ uint16_t count; }` + `{ uint16_t playerId; uint8_t effect; }`. Only to clients advertising `VoiceEffects`. |
| `114` | `PlusVoiceEffectSelect` | C -> S | `{ uint8_t effect; }`. The player's choice (sent on change and once per voice connection when the first `112` arrives; the client never saves it and resets it when the game session ends). Out-of-range and not-allowed values become `none`; ignored from clients without `VoiceEffects`. After the first `112`, the client adopts `requested` from every `112`, so a reset by the server shows *None* in its list. |
| `115` | `PlusStreamRadioClicks` | S -> C | `{ uint32_t stream; uint8_t enabled; }`. Sent to Plus listeners on attach (when enabled) and on change; clients before `1.6.0` ignore it. |
| `116` | `PlusStreamVoiceEffect` | S -> C | `{ uint32_t stream; uint8_t effect; }`. The stream's voice effect preset (`SvStreamSetVoiceEffect`), sent to Plus listeners on attach (when not `none`) and on change; clients before `1.6.0` ignore it and keep the stream's DX8 effects. |
### UDP Voice Wire Framing & CRC32C Integrity
```cpp
struct VoicePacketHeader {
    uint32_t hash;   // CRC32C of bytes [offsetof(svrkey) .. sizeof(VoicePacketHeader))
    uint32_t svrkey; // Server-assigned session key (zeroed before forwarding to listeners)
    uint32_t packet; // VoicePacketType (0 = KeepAlive, 1 = VoicePacket)
    uint32_t stream; // Opaque 32-bit generational stream handle
    uint16_t sender; // Speaker player ID
    uint16_t length; // Opus payload length in bytes (<= 1400)
    uint32_t packid; // Monotonic frame sequence number
};
```
Maximum Opus payload is capped at `1400` bytes (`kMaxVoicePayloadBytes`), keeping UDP packets under `1500`-byte MTU (`kMaxUdpPacketSize`).

### Deferred `DeleteStream`, Re-Attach & Recreate Rules (`v11` & Pre-`1.3.0`)
* **Deferred `DeleteStream` (`v11` Listeners Only):** Because `v11` BASS 3D clients can stick active speaker names on screen if a stream is destroyed mid-speech, detaching a legacy `v11` listener (or deleting a stream) within `1000 ms` of the last forwarded voice packet stops voice forwarding immediately and defers `DeleteStream` until `lastVoice + 1000 ms`; Plus (`v12`) clients always receive `DeleteStream` immediately.
* **Re-Attach Within the Deferred `DeleteStream` Window (`v11`):**
  * Cancels the pending `DeleteStream` without emitting a duplicate `CreateStream`, and calls `SendReattachSyncPackets` (sending current distance if local, `UpdateLPStreamPosition` if point-anchored, and current parameters / listener volume factor).
  * Tracks `PendingDeleteEntry::outdated`: marked `true` whenever stream name (`SvStreamSetName`), color (`SvStreamSetColor`), icon (`SvStreamSetIcon`), or attached effects (`SvEffectAttachStream` / `DetachStream` / `Delete` / `Update*`) changed while detached, **or** initialized to `true` when `DetachListenerInternal` / `DetachAllListeners` cancels an active pending recreate (`CancelPendingRecreate`). Position updates alone do **not** mark `outdated`.
  * When `outdated == true`, re-attach performs full stream recreate (`SendRecreateToListener`, or deferred via `ScheduleOrRecreateStream` until `1000 ms` silence / `5 s` max if voice flowed within `1 s`).
* **Metadata & Effect Updates by Client Version:**
  * `SvStreamSetName` / `SvStreamSetColor`: Plus **`1.3.0+`** receives only `PlusStreamInfo` (`110`); `v11` and pre-`1.3.0` Plus (`1.0.x`–`1.2.x`) recreate the stream with the same handle (restoring distance, position, parameters, effects, and icon; deferred up to `1000 ms` silence / `5 s` max while speaking, coalescing repeated edits), plus `PlusSpeakerStreams` (`106`) refresh for attached `v12+` speakers. On legacy `v11` clients, if continuous non-stop speech reaches the `5 s` ceiling, the server sets `Stream::voicePausedMask_` for that `v11` listener for **`1000 ms`** (~`1 s` brief cut) while keeping script state (`SvHasListenerInStream`) unchanged so the client drains its BASS channel before receiving `DeleteStream` + `CreateStream` without leaving speaker names stuck on screen; Plus `1.0`–`1.2` clients still recreate immediately without pausing.
  * `SvEffectUpdate*`: Plus **`1.3.0+`** receives a single `CreateEffect` (`21`) applied in place via `AudioStream::addOrUpdateEffect`; `v11` and pre-`1.3.0` Plus receive `DeleteEffect` (`22`) + `CreateEffect` (`21`).

### Minimum Client Feature Matrix
* **Plus `1.0.0+` (`10000`):** Configurable UI, 7 stream icons, adaptive `35 ms` jitter + FEC/PLC, scoped `[blacklist]`, software spatialization.
* **Plus `1.1.0+` (`10100`):** `PlusMuteKeyLatch` (`107`), `PlusServerOptions` (`108` bytes `0..1`), `PlusPlayerVoiceState` (`109`), 3D overhead voice status icons, `All / Nearby` list, client-side `SvInit` bitrate enforcement.
* **Plus `1.2.0+` (`10200`):** `PlusServerOptions` bytes `2..3` (toggle permission, `voice_occlusion`), per-player volume mix, self-loopback monitor, Deafen.
* **Plus `1.3.0+` (`10300`):** `PlusStreamInfo` (`110`), in-place `CreateEffect` (`21`) updates, `PlusVoiceLatency` (`111`) reporting.
* **Plus `1.6.0+` (`10600`):** Player voice effects (`112`–`114`, `VoiceEffects` capability), radio clicks (`115`, `RadioClicks` capability), stream voice effect presets (`116`), listener opt-out of voice/stream effects, RNNoise capture suppression, `PlusServerOptions` byte `4` (per-player `talkModes`) and the voice detection talk mode.

---

## 4. Client Internals (`sampvoice.asi`)

### Portable Client Core (`svplus_client_core`) & Platform Interfaces
Audio capture, Opus encoding/decoding, jitter buffering, DSP filters, software 3D spatialization, and UDP voice networking live in a OS-independent static library (`client/core/`, CMake target `svplus_client_core`, buildable standalone via `SVPLUS_BUILD_CLIENT_CORE=ON`) fed by `CoreConfig` with zero Windows, SA-MP, or UI dependencies. Host adapters bind four allocation-free interfaces at startup ([`Platform.hpp`](../client/core/include/svplus/client/Platform.hpp)):
* **`IControlTransport`:** Queues/clears outgoing control packets (`222`); on PC, `Win32ControlTransport` forwards to `SampBridge` -> `ProxyRakClient`.
* **`IGameState`:** Queries camera basis, ped/player/vehicle/object coordinates, local vehicle membership, cached player names, optional line-of-sight occlusion (`hasOcclusion()`), and legacy string decoding; on PC, `Win32GameState` reads SEH-guarded SA-MP/GTA state via `SampBridge` and converts ANSI (`CP_ACP`) control names to UTF-8.
* **`IKeyInput`:** Polls activation key states; on PC, `Win32KeyInput` queries `GetAsyncKeyState`.
* **`IBassLibrary`:** Manages BASS library readiness and C function table resolution (`BassApi`); on PC, `BassLoader` binds dynamically to SA-MP's loaded `bass.dll` (`LoadLibraryA` / `GetProcAddress`) without hooking `BASS_Init`.

### Single-File Packaging & OS Dependencies
* Static MSVC `/MT` runtime (zero `MSVCP*.dll` / `VCRUNTIME*.dll`), static `libopus` `1.5.2` (48 kHz mono, 100 ms / 4800 samples, in-band FEC + PLC), Dear ImGui `1.91.5` hooked only on `IDirect3DDevice9::Present`/`Reset` and `WndProc`, `.rc` `RCDATA` Noto Sans subset fonts + 19 256×256 RGBA PNG sprites (`stb_image.h`).
* Imports only standard Windows DLLs (`KERNEL32`, `USER32`, `SHELL32`, `IMM32`, `WS2_32`, `bcrypt`, `VERSION`, `d3d9`) and binds dynamically to SA-MP's loaded `bass.dll` without hooking `BASS_Init` or mutating `GVOL_STREAM`, `BASS_BUFFER` permanently (only briefly scoped around `BASS_StreamCreate`), `UPDATETHREADS`, or `BASS_Set3DFactors`.

### Audio Thread, Jitter Buffer & Software Spatialization
* **Background Audio Thread (~10 ms):** Runs capture polling, Opus encode/decode, UDP socket polling/keepalive, jitter draining, `80 Hz` high-pass + RMS balancer DSP, and BASS push submission completely off `Present()`. Focus (`GetForegroundWindow` + `!IsIconic`) checks cached `std::atomic<HWND>`; idle `PlaybackEngine::tick` reuses scratch buffers with zero per-tick heap allocations.
* **SEH-Guarded Render-Thread Snapshot:** Reads GTA SA `TheCamera` (`CPlaceable::m_matrix`: `mat[4..6]` `up`, `mat[8..10]` `front/at`, `mat[12..14]` `pos`) and SA-MP pools (`CGame::m_pPlayerPed`, `CPlayerPool`, `CVehiclePool`, `CObjectPool`) strictly on the render thread inside Win32 `__try/__except` blocks, throttling player name cache updates every `250 ms`.
* **Jitter, Prebuffer & Backlog Catch-Up:** `SpeakerJitterBuffer` reorders frames over a `35 ms` window (`FEC` / `4800`-sample `PLC`). Each `SpeakerChannel` prebuffers `N` (`1..4` dynamic on stalls vs `500` stable frames), accelerates `+6%` above `300 ms` queue backlog, flushes bursts above `800 ms`, displays active speakers up to `1000 ms`, and frees idle BASS channels after `5 s`. Whenever speech resumes after a silence gap longer than `250 ms` (or after `resetSpeaker`), the core frees the old BASS push stream, FX handles, and decoder and allocates a fresh `SpeakerChannel`, matching the initial utterance path cleanly instead of reusing paused BASS streams.
* **Software Attenuation & Stereo Pan:**
  * **Listener Origin ($\mathbf{p}_{\text{listener}}$):** Uses local ped when within $20\text{ m}$ of camera, else camera position.
  * **Distance Gain ($g_{\text{spatial}}$):** With $d_{\max} = \max(1.0, \text{distance})$ and $d_{\min} = 0.20 \cdot d_{\max}$:
    $$g_{\text{spatial}}(d) = \begin{cases} 1.0 & d \le d_{\min} \\ \left(\dfrac{d_{\max} - d}{d_{\max} - d_{\min}}\right)^{1.5} & d_{\min} < d < d_{\max} \\ 0.0 & d \ge d_{\max} \end{cases}$$
    *(On legacy `v11` clients using BASS 3D `min = 0.1 * max`, the server scales transmitted stream distances by `kLegacyDistanceScale = 2.0`, leaving `DL` cuts at the real radius while `SL` holds BASS's quiet floor beyond `max`.)*
  * **Stereo Pan ($p_{\text{spatial}}$):** From $\mathbf{r} = \widehat{\mathbf{f} \times \mathbf{t}}$ and $\hat{\mathbf{u}} = \frac{\mathbf{p}_{\text{source}} - \mathbf{p}_{\text{listener}}}{d}$:
    $$p_{\text{spatial}} = 0.5 \cdot \operatorname{clamp}(\hat{\mathbf{u}} \cdot \mathbf{r},\, -1.0,\, +1.0) \cdot \operatorname{clamp}\!\left(\frac{d}{3.0},\, 0.0,\, 1.0\right)$$
    Applied via `BASS_ATTRIB_PAN` (`50 ms` slide). Final gain `masterVol * channelTypeVol * streamBaseVolume * listenerFactor * playerVol * g_spatial * occGainFactor` is clamped to `[0.0, 4.0]`.
  * **Realistic 3D Audio (`sound_realistic_3d`, `1.6.0+`, positional streams only):** `computeSpatialAttenuation` also returns a rear factor $r = \operatorname{clamp}\!\left(\frac{0.1 - \hat{\mathbf{u}} \cdot \hat{\mathbf{f}}}{1.1}, 0, 1\right) \cdot \operatorname{clamp}\!\left(\frac{d}{1.5}, 0, 1\right)$ and $q = d / d_{\max}$. The decoded PCM then passes two cascaded 1st-order low-passes whose cutoff is $f_c = 16\text{ kHz} \cdot (3200/16000)^{r} \cdot (5000/16000)^{q^{1.5}}$, clamped to `2200`–`16000 Hz` and glided log-linearly across each frame (bypassed at `16 kHz`); the spatial gain is multiplied by $1 - 0.2\,r$ (`-2 dB` straight behind) and the pan by `1.5` (up to `0.75`). Examples: `5 m` in front `15.4 kHz`, beside `13.3 kHz`, behind `3.1 kHz`; `45 m` in front `5.9 kHz`.
* **Wall Voice Occlusion (`sampvoice.voice_occlusion`):** Round-robin GTA building/object LOS checks ignoring shoot-through fences/scaffolding/cloth (`<= 8` checks/frame, `100 ms` interval per stream, 2-sample hysteresis with instant reset after `> 500 ms` pause, exempting local occupied vehicle and global streams, ignoring self-entity on `LocalAtObject`, `0.5 m` margin on point/object streams) driving a `~1000 Hz` low-pass + `0.5×` (`-6 dB`) gain with `~150 ms` mid-speech ramp.

### Player Voice Effects, Radio Clicks & RNNoise (`1.6.0+`)
* **Voice Effect DSP (`VoiceEffects.cpp`, shared by PC and Android):** Runs on each speaker's decoded PCM before the clarity/balancer/occlusion DSP and before BASS DX8 stream effects, in this order: dual-tap granular **pitch shifter** (`2048`-sample window, triangular crossfade, ~`21 ms` average latency, only on pitch presets), ring modulator, up to 4 RBJ biquads, `tanh` saturation, modulated delay (chorus/flanger), feedback echo, compact reverb (4 damped combs + 2 allpasses), output gain, and a soft limiter (`0.8` knee). Delay lines are allocated only for the stages a preset uses. Presets are level-matched (speech at `-20 dBFS` RMS stays within `-21`…`-17 dBFS`). Measured on a desktop CPU: `44`–`294 µs` per `100 ms` frame per active speaker (`≤ 0.3%` of one core).
* **Listener-Side Noise Cleanup Before Effects (`AdaptiveVoiceDenoiser`):** While a channel has a player effect or stream preset, its decoded PCM first goes through an adaptive RNNoise stage. It tracks the voice's noise floor (quietest `10 ms` frame over the last `3 s`) and denoises only while the floor is above `-58 dBFS` (released below `-64 dBFS`), crossfading `30 ms` between the dry and denoised paths, both kept one frame behind so the delay stays a constant `10 ms` (decoded `100 ms` frames are whole RNNoise frames, so nothing extra is buffered). A new channel starts denoising until the floor is known. Measured on TTS speech with `-45 dBFS` noise and Robot: fan or hum `-49` → `-72 dBFS` in pauses, white hiss about `-8 dB`; clean sources and Plus sources with suppression on pass through bit-exact; cost `~1 ms` per `100 ms` frame per noisy speaker with an effect, `~0.01 ms` otherwise.
* **Denormal Guard (`ScopedFlushDenormals`):** Decode/effect/denoise and microphone DSP run with flush-to-zero (x86 `FTZ|DAZ`, ARM `FZ`) set only for their duration and then restored, since decaying filter and reverb states and RNNoise otherwise hit denormals in near-silence (measured up to `3x` slower on x86).
* **Effect Selection Per Channel:** `AudioStream::pushVoiceFrame` receives the speaker's effect (`PlusPlayerVoiceEffects` table in `PlaybackEngine`) and the listener's `disableOthersVoiceEffects` flag, and reads the stream's preset (`116`). Each `SpeakerChannel` keeps two `VoiceFxProcessor` slots (player effect, then stream preset) and rebuilds DX8 stream FX only when a value changes, so a mid-utterance change applies on the next frame without recreating the channel. A stream preset disables the stream's DX8 FX for that listener; the opt-out disables both.
* **Mic Monitor Chain:** `"Listen to my microphone"` encodes and decodes the processed mic like a real transmission and then runs the same listener chain as other players: the adaptive noise cleanup (with an effect or with `sound_noise_suppress`) and the effect the server reports in `PlusVoiceEffectState.current` (what others hear), then the clarity filter, audio leveler (`processListenerVoiceDsp`, shared with `AudioStream`) and loud voice protection, at `Master volume`. Its frames arrive every `100 ms` with the capture tick's jitter, so `40 ms` of silence is queued ahead of the first frame and again after a stall (`BASS_ACTIVE_STALLED`), which keeps BASS from running dry between frames (heard as small clicks); above `450 ms` queued a frame is dropped so clock drift cannot grow the delay.
* **Noise Suppression on Incoming Voices (`sound_noise_suppress`, `1.6.0+`):** The same `AdaptiveVoiceDenoiser` that cleans voices before an effect runs on every channel while the option is on (default on PC, off in the SDK); all voices get the constant `10 ms` frame delay. It tracks each 100 ms block's quietest 10 ms frame, leaving out digital silence (`≤ -90 dBFS`: decoder warm-up, concealment, a sender's own suppression) and the first packet of the utterance. It denoises until `500 ms` of sound are known, keeps denoising while the floor of the last `500 ms` is above `-58 dBFS`, and passes through (with a `30 ms` crossfade) once the floor of the last `3 s` drops below `-64 dBFS`. Each utterance starts on a fresh channel, so a single quiet frame at its start used to pin the 3 s floor low and leave a noisy voice unfiltered for its first seconds. A fresh RNNoise model also needs about `2 s` of a voice to remove its noise fully (measured: `-38 dBFS` fan noise comes out near `-54 dBFS` in the first `100 ms`, `-67`…`-75` in the first second, `-84` after `2 s`), and the model left by an utterance is tuned to speech, which is worse. So when a channel is freed its denoiser is parked (per stream, up to `32` speakers, `10 min`) together with the last `500 ms` of that speaker's background noise (frames within `4 dB` of the floor, kept while denoising); the next utterance restarts RNNoise and runs the saved noise through it first (output discarded, `~5 ms` of CPU), which takes a test voice's first `300 ms` of noise from `-59` to `-78 dBFS` and also drops the frame the old model held. `Speaker ended` logs the cleaned share (`denoise=`).
* **Audio Leveler (`sound_balancer`):** Per voice and on the monitor: RMS detector (`10 ms` attack, `250 ms` release) aiming at `-18 dBFS` with `-6`…`+9 dB` of gain, blended to unity for room noise below `-50`…`-40 dBFS`. The gain is computed every `32` samples, glides there (`5 ms` down, `120 ms` up) and is ramped per sample, so it never steps; the listener DSP ends in a `tanh` shoulder from `0.70` to `0.95` of full scale instead of a hard clip. (Before, an average-magnitude envelope with a `0.04` gate made the gain jump from `1.0` to `2.8` in one sample at every crossing, heard as clicks, and its `0.25` target clipped loud voices before loud voice protection could act.)
* **Loud Voice Protection (`LoudVoiceGuard`, `sound_loud_guard`, `1.6.0+`):** The last stage before `StreamPutData` on every channel (after effects, clarity filter, leveler, occlusion and realistic 3D) and on the mic monitor. It measures the RMS of each `5 ms` block of the frame about to play (instant rise, `40 ms` decay), so a blast is caught inside its own block without added latency, and applies a soft-knee curve (threshold `-10 dBFS`, knee `4 dB`, ratio `10:1`) with a smooth gain (one-pole, `2 ms` attack, `300 ms` release) that heads for the lower of the current and the next block's target, so it is already down when a loud block starts (a fast gain step on the loud audio itself is heard as a click); a `tanh` shoulder from `0.70` to `0.95` of full scale rounds off what slips through. Measured on TTS speech: clean speech up to `-1 dBFS` peak is reduced by `0.02 dB` on average (`0.6 dB` on the loudest syllable); speech clipped by `+10`…`+30 dB` drops `4`…`8 dB` and ends near the level of loud clean speech; a full-scale square wave drops `9 dB`. The largest reduction per utterance is logged in `Speaker ended` (`loudGuard=`).
* **Recent Speakers (`RecentSpeakerLog`, `1.6.0+`):** `PlaybackEngine::tick` feeds the active speaker list into a 10-entry, newest-first log (entries expire `10 min` after last heard; the `"Player <id>"` placeholder of unknown names is skipped; once a second each idle entry compares its stored name with the name the game now reports for that id to mark players who left). `recentSpeakersSnapshot()` returns a copy plus a generation that changes only on redraw-worthy changes; `resetAll()` (session end) clears it.
* **Voice Keys Box (`KeyStreamInfo`, `1.6.0+`):** `VoiceClient::sendKeyEvent` remembers each press and the speaker streams active at that moment; `PlusSpeakerStreams` updates within `1.2 s` attribute the streams added since then to that key (the latest press replaces older associations; names and kinds are refreshed from later updates), and a press that added nothing becomes *no voice channel* (not while server-muted). It is per session and works with `SvBindKeyToStream` and with scripts that attach the speaker in `OnPlayerActivationKeyPress`.
* **Voice Detection Talk Mode (`TalkMode::VoiceActivation`, PC and SDK):** RNNoise's per-frame speech probability (from the `Noise suppression` model, or an analysis-only model when suppression is off) feeds `VoiceActivityGate`: a frame counts as speech when probability `≥ 0.90 - 0.55·s` and level (including mic gain) `≥ -30 - 30·s dBFS` (`s` = sensitivity / 100); two consecutive frames open it and `300` frames (`3 s`; `60` frames / `600 ms` before `1.7.0`) without speech close it. `evaluateActivationKeys` treats the open gate as a physical press of the key chosen for this server (nothing when none is chosen or the server did not register it; no automatic pick since `1.7.0`, the PC stores it per server under `[voice_activation_key]`), only when the server allows voice detection for this player (`talkModes & 4`), never while server-muted (a `releasekeys` mute latch is released when the speech ends or, since `1.7.0`, as soon as that mute ends while the player is still talking, so transmission resumes at once; `1.6.0` waited for a pause), and blocked by chat/dialogs like other keys (since `1.7.0` not by the `F11` menu, block reason `menu_open`, which still blocks the physical keys). Since `1.7.0` any physically held activation key, the voice key included, pauses it (the voice key follows the physical keys, a voice-only hold is released with reason `voice_detection_paused_by_held_key`, and the gate is kept reset until `500 ms` after the key is let go, so only new speech presses the voice key again), and each evaluation sends its releases before its presses, so scripts that serve one key at a time never keep a key they ignored. While closed, the last `150 ms` of processed mic audio is kept; on a voice-started transmission it goes into the TX ring first and encoding waits `150 ms`, so the server has processed the key press (a main-thread event) before the first frames reach its voice worker. The TX ring holds `600 ms`. No beeps in this mode.
* **Microphone Beep (`micro_beep`):** Two `55 ms` tones a fifth apart (`880`/`1320 Hz`, `-16 dBFS`, `6 ms` ramps) played on a dedicated local BASS push stream at `Master volume` on each change of the transmit state (also for server-forced recording), restarting the stream to drop a beep still queued and following it with `250 ms` of silence. The stream uses the same `200 ms` playback buffer as the voice streams: a buffer as short as BASS's update period cannot be refilled in time and the output keeps repeating the beep. Never encoded or sent.
* **Radio Clicks:** A freshly created `SpeakerChannel` on a clicks-enabled stream queues a `45 ms` key-up chirp before its first voice frame; `tickLocked` queues a `150 ms` squelch tail once `> 250 ms` pass without packets (the same gap that starts a fresh channel). Both are generated once (deterministic, `-13`/`-15 dBFS` peaks) and pushed into the speaker's own BASS stream, so they follow its volume, pan, distance, and DX8 effects.
* **RNNoise (`tag v0.1.1`, BSD-3-Clause):** With `micro_noise_suppress` on, captured PCM passes the `80 Hz` high-pass and then RNNoise in `480`-sample (`10 ms`) frames, replacing the former RMS gate (the limiter and gain stages are unchanged). Capture blocks have arbitrary sizes, so one frame is buffered on top of RNNoise's own one-frame delay (`20 ms` total). The model is created lazily and reset whenever suppression is turned off. Measured: `~1 ms` per `100 ms` of audio (`~1%` of one core while the microphone is open); `-43 dB` on fan-like noise, `~7 dB` on keyboard clicks. MSVC builds compile generated copies of `celt_lpc.c` / `pitch.c` with RNNoise's VLAs mapped to `_alloca` (submodule untouched).

### Universal SA-MP Bridge & `ProxyRakClient`
`VersionDetector` pairs `samp.dll` PE `TimeDateStamp` and `AddressOfEntryPoint` across all 7 official PC builds (`SampBridge` wraps `CNetGame::m_pRakClient` with `ProxyRakClient` at `+0xDDE` inside a heap block with `+0` shadow RakPeer vtable rather than patching `.text`):

| Version | EntryPoint RVA | PE TimeDateStamp | Strategy |
| :--- | :---: | :---: | :--- |
| **0.3.7-R1** | `0x31DF13` | `0x5542F47A` | Verified per-field `SampLayout` + `SetCursorMode` (`0x9BD30`) |
| **0.3.7-R2** | `0x3195DD` | `0x59C30C94` | Verified per-field `SampLayout` + `SetCursorMode` (`0x9BDD0`) |
| **0.3.7-R3 / R3-1** | `0x0CC4D0` | `0x5C0B4243` | Verified per-field `SampLayout` + `SetCursorMode` (`0x9FFE0`) |
| **0.3.7-R4** | `0x0CBCB0` | `0x5DD606CD` | Verified per-field `SampLayout` + `SetCursorMode` (`0xA0720`) |
| **0.3.7-R4-2** | `0x0CBCD0` | `0x6094ACAB` | Verified per-field `SampLayout` + `SetCursorMode` (`0xA0750`) |
| **0.3.7-R5-1 / R5-2 (incl. R5-2-MP)** | `0x0CBC90` | `0x6372C39E` | Verified per-field `SampLayout` + `SetCursorMode` (`0xA06F0`) |
| **0.3.DL-R1 (incl. DL-R1-2-MP)** | `0x0FDB60` | `0x5A6A3130` | Verified per-field `SampLayout` + `SetCursorMode` (`0xA0530`) |

Unknown client binaries fail closed cleanly; `SetCursorMode(game, 3, FALSE)` unlocks the cursor without `DISCL_EXCLUSIVE`, preserving `VK_LWIN`/`Alt+Tab` and original `CWndProc` chains.

### HUD Rendering, Isolation & Shutdown
* **Overhead 3D Anchoring & Speaker List:** Tracks `CPed::GetBonePosition(8)` (`+ dist * 0.0475 + 0.2`) and `sa-mp.cfg` `fontsize`, positioning icon bottom at `nameTop - 3 px - overhead_icon_height * distScale` (`30 m` visibility when nametag + LOS pass). Local speaker row uses `PlusSpeakerStreams` (`106`), always displaying `positional` streams and showing `global` streams only while also attached as listener.
* **Session Log Classification (`1.6.0+`):** On startup, a previous session log without the clean closing line is scanned (whole file, `256 KB` chunks) for an `] [ERR:` line: with one it becomes `[ERROR] sampvoice_plus_v<ver>_log_<N>.txt` as before; without, it is replaced like a cleanly closed log (an other-version log is deleted), since nothing in it explains the abrupt end. Clean exits with errors are still archived as `[ERROR]`.
* **Game Freeze Watchdog (`1.6.0+`, PC):** The render hook counts drawn frames and records the game thread id; the audio thread checks every `250 ms` and counts stopped time only while the game window is not minimized and is in front or flagged by `IsHungAppWindow` (GTA stops drawing whenever it is not in front). After `5 s` (`WRN`) and `30 s` (`ERR`) it suspends the game thread just long enough to read its context and copy up to `4 KB` of stack (no locks taken while suspended), then logs `EIP` as `module+offset` and up to `10` stack values that point into executable images right after a `CALL` (an approximate call stack). Resuming logs the stopped time. From `3 s` of counted stop, `VoiceClient` pauses its UDP timers: control packets are read on the game thread, so `PluginInit` cannot arrive and the voice handshake would otherwise be reported as *UDP unreachable*.
* **Singleplayer Isolation & Safe Exit:** Polls up to `10 s` (`250 ms` steps) for valid `samp.dll`/`samp.asi`; exits creating zero files, hooks, mutexes, or audio threads if absent. On SA-MP sessions, low-priority background `[INF:mods]` inspects loaded modules and detours; `DllMain(DLL_PROCESS_DETACH)` flushes logs lock-safely via `try_lock` + `WriteFile` and prunes `[ERROR]` crash logs down to the 10 newest.
* **UI Authoring Rule (`MenuLayout`):** Any layout/list dimension routes through `MenuLayout` (`flexWidth`, `flexRows`, `distributeHeights`, `columnSeparator`) instead of fixed pixels so multi-language content never overflows.

### Mobile C SDK (`libsvplus_mobile.so`)
*For step-by-step launcher integration snippets, thread contract tables, and platform limits, see **[Android Launcher Integration Guide](android-integration.md)**.*
* **Threading Model:** `svp_create()` spawns the dedicated `10 ms` audio thread (`CaptureEngine`, `VoiceClient`, `PlaybackEngine`) independently of the game loop. All host game-world/control callbacks (`send_control`, `get_camera`, `get_local_ped_position`, entity positions, optional LOS occlusion, and `decode_text`) run strictly inside `svp_frame()` on the single game thread (with exceptions only for `get_bass_proc` during `svp_create()` and thread-safe `log`). Incoming RakNet `222` control packets and player names pushed from other threads (`svp_on_control_packet()`, `svp_set_player_name()`, `svp_clear_player()`) are queued and applied inside `svp_frame()`.
* **Handshake & Capability Flag:** `svp_build_join_payload()` emits `ConnectPacket` (`version = 11`) + `'SVP1'` advertising `AdaptiveJitter | Telemetry | Mobile | VoiceEffects | RadioClicks`, allowing servers to distinguish mobile SDK clients via `SV_CAP_MOBILE` and `SV_STAT_MOBILE_PLAYERS` while falling back to `v11` on legacy servers cleanly. `svp_build_join_rpc()` (`1.5.0+`) builds the complete outgoing `RPC 25` byte buffer directly from `rpc_in` (`rpc_in_bits`), scanning whole bytes for any prior byte-aligned `0xDEADBEEF` (`EF BE AD DE`) trailer and replacing it cleanly (or zero-padding any partial trailing MSB-packed byte before appending the Plus trailer), supporting in-place output (`out_buf == rpc_in`).
* **Frame Watchdog & Toggle Clear:** While `connected == true` and at least one `svp_frame()` has run (`lastFrameMs > 0`), `audioThreadMain` monitors `(now - lastFrameMs) > 1000 ms`. On stall detection it sets `frameStalled`, resets key input state and latched toggle keys (`clearToggleLatches()`), blocks capture with `"frame_stalled"`, deafens playback (`refreshPlaybackDeafen`), and logs once; when `svp_frame()` resumes it clears `frameStalled`, restores playback (while honoring any independent `svp_set_suspended(1)`), and drains the queued `ReleaseKey` immediately without re-latching toggle transmission.
* **Config V2 & Recent Speakers (`1.6.0`):** `svp_config_t` keeps its `32`-byte V1 boundary; `disable_others_effects`, `loud_guard` (default `1`), `realistic_3d` and `mic_beep` follow it, and callers passing an older `struct_size` get the defaults for the missing fields. `svp_get_recent_speakers()` copies `RecentSpeakerLog` with `seconds_ago` computed at call time and the log generation. Voice detection follows it too (`voice_activation_sensitivity`, `voice_activation_key`; `talk_mode = SVP_TALK_MODE_VOICE`), with `svp_status_t.voice_detection_allowed`, `voice_detected` and `voice_activation_key` after `mic_monitor`.
* **Status V2 (`audio_ready`) & Derived Camera `up`:** `svp_get_status()` validates against the fixed V1 boundary `kStatusV1Size = offsetof(svp_status_t, speakers_generation) + sizeof(uint64_t)` (`168` bytes) and writes trailing `audio_ready` (`MobileBassLibrary::isAudioReady()`) only when callers supply the V2 size. `MobileGameState::getCameraBasis()` accepts zero-length (`< 1e-3`) `up` vectors and computes `normalize(Z - (Z . front) * front)` with pitch guard (`|front.z| > 0.999` falling back to last valid `up` or `(0, 1, 0)`).
* **Launcher-Owned BASS:** Never invokes `BASS_Init`; uses `host->get_bass_proc` when supplied or `dlopen("libbass.so")` (trying `RTLD_NOLOAD` first to reuse the launcher's handle), logging refused DX8 FX once per effect type while keeping audio active.
* **Symbol Isolation & 16 KB ELF Pages:** Built with `ANDROID_STL=c++_static`, hidden visibility, linker version script exporting strictly `svp_*`, `-Wl,--exclude-libs,ALL` (preventing `libopus` symbol collisions with launcher dependencies), and `-Wl,-z,max-page-size=16384`.

---

## 5. Comparison Notes

Detailed technical backing for the feature comparison table in the root [README](../README.md#comparison-sampvoice-implementations):

1. **Protocol & 4.x compatibility:** CyberMor 4.x clients send `0xDEADC0DE` (`v4` only) and are incompatible with `v11`; SampVoice Plus servers accept both `v11` (CyberMor 3.x, AmyrAhmady, Android launchers) and `v12` (`SVP1`) simultaneously while rejecting `v4`.
2. **Server targets:** Ships both an open.mp native component and a SA-MP plugin for `0.3.7-R2`, `0.3.7-R3`, and `0.3.DL-R1` (32-bit Windows & Linux).
3. **PC client coverage:** Strictly matches PE `TimeDateStamp` + `AddressOfEntryPoint` across `0.3.7-R1` through `0.3.7-R5-2-MP`, `0.3.DL-R1`, and open.mp launcher in a single `.asi`.
4. **External relay process:** CyberMor 4.x requires running a separate `voice` process; other implementations integrate UDP forwarding directly.
5. **Client dependencies:** Legacy 3.x/4.x and AmyrAhmady require external `bass_fx.dll` and loose assets; Plus bundles everything into `sampvoice.asi`.
6. **Installer:** Guided 15-language Inno Setup installer with SHA-256 backup and restore manifest.
7. **Anti-cheat safety:** Leaves `samp.dll` machine code unpatched (`Present`/`Reset` Direct3D 9 hooks + `ProxyRakClient`).
8. **`Pawn.RakNet` / `YSF` coexistence:** Upstream 3.x and 4.x keep a permanent `GetRakServerInterface` hook; open.mp components do not use it; Plus removes its one-shot hook immediately after binding.
9. **Network configuration:** 3.x uses an ephemeral port (`sv_voice_port` never released in 3.x binaries); 4.x supports `voice_port` & `voice_host`; AmyrAhmady exposes `sampvoice.port`; Plus configures both `sampvoice.port` and `sampvoice.bind`, failing fast on invalid config.
10. **Flood defense:** Per-player UDP voice bucket (`30 pkt/s`, burst `10`) plus isolated control buckets.
11. **Lifecycle safety:** 3.x and AmyrAhmady use raw pointers leaking on GMX; 4.x uses pool IDs without AMX ownership; Plus pairs generational handles with `ownerAmx` cleanup.
12. **`y_hooks` interoperability:** 3.x caches `AmxLoad` indices only with `SV_VOID: void:`; 4.x/AmyrAhmady keep `void:` forwards; Plus uses empty `SV_VOID:` + cached runtime `amx_FindPublic`.
13. **Stream icons:** `SvSetIcon` in 4.x takes custom PNGs; `SvStreamSetIcon` in Plus (`v12`) selects 7 built-in SVG/PNG sprites.
14. **Mute & listener controls:** 3.x/AmyrAhmady offer mic mute; 4.x offers `SvEnableListener`/`SvEnableSpeaker`; Plus offers global listener toggle, timed key-releasing mic mutes, and per-pair muting.
15. **World filtering:** 3.x/4.x check streamed-in & distance only; AmyrAhmady checks interior/VW without spectate tracking; Plus filters interior, VW, and active spectate target.
16. **Stuck speaker guard:** Legacy 3.x/AmyrAhmady have known stale entries; 4.x clears on `OnStopStream`; Plus enforces a **1 s (`1000 ms`) active-speaker display hold**, **5 s idle BASS channel free**, and disconnect/deferred detach cleanup.
17. **`PlayAudioStream` stereo:** 3.x/AmyrAhmady/4.x mutate BASS globals (`GVOL_STREAM`, `BUFFER`, etc.); Plus leaves `BASS_Init` and globals untouched.
18. **UI translations:** 3.x/AmyrAhmady are Russian-only; 4.x has 5 languages (`en` + `.txt`); Plus embeds 15 languages with real-time switching.
19. **DSP effects:** All 9 DX8 audio filters via `SvEffectCreate*` and live `SvEffectUpdate*`.
20. **Client UX:** Configurable hotkey, 9-state F11 diagnostics + RTT, 2 s mic hot-plug detection, PTT + Toggle modes.
21. **Recovery pipeline:** 3.x/AmyrAhmady decode FEC and drop late frames; 4.x uses ring + FEC + PLC; Plus pairs a `35 ms` `SpeakerJitterBuffer`, Opus FEC, 4800-sample PLC, and adaptive `1..4`-frame prebuffer.

---

## 6. Windows Installer Internals (`SampVoicePlus.iss`)

* **Release Check (`1.7.0+`):** `InitializeSetup` (interactive runs only) sends one `GET` for `releases/latest` through `WinHttp.WinHttpRequest.5.1` with redirects disabled and `2.5 s` timeouts, takes the version from the `Location` header (`.../releases/tag/vX.Y.Z`) and compares it with `CompareNumericVersions`. A newer release shows a `TaskDialogMsgBox` (**Open the download page** closes setup after `ShellExec`; **Install X.Y.Z anyway** continues). Any error is only logged. The PC client does the same once per game session on a detached thread (`platform::UpdateChecker`, WinHTTP, `20 s` after start, `5 s` timeouts, TLS 1.2/1.3 requested for Windows 7/8) and logs `Update available` / `Up to date` / `Update check skipped`.
* Installs `sampvoice.asi` alongside Ultimate ASI Loader (`dinput8.dll`, verified against expected SHA-256 `73D6DB0481AF99B8481E8E6A685DD385E5A3E0E10518BFE97A993F7F368667EB`) when no ASI loader exists.
* Registers under AppId `{8F3B4D21-7C9E-4A52-B108-6E4F9D2C51A7}_is1`, placing `unins000.*`, `manifest.ini`, and `THIRD-PARTY-NOTICES.txt` in `<GTA>\sampvoice-plus\` and `Uninstall SampVoice Plus.lnk` in the GTA root.
* **Legacy Handling:** Detects manual files (`sampvoice.asi`, `scripts\sampvoice*.asi`, `sampvoice\`, `bass_fx.dll`) or legacy setup AppId `{01EA93A6-5255-44FE-ADB9-FDC3EFE89675}_is1`. Default **Backup** mode copies exclusive legacy files (preserving shared `bass.dll`, `vorbisFile.dll`, `vorbisHooked.dll`) into `sampvoice-plus\backup\` and silently invokes the legacy uninstaller so it cannot remove Plus later; uninstalling Plus restores the backed-up legacy client cleanly.

---

## 7. Build & CI Notes

* **Windows (`build_msvc.bat` & CI):** 32-bit `Win32` MSVC static CRT (`/MT`), zero dynamic runtime checks, and optional Inno Setup installer. The demo filterscript (`filterscripts/FS_SampVoicePlus_Demo.pwn` and its pre-compiled `.amx`) is versioned directly in the repository and copied as-is into the Windows and Linux server packages.
* **Linux (`debian:bullseye`, `-m32`) & Dual-Platform CI:** Produces `sampvoice.so` for SA-MP & open.mp targeting `glibc <= 2.31` with hidden symbol exports, and runs 45 s SA-MP `0.3.7-R2` + `Pawn.RakNet` + `0.3.DL-R1` smoke tests against the compiled server plugin.
