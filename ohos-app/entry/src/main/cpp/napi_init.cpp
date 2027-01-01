// NAPI module entry (`libentry.so`, nm_modname = "entry") bridging ArkUI
// XComponent + NativeVSync to the Rust cdylib's `rune_ohos_*` C ABI.
#include "ime_bridge.h"

#include <ace/xcomponent/native_interface_xcomponent.h>
#include <arkui/native_interface.h>
#include <arkui/native_node.h>
#include <arkui/native_node_napi.h>
#include <arkui/ui_input_event.h>
#include <database/pasteboard/oh_pasteboard.h>
#include <database/udmf/udmf.h>
#include <database/udmf/uds.h>
#include <hilog/log.h>
#include <napi/native_api.h>
#include <native_vsync/native_vsync.h>
#include <native_window/external_window.h>
#include <uv.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

// Exact Rust C ABI exported by the Rune OHOS backend crate (cdylib).
// Function-table layout mirrors `rune_transfer::clipboard::ohos::OhosClipboardCbs`.
struct RuneClipboardCbs {
    int32_t (*write_text)(const uint8_t*, size_t, const uint8_t*, size_t, int32_t);
    intptr_t (*read_text)(uint8_t*, size_t);
    int32_t (*clear)();
    uint64_t (*revision)();
    int32_t (*available)();
};

extern "C" {
int32_t rune_ohos_start();
int32_t rune_ohos_surface_created(void* window, int32_t width_px, int32_t height_px, double scale);
void rune_ohos_surface_changed(void* window, int32_t width_px, int32_t height_px, double scale);
void rune_ohos_surface_destroyed(void* window);
void rune_ohos_frame(int64_t timestamp_ns);
void rune_ohos_touch(int32_t action, uint64_t pointer_id, float x, float y);
void rune_ohos_ime_commit_text(const char* utf8, size_t len);
void rune_ohos_ime_composing_text(const char* utf8, size_t len);
void rune_ohos_ime_delete(int32_t before_chars, int32_t after_chars);
void rune_ohos_ime_finish();
void rune_ohos_ime_cancel();
void rune_ohos_set_app_dirs(const char* config_dir, const char* data_dir, const char* cache_dir);
int64_t rune_ohos_next_frame_delay_ms();
void rune_ohos_set_keyboard_inset(float points_vp);
void rune_ohos_set_wake_callback(uintptr_t cb);
void rune_ohos_set_dark_mode(int32_t dark);
int32_t rune_ohos_key_event(int32_t code, int32_t pressed);
int32_t rune_ohos_mouse_event(int32_t action, int32_t button, float x, float y);
int32_t rune_ohos_axis_event(float x, float y, double vertical, double horizontal);
int32_t rune_ohos_file_dialog_complete(uint64_t id, const uint8_t* utf8, size_t len);
void rune_ohos_set_file_dialog_callback(uintptr_t cb);
int32_t rune_ohos_clipboard_register_hooks(const RuneClipboardCbs* cbs);
void rune_ohos_set_open_url_callback(uintptr_t cb);
}

namespace {

std::atomic<uint64_t> g_clipRevision{1};

int32_t ClipboardWriteCB(const uint8_t* text, size_t tlen, const uint8_t* html, size_t hlen,
                         int32_t secret) {
    (void)html;
    (void)hlen;
    (void)secret;
    std::string copy;
    if (text != nullptr && tlen > 0) {
        copy.assign(reinterpret_cast<const char*>(text), tlen);
    }
    OH_Pasteboard* pb = OH_Pasteboard_Create();
    if (pb == nullptr) {
        return -1;
    }
    int32_t rc = -1;
    OH_UdsPlainText* plain = OH_UdsPlainText_Create();
    OH_UdmfRecord* rec = OH_UdmfRecord_Create();
    OH_UdmfData* data = OH_UdmfData_Create();
    if (plain != nullptr && rec != nullptr && data != nullptr) {
        OH_UdsPlainText_SetContent(plain, copy.c_str());
        if (OH_UdmfRecord_AddPlainText(rec, plain) == 0 && OH_UdmfData_AddRecord(data, rec) == 0 &&
            OH_Pasteboard_SetData(pb, data) == 0) {
            rc = 0;
        }
    }
    if (data != nullptr) { OH_UdmfData_Destroy(data); }
    if (rec != nullptr) { OH_UdmfRecord_Destroy(rec); }
    if (plain != nullptr) { OH_UdsPlainText_Destroy(plain); }
    OH_Pasteboard_Destroy(pb);
    if (rc == 0) {
        g_clipRevision.fetch_add(1, std::memory_order_relaxed);
    }
    return rc;
}

intptr_t ClipboardReadCB(uint8_t* buf, size_t cap) {
    if (buf == nullptr || cap == 0) {
        return -1;
    }
    OH_Pasteboard* pb = OH_Pasteboard_Create();
    if (pb == nullptr) {
        return -1;
    }
    intptr_t result = -1;
    int status = -1;
    OH_UdmfData* data = OH_Pasteboard_GetData(pb, &status);
    if (data != nullptr && status == 0) {
        result = 0;
        OH_UdsPlainText* plain = OH_UdsPlainText_Create();
        if (plain != nullptr && OH_UdmfData_GetPrimaryPlainText(data, plain) == 0) {
            const char* content = OH_UdsPlainText_GetContent(plain);
            if (content != nullptr) {
                size_t len = std::strlen(content);
                size_t n = len < cap ? len : cap;
                std::memcpy(buf, content, n);
                result = static_cast<intptr_t>(n);
            }
        }
        if (plain != nullptr) { OH_UdsPlainText_Destroy(plain); }
        OH_UdmfData_Destroy(data);
    }
    OH_Pasteboard_Destroy(pb);
    return result;
}

int32_t ClipboardClearCB() {
    OH_Pasteboard* pb = OH_Pasteboard_Create();
    if (pb == nullptr) {
        return -1;
    }
    int rc = OH_Pasteboard_ClearData(pb);
    OH_Pasteboard_Destroy(pb);
    if (rc == 0) {
        g_clipRevision.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    return -1;
}

uint64_t ClipboardRevisionCB() {
    return g_clipRevision.load(std::memory_order_relaxed);
}

int32_t ClipboardAvailableCB() {
    return 1;
}

RuneClipboardCbs g_clipboardCbs = {
    &ClipboardWriteCB,
    &ClipboardReadCB,
    &ClipboardClearCB,
    &ClipboardRevisionCB,
    &ClipboardAvailableCB,
};

} // namespace

namespace {

constexpr unsigned int kLogDomain = 0xFF00;
constexpr const char* kLogTag = "RuneNapi";
constexpr const char* kVsyncName = "RuneVSync";

#ifndef OH_NATIVE_XCOMPONENT_OBJ
#define OH_NATIVE_XCOMPONENT_OBJ "__NATIVE_XCOMPONENT_OBJ__"
#endif

std::mutex g_mutex;
OH_NativeXComponent* g_component = nullptr;
void* g_window = nullptr;
int32_t g_widthPx = 0;
int32_t g_heightPx = 0;
double g_scale = 1.0;
bool g_started = false;
bool g_surfaceAlive = false;

OH_NativeVSync* g_vsync = nullptr;
std::atomic<bool> g_vsyncPending{false};
std::atomic<bool> g_foreground{true};
// Once native DispatchTouchEvent has fired, ignore ArkTS `onTouch` duplicates.
std::atomic<bool> g_nativeTouchActive{false};
// Once native NODE_ON_AXIS has fired on the XComponent, ignore ArkTS `onAxisEvent` duplicates.
std::atomic<bool> g_nativeAxisActive{false};
double g_lastNativePinchRatio = 0.0;
float g_lastPointerX = 0.0f;
float g_lastPointerY = 0.0f;
std::atomic<int> g_axisLogCount{0};
std::atomic<int> g_coastLogCount{0};
std::atomic<uint32_t> g_lastModsMask{0};

int32_t EnsureStartedLocked() {
    if (g_started) {
        return 0;
    }
    int32_t rc = rune_ohos_start();
    if (rc == 0) {
        g_started = true;
    } else {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "rune_ohos_start failed: %{public}d", rc);
    }
    return rc;
}

double ScaleLocked() {
    return g_scale > 0.0 ? g_scale : 1.0;
}

void ReadSurfaceSizeLocked(OH_NativeXComponent* component, void* window, int32_t* w, int32_t* h) {
    uint64_t width = 0;
    uint64_t height = 0;
    if (component != nullptr &&
        OH_NativeXComponent_GetXComponentSize(component, window, &width, &height) ==
            OH_NATIVEXCOMPONENT_RESULT_SUCCESS &&
        width > 0 && height > 0) {
        *w = static_cast<int32_t>(width);
        *h = static_cast<int32_t>(height);
    }
}

bool CanRenderLocked() {
    return g_surfaceAlive && g_window != nullptr && g_foreground.load();
}

void RequestVSyncIfNeeded();

uv_async_t g_frameAsync;
bool g_frameAsyncInited = false;
std::atomic<long long> g_pendingFrameTs{0};
uv_async_t g_wakeAsync;
bool g_wakeAsyncInited = false;
// External URL bridge: Rust `Tx::open_url` -> ArkTS `openUrl` handler -> `context.openLink`.
napi_env g_openUrlEnv = nullptr;
napi_ref g_openUrlRef = nullptr;
std::thread::id g_openUrlThread;
std::mutex g_openUrlMutex;
std::deque<std::string> g_openUrlQueue;
uv_async_t g_openUrlAsync;
bool g_openUrlAsyncInited = false;
uv_timer_t g_frameTimer;
bool g_frameTimerInited = false;
std::atomic<bool> g_frameNeeded{true};
std::atomic<double> g_originXvp{0.0};
std::atomic<double> g_originYvp{0.0};
void RequestVSyncIfNeeded();
void ScheduleNextFrame();

void PumpFrameOnUi(int64_t tsNs) {
    if (g_frameTimerInited) {
        uv_timer_stop(&g_frameTimer);
    }
    g_frameNeeded.store(false);
    double scale = 1.0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!CanRenderLocked()) {
            g_frameNeeded.store(true);
            return;
        }
        scale = g_scale > 0.0 ? g_scale : 1.0;
        rune_ohos_frame(tsNs);
    }
    RuneImeBridge_Sync(scale, g_originXvp.load(), g_originYvp.load());
    ScheduleNextFrame();
}

void OnFrameTimer(uv_timer_t* handle) {
    (void)handle;
    g_frameNeeded.store(true);
    PumpFrameOnUi(0);
}

// Runs on the ArkUI UI thread's libuv loop (vsync tick or explicit touch pump).
void OnMainFrameAsync(uv_async_t* handle) {
    (void)handle;
    PumpFrameOnUi(g_pendingFrameTs.load());
}

// Runtime waker delivery (timers, async state changes): coalesce onto the next vsync tick
// so rapid input/animation bursts never stall the UI thread on synchronous swapchain presents.
void OnWakeAsync(uv_async_t* handle) {
    (void)handle;
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

// Registered with Rust `RuntimeCore` waker: may be called on ANY thread (or re-entrantly from
// inside a frame while holding g_mutex), so only set an atomic and post a libuv async handle.
void OnRustWakeCallback() {
    g_frameNeeded.store(true);
    if (g_wakeAsyncInited) {
        uv_async_send(&g_wakeAsync);
    }
}

void OnVSyncCB(long long timestampNs, void* data) {
    (void)data;
    g_vsyncPending.store(false);
    // OH_NativeVSync delivers callbacks on a private vsync thread; marshal to the
    // main thread so Rust's thread-local host state and Runtime are used safely.
    if (g_frameAsyncInited) {
        g_pendingFrameTs.store(static_cast<long long>(timestampNs));
        uv_async_send(&g_frameAsync);
    }
}

// Must NOT be called while holding g_mutex: RequestFrame may wake the vsync
// thread immediately. `g_vsyncPending` deduplicates outstanding requests.
void RequestVSyncIfNeeded() {
    bool canRender = false;
    bool hasVsync = false;
    bool shouldSchedule = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        canRender = CanRenderLocked();
        hasVsync = (g_vsync != nullptr);
        shouldSchedule = canRender && hasVsync && !g_vsyncPending.load();
        if (shouldSchedule) {
            g_vsyncPending.store(true);
        }
    }
    if (shouldSchedule) {
        int rc = OH_NativeVSync_RequestFrame(g_vsync, OnVSyncCB, nullptr);
        if (rc != 0) {
            g_vsyncPending.store(false);
            OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "RequestFrame failed: %{public}d", rc);
            hasVsync = false;
        }
    }
    if (canRender && !hasVsync) {
        static thread_local bool inFallback = false;
        if (!inFallback) {
            inFallback = true;
            PumpFrameOnUi(0);
            inFallback = false;
        }
    }
}

// Demand-driven frame scheduling (UI thread only, never holding g_mutex).
void ScheduleNextFrame() {
    if (!g_foreground.load()) {
        return;
    }
    int64_t delayMs = -1;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!CanRenderLocked()) {
            return;
        }
        delayMs = rune_ohos_next_frame_delay_ms();
    }
    if (delayMs == 0 || g_frameNeeded.load()) {
        RequestVSyncIfNeeded();
    } else if (delayMs > 0 && g_frameTimerInited) {
        uv_timer_start(&g_frameTimer, OnFrameTimer, static_cast<uint64_t>(delayMs), 0);
    }
}

// Per-finger press state machine (bounded, allocation-free). Callers hold g_mutex.
uint64_t g_downFingerIds[32] = {};
size_t g_downFingerCount = 0;

int FindDownFingerLocked(uint64_t id) {
    for (size_t i = 0; i < g_downFingerCount; ++i) {
        if (g_downFingerIds[i] == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Filters duplicate `Down` (finger already down) and orphan `Move`/`Up`/`Cancel`
// (finger not down) so duplicated or malformed bridge events cannot synthesize
// extra presses.
bool DispatchTouchFilteredLocked(int32_t action, uint64_t pointerId, float x, float y) {
    if (!g_surfaceAlive) {
        return false;
    }
    int slot = FindDownFingerLocked(pointerId);
    switch (action) {
        case 0: // Down
            if (slot >= 0 || g_downFingerCount >= 32) {
                return false;
            }
            g_downFingerIds[g_downFingerCount++] = pointerId;
            rune_ohos_touch(0, pointerId, x, y);
            return true;
        case 2: // Move
            if (slot < 0) {
                return false;
            }
            rune_ohos_touch(2, pointerId, x, y);
            return true;
        case 1: // Up
        case 3: // Cancel
            if (slot < 0) {
                return false;
            }
            g_downFingerIds[slot] = g_downFingerIds[--g_downFingerCount];
            rune_ohos_touch(action, pointerId, x, y);
            return true;
        default:
            return false;
    }
}

// Sends Cancel for fingers still down and clears state. Callers hold g_mutex.
void CancelActiveFingersLocked() {
    if (g_downFingerCount == 0) {
        return;
    }
    if (g_surfaceAlive) {
        for (size_t i = 0; i < g_downFingerCount; ++i) {
            rune_ohos_touch(3, g_downFingerIds[i], 0.0f, 0.0f);
        }
    }
    g_downFingerCount = 0;
}

void MapTouchEvent(OH_NativeXComponent* component, void* window) {
    OH_NativeXComponent_TouchEvent touchEvent{};
    if (OH_NativeXComponent_GetTouchEvent(component, window, &touchEvent) !=
        OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    int32_t action = -1;
    switch (touchEvent.type) {
        case OH_NATIVEXCOMPONENT_DOWN:
            action = 0;
            break;
        case OH_NATIVEXCOMPONENT_UP:
            action = 1;
            break;
        case OH_NATIVEXCOMPONENT_MOVE:
            action = 2;
            break;
        case OH_NATIVEXCOMPONENT_CANCEL:
            action = 3;
            break;
        default:
            return;
    }

    bool dispatched = false;
    double scale = 1.0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        scale = ScaleLocked();
        // touchEvent.x/y are physical px relative to the XComponent top-left.
        // `touchEvent.id` / `x` / `y` describe the finger that triggered this event.
        dispatched = DispatchTouchFilteredLocked(action, static_cast<uint64_t>(touchEvent.id),
                                                 static_cast<float>(touchEvent.x / scale),
                                                 static_cast<float>(touchEvent.y / scale));
    }
    if (dispatched) {
        // Native DispatchTouchEvent suppresses ArkTS touch, so it must drive frame scheduling too.
        g_frameNeeded.store(true);
        if (action == 0 || action == 1) {
            PumpFrameOnUi(0);
        } else {
            RequestVSyncIfNeeded();
        }
        RuneImeBridge_Sync(scale, g_originXvp.load(), g_originYvp.load());
    }
}

void OnSurfaceCreatedCB(OH_NativeXComponent* component, void* window) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureStartedLocked();
        int32_t w = g_widthPx;
        int32_t h = g_heightPx;
        ReadSurfaceSizeLocked(component, window, &w, &h);
        g_component = component;
        g_window = window;
        g_widthPx = w;
        g_heightPx = h;
        double scale = ScaleLocked();
        g_surfaceAlive = true;
        int32_t rc = rune_ohos_surface_created(window, w, h, scale);
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                     "SurfaceCreated: %{public}dx%{public}d scale=%{public}.3f rc=%{public}d",
                     w, h, scale, rc);
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

void OnSurfaceChangedCB(OH_NativeXComponent* component, void* window) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureStartedLocked();
        void* target = window != nullptr ? window : g_window;
        int32_t w = g_widthPx;
        int32_t h = g_heightPx;
        ReadSurfaceSizeLocked(component, target, &w, &h);
        g_component = component;
        g_window = target;
        g_widthPx = w;
        g_heightPx = h;
        double scale = ScaleLocked();
        if (g_surfaceAlive) {
            rune_ohos_surface_changed(target, w, h, scale);
        } else {
            g_surfaceAlive = true;
            rune_ohos_surface_created(target, w, h, scale);
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                     "SurfaceChanged: %{public}dx%{public}d scale=%{public}.3f", w, h, scale);
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

void OnSurfaceDestroyedCB(OH_NativeXComponent* component, void* window) {
    (void)component;
    std::lock_guard<std::mutex> lock(g_mutex);
    void* target = g_window != nullptr ? g_window : window;
    CancelActiveFingersLocked();
    if (g_surfaceAlive && target != nullptr) {
        rune_ohos_surface_destroyed(target);
    }
    g_surfaceAlive = false;
    g_window = nullptr;
    g_widthPx = 0;
    g_heightPx = 0;
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag, "SurfaceDestroyed");
}

void DispatchTouchEventCB(OH_NativeXComponent* component, void* window) {
    g_nativeTouchActive.store(true);
    MapTouchEvent(component, window);
}

OH_NativeXComponent_Callback MakeXComponentCallback() {
    OH_NativeXComponent_Callback cb{};
    cb.OnSurfaceCreated = OnSurfaceCreatedCB;
    cb.OnSurfaceChanged = OnSurfaceChangedCB;
    cb.OnSurfaceDestroyed = OnSurfaceDestroyedCB;
    cb.DispatchTouchEvent = DispatchTouchEventCB;
    return cb;
}

OH_NativeXComponent_Callback g_xcomponentCallback = MakeXComponentCallback();

bool ReadStringArg(napi_env env, napi_value value, std::string& out) {
    size_t len = 0;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &len) != napi_ok) {
        return false;
    }
    std::string buf(len + 1, '\0');
    size_t copied = 0;
    if (napi_get_value_string_utf8(env, value, buf.data(), len + 1, &copied) != napi_ok) {
        return false;
    }
    buf.resize(copied);
    out = std::move(buf);
    return true;
}

napi_value MakeUndefined(napi_env env) {
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

void ClearPendingNapiException(napi_env env) {
    if (env == nullptr) {
        return;
    }
    bool pending = false;
    if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
        napi_value ignored = nullptr;
        napi_get_and_clear_last_exception(env, &ignored);
    }
}

bool InvokeOpenUrlHandler(const std::string& url) {
    if (g_openUrlEnv == nullptr || g_openUrlRef == nullptr) {
        return false;
    }
    napi_value fn = nullptr;
    if (napi_get_reference_value(g_openUrlEnv, g_openUrlRef, &fn) != napi_ok || fn == nullptr) {
        return false;
    }
    napi_value arg = nullptr;
    if (napi_create_string_utf8(g_openUrlEnv, url.data(), url.size(), &arg) != napi_ok || arg == nullptr) {
        return false;
    }
    napi_value recv = nullptr;
    napi_get_undefined(g_openUrlEnv, &recv);
    napi_value result = nullptr;
    if (napi_call_function(g_openUrlEnv, recv, fn, 1, &arg, &result) != napi_ok) {
        ClearPendingNapiException(g_openUrlEnv);
        return false;
    }
    ClearPendingNapiException(g_openUrlEnv);
    napi_valuetype resultType = napi_undefined;
    if (result != nullptr && napi_typeof(g_openUrlEnv, result, &resultType) == napi_ok &&
        resultType == napi_boolean) {
        bool accepted = false;
        if (napi_get_value_bool(g_openUrlEnv, result, &accepted) == napi_ok && !accepted) {
            return false;
        }
    }
    return true;
}

void OnOpenUrlAsync(uv_async_t* handle) {
    (void)handle;
    std::deque<std::string> batch;
    {
        std::lock_guard<std::mutex> lock(g_openUrlMutex);
        batch.swap(g_openUrlQueue);
    }
    for (const auto& url : batch) {
        InvokeOpenUrlHandler(url);
    }
}

int32_t OpenUrlCCallback(const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) {
        return -1;
    }
    std::string url(reinterpret_cast<const char*>(data), len);
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag, "Open URL request len=%{public}d",
                 static_cast<int>(len));
    if (g_openUrlThread == std::this_thread::get_id()) {
        return InvokeOpenUrlHandler(url) ? 0 : -1;
    }
    {
        std::lock_guard<std::mutex> lock(g_openUrlMutex);
        g_openUrlQueue.push_back(std::move(url));
    }
    if (!g_openUrlAsyncInited) {
        return -3;
    }
    uv_async_send(&g_openUrlAsync);
    return 0;
}

napi_value NapiSetOpenUrlHandler(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1 && args[0] != nullptr) {
        napi_valuetype type = napi_undefined;
        if (napi_typeof(env, args[0], &type) == napi_ok && type == napi_function) {
            if (g_openUrlEnv != nullptr && g_openUrlRef != nullptr) {
                napi_delete_reference(g_openUrlEnv, g_openUrlRef);
            }
            g_openUrlRef = nullptr;
            if (napi_create_reference(env, args[0], 1, &g_openUrlRef) == napi_ok) {
                g_openUrlEnv = env;
                g_openUrlThread = std::this_thread::get_id();
                OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag, "Open URL handler registered");
            } else {
                g_openUrlRef = nullptr;
            }
        }
    }
    return MakeUndefined(env);
}

napi_value NapiStart(napi_env env, napi_callback_info info) {
    (void)info;
    int32_t rc;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rc = EnsureStartedLocked();
    }
    RequestVSyncIfNeeded();
    napi_value out = nullptr;
    napi_create_int32(env, rc, &out);
    return out;
}

napi_value NapiSetDensity(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        double density = 1.0;
        if (napi_get_value_double(env, args[0], &density) == napi_ok && std::isfinite(density) && density > 0.0) {
            std::lock_guard<std::mutex> lock(g_mutex);
            double oldScale = g_scale;
            g_scale = density;
            // If surface already exists and density changed, refresh Rust logical size.
            if (g_surfaceAlive && g_window != nullptr && std::fabs(oldScale - density) > 1e-6) {
                rune_ohos_surface_changed(g_window, g_widthPx, g_heightPx, density);
            }
        }
    }
    return MakeUndefined(env);
}

napi_value NapiOnBackground(napi_env env, napi_callback_info info) {
    (void)info;
    RuneImeBridge_HideAndDetach();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        CancelActiveFingersLocked();
        g_foreground.store(false);
        g_vsyncPending.store(false);
    }
    if (g_frameTimerInited) {
        uv_timer_stop(&g_frameTimer);
    }
    return MakeUndefined(env);
}

napi_value NapiShutdown(napi_env env, napi_callback_info info) {
    (void)info;
    RuneImeBridge_HideAndDetach();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        CancelActiveFingersLocked();
        g_surfaceAlive = false;
        g_window = nullptr;
        g_widthPx = 0;
        g_heightPx = 0;
    }
    return MakeUndefined(env);
}

napi_value NapiDispatchMouse(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 4) {
        int32_t action = -1;
        int32_t button = 0;
        double x = 0.0;
        double y = 0.0;
        napi_get_value_int32(env, args[0], &action);
        napi_get_value_int32(env, args[1], &button);
        napi_get_value_double(env, args[2], &x);
        napi_get_value_double(env, args[3], &y);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_lastPointerX = static_cast<float>(x);
            g_lastPointerY = static_cast<float>(y);
            // ArkTS emits 0=press, 1=release, 2=move, 3=leave; Rune's C ABI uses the
            // NDK OH_NativeXComponent_MouseEventAction values 1=press, 2=release, 3=move.
            int32_t runeAction = action == 0 ? 1 : (action == 1 ? 2 : (action == 2 ? 3 : -1));
            if (runeAction >= 0) {
                rune_ohos_mouse_event(runeAction, button, static_cast<float>(x),
                                      static_cast<float>(y));
            }
        }
        g_frameNeeded.store(true);
        if (action == 0 || action == 1) {
            PumpFrameOnUi(0);
        } else {
            RequestVSyncIfNeeded();
        }
    }
    return MakeUndefined(env);
}

napi_value NapiDispatchAxis(napi_env env, napi_callback_info info) {
    if (g_nativeAxisActive.load()) {
        return MakeUndefined(env);
    }
    size_t argc = 6;
    napi_value args[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 6) {
        double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0, pinch = 0.0;
        int32_t phase = 1;
        napi_get_value_double(env, args[0], &x);
        napi_get_value_double(env, args[1], &y);
        napi_get_value_double(env, args[2], &dx);
        napi_get_value_double(env, args[3], &dy);
        napi_get_value_double(env, args[4], &pinch);
        napi_get_value_int32(env, args[5], &phase);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            // Rune's axis ABI takes raw vertical/horizontal axis values (1.0 = one notch,
            // positive = wheel down / content scroll up). ArkTS already converted the
            // event into content deltas in points; invert that conversion. Pinch zoom
            // phase/pinchScale has no C ABI entry in this Rune version.
            (void)pinch;
            (void)phase;
            double vertical = -dy / 24.0;
            double horizontal = -dx / 24.0;
            rune_ohos_axis_event(static_cast<float>(x), static_cast<float>(y), vertical,
                                 horizontal);
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiDispatchKey(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 4) {
        int32_t action = 0;
        int32_t keyCode = 0;
        uint32_t modsMask = 0;
        std::string text;
        napi_get_value_int32(env, args[0], &action);
        napi_get_value_int32(env, args[1], &keyCode);
        napi_get_value_uint32(env, args[2], &modsMask);
        g_lastModsMask.store(modsMask);
        ReadStringArg(env, args[3], text);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            // ArkTS emits 0=down, 1=up; Rune's C ABI expects pressed=1/0.
            // Modifiers are tracked inside Rune from modifier key events, and text is
            // derived from the physical key code, so modsMask/text are not forwarded.
            (void)modsMask;
            (void)text;
            rune_ohos_key_event(keyCode, action == 0 ? 1 : 0);
        }
        g_frameNeeded.store(true);
        PumpFrameOnUi(0);
    }
    return MakeUndefined(env);
}

napi_value NapiSetFocus(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool focused = false;
    if (argc >= 1 && napi_get_value_bool(env, args[0], &focused) == napi_ok) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            // No focus entry point in this Rune OHOS C ABI.
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiOpenFile(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string path;
    if (argc >= 1 && ReadStringArg(env, args[0], path) && !path.empty()) {
        // This Rune OHOS C ABI no longer exposes on_open_files delivery; deep-link
        // files staged from want.uri cannot be forwarded. Log once per call.
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                     "openFile ignored (not supported by current rune_ohos ABI): %{public}s",
                     path.c_str());
    }
    return MakeUndefined(env);
}

// ---- Rune OHOS file-dialog bridge (callback + complete JSON) ----
// This Rune C ABI presents picker requests by calling a C callback registered with
// rune_ohos_set_file_dialog_callback(json, len) and completes them asynchronously with
// rune_ohos_file_dialog_complete(id, json, len). The ArkTS side still polls
// pollFileDialog() and answers via answerFileDialog(id, cancelled, paths); the helpers
// below adapt the JSON request/response to that polling protocol.
struct DialogJsonValue {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
    bool boolean = false;
    double number = 0.0;
    std::string str;
    std::vector<DialogJsonValue> arr;
    std::vector<std::pair<std::string, DialogJsonValue>> obj;

    const DialogJsonValue* get(const char* key) const {
        if (type != OBJ) {
            return nullptr;
        }
        for (const auto& kv : obj) {
            if (kv.first == key) {
                return &kv.second;
            }
        }
        return nullptr;
    }
};

class DialogJsonParser {
public:
    DialogJsonParser(const char* data, size_t len) : p_(data), end_(data + len) {}

    bool parse(DialogJsonValue& out) {
        skipWs();
        if (!parseValue(out, 0)) {
            return false;
        }
        skipWs();
        return p_ == end_;
    }

private:
    const char* p_;
    const char* end_;

    void skipWs() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) {
            ++p_;
        }
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parseHex4(uint32_t& out) {
        if (p_ + 4 > end_) {
            return false;
        }
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9') {
                v |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        out = v;
        return true;
    }

    bool parseString(std::string& out) {
        if (p_ >= end_ || *p_ != '"') {
            return false;
        }
        ++p_;
        out.clear();
        while (p_ < end_) {
            unsigned char c = static_cast<unsigned char>(*p_++);
            if (c == '"') {
                return true;
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (p_ >= end_) {
                return false;
            }
            char esc = *p_++;
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parseHex4(cp)) {
                        return false;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        uint32_t lo = 0;
                        if (p_ + 2 > end_ || p_[0] != '\\' || p_[1] != 'u') {
                            return false;
                        }
                        p_ += 2;
                        if (!parseHex4(lo) || lo < 0xDC00 || lo > 0xDFFF) {
                            return false;
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    bool parseValue(DialogJsonValue& out, int depth) {
        if (depth > 32) {
            return false;
        }
        skipWs();
        if (p_ >= end_) {
            return false;
        }
        char c = *p_;
        if (c == '{') {
            ++p_;
            out.type = DialogJsonValue::OBJ;
            skipWs();
            if (p_ < end_ && *p_ == '}') {
                ++p_;
                return true;
            }
            for (;;) {
                std::string key;
                skipWs();
                if (!parseString(key)) {
                    return false;
                }
                skipWs();
                if (p_ >= end_ || *p_ != ':') {
                    return false;
                }
                ++p_;
                DialogJsonValue val;
                if (!parseValue(val, depth + 1)) {
                    return false;
                }
                out.obj.emplace_back(std::move(key), std::move(val));
                skipWs();
                if (p_ < end_ && *p_ == ',') {
                    ++p_;
                    continue;
                }
                if (p_ < end_ && *p_ == '}') {
                    ++p_;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            ++p_;
            out.type = DialogJsonValue::ARR;
            skipWs();
            if (p_ < end_ && *p_ == ']') {
                ++p_;
                return true;
            }
            for (;;) {
                DialogJsonValue val;
                if (!parseValue(val, depth + 1)) {
                    return false;
                }
                out.arr.push_back(std::move(val));
                skipWs();
                if (p_ < end_ && *p_ == ',') {
                    ++p_;
                    continue;
                }
                if (p_ < end_ && *p_ == ']') {
                    ++p_;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            out.type = DialogJsonValue::STR;
            return parseString(out.str);
        }
        if (c == 't' && end_ - p_ >= 4 && std::memcmp(p_, "true", 4) == 0) {
            p_ += 4;
            out.type = DialogJsonValue::BOOL;
            out.boolean = true;
            return true;
        }
        if (c == 'f' && end_ - p_ >= 5 && std::memcmp(p_, "false", 5) == 0) {
            p_ += 5;
            out.type = DialogJsonValue::BOOL;
            out.boolean = false;
            return true;
        }
        if (c == 'n' && end_ - p_ >= 4 && std::memcmp(p_, "null", 4) == 0) {
            p_ += 4;
            out.type = DialogJsonValue::NUL;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            char* endPtr = nullptr;
            const char* start = p_;
            std::string tmp(start, static_cast<size_t>(end_ - start));
            out.type = DialogJsonValue::NUM;
            out.number = std::strtod(tmp.c_str(), &endPtr);
            if (endPtr == tmp.c_str()) {
                return false;
            }
            p_ = start + (endPtr - tmp.c_str());
            return true;
        }
        return false;
    }
};

struct PendingFileDialog {
    bool active = false;
    uint64_t id = 0;
    int32_t kind = 0;
    bool multiple = false;
    std::string fileName;
    std::string filters;
};

std::mutex g_dialogMutex;
PendingFileDialog g_pendingDialog;

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

// Serialize the filter list the way ArkTS `fileSuffixFilters` expects: newline-joined
// entries of `Label|.ext1,.ext2` (or `.ext1,.ext2` without a label), empty for wildcard.
std::string BuildFileSuffixFilters(const DialogJsonValue* filters) {
    if (filters == nullptr || filters->type != DialogJsonValue::ARR || filters->arr.empty()) {
        return "";
    }
    bool wildcard = false;
    std::vector<std::string> entries;
    for (const auto& filter : filters->arr) {
        if (filter.type != DialogJsonValue::OBJ) {
            continue;
        }
        const DialogJsonValue* label = filter.get("name");
        const DialogJsonValue* exts = filter.get("exts");
        std::vector<std::string> norm;
        if (exts != nullptr && exts->type == DialogJsonValue::ARR) {
            for (const auto& extVal : exts->arr) {
                if (extVal.type != DialogJsonValue::STR) {
                    continue;
                }
                std::string ext = extVal.str;
                size_t begin = ext.find_first_not_of(" \t\r\n");
                size_t last = ext.find_last_not_of(" \t\r\n");
                if (begin == std::string::npos) {
                    continue;
                }
                ext = ext.substr(begin, last - begin + 1);
                if (ext == "*" || ext == "*.*") {
                    wildcard = true;
                    break;
                }
                while (!ext.empty() && ext.front() == '*') {
                    ext.erase(ext.begin());
                }
                while (!ext.empty() && ext.front() == '.') {
                    ext.erase(ext.begin());
                }
                if (!ext.empty()) {
                    norm.push_back("." + ext);
                }
            }
        }
        if (wildcard) {
            break;
        }
        if (norm.empty()) {
            continue;
        }
        std::string joined;
        for (size_t i = 0; i < norm.size(); ++i) {
            if (i > 0) {
                joined += ",";
            }
            joined += norm[i];
        }
        std::string cleanLabel;
        if (label != nullptr && label->type == DialogJsonValue::STR) {
            for (char ch : label->str) {
                if (ch != '|' && ch != '\n' && ch != '\r') {
                    cleanLabel.push_back(ch);
                }
            }
        }
        entries.push_back(cleanLabel.empty() ? joined : cleanLabel + "|" + joined);
    }
    if (wildcard) {
        return "";
    }
    std::string out;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) {
            out += "\n";
        }
        out += entries[i];
    }
    return out;
}

// Invoked by Rust on the ArkUI UI thread when the app asks for a file/photo picker.
// Only records the request: ArkTS picks it up from pollFileDialog().
int32_t OnRustFileDialogRequest(const uint8_t* utf8, size_t len) {
    if (utf8 == nullptr || len == 0) {
        return -1;
    }
    const char* data = reinterpret_cast<const char*>(utf8);
    DialogJsonValue root;
    DialogJsonParser parser(data, len);
    if (!parser.parse(root) || root.type != DialogJsonValue::OBJ) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "FileDialog request rejected: malformed JSON");
        return -1;
    }
    PendingFileDialog req;
    const DialogJsonValue* idVal = root.get("id");
    if (idVal != nullptr && idVal->type == DialogJsonValue::NUM && idVal->number > 0.0) {
        req.id = static_cast<uint64_t>(idVal->number);
    }
    const DialogJsonValue* kindVal = root.get("kind");
    std::string kind = kindVal != nullptr && kindVal->type == DialogJsonValue::STR ? kindVal->str : "";
    if (kind == "save") {
        req.kind = 1;
    } else if (kind == "folder") {
        req.kind = 2;
    } else if (kind == "photo") {
        // ArkTS only drives system document pickers; present photo requests as file open.
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                     "FileDialog photo picker request mapped to document open picker");
        req.kind = 0;
    } else {
        req.kind = 0;
    }
    const DialogJsonValue* multVal = root.get("multiple");
    req.multiple = multVal != nullptr && multVal->type == DialogJsonValue::BOOL && multVal->boolean;
    const DialogJsonValue* nameVal = root.get("fileName");
    if (nameVal != nullptr && nameVal->type == DialogJsonValue::STR) {
        req.fileName = nameVal->str;
    }
    req.filters = BuildFileSuffixFilters(root.get("filters"));
    OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                 "FileDialog request id=%{public}llu kind=%{public}d multiple=%{public}d file=%{public}s filters=%{public}s",
                 static_cast<unsigned long long>(req.id), req.kind, req.multiple ? 1 : 0,
                 req.fileName.c_str(), req.filters.c_str());
    {
        std::lock_guard<std::mutex> lock(g_dialogMutex);
        g_pendingDialog = std::move(req);
        g_pendingDialog.active = true;
    }
    return 0;
}

napi_value NapiAnswerFileDialog(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 3) {
        double idVal = 0.0;
        bool cancelled = true;
        std::string paths;
        napi_get_value_double(env, args[0], &idVal);
        napi_get_value_bool(env, args[1], &cancelled);
        ReadStringArg(env, args[2], paths);
        uint64_t id = idVal > 0.0 ? static_cast<uint64_t>(idVal) : 0;
        std::string json;
        if (cancelled) {
            json = "{\"cancelled\":true}";
        } else {
            json = "{\"paths\":[";
            size_t start = 0;
            bool first = true;
            while (start <= paths.size()) {
                size_t nl = paths.find('\n', start);
                std::string entry = paths.substr(
                    start, nl == std::string::npos ? std::string::npos : nl - start);
                if (!entry.empty()) {
                    if (!first) {
                        json += ",";
                    }
                    json += JsonEscape(entry);
                    first = false;
                }
                if (nl == std::string::npos) {
                    break;
                }
                start = nl + 1;
            }
            json += "]}";
        }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_file_dialog_complete(
                id, reinterpret_cast<const uint8_t*>(json.data()), json.size());
        }
        g_frameNeeded.store(true);
        PumpFrameOnUi(0);
    }
    return MakeUndefined(env);
}

napi_value NapiGetCursor(napi_env env, napi_callback_info info) {
    (void)info;
    int32_t code = 0;
    // The current Rune OHOS C ABI has no cursor query; keep the default pointer style.
    napi_value out = nullptr;
    napi_create_int32(env, code, &out);
    return out;
}

napi_value NapiPollFileDialog(napi_env env, napi_callback_info info) {
    (void)info;
    PendingFileDialog req;
    {
        std::lock_guard<std::mutex> lock(g_dialogMutex);
        if (!g_pendingDialog.active) {
            return MakeUndefined(env);
        }
        req = std::move(g_pendingDialog);
        g_pendingDialog = PendingFileDialog{};
    }
    OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                 "PollFileDialog id=%{public}llu kind=%{public}d mult=%{public}d name=%{public}s filters=%{public}s",
                 static_cast<unsigned long long>(req.id), req.kind, req.multiple ? 1 : 0,
                 req.fileName.c_str(), req.filters.c_str());
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    napi_value vId = nullptr, vKind = nullptr, vMult = nullptr, vName = nullptr, vFilters = nullptr;
    napi_create_double(env, static_cast<double>(req.id), &vId);
    napi_create_int32(env, req.kind, &vKind);
    napi_get_boolean(env, req.multiple, &vMult);
    napi_create_string_utf8(env, req.fileName.data(), req.fileName.size(), &vName);
    napi_create_string_utf8(env, req.filters.data(), req.filters.size(), &vFilters);
    napi_set_named_property(env, obj, "id", vId);
    napi_set_named_property(env, obj, "kind", vKind);
    napi_set_named_property(env, obj, "multiple", vMult);
    napi_set_named_property(env, obj, "fileName", vName);
    napi_set_named_property(env, obj, "filters", vFilters);
    return obj;
}

napi_value NapiOnForeground(napi_env env, napi_callback_info info) {
    (void)info;
    g_foreground.store(true);
    g_frameNeeded.store(true);
    // A vsync requested before backgrounding may never deliver its callback; clear so resume re-arms.
    g_vsyncPending.store(false);
    PumpFrameOnUi(0);
    return MakeUndefined(env);
}

napi_value NapiSetSurfaceOrigin(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        double x = 0.0;
        double y = 0.0;
        napi_get_value_double(env, args[0], &x);
        napi_get_value_double(env, args[1], &y);
        g_originXvp.store(x);
        g_originYvp.store(y);
    }
    return MakeUndefined(env);
}

napi_value NapiSetKeyboardInset(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        double points = 0.0;
        napi_get_value_double(env, args[0], &points);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_set_keyboard_inset(static_cast<float>(points));
        }
        g_frameNeeded.store(true);
        if (g_wakeAsyncInited) {
            uv_async_send(&g_wakeAsync);
        }
    }
    return MakeUndefined(env);
}

napi_value NapiSetDarkMode(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool dark = false;
    if (argc >= 1 && napi_get_value_bool(env, args[0], &dark) == napi_ok) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_set_dark_mode(dark ? 1 : 0);
        }
        g_frameNeeded.store(true);
        RuneHostPumpFrameNow();
    }
    return MakeUndefined(env);
}

napi_value NapiSendImeText(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string text;
    if (argc >= 1 && ReadStringArg(env, args[0], text)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_commit_text(text.data(), text.size());
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

napi_value NapiSetImeComposing(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string text;
    if (argc >= 1 && ReadStringArg(env, args[0], text)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_composing_text(text.data(), text.size());
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

napi_value NapiDeleteSurrounding(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        int32_t before = 0;
        int32_t after = 0;
        napi_get_value_int32(env, args[0], &before);
        napi_get_value_int32(env, args[1], &after);
        if (before < 0) {
            before = 0;
        }
        if (after < 0) {
            after = 0;
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_delete(before, after);
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

napi_value NapiSetAppDirs(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string configDir;
    std::string dataDir;
    std::string cacheDir;
    if (argc >= 3 && ReadStringArg(env, args[0], configDir) &&
        ReadStringArg(env, args[1], dataDir) && ReadStringArg(env, args[2], cacheDir)) {
        // The sidecar's opencode CLI extracts its opencode-pty helper into a cache owned by its
        // own uid and refuses to run a helper under a directory owned by another uid; the app's
        // data dirs cannot execute the extracted helper (EPERM on posix_spawn). Use the pty
        // helper installed with the user's opencode instead (~/.local/bin/opencode-pty) via the
        // CLI's documented override, which is executable from the user's home.
        const char* home = getenv("HOME");
        if (home != nullptr && home[0] != '\0') {
            std::string ptyBin = std::string(home) + "/.local/bin/opencode-pty";
            if (access(ptyBin.c_str(), X_OK) == 0) {
                setenv("OPENCODE_PTY_BIN", ptyBin.c_str(), 1);
            }
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_set_app_dirs(configDir.data(), dataDir.data(), cacheDir.data());
    }
    return MakeUndefined(env);
}

napi_value NapiFinishIme(napi_env env, napi_callback_info info) {
    (void)info;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_finish();
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

napi_value NapiCancelIme(napi_env env, napi_callback_info info) {
    (void)info;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_cancel();
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

// Fallback path for ArkTS `onTouch` when native DispatchTouchEvent is not wired.
// Args: (action: number, pointerId: number, xVp: number, yVp: number)
napi_value NapiDispatchTouch(napi_env env, napi_callback_info info) {
    if (g_nativeTouchActive.load()) {
        return MakeUndefined(env);
    }
    size_t argc = 4;
    napi_value args[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 4) {
        int32_t action = -1;
        napi_get_value_int32(env, args[0], &action);
        double pid = 0.0;
        napi_get_value_double(env, args[1], &pid);
        uint64_t pointerId = pid > 0.0 ? static_cast<uint64_t>(pid) : 0;
        double x = 0.0;
        double y = 0.0;
        napi_get_value_double(env, args[2], &x);
        napi_get_value_double(env, args[3], &y);
        if (action >= 0 && action <= 3) {
            double scale = 1.0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                DispatchTouchFilteredLocked(action, pointerId,
                                            static_cast<float>(x), static_cast<float>(y));
                scale = g_scale > 0.0 ? g_scale : 1.0;
            }
            g_frameNeeded.store(true);
            if (action == 0 || action == 1) {
                PumpFrameOnUi(0);
            } else {
                RequestVSyncIfNeeded();
            }
            RuneImeBridge_Sync(scale, g_originXvp.load(), g_originYvp.load());
        }
    }
    return MakeUndefined(env);
}


// Modern OH_ArkUI_SurfaceHolder bridge (API 19+, recommended over legacy
// `libraryname` XComponent loading which avoids native external-event loading).
OH_ArkUI_SurfaceHolder* g_surfaceHolder = nullptr;
OH_ArkUI_SurfaceCallback* g_surfaceCb = nullptr;
ArkUI_NodeHandle g_xcNode = nullptr;
ArkUI_NodeContentHandle g_nodeContent = nullptr;
ArkUI_NativeNodeAPI_1* g_nodeApi = nullptr;

bool ReadNativeWindowSizePxLocked(OHNativeWindow* win, int32_t* w, int32_t* h) {
    if (win == nullptr) {
        return false;
    }
    int32_t nw = 0;
    int32_t nh = 0;
    if (OH_NativeWindow_NativeWindowHandleOpt(win, GET_BUFFER_GEOMETRY, &nh, &nw) == 0 &&
        nw > 0 && nh > 0) {
        *w = nw;
        *h = nh;
        return true;
    }
    return false;
}

void OnHolderCreatedCB(OH_ArkUI_SurfaceHolder* holder) {
    if (holder == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureStartedLocked();
        void* window = static_cast<void*>(OH_ArkUI_XComponent_GetNativeWindow(holder));
        int32_t w = 0;
        int32_t h = 0;
        if (!ReadNativeWindowSizePxLocked(static_cast<OHNativeWindow*>(window), &w, &h)) {
            OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                         "Holder SurfaceCreated: geometry not ready, deferring to SurfaceChanged");
            return;
        }
        g_window = window;
        g_widthPx = w;
        g_heightPx = h;
        double scale = ScaleLocked();
        g_surfaceAlive = (window != nullptr);
        if (g_surfaceAlive) {
            int32_t rc = rune_ohos_surface_created(window, w, h, scale);
            OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                         "Holder SurfaceCreated: %{public}dx%{public}d scale=%{public}.3f rc=%{public}d",
                         w, h, scale, rc);
        }
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

void OnHolderChangedCB(OH_ArkUI_SurfaceHolder* holder, uint64_t widthVp, uint64_t heightVp) {
    if (holder == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureStartedLocked();
        void* target = static_cast<void*>(OH_ArkUI_XComponent_GetNativeWindow(holder));
        if (target == nullptr) {
            target = g_window;
        }
        double scale = ScaleLocked();
        int32_t w = static_cast<int32_t>(static_cast<double>(widthVp) * scale);
        int32_t h = static_cast<int32_t>(static_cast<double>(heightVp) * scale);
        int32_t bufW = 0;
        int32_t bufH = 0;
        if (ReadNativeWindowSizePxLocked(static_cast<OHNativeWindow*>(target), &bufW, &bufH)) {
            w = bufW;
            h = bufH;
        }
        g_component = nullptr;
        g_window = target;
        g_widthPx = w;
        g_heightPx = h;
        if (!g_surfaceAlive) {
            g_surfaceAlive = (target != nullptr);
            if (g_surfaceAlive) {
                rune_ohos_surface_created(target, w, h, scale);
            }
        } else {
            rune_ohos_surface_changed(target, w, h, scale);
        }
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                     "Holder SurfaceChanged: %{public}dx%{public}d vp=%{public}dx%{public}d scale=%{public}.3f",
                     w, h, static_cast<int32_t>(widthVp), static_cast<int32_t>(heightVp), scale);
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

void OnHolderDestroyedCB(OH_ArkUI_SurfaceHolder* holder) {
    (void)holder;
    RuneImeBridge_HideAndDetach();
    std::lock_guard<std::mutex> lock(g_mutex);
    CancelActiveFingersLocked();
    if (g_surfaceAlive && g_window != nullptr) {
        rune_ohos_surface_destroyed(g_window);
    }
    g_surfaceAlive = false;
    g_window = nullptr;
    g_widthPx = 0;
    g_heightPx = 0;
    OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag, "Holder SurfaceDestroyed");
}

void DisposeHolderUnlocked() {
    OH_ArkUI_SurfaceHolder* holder = g_surfaceHolder;
    OH_ArkUI_SurfaceCallback* cb = g_surfaceCb;
    g_surfaceHolder = nullptr;
    g_surfaceCb = nullptr;
    // Callback detach/dispose must run without holding g_mutex to avoid re-entrant locks.
    if (holder != nullptr && cb != nullptr) {
        OH_ArkUI_SurfaceHolder_RemoveSurfaceCallback(holder, cb);
    }
    if (holder != nullptr) {
        OH_ArkUI_SurfaceHolder_Dispose(holder);
    }
    if (cb != nullptr) {
        OH_ArkUI_SurfaceCallback_Dispose(cb);
    }
}

uint32_t ReadAxisModsMask(const ArkUI_UIInputEvent* ev) {
    uint64_t keys = 0;
    uint32_t mask = g_lastModsMask.load();
    if (ev != nullptr && OH_ArkUI_UIInputEvent_GetModifierKeyStates(ev, &keys) == 0) {
        mask = 0;
        if ((keys & ARKUI_MODIFIER_KEY_SHIFT) != 0) { mask |= 1u; }
        if ((keys & ARKUI_MODIFIER_KEY_CTRL) != 0) { mask |= 2u; }
        if ((keys & ARKUI_MODIFIER_KEY_ALT) != 0) { mask |= 4u; }
        if ((keys & ARKUI_MODIFIER_KEY_FN) != 0) { mask |= 8u; }
    }
    return mask;
}

void OnXcNodeEvent(ArkUI_NodeEvent* event) {
    if (event == nullptr) {
        return;
    }
    ArkUI_NodeEventType type = OH_ArkUI_NodeEvent_GetEventType(event);
    switch (type) {
        case NODE_ON_AXIS: {
            ArkUI_UIInputEvent* inputEv = OH_ArkUI_NodeEvent_GetInputEvent(event);
            if (inputEv == nullptr) {
                return;
            }
            g_nativeAxisActive.store(true);
            float x = OH_ArkUI_PointerEvent_GetX(inputEv);
            float y = OH_ArkUI_PointerEvent_GetY(inputEv);
            uint32_t modsMask = ReadAxisModsMask(inputEv);
            int32_t toolType = OH_ArkUI_UIInputEvent_GetToolType(inputEv);
            int32_t scrollStep = OH_ArkUI_AxisEvent_GetScrollStep(inputEv);
            double rawV = OH_ArkUI_AxisEvent_GetVerticalAxisValue(inputEv);
            double rawH = OH_ArkUI_AxisEvent_GetHorizontalAxisValue(inputEv);
            // Trust toolType over scrollStep: HarmonyOS reports non-zero global scrollStep even for touchpad (tool=4).
            bool isMouseWheel = (toolType == UI_INPUT_EVENT_TOOL_TYPE_MOUSE) ||
                                (toolType == UI_INPUT_EVENT_TOOL_TYPE_UNKNOWN && scrollStep > 0);
            double vertical = 0.0;
            double horizontal = 0.0;
            double scaleUsed = 1.0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                scaleUsed = ScaleLocked();
                if (x != 0.0f || y != 0.0f) {
                    g_lastPointerX = x;
                    g_lastPointerY = y;
                } else {
                    x = g_lastPointerX;
                    y = g_lastPointerY;
                }
                if (isMouseWheel) {
                    // Mouse wheel reports degrees (+ = scroll down); Rune expects notches.
                    vertical = rawV / 15.0;
                    horizontal = rawH / 15.0;
                } else {
                    // Touchpad two-finger axis reports px; Rune expects notches (1 notch = 24 pt).
                    vertical = (rawV / scaleUsed) / 24.0;
                    horizontal = (rawH / scaleUsed) / 24.0;
                }
                if (vertical != 0.0 || horizontal != 0.0) {
                    rune_ohos_axis_event(x, y, vertical, horizontal);
                }
            }
            if ((vertical != 0.0 || horizontal != 0.0) && g_axisLogCount.fetch_add(1) < 12) {
                OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                             "Axis tool=%{public}d mouse=%{public}d step=%{public}d mods=%{public}u "
                             "scale=%{public}.2f xy=(%{public}.1f,%{public}.1f) raw=(%{public}.2f,%{public}.2f) "
                             "v=%{public}.3f h=%{public}.3f",
                             toolType, isMouseWheel ? 1 : 0, scrollStep, modsMask, scaleUsed,
                             x, y, rawH, rawV, vertical, horizontal);
            }
            if (vertical != 0.0 || horizontal != 0.0) {
                g_frameNeeded.store(true);
                RequestVSyncIfNeeded();
            }
            break;
        }
        case NODE_ON_COASTING_AXIS_EVENT: {
            ArkUI_UIInputEvent* inputEv = OH_ArkUI_NodeEvent_GetInputEvent(event);
            ArkUI_CoastingAxisEvent* coast = inputEv != nullptr ? OH_ArkUI_UIInputEvent_GetCoastingAxisEvent(inputEv) : nullptr;
            if (coast == nullptr) {
                return;
            }
            float rawDx = OH_ArkUI_CoastingAxisEvent_GetDeltaX(coast);
            float rawDy = OH_ArkUI_CoastingAxisEvent_GetDeltaY(coast);
            float x = OH_ArkUI_PointerEvent_GetX(inputEv);
            float y = OH_ArkUI_PointerEvent_GetY(inputEv);
            bool sent = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (x == 0.0f && y == 0.0f) {
                    x = g_lastPointerX;
                    y = g_lastPointerY;
                }
                double scale = ScaleLocked();
                double vertical = (static_cast<double>(rawDy) / scale) / 24.0;
                double horizontal = (static_cast<double>(rawDx) / scale) / 24.0;
                if (vertical != 0.0 || horizontal != 0.0) {
                    rune_ohos_axis_event(x, y, vertical, horizontal);
                    sent = true;
                }
            }
            if (sent) {
                if (g_coastLogCount.fetch_add(1) < 8) {
                    OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                                 "Coast xy=(%{public}.1f,%{public}.1f) raw=(%{public}.2f,%{public}.2f)",
                                 x, y, rawDx, rawDy);
                }
                g_frameNeeded.store(true);
                RequestVSyncIfNeeded();
            }
            break;
        }
        default:
            break;
    }
}

napi_value NapiUnbindSurface(napi_env env, napi_callback_info info);

napi_value NapiBindSurface(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1 || args[0] == nullptr) {
        return MakeUndefined(env);
    }
    ArkUI_NodeContentHandle content = nullptr;
    int32_t rcContent = OH_ArkUI_GetNodeContentFromNapiValue(env, args[0], &content);
    if (rcContent != 0 || content == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "GetNodeContentFromNapiValue failed: %{public}d", rcContent);
        return MakeUndefined(env);
    }

    // Clean up any previous binding without holding g_mutex.
    NapiUnbindSurface(env, nullptr);

    ArkUI_NativeNodeAPI_1* nodeApi = nullptr;
    OH_ArkUI_GetModuleInterface(ARKUI_NATIVE_NODE, ArkUI_NativeNodeAPI_1, nodeApi);
    if (nodeApi == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "Query ArkUI_NativeNodeAPI_1 failed");
        return MakeUndefined(env);
    }
    // Native-created XComponent node (required by OH_ArkUI_SurfaceHolder_Create);
    // ContentSlot stretches it to the slot bounds by default.
    ArkUI_NodeHandle xc = nodeApi->createNode(ARKUI_NODE_XCOMPONENT);
    if (xc == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "createNode(XCOMPONENT) failed");
        return MakeUndefined(env);
    }

    nodeApi->registerNodeEvent(xc, NODE_ON_AXIS, 1, nullptr);
    nodeApi->registerNodeEvent(xc, NODE_ON_COASTING_AXIS_EVENT, 2, nullptr);
    nodeApi->addNodeEventReceiver(xc, OnXcNodeEvent);

    OH_ArkUI_SurfaceHolder* holder = OH_ArkUI_SurfaceHolder_Create(xc);
    OH_ArkUI_SurfaceCallback* cb = OH_ArkUI_SurfaceCallback_Create();
    if (holder == nullptr || cb == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "SurfaceHolder create failed");
        if (holder != nullptr) { OH_ArkUI_SurfaceHolder_Dispose(holder); }
        if (cb != nullptr) { OH_ArkUI_SurfaceCallback_Dispose(cb); }
        nodeApi->disposeNode(xc);
        return MakeUndefined(env);
    }
    OH_ArkUI_SurfaceCallback_SetSurfaceCreatedEvent(cb, OnHolderCreatedCB);
    OH_ArkUI_SurfaceCallback_SetSurfaceChangedEvent(cb, OnHolderChangedCB);
    OH_ArkUI_SurfaceCallback_SetSurfaceDestroyedEvent(cb, OnHolderDestroyedCB);
    g_surfaceHolder = holder;
    g_surfaceCb = cb;
    g_xcNode = xc;
    g_nodeContent = content;
    g_nodeApi = nodeApi;
    OH_ArkUI_SurfaceHolder_AddSurfaceCallback(holder, cb);
    int32_t rcAdd = OH_ArkUI_NodeContent_AddNode(content, xc);
    if (rcAdd != 0) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "NodeContent_AddNode failed: %{public}d", rcAdd);
    }
    return MakeUndefined(env);
}

napi_value NapiUnbindSurface(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    RuneImeBridge_HideAndDetach();
    ArkUI_NodeHandle xc = g_xcNode;
    ArkUI_NodeContentHandle content = g_nodeContent;
    ArkUI_NativeNodeAPI_1* nodeApi = g_nodeApi;
    g_xcNode = nullptr;
    g_nodeContent = nullptr;
    g_nodeApi = nullptr;
    DisposeHolderUnlocked();
    if (nodeApi != nullptr && xc != nullptr) {
        nodeApi->removeNodeEventReceiver(xc, OnXcNodeEvent);
        nodeApi->unregisterNodeEvent(xc, NODE_ON_AXIS);
        nodeApi->unregisterNodeEvent(xc, NODE_ON_COASTING_AXIS_EVENT);
        if (content != nullptr) {
            OH_ArkUI_NodeContent_RemoveNode(content, xc);
        }
        nodeApi->disposeNode(xc);
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        CancelActiveFingersLocked();
        if (g_surfaceAlive && g_window != nullptr) {
            rune_ohos_surface_destroyed(g_window);
        }
        g_surfaceAlive = false;
        g_window = nullptr;
        g_widthPx = 0;
        g_heightPx = 0;
    }
    return MakeUndefined(env);
}

void BindNativeXComponent(napi_env env, napi_value exports) {
    // `Init` runs twice: once for `import ... from 'libentry.so'` (plain JS exports,
    // no __NATIVE_XCOMPONENT_OBJ__) and once for the XComponent bridge context.
    bool hasXComponentObj = false;
    if (napi_has_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &hasXComponentObj) != napi_ok ||
        !hasXComponentObj) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                     "Module Init for JS exports only (no XComponent context)");
        return;
    }
    OH_NativeXComponent* component = nullptr;
    napi_value exportInstance = nullptr;
    if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &exportInstance) != napi_ok ||
        exportInstance == nullptr ||
        napi_unwrap(env, exportInstance, reinterpret_cast<void**>(&component)) != napi_ok ||
        component == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "Failed to unwrap OH_NativeXComponent from XComponent exports");
        return;
    }
    if (component == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "Failed to unwrap OH_NativeXComponent from exports");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_component = component;
    }
    int32_t rc = OH_NativeXComponent_RegisterCallback(component, &g_xcomponentCallback);
    if (rc != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "OH_NativeXComponent_RegisterCallback failed: %{public}d", rc);
        return;
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag, "Registered OH_NativeXComponent callbacks");
}

napi_property_descriptor Prop(const char* name, napi_callback method) {
    napi_property_descriptor d{};
    d.utf8name = name;
    d.method = method;
    d.attributes = napi_default;
    return d;
}

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag, "Init entry module");
    napi_property_descriptor desc[] = {
        Prop("start", NapiStart),
        Prop("setDensity", NapiSetDensity),
        Prop("onBackground", NapiOnBackground),
        Prop("onForeground", NapiOnForeground),
        Prop("shutdown", NapiShutdown),
        Prop("sendImeText", NapiSendImeText),
        Prop("setImeComposing", NapiSetImeComposing),
        Prop("deleteSurrounding", NapiDeleteSurrounding),
        Prop("setAppDirs", NapiSetAppDirs),
        Prop("finishIme", NapiFinishIme),
        Prop("cancelIme", NapiCancelIme),
        Prop("dispatchTouch", NapiDispatchTouch),
        Prop("dispatchMouse", NapiDispatchMouse),
        Prop("dispatchAxis", NapiDispatchAxis),
        Prop("dispatchKey", NapiDispatchKey),
        Prop("setFocus", NapiSetFocus),
        Prop("openFile", NapiOpenFile),
        Prop("answerFileDialog", NapiAnswerFileDialog),
        Prop("getCursor", NapiGetCursor),
        Prop("pollFileDialog", NapiPollFileDialog),
        Prop("setSurfaceOrigin", NapiSetSurfaceOrigin),
        Prop("setKeyboardInset", NapiSetKeyboardInset),
        Prop("setDarkMode", NapiSetDarkMode),
        Prop("bindSurface", NapiBindSurface),
        Prop("unbindSurface", NapiUnbindSurface),
        Prop("setOpenUrlHandler", NapiSetOpenUrlHandler),
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);

    if (g_vsync == nullptr) {
        g_vsync = OH_NativeVSync_Create(kVsyncName, static_cast<unsigned int>(std::strlen(kVsyncName)));
        if (g_vsync == nullptr) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "OH_NativeVSync_Create failed");
        }
    }

    uv_loop_t* loop = nullptr;
    if (napi_get_uv_event_loop(env, &loop) == napi_ok && loop != nullptr) {
        if (!g_frameAsyncInited) {
            if (uv_async_init(loop, &g_frameAsync, OnMainFrameAsync) == 0) {
                g_frameAsyncInited = true;
            }
        }
        if (!g_wakeAsyncInited) {
            if (uv_async_init(loop, &g_wakeAsync, OnWakeAsync) == 0) {
                g_wakeAsyncInited = true;
            }
        }
        if (!g_frameTimerInited) {
            if (uv_timer_init(loop, &g_frameTimer) == 0) {
                g_frameTimerInited = true;
            }
        }
        if (!g_openUrlAsyncInited) {
            if (uv_async_init(loop, &g_openUrlAsync, OnOpenUrlAsync) == 0) {
                g_openUrlAsyncInited = true;
            }
        }
        if (g_openUrlThread == std::thread::id()) {
            g_openUrlThread = std::this_thread::get_id();
        }
        RuneImeBridge_InitUv(loop);
    }
    rune_ohos_set_wake_callback(reinterpret_cast<uintptr_t>(&OnRustWakeCallback));
    rune_ohos_set_file_dialog_callback(reinterpret_cast<uintptr_t>(&OnRustFileDialogRequest));
    rune_ohos_set_open_url_callback(reinterpret_cast<uintptr_t>(&OpenUrlCCallback));
    rune_ohos_clipboard_register_hooks(&g_clipboardCbs);

    BindNativeXComponent(env, exports);
    return exports;
}
EXTERN_C_END

} // namespace

void RuneHostPumpFrameNow() {
    g_frameNeeded.store(true);
    PumpFrameOnUi(0);
}

// Constant-initialized into .data so it is fully populated before any
// __attribute__((constructor)) runs (a function-return initializer would be
// dynamically initialized and could still be all-zero when registration runs).
static napi_module g_runeModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "entry",
    .nm_priv = nullptr,
    .reserved = {nullptr},
};

extern "C" __attribute__((constructor)) void RegisterRuneEntryModule(void) {
    napi_module_register(&g_runeModule);
}
