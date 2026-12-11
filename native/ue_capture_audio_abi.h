#pragma once

#include <stdint.h>

#ifndef UECAP_API
#ifdef UECAP_EXPORTS
#define UECAP_API __declspec(dllexport)
#else
#define UECAP_API __declspec(dllimport)
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Versioned Pure-C POD Audio Provider ABI (v1.0):
//   - Zero STL, zero C++ exceptions, zero cross-module CRT allocator ownership;
//   - Every input/output POD struct starts with `uint32_t struct_size`;
//   - Supports 4 functional groups:
//       Group 1: Register / Unregister / Session Prepare / Open & Close Stream
//       Group 2: 3-Stage Decoupled Step Readiness & Advance + Explicit Step-Frame Binding
//       Group 3: Generation-Scoped PCM Packet Submission
//       Group 4: Finalize / Cancel / Lifetime-Pinned Exit

#define UECAP_AUDIO_ABI_VERSION_MAJOR 1u
#define UECAP_AUDIO_ABI_VERSION_MINOR 0u
#define UECAP_AUDIO_ABI_VERSION       ((UECAP_AUDIO_ABI_VERSION_MAJOR << 16) | UECAP_AUDIO_ABI_VERSION_MINOR)

typedef enum uecap_audio_result_t {
    UECAP_AUDIO_OK                     = 0,
    UECAP_AUDIO_ERR_INVALID_ARG        = -1,
    UECAP_AUDIO_ERR_ABI_MISMATCH       = -2,
    UECAP_AUDIO_ERR_NOT_FOUND          = -3,
    UECAP_AUDIO_ERR_STALE_GENERATION   = -4,
    UECAP_AUDIO_ERR_BACKPRESSURE       = -5,
    UECAP_AUDIO_ERR_UNSUPPORTED_FORMAT = -6,
    UECAP_AUDIO_ERR_SHUTTING_DOWN      = -7,
    UECAP_AUDIO_ERR_STATE_CONFLICT     = -8,
    UECAP_AUDIO_ERR_TIMEOUT            = -9
} uecap_audio_result_t;

typedef enum uecap_audio_sample_encoding_t {
    UECAP_AUDIO_ENCODING_UNKNOWN    = 0,
    UECAP_AUDIO_ENCODING_PCM_INT    = 1,
    UECAP_AUDIO_ENCODING_IEEE_FLOAT = 2
} uecap_audio_sample_encoding_t;

typedef enum uecap_audio_cap_flags_t {
    UECAP_AUDIO_CAP_NONE               = 0u,
    UECAP_AUDIO_CAP_DETERMINISTIC_STEP = 1u << 0,
    UECAP_AUDIO_CAP_EXPLICIT_STEP_TAG  = 1u << 1,
    UECAP_AUDIO_CAP_MULTI_STREAM       = 1u << 2,
    UECAP_AUDIO_CAP_SPEAKER_SUPPRESS   = 1u << 3
} uecap_audio_cap_flags_t;

typedef enum uecap_audio_step_ready_flags_t {
    UECAP_AUDIO_STEP_READY_NONE       = 0u,
    UECAP_AUDIO_STEP_READY_RESOURCES  = 1u << 0,
    UECAP_AUDIO_STEP_READY_BUSY_RETRY = 1u << 1
} uecap_audio_step_ready_flags_t;

typedef enum uecap_audio_packet_flags_t {
    UECAP_AUDIO_PKT_FLAG_NONE           = 0u,
    UECAP_AUDIO_PKT_FLAG_SILENT         = 1u << 0,
    UECAP_AUDIO_PKT_FLAG_DISCONTINUITY  = 1u << 1,
    UECAP_AUDIO_PKT_FLAG_UPSTREAM_MUTED = 1u << 2
} uecap_audio_packet_flags_t;

typedef struct uecap_audio_stream_format_t {
    uint32_t struct_size;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint16_t valid_bits_per_sample;
    uint16_t block_align;
    uint32_t channel_mask;
    uint32_t sample_encoding;   // uecap_audio_sample_encoding_t
    uint32_t is_upstream_bus;   // non-zero if upstream bus (prevents mirroring double-sum)
    uint32_t format_generation; // caller monotonic generation for mid-session format changes
    char     stream_role[32];   // e.g. "master", "bgm", "sfx", "voice", "submix"
} uecap_audio_stream_format_t;

typedef struct uecap_audio_session_params_t {
    uint32_t struct_size;
    uint32_t reserved0;
    uint64_t session_id;
    uint32_t fps_num;
    uint32_t fps_den;
    uint32_t requested_max_tier;      // 1 = Tier1 only, 2 = up to Tier2, 3 = up to Tier3
    uint32_t suppress_speakers;       // non-zero = suppress physical speaker output during capture
    uint32_t max_step_lookahead;      // bounded in-flight lookahead steps
    uint32_t step_progress_timeout_ms;// wall-clock timeout waiting for PCM progress watermark
} uecap_audio_session_params_t;

typedef struct uecap_audio_session_plan_t {
    uint32_t struct_size;
    uint32_t accepted;                // non-zero if provider accepts owning this session
    uint32_t format_proven;           // non-zero if stream format & ownership are authoritative
    uint32_t speaker_suppressed;      // non-zero if provider suppresses physical speaker output
    uint32_t expected_stream_count;   // optional hint (0 = dynamic via uecap_audio_open_stream)
    uint32_t max_step_lookahead;      // optional override (0 = keep host default)
    char     reject_reason[96];
} uecap_audio_session_plan_t;

typedef struct uecap_audio_step_cmd_t {
    uint32_t struct_size;
    uint32_t reserved0;
    uint64_t session_id;
    uint64_t step_index;              // 0-based simulation step index
    uint64_t engine_tick_seq;         // GameThread tick sequence observed by host (0 if unavailable)
    uint64_t frame_bind_token;        // Host-issued unique token pairing step_index to candidate video frame
    uint32_t fps_num;
    uint32_t fps_den;
} uecap_audio_step_cmd_t;

typedef struct uecap_audio_pcm_packet_t {
    uint32_t    struct_size;
    uint32_t    reserved0;
    uint64_t    session_id;
    uint64_t    stream_handle;
    uint32_t    format_generation;
    uint32_t    frame_count;
    uint64_t    step_index;           // 0..N-1 for explicit step binding, or UINT64_MAX if stream-continuous
    uint64_t    frame_bind_token;     // matches uecap_audio_step_cmd_t::frame_bind_token when step-tagged
    uint64_t    qpc_us;
    uint32_t    byte_size;
    uint32_t    packet_flags;         // uecap_audio_packet_flags_t bitmask
    const void* pcm_data;             // may be NULL when UECAP_AUDIO_PKT_FLAG_SILENT is set
} uecap_audio_pcm_packet_t;

// Group 1, 2, 4 Provider Callback Table (invoked STRICTLY outside CaptureManager locks)
typedef int32_t (__cdecl* uecap_audio_on_session_prepare_fn)(
    void*                               user_ctx,
    const uecap_audio_session_params_t* params,
    uecap_audio_session_plan_t*         out_plan);

// Stage 2a: Pre-step resource readiness check ONLY (soundbanks/preload/ring capacity; NEVER wait on current step PCM!)
typedef int32_t (__cdecl* uecap_audio_on_query_step_readiness_fn)(
    void*     user_ctx,
    uint64_t  session_id,
    uint64_t  step_index,
    uint32_t* out_ready_flags);

// Stage 2b: Issue step advance command and return promptly (PCM arrives asynchronously via uecap_audio_submit_pcm)
typedef int32_t (__cdecl* uecap_audio_on_advance_step_fn)(
    void*                         user_ctx,
    const uecap_audio_step_cmd_t* cmd);

// Group 4: Drain / Finalize or Cancel active session
typedef int32_t (__cdecl* uecap_audio_on_session_finalize_fn)(
    void*    user_ctx,
    uint64_t session_id,
    uint64_t expected_total_steps,
    uint32_t drain_timeout_ms);

typedef void (__cdecl* uecap_audio_on_session_cancel_fn)(
    void*       user_ctx,
    uint64_t    session_id,
    const char* reason_utf8);

typedef struct uecap_audio_provider_callbacks_t {
    uint32_t                               struct_size;
    uint32_t                               reserved0;
    uecap_audio_on_session_prepare_fn      on_session_prepare;
    uecap_audio_on_query_step_readiness_fn on_query_step_readiness;
    uecap_audio_on_advance_step_fn         on_advance_step;
    uecap_audio_on_session_finalize_fn     on_session_finalize;
    uecap_audio_on_session_cancel_fn       on_session_cancel;
} uecap_audio_provider_callbacks_t;

typedef struct uecap_audio_provider_desc_t {
    uint32_t                         struct_size;
    uint32_t                         abi_version;          // must match UECAP_AUDIO_ABI_VERSION major
    uint32_t                         capability_flags;     // uecap_audio_cap_flags_t bitmask
    int32_t                          priority;             // higher wins when multiple providers accept
    const char*                      provider_name_utf8;   // non-empty ASCII/UTF-8 identifier
    void*                            user_ctx;
    const void*                      provider_module_addr; // optional address inside provider DLL for lifetime pinning
    uecap_audio_provider_callbacks_t callbacks;
} uecap_audio_provider_desc_t;

// Group 1: Provider Registration & Stream Lifecycle
UECAP_API int32_t uecap_audio_register_provider(
    const uecap_audio_provider_desc_t* desc,
    uint64_t*                          out_provider_id);

UECAP_API int32_t uecap_audio_unregister_provider(
    uint64_t provider_id,
    uint32_t drain_timeout_ms);

UECAP_API int32_t uecap_audio_open_stream(
    uint64_t                           provider_id,
    uint64_t                           session_id,
    const uecap_audio_stream_format_t* fmt,
    uint64_t*                          out_stream_handle);

UECAP_API int32_t uecap_audio_close_stream(
    uint64_t provider_id,
    uint64_t session_id,
    uint64_t stream_handle);

// Group 2: Explicit Step-to-Frame Credential Binding (usable on Level 1 & Level 2 hosts)
UECAP_API int32_t uecap_audio_bind_step_frame(
    uint64_t provider_id,
    uint64_t session_id,
    uint64_t step_index,
    uint64_t source_tick_or_present_seq,
    uint64_t frame_bind_token);

// Group 3: Generation-Scoped PCM Packet Submission
UECAP_API int32_t uecap_audio_submit_pcm(
    uint64_t                        provider_id,
    const uecap_audio_pcm_packet_t* pkt);

#ifdef __cplusplus
} // extern "C"
#endif
