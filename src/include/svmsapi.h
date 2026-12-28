#ifndef SVMS_PUBLIC_API_H
#define SVMS_PUBLIC_API_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define SVMS_CALL __cdecl
#if defined(SVMS_API_EXPORTS)
#define SVMS_PUBLIC __declspec(dllexport)
#else
#define SVMS_PUBLIC
#endif
#else
#define SVMS_CALL
#define SVMS_PUBLIC __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SVMS_ABI_VERSION_1 1u
#define SVMS_STRUCT_VERSION_1 1u

/* SVMS_Session and SVMS_Result are shared with frontends/SVMSAPI.h, so both
 * headers can be included in one file. */
#ifndef SVMS_CORE_TYPES_DEFINED
#define SVMS_CORE_TYPES_DEFINED
typedef uint64_t SVMS_Session;

typedef enum SVMS_Result {
    SVMS_RESULT_OK = 0,
    SVMS_RESULT_INVALID_ARGUMENT = 1,
    SVMS_RESULT_UNSUPPORTED_ABI = 2,
    SVMS_RESULT_UNSUPPORTED = 3,
    SVMS_RESULT_NOT_INITIALIZED = 4,
    SVMS_RESULT_NO_RESOURCES = 5,
    SVMS_RESULT_INTERNAL_ERROR = 6,
    SVMS_RESULT_BUFFER_TOO_SMALL = 7,
    SVMS_RESULT_CANCELLED = 8,
    /* Live-control outcomes (send_runtime_command / set_live_params). */
    SVMS_RESULT_RESTART_REQUIRED = 9,  /* valid request; applies after a restart */
    SVMS_RESULT_LOAD_FAILED = 10,
    SVMS_RESULT_BUSY = 11              /* try again shortly */
} SVMS_Result;
#endif /* SVMS_CORE_TYPES_DEFINED */

enum {
    SVMS_CAP_EXACT_QPC_TIMESTAMPS = UINT64_C(1) << 0,
    SVMS_CAP_SHORT_EVENT_BATCH    = UINT64_C(1) << 1,
    SVMS_CAP_SYSTEM_EXCLUSIVE     = UINT64_C(1) << 2,
    SVMS_CAP_TELEMETRY_V1         = UINT64_C(1) << 3,
    SVMS_CAP_KDMAPI_FACADE        = UINT64_C(1) << 4,
    SVMS_CAP_EXACT_MONOTONIC_NS   = UINT64_C(1) << 5,
    SVMS_CAP_EXACT_OUTPUT_FRAMES  = UINT64_C(1) << 6,
    SVMS_CAP_QUEUE_CONTROL        = UINT64_C(1) << 7,
    SVMS_CAP_SOUNDFONT_RELOAD     = UINT64_C(1) << 8,
    SVMS_CAP_MIXED_TIMESTAMP_BATCH = UINT64_C(1) << 9,
    SVMS_CAP_ISOLATED_OFFLINE_SESSIONS = UINT64_C(1) << 10,
    SVMS_CAP_CONFIG_JSON = UINT64_C(1) << 11,
    SVMS_CAP_CANCELLABLE_SUBMISSION = UINT64_C(1) << 12,
    SVMS_CAP_ISOLATED_REALTIME_SESSIONS = UINT64_C(1) << 13,
    /* Engine live-control surface: send_runtime_command exposes the same
     * command set the SVMS configurator drives over the runtime link
     * (steal policy, per-key cap, retire floor, CC collapse, block timing,
     * ghost budget, note-on collapse, phase rotation, affinity, restart). */
    SVMS_CAP_RUNTIME_COMMANDS = UINT64_C(1) << 14,
    /* SVMS_TelemetryV2: the full engine census (lateness, shedding,
     * collapse, fences, render-path selection, callback budget stats). */
    SVMS_CAP_TELEMETRY_V2 = UINT64_C(1) << 15,
    /* Per-callback trace: enable_callback_trace / read_callback_trace. */
    SVMS_CAP_CALLBACK_TRACE = UINT64_C(1) << 16,
    /* send_midi_stream: raw MIDI bytes (running status, packed channel
     * messages, SysEx possibly split across calls). */
    SVMS_CAP_MIDI_STREAM = UINT64_C(1) << 17,
    /* send_short_batch_direct: an ordered batch is compiled into the event
     * pages on the caller's thread (no ingress ring, no compiler thread). */
    SVMS_CAP_DIRECT_PAGES = UINT64_C(1) << 18,
    /* set_live_params / get_live_params: the configurator's live mixing
     * state (master, reverb, limiter, voice cap) as one typed struct. */
    SVMS_CAP_LIVE_PARAMS = UINT64_C(1) << 19,
    /* get_telemetry_v3: SVMS_TelemetryV2 plus the runtime-link-only fields. */
    SVMS_CAP_TELEMETRY_V3 = UINT64_C(1) << 20,
    /* Set on tables returned by SVMS_Remote_Attach (cross-process session). */
    SVMS_CAP_REMOTE = UINT64_C(1) << 21,
    /* get_schema_json / get/set_param_value / get_metric_value / run_command. */
    SVMS_CAP_SCHEMA = UINT64_C(1) << 22,
    /* set_offline_soundfonts / set_offline_channel_soundfont: an offline
     * session can hold a priority-ordered SoundFont stack. */
    SVMS_CAP_OFFLINE_SOUNDFONT_STACK = UINT64_C(1) << 23,
    /* get_output_scope: a short window of the engine's final stereo output
     * (remote sessions on a host that publishes it). */
    SVMS_CAP_OUTPUT_SCOPE = UINT64_C(1) << 24
};

enum {
    SVMS_TIMESTAMP_IMMEDIATE = 0u,
    SVMS_TIMESTAMP_OUTPUT_FRAME = 1u,
    SVMS_TIMESTAMP_QPC = 2u,
    SVMS_TIMESTAMP_MONOTONIC_NS = 3u
};

enum {
    SVMS_INGRESS_PRIORITY = 0u,
    SVMS_INGRESS_LOSSLESS = 1u
};

enum {
    SVMS_SESSION_OFFLINE_RENDER = 1u,
    SVMS_SESSION_SILENT_ANALYSIS = 2u
};

enum {
    SVMS_RENDER_BACKEND_AUTO = 0u,
    SVMS_RENDER_BACKEND_SCALAR = 1u,
    SVMS_RENDER_BACKEND_SSE2 = 2u,
    SVMS_RENDER_BACKEND_AVX2 = 3u
};

enum {
    SVMS_LIMITER_CLASSIC = 0u,
    SVMS_LIMITER_ADAPTIVE = 1u
};

enum {
    SVMS_AUDIO_BACKEND_AUTO = 0u,
    SVMS_AUDIO_BACKEND_WASAPI_SHARED = 1u,
    SVMS_AUDIO_BACKEND_DIRECTSOUND = 2u
};

typedef struct SVMS_SessionConfig {
    uint32_t struct_size;
    uint32_t struct_version;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved[6];
} SVMS_SessionConfig;

// timestamp_qpc == 0 timestamps the event at submission. Otherwise it is an
// absolute tick in the runtime clock domain returned by get_runtime_clock().
// Windows uses QueryPerformanceCounter ticks. Portable runtimes may advertise
// SVMS_CAP_EXACT_MONOTONIC_NS and use monotonic nanoseconds. Equal timestamps
// retain array/ingress order. The field name is retained for ABI stability.
typedef struct SVMS_ShortEvent {
    uint64_t timestamp_qpc;
    uint32_t packed_message;
    uint32_t reserved;
} SVMS_ShortEvent;

// Mixed-domain batch record. Each event is converted independently to an
// absolute output frame; batching never gives the array one shared timestamp.
typedef struct SVMS_TimedShortEvent {
    uint64_t timestamp;
    uint32_t packed_message;
    uint16_t timestamp_domain;
    uint16_t reserved;
} SVMS_TimedShortEvent;

typedef struct SVMS_QueueInfo {
    uint32_t struct_size;
    uint32_t struct_version;
    uint32_t ingress_mode;
    uint32_t current_velocity_cutoff;
    uint64_t queue_capacity;
    uint64_t raw_ingress_count;
    uint64_t compiled_count;
    uint64_t scheduled_count;
    uint64_t max_events_per_callback;
    uint64_t submitted_events;
    uint64_t accepted_events;
    uint64_t intentionally_shed_events;
    uint64_t cancelled_submissions;
} SVMS_QueueInfo;

// Configuration for an isolated caller-driven session. The SoundFont path is
// supplied separately as UTF-8 so this structure has the same layout on x86
// and x64. max_block_frames is also the allocation ceiling for one render call.
typedef struct SVMS_OfflineSessionConfig {
    uint32_t struct_size;
    uint32_t struct_version;
    uint32_t session_kind;
    uint32_t flags;
    uint32_t sample_rate;
    uint32_t max_voices;
    uint32_t render_threads;
    uint32_t max_block_frames;
    uint32_t render_backend;
    uint32_t limiter_enabled;
    uint32_t limiter_algorithm;
    float master_volume;
    float limiter_threshold;
    float limiter_lookahead_ms;
    float limiter_attack_ms;
    float limiter_release_ms;
    /* Key shards: 0 or 1 = one engine core. N > 1 runs N cores that plan in
       parallel (notes route by a hash of channel+key, everything else is
       broadcast; max_voices and render_threads are split across the cores,
       one reverb+limiter runs on the sum). Was reserved[0], so zeroed callers
       are unchanged; an older runtime rejects a nonzero value. 0..64. */
    uint32_t shards;
    /* GPU render stage: 0 = off, otherwise the same API value as the driver's
       gpu_api setting. Was reserved[0]; a stage that cannot start leaves the
       render on the CPU. */
    uint32_t gpu_api;
    uint32_t reserved[2];
} SVMS_OfflineSessionConfig;

/* SVMS_OfflineSessionConfig::flags. Render with the v4 core instead of v3 (a runtime
   without it rejects the flag). It has no per-channel SoundFont pins or bank/program
   filters yet: those calls return SVMS_RESULT_UNSUPPORTED. The environment value
   SVMS_CORE=v4 does the same for every session of the process. */
#define SVMS_OFFLINE_FLAG_V4_CORE 0x1u

// frame_offset is exact within the current render call. Records must be
// nondecreasing by frame_offset; equal-frame records retain array order.
typedef struct SVMS_OfflineEvent {
    uint32_t frame_offset;
    uint32_t packed_message;
    uint32_t reserved[2];
} SVMS_OfflineEvent;

typedef struct SVMS_OfflineTelemetry {
    uint32_t struct_size;
    uint32_t struct_version;
    uint64_t output_frame;
    uint64_t rendered_frames;
    uint64_t submitted_events;
    uint32_t active_voices;
    uint32_t free_voices;
    uint32_t voice_steals;
    uint32_t sample_rate;
    uint32_t max_block_frames;
    uint32_t session_kind;
    uint32_t reserved[2];
    /* v1 extension (older callers sized with the shorter layout simply get
       less): render-path bitmask (RenderScalar::GetLastRenderPaths) and the
       dispatch-phase cycle profile of the standalone synth. */
    uint32_t render_paths;
    uint32_t dispatch_note_ons;
    uint64_t dispatch_note_on_cycles;
    uint64_t dispatch_note_off_cycles;
    uint64_t dispatch_resolve_cycles;
    uint64_t dispatch_alloc_cycles;
    uint64_t dispatch_configure_cycles;
    uint64_t dispatch_control_cycles;
    uint64_t dispatch_coalesced;
    uint64_t render_cycles;
    uint64_t wv_plan_cycles;
    uint64_t wv_job_cycles;
    uint64_t wv_post_cycles;
    uint64_t wv_seg_calls;
    uint64_t wv_seg_cycles;
    uint64_t wv_seg_kernel_ok;
    uint64_t wv_seg_fallback;
    uint64_t wv_seg_kernel_frames;
    uint64_t wv_seg_fallback_frames;
} SVMS_OfflineTelemetry;

// Isolated real-time session configuration. SoundFont and audio-device names
// are separate UTF-8 arguments to keep this layout pointer-size independent.
// Creation initializes resources in a stopped state; start_session_audio is
// explicit unless start_immediately is nonzero.
typedef struct SVMS_RealtimeSessionConfig {
    uint32_t struct_size;
    uint32_t struct_version;
    uint32_t flags;
    uint32_t audio_backend;
    uint32_t sample_rate;
    uint32_t buffer_frames;
    uint32_t max_voices;
    uint32_t render_threads;
    uint32_t render_backend;
    uint32_t event_capacity;
    uint32_t start_immediately;
    uint32_t limiter_enabled;
    uint32_t limiter_algorithm;
    float master_volume;
    float limiter_threshold;
    float limiter_lookahead_ms;
    float limiter_attack_ms;
    float limiter_release_ms;
    /* Key shards, same meaning as SVMS_OfflineSessionConfig::shards (was
       reserved[0]). */
    uint32_t shards;
    /* GPU render stage, same meaning as SVMS_OfflineSessionConfig::gpu_api
       (0 = off, 1 = auto, 2 OpenGL, 3 Vulkan, 4 D3D11, 5 CUDA). Was
       reserved[0]; a stage that cannot start leaves the render on the CPU. */
    uint32_t gpu_api;
    uint32_t reserved[4];
} SVMS_RealtimeSessionConfig;

typedef struct SVMS_TelemetryV1 {
    uint32_t struct_size;
    uint32_t struct_version;
    uint64_t callback_count;
    uint64_t submitted_events;
    uint64_t accepted_events;
    uint64_t dispatched_events;
    uint64_t note_ons;
    uint64_t matched_regions;
    uint64_t configured_voices;
    uint64_t voice_steals;
    uint32_t active_voices;
    uint32_t free_voices;
    uint32_t sample_rate;
    uint32_t buffer_frames;
    uint32_t soundfont_loaded;
    uint32_t audio_running;
    float render_time_ms;
    float render_peak;
    uint32_t reserved[6];
} SVMS_TelemetryV1;

/* Complete engine census: every field of SVMS_TelemetryV1 plus the live
 * counters the driver census prints. struct_version 1. */
typedef struct SVMS_TelemetryV2 {
    uint32_t struct_size;
    uint32_t struct_version;
    uint64_t callback_count;
    uint64_t submitted_events;
    uint64_t accepted_events;
    uint64_t dispatched_events;
    uint64_t note_ons;
    uint64_t matched_regions;
    uint64_t configured_voices;
    uint64_t voice_steals;
    uint32_t active_voices;
    uint32_t free_voices;
    uint32_t sample_rate;
    uint32_t buffer_frames;
    uint32_t soundfont_loaded;
    uint32_t audio_running;
    float render_time_ms;
    float render_peak;
    /* Events admitted behind the render cursor. `late_events` also counts
     * obsolete-event skips; `late_clamped_events` are the ones clamped onto
     * the block-start sample (the block-grid timing distortion). */
    uint64_t late_events;
    uint64_t late_clamped_events;
    uint64_t late_clamp_max_lateness_frames;
    uint32_t late_clamp_block_pileup_max;
    uint64_t stale_note_ons_skipped;
    uint64_t stale_note_offs_compacted;
    /* Note-ons suppressed by reset/termination fences. */
    uint64_t fence_suppressed_note_ons;
    /* Compiler-side CC collapse drops (opt-in, events.cc_collapse). */
    uint64_t cc_collapsed_events;
    /* Note-ons shed by the optional priority overflow mode. */
    uint64_t shed_note_ons;
    uint64_t sequence_gaps;
    uint64_t dropped_events;
    uint64_t cancelled_submissions;
    uint32_t scheduled_events;      /* current paged-scheduler backlog */
    /* Which renderer the last block used: bit0 whole-voice, bit8 vibrato
     * active, bit9 the block was split around a barrier event.  Bits 1 and 2
     * (dense / sparse renderers) are retired and always 0. */
    uint32_t render_paths;
    uint8_t plan_refusal_type;      /* event type that last made the plan refuse (diagnostic) */
    uint8_t plan_refusal_data1;
    uint16_t backend_kind;          /* selected api.backend (0..4) */
    uint64_t primary_span_calls;    /* exact-frame scalar span fallback */
    uint64_t primary_span_frames;
    uint64_t over_budget_callbacks;
    uint32_t max_consecutive_over_budget;
    float callback_p95_percent;
    float callback_p99_percent;
    float callback_p999_percent;
    /* Exact note-on merging (opt-in, events.note_merge): identical
     * same-frame note-ons folded into one voice. `effective_voices` is what
     * the pool would hold had nothing been merged (the sum of multiplicities
     * over live voices, sampled every 64 callbacks); the peak is its running
     * maximum. `note_merged_events` is the cumulative number of note-ons
     * folded away (low/high halves of a 64-bit count, as the struct has no
     * spare 8-byte alignment). */
    uint32_t effective_voices;
    uint32_t effective_voices_peak;
    uint32_t note_merged_events_low;
    uint32_t note_merged_events_high;
    uint32_t reserved[1];
} SVMS_TelemetryV2;

/* Live-parameter groups for set_live_params: only the groups named in the
 * mask are applied. Values are clamped by the engine; non-finite floats are
 * rejected (SVMS_RESULT_INVALID_ARGUMENT). */
enum {
    SVMS_LIVE_GROUP_MASTER      = 0x01u,  /* master_volume */
    SVMS_LIVE_GROUP_CORRECTNESS = 0x02u,
    SVMS_LIVE_GROUP_REVERB      = 0x04u,
    SVMS_LIVE_GROUP_LIMITER     = 0x08u,
    SVMS_LIVE_GROUP_VOICES      = 0x10u,  /* accepted; max_voices is restart-only today */
    SVMS_LIVE_GROUP_ALL         = 0x1Fu
};

/* The engine's live mixing state (SVMS_CAP_LIVE_PARAMS). set_live_params
 * applies the masked groups at the next audio block; get_live_params returns
 * the requested state, and SVMS_TelemetryV3.live the state the audio thread
 * last applied. limiter_algorithm: 0 classic, 1 adaptive. */
typedef struct SVMS_LiveParams {
    uint32_t struct_size;
    uint32_t struct_version;
    uint32_t correctness_mode;
    uint32_t reverb_enabled;
    uint32_t limiter_enabled;
    uint32_t max_voices;
    uint32_t limiter_algorithm;
    float master_volume;              /* 0..4 */
    float reverb_mix;
    float reverb_room_size;
    float reverb_decay;
    float reverb_damping;
    float reverb_width;
    float reverb_diffusion;
    float reverb_pre_delay_ms;
    float reverb_early_level;
    float reverb_late_level;
    float reverb_mod_depth;
    float reverb_mod_rate;
    float reverb_low_cut_hz;
    float reverb_high_cut_hz;
    float limiter_threshold;
    float limiter_lookahead_ms;
    float limiter_attack_ms;
    float limiter_release_ms;
    uint32_t reserved[4];
} SVMS_LiveParams;

/* Everything the configurator's runtime link reports, in one call
 * (SVMS_CAP_TELEMETRY_V3): the full SVMS_TelemetryV2 census plus voice-pool
 * detail, CPU load, limiter and per-channel limiter meters, the applied live
 * state and the active SoundFont. Gain reduction is positive dB. */
typedef struct SVMS_TelemetryV3 {
    uint32_t struct_size;
    uint32_t struct_version;
    SVMS_TelemetryV2 census;
    uint32_t max_voices;
    uint32_t releasing_voices;
    uint32_t free_top;
    uint32_t retired_count;
    uint32_t retired_immediate_count;
    uint32_t decimation_step;
    int32_t audio_hresult;
    uint32_t raw_ingress_count;
    uint32_t compiled_paged_count;
    uint32_t scheduled_backlog_count;
    float cpu_load_percent;           /* smoothed */
    float scheduler_percent;
    float event_dispatch_percent;
    float limiter_input_peak_l;
    float limiter_input_peak_r;
    float limiter_output_peak_l;
    float limiter_output_peak_r;
    float limiter_gain_reduction_db;
    uint32_t channel_limiter_enabled;
    float channel_limiter_gain_reduction_db[16];
    float channel_limiter_input_peak[16];   /* pre-limit, linear */
    SVMS_LiveParams live;             /* applied state */
    char soundfont_name[256];         /* UTF-8, active SoundFont path */
    /* Clock tick (QPC on Windows) at which the engine published this frame;
     * it advances while the engine runs, so a reader can tell a live frame
     * from a stale one. 8-aligned: it follows the 256-byte name. */
    uint64_t publish_timestamp;
    /* GPU render stage (synth.gpu_api; 5 = CUDA): 0 = off, 1 = requested but not
     * available (the CPU renders), 2 = active. gpu_share_percent is the share
     * of recent audio blocks the stage took (it only takes blocks with enough
     * active voices); gpu_rows is how many voices it rendered in the last such
     * block, gpu_late_blocks how many blocks missed their deadline. */
    uint32_t gpu_mode;
    float gpu_share_percent;
    uint32_t gpu_rows;
    uint32_t gpu_late_blocks;
    uint32_t reserved[2];
} SVMS_TelemetryV3;

/* The newest window of the engine's final (post-limiter) stereo output
 * (SVMS_CAP_OUTPUT_SCOPE). Each of the `frame_count` frames is the mean of
 * `decimation` consecutive output frames, oldest first, so the window spans
 * frame_count * decimation / sample_rate seconds. `position` counts frames
 * the engine has produced; it stops moving when audio stops. */
#define SVMS_OUTPUT_SCOPE_FRAMES 256u
typedef struct SVMS_OutputScope {
    uint32_t struct_size;
    uint32_t struct_version;
    uint32_t sample_rate;
    uint32_t decimation;
    uint32_t frame_count;
    uint32_t position;
    uint32_t reserved[2];
    float left[SVMS_OUTPUT_SCOPE_FRAMES];
    float right[SVMS_OUTPUT_SCOPE_FRAMES];
} SVMS_OutputScope;

/* One record per real-time audio callback (SVMS_CAP_CALLBACK_TRACE). The
 * engine keeps the most recent 8192 in a ring while tracing is enabled;
 * readers drain it with read_callback_trace. Durations are wall time in
 * nanoseconds; the callback budget is frames / sample_rate. Cumulative
 * fields count from engine start, so readers difference consecutive records. */
typedef struct SVMS_CallbackTrace {
    uint64_t index;               /* trace sequence number (the read cursor) */
    uint64_t callback;            /* engine callback counter */
    uint64_t start_qpc;           /* callback start, runtime clock */
    uint64_t output_frame;        /* first output frame of this block */
    uint32_t frames;              /* block length */
    uint32_t total_ns;            /* whole callback */
    uint32_t schedule_ns;         /* page import + admission of due events */
    uint32_t render_ns;           /* exact-frame dispatch + synthesis */
    uint32_t post_ns;             /* reverb, limiter, recorder */
    uint32_t events;              /* events admitted into this block */
    uint32_t render_events;       /* after same-key note-off compaction */
    uint32_t late_events;         /* admitted behind the cursor (clamped) */
    uint32_t max_lateness_frames; /* worst clamp in this block */
    uint32_t skipped_frames;      /* output frames skipped by realtime recovery */
    uint32_t scheduled_backlog;   /* scheduled events left after dispatch */
    uint32_t ingress_backlog;     /* raw ingress events awaiting the compiler */
    uint32_t compiled_backlog;    /* compiled events awaiting import */
    uint32_t active_voices;
    uint32_t releasing_voices;
    uint32_t render_paths;        /* as SVMS_TelemetryV2.render_paths */
    uint64_t note_ons;            /* cumulative */
    uint64_t voice_steals;        /* cumulative */
    uint64_t producer_waits;      /* cumulative lossless-backpressure waits */
    uint64_t producer_wait_ns;    /* cumulative time submitters spent blocked */
    /* TSC cycles of the whole callback, and of the whole-voice renderer's
     * serial plan, worker jobs and serial post stages within it (0 when the
     * block took another path). Shares of `cycles` convert them to time. */
    uint64_t cycles;
    uint64_t wv_plan_cycles;
    uint64_t wv_jobs_cycles;
    uint64_t wv_post_cycles;
    /* Voices per render class at block end: sustained loop, sustained
     * one-shot, transient loop, transient one-shot, release loop, release
     * one-shot, generic. */
    uint32_t class_voices[7];
    /* Whole-voice job stages this block ran serially on the audio thread
     * instead of on the worker pool. */
    uint32_t wv_serial_jobs;
    /* Cumulative whole-voice segment frames rendered by a SIMD/class kernel
     * vs the scalar per-voice fallback (RenderPrimaryVoiceSpan). */
    uint64_t wv_kernel_frames;
    uint64_t wv_fallback_frames;
} SVMS_CallbackTrace;

/* Live-control command ids. Values mirror the runtime-link wire protocol so
 * a native caller and the configurator address the identical surface. */
typedef enum SVMS_Command {
    SVMS_COMMAND_PING                    = 0x00000020,
    SVMS_COMMAND_REQUEST_RESTART         = 0x00000110,
    SVMS_COMMAND_SET_PHASE_ROTATION      = 0x00000111,
    SVMS_COMMAND_SET_NOTE_ON_COLLAPSE    = 0x00000112,
    SVMS_COMMAND_SET_VOICE_RETIRE_FLOOR  = 0x00000113,
    SVMS_COMMAND_SET_STEAL_POLICY        = 0x00000114,   /* quality is the only policy: 0 is a no-op */
    SVMS_COMMAND_SET_PER_KEY_VOICE_CAP   = 0x00000115,
    SVMS_COMMAND_SET_THREAD_AFFINITY_MODE = 0x00000116,
    SVMS_COMMAND_SET_CC_COLLAPSE         = 0x00000117,
    SVMS_COMMAND_SET_BLOCK_TIMING        = 0x00000118,
    SVMS_COMMAND_SET_GHOST_BUDGET        = 0x00000119,
    SVMS_COMMAND_SET_NOTE_MERGE          = 0x0000011C,
    SVMS_COMMAND_SET_NOTE_ON_REEXCITE    = 0x0000011D,
    SVMS_COMMAND_QUERY_SOUNDFONT_LOAD    = 0x00000106,
    SVMS_COMMAND_SET_UNBOUNDED_RENDER    = 0x0000011A,
    /* text = "enabled;threshold;releaseMs" */
    SVMS_COMMAND_SET_CHANNEL_LIMITER     = 0x0000011B,
    SVMS_COMMAND_SET_DECIMATION          = 0x0000011E,
    SVMS_COMMAND_SET_STEAL_REJECT        = 0x0000011F,
    SVMS_COMMAND_SET_FAST_PRODUCER       = 0x00000120,
    SVMS_COMMAND_SET_BEND_COLLAPSE       = 0x00000121,
    SVMS_COMMAND_SET_FAST_CHUNK_MATH     = 0x00000122,
    SVMS_COMMAND_SET_MIN_NOTE_LENGTH     = 0x00000123,
    /* Live SoundFont stack edits. param = stack entry index; the text buffer
     * carries the UTF-8 path on input (empty removes the entry, an index equal
     * to the current count appends). Unchanged entries are reused, the build
     * runs off the audio thread, and sounding voices are reset when it
     * activates. Poll progress with QUERY_SOUNDFONT_LOAD. */
    SVMS_COMMAND_SET_SOUNDFONT_ENTRY     = 0x00000124,
    /* param = channel (0..15) | (font << 8); font 0 = automatic, N = stack
     * entry N (1-based) answers that channel first. */
    SVMS_COMMAND_SET_CHANNEL_SOUNDFONT   = 0x00000125,
    /* param = 1: both output channels carry the average of left and right. */
    SVMS_COMMAND_SET_MONO_DOWNMIX        = 0x00000126,
    SVMS_COMMAND_SET_BULK_ADMISSION      = 0x00000127,
    /* param = 1: a note-off ends the newest open note on its key. */
    SVMS_COMMAND_SET_NESTED_NOTE_OFF     = 0x00000128,
    /* param = 1: eligible sustained voices render at half rate. */
    SVMS_COMMAND_SET_HALF_RATE           = 0x00000129,
    /* param = part of the 3D stage settings, text = that part; param 0x100 applies them. */
    SVMS_COMMAND_SET_STAGE               = 0x0000012A,
    /* Result text: the program each channel last asked for, "p,p,..." (255 = none yet). */
    SVMS_COMMAND_QUERY_CHANNEL_PROGRAMS  = 0x0000012B,
    /* text = "key=value" lines: backend (wasapi-shared|asio), device, frames, rate,
     * first_channel (0-based ASIO output pair), large_blocks (0|1), microsoft_synth
     * (0|1: 22050 Hz with hard clipping, WASAPI). Missing keys keep their value. The
     * audio output restarts in place; the call returns before it is done. */
    SVMS_COMMAND_SET_AUDIO_OUTPUT        = 0x0000012C,
    /* Result text: the audio output's state as "key=value" lines. */
    SVMS_COMMAND_QUERY_AUDIO_OUTPUT      = 0x0000012D,
    /* text = ASIO driver name. Result text: its legal buffer sizes, preferred size,
     * sample rates, output count and output names ("|"-separated). */
    SVMS_COMMAND_PROBE_ASIO_DRIVER       = 0x0000012E,
    /* param = render-time cap, percent of a block's real duration (0 = off,
     * 1..100): while a render would take longer, only the loudest new
     * note-ons start. Controllers and note-offs are never dropped. */
    SVMS_COMMAND_SET_RENDER_CAP          = 0x00000130,
    /* Reload the configured SoundFont (text = optional UTF-8 path). */
    SVMS_COMMAND_RELOAD_SOUNDFONT        = 0x00000101,
    SVMS_COMMAND_RESET_VOICES            = 0x00000102,
    /* Live recording: START text = UTF-8 WAV path; QUERY returns state. */
    SVMS_COMMAND_START_LIVE_RECORDING    = 0x00000103,
    SVMS_COMMAND_STOP_LIVE_RECORDING     = 0x00000104,
    SVMS_COMMAND_QUERY_LIVE_RECORDING    = 0x00000105
} SVMS_Command;

typedef SVMS_Result (SVMS_CALL *SVMS_CreateSessionFn)(
    const SVMS_SessionConfig* config, SVMS_Session* out_session);
typedef SVMS_Result (SVMS_CALL *SVMS_DestroySessionFn)(SVMS_Session session);
typedef SVMS_Result (SVMS_CALL *SVMS_SendShortFn)(
    SVMS_Session session, uint32_t packed_message);
typedef SVMS_Result (SVMS_CALL *SVMS_SendShortAtQpcFn)(
    SVMS_Session session, uint32_t packed_message, uint64_t timestamp_qpc);
typedef SVMS_Result (SVMS_CALL *SVMS_SendShortBatchFn)(
    SVMS_Session session, const SVMS_ShortEvent* events,
    uint32_t event_count);
// The runtime consumes/copies all required bytes before returning and never
// retains data. The caller may immediately reuse or release the buffer.
typedef SVMS_Result (SVMS_CALL *SVMS_SendSystemExclusiveFn)(
    SVMS_Session session, const uint8_t* data, uint32_t size);
typedef SVMS_Result (SVMS_CALL *SVMS_ResetFn)(SVMS_Session session);
typedef SVMS_Result (SVMS_CALL *SVMS_GetTelemetryFn)(
    SVMS_Session session, SVMS_TelemetryV1* telemetry);
typedef SVMS_Result (SVMS_CALL *SVMS_GetRuntimeClockFn)(
    uint64_t* qpc_now, uint64_t* qpc_frequency);
typedef SVMS_Result (SVMS_CALL *SVMS_SendTimedShortBatchFn)(
    SVMS_Session session, const SVMS_TimedShortEvent* events,
    uint32_t event_count);
typedef SVMS_Result (SVMS_CALL *SVMS_GetOutputClockFn)(
    SVMS_Session session, uint64_t* next_output_frame,
    uint32_t* sample_rate);
typedef SVMS_Result (SVMS_CALL *SVMS_GetMonotonicClockFn)(
    uint64_t* monotonic_nanoseconds);
typedef SVMS_Result (SVMS_CALL *SVMS_SetIngressModeFn)(
    SVMS_Session session, uint32_t ingress_mode);
typedef SVMS_Result (SVMS_CALL *SVMS_GetQueueInfoFn)(
    SVMS_Session session, SVMS_QueueInfo* queue_info);
typedef SVMS_Result (SVMS_CALL *SVMS_LoadSoundFontUtf8Fn)(
    SVMS_Session session, const char* path_utf8);
typedef SVMS_Result (SVMS_CALL *SVMS_PanicFn)(SVMS_Session session);
typedef SVMS_Result (SVMS_CALL *SVMS_CreateOfflineSessionFn)(
    const SVMS_OfflineSessionConfig* config, const char* soundfont_path_utf8,
    SVMS_Session* out_session);
typedef SVMS_Result (SVMS_CALL *SVMS_RenderOfflineFn)(
    SVMS_Session session, const SVMS_OfflineEvent* events,
    uint32_t event_count, float* output_left, float* output_right,
    uint32_t frame_count);
typedef SVMS_Result (SVMS_CALL *SVMS_GetOfflineTelemetryFn)(
    SVMS_Session session, SVMS_OfflineTelemetry* telemetry);
typedef SVMS_Result (SVMS_CALL *SVMS_GetConfigJsonFn)(
    SVMS_Session session, char* buffer_utf8, uint32_t* inout_buffer_bytes);
typedef SVMS_Result (SVMS_CALL *SVMS_PatchConfigJsonFn)(
    SVMS_Session session, const char* merge_patch_utf8,
    uint32_t merge_patch_bytes);
typedef SVMS_Result (SVMS_CALL *SVMS_GetConfigPathUtf8Fn)(
    SVMS_Session session, char* buffer_utf8, uint32_t* inout_buffer_bytes);
typedef SVMS_Result (SVMS_CALL *SVMS_CancelSessionSubmissionsFn)(
    SVMS_Session session);
typedef SVMS_Result (SVMS_CALL *SVMS_CreateRealtimeSessionFn)(
    const SVMS_RealtimeSessionConfig* config,
    const char* soundfont_path_utf8, const char* audio_device_utf8,
    SVMS_Session* out_session);
typedef SVMS_Result (SVMS_CALL *SVMS_StartSessionAudioFn)(
    SVMS_Session session);
typedef SVMS_Result (SVMS_CALL *SVMS_StopSessionAudioFn)(
    SVMS_Session session);
/* Applies one engine live-control command. `result_text_utf8` (optional)
 * receives a truncated, NUL-terminated human-readable outcome. */
typedef SVMS_Result (SVMS_CALL *SVMS_SendRuntimeCommandFn)(
    SVMS_Session session, uint32_t command, uint32_t param,
    char* result_text_utf8, uint32_t inout_text_bytes);
typedef SVMS_Result (SVMS_CALL *SVMS_GetTelemetryV2Fn)(
    SVMS_Session session, SVMS_TelemetryV2* telemetry);
/* Starts (enable != 0) or stops recording SVMS_CallbackTrace records. The
 * ring is engine-wide; records already in it stay readable after a stop. */
typedef SVMS_Result (SVMS_CALL *SVMS_EnableCallbackTraceFn)(
    SVMS_Session session, uint32_t enable);
/* Copies up to `capacity` records with index >= *inout_next_index, oldest
 * first, and advances *inout_next_index past them. Records overwritten before
 * they were read are skipped: a jump in `index` means records were lost. */
typedef SVMS_Result (SVMS_CALL *SVMS_ReadCallbackTraceFn)(
    SVMS_Session session, uint64_t* inout_next_index,
    SVMS_CallbackTrace* records, uint32_t capacity, uint32_t* out_count);

/* Feeds raw MIDI bytes. Unlike send_system_exclusive the buffer need not be
 * F0..F7 framed: channel messages may use running status (kept across calls)
 * and a SysEx may span several calls. All events share one arrival time and
 * keep byte order. The buffer is copied; the caller may reuse it at once. */
typedef SVMS_Result (SVMS_CALL *SVMS_SendMidiStreamFn)(
    SVMS_Session session, const uint8_t* data, uint32_t size);

/* Same arguments as send_short_batch, for batches the caller already holds in
 * time order (nondecreasing timestamps; equal timestamps keep array order).
 * The events reach the scheduler exactly as send_short_batch would deliver
 * them, minus the ingress ring and compiler hand-off, so a dense player spends
 * far less per event. Returns SVMS_RESULT_UNSUPPORTED, having consumed nothing,
 * when the runtime cannot honour the batch this way (audio not started, CC /
 * bend collapse, minimum note length or note-on coalescing enabled, sharded
 * synth); the caller then sends the same batch with send_short_batch.
 * Differences from send_short_batch: velocity shedding never applies (a full
 * page pool blocks the caller, as lossless ingress does) and the batch is not
 * split by lane. Nothing else about timing or order changes. */
typedef SVMS_Result (SVMS_CALL *SVMS_SendShortBatchDirectFn)(
    SVMS_Session session, const SVMS_ShortEvent* events,
    uint32_t event_count);
typedef SVMS_Result (SVMS_CALL *SVMS_GetTelemetryV3Fn)(
    SVMS_Session session, SVMS_TelemetryV3* telemetry);
typedef SVMS_Result (SVMS_CALL *SVMS_SetLiveParamsFn)(
    SVMS_Session session, uint32_t group_mask, const SVMS_LiveParams* params);
typedef SVMS_Result (SVMS_CALL *SVMS_GetLiveParamsFn)(
    SVMS_Session session, SVMS_LiveParams* params);

/* ── Driver schema (SVMS_CAP_SCHEMA) ──────────────────────────────────────
 * A driver can describe its own controls instead of the caller knowing them in
 * advance: parameters (settable), metrics (read-only numbers) and commands
 * (named actions). Today the Linux daemon serves this on remote sessions; a
 * session whose capabilities lack SVMS_CAP_SCHEMA leaves these pointers NULL.
 *
 * get_schema_json fills `out_utf8` with one JSON document:
 *   {"params":  [{"id","label","group","unit","type":"bool|int|float|enum",
 *                 "min","max","default","options":["..."]}],
 *    "metrics": [{"id","label","unit"}],
 *    "commands":[{"name","label"}],
 *    "info":    {free-form driver facts: soundfont, backend, config_path...}}
 * `*inout_bytes` is the buffer size on entry and the size needed (including
 * the terminating NUL) on return; too small returns SVMS_RESULT_BUFFER_TOO_SMALL.
 * Values and metrics change; the schema only changes on reconnect.
 * Unknown ids return SVMS_RESULT_INVALID_ARGUMENT from the getters and
 * SVMS_RESULT_UNSUPPORTED from the setters. set_param_value waits for the
 * driver's verdict (INVALID_ARGUMENT, RESTART_REQUIRED, BUSY ...). */
typedef SVMS_Result (SVMS_CALL *SVMS_GetSchemaJsonFn)(
    SVMS_Session session, char* out_utf8, uint32_t* inout_bytes);
typedef SVMS_Result (SVMS_CALL *SVMS_GetParamValueFn)(
    SVMS_Session session, const char* id_utf8, double* out_value);
typedef SVMS_Result (SVMS_CALL *SVMS_SetParamValueFn)(
    SVMS_Session session, const char* id_utf8, double value);
typedef SVMS_Result (SVMS_CALL *SVMS_GetMetricValueFn)(
    SVMS_Session session, const char* id_utf8, double* out_value);
typedef SVMS_Result (SVMS_CALL *SVMS_RunCommandFn)(
    SVMS_Session session, const char* name_utf8);

/* ── Offline SoundFont stack (SVMS_CAP_OFFLINE_SOUNDFONT_STACK) ───────────
 * Replaces the SoundFont(s) of an offline session (call between renders).
 * `paths_utf8` is a priority-ordered stack of 1..16 files: the first entry
 * answers a bank/program first, later entries fill in what it lacks. An SFZ
 * in a stack claims only program 0 (Acoustic Grand Piano) unless it is the
 * only font, and is otherwise the last resort. The new stack is parsed first;
 * if anything fails the old one keeps playing (SVMS_RESULT_INTERNAL_ERROR).
 * Sounding voices are cut when the new stack takes over; per-channel
 * assignments are kept (dropped if their entry no longer exists). The loading
 * blocks the caller. */
typedef SVMS_Result (SVMS_CALL *SVMS_SetOfflineSoundFontsFn)(
    SVMS_Session session, const char* const* paths_utf8, uint32_t count);
/* Same, with a per-entry restriction: an entry with bank >= 0 only answers
 * that bank (128 = the percussion channel), and one with program >= 0 only
 * that program; -1 = any. A restricted entry stays out of the way of the rest
 * of the stack, so "this font for drums only" or "this font for program 0 of
 * bank 0" are expressible. Everything else is as set_offline_soundfonts, which
 * is this call with every restriction -1. */
typedef struct SVMS_OfflineSoundFontEntry {
    uint32_t struct_size;
    uint32_t struct_version;
    const char* path_utf8;
    int32_t bank;
    int32_t program;
    uint32_t reserved[4];
} SVMS_OfflineSoundFontEntry;
typedef SVMS_Result (SVMS_CALL *SVMS_SetOfflineSoundFontEntriesFn)(
    SVMS_Session session, const SVMS_OfflineSoundFontEntry* entries,
    uint32_t count);
/* Pins a MIDI channel (0..15) to a stack entry: font 0 = automatic,
 * N = entry N (1-based) answers that channel first and the rest of the stack
 * fills in. SVMS_RESULT_INVALID_ARGUMENT when N exceeds the stack. */
typedef SVMS_Result (SVMS_CALL *SVMS_SetOfflineChannelSoundFontFn)(
    SVMS_Session session, uint32_t channel, uint32_t font);

typedef SVMS_Result (SVMS_CALL *SVMS_GetOutputScopeFn)(
    SVMS_Session session, SVMS_OutputScope* scope);

typedef struct SVMS_Interface {
    uint32_t struct_size;
    uint32_t struct_version;
    uint32_t abi_version;
    uint32_t reserved0;
    uint64_t capabilities;
    uint32_t product_major;
    uint32_t product_minor;
    uint32_t product_patch;
    uint32_t build_number;
    SVMS_CreateSessionFn create_session;
    SVMS_DestroySessionFn destroy_session;
    SVMS_SendShortFn send_short;
    SVMS_SendShortAtQpcFn send_short_at_qpc;
    SVMS_SendShortBatchFn send_short_batch;
    SVMS_SendSystemExclusiveFn send_system_exclusive;
    SVMS_ResetFn reset;
    SVMS_GetTelemetryFn get_telemetry;
    SVMS_GetRuntimeClockFn get_runtime_clock;
    // Optional ABI-1 tail. Check both struct_size and the matching capability
    // before calling when a newer application loads an older runtime.
    SVMS_SendTimedShortBatchFn send_timed_short_batch;
    SVMS_GetOutputClockFn get_output_clock;
    SVMS_GetMonotonicClockFn get_monotonic_clock;
    SVMS_SetIngressModeFn set_ingress_mode;
    SVMS_GetQueueInfoFn get_queue_info;
    SVMS_LoadSoundFontUtf8Fn load_soundfont_utf8;
    SVMS_PanicFn panic;
    SVMS_CreateOfflineSessionFn create_offline_session;
    SVMS_RenderOfflineFn render_offline;
    SVMS_GetOfflineTelemetryFn get_offline_telemetry;
    SVMS_GetConfigJsonFn get_config_json;
    SVMS_PatchConfigJsonFn patch_config_json;
    SVMS_GetConfigPathUtf8Fn get_config_path_utf8;
    // Permanently fences event submission for this real-time session token and
    // wakes blocked lossless calls. Reset/telemetry/destroy remain valid.
    SVMS_CancelSessionSubmissionsFn cancel_session_submissions;
    SVMS_CreateRealtimeSessionFn create_realtime_session;
    SVMS_StartSessionAudioFn start_session_audio;
    SVMS_StopSessionAudioFn stop_session_audio;
    SVMS_SendRuntimeCommandFn send_runtime_command;
    SVMS_GetTelemetryV2Fn get_telemetry_v2;
    SVMS_EnableCallbackTraceFn enable_callback_trace;
    SVMS_ReadCallbackTraceFn read_callback_trace;
    SVMS_SendMidiStreamFn send_midi_stream;
    SVMS_SendShortBatchDirectFn send_short_batch_direct;
    SVMS_GetTelemetryV3Fn get_telemetry_v3;
    SVMS_SetLiveParamsFn set_live_params;
    SVMS_GetLiveParamsFn get_live_params;
    SVMS_GetSchemaJsonFn get_schema_json;
    SVMS_GetParamValueFn get_param_value;
    SVMS_SetParamValueFn set_param_value;
    SVMS_GetMetricValueFn get_metric_value;
    SVMS_RunCommandFn run_command;
    SVMS_SetOfflineSoundFontsFn set_offline_soundfonts;
    SVMS_SetOfflineChannelSoundFontFn set_offline_channel_soundfont;
    SVMS_SetOfflineSoundFontEntriesFn set_offline_soundfont_entries;
    SVMS_GetOutputScopeFn get_output_scope;
} SVMS_Interface;

/* ── Remote attach (SVMS_CAP_REMOTE) ──────────────────────────────────────
 * Talk to an SVMS engine running in ANOTHER process (a MIDI app that loaded
 * winmm.dll / SVMSAPI.dll / libsvmsapi.so) the way the SVMS configurator does.
 * These are exported next to SVMS_GetInterface and need no local engine: load
 * the module, enumerate, attach. The transport is private to the module
 * (shared memory on Windows, a Unix socket on Linux); do not depend on it.
 *
 * An attached session is an SVMS_Interface whose capabilities are
 * SVMS_CAP_REMOTE plus what the host can serve over the link: RUNTIME_COMMANDS,
 * LIVE_PARAMS and TELEMETRY_V3. Everything else (MIDI events, offline
 * sessions, config JSON, ...) is NULL: events belong to the host's own
 * clients. Remote semantics differ from in-process ones in three ways:
 *  - get_telemetry_v3 fills the fields the link carries. Census counters the
 *    link does not carry (lateness, shedding, collapse, render paths, ...)
 *    stay zero.
 *  - get_live_params returns the state the host last APPLIED (as telemetry
 *    reports it), not the requested one.
 *  - send_runtime_command only reaches commands the host implements; a
 *    command it does not know returns SVMS_RESULT_UNSUPPORTED.
 * Calls are serialized per session; sessions are independent. */
typedef struct SVMS_HostInfo {
    uint32_t struct_size;
    uint32_t struct_version;
    uint32_t pid;
    uint32_t arch_class;
    uint32_t product_major;
    uint32_t product_minor;
    uint32_t product_patch;
    uint32_t build_number;
    uint32_t release_channel;
    uint32_t protocol_min;
    uint32_t protocol_max;
    uint32_t fresh;                 /* heartbeat is recent */
    uint32_t has_version_identity;  /* product_* / build_number are valid */
    uint32_t reserved0;
    uint64_t capability_flags;      /* host link capabilities (not SVMS_CAP_*) */
    uint64_t session_id;
    uint32_t reserved[4];
} SVMS_HostInfo;

/* Fills up to `capacity` entries, returns the number written. */
SVMS_PUBLIC uint32_t SVMS_CALL SVMS_Remote_EnumerateHosts(
    SVMS_HostInfo* out_hosts, uint32_t capacity);

/* Attach to the host with this pid. On success `out_table` holds the remote
 * function table (struct_size set; at most out_table_size bytes written) and
 * `out_session` the handle to pass to it. Release with out_table->destroy_session. */
SVMS_PUBLIC SVMS_Result SVMS_CALL SVMS_Remote_Attach(
    uint32_t pid, uint32_t out_table_size, SVMS_Interface* out_table,
    SVMS_Session* out_session);

/* *out_alive = 1 when the host answered within timeout_ms. */
SVMS_PUBLIC SVMS_Result SVMS_CALL SVMS_Remote_IsAlive(
    SVMS_Session session, uint32_t timeout_ms, uint32_t* out_alive);

/* Per-call timeout for a remote session's commands (default 1500 ms). The
 * configurator polls with short timeouts from its UI thread. */
SVMS_PUBLIC SVMS_Result SVMS_CALL SVMS_Remote_SetTimeout(
    SVMS_Session session, uint32_t timeout_ms);

// Permanent bootstrap symbol. Function-table fields are append-only within an
// ABI version. The runtime writes at most caller_table_size bytes and reports
// its complete table size in struct_size.
SVMS_PUBLIC SVMS_Result SVMS_CALL SVMS_GetInterface(
    uint32_t requested_abi, uint32_t caller_table_size,
    SVMS_Interface* out_interface);

#ifdef __cplusplus
} // extern "C"

static_assert(sizeof(SVMS_SessionConfig) == 64,
              "SVMS_SessionConfig ABI changed");
static_assert(sizeof(SVMS_ShortEvent) == 16,
              "SVMS_ShortEvent ABI changed");
static_assert(sizeof(SVMS_TimedShortEvent) == 16,
              "SVMS_TimedShortEvent ABI changed");
static_assert(sizeof(SVMS_QueueInfo) == 88,
              "SVMS_QueueInfo ABI changed");
static_assert(sizeof(SVMS_OfflineSessionConfig) == 80,
              "SVMS_OfflineSessionConfig ABI changed");
static_assert(sizeof(SVMS_OfflineEvent) == 16,
              "SVMS_OfflineEvent ABI changed");
static_assert(sizeof(SVMS_OfflineTelemetry) == 208,
              "SVMS_OfflineTelemetry ABI changed");
static_assert(sizeof(SVMS_RealtimeSessionConfig) == 96,
              "SVMS_RealtimeSessionConfig ABI changed");
static_assert(sizeof(SVMS_TelemetryV1) == 128,
              "SVMS_TelemetryV1 ABI changed");
static_assert(sizeof(SVMS_TelemetryV2) == 280,
              "SVMS_TelemetryV2 ABI changed");
static_assert(sizeof(SVMS_LiveParams) == 116,
              "SVMS_LiveParams ABI changed");
static_assert(sizeof(SVMS_CallbackTrace) == 208,
              "SVMS_CallbackTrace ABI changed");
#endif

#endif
