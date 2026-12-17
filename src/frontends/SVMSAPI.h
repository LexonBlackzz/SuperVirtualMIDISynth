#ifndef SVMSAPI_H
#define SVMSAPI_H

// ═══════════════════════════════════════════════════════════════════════
//  SVMSAPI.h — single-header integration for SuperVirtualMIDISynth API
// ═══════════════════════════════════════════════════════════════════════
//
//  PLAYERS: include this header in exactly one source file (it works
//  from C and C++) and call
//  IsKDMAPIAvailable() / InitializeKDMAPIStream() / SendDirectDataNoBuf()
//  exactly like the OmniMIDI KDMAPI header. The DLL is located and bound
//  automatically; there is no import library. Code written against
//  OmniMIDI.h ports by swapping the include — the entry-point names are
//  identical.
//
//    SVMSAPI_Load()   — optional: bind explicitly, check the result
//    SVMSAPI_Unload() — optional: release the module
//
//  By default the host loads SVMSAPI.dll. To drive a different KDMAPI
//  synth (OmniMIDI, or any compatible implementation) define the module
//  name before including:
//
//    #define SVMSAPI_MODULE_NAME L"OmniMIDI\\OmniMIDI.dll"
//    #include "frontends/SVMSAPI.h"
//
//  SYNTH AUTHORS: the SVMS-API BACKEND CONTRACT at the bottom of this
//  header defines the C ABI a synthesizer DLL implements so SVMSAPI.dll
//  (or any SVMS-API host) can load it as a MIDI event sink. The host owns
//  event pacing, ordering and shedding; the backend owns synthesis and
//  audio output.
//
//  Binding model: LoadLibrary + GetProcAddress on first use, from the
//  calling thread. Every wrapper is safe to call when no DLL was found —
//  it returns the documented failure value instead of crashing.
// ═══════════════════════════════════════════════════════════════════════

#include <stdint.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>  /* MIDIHDR, MMSYSERR_*; windows.h omits it under LEAN_AND_MEAN */
#elif !defined(SVMSAPI_NO_CLIENT_BINDERS)
#include <dlfcn.h>
#endif

#ifndef SVMSAPI_MODULE_NAME
#ifdef _WIN32
#define SVMSAPI_MODULE_NAME L"SVMSAPI.dll"
#else
#define SVMSAPI_MODULE_NAME "libsvmsapi.so"
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if !defined(SVMSAPI_NO_CLIENT_BINDERS) && defined(_WIN32)
/* ── Binding plumbing ──────────────────────────────────────────────── */

typedef BOOL   (WINAPI *SVMSAPI_ReturnKDMAPIVerFn)(LPDWORD, LPDWORD, LPDWORD, LPDWORD);
typedef BOOL   (WINAPI *SVMSAPI_IsAvailableFn)(void);
typedef BOOL   (WINAPI *SVMSAPI_InitStreamFn)(void);
typedef BOOL   (WINAPI *SVMSAPI_TermStreamFn)(void);
typedef VOID   (WINAPI *SVMSAPI_ResetStreamFn)(void);
typedef BOOL   (WINAPI *SVMSAPI_SendCustomEventFn)(DWORD, DWORD, DWORD);
typedef VOID   (WINAPI *SVMSAPI_SendDirectDataFn)(DWORD);
typedef UINT   (WINAPI *SVMSAPI_SendDirectLongDataFn)(MIDIHDR*, UINT);
typedef UINT   (WINAPI *SVMSAPI_SendDirectLongDataNoBufFn)(LPSTR, DWORD);
typedef UINT   (WINAPI *SVMSAPI_PrepareLongDataFn)(MIDIHDR*, UINT);
typedef UINT   (WINAPI *SVMSAPI_UnprepareLongDataFn)(MIDIHDR*, UINT);
typedef BOOL   (WINAPI *SVMSAPI_DriverSettingsFn)(DWORD, DWORD, LPVOID, UINT);
typedef VOID*  (WINAPI *SVMSAPI_GetDebugInfoFn)(void);
typedef VOID   (WINAPI *SVMSAPI_LoadFontsListFn)(LPWSTR);
typedef DWORD64(WINAPI *SVMSAPI_TimeGetTime64Fn)(void);

static HMODULE                        SVMSAPI_module = NULL;
static SVMSAPI_ReturnKDMAPIVerFn      SVMSAPI_ReturnKDMAPIProc = NULL;
static SVMSAPI_IsAvailableFn          SVMSAPI_IsAvailableProc = NULL;
static SVMSAPI_InitStreamFn           SVMSAPI_InitStreamProc = NULL;
static SVMSAPI_TermStreamFn           SVMSAPI_TermStreamProc = NULL;
static SVMSAPI_ResetStreamFn          SVMSAPI_ResetStreamProc = NULL;
static SVMSAPI_SendCustomEventFn      SVMSAPI_SendCustomEventProc = NULL;
static SVMSAPI_SendDirectDataFn       SVMSAPI_SendDirectDataProc = NULL;
static SVMSAPI_SendDirectDataFn       SVMSAPI_SendDirectDataNoBufProc = NULL;
static SVMSAPI_SendDirectLongDataFn   SVMSAPI_SendDirectLongDataProc = NULL;
static SVMSAPI_SendDirectLongDataNoBufFn SVMSAPI_SendDirectLongDataNoBufProc = NULL;
static SVMSAPI_PrepareLongDataFn      SVMSAPI_PrepareLongDataProc = NULL;
static SVMSAPI_UnprepareLongDataFn    SVMSAPI_UnprepareLongDataProc = NULL;
static SVMSAPI_DriverSettingsFn       SVMSAPI_DriverSettingsProc = NULL;
static SVMSAPI_GetDebugInfoFn         SVMSAPI_GetDebugInfoProc = NULL;
static SVMSAPI_LoadFontsListFn        SVMSAPI_LoadFontsListProc = NULL;
static SVMSAPI_TimeGetTime64Fn        SVMSAPI_TimeGetTime64Proc = NULL;

/* Loads and binds the synth DLL. Returns TRUE when every core export was
 * found. Safe to call repeatedly; the module is only loaded once. */
static BOOL SVMSAPI_Load(void) {
    if (SVMSAPI_module) return TRUE;
    const HMODULE module = LoadLibraryW(SVMSAPI_MODULE_NAME);
    if (!module) return FALSE;
    const FARPROC ok = GetProcAddress(module, "IsKDMAPIAvailable");
    if (!ok) { FreeLibrary(module); return FALSE; }
    SVMSAPI_ReturnKDMAPIProc = (SVMSAPI_ReturnKDMAPIVerFn)(void*)GetProcAddress(module, "ReturnKDMAPIVer");
    SVMSAPI_IsAvailableProc = (SVMSAPI_IsAvailableFn)(void*)GetProcAddress(module, "IsKDMAPIAvailable");
    SVMSAPI_InitStreamProc = (SVMSAPI_InitStreamFn)(void*)GetProcAddress(module, "InitializeKDMAPIStream");
    SVMSAPI_TermStreamProc = (SVMSAPI_TermStreamFn)(void*)GetProcAddress(module, "TerminateKDMAPIStream");
    SVMSAPI_ResetStreamProc = (SVMSAPI_ResetStreamFn)(void*)GetProcAddress(module, "ResetKDMAPIStream");
    SVMSAPI_SendCustomEventProc = (SVMSAPI_SendCustomEventFn)(void*)GetProcAddress(module, "SendCustomEvent");
    SVMSAPI_SendDirectDataProc = (SVMSAPI_SendDirectDataFn)(void*)GetProcAddress(module, "SendDirectData");
    SVMSAPI_SendDirectDataNoBufProc = (SVMSAPI_SendDirectDataFn)(void*)GetProcAddress(module, "SendDirectDataNoBuf");
    SVMSAPI_SendDirectLongDataProc = (SVMSAPI_SendDirectLongDataFn)(void*)GetProcAddress(module, "SendDirectLongData");
    SVMSAPI_SendDirectLongDataNoBufProc = (SVMSAPI_SendDirectLongDataNoBufFn)(void*)GetProcAddress(module, "SendDirectLongDataNoBuf");
    SVMSAPI_PrepareLongDataProc = (SVMSAPI_PrepareLongDataFn)(void*)GetProcAddress(module, "PrepareLongData");
    SVMSAPI_UnprepareLongDataProc = (SVMSAPI_UnprepareLongDataFn)(void*)GetProcAddress(module, "UnprepareLongData");
    SVMSAPI_DriverSettingsProc = (SVMSAPI_DriverSettingsFn)(void*)GetProcAddress(module, "DriverSettings");
    SVMSAPI_GetDebugInfoProc = (SVMSAPI_GetDebugInfoFn)(void*)GetProcAddress(module, "GetDriverDebugInfo");
    SVMSAPI_LoadFontsListProc = (SVMSAPI_LoadFontsListFn)(void*)GetProcAddress(module, "LoadCustomSoundFontsList");
    SVMSAPI_TimeGetTime64Proc = (SVMSAPI_TimeGetTime64Fn)(void*)GetProcAddress(module, "timeGetTime64");
    SVMSAPI_module = module;
    return TRUE;
}

static void SVMSAPI_Unload(void) {
    if (!SVMSAPI_module) return;
    FreeLibrary(SVMSAPI_module);
    SVMSAPI_module = NULL;
    SVMSAPI_ReturnKDMAPIProc = NULL;
    SVMSAPI_IsAvailableProc = NULL;
    SVMSAPI_InitStreamProc = NULL;
    SVMSAPI_TermStreamProc = NULL;
    SVMSAPI_ResetStreamProc = NULL;
    SVMSAPI_SendCustomEventProc = NULL;
    SVMSAPI_SendDirectDataProc = NULL;
    SVMSAPI_SendDirectDataNoBufProc = NULL;
    SVMSAPI_SendDirectLongDataProc = NULL;
    SVMSAPI_SendDirectLongDataNoBufProc = NULL;
    SVMSAPI_PrepareLongDataProc = NULL;
    SVMSAPI_UnprepareLongDataProc = NULL;
    SVMSAPI_DriverSettingsProc = NULL;
    SVMSAPI_GetDebugInfoProc = NULL;
    SVMSAPI_LoadFontsListProc = NULL;
    SVMSAPI_TimeGetTime64Proc = NULL;
}

/* ── KDMAPI-compatible entry points (names match OmniMIDI.h) ───────── */

static BOOL IsKDMAPIAvailable(void) {
    return SVMSAPI_Load() && SVMSAPI_IsAvailableProc
        ? SVMSAPI_IsAvailableProc() : FALSE;
}

static BOOL InitializeKDMAPIStream(void) {
    return SVMSAPI_Load() && SVMSAPI_InitStreamProc
        ? SVMSAPI_InitStreamProc() : FALSE;
}

static BOOL TerminateKDMAPIStream(void) {
    return SVMSAPI_Load() && SVMSAPI_TermStreamProc
        ? SVMSAPI_TermStreamProc() : FALSE;
}

static VOID ResetKDMAPIStream(void) {
    if (SVMSAPI_Load() && SVMSAPI_ResetStreamProc) SVMSAPI_ResetStreamProc();
}

static BOOL ReturnKDMAPIVer(LPDWORD major, LPDWORD minor,
                            LPDWORD build, LPDWORD revision) {
    return SVMSAPI_Load() && SVMSAPI_ReturnKDMAPIProc
        ? SVMSAPI_ReturnKDMAPIProc(major, minor, build, revision) : FALSE;
}

static VOID SendDirectData(DWORD dwMsg) {
    if (SVMSAPI_Load() && SVMSAPI_SendDirectDataProc)
        SVMSAPI_SendDirectDataProc(dwMsg);
}

static VOID SendDirectDataNoBuf(DWORD dwMsg) {
    if (SVMSAPI_Load() && SVMSAPI_SendDirectDataNoBufProc)
        SVMSAPI_SendDirectDataNoBufProc(dwMsg);
}

static BOOL SendCustomEvent(DWORD eventtype, DWORD chan, DWORD param) {
    return SVMSAPI_Load() && SVMSAPI_SendCustomEventProc
        ? SVMSAPI_SendCustomEventProc(eventtype, chan, param) : FALSE;
}

static UINT SendDirectLongData(MIDIHDR* header, UINT headerSize) {
    return SVMSAPI_Load() && SVMSAPI_SendDirectLongDataProc
        ? SVMSAPI_SendDirectLongDataProc(header, headerSize)
        : MMSYSERR_INVALPARAM;
}

static UINT SendDirectLongDataNoBuf(LPSTR data, DWORD size) {
    return SVMSAPI_Load() && SVMSAPI_SendDirectLongDataNoBufProc
        ? SVMSAPI_SendDirectLongDataNoBufProc(data, size)
        : MMSYSERR_INVALPARAM;
}

static UINT PrepareLongData(MIDIHDR* header, UINT headerSize) {
    return SVMSAPI_Load() && SVMSAPI_PrepareLongDataProc
        ? SVMSAPI_PrepareLongDataProc(header, headerSize)
        : MMSYSERR_INVALPARAM;
}

static UINT UnprepareLongData(MIDIHDR* header, UINT headerSize) {
    return SVMSAPI_Load() && SVMSAPI_UnprepareLongDataProc
        ? SVMSAPI_UnprepareLongDataProc(header, headerSize)
        : MMSYSERR_INVALPARAM;
}

static BOOL DriverSettings(DWORD setting, DWORD mode, LPVOID value,
                           UINT cbValue) {
    return SVMSAPI_Load() && SVMSAPI_DriverSettingsProc
        ? SVMSAPI_DriverSettingsProc(setting, mode, value, cbValue) : FALSE;
}

/* Opaque handle: the debug-info layout is implementation specific
 * (OmniMIDI, SVMS and other KDMAPI synths differ). */
static VOID* GetDriverDebugInfo(void) {
    return SVMSAPI_Load() && SVMSAPI_GetDebugInfoProc ? SVMSAPI_GetDebugInfoProc() : NULL;
}

static VOID LoadCustomSoundFontsList(LPWSTR directory) {
    if (SVMSAPI_Load() && SVMSAPI_LoadFontsListProc) SVMSAPI_LoadFontsListProc(directory);
}

static DWORD64 timeGetTime64(void) {
    return SVMSAPI_Load() && SVMSAPI_TimeGetTime64Proc ? SVMSAPI_TimeGetTime64Proc() : 0u;
}

#endif /* !SVMSAPI_NO_CLIENT_BINDERS && _WIN32 */

/* ═══════════════════════════════════════════════════════════════════════
 *  SVMS API
 * ═══════════════════════════════════════════════════════════════════════
 *
 *  Plain named exports of SVMSAPI.dll / winmm.dll / libsvmsapi.so. The
 *  wrappers below bind them on first use; a call whose export is missing
 *  (an older SVMS) returns SVMS_RESULT_UNSUPPORTED, and every call returns
 *  SVMS_RESULT_NOT_INITIALIZED when no SVMS module could be loaded.
 *
 *  Sessions: SVMS_Open(kind, options, &session). SHARED is the process
 *  engine (the one KDMAPI and winmm drive), ISOLATED a private realtime
 *  engine, OFFLINE a private engine you pull audio from with SVMS_Render,
 *  REMOTE the engine inside another process (options {"pid": N}). Options
 *  are config keys, e.g. {"audio.sample_rate": 48000}; unknown keys are
 *  ignored.
 *
 *  Events: packed short messages 0x00vvkkss (status in the low byte), SysEx,
 *  raw MIDI byte streams, and timed batches on the session clock
 *  (SVMS_GetClock, nanoseconds). On an offline session the clock starts at
 *  the first rendered frame and advances only by SVMS_Render.
 *
 *  Settings: SVMS_Get / SVMS_Set take the config.json key ("reverb.mix",
 *  "synth.core") and a JSON value as text ("0.5", "true", "\"v4\"").
 *  SVMS_Set applies live (OK) or stores the value until a restart
 *  (SVMS_RESULT_RESTART_REQUIRED). SVMS_Save writes the config file.
 *  SVMS_GetMetrics returns every number SVMS reports as one JSON object,
 *  SVMS_GetMetric one of them. SVMS_Run runs a named action with JSON
 *  arguments and result. "restart" applies the waiting settings: soft (the
 *  default) rebuilds the engine inside the host and refuses, naming the keys,
 *  when one needs {"mode":"hard"}; event calls return SVMS_RESULT_BUSY while
 *  it runs. SVMS_GetSchema
 *  describes every setting, metric and action with labels, so a client can
 *  show controls it was never written for.
 *
 *  Text output: pass the buffer and its size in *inout_bytes; NULL asks for
 *  the size. A short buffer returns SVMS_RESULT_BUFFER_TOO_SMALL with the
 *  needed size (including the terminating NUL). SVMS_Run runs the action on
 *  every call: with NULL it runs, returns the action's result and the output
 *  size; 64 KiB holds any action's output.
 *
 *  Compatibility: an unknown key, metric or action returns
 *  SVMS_RESULT_UNSUPPORTED. Keys never change meaning and exports are never
 *  removed.
 */

#ifndef SVMS_CALL
#ifdef _WIN32
#define SVMS_CALL __cdecl
#else
#define SVMS_CALL
#endif
#endif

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
    SVMS_RESULT_RESTART_REQUIRED = 9,  /* valid request; applies after a restart */
    SVMS_RESULT_LOAD_FAILED = 10,
    SVMS_RESULT_BUSY = 11              /* try again shortly */
} SVMS_Result;
#endif /* SVMS_CORE_TYPES_DEFINED */

enum {
    SVMS_OPEN_SHARED = 0,
    SVMS_OPEN_ISOLATED = 1,
    SVMS_OPEN_OFFLINE = 2,
    SVMS_OPEN_REMOTE = 3
};

typedef struct SVMS_TimedEvent {
    uint64_t time_ns;   /* session clock (SVMS_GetClock) */
    uint32_t message;   /* packed short message */
    uint32_t reserved;  /* 0 */
} SVMS_TimedEvent;

/* X(name, parameters, arguments) for every export of the SVMS API. */
#define SVMSAPI_CALLS(X)                                                                   \
    X(Open, (uint32_t kind, const char* options_json, SVMS_Session* out_session),          \
      (kind, options_json, out_session))                                                    \
    X(Close, (SVMS_Session session), (session))                                             \
    X(ListHosts, (char* out_json, uint32_t* inout_bytes), (out_json, inout_bytes))          \
    X(Render, (SVMS_Session session, float* left, float* right, uint32_t frames),          \
      (session, left, right, frames))                                                       \
    X(SendShort, (SVMS_Session session, uint32_t message), (session, message))              \
    X(SendShortBatch, (SVMS_Session session, const uint32_t* messages, uint32_t count),    \
      (session, messages, count))                                                           \
    X(SendTimedBatch, (SVMS_Session session, const SVMS_TimedEvent* events, uint32_t count),\
      (session, events, count))                                                             \
    X(SendSysEx, (SVMS_Session session, const uint8_t* data, uint32_t size),               \
      (session, data, size))                                                                \
    X(SendMidiStream, (SVMS_Session session, const uint8_t* data, uint32_t size),          \
      (session, data, size))                                                                \
    X(Reset, (SVMS_Session session), (session))                                             \
    X(Panic, (SVMS_Session session), (session))                                             \
    X(GetClock, (SVMS_Session session, uint64_t* now_ns), (session, now_ns))                \
    X(Get, (SVMS_Session session, const char* key, char* out_json, uint32_t* inout_bytes), \
      (session, key, out_json, inout_bytes))                                                \
    X(Set, (SVMS_Session session, const char* key, const char* json_value),                \
      (session, key, json_value))                                                           \
    X(Save, (SVMS_Session session), (session))                                              \
    X(GetMetrics, (SVMS_Session session, const char* filter, char* out_json,               \
                   uint32_t* inout_bytes), (session, filter, out_json, inout_bytes))        \
    X(GetMetric, (SVMS_Session session, const char* id, double* out_value),                \
      (session, id, out_value))                                                             \
    X(Run, (SVMS_Session session, const char* name, const char* args_json, char* out_json, \
            uint32_t* inout_bytes), (session, name, args_json, out_json, inout_bytes))      \
    X(GetSchema, (SVMS_Session session, const char* max_version, char* out_json,           \
                  uint32_t* inout_bytes), (session, max_version, out_json, inout_bytes))

#define SVMSAPI_DECLARE_FN(name, params, args) \
    typedef SVMS_Result (SVMS_CALL *SVMSAPI_##name##Fn) params;
SVMSAPI_CALLS(SVMSAPI_DECLARE_FN)
#undef SVMSAPI_DECLARE_FN

#ifdef SVMSAPI_NO_CLIENT_BINDERS
/* The implementing module: plain prototypes. */
#if defined(_WIN32)
#define SVMSAPI_EXPORT
#else
#define SVMSAPI_EXPORT __attribute__((visibility("default")))
#endif
#define SVMSAPI_DECLARE_EXPORT(name, params, args) \
    SVMSAPI_EXPORT SVMS_Result SVMS_CALL SVMS_##name params;
SVMSAPI_CALLS(SVMSAPI_DECLARE_EXPORT)
#undef SVMSAPI_DECLARE_EXPORT
#else
/* Clients: bound on first use. */
#ifdef _WIN32
static HMODULE SVMSAPI_api_module = NULL;
#define SVMSAPI_API_SYM(name) ((void*)GetProcAddress(SVMSAPI_api_module, name))
#else
static void* SVMSAPI_api_module = NULL;
#define SVMSAPI_API_SYM(name) dlsym(SVMSAPI_api_module, name)
#endif
#define SVMSAPI_DECLARE_PTR(name, params, args) static SVMSAPI_##name##Fn SVMSAPI_p_##name = NULL;
SVMSAPI_CALLS(SVMSAPI_DECLARE_PTR)
#undef SVMSAPI_DECLARE_PTR

/* Loads the module for the SVMS API. Returns nonzero when it loaded; the
 * individual calls may still be missing on an older SVMS. */
static int SVMSAPI_LoadApi(void) {
    if (SVMSAPI_api_module) return 1;
#ifdef _WIN32
    SVMSAPI_api_module = LoadLibraryW(SVMSAPI_MODULE_NAME);
#else
    SVMSAPI_api_module = dlopen(SVMSAPI_MODULE_NAME, RTLD_NOW | RTLD_LOCAL);
#endif
    if (!SVMSAPI_api_module) return 0;
#define SVMSAPI_BIND(name, params, args) \
    SVMSAPI_p_##name = (SVMSAPI_##name##Fn)SVMSAPI_API_SYM("SVMS_" #name);
    SVMSAPI_CALLS(SVMSAPI_BIND)
#undef SVMSAPI_BIND
    return 1;
}

static void SVMSAPI_UnloadApi(void) {
    if (!SVMSAPI_api_module) return;
#ifdef _WIN32
    FreeLibrary(SVMSAPI_api_module);
#else
    dlclose(SVMSAPI_api_module);
#endif
    SVMSAPI_api_module = NULL;
#define SVMSAPI_CLEAR(name, params, args) SVMSAPI_p_##name = NULL;
    SVMSAPI_CALLS(SVMSAPI_CLEAR)
#undef SVMSAPI_CLEAR
}

#define SVMSAPI_WRAP(name, params, args)                                  \
    static SVMS_Result SVMS_##name params {                               \
        if (!SVMSAPI_LoadApi()) return SVMS_RESULT_NOT_INITIALIZED;       \
        return SVMSAPI_p_##name ? SVMSAPI_p_##name args                   \
                                : SVMS_RESULT_UNSUPPORTED;                \
    }
SVMSAPI_CALLS(SVMSAPI_WRAP)
#undef SVMSAPI_WRAP
#endif /* SVMSAPI_NO_CLIENT_BINDERS */

/* ═══════════════════════════════════════════════════════════════════════
 *  SVMS-API BACKEND CONTRACT v1
 * ═══════════════════════════════════════════════════════════════════════
 *
 *  A synthesizer that implements this interface ships as a DLL exporting
 *  one symbol, SVMSBackend_GetInterface. Any SVMS-API host (SVMSAPI.dll
 *  today) can then load it as a MIDI event sink: the host owns event
 *  pacing (ordering, throttling to playback time, shedding, CC collapse),
 *  the backend owns synthesis and audio output. This mirrors how KDMAPI
 *  synths plug into players — except the host, not the player, does the
 *  pipeline work, so a minimal backend only needs to consume MIDI and
 *  make sound.
 *
 *  Contract rules:
 *   * The host calls SVMSBackend_GetInterface once, with out->struct_size
 *     preset to sizeof(SVMSBackendInterface). The backend fills the table
 *     and returns 0, or returns non-zero to refuse (wrong struct_size).
 *   * initialize() is called once before any send and returns 0 on
 *     success. reset() is a hard all-notes-off; shutdown() after the
 *     final send.
 *   * All functions are called from one host thread at a time. Backends
 *     may dispatch internally to their own audio thread.
 *   * send_short consumes a packed short MIDI message 0x00sskkvv (status
 *     byte, data1, data2). It must not block: the host may deliver
 *     hundreds of thousands of messages per second. Returning non-zero
 *     means the message was consumed; the host does not retry.
 *   * send_short_batch (optional, advertise SVMSBACKEND_CAP_BATCH) is a
 *     best-effort ordered batch of packed short messages. The host uses
 *     it only when advertised; otherwise it loops send_short.
 *   * System exclusive (long) data and master-level controls are not part
 *     of v1 and are not delivered.
 */

#define SVMSBACKEND_API_VERSION 1u

/* Capability flags for SVMSBackendInterface::capabilities. */
#define SVMSBACKEND_CAP_BATCH 0x00000001u

typedef struct SVMSBackendOpenParams {
    unsigned int struct_size;   /* set to sizeof(SVMSBackendOpenParams)    */
    unsigned int sample_rate;   /* host playback rate, informational       */
    unsigned int buffer_frames; /* host dispatch granularity, frames       */
    unsigned int voices_hint;   /* suggested polyphony, 0 = backend choice */
} SVMSBackendOpenParams;

typedef struct SVMSBackendInterface {
    unsigned int struct_size;   /* host presets sizeof(*this)              */
    unsigned int api_version;   /* backend sets SVMSBACKEND_API_VERSION    */
    unsigned int capabilities;  /* SVMSBACKEND_CAP_* bitmask               */
    void* user;                 /* backend-private, passed back verbatim   */

    int (*initialize)(void* user, const SVMSBackendOpenParams* params);
    void (*shutdown)(void* user);
    void (*reset)(void* user);
    unsigned int (*send_short)(void* user, unsigned int msg);
    unsigned int (*send_short_batch)(void* user, const unsigned int* msgs,
                                     unsigned int count);
} SVMSBackendInterface;

typedef unsigned int (*SVMSBackendGetInterfaceFn)(SVMSBackendInterface* out);

#define SVMSBACKEND_GETINTERFACE_NAME "SVMSBackend_GetInterface"

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVMSAPI_H */
