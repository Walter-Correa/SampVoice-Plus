/*
 * SampVoice Plus - Mobile Client C SDK
 *
 * Threading & memory ownership summary:
 * - Every input/output struct starts with `uint32_t struct_size` initialized by the caller
 *   to `sizeof(the_struct)` (must be at least the V1 size of that struct) for binary
 *   compatibility across SDK header revisions.
 * - For array parameters (`svp_set_player_entries`, `svp_get_speakers`, `svp_get_recent_speakers`, `svp_get_my_streams`),
 *   element 0's `struct_size` defines the element byte stride used to step all elements.
 *   When a caller supplies a struct larger than known by this library, trailing bytes beyond
 *   what this library recognizes are left untouched and output `struct_size` reports bytes written.
 * - Host callbacks (`send_control`, `get_camera`, `get_local_ped_position`, optional entity/LOS
 *   queries, and `decode_text`) are invoked strictly inside `svp_frame()` on the single game thread.
 *   Exceptions:
 *   - `get_bass_proc`: invoked on the background audio thread during `svp_create()`.
 *   - `log`: may be invoked from internal background audio/network threads or the game thread.
 *   - Managed / single-thread FFI hosts (Java/JNI without thread attach, LuaJIT FFI, C#):
 *     leave BOTH `get_bass_proc` and `log` as NULL to avoid cross-thread callback invocation.
 * - Host callbacks must NEVER throw C++ exceptions or `longjmp` across the SDK boundary
 *   (mark C++ callbacks `noexcept`; wrap Lua/FFI callbacks in `pcall`).
 * - Pointer tags (Android 11+ / `targetSdkVersion >= 30`): native heap allocations (`malloc`,
 *   `std::vector`, etc.) carry TBI top-byte tags (e.g. `0xB4...`) that truncate in 53-bit
 *   floating-point Lua/script numbers. Hosts passing addresses via floating-point numbers
 *   must copy data into a host-owned untagged buffer (`ffi.new` + `ffi.copy`).
 * - `svp_create()` starts a single background audio thread per process; attempting a second
 *   concurrent `svp_create()` returns `SVP_ERR_STATE`.
 * - Caller-supplied buffers (`out_buf`, `out_keys`, `out_status`, `out_speakers`,
 *   `out_streams`) are owned by the caller and written synchronously before return.
 */

#ifndef SVPLUS_MOBILE_H
#define SVPLUS_MOBILE_H

#include <stddef.h>
#include <stdint.h>

#ifndef SVP_API
#  if defined(_WIN32) || defined(__CYGWIN__)
#    if defined(SVPLUS_MOBILE_EXPORTS)
#      define SVP_API __declspec(dllexport)
#    elif defined(SVPLUS_MOBILE_IMPORTS)
#      define SVP_API __declspec(dllimport)
#    else
#      define SVP_API
#    endif
#  elif defined(__GNUC__) && __GNUC__ >= 4
#    define SVP_API __attribute__((visibility("default")))
#  else
#    define SVP_API
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SVP_API_VERSION             1u

#define SVP_JOIN_PAYLOAD_SIZE       16u
#define SVP_MAX_NAME_BYTES          128u
#define SVP_MAX_STREAM_NAME_BYTES   128u
#define SVP_MAX_ENDPOINT_BYTES      128u
#define SVP_MAX_STREAM_TAGS         8u
#define SVP_MAX_PLAYERS             1004u
#define SVP_INVALID_OBJECT_ID       0xFFFFu

typedef int32_t svp_result_t;

enum {
    SVP_OK              = 0,
    SVP_ERR_INVALID_ARG = -1,
    SVP_ERR_STATE       = -2,
    SVP_ERR_BUFFER      = -3,
    SVP_ERR_MEMORY      = -4,
    SVP_ERR_INTERNAL    = -5,
    SVP_ERR_UNAVAILABLE = -6
};

/* Talk modes. Push-to-talk always works; the others only where the server allows them for this
 * player (svp_status_t.toggle_allowed / voice_detection_allowed), otherwise the SDK uses push-to-talk
 * without changing the host's saved choice. */
enum {
    SVP_TALK_MODE_PUSH_TO_TALK = 0,
    SVP_TALK_MODE_TOGGLE       = 1,
    SVP_TALK_MODE_VOICE        = 2  /* Since 1.6.0: voice detection holds a registered key while the player
                                       speaks (RNNoise speech detection, released 3 s after the last word;
                                       600 ms before 1.7.0) */
};

enum {
    SVP_BLACKLIST_SCOPE_SERVER = 0,
    SVP_BLACKLIST_SCOPE_ALL    = 1
};

enum {
    SVP_VOICE_STATE_OK          = 0,
    SVP_VOICE_STATE_NO_MICRO    = 1,
    SVP_VOICE_STATE_CANNOT_HEAR = 2
};

enum {
    SVP_STREAM_KIND_GLOBAL     = 0,
    SVP_STREAM_KIND_POSITIONAL = 1
};

enum {
    SVP_ICON_SPEAKER   = 0,
    SVP_ICON_RADIO     = 1,
    SVP_ICON_PHONE     = 2,
    SVP_ICON_MEGAPHONE = 3,
    SVP_ICON_POLICE    = 4,
    SVP_ICON_ADMIN     = 5,
    SVP_ICON_GLOBAL    = 6
};

/* Player voice effect presets (Since 1.6.0; values match the server's SV_VOICE_EFFECT_*). */
enum {
    SVP_VOICE_EFFECT_NONE       = 0,
    SVP_VOICE_EFFECT_ROBOT      = 1,
    SVP_VOICE_EFFECT_RADIO      = 2,
    SVP_VOICE_EFFECT_TELEPHONE  = 3,
    SVP_VOICE_EFFECT_MEGAPHONE  = 4,
    SVP_VOICE_EFFECT_CAVE       = 5,
    SVP_VOICE_EFFECT_HALL       = 6,
    SVP_VOICE_EFFECT_ALIEN      = 7,
    SVP_VOICE_EFFECT_MUFFLED    = 8,
    SVP_VOICE_EFFECT_DEEP       = 9,
    SVP_VOICE_EFFECT_HIGH       = 10,
    SVP_VOICE_EFFECT_MONSTER    = 11,
    SVP_VOICE_EFFECT_CHIPMUNK   = 12,
    SVP_VOICE_EFFECT_DEMON      = 13,
    SVP_VOICE_EFFECT_GIANT      = 14,
    SVP_VOICE_EFFECT_GHOST      = 15,
    SVP_VOICE_EFFECT_UNDERWATER = 16,
    SVP_VOICE_EFFECT_CYBORG     = 17,
    SVP_VOICE_EFFECT_ASTRONAUT  = 18,
    SVP_VOICE_EFFECT_COUNT      = 19
};

enum {
    SVP_LOG_DEBUG = 0,
    SVP_LOG_INFO  = 1,
    SVP_LOG_WARN  = 2,
    SVP_LOG_ERROR = 3
};

typedef struct svp_session svp_session_t;

typedef struct svp_host_t {
    uint32_t struct_size;
    void*    user;

    /**
     * Mandatory. Queued outgoing control packets (`222` + header + payload) are
     * delivered strictly on the game thread inside `svp_frame()` via RakNet
     * HIGH_PRIORITY, RELIABLE, ordering channel 0.
     */
    void (*send_control)(void* user, const uint8_t* bytes, uint32_t size);

    /**
     * Mandatory. Camera world pos, normalized forward, and normalized up vectors (game thread only).
     * Since 1.5.0: `up` may be `(0, 0, 0)` to let the SDK derive orthogonal `up` from `front`
     * and world `+Z` (falling back to the last valid `up` or `(0, 1, 0)` near vertical pitch);
     * `front` remains mandatory and unit-length.
     */
    int32_t (*get_camera)(void* user, float pos[3], float front[3], float up[3]);

    /** Mandatory. Local player ped world coordinates (game thread only). */
    int32_t (*get_local_ped_position)(void* user, float pos[3]);

    /** Optional. Remote streamed-in player world coordinates (game thread only). */
    int32_t (*get_player_position)(void* user, uint16_t player_id, float pos[3]);

    /** Optional. Vehicle world coordinates (game thread only). */
    int32_t (*get_vehicle_position)(void* user, uint16_t vehicle_id, float pos[3]);

    /** Optional. Global object world coordinates (`CreateObject`, game thread only inside `svp_frame()`). */
    int32_t (*get_object_position)(void* user, uint16_t object_id, float pos[3]);

    /** Optional. Returns non-zero if local player is currently occupying `vehicle_id` (game thread only inside `svp_frame()`). */
    int32_t (*is_local_in_vehicle)(void* user, uint16_t vehicle_id);

    /**
     * Optional. World line-of-sight check for voice occlusion (game thread only inside `svp_frame()`).
     * `ignore_object_id` is `SVP_INVALID_OBJECT_ID` when no target object should be excluded.
     * Note: playback core already pulls the ray target back `0.5 m` in front of the sound origin;
     * hosts that cannot exclude `ignore_object_id` should test buildings only when
     * `ignore_object_id != SVP_INVALID_OBJECT_ID`.
     * If omitted (NULL), wall voice occlusion stays disabled.
     */
    int32_t (*is_line_of_sight_clear)(void* user, const float from[3], const float to[3], uint16_t ignore_object_id);

    /**
     * Optional. Custom BASS symbol lookup (for statically linked or renamed BASS libraries).
     * Invoked on the background audio thread during `svp_create()`.
     * If omitted (NULL), the library tries `dlopen("libbass.so", RTLD_NOLOAD)` then `dlopen("libbass.so")` + `dlsym`.
     */
    void* (*get_bass_proc)(void* user, const char* symbol_name);

    /**
     * Optional. Converts legacy server stream/control text and player names to NUL-terminated UTF-8.
     * Invoked strictly on the game thread inside `svp_frame()`.
     * Returns non-zero on success; if omitted or returning 0, ISO-8859-1 -> UTF-8 fallback is used.
     */
    int32_t (*decode_text)(void* user, const uint8_t* raw, uint32_t len, char* out_utf8, uint32_t out_cap);

    /**
     * Optional. Log sink callback (`SVP_LOG_*`).
     * WARNING: May be invoked from internal background audio or network threads as well as the game thread.
     * If omitted (NULL), logs go to Android logcat (on Android targets).
     */
    void (*log)(void* user, int32_t level, const char* message);
} svp_host_t;

typedef struct svp_config_t {
    uint32_t struct_size;
    uint8_t  sound_enable;         /* 0 or 1 (default 1) */
    int32_t  sound_volume;         /* 0..100 (default 100) */
    int32_t  local_volume;         /* 0..200 (default 100) */
    int32_t  global_volume;        /* 0..200 (default 100) */
    uint8_t  sound_balancer;       /* 0 or 1 (default 0) */
    uint8_t  sound_filter;         /* 0 or 1 (default 0) */
    uint8_t  micro_enable;         /* 0 or 1 (default 1) */
    int32_t  micro_gain;           /* 0..200% (default 100) */
    uint8_t  micro_noise_suppress; /* 0 or 1 (default 1) */
    uint8_t  talk_mode;            /* SVP_TALK_MODE_* (default PUSH_TO_TALK) */
    uint8_t  deafened;             /* 0 or 1 (default 0) */
    uint32_t disable_others_effects; /* 0 or 1 (default 0): hear other players without their voice effects
                                        or the server's stream effects (Since 1.6.0) */
    uint8_t  loud_guard;           /* 0 or 1 (default 1): loud voice protection, a per-voice limiter that holds
                                      shouting, clipping microphones and loud music near a loud-speech level (Since 1.6.0) */
    uint8_t  realistic_3d;         /* 0 or 1 (default 0): headphone 3D, muffles voices behind the camera and far
                                      away and widens left/right panning (Since 1.6.0) */
    uint8_t  mic_beep;             /* 0 or 1 (default 0): short local beep when the microphone starts and stops
                                      transmitting, never sent to other players (Since 1.6.0) */
    uint8_t  listener_noise_suppress; /* 0 or 1 (default 0 in the SDK, 1 on PC): RNNoise on incoming voices that
                                      carry background noise; clean voices pass untouched (~1 ms of CPU per
                                      100 ms per noisy speaker on a desktop, more on phones) (Since 1.6.0) */
    int32_t  voice_activation_sensitivity; /* 0..100 (default 50): SVP_TALK_MODE_VOICE sensitivity; higher opens on
                                      quieter speech, lower ignores more background noise (Since 1.6.0) */
    uint8_t  voice_activation_key; /* Virtual-Key that SVP_TALK_MODE_VOICE holds when the server registered it;
                                      0 (default) = none chosen: voice detection waits. Keep one choice
                                      per server (Since 1.6.0; 1.6.0 held the first registered key on 0) */
    int32_t  voice_activation_hold_ms; /* 1000..5000 (default 3000): how long SVP_TALK_MODE_VOICE keeps the key
                                      after the last word (Since 1.8.0) */
    int32_t  ptt_release_delay_ms; /* 0..1000 (default 500): a key let go keeps transmitting this long so the
                                      last syllable is not cut (push-to-talk and touch keys in voice detection,
                                      never toggle) (Since 1.8.0) */
} svp_config_t;

typedef struct svp_player_entry_t {
    uint32_t struct_size;
    char     player_name[SVP_MAX_NAME_BYTES];
    char     server_endpoint[SVP_MAX_ENDPOINT_BYTES];
    uint8_t  scope;       /* SVP_BLACKLIST_SCOPE_* */
    uint8_t  muted;       /* 0 or 1 */
    int32_t  volume_pct;  /* 0..200 (100 = unity) */
} svp_player_entry_t;

typedef struct svp_status_t {
    uint32_t struct_size;
    uint8_t  connected;
    uint8_t  server_has_voice;
    uint8_t  voice_ready;
    uint8_t  mic_available;
    uint8_t  transmitting;
    float    input_level;  /* 0.0 to 1.0 */
    uint8_t  server_muted;
    uint8_t  toggle_allowed; /* 1 when SVP_TALK_MODE_TOGGLE works here (1.6.0+ servers decide per player) */
    uint8_t  nearby_list_enabled;
    uint8_t  occlusion_enabled;
    float    latency_ms;   /* < 0 (-1.0f) when unknown */
    char     server_endpoint[SVP_MAX_ENDPOINT_BYTES];
    uint64_t keys_generation;
    uint64_t speakers_generation;
    uint8_t  audio_ready;  /* 1 when initialized BASS output device has been found, 0 otherwise (Since 1.5.0) */
    uint8_t  mic_monitor;  /* 1 while the local microphone loopback monitor plays (Since 1.6.0) */
    uint8_t  voice_detection_allowed; /* 1 when the server allows SVP_TALK_MODE_VOICE for this player (Since 1.6.0) */
    uint8_t  voice_detected; /* 1 while voice detection hears speech (SVP_TALK_MODE_VOICE only) (Since 1.6.0) */
    uint8_t  voice_activation_key; /* Key voice detection holds while speech is heard; 0 = none, for example no
                                      key registered yet (SVP_TALK_MODE_VOICE only) (Since 1.6.0) */
    uint64_t key_channels_generation; /* Changes whenever svp_get_key_channels() may answer differently
                                      (a key used, server key bindings, remembered channels) (Since 1.8.0) */
    uint32_t talk_limit_ms;      /* Longest continuous transmission the server allows (SvSetPlayerMaxTalkTime);
                                    0 = no cap or older server (Since 1.8.0) */
    uint32_t mute_remaining_ms;  /* Time left in the current server mute; 0 when not muted, untimed or older
                                    server (Since 1.8.0) */
} svp_status_t;

typedef struct svp_voice_effect_state_t {
    uint32_t struct_size;
    uint8_t  supported;    /* 1 when the connected server replicates player voice effects */
    uint8_t  allowed;      /* 1 when the server lets this player choose a voice effect */
    uint8_t  locked;       /* 1 when the server forced current; the player cannot change it */
    uint8_t  current;      /* SVP_VOICE_EFFECT_* other players hear right now */
    uint8_t  selected;     /* Player's choice for this session (svp_set_voice_effect(), reset to none by the server when blocked) */
    uint8_t  requested;    /* Selection the server stored for this player */
    uint8_t  reserved[2];
    uint32_t allowed_mask; /* Bit N set = effect N unlocked for this player (NONE is always allowed) */
} svp_voice_effect_state_t;

/* What a voice key opens (Since 1.8.0, svp_get_key_channels / svp_set_remembered_key_channels). */
enum {
    SVP_KEY_CHANNELS_UNKNOWN = 0,  /* never used, no server binding, nothing remembered */
    SVP_KEY_CHANNELS_NONE    = 1,  /* used, opened no voice channel (a menu key, for example) */
    SVP_KEY_CHANNELS_LISTED  = 2   /* the channels below */
};
enum {
    SVP_KEY_SOURCE_USED       = 0, /* learned when the key was used in this session */
    SVP_KEY_SOURCE_SERVER     = 1, /* the server's SvBindKeyToStream bindings (1.8.0+ servers) */
    SVP_KEY_SOURCE_REMEMBERED = 2  /* given by the launcher with svp_set_remembered_key_channels() */
};
#define SVP_MAX_KEY_CHANNELS 8

typedef struct svp_key_channel_t {
    uint32_t color;        /* 0xAARRGGBB */
    uint8_t  positional;   /* 1 = local (distance-based) channel, 0 = global */
    char     name[SVP_MAX_STREAM_NAME_BYTES];
} svp_key_channel_t;

typedef struct svp_remembered_key_t {
    uint8_t           vk;
    uint8_t           no_channel;    /* 1 = used before and opened no voice channel */
    uint8_t           channel_count; /* 0..SVP_MAX_KEY_CHANNELS */
    svp_key_channel_t channels[SVP_MAX_KEY_CHANNELS];
} svp_remembered_key_t;

typedef struct svp_stream_tag_t {
    uint32_t color;        /* 0xAARRGGBB (HUD renders opaque alpha 255 and ignores top alpha bits) */
    char     name[SVP_MAX_STREAM_NAME_BYTES];
} svp_stream_tag_t;

typedef struct svp_speaker_info_t {
    uint32_t         struct_size;
    uint16_t         player_id;
    char             player_name[SVP_MAX_NAME_BYTES];
    char             stream_name[SVP_MAX_STREAM_NAME_BYTES];
    uint32_t         stream_color; /* 0xAARRGGBB (HUD renders opaque alpha 255 and ignores top alpha bits) */
    uint8_t          icon_id;      /* SVP_ICON_*; draw the speaker icon for any value you do not know (newer servers may add icons) */
    uint8_t          blocked;
    uint32_t         tag_count;
    svp_stream_tag_t tags[SVP_MAX_STREAM_TAGS];
} svp_speaker_info_t;

typedef struct svp_local_stream_t {
    uint32_t struct_size;
    uint32_t stream_id;
    uint32_t color;
    uint8_t  kind; /* SVP_STREAM_KIND_* */
    char     name[SVP_MAX_STREAM_NAME_BYTES];
} svp_local_stream_t;

typedef struct svp_tx_stats_t {
    uint32_t struct_size;
    uint32_t enc_errors;            /* Opus encode failures during last completed TX (Since 1.5.0) */
    uint64_t frames;                /* Encoded Opus frames sent in last completed TX (Since 1.5.0) */
    float    pre_peak_db;           /* Pre-DSP mic peak in dBFS, -INFINITY on silence (Since 1.5.0) */
    float    pre_rms_db;            /* Pre-DSP mic RMS in dBFS, -INFINITY on silence (Since 1.5.0) */
    float    post_peak_db;          /* Post-DSP mic peak in dBFS, -INFINITY on silence (Since 1.5.0) */
    float    post_rms_db;           /* Post-DSP mic RMS in dBFS, -INFINITY on silence (Since 1.5.0) */
    uint64_t tx_count;              /* Increments each time a microphone transmission ends (Since 1.5.0) */
    uint64_t watchdog_trigger_count;/* Total svp_frame() > 1 s watchdog triggers this session (Since 1.5.0) */
} svp_tx_stats_t;

/* "Recently talked" entry (Since 1.6.0) */
typedef struct svp_recent_speaker_t {
    uint32_t struct_size;
    uint16_t player_id;    /* Player id while last heard; check `connected` before using it */
    uint8_t  speaking;     /* 1 while this player is speaking now */
    uint8_t  blocked;      /* 1 when your player entries block this player */
    uint8_t  connected;    /* 0 once the player left (player_id may belong to someone else now) */
    uint8_t  reserved[3];
    uint32_t seconds_ago;  /* Seconds since this player was last heard (0 while speaking) */
    uint32_t stream_color; /* 0xAARRGGBB of the stream the player was last heard on */
    char     player_name[SVP_MAX_NAME_BYTES];
    char     stream_name[SVP_MAX_STREAM_NAME_BYTES];
} svp_recent_speaker_t;

/** Thread-safe. Returns the C API ABI version (`SVP_API_VERSION`). */
SVP_API uint32_t svp_get_api_version(void);

/** Thread-safe. Returns packed SampVoice Plus version (`MAJOR*10000 + MINOR*100 + PATCH`). */
SVP_API uint32_t svp_get_version(void);

/**
 * Any thread (game/launcher init). Creates the process-wide voice session and starts the
 * background 10 ms audio thread. Does NOT wait for BASS initialization (polls every 10 ms
 * until BASS is ready; check `svp_status_t.audio_ready`). The session and RPC 25 hook must
 * be installed BEFORE joining the server. Returns `SVP_ERR_STATE` if a session already exists.
 * `initial_config` may be NULL to use defaults.
 */
SVP_API svp_result_t svp_create(const svp_host_t* host,
                                const svp_config_t* initial_config,
                                svp_session_t** out_session);

/**
 * Caller must ensure no other `svp_*` call for `session` is running concurrently during
 * `svp_destroy()`, and no `svp_*` call is made for `session` after `svp_destroy()` begins.
 * Stops the audio thread, closes UDP and BASS capture/playback resources cleanly, clears
 * platform pointers, and frees the session. A subsequent `svp_create()` starts fresh.
 */
SVP_API void svp_destroy(svp_session_t* session);

/**
 * Any thread (typically RakNet thread). Writes the 16-byte SampVoice Plus RPC 25 join trailer
 * into `out_buf` and stores the server endpoint. `out_cap` must be >= `SVP_JOIN_PAYLOAD_SIZE`
 * (else `SVP_ERR_BUFFER`). Always pass the connected RakNet IPv4 address in network byte order
 * as `ipv4_net` (if `0`, `host` must be a numeric IPv4 string, not a hostname).
 * Handshake occurs only on outgoing join RPC 25; creating a session after joining takes effect
 * only after reconnecting. Prefer `svp_build_join_rpc()` when `svp_get_version() >= 10500`
 * unless the host guarantees no legacy `0xDEADBEEF` trailer is present in RPC 25.
 */
SVP_API svp_result_t svp_build_join_payload(svp_session_t* session,
                                            const char* host,
                                            uint32_t ipv4_net,
                                            uint16_t port,
                                            uint8_t* out_buf,
                                            uint32_t out_cap,
                                            uint32_t* out_len);

/**
 * Any thread (typically RakNet thread). Since 1.5.0 (check `svp_get_version() >= 10500`).
 * Builds the complete outgoing RPC 25 (PlayerConnect) payload: copies `rpc_in`
 * (`rpc_in_bits` long, as serialized by the game). If a byte-aligned legacy voice
 * signature (bytes EF BE AD DE) is present, the copy stops at its first occurrence
 * (that trailer is replaced, never duplicated); otherwise every byte is kept and the
 * last partial byte is zero-padded. The 16-byte Plus trailer from
 * svp_build_join_payload() is then appended (same side effects).
 * `out_buf` may be the same buffer as `rpc_in`. `*out_len` receives the byte length
 * (the required size when SVP_ERR_BUFFER is returned). `out_replaced_offset` is
 * optional: byte offset of the replaced trailer, or -1.
 */
SVP_API svp_result_t svp_build_join_rpc(svp_session_t* session,
                                        const char* host, uint32_t ipv4_net, uint16_t port,
                                        const uint8_t* rpc_in, uint32_t rpc_in_bits,
                                        uint8_t* out_buf, uint32_t out_cap,
                                        uint32_t* out_len, int32_t* out_replaced_offset);

/** Any thread (typically RakNet thread). Notifies the voice session when RakNet connection state starts or ends. */
SVP_API svp_result_t svp_set_connected(svp_session_t* session, uint8_t connected);

/**
 * Any thread (typically RakNet thread). Enqueues an incoming RakNet packet starting at ID `222`
 * to be processed in order inside `svp_frame()`. Sets `*out_consumed` to 1 if packet ID was
 * `222` (else 0). Call only when the outgoing RPC 25 for the current connection carried the Plus
 * trailer; otherwise forward `222` to the game / native voice. Internal queue holds up to 8192
 * packets / 4 MB; newer packets are dropped with a rate-limited warning if `svp_frame()` stalls.
 */
SVP_API svp_result_t svp_on_control_packet(svp_session_t* session,
                                           const uint8_t* data,
                                           uint32_t size,
                                           uint8_t* out_consumed);

/**
 * Single game thread only, once per frame (including loading screens).
 * Decodes pending player names via `decode_text`, applies queued incoming `222` control packets
 * in arrival order, drains outgoing control packets to `host->send_control`, and updates 3D
 * spatial snapshots and optional LOS occlusion.
 * If `svp_frame()` stops being called for > 1 s while connected, the SDK releases keys and pauses
 * voice until frames resume. Hosts should still call `svp_set_suspended()` in Activity lifecycle
 * pause/resume callbacks.
 */
SVP_API svp_result_t svp_frame(svp_session_t* session);

/**
 * Any thread. Stages a connected player's raw display name for deferred decoding and publication
 * on the game thread inside `svp_frame()`.
 */
SVP_API svp_result_t svp_set_player_name(svp_session_t* session, uint16_t player_id, const char* name);

/** Any thread. Stages removal of a disconnected player's cached name for `svp_frame()`. */
SVP_API svp_result_t svp_clear_player(svp_session_t* session, uint16_t player_id);

/** Any thread. Sets touch/button activation key state (`vk` Virtual-Key code, `down` 0 or 1). */
SVP_API svp_result_t svp_set_key_state(svp_session_t* session, uint8_t vk_code, uint8_t down);

/**
 * Any thread (non-blocking). Copies server-registered activation Virtual-Key codes (`AddKey`),
 * returning the active count in `out_count` and generation counter in `out_generation`.
 * `out_keys` may be NULL when `max_keys == 0` to query total count only.
 */
SVP_API svp_result_t svp_get_keys(svp_session_t* session,
                                  uint8_t* out_keys,
                                  uint32_t max_keys,
                                  uint32_t* out_count,
                                  uint64_t* out_generation);

/**
 * Any thread (non-blocking). Since 1.5.0.
 * Atomically snapshots server-registered activation Virtual-Key codes (`AddKey`) and their
 * active state (`1` while held in Push-to-Talk, latched in Toggle mode or held by voice detection; `0` when idle,
 * blocked, suspended, server-muted, or watchdog-stalled), returning total count (`out_count`)
 * and generation counter (`out_generation`, matching `svp_get_keys`).
 * Pass `max_keys == 0` with `out_keys`/`out_active` NULL to query count and generation only;
 * either `out_keys` or `out_active` may be NULL when querying only the other array.
 */
SVP_API svp_result_t svp_get_key_states(svp_session_t* session,
                                        uint8_t* out_keys,
                                        uint8_t* out_active,
                                        uint32_t max_keys,
                                        uint32_t* out_count,
                                        uint64_t* out_generation);

/**
 * Any thread (non-blocking). Since 1.8.0.
 * What voice key `vk_code` opens: learned when it was used in this session, else the server's key
 * bindings, else what the launcher remembered (svp_set_remembered_key_channels). `out_state` gets
 * SVP_KEY_CHANNELS_*, `out_source` SVP_KEY_SOURCE_*, `out_count` the channel count (copied up to
 * `max_channels`; `out_channels` may be NULL when `max_channels == 0`). Show a key in a "voice
 * detection key" list only when its state is SVP_KEY_CHANNELS_LISTED.
 */
SVP_API svp_result_t svp_get_key_channels(svp_session_t* session,
                                          uint8_t vk_code,
                                          svp_key_channel_t* out_channels,
                                          uint32_t max_channels,
                                          uint32_t* out_count,
                                          uint8_t* out_state,
                                          uint8_t* out_source);

/**
 * Any thread. Since 1.8.0.
 * Channels the launcher saved for the connected server in earlier sessions (keyed by
 * `svp_status_t.server_endpoint`), used for keys not used yet in this session. Call it after each
 * connection (and with `count == 0` to clear); save entries again when
 * `svp_status_t.key_channels_generation` changes, from svp_get_key_channels() results whose source
 * is SVP_KEY_SOURCE_USED or SVP_KEY_SOURCE_SERVER.
 */
SVP_API svp_result_t svp_set_remembered_key_channels(svp_session_t* session,
                                                     const svp_remembered_key_t* keys,
                                                     uint32_t count);

/* Voice detection calibration (Since 1.8.0). */
enum {
    SVP_VOICE_CALIBRATION_IDLE     = 0,
    SVP_VOICE_CALIBRATION_SILENCE  = 1, /* ask the player to stay quiet (3 s) */
    SVP_VOICE_CALIBRATION_SPEECH   = 2, /* ask the player to talk normally (4 s) */
    SVP_VOICE_CALIBRATION_DONE     = 3, /* `sensitivity` holds the result */
    SVP_VOICE_CALIBRATION_NO_VOICE = 4  /* no speech heard: ask the player to try again */
};

typedef struct svp_voice_calibration_t {
    uint32_t struct_size;
    uint8_t  phase;        /* SVP_VOICE_CALIBRATION_* */
    uint8_t  seconds_left; /* in the current phase */
    int32_t  sensitivity;  /* 0..100 when DONE, else -1 */
} svp_voice_calibration_t;

/**
 * Any thread. Since 1.8.0. Measures 3 s of the room and 4 s of the player's speech in
 * SVP_TALK_MODE_VOICE and suggests a voice_activation_sensitivity; speech is not transmitted meanwhile.
 * Poll svp_get_voice_calibration(); after DONE, send the result with svp_set_config(). Reading a DONE or
 * NO_VOICE state returns the calibration to IDLE. It stops if the talk mode changes.
 */
SVP_API svp_result_t svp_start_voice_calibration(svp_session_t* session);
SVP_API svp_result_t svp_cancel_voice_calibration(svp_session_t* session);
SVP_API svp_result_t svp_get_voice_calibration(svp_session_t* session, svp_voice_calibration_t* out_state);

/** Any thread. Set while chat or a dialog is open: touch/key presses made meanwhile are ignored (the player is typing). Since 1.8.0 a key already held stays held until released, toggle-mode latches stay on and voice detection keeps working; only svp_set_suspended() and the frame watchdog release everything (1.5.0-1.7.x released held keys and cleared toggle latches). */
SVP_API svp_result_t svp_set_input_blocked(svp_session_t* session, uint8_t blocked);

/**
 * Any thread. Stops transmission and mutes playback cleanly while app is backgrounded (since 1.5.0 also clears any toggle-mode latch).
 * Note: as a fallback if `svp_frame()` stalls > 1 s while connected, the SDK releases keys and
 * pauses voice automatically until frames resume; hosts with lifecycle callbacks should still call
 * `svp_set_suspended()` explicitly.
 */
SVP_API svp_result_t svp_set_suspended(svp_session_t* session, uint8_t suspended);

/** Any thread. Publishes an updated audio/capture/deafen configuration snapshot atomically. */
SVP_API svp_result_t svp_set_config(svp_session_t* session, const svp_config_t* config);

/**
 * Any thread. Replaces per-player mute and volume overrides managed by the launcher.
 * `entries[0].struct_size` defines the element byte stride across all `count` entries
 * (must be >= V1 `sizeof(svp_player_entry_t)`).
 */
SVP_API svp_result_t svp_set_player_entries(svp_session_t* session,
                                            const svp_player_entry_t* entries,
                                            uint32_t count);

/** Any thread (non-blocking). Copies live connection, mic, server option, and generation state. */
SVP_API svp_result_t svp_get_status(svp_session_t* session, svp_status_t* out_status);

/**
 * Any thread (non-blocking). Copies active speakers (UTF-8 strings truncated at codepoint bounds).
 * Caller initializes `out_speakers[0].struct_size` (used as the array element byte stride and
 * must be >= V1 `sizeof(svp_speaker_info_t)`), or passes NULL / 0 for count query.
 */
SVP_API svp_result_t svp_get_speakers(svp_session_t* session,
                                      svp_speaker_info_t* out_speakers,
                                      uint32_t max_speakers,
                                      uint32_t* out_count);

/** Any thread (non-blocking). Returns `SVP_VOICE_STATE_*` (`>= 0`) or `< 0` (`SVP_ERR_*`). */
SVP_API int32_t svp_get_player_voice_state(svp_session_t* session, uint16_t player_id);

/**
 * Any thread (non-blocking). Copies streams where the local player is attached as speaker.
 * Caller initializes `out_streams[0].struct_size` (used as the array element byte stride and
 * must be >= V1 `sizeof(svp_local_stream_t)`), or passes NULL / 0 for count query.
 */
SVP_API svp_result_t svp_get_my_streams(svp_session_t* session,
                                        svp_local_stream_t* out_streams,
                                        uint32_t max_streams,
                                        uint32_t* out_count);

/**
 * Any thread (non-blocking). Since 1.5.0.
 * Copies audio telemetry (frame count, pre/post-DSP dBFS peak/RMS, encode errors) from the
 * most recently completed microphone transmission along with cumulative TX and frame-watchdog counts.
 */
SVP_API svp_result_t svp_get_tx_stats(svp_session_t* session, svp_tx_stats_t* out_stats);

/** Thread-safe. Since 1.6.0. Returns SVP_VOICE_EFFECT_COUNT (number of presets including NONE). */
SVP_API uint32_t svp_get_voice_effect_count(void);

/**
 * Thread-safe. Since 1.6.0. Returns a static English display name for effect (e.g. "Robot"),
 * or NULL when effect >= SVP_VOICE_EFFECT_COUNT. Hosts may localize names themselves.
 */
SVP_API const char* svp_get_voice_effect_name(uint8_t effect);

/**
 * Any thread (non-blocking). Since 1.6.0. Copies the local player's voice effect permission and
 * state. Render the effect list disabled unless supported && allowed && !locked; entries whose
 * bit is clear in allowed_mask stay disabled.
 */
SVP_API svp_result_t svp_get_voice_effect_state(svp_session_t* session, svp_voice_effect_state_t* out_state);

/**
 * Any thread. Since 1.6.0. Stores the player's voice effect choice (SVP_VOICE_EFFECT_*) and sends
 * it to the server whenever the session supports voice effects (re-sent automatically after a
 * voice reconnect). The choice lasts for the current game session only: it returns to none when
 * the player disconnects, and the server resets it to none as soon as it blocks that effect (or
 * all effects); svp_voice_effect_state_t.selected then reads SVP_VOICE_EFFECT_NONE. Do not
 * persist it.
 */
SVP_API svp_result_t svp_set_voice_effect(svp_session_t* session, uint8_t effect);

/**
 * Any thread. Since 1.6.0. Starts (enabled != 0) or stops the local microphone loopback monitor
 * so the player can hear their own voice, including the voice effect other players hear.
 * Recommend headphones to avoid echo. Stops automatically if the microphone becomes unavailable.
 */
SVP_API svp_result_t svp_set_mic_monitor(svp_session_t* session, uint8_t enabled);

/**
 * Any thread (non-blocking). Since 1.6.0. "Recently talked": up to 10 players heard on the current
 * server in the last 10 minutes, newest first (UTF-8 strings truncated at codepoint bounds). Names
 * are captured while players speak, so a player who already left stays listed and can still be
 * blocked or have the volume changed by name with svp_set_player_entries(). The list empties when
 * the session ends. Caller initializes `out_speakers[0].struct_size` (array element byte stride,
 * must be >= `sizeof(svp_recent_speaker_t)` of 1.6.0), or passes NULL / 0 for a count query.
 * `out_generation` (optional) changes whenever the list needs a redraw; `seconds_ago` keeps
 * counting without changing it, so refresh that text on a timer.
 */
SVP_API svp_result_t svp_get_recent_speakers(svp_session_t* session,
                                             svp_recent_speaker_t* out_speakers,
                                             uint32_t max_speakers,
                                             uint32_t* out_count,
                                             uint64_t* out_generation);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVPLUS_MOBILE_H */
