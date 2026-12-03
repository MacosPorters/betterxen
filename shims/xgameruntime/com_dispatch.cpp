/*
 * Clean-room COM IUnknown vtable dispatch for xgameruntime.dll!QueryApiImpl (#456).
 *
 * Provenance: Interface identifiers, IUnknown inheritance, and vtable slot indices were
 * established via clean-room black-box interoperability testing against Microsoft's publicly
 * distributed PC GDK NuGet package (Microsoft.GDK.Windows 2610.0.9661, nuget.org) using an
 * independently authored synthetic caller invoking public documented GDK APIs. No Microsoft
 * source code or binary code is copied or bundled.
 *
 * XGameSave and XPackage class ids, interface ids, and vtable order are separate from that
 * work. Those facts are from https://github.com/xodus-gaming/xgameruntime-docs commit
 * 7090008692569aa6081e30dfdd9de58237741e24. Function signatures follow the public Microsoft
 * Learn GDK reference (learn.microsoft.com/gaming/gdk). No text from either source is copied.
 *
 * The accessibility, launcher, app capture and game event keys and slot orders (#775) are from
 * the authorized console runtime library, which shows which key and slot each public function
 * uses; the function contracts are the public GDK headers. The same holds for the slots and
 * the app-capture metadata key added for #775 part 2.
 */
#include "com_dispatch.h"

#include "runtime_internal.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "bx_log.h"
#include "task_queue.h"

extern "C" {
HRESULT WINAPI XTaskQueueCreate(bx::gdk::DispatchMode, bx::gdk::DispatchMode, void**);
void WINAPI XTaskQueueCloseHandle(void*);
bool WINAPI XTaskQueueDispatch(void*, bx::gdk::Port, uint32_t);
HRESULT WINAPI XTaskQueueSubmitCallback(void*, bx::gdk::Port, void*, void (CALLBACK*)(void*, bool));
HRESULT WINAPI XTaskQueueSubmitDelayedCallback(void*, bx::gdk::Port, uint32_t, void*,
                                                           void (CALLBACK*)(void*, bool));
bool WINAPI XTaskQueueGetCurrentProcessTaskQueue(void**);
HRESULT WINAPI bx_xtq_duplicate_handle(void*, void**);
HRESULT WINAPI bx_xtq_get_port(void*, bx::gdk::Port, void**);
HRESULT WINAPI bx_xtq_create_composite(void*, void*, void**);

HRESULT WINAPI XAsyncGetStatus(void*, bool);
HRESULT WINAPI XAsyncGetResultSize(void*, size_t*);
void WINAPI XAsyncCancel(void*);

HRESULT WINAPI XUserAddAsync(uint32_t, void*);
HRESULT WINAPI XUserAddResult(void*, void**);
void WINAPI XUserCloseHandle(void*);
HRESULT WINAPI bx_xuser_duplicate_handle(void*, void**);
bool WINAPI bx_xuser_is_handle(void*);
HRESULT WINAPI XUserGetId(void*, uint64_t*);
HRESULT WINAPI XUserGetGamertag(void*, uint32_t, size_t, char*, size_t*);
HRESULT WINAPI XUserGetTokenAndSignatureAsync(void*, uint32_t, const char*, const char*, size_t, const void*, size_t,
                                              const uint8_t*, void*);
HRESULT WINAPI XUserGetTokenAndSignatureResultSize(void*, size_t*);
HRESULT WINAPI XUserGetTokenAndSignatureResult(void*, size_t, void*, void**, size_t*);
HRESULT WINAPI XUserResolvePrivilegeWithUiAsync(void*, uint32_t, uint32_t, void*);
HRESULT WINAPI XUserResolvePrivilegeWithUiResult(void*);

HRESULT WINAPI XStoreCreateContext(void*, void**);
void WINAPI XStoreCloseContextHandle(void*);
HRESULT WINAPI XStoreQueryGameLicenseAsync(void*, void*);
HRESULT WINAPI XStoreQueryGameLicenseResult(void*, void*);
bool WINAPI bx_xstore_is_context(void*);
HRESULT WINAPI bx_xuser_get_local_id(void*, uint64_t*);
HRESULT WINAPI bx_xuser_find(bool, uint64_t, void**);

HRESULT WINAPI XAsyncBegin(void*, void*, const void*, const char*, void*);
HRESULT WINAPI XAsyncSchedule(void*, uint32_t);
void WINAPI XAsyncComplete(void*, HRESULT, size_t);
HRESULT WINAPI XAsyncGetResult(void*, const void*, size_t, void*, size_t*);
HRESULT WINAPI bx_xtq_terminate(void*, bool, void*, void (CALLBACK*)(void*));

HRESULT WINAPI XSystemGetConsoleId(size_t, char*, size_t*);
uint32_t WINAPI XSystemGetDeviceType();
HRESULT WINAPI XSystemGetXboxLiveSandboxId(size_t, char*, size_t*);

HRESULT WINAPI XPersistentLocalStorageGetPathSize(size_t*);
HRESULT WINAPI XPersistentLocalStorageGetPath(size_t, char*, size_t*);
HRESULT WINAPI XPersistentLocalStorageGetSpaceInfo(void*);

} // extern "C"

namespace bx::gdk {
namespace {

constexpr GUID kIUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

// Public Microsoft.GDK.Windows 2610.0.9661 QueryApiImpl class & interface identifiers.
constexpr GUID kCoreGuid = {0x073B7DCB, 0x1FCF, 0x4030, {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28}};
constexpr GUID kFeatureGuid = {0x8836FE87, 0xEDB9, 0x4FE3, {0x8D, 0xAD, 0x05, 0xF0, 0xD2, 0xCD, 0x5B, 0x40}};
constexpr GUID kSystemClsid = {0xE349BD1A, 0xFC20, 0x4E40, {0xB9, 0x9C, 0x41, 0x78, 0xCC, 0x6B, 0x40, 0x9F}};
constexpr GUID kSystemIid = {0x1861CF2E, 0xE18B, 0x4834, {0xA9, 0xF5, 0xB4, 0xA4, 0xE6, 0xEF, 0xB4, 0xCF}};
constexpr GUID kErrorGuid = {0x8CA467F7, 0x22E8, 0x4096, {0x84, 0x56, 0xBB, 0x8A, 0xA1, 0x3F, 0x79, 0xD8}};
constexpr GUID kPlsClsid = {0xF4FAF4D4, 0x2D04, 0x4FCE, {0xB3, 0xE0, 0x47, 0x4A, 0x71, 0x3A, 0x3E, 0x84}};
constexpr GUID kPlsIid = {0x41A4E10C, 0x5A7E, 0x41D9, {0x8C, 0x37, 0x37, 0xBD, 0xE6, 0x2A, 0x07, 0xD6}};
constexpr GUID kUserClsid = {0x01ACD177, 0x91F9, 0x4763, {0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0}};
constexpr GUID kUserGamertagIid = {0xCEF4FAC0, 0x7676, 0x4A94, {0xA1, 0x19, 0x4C, 0x43, 0xF9, 0xEB, 0x5B, 0x74}};
constexpr GUID kStoreClsid = {0x0DD112AC, 0x7C24, 0x448C, {0xB9, 0x2B, 0x39, 0x60, 0xFB, 0x5B, 0xD3, 0x0C}};
constexpr GUID kStoreIid = {0xB09D803C, 0x2414, 0x4A05, {0x82, 0xC6, 0x66, 0xDF, 0xDC, 0x9E, 0x9A, 0x44}};
constexpr GUID kStoreDurablesIid = {0x2D42FEA5, 0xE71D, 0x4B76, {0x97, 0xCD, 0xC5, 0x0A, 0xFB, 0xB3, 0xAE, 0x5D}};
constexpr GUID kGameUiClsid = {0xDFCD4649, 0x4FF8, 0x4043, {0xBA, 0x07, 0x35, 0xD6, 0x07, 0xDF, 0x98, 0xB0}};
constexpr GUID kGameUiIid = {0xEAF669DF, 0x5542, 0x4590, {0x99, 0xA3, 0x8D, 0xC0, 0x61, 0xF8, 0x37, 0xCC}};
constexpr GUID kNetworkingClsid = {0x37E56907, 0x2F10, 0x41E8, {0xB7, 0x2F, 0x36, 0xED, 0xB1, 0x85, 0x33, 0x1A}};
constexpr GUID kNetworkingIid = {0xBF2346B2, 0x39AF, 0x4658, {0xB5, 0xEA, 0x44, 0x71, 0x3C, 0x7E, 0x83, 0xB3}};
constexpr GUID kGameClsid = {0x973A344E, 0x24BF, 0x4D0F, {0x84, 0x57, 0x56, 0xC5, 0x34, 0x89, 0x2B, 0x29}};
constexpr GUID kGameIid = {0x2549F142, 0x6419, 0x4A06, {0x97, 0xB5, 0x93, 0x1A, 0xAB, 0x7C, 0x2F, 0x34}};
// XSystemGetAnalyticsInfo and XDisplayTryEnableHdrMode reach the runtime through these keys
// (from authorized GDK material; see the CHANGELOG). The function contracts are public.
constexpr GUID kAnalyticsGuid = {0xB884675D, 0xB738, 0x4A9C, {0x81, 0x5D, 0x9A, 0x9A, 0x1E, 0x0C, 0x6C, 0x9B}};
constexpr GUID kDisplayClsid = {0x03F0FE74, 0xFDD9, 0x4E5C, {0xB6, 0x30, 0xF9, 0x33, 0x9C, 0x47, 0xAC, 0xC5}};
constexpr GUID kDisplayIid = {0x35F07670, 0x706E, 0x4BFB, {0x94, 0x76, 0x09, 0x07, 0x98, 0xC5, 0xEB, 0xF3}};

bool guid_eq(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

struct ComSingleton {
    const void* const* vtbl;
    const GUID* iid;
    const char* name;
};

HRESULT WINAPI com_query_interface(void* self, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!riid) return E_INVALIDARG;
    auto* obj = static_cast<ComSingleton*>(self);
    if (guid_eq(*riid, kIUnknown) || guid_eq(*riid, *obj->iid)) {
        *out = obj;
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG WINAPI com_add_ref(void*) {
    return 1;
}

ULONG WINAPI com_release(void*) {
    return 1;
}

template <size_t Slot>
HRESULT WINAPI com_unimpl_slot(void* self) {
    auto* obj = static_cast<const ComSingleton*>(self);
    char method[32];
    std::snprintf(method, sizeof(method), "slot_%zu", Slot);
    BX_VTABLE_STUB_LOG(obj ? obj->name : "IXGameRuntime", static_cast<uint32_t>(Slot), method);
    return E_NOTIMPL;
}

template <size_t N, size_t... Is>
constexpr std::array<const void*, N> make_default_vtbl_impl(std::index_sequence<Is...>) {
    return {((Is == 0)   ? reinterpret_cast<const void*>(&com_query_interface)
             : (Is == 1) ? reinterpret_cast<const void*>(&com_add_ref)
             : (Is == 2) ? reinterpret_cast<const void*>(&com_release)
                         : reinterpret_cast<const void*>(&com_unimpl_slot<Is>))...};
}

template <size_t N>
std::array<const void*, N> make_default_vtbl() {
    return make_default_vtbl_impl<N>(std::make_index_sequence<N>{});
}

// --- Offline helpers shared by the families below ---

// BetterXen's offline refusal for a feature with no host counterpart (app capture, speech
// output). The documentation names no specific code for these.
constexpr HRESULT kOfflineNotSupported = static_cast<HRESULT>(0x80070032L);   // HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
// Public XGameErr.h: XLaunchUri found no app to handle the URI.
constexpr HRESULT kNoPackageIdentifier = static_cast<HRESULT>(0x89245208L);

// Logs the first call of each function only: titles poll some of these every frame.
#define BX_LOG_ONCE(event, detail) \
    do { \
        static std::atomic<bool> logged_once{false}; \
        if (!logged_once.exchange(true)) bx_log_emit(BX_LOG_INFO, "xgameruntime", event, detail); \
    } while (false)

// Handles this runtime gives out (speech synthesizers, display timeout deferrals). Each is a
// distinct heap address, so a handle of one kind is never valid as the other.
struct OfflineHandle {
    uint32_t kind;
};
constexpr uint32_t kSpeechSynthesizerKind = 0x53504348u;   // "SPCH"
constexpr uint32_t kTimeoutDeferralKind = 0x44464552u;     // "DFER"
std::mutex offline_handles_mutex;
std::unordered_set<OfflineHandle*> offline_handles;

void* open_offline_handle(uint32_t kind) {
    auto* handle = new (std::nothrow) OfflineHandle{kind};
    if (!handle) return nullptr;
    try {
        std::lock_guard lock(offline_handles_mutex);
        offline_handles.insert(handle);
    } catch (const std::bad_alloc&) {
        delete handle;
        return nullptr;
    }
    return handle;
}
bool is_offline_handle(void* handle, uint32_t kind) {
    std::lock_guard lock(offline_handles_mutex);
    const auto it = offline_handles.find(static_cast<OfflineHandle*>(handle));
    return it != offline_handles.end() && (*it)->kind == kind;
}
bool close_offline_handle(void* handle, uint32_t kind) {
    std::lock_guard lock(offline_handles_mutex);
    const auto it = offline_handles.find(static_cast<OfflineHandle*>(handle));
    if (it == offline_handles.end() || (*it)->kind != kind) return false;
    delete *it;
    offline_handles.erase(it);
    return true;
}

// --- Core (XAsync + XTaskQueue + XThread) ---

thread_local bool tls_time_sensitive = false;

HRESULT WINAPI core_async_get_status(void*, void* async, bool wait) {
    return XAsyncGetStatus(async, wait);
}
HRESULT WINAPI core_async_get_result_size(void*, void* async, size_t* size) {
    return XAsyncGetResultSize(async, size);
}
void WINAPI core_async_cancel(void*, void* async) {
    XAsyncCancel(async);
}
// XAsyncRun: the title's work callback runs on the block's work port and its return value
// completes the block (no result payload).
struct AsyncRunOp final : bx::gdk::AsyncOp {
    using Work = HRESULT (CALLBACK*)(void*);
    Work work;
    void* block;
    AsyncRunOp(Work work, void* block) : work(work), block(block) {}
    uint32_t kind() const override { return 0x4E5552u; }   // "RUN"
    HRESULT execute() override { return work(block); }
    size_t result_size() const override { return 0; }
};
HRESULT WINAPI core_async_run(void*, void* async, AsyncRunOp::Work work) {
    if (!async || !work) return E_INVALIDARG;
    auto op = std::unique_ptr<bx::gdk::AsyncOp>(new (std::nothrow) AsyncRunOp(work, async));
    if (!op) return E_OUTOFMEMORY;
    return bx::gdk::begin_async_op(async, std::move(op));
}
HRESULT WINAPI core_tq_create_composite(void*, void* work_port, void* completion_port, void** out) {
    return bx_xtq_create_composite(work_port, completion_port, out);
}
HRESULT WINAPI core_tq_get_port(void*, void* queue, Port port, void** out) {
    return bx_xtq_get_port(queue, port, out);
}
HRESULT WINAPI core_tq_duplicate(void*, void* queue, void** out) {
    return bx_xtq_duplicate_handle(queue, out);
}
HRESULT WINAPI core_tq_create(void*, DispatchMode work, DispatchMode comp, void** out) {
    return XTaskQueueCreate(work, comp, out);
}
bool WINAPI core_tq_dispatch(void*, void* queue, Port port, uint32_t timeout) {
    return XTaskQueueDispatch(queue, port, timeout);
}
void WINAPI core_tq_close(void*, void* queue) {
    XTaskQueueCloseHandle(queue);
}
HRESULT WINAPI core_tq_submit(void*, void* queue, Port port, void* ctx, void (CALLBACK* cb)(void*, bool)) {
    return XTaskQueueSubmitCallback(queue, port, ctx, cb);
}
HRESULT WINAPI core_tq_submit_delayed(void*, void* queue, Port port, uint32_t delay_ms, void* ctx,
                                      void (CALLBACK* cb)(void*, bool)) {
    if (delay_ms > 0) {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "queued delay_ms=%lu", static_cast<unsigned long>(delay_ms));
        bx_log_emit(BX_LOG_INFO, "xgameruntime", "XTaskQueueSubmitDelayedCallback", detail);
    }
    return XTaskQueueSubmitDelayedCallback(queue, port, delay_ms, ctx, cb);
}
bool WINAPI core_tq_get_process(void*, void** out) {
    return XTaskQueueGetCurrentProcessTaskQueue(out);
}
HRESULT WINAPI core_thread_set_time_sensitive(void*, bool is_ts) {
    tls_time_sensitive = is_ts;
    return S_OK;
}
HRESULT WINAPI core_thread_verify_not_time_sensitive(void*) {
    return tls_time_sensitive ? E_FAIL : S_OK;
}
HRESULT WINAPI core_runtime_guard_hook(void*, uint32_t, void*) {
    // Invoked by public GDK static thunks before subsystem dispatch.
    return S_OK;
}
bool WINAPI core_thread_is_time_sensitive(void*) {
    return tls_time_sensitive;
}
// XAsyncProvider.h (xgameruntime.cpp) and XTaskQueueTerminate (task_queue.cpp), #775.
HRESULT WINAPI core_async_begin(void*, void* async, void* context, const void* identity, const char* name,
                                void* provider) {
    return XAsyncBegin(async, context, identity, name, provider);
}
HRESULT WINAPI core_async_schedule(void*, void* async, uint32_t delay_ms) {
    return XAsyncSchedule(async, delay_ms);
}
void WINAPI core_async_complete(void*, void* async, HRESULT result, size_t required) {
    XAsyncComplete(async, result, required);
}
HRESULT WINAPI core_async_get_result(void*, void* async, const void* identity, size_t size, void* buffer,
                                     size_t* used) {
    return XAsyncGetResult(async, identity, size, buffer, used);
}
HRESULT WINAPI core_tq_terminate(void*, void* queue, bool wait, void* context, void (CALLBACK* callback)(void*)) {
    return bx_xtq_terminate(queue, wait, context, callback);
}

const std::array<const void*, 36> kCoreVtbl = [] {
    auto v = make_default_vtbl<36>();
    v[3] = reinterpret_cast<const void*>(&core_async_get_status);
    v[4] = reinterpret_cast<const void*>(&core_async_get_result_size);
    v[5] = reinterpret_cast<const void*>(&core_async_cancel);
    v[6] = reinterpret_cast<const void*>(&core_async_run);
    v[7] = reinterpret_cast<const void*>(&core_async_begin);
    v[9] = reinterpret_cast<const void*>(&core_async_schedule);
    v[10] = reinterpret_cast<const void*>(&core_async_complete);
    v[11] = reinterpret_cast<const void*>(&core_async_get_result);
    v[12] = reinterpret_cast<const void*>(&core_tq_create);
    v[13] = reinterpret_cast<const void*>(&core_tq_create_composite);
    v[14] = reinterpret_cast<const void*>(&core_tq_get_port);
    v[15] = reinterpret_cast<const void*>(&core_tq_duplicate);
    v[16] = reinterpret_cast<const void*>(&core_tq_dispatch);
    v[17] = reinterpret_cast<const void*>(&core_tq_close);
    v[18] = reinterpret_cast<const void*>(&core_tq_submit);
    v[19] = reinterpret_cast<const void*>(&core_tq_submit_delayed);
    v[22] = reinterpret_cast<const void*>(&core_tq_terminate);
    v[25] = reinterpret_cast<const void*>(&core_tq_get_process);
    v[27] = reinterpret_cast<const void*>(&core_thread_set_time_sensitive);
    v[28] = reinterpret_cast<const void*>(&core_thread_verify_not_time_sensitive);
    v[29] = reinterpret_cast<const void*>(&core_runtime_guard_hook);
    v[30] = reinterpret_cast<const void*>(&core_thread_is_time_sensitive);
    return v;
}();
ComSingleton kCoreObj{kCoreVtbl.data(), &kCoreGuid, "IXGameRuntimeCore"};

// --- XGameRuntimeIsFeatureAvailable ---

bool WINAPI feature_is_available(void*, uint32_t feature) {
    // XGameRuntimeFeature enum values from public XGameRuntimeFeature.h.
    switch (feature) {
        case 2:  // XAsync
        case 5:  // XGame
        case 8:  // XGameUI
        case 10: // XNetworking
        case 12: // XPersistentLocalStorage
        case 14: // XStore
        case 15: // XSystem
        case 16: // XTaskQueue
        case 17: // XThread
        case 18: // XUser
        case 19: // XError
            return true;
        default:
            return false;
    }
}

const std::array<const void*, 8> kFeatureVtbl = [] {
    auto v = make_default_vtbl<8>();
    v[3] = reinterpret_cast<const void*>(&feature_is_available);
    return v;
}();
ComSingleton kFeatureObj{kFeatureVtbl.data(), &kFeatureGuid, "IXGameRuntimeFeature"};

// --- XSystem ---

HRESULT WINAPI sys_get_console_id(void*, size_t sz, char* out, size_t* used) {
    return XSystemGetConsoleId(sz, out, used);
}
HRESULT WINAPI sys_get_sandbox_id(void*, size_t sz, char* out, size_t* used) {
    return XSystemGetXboxLiveSandboxId(sz, out, used);
}
HRESULT WINAPI sys_get_app_device_id(void*, size_t sz, char* out, size_t* used) {
    constexpr char kDeviceId[] = "BX-OFFLINE-APP-DEVICE-000000000001";
    if (used) *used = 0;
    if (!out) return E_POINTER;
    const size_t req = sizeof(kDeviceId);
    if (sz < req) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(out, kDeviceId, req);
    if (used) *used = req;
    return S_OK;
}
HRESULT WINAPI sys_handle_track(void*, void*, void*) {
    return S_OK;
}
bool WINAPI sys_is_handle_valid(void*, void* handle) {
    return handle != nullptr;
}
void WINAPI sys_allow_full_bandwidth(void*, bool) {}

const std::array<const void*, 12> kSystemVtbl = [] {
    auto v = make_default_vtbl<12>();
    v[3] = reinterpret_cast<const void*>(&sys_get_console_id);
    v[4] = reinterpret_cast<const void*>(&sys_get_sandbox_id);
    v[5] = reinterpret_cast<const void*>(&sys_get_app_device_id);
    v[6] = reinterpret_cast<const void*>(&sys_handle_track);
    v[7] = reinterpret_cast<const void*>(&sys_is_handle_valid);
    v[8] = reinterpret_cast<const void*>(&sys_allow_full_bandwidth);
    return v;
}();
ComSingleton kSystemObj{kSystemVtbl.data(), &kSystemIid, "IXSystem"};

// --- XSystemGetAnalyticsInfo (public XSystem.h contract) ---

// Public XVersion: four uint16_t fields in this order, overlaid on a uint64_t.
struct XVersionLayout {
    uint16_t major;
    uint16_t minor;
    uint16_t build;
    uint16_t revision;
};
// Public XSystemAnalyticsInfo.
struct XSystemAnalyticsInfoLayout {
    XVersionLayout osVersion;
    XVersionLayout hostingOsVersion;
    char family[64];
    char form[64];
};
static_assert(sizeof(XSystemAnalyticsInfoLayout) == 0x90, "XSystemAnalyticsInfo is 144 bytes");

// Slot 3 returns the structure by value: MSVC passes the result buffer after `this` and
// returns the same pointer.
XSystemAnalyticsInfoLayout* WINAPI analytics_get_info(void*, XSystemAnalyticsInfoLayout* out) {
    if (!out) return out;
    std::memset(out, 0, sizeof(*out));
    // BetterXen's own synthetic title and system OS version; not a console build number.
    out->osVersion = {10, 0, 26100, 0};
    out->hostingOsVersion = {10, 0, 26100, 0};
    std::snprintf(out->family, sizeof(out->family), "Xbox");
    // Series S for the Lockhart profile, Series X for Anaconda (XSystemGetDeviceType 6 / 7).
    std::snprintf(out->form, sizeof(out->form), "%s",
                  XSystemGetDeviceType() == 7u ? "Xbox Series X" : "Xbox Series S");
    char detail[160];
    std::snprintf(detail, sizeof(detail), "family=%s form='%s' os=10.0.26100.0 synthetic=1", out->family,
                  out->form);
    bx_log_emit(BX_LOG_INFO, "xgameruntime", "XSystemGetAnalyticsInfo", detail);
    return out;
}

const std::array<const void*, 8> kAnalyticsVtbl = [] {
    auto v = make_default_vtbl<8>();
    v[3] = reinterpret_cast<const void*>(&analytics_get_info);
    return v;
}();
ComSingleton kAnalyticsObj{kAnalyticsVtbl.data(), &kAnalyticsGuid, "IXSystemAnalytics"};

// --- XDisplayTryEnableHdrMode (public XDisplay.h contract) ---

// Public XDisplayHdrModeInfo.
struct XDisplayHdrModeInfoLayout {
    float minToneMapLuminance;
    float maxToneMapLuminance;
    float maxFullFrameToneMapLuminance;
};
constexpr uint32_t kHdrModeResultDisabled = 2;  // XDisplayHdrModeResult::Disabled

// BetterXen presents SDR through the host swap chain, so HDR is reported as not enabled:
// a successful Disabled answer, not the failure value Unknown. The output is only meaningful
// when HDR is enabled, so it is cleared.
uint32_t WINAPI display_try_enable_hdr(void*, uint32_t preference, XDisplayHdrModeInfoLayout* info) {
    if (info) std::memset(info, 0, sizeof(*info));
    char detail[96];
    std::snprintf(detail, sizeof(detail), "preference=%u result=disabled reason=sdr_presentation", preference);
    bx_log_emit(BX_LOG_INFO, "xgameruntime", "XDisplayTryEnableHdrMode", detail);
    return kHdrModeResultDisabled;
}

const std::array<const void*, 8> kDisplayVtbl = [] {
    auto v = make_default_vtbl<8>();
    v[4] = reinterpret_cast<const void*>(&display_try_enable_hdr);
    return v;
}();
ComSingleton kDisplayObj{kDisplayVtbl.data(), &kDisplayIid, "IXDisplay"};

// --- XError ---

void WINAPI err_set_callback(void*, void*, void*) {}
void WINAPI err_set_options(void*, uint32_t, uint32_t) {}

/*
 * IXError slot 3. xodus-gaming/xgameruntime-docs (commit 7090008) lists this slot as unknown.
 * Its behaviour here comes from the #492 review's interop observation (atesahmet0,
 * 2026-11-26): the GDK's static library calls it before some subsystem calls, for example
 * XPackageMount, and continues only when it returns false. The default stub returned E_NOTIMPL,
 * whose low byte reads as true and stopped those calls. The parameters are not known, so none
 * are read. It is logged once so the call stays visible in `bx-cli trace`.
 */
bool WINAPI err_slot3(void*) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        bx_log_emit(BX_LOG_INFO, "xgameruntime", "IXError_slot3", "returning false (continue); arguments not read");
    }
    return false;
}

const std::array<const void*, 8> kErrorVtbl = [] {
    auto v = make_default_vtbl<8>();
    v[3] = reinterpret_cast<const void*>(&err_slot3);
    v[4] = reinterpret_cast<const void*>(&err_set_callback);
    v[5] = reinterpret_cast<const void*>(&err_set_options);
    return v;
}();
ComSingleton kErrorObj{kErrorVtbl.data(), &kErrorGuid, "IXError"};

// --- XPersistentLocalStorage ---

HRESULT WINAPI pls_get_path_size(void*, size_t* sz) {
    return XPersistentLocalStorageGetPathSize(sz);
}
HRESULT WINAPI pls_get_path(void*, size_t sz, char* out, size_t* used) {
    return XPersistentLocalStorageGetPath(sz, out, used);
}
HRESULT WINAPI pls_get_space_info(void*, void* info) {
    return XPersistentLocalStorageGetSpaceInfo(info);
}

const std::array<const void*, 12> kPlsVtbl = [] {
    auto v = make_default_vtbl<12>();
    v[3] = reinterpret_cast<const void*>(&pls_get_path_size);
    v[4] = reinterpret_cast<const void*>(&pls_get_path);
    v[5] = reinterpret_cast<const void*>(&pls_get_space_info);
    return v;
}();
ComSingleton kPlsObj{kPlsVtbl.data(), &kPlsIid, "IXPersistentLocalStorage"};

// --- XUser ---

std::mutex user_event_mutex;
uint64_t next_user_event_token = 1;
std::unordered_set<uint64_t> user_event_tokens;

void WINAPI user_close_handle(void*, void* h) {
    XUserCloseHandle(h);
}
HRESULT WINAPI user_duplicate_handle(void*, void* user, void** out) {
    const HRESULT hr = bx_xuser_duplicate_handle(user, out);
    bx_log_emit(SUCCEEDED(hr) ? BX_LOG_INFO : BX_LOG_WARN, "xgameruntime", "XUserDuplicateHandle",
                SUCCEEDED(hr) ? "duplicate handle for the offline user" : "invalid user handle");
    return hr;
}
int32_t WINAPI user_compare(void*, void* u1, void* u2) {
    if (u1 == u2) return 0;
    // One offline user: every valid handle (duplicates included) names the same user.
    if (bx_xuser_is_handle(u1) && bx_xuser_is_handle(u2)) return 0;
    return reinterpret_cast<uintptr_t>(u1) < reinterpret_cast<uintptr_t>(u2) ? -1 : 1;
}
HRESULT WINAPI user_get_max_users(void*, uint32_t* max_users) {
    if (!max_users) return E_POINTER;
    *max_users = 1;
    return S_OK;
}
HRESULT WINAPI user_add_async(void*, uint32_t opts, void* async) {
    return XUserAddAsync(opts, async);
}
HRESULT WINAPI user_add_result(void*, void* async, void** out) {
    return XUserAddResult(async, out);
}
// XUserLocalId is a struct of one uint64_t, so it is passed and returned as one.
HRESULT WINAPI user_get_local_id(void*, void* user, uint64_t* local_id) {
    return bx_xuser_get_local_id(user, local_id);
}
HRESULT WINAPI user_find_by_local_id(void*, uint64_t local_id, void** out) {
    return bx_xuser_find(true, local_id, out);
}
HRESULT WINAPI user_find_by_id(void*, uint64_t id, void** out) {
    return bx_xuser_find(false, id, out);
}
HRESULT WINAPI user_get_id(void*, void* user, uint64_t* id) {
    return XUserGetId(user, id);
}
HRESULT WINAPI user_get_is_guest(void*, void* user, bool* is_guest) {
    if (!is_guest) return E_POINTER;
    if (!user) return E_INVALIDARG;
    *is_guest = false;
    return S_OK;
}
HRESULT WINAPI user_get_state(void*, void* user, uint32_t* state) {
    if (!state) return E_POINTER;
    if (!user) return E_INVALIDARG;
    *state = 0; // XUserState::SignedIn
    return S_OK;
}
HRESULT WINAPI user_get_age_group(void*, void* user, uint32_t* age_group) {
    if (!age_group) return E_POINTER;
    if (!user) return E_INVALIDARG;
    *age_group = 3; // XUserAgeGroup::Adult
    return S_OK;
}
HRESULT WINAPI user_check_privilege(void*, void* user, uint32_t, uint32_t, bool* has_priv, uint32_t* deny_reason) {
    if (!has_priv) return E_POINTER;
    if (!user) return E_INVALIDARG;
    *has_priv = true;
    if (deny_reason) *deny_reason = 0; // XUserPrivilegeDenyReason::None
    return S_OK;
}
HRESULT WINAPI user_resolve_priv_async(void*, void* user, uint32_t opts, uint32_t priv, void* async) {
    return XUserResolvePrivilegeWithUiAsync(user, opts, priv, async);
}
HRESULT WINAPI user_resolve_priv_result(void*, void* async) {
    return XUserResolvePrivilegeWithUiResult(async);
}
HRESULT WINAPI user_token_async(void*, void* user, uint32_t opts, const char* method, const char* url,
                                size_t hdr_cnt, const void* hdrs, size_t body_sz, const uint8_t* body, void* async) {
    return XUserGetTokenAndSignatureAsync(user, opts, method, url, hdr_cnt, hdrs, body_sz, body, async);
}
HRESULT WINAPI user_token_result_size(void*, void* async, size_t* sz) {
    return XUserGetTokenAndSignatureResultSize(async, sz);
}
HRESULT WINAPI user_token_result(void*, void* async, size_t sz, void* buf, void** res, size_t* used) {
    return XUserGetTokenAndSignatureResult(async, sz, buf, res, used);
}
HRESULT WINAPI user_register_change_event(void*, void*, void*, void* callback, uint64_t* token) {
    if (!token) return E_POINTER;
    if (!callback) return E_INVALIDARG;
    std::lock_guard lock(user_event_mutex);
    const uint64_t id = next_user_event_token++;
    user_event_tokens.insert(id);
    *token = id;
    return S_OK;
}
bool WINAPI user_unregister_change_event(void*, uint64_t token, bool) {
    std::lock_guard lock(user_event_mutex);
    return user_event_tokens.erase(token) > 0;
}
HRESULT WINAPI user_get_gamertag(void*, void* user, uint32_t comp, size_t sz, char* out, size_t* used) {
    return XUserGetGamertag(user, comp, sz, out, used);
}

const std::array<const void*, 64> kUserVtbl = [] {
    auto v = make_default_vtbl<64>();
    v[3] = reinterpret_cast<const void*>(&user_duplicate_handle);
    v[4] = reinterpret_cast<const void*>(&user_close_handle);
    v[5] = reinterpret_cast<const void*>(&user_compare);
    v[6] = reinterpret_cast<const void*>(&user_get_max_users);
    v[7] = reinterpret_cast<const void*>(&user_add_async);
    v[8] = reinterpret_cast<const void*>(&user_add_result);
    v[9] = reinterpret_cast<const void*>(&user_get_local_id);
    v[10] = reinterpret_cast<const void*>(&user_find_by_local_id);
    v[11] = reinterpret_cast<const void*>(&user_get_id);
    v[12] = reinterpret_cast<const void*>(&user_find_by_id);
    v[13] = reinterpret_cast<const void*>(&user_get_is_guest);
    v[14] = reinterpret_cast<const void*>(&user_get_state);
    v[19] = reinterpret_cast<const void*>(&user_get_age_group);
    v[20] = reinterpret_cast<const void*>(&user_check_privilege);
    v[21] = reinterpret_cast<const void*>(&user_resolve_priv_async);
    v[22] = reinterpret_cast<const void*>(&user_resolve_priv_result);
    v[23] = reinterpret_cast<const void*>(&user_token_async);
    v[24] = reinterpret_cast<const void*>(&user_token_result_size);
    v[25] = reinterpret_cast<const void*>(&user_token_result);
    v[33] = reinterpret_cast<const void*>(&user_register_change_event);
    v[34] = reinterpret_cast<const void*>(&user_unregister_change_event);
    return v;
}();
ComSingleton kUserObj{kUserVtbl.data(), &kUserClsid, "IXUser"};

const std::array<const void*, 8> kUserGamertagVtbl = [] {
    auto v = make_default_vtbl<8>();
    v[3] = reinterpret_cast<const void*>(&user_get_gamertag);
    return v;
}();
ComSingleton kUserGamertagObj{kUserGamertagVtbl.data(), &kUserGamertagIid, "IXUserGamertag"};

// --- Offline async results (#775) ---
// Each offline Async call below starts an XAsyncBlock operation that completes on the block's
// queue with a fixed status; its Result call reads that status (and, on success, the result).

class OfflineOp final : public AsyncOp {
public:
    OfflineOp(uint32_t kind, HRESULT status, size_t size) : kind_(kind), status_(status), size_(size) {}
    uint32_t kind() const override { return kind_; }
    HRESULT execute() override { return status_; }
    size_t result_size() const override { return size_; }

private:
    uint32_t kind_;
    HRESULT status_;
    size_t size_;
};

HRESULT begin_offline(void* async, uint32_t kind, HRESULT status, size_t size = 0) {
    return begin_async_op(async, std::unique_ptr<AsyncOp>(new (std::nothrow) OfflineOp(kind, status, size)));
}

// The status of a finished call, for the ResultSize functions of calls that never succeed.
HRESULT offline_status(void* async) {
    size_t size = 0;
    const HRESULT hr = XAsyncGetResultSize(async, &size);
    return FAILED(hr) ? hr : kIllegalMethodCall;
}

enum : uint32_t {
    kAssociatedProductsOp = 0x42587701,
    kEntitledProductsOp,
    kNextPageOp,
    kPackageLicenseOp,
    kDurablesLicenseOp,
    kConsumableBalanceOp,
    kConsumableFulfillmentOp,
    kCollectionsIdOp,
    kProfileCardOp,
    kTextEntryOp,
    kUdpPortOp,
    kSecurityInfoOp,
};

// Registration tokens for change notifications that never fire offline.
class TokenSet {
public:
    HRESULT add(uint64_t* token) {
        if (!token) return E_POINTER;
        std::lock_guard lock(mutex_);
        try {
            live_.insert(next_);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        *token = next_++;
        return S_OK;
    }
    bool remove(uint64_t token) {
        std::lock_guard lock(mutex_);
        return live_.erase(token) > 0;
    }

private:
    std::mutex mutex_;
    std::unordered_set<uint64_t> live_;
    uint64_t next_ = 1;
};

// --- XStore ---
// Offline there is no store service. Product queries are empty (no add-ons or other products
// can be listed), a package license cannot be acquired because no content package is installed
// (E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER, the code the XStoreAcquireLicenseForPackageAsync page
// gives), and calls that need the service complete with E_GAMESTORE_NETWORK_ERROR: the
// XStoreAcquireLicenseForDurablesAsync page says the first acquisition of a license is a
// service call, and consumables and collections ids are service data.

// XGameErr.h: E_GAMESTORE_NETWORK_ERROR, "The game failed to communicate with the store network".
constexpr HRESULT kStoreNetworkError = static_cast<HRESULT>(0x89245301L);
// BetterXen's answer for a next page of a query that has none (the pages name no code).
constexpr HRESULT kNoMorePages = HRESULT_FROM_WIN32(ERROR_NO_MORE_ITEMS);
constexpr uint32_t kProductQueryKind = 0x50524F44u;   // "PROD"

// Public XStoreConsumableResult.
struct XStoreConsumableResultLayout {
    uint32_t quantity;
};

HRESULT WINAPI store_create_ctx(void*, void* user, void** out) {
    return XStoreCreateContext(user, out);
}
void WINAPI store_close_ctx(void*, void* ctx) {
    XStoreCloseContextHandle(ctx);
}
HRESULT start_store_call(void* ctx, void* async, uint32_t kind, HRESULT status) {
    if (!bx_xstore_is_context(ctx)) return kRuntimeInvalidHandle;
    return begin_offline(async, kind, status);
}
HRESULT finish_products_query(void* async, uint32_t kind, void** query) {
    if (!query) return E_POINTER;
    *query = nullptr;
    return consume_async_op(async, kind, [&](AsyncOp&) {
        *query = open_offline_handle(kProductQueryKind);
        return *query ? S_OK : E_OUTOFMEMORY;
    });
}
HRESULT WINAPI store_assoc_async(void*, void* ctx, uint32_t, uint32_t, void* async) {
    BX_LOG_ONCE("XStoreQueryAssociatedProductsAsync", "offline: empty product query");
    return start_store_call(ctx, async, kAssociatedProductsOp, S_OK);
}
HRESULT WINAPI store_assoc_result(void*, void* async, void** query) {
    return finish_products_query(async, kAssociatedProductsOp, query);
}
HRESULT WINAPI store_entitled_async(void*, void* ctx, uint32_t, uint32_t, void* async) {
    BX_LOG_ONCE("XStoreQueryEntitledProductsAsync", "offline: empty product query");
    return start_store_call(ctx, async, kEntitledProductsOp, S_OK);
}
HRESULT WINAPI store_entitled_result(void*, void* async, void** query) {
    return finish_products_query(async, kEntitledProductsOp, query);
}
using ProductQueryCallback = bool (CALLBACK*)(const void* product, void* context);
// No products: the callback is never called.
HRESULT WINAPI store_enumerate_query(void*, void* query, void*, ProductQueryCallback callback) {
    if (!callback || !is_offline_handle(query, kProductQueryKind)) return E_INVALIDARG;
    return S_OK;
}
bool WINAPI store_query_has_more_pages(void*, void*) {
    return false;
}
HRESULT WINAPI store_query_next_page_async(void*, void* query, void* async) {
    if (!async || !is_offline_handle(query, kProductQueryKind)) return E_INVALIDARG;
    BX_LOG_ONCE("XStoreProductsQueryNextPageAsync", "refused: the query has no more pages");
    return kNoMorePages;
}
HRESULT WINAPI store_query_next_page_result(void*, void* async, void** query) {
    return finish_products_query(async, kNextPageOp, query);
}
void WINAPI store_close_query(void*, void* query) {
    close_offline_handle(query, kProductQueryKind);
}
HRESULT WINAPI store_pkg_lic_async(void*, void* ctx, const char* package, void* async) {
    if (!bx_xstore_is_context(ctx)) return kRuntimeInvalidHandle;
    if (!package || !async) return E_INVALIDARG;
    char detail[192];
    std::snprintf(detail, sizeof(detail), "refused: package not installed id=%.150s", package);
    bx_log_emit(BX_LOG_INFO, "xgameruntime", "XStoreAcquireLicenseForPackageAsync", detail);
    return kNoPackageIdentifier;
}
// No license handle is ever handed out, so nothing can be read, valid or closed.
HRESULT WINAPI store_pkg_lic_result(void*, void* async, void** license) {
    if (!license) return E_POINTER;
    *license = nullptr;
    return consume_async_op(async, kPackageLicenseOp, [](AsyncOp&) { return S_OK; });
}
HRESULT WINAPI store_dur_lic_async(void*, void* ctx, const char* store_id, void* async) {
    if (!store_id) return E_INVALIDARG;
    char detail[192];
    std::snprintf(detail, sizeof(detail), "offline: completes with E_GAMESTORE_NETWORK_ERROR id=%.120s", store_id);
    bx_log_emit(BX_LOG_INFO, "xgameruntime", "XStoreAcquireLicenseForDurablesAsync", detail);
    return start_store_call(ctx, async, kDurablesLicenseOp, kStoreNetworkError);
}
HRESULT WINAPI store_dur_lic_result(void*, void* async, void** license) {
    if (!license) return E_POINTER;
    *license = nullptr;
    return consume_async_op(async, kDurablesLicenseOp, [](AsyncOp&) { return S_OK; });
}
bool WINAPI store_is_license_valid(void*, void*) {
    return false;
}
void WINAPI store_close_license(void*, void*) {
    BX_LOG_ONCE("XStoreCloseLicenseHandle", "no license handle was handed out");
}
HRESULT WINAPI store_game_lic_async(void*, void* ctx, void* async) {
    return XStoreQueryGameLicenseAsync(ctx, async);
}
HRESULT WINAPI store_game_lic_result(void*, void* async, void* out) {
    return XStoreQueryGameLicenseResult(async, out);
}
HRESULT WINAPI store_consumable_async(void*, void* ctx, const char* store_id, void* async) {
    if (!store_id) return E_INVALIDARG;
    BX_LOG_ONCE("XStoreQueryConsumableBalanceRemainingAsync", "offline: completes with E_GAMESTORE_NETWORK_ERROR");
    return start_store_call(ctx, async, kConsumableBalanceOp, kStoreNetworkError);
}
HRESULT finish_consumable(void* async, uint32_t kind, XStoreConsumableResultLayout* result) {
    if (!result) return E_POINTER;
    result->quantity = 0;
    return consume_async_op(async, kind, [](AsyncOp&) { return S_OK; });
}
HRESULT WINAPI store_consumable_result(void*, void* async, XStoreConsumableResultLayout* result) {
    return finish_consumable(async, kConsumableBalanceOp, result);
}
// trackingId is a GUID passed by value, which the x64 convention passes by address; the
// compiler does the same for this declaration.
HRESULT WINAPI store_fulfillment_async(void*, void* ctx, const char* store_id, uint32_t, GUID, void* async) {
    if (!store_id) return E_INVALIDARG;
    BX_LOG_ONCE("XStoreReportConsumableFulfillmentAsync", "offline: completes with E_GAMESTORE_NETWORK_ERROR");
    return start_store_call(ctx, async, kConsumableFulfillmentOp, kStoreNetworkError);
}
HRESULT WINAPI store_fulfillment_result(void*, void* async, XStoreConsumableResultLayout* result) {
    return finish_consumable(async, kConsumableFulfillmentOp, result);
}
HRESULT WINAPI store_collections_id_async(void*, void* ctx, const char* ticket, const char* publisher_user_id,
                                          void* async) {
    if (!ticket || !publisher_user_id) return E_INVALIDARG;
    BX_LOG_ONCE("XStoreGetUserCollectionsIdAsync", "offline: completes with E_GAMESTORE_NETWORK_ERROR");
    return start_store_call(ctx, async, kCollectionsIdOp, kStoreNetworkError);
}
HRESULT WINAPI store_collections_id_size(void*, void* async, size_t* size) {
    if (!size) return E_POINTER;
    *size = 0;
    return offline_status(async);
}
HRESULT WINAPI store_collections_id_result(void*, void* async, size_t size, char* result) {
    if (result && size) result[0] = '\0';
    return consume_async_op(async, kCollectionsIdOp, [](AsyncOp&) { return S_OK; });
}

// The console runtime library calls IXStore at slots up to 83 (call-site observation of a
// project-authorized target build: 82 and 83 are XStoreShowGiftingUIAsync/Result), and
// IXStoreDurables under the same CLSID at 71 and 72. A 40-entry table let those calls read past
// its end and jump to whatever followed it (#774). Every slot without an implementation is a
// logged stub.
const std::array<const void*, 84> kStoreVtbl = [] {
    auto v = make_default_vtbl<84>();
    v[3] = reinterpret_cast<const void*>(&store_create_ctx);
    v[4] = reinterpret_cast<const void*>(&store_close_ctx);
    v[5] = reinterpret_cast<const void*>(&store_assoc_async);
    v[6] = reinterpret_cast<const void*>(&store_assoc_result);
    v[9] = reinterpret_cast<const void*>(&store_entitled_async);
    v[10] = reinterpret_cast<const void*>(&store_entitled_result);
    v[15] = reinterpret_cast<const void*>(&store_enumerate_query);
    v[16] = reinterpret_cast<const void*>(&store_query_has_more_pages);
    v[17] = reinterpret_cast<const void*>(&store_query_next_page_async);
    v[18] = reinterpret_cast<const void*>(&store_query_next_page_result);
    v[19] = reinterpret_cast<const void*>(&store_close_query);
    v[20] = reinterpret_cast<const void*>(&store_pkg_lic_async);
    v[21] = reinterpret_cast<const void*>(&store_pkg_lic_result);
    v[22] = reinterpret_cast<const void*>(&store_is_license_valid);
    v[23] = reinterpret_cast<const void*>(&store_close_license);
    v[28] = reinterpret_cast<const void*>(&store_game_lic_async);
    v[29] = reinterpret_cast<const void*>(&store_game_lic_result);
    v[33] = reinterpret_cast<const void*>(&store_consumable_async);
    v[34] = reinterpret_cast<const void*>(&store_consumable_result);
    v[35] = reinterpret_cast<const void*>(&store_fulfillment_async);
    v[36] = reinterpret_cast<const void*>(&store_fulfillment_result);
    v[37] = reinterpret_cast<const void*>(&store_collections_id_async);
    v[38] = reinterpret_cast<const void*>(&store_collections_id_size);
    v[39] = reinterpret_cast<const void*>(&store_collections_id_result);
    return v;
}();
ComSingleton kStoreObj{kStoreVtbl.data(), &kStoreIid, "IXStore"};

const std::array<const void*, 84> kStoreDurablesVtbl = [] {
    auto v = make_default_vtbl<84>();
    v[71] = reinterpret_cast<const void*>(&store_dur_lic_async);
    v[72] = reinterpret_cast<const void*>(&store_dur_lic_result);
    return v;
}();
ComSingleton kStoreDurablesObj{kStoreDurablesVtbl.data(), &kStoreDurablesIid, "IXStoreDurables"};

// --- XGameUi ---
// There is no system UI to show a profile card or an on-screen keyboard, so both requests
// end as a dismissed UI does: the call completes with E_ABORT and no text.

HRESULT WINAPI gameui_profile_async(void*, void* async, void* user, uint64_t) {
    if (!is_valid_user(user)) return E_INVALIDARG;
    BX_LOG_ONCE("XGameUiShowPlayerProfileCardAsync", "no system UI: completes with E_ABORT");
    return begin_offline(async, kProfileCardOp, E_ABORT);
}
HRESULT WINAPI gameui_profile_result(void*, void* async) {
    return consume_async_op(async, kProfileCardOp, [](AsyncOp&) { return S_OK; });
}
HRESULT WINAPI gameui_text_async(void*, void* async, const char*, const char*, const char*, uint32_t, uint32_t) {
    BX_LOG_ONCE("XGameUiShowTextEntryAsync", "no on-screen keyboard: completes with E_ABORT");
    return begin_offline(async, kTextEntryOp, E_ABORT);
}
HRESULT WINAPI gameui_text_result_size(void*, void* async, uint32_t* size) {
    if (!size) return E_POINTER;
    *size = 0;
    return offline_status(async);
}
HRESULT WINAPI gameui_text_result(void*, void* async, uint32_t size, char* text, uint32_t* used) {
    if (used) *used = 0;
    if (text && size) text[0] = '\0';
    return consume_async_op(async, kTextEntryOp, [](AsyncOp&) { return S_OK; });
}

const std::array<const void*, 51> kGameUiVtbl = [] {
    auto v = make_default_vtbl<51>();
    v[7] = reinterpret_cast<const void*>(&gameui_profile_async);
    v[8] = reinterpret_cast<const void*>(&gameui_profile_result);
    v[17] = reinterpret_cast<const void*>(&gameui_text_async);
    v[18] = reinterpret_cast<const void*>(&gameui_text_result_size);
    v[19] = reinterpret_cast<const void*>(&gameui_text_result);
    return v;
}();
ComSingleton kGameUiObj{kGameUiVtbl.data(), &kGameUiIid, "IXGameUi"};

// --- XNetworking ---

struct ConnectivityHint {
    uint32_t connectivity_level;
    uint32_t connectivity_cost;
    uint32_t iana_interface_type;
    bool network_initialized;
    bool approaching_data_limit;
    bool over_data_limit;
    bool roaming;
};
static_assert(sizeof(ConnectivityHint) == 16);

// Public XNetworkingSecurityInformation and XNetworkingThumbprint.
struct XNetworkingThumbprintLayout {
    uint32_t thumbprintType;
    size_t thumbprintBufferByteCount;
    uint8_t* thumbprintBuffer;
};
struct XNetworkingSecurityInformationLayout {
    uint32_t enabledHttpSecurityProtocolFlags;
    size_t thumbprintCount;
    XNetworkingThumbprintLayout* thumbprints;
};
static_assert(sizeof(XNetworkingSecurityInformationLayout) == 24);

// XNetworkingQueryPreferredLocalUdpMultiplayerPort page: the port defaults to UDP 3074.
constexpr uint16_t kPreferredUdpPort = 3074;
// WinHTTP's WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3: no title
// service configuration restricts the protocols offline, so the current ones are allowed.
constexpr uint32_t kSecureProtocols = 0x00000800u | 0x00002000u;

HRESULT WINAPI net_get_connectivity_hint(void*, ConnectivityHint* hint) {
    if (!hint) return E_POINTER;
    // Offline profile: ConnectivityLevelHint::None (1), CostHint::Unrestricted (1).
    *hint = {1u, 1u, 6u, true, false, false, false};
    return S_OK;
}
HRESULT WINAPI net_udp_port(void*, uint16_t* port) {
    if (!port) return E_POINTER;
    *port = kPreferredUdpPort;
    BX_LOG_ONCE("XNetworkingQueryPreferredLocalUdpMultiplayerPort", "port=3074 (documented default)");
    return S_OK;
}
HRESULT WINAPI net_udp_port_async(void*, void* async) {
    return begin_offline(async, kUdpPortOp, S_OK, sizeof(uint16_t));
}
HRESULT WINAPI net_udp_port_result(void*, void* async, uint16_t* port) {
    if (!port) return E_POINTER;
    *port = 0;
    return consume_async_op(async, kUdpPortOp, [&](AsyncOp&) {
        *port = kPreferredUdpPort;
        return S_OK;
    });
}
// No title service endpoints are configured offline: the answer pins no certificate.
HRESULT WINAPI net_sec_info_async(void*, const char* url, void* async) {
    if (!url) return E_INVALIDARG;
    BX_LOG_ONCE("XNetworkingQuerySecurityInformationForUrlAsync", "offline: TLS 1.2/1.3, no thumbprints");
    return begin_offline(async, kSecurityInfoOp, S_OK, sizeof(XNetworkingSecurityInformationLayout));
}
HRESULT WINAPI net_sec_info_size(void*, void* async, size_t* size) {
    if (!size) return E_POINTER;
    *size = 0;
    return XAsyncGetResultSize(async, size);
}
HRESULT WINAPI net_sec_info_result(void*, void* async, size_t size, size_t* used, uint8_t* buffer,
                                   XNetworkingSecurityInformationLayout** info) {
    if (used) *used = 0;
    if (!info) return E_POINTER;
    *info = nullptr;
    return consume_async_op(async, kSecurityInfoOp, [&](AsyncOp&) {
        if (size < sizeof(XNetworkingSecurityInformationLayout)) return kInsufficientBuffer;
        if (!buffer) return E_INVALIDARG;
        auto* out = reinterpret_cast<XNetworkingSecurityInformationLayout*>(buffer);
        *out = {kSecureProtocols, 0, nullptr};
        *info = out;
        if (used) *used = sizeof(*out);
        return S_OK;
    });
}
// With no thumbprint to pin, nothing beyond the HTTP stack's own chain validation applies.
// BetterXen never hands out thumbprints, so a structure with some did not come from here and
// cannot be checked: it fails, as the page asks every failure to be treated as fatal.
HRESULT WINAPI net_verify_server_certificate(void*, void* request,
                                             const XNetworkingSecurityInformationLayout* info) {
    if (!request || !info) return E_INVALIDARG;
    if (info->thumbprintCount == 0) return S_OK;
    BX_LOG_ONCE("XNetworkingVerifyServerCertificate", "refused: thumbprints cannot be checked offline");
    return kOfflineNotSupported;
}

// XNetworkingRegisterConnectivityHintChanged: the page says registration sends an initial
// notification. Offline the hint never changes, so that is the only one.
using ConnectivityHintCallback = void (CALLBACK*)(void* context, const ConnectivityHint* hint);
struct HintRegistration {
    void* context;
    ConnectivityHintCallback callback;
};
std::mutex hint_mutex;
std::unordered_map<uint64_t, HintRegistration> hint_registrations;
uint64_t next_hint_token = 1;

class InitialHintTask final : public Task {
public:
    explicit InitialHintTask(uint64_t token) : token_(token) {}
    void run(const QueueRef&) override {
        HintRegistration registration{};
        {
            std::lock_guard lock(hint_mutex);
            const auto found = hint_registrations.find(token_);
            if (found == hint_registrations.end()) return;   // unregistered meanwhile
            registration = found->second;
        }
        ConnectivityHint hint{};
        net_get_connectivity_hint(nullptr, &hint);
        registration.callback(registration.context, &hint);
    }
    void cancel(const QueueRef&) override {}

private:
    uint64_t token_;
};

HRESULT WINAPI net_register_hint_changed(void*, void* queue, void* context, ConnectivityHintCallback callback,
                                         uint64_t* token) {
    if (!token) return E_POINTER;
    *token = 0;
    if (!callback) return E_INVALIDARG;
    const auto target = acquire_queue(queue);
    if (!target) return queue ? E_HANDLE : E_OUTOFMEMORY;
    uint64_t id = 0;
    try {
        std::lock_guard lock(hint_mutex);
        id = next_hint_token++;
        hint_registrations.emplace(id, HintRegistration{context, callback});
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    auto task = std::unique_ptr<Task>(new (std::nothrow) InitialHintTask(id));
    if (!task || !submit(target, Port::completion, std::move(task))) {
        std::lock_guard lock(hint_mutex);
        hint_registrations.erase(id);
        return task ? E_ABORT : E_OUTOFMEMORY;
    }
    *token = id;
    return S_OK;
}
bool WINAPI net_unregister_hint_changed(void*, uint64_t token, bool) {
    std::lock_guard lock(hint_mutex);
    return hint_registrations.erase(token) > 0;
}

const std::array<const void*, 24> kNetworkingVtbl = [] {
    auto v = make_default_vtbl<24>();
    v[3] = reinterpret_cast<const void*>(&net_udp_port);
    v[4] = reinterpret_cast<const void*>(&net_udp_port_async);
    v[5] = reinterpret_cast<const void*>(&net_udp_port_result);
    v[8] = reinterpret_cast<const void*>(&net_sec_info_async);
    v[9] = reinterpret_cast<const void*>(&net_sec_info_size);
    v[10] = reinterpret_cast<const void*>(&net_sec_info_result);
    v[14] = reinterpret_cast<const void*>(&net_verify_server_certificate);
    v[15] = reinterpret_cast<const void*>(&net_get_connectivity_hint);
    v[16] = reinterpret_cast<const void*>(&net_register_hint_changed);
    v[17] = reinterpret_cast<const void*>(&net_unregister_hint_changed);
    return v;
}();
ComSingleton kNetworkingObj{kNetworkingVtbl.data(), &kNetworkingIid, "IXNetworking"};

// --- XGame ---

HRESULT WINAPI game_get_xbox_title_id(void*, uint32_t* title_id) {
    if (!title_id) return E_POINTER;
    // Synthetic offline title ID for BetterXen runtime.
    *title_id = 0x42580001u;
    return S_OK;
}

// XLaunchNewGame page: the current process always ends, even when the new game cannot be
// started. A relative exePath is taken relative to the running executable's directory. The
// new process is started with the same bottle and gets "exePath args" as its command line.
void WINAPI game_launch_new_game(void*, const char* exe_path, const char* args, void*) {
    char detail[400];
    std::snprintf(detail, sizeof(detail), "exe=%.160s args=%.160s", exe_path ? exe_path : "(null)",
                  args ? args : "");
    bx_log_emit(BX_LOG_INFO, "xgameruntime", "XLaunchNewGame", detail);
    bool started = false;
    if (exe_path && *exe_path) {
        char path[MAX_PATH * 2] = {};
        const bool absolute = exe_path[0] == '\\' || exe_path[0] == '/' || (exe_path[0] && exe_path[1] == ':');
        if (!absolute) {
            const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
            char* slash = n ? std::strrchr(path, '\\') : nullptr;
            if (slash) slash[1] = '\0';
            else path[0] = '\0';
        }
        if (std::strlen(path) + std::strlen(exe_path) < sizeof(path)) {
            std::strcat(path, exe_path);
            char command[MAX_PATH * 2 + 1024];
            const int length = std::snprintf(command, sizeof(command), "\"%s\"%s%s", path, args && *args ? " " : "",
                                             args ? args : "");
            if (length > 0 && static_cast<size_t>(length) < sizeof(command)) {
                STARTUPINFOA startup{};
                startup.cb = sizeof(startup);
                PROCESS_INFORMATION process{};
                started = CreateProcessA(path, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup,
                                         &process) != FALSE;
                if (started) {
                    CloseHandle(process.hThread);
                    CloseHandle(process.hProcess);
                }
            }
        }
    }
    bx_log_emit(started ? BX_LOG_INFO : BX_LOG_WARN, "xgameruntime", "XLaunchNewGame",
                started ? "new process started; ending this one" : "could not start the new game; ending this one");
    TerminateProcess(GetCurrentProcess(), 0);
}

const std::array<const void*, 8> kGameVtbl = [] {
    auto v = make_default_vtbl<8>();
    v[3] = reinterpret_cast<const void*>(&game_get_xbox_title_id);
    v[4] = reinterpret_cast<const void*>(&game_launch_new_game);
    return v;
}();
ComSingleton kGameObj{kGameVtbl.data(), &kGameIid, "IXGame"};

// --- XGameSave / XPackage (#468) ---
// Ids and inheritance from xodus-gaming/xgameruntime-docs commit
// 7090008692569aa6081e30dfdd9de58237741e24.
// IXGameSaveImpl uses the class id and lists 27 methods in slots 3-29.
// IXGameSaveImpl2 adds 3 XGameSaveFiles methods in slots 30-32.
// IXGameSaveImpl3 adds none.
// IXPackageImpl lists 32 methods in slots 3-34.
// IXPackageImpl2 adds 4 methods in slots 35-38.
// IXPackageImpl3 adds 2 methods in slots 39-40.
// IXPackageImpl4 adds XPackageGetPackageKind at slot 41.

constexpr GUID kGameSaveClsid = {0x704C3F58, 0xE629, 0x4CC2, {0xB1, 0x97, 0x30, 0x51, 0x1B, 0x99, 0x6F, 0xE2}};
constexpr GUID kGameSaveIid2 = {0x704C3F58, 0xE629, 0x4CC2, {0xB1, 0x97, 0x30, 0x51, 0x1B, 0x99, 0x6E, 0xE2}};
constexpr GUID kGameSaveIid3 = {0x1BFFF3AF, 0xF14A, 0x40A3, {0x8E, 0x35, 0x9A, 0xDA, 0x90, 0x65, 0x93, 0xF9}};
constexpr GUID kPackageClsid = {0xAF406016, 0xE850, 0x4AA8, {0xA8, 0x8D, 0x2F, 0x3D, 0xCB, 0x9D, 0xAC, 0x7E}};
constexpr GUID kPackageIid = {0x3720DE07, 0xE8E4, 0x44A3, {0xAD, 0x32, 0xB3, 0x59, 0xE8, 0xAD, 0xBE, 0x55}};
constexpr GUID kPackageIid2 = {0xF92D8712, 0x2B27, 0x4D8A, {0xBF, 0x01, 0x11, 0xA6, 0xF8, 0xE3, 0xEB, 0x42}};
constexpr GUID kPackageIid3 = {0xE2A4734B, 0x2F4A, 0x456D, {0xAA, 0x8F, 0xD0, 0x65, 0xE0, 0x4F, 0xB2, 0x09}};
constexpr GUID kPackageIid4 = {0x0B9D556E, 0xAB70, 0x43F4, {0xBA, 0xA0, 0x99, 0x99, 0xAC, 0x4C, 0xB0, 0x40}};

HRESULT WINAPI game_save_query_interface(void* self, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!riid) return E_INVALIDARG;
    if (guid_eq(*riid, kIUnknown) || guid_eq(*riid, kGameSaveClsid) || guid_eq(*riid, kGameSaveIid2) ||
        guid_eq(*riid, kGameSaveIid3)) {
        *out = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}

HRESULT WINAPI package_query_interface(void* self, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!riid) return E_INVALIDARG;
    if (guid_eq(*riid, kIUnknown) || guid_eq(*riid, kPackageIid) || guid_eq(*riid, kPackageIid2) ||
        guid_eq(*riid, kPackageIid3) || guid_eq(*riid, kPackageIid4)) {
        *out = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}

#define BX_HR(fn, iface, slot, method) \
    HRESULT WINAPI fn(void*) { \
        BX_VTABLE_STUB_LOG(iface, static_cast<uint32_t>(slot), method); \
        return E_NOTIMPL; \
    }
#define BX_VOID(fn, iface, slot, method) \
    void WINAPI fn(void*) { BX_VTABLE_STUB_LOG(iface, static_cast<uint32_t>(slot), method); }
// Bool slots log and return false. The HRESULT bit pattern would look like true to a caller.
#define BX_BOOL(fn, iface, slot, method) \
    bool WINAPI fn(void*) { \
        BX_VTABLE_STUB_LOG(iface, static_cast<uint32_t>(slot), method); \
        return false; \
    }

BX_HR(gs_quota, "IXGameSaveImpl", 7, "XGameSaveGetRemainingQuota")
BX_HR(gs_quota_async, "IXGameSaveImpl", 8, "XGameSaveGetRemainingQuotaAsync")
BX_HR(gs_quota_result, "IXGameSaveImpl", 9, "XGameSaveGetRemainingQuotaResult")
BX_HR(gs_delete, "IXGameSaveImpl", 10, "XGameSaveDeleteContainer")
BX_HR(gs_delete_async, "IXGameSaveImpl", 11, "XGameSaveDeleteContainerAsync")
BX_HR(gs_delete_result, "IXGameSaveImpl", 12, "XGameSaveDeleteContainerResult")
BX_HR(gs_blob_delete, "IXGameSaveImpl", 26, "XGameSaveSubmitBlobDelete")
BX_HR(gs_files_folder_async, "IXGameSaveImpl2", 30, "XGameSaveFilesGetFolderWithUiAsync")
BX_HR(gs_files_folder_result, "IXGameSaveImpl2", 31, "XGameSaveFilesGetFolderWithUiResult")
BX_HR(gs_files_quota, "IXGameSaveImpl2", 32, "XGameSaveFilesGetRemainingQuota")

BX_HR(pk_locale, "IXPackageImpl", 11, "XPackageGetUserLocale")
BX_HR(pk_find_chunk, "IXPackageImpl", 12, "XPackageFindChunkAvailability")
BX_HR(pk_enum_chunk, "IXPackageImpl", 13, "XPackageEnumerateChunkAvailability")
BX_HR(pk_change_order, "IXPackageImpl", 14, "XPackageChangeChunkInstallOrder")
BX_HR(pk_install, "IXPackageImpl", 15, "XPackageInstallChunks")
BX_HR(pk_install_async, "IXPackageImpl", 16, "XPackageInstallChunksAsync")
BX_HR(pk_install_result, "IXPackageImpl", 17, "XPackageInstallChunksResult")
BX_HR(pk_estimate, "IXPackageImpl", 18, "XPackageEstimateDownloadSize")
BX_HR(pk_uninstall_chunks, "IXPackageImpl", 19, "XPackageUninstallChunks")
BX_HR(pk_unknown_20, "IXPackageImpl", 20, "unknown")
BX_HR(pk_unknown_21, "IXPackageImpl", 21, "unknown")
BX_BOOL(pk_unreg_installed, "IXPackageImpl", 22, "XPackageUnregisterPackageInstalled")
BX_HR(pk_unknown_27, "IXPackageImpl", 27, "unknown")
BX_HR(pk_reg_installed, "IXPackageImpl", 29, "XPackageRegisterPackageInstalled")
BX_HR(pk_write_stats, "IXPackageImpl", 30, "XPackageGetWriteStats")
BX_HR(pk_unknown_31, "IXPackageImpl", 31, "unknown")
BX_HR(pk_uninstall_uwp, "IXPackageImpl", 32, "XPackageUninstallUWPInstance")
BX_HR(pk_enum_features, "IXPackageImpl", 33, "XPackageEnumerateFeatures")
BX_HR(pk_uninstall, "IXPackageImpl", 34, "XPackageUninstallPackage")
BX_HR(pk_reg_installed_2, "IXPackageImpl2", 36, "XPackageRegisterPackageInstalled")
BX_HR(pk_reg_installed_3, "IXPackageImpl3", 40, "XPackageRegisterPackageInstalled")
#undef BX_HR
#undef BX_VOID
#undef BX_BOOL

const std::array<const void*, 33> kGameSaveVtbl = [] {
    auto v = make_default_vtbl<33>();
    v[0] = reinterpret_cast<const void*>(&game_save_query_interface);
    v[3] = reinterpret_cast<const void*>(&initialize_provider);
    v[4] = reinterpret_cast<const void*>(&initialize_provider_async);
    v[5] = reinterpret_cast<const void*>(&initialize_provider_result);
    v[6] = reinterpret_cast<const void*>(&close_provider);
    v[7] = reinterpret_cast<const void*>(&gs_quota);
    v[8] = reinterpret_cast<const void*>(&gs_quota_async);
    v[9] = reinterpret_cast<const void*>(&gs_quota_result);
    v[10] = reinterpret_cast<const void*>(&gs_delete);
    v[11] = reinterpret_cast<const void*>(&gs_delete_async);
    v[12] = reinterpret_cast<const void*>(&gs_delete_result);
    v[13] = reinterpret_cast<const void*>(&get_container_info);
    v[14] = reinterpret_cast<const void*>(&enumerate_container_info);
    v[15] = reinterpret_cast<const void*>(&enumerate_container_info_by_name);
    v[16] = reinterpret_cast<const void*>(&create_container);
    v[17] = reinterpret_cast<const void*>(&close_container);
    v[18] = reinterpret_cast<const void*>(&enumerate_blob_info);
    v[19] = reinterpret_cast<const void*>(&enumerate_blob_info_by_name);
    v[20] = reinterpret_cast<const void*>(&read_blob_data);
    v[21] = reinterpret_cast<const void*>(&read_blob_data_async);
    v[22] = reinterpret_cast<const void*>(&read_blob_data_result);
    v[23] = reinterpret_cast<const void*>(&create_update);
    v[24] = reinterpret_cast<const void*>(&close_update);
    v[25] = reinterpret_cast<const void*>(&submit_blob_write);
    v[26] = reinterpret_cast<const void*>(&gs_blob_delete);
    v[27] = reinterpret_cast<const void*>(&submit_update);
    v[28] = reinterpret_cast<const void*>(&submit_update_async);
    v[29] = reinterpret_cast<const void*>(&submit_update_result);
    v[30] = reinterpret_cast<const void*>(&gs_files_folder_async);
    v[31] = reinterpret_cast<const void*>(&gs_files_folder_result);
    v[32] = reinterpret_cast<const void*>(&gs_files_quota);
    return v;
}();
ComSingleton kGameSaveObj{kGameSaveVtbl.data(), &kGameSaveClsid, "IXGameSaveImpl"};

const std::array<const void*, 42> kPackageVtbl = [] {
    auto v = make_default_vtbl<42>();
    v[0] = reinterpret_cast<const void*>(&package_query_interface);
    v[3] = reinterpret_cast<const void*>(&get_current_process_package_identifier);
    v[4] = reinterpret_cast<const void*>(&is_packaged_process);
    v[5] = reinterpret_cast<const void*>(&create_installation_monitor);
    v[6] = reinterpret_cast<const void*>(&close_installation_monitor);
    v[7] = reinterpret_cast<const void*>(&get_installation_progress);
    v[8] = reinterpret_cast<const void*>(&update_installation_monitor);
    v[9] = reinterpret_cast<const void*>(&register_installation_progress);
    v[10] = reinterpret_cast<const void*>(&unregister_installation_progress);
    v[11] = reinterpret_cast<const void*>(&pk_locale);
    v[12] = reinterpret_cast<const void*>(&pk_find_chunk);
    v[13] = reinterpret_cast<const void*>(&pk_enum_chunk);
    v[14] = reinterpret_cast<const void*>(&pk_change_order);
    v[15] = reinterpret_cast<const void*>(&pk_install);
    v[16] = reinterpret_cast<const void*>(&pk_install_async);
    v[17] = reinterpret_cast<const void*>(&pk_install_result);
    v[18] = reinterpret_cast<const void*>(&pk_estimate);
    v[19] = reinterpret_cast<const void*>(&pk_uninstall_chunks);
    v[20] = reinterpret_cast<const void*>(&pk_unknown_20);
    v[21] = reinterpret_cast<const void*>(&pk_unknown_21);
    v[22] = reinterpret_cast<const void*>(&pk_unreg_installed);
    v[23] = reinterpret_cast<const void*>(&mount);
    v[24] = reinterpret_cast<const void*>(&get_mount_path_size);
    v[25] = reinterpret_cast<const void*>(&get_mount_path);
    v[26] = reinterpret_cast<const void*>(&close_mount_handle);
    v[27] = reinterpret_cast<const void*>(&pk_unknown_27);
    v[28] = reinterpret_cast<const void*>(&enumerate_packages);
    v[29] = reinterpret_cast<const void*>(&pk_reg_installed);
    v[30] = reinterpret_cast<const void*>(&pk_write_stats);
    v[31] = reinterpret_cast<const void*>(&pk_unknown_31);
    v[32] = reinterpret_cast<const void*>(&pk_uninstall_uwp);
    v[33] = reinterpret_cast<const void*>(&pk_enum_features);
    v[34] = reinterpret_cast<const void*>(&pk_uninstall);
    v[35] = reinterpret_cast<const void*>(&enumerate_packages);
    v[36] = reinterpret_cast<const void*>(&pk_reg_installed_2);
    v[37] = reinterpret_cast<const void*>(&mount_with_ui_async);
    v[38] = reinterpret_cast<const void*>(&mount_with_ui_result);
    v[39] = reinterpret_cast<const void*>(&enumerate_packages);
    v[40] = reinterpret_cast<const void*>(&pk_reg_installed_3);
    v[41] = reinterpret_cast<const void*>(&get_package_kind);
    return v;
}();
ComSingleton kPackageObj{kPackageVtbl.data(), &kPackageIid4, "IXPackageImpl"};

// --- Accessibility, launcher, app capture and game events (#775) ---
// The class and interface ids, and which slot serves which function, are from the authorized
// console runtime library (each public function there asks QueryApiImpl for one key and calls
// one slot). The function contracts are the public XAccessibility.h, XSpeechSynthesizer.h,
// XLauncher.h, XDisplay.h, XAppCapture.h and XGameEvent.h ones. Answers are offline ones.

constexpr GUID kAccessibilityClsid = {0x3E241977, 0x6237, 0x41E9, {0x85, 0x59, 0x10, 0x2C, 0x2D, 0x99, 0x83, 0xF1}};
constexpr GUID kAccessibilityIid = {0xD722B373, 0x8C4D, 0x4692, {0x9E, 0x51, 0xD6, 0xAD, 0x9B, 0x37, 0xAA, 0x7D}};
constexpr GUID kLauncherGuid = {0x1B339674, 0x328D, 0x4283, {0xA2, 0x00, 0x31, 0x71, 0xF1, 0x8D, 0x36, 0x39}};
constexpr GUID kAppCaptureClsid = {0xA4F1AEE2, 0x4BF1, 0x4485, {0xB0, 0x08, 0xA7, 0xC2, 0x6D, 0x52, 0xAC, 0x27}};
constexpr GUID kAppCaptureIid = {0x22E672D7, 0xB4E3, 0x406C, {0xBD, 0x50, 0x8F, 0x0D, 0x25, 0x23, 0x6F, 0x9E}};
constexpr GUID kGameEventGuid = {0xBBFBDCC7, 0xBFE7, 0x409B, {0xA5, 0xCA, 0xED, 0xF0, 0x54, 0x96, 0x0B, 0x4D}};

// Public XClosedCaptionProperties: three XColor (uint32_t), two uint32_t enums, a float, a bool.
struct XClosedCaptionPropertiesLayout {
    uint32_t backgroundColor;
    uint32_t fontColor;
    uint32_t windowColor;
    uint32_t fontEdgeAttribute;
    uint32_t fontStyle;
    float fontScale;
    bool enabled;
};
static_assert(sizeof(XClosedCaptionPropertiesLayout) == 28, "XClosedCaptionProperties is 28 bytes");

std::atomic<bool> closed_captions_enabled{false};
std::atomic<uint32_t> next_hypothesis_id{1};

// XClosedCaptionGetProperties succeeds only while closed captions are enabled, which the
// title flags with XClosedCaptionSetEnabled. There are no system caption settings here, so
// the properties are the defaults: Default font style and edges, scale 1, colours zero.
HRESULT WINAPI acc_cc_get_properties(void*, XClosedCaptionPropertiesLayout* properties) {
    if (!properties) return E_INVALIDARG;
    std::memset(properties, 0, sizeof(*properties));
    if (!closed_captions_enabled.load()) {
        BX_LOG_ONCE("XClosedCaptionGetProperties", "closed captions not enabled");
        return E_FAIL;
    }
    properties->fontScale = 1.0f;
    properties->enabled = true;
    return S_OK;
}
HRESULT WINAPI acc_cc_set_enabled(void*, bool enabled) {
    closed_captions_enabled.store(enabled);
    bx_log_emit(BX_LOG_INFO, "xgameruntime", "XClosedCaptionSetEnabled", enabled ? "enabled=1" : "enabled=0");
    return S_OK;
}
HRESULT WINAPI acc_high_contrast_get_mode(void*, uint32_t* mode) {
    if (!mode) return E_INVALIDARG;
    *mode = 0;   // XHighContrastMode::Off
    BX_LOG_ONCE("XHighContrastGetMode", "mode=off");
    return S_OK;
}
// Speech-to-text output goes to a system overlay; there is none here, so the text is
// accepted and dropped.
HRESULT WINAPI acc_stt_set_position_hint(void*, uint32_t position) {
    if (position > 7) return E_INVALIDARG;   // XSpeechToTextPositionHint: 0..7
    return S_OK;
}
HRESULT WINAPI acc_stt_send_string(void*, const char* speaker, const char* content, uint32_t) {
    if (!speaker || !content) return E_INVALIDARG;
    BX_LOG_ONCE("XSpeechToTextSendString", "accepted, no overlay");
    return S_OK;
}
HRESULT WINAPI acc_stt_begin(void*, const char* speaker, const char* content, uint32_t, uint32_t* id) {
    if (!speaker || !content || !id) return E_INVALIDARG;
    *id = next_hypothesis_id.fetch_add(1);
    return S_OK;
}
HRESULT WINAPI acc_stt_update(void*, uint32_t, const char* content) {
    return content ? S_OK : E_INVALIDARG;
}
HRESULT WINAPI acc_stt_finalize(void*, uint32_t, const char* content) {
    return content ? S_OK : E_INVALIDARG;
}
HRESULT WINAPI acc_stt_cancel(void*, uint32_t) {
    return S_OK;
}

// Speech synthesis: a synthesizer can be created, but no voice is installed, so the voice
// enumeration calls nothing and no stream can be produced.
using InstalledVoicesCallback = bool (CALLBACK*)(const void*, void*);
HRESULT WINAPI ss_enumerate_voices(void*, void*, InstalledVoicesCallback callback) {
    if (!callback) return E_INVALIDARG;
    BX_LOG_ONCE("XSpeechSynthesizerEnumerateInstalledVoices", "voices=0");
    return S_OK;
}
HRESULT WINAPI ss_create(void*, void** out) {
    if (!out) return E_INVALIDARG;
    *out = open_offline_handle(kSpeechSynthesizerKind);
    if (!*out) return E_OUTOFMEMORY;
    BX_LOG_ONCE("XSpeechSynthesizerCreate", "offline synthesizer, no voices");
    return S_OK;
}
HRESULT WINAPI ss_close(void*, void* synthesizer) {
    if (!synthesizer) return S_OK;   // _In_opt_
    return close_offline_handle(synthesizer, kSpeechSynthesizerKind) ? S_OK : E_INVALIDARG;
}
HRESULT WINAPI ss_set_default_voice(void*, void* synthesizer) {
    return is_offline_handle(synthesizer, kSpeechSynthesizerKind) ? S_OK : E_INVALIDARG;
}
HRESULT WINAPI ss_set_custom_voice(void*, void* synthesizer, const char* voice_id) {
    if (!is_offline_handle(synthesizer, kSpeechSynthesizerKind) || !voice_id) return E_INVALIDARG;
    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);   // no installed voice has this id
}
HRESULT create_stream(void* synthesizer, const char* text, void** stream, const char* event) {
    if (stream) *stream = nullptr;
    if (!is_offline_handle(synthesizer, kSpeechSynthesizerKind) || !text || !stream) return E_INVALIDARG;
    BX_LOG_ONCE(event, "refused: no voice installed");
    return kOfflineNotSupported;
}
HRESULT WINAPI ss_stream_from_text(void*, void* synthesizer, const char* text, void** stream) {
    return create_stream(synthesizer, text, stream, "XSpeechSynthesizerCreateStreamFromText");
}
HRESULT WINAPI ss_stream_from_ssml(void*, void* synthesizer, const char* ssml, void** stream) {
    return create_stream(synthesizer, ssml, stream, "XSpeechSynthesizerCreateStreamFromSsml");
}
// No stream is ever handed out, so every stream handle is invalid.
HRESULT WINAPI ss_close_stream(void*, void*) {
    return E_INVALIDARG;
}
HRESULT WINAPI ss_stream_size(void*, void*, size_t* size) {
    if (size) *size = 0;
    return E_INVALIDARG;
}
HRESULT WINAPI ss_stream_data(void*, void*, size_t, void*, size_t* used) {
    if (used) *used = 0;
    return E_INVALIDARG;
}

const std::array<const void*, 24> kAccessibilityVtbl = [] {
    auto v = make_default_vtbl<24>();
    v[3] = reinterpret_cast<const void*>(&acc_cc_get_properties);
    v[4] = reinterpret_cast<const void*>(&acc_cc_set_enabled);
    v[5] = reinterpret_cast<const void*>(&acc_high_contrast_get_mode);
    v[6] = reinterpret_cast<const void*>(&acc_stt_set_position_hint);
    v[7] = reinterpret_cast<const void*>(&acc_stt_send_string);
    v[8] = reinterpret_cast<const void*>(&ss_enumerate_voices);
    v[9] = reinterpret_cast<const void*>(&ss_create);
    v[10] = reinterpret_cast<const void*>(&ss_close);
    v[11] = reinterpret_cast<const void*>(&ss_set_default_voice);
    v[12] = reinterpret_cast<const void*>(&ss_set_custom_voice);
    v[13] = reinterpret_cast<const void*>(&ss_stream_from_text);
    v[14] = reinterpret_cast<const void*>(&ss_close_stream);
    v[15] = reinterpret_cast<const void*>(&ss_stream_size);
    v[16] = reinterpret_cast<const void*>(&ss_stream_data);
    v[17] = reinterpret_cast<const void*>(&acc_stt_begin);
    v[18] = reinterpret_cast<const void*>(&acc_stt_update);
    v[19] = reinterpret_cast<const void*>(&acc_stt_finalize);
    v[20] = reinterpret_cast<const void*>(&acc_stt_cancel);
    v[21] = reinterpret_cast<const void*>(&ss_stream_from_ssml);
    return v;
}();
ComSingleton kAccessibilityObj{kAccessibilityVtbl.data(), &kAccessibilityIid, "IXAccessibility"};

// --- XLaunchUri, XDisplayAcquireTimeoutDeferral, XDisplayCloseTimeoutDeferralHandle ---

// There is no shell to hand a URI to, so no app can be found for it.
HRESULT WINAPI launcher_launch_uri(void*, void*, const char* uri) {
    if (!uri) return E_INVALIDARG;
    char detail[192];
    std::snprintf(detail, sizeof(detail), "refused offline uri=%.160s", uri);
    bx_log_emit(BX_LOG_INFO, "xgameruntime", "XLaunchUri", detail);
    return kNoPackageIdentifier;
}
// The host display never times out on the title's behalf, so a deferral is only a handle.
HRESULT WINAPI launcher_acquire_deferral(void*, void** handle) {
    if (!handle) return E_INVALIDARG;
    *handle = open_offline_handle(kTimeoutDeferralKind);
    return *handle ? S_OK : E_OUTOFMEMORY;
}
void WINAPI launcher_close_deferral(void*, void* handle) {
    if (handle) close_offline_handle(handle, kTimeoutDeferralKind);
}

const std::array<const void*, 8> kLauncherVtbl = [] {
    auto v = make_default_vtbl<8>();
    v[3] = reinterpret_cast<const void*>(&launcher_launch_uri);
    v[4] = reinterpret_cast<const void*>(&launcher_acquire_deferral);
    v[5] = reinterpret_cast<const void*>(&launcher_close_deferral);
    return v;
}();
ComSingleton kLauncherObj{kLauncherVtbl.data(), &kLauncherGuid, "IXLauncher"};

// --- XAppCapture ---
// Nothing records or captures the screen here: every call is refused and its outputs are
// cleared. Layouts follow the public XAppCapture.h structures.

struct XAppCaptureScreenshotFileLayout {
    char path[MAX_PATH];
    size_t fileSize;
    uint32_t width;
    uint32_t height;
};
struct XAppCaptureDiagnosticScreenshotResultLayout {
    size_t fileCount;
    XAppCaptureScreenshotFileLayout files[10];   // APPCAPTURE_MAX_CAPTURE_FILES
};
struct XAppCaptureRecordClipResultLayout {
    char path[MAX_PATH];
    size_t fileSize;
    int64_t startTime;
    uint32_t durationInMs;
    uint32_t width;
    uint32_t height;
    uint8_t encoding;
    uint32_t startTimePreciseOffsetHns;
};
struct XAppCaptureVideoCaptureSettingsLayout {
    uint32_t width;
    uint32_t height;
    uint64_t maxRecordTimespanDurationInMs;
    uint8_t encoding;
    uint8_t colorFormat;
    bool isCaptureByGamesAllowed;
};
struct XAppCaptureLocalResultLayout {
    void* clipHandle;
    size_t fileSizeInBytes;
    SYSTEMTIME clipStartTimestamp;
    uint64_t durationInMilliseconds;
    uint32_t width;
    uint32_t height;
    uint8_t encoding;
    uint8_t colorFormat;
};
struct XAppCaptureUserRecordingResultLayout {
    size_t fileSizeInBytes;
    SYSTEMTIME clipStartTimestamp;
    uint64_t durationInMilliseconds;
    uint32_t width;
    uint32_t height;
    uint8_t encoding;
    uint8_t colorFormat;
};
struct XAppCaptureTakeScreenshotResultLayout {
    char localId[250];   // APPCAPTURE_MAX_LOCALID_LENGTH
    uint16_t availableScreenshotFormats;
};

HRESULT refuse_capture(const char* event) {
    BX_LOG_ONCE(event, "refused: app capture not available offline");
    return kOfflineNotSupported;
}
template <typename T>
void clear_out(T* out) {
    if (out) std::memset(out, 0, sizeof(*out));
}

HRESULT WINAPI cap_diag_screenshot(void*, bool, uint16_t, const char*,
                                   XAppCaptureDiagnosticScreenshotResultLayout* result) {
    clear_out(result);
    return refuse_capture("XAppCaptureTakeDiagnosticScreenshot");
}
HRESULT WINAPI cap_diag_clip(void*, int64_t, uint32_t, const char*, XAppCaptureRecordClipResultLayout* result) {
    clear_out(result);
    return refuse_capture("XAppCaptureRecordDiagnosticClip");
}
HRESULT WINAPI cap_screenshot(void*, void*, XAppCaptureTakeScreenshotResultLayout* result) {
    clear_out(result);
    return refuse_capture("XAppCaptureTakeScreenshot");
}
HRESULT WINAPI cap_open_screenshot(void*, const char*, uint16_t, void** handle, uint64_t* total) {
    if (handle) *handle = nullptr;
    if (total) *total = 0;
    return refuse_capture("XAppCaptureOpenScreenshotStream");
}
HRESULT WINAPI cap_read_screenshot(void*, void*, uint64_t, uint32_t, uint8_t*, uint32_t* written) {
    if (written) *written = 0;
    return refuse_capture("XAppCaptureReadScreenshotStream");
}
HRESULT WINAPI cap_close_screenshot(void*, void*) {
    return refuse_capture("XAppCaptureCloseScreenshotStream");
}
HRESULT WINAPI cap_enable_record(void*) {
    return refuse_capture("XAppCaptureEnableRecord");
}
HRESULT WINAPI cap_disable_record(void*) {
    return refuse_capture("XAppCaptureDisableRecord");
}
HRESULT WINAPI cap_video_settings(void*, XAppCaptureVideoCaptureSettingsLayout* settings) {
    clear_out(settings);
    return refuse_capture("XAppCaptureGetVideoCaptureSettings");
}
HRESULT WINAPI cap_record_timespan(void*, const SYSTEMTIME*, uint64_t, XAppCaptureLocalResultLayout* result) {
    clear_out(result);
    return refuse_capture("XAppCaptureRecordTimespan");
}
HRESULT WINAPI cap_read_local(void*, void*, size_t, uint32_t, uint8_t*, uint32_t* written) {
    if (written) *written = 0;
    return refuse_capture("XAppCaptureReadLocalStream");
}
HRESULT WINAPI cap_close_local(void*, void*) {
    return refuse_capture("XAppCaptureCloseLocalStream");
}
HRESULT WINAPI cap_start_user_record(void*, void*, uint32_t length, char* local_id) {
    if (local_id && length) local_id[0] = '\0';
    return refuse_capture("XAppCaptureStartUserRecord");
}
HRESULT WINAPI cap_stop_user_record(void*, const char*, XAppCaptureUserRecordingResultLayout* result) {
    clear_out(result);
    return refuse_capture("XAppCaptureStopUserRecord");
}
HRESULT WINAPI cap_cancel_user_record(void*, const char*) {
    return refuse_capture("XAppCaptureCancelUserRecord");
}

const std::array<const void*, 24> kAppCaptureVtbl = [] {
    auto v = make_default_vtbl<24>();
    v[3] = reinterpret_cast<const void*>(&cap_diag_screenshot);
    v[4] = reinterpret_cast<const void*>(&cap_diag_clip);
    v[5] = reinterpret_cast<const void*>(&cap_screenshot);
    v[6] = reinterpret_cast<const void*>(&cap_open_screenshot);
    v[7] = reinterpret_cast<const void*>(&cap_read_screenshot);
    v[8] = reinterpret_cast<const void*>(&cap_close_screenshot);
    v[9] = reinterpret_cast<const void*>(&cap_enable_record);
    v[10] = reinterpret_cast<const void*>(&cap_disable_record);
    v[11] = reinterpret_cast<const void*>(&cap_video_settings);
    v[12] = reinterpret_cast<const void*>(&cap_record_timespan);
    v[13] = reinterpret_cast<const void*>(&cap_read_local);
    v[14] = reinterpret_cast<const void*>(&cap_close_local);
    v[15] = reinterpret_cast<const void*>(&cap_start_user_record);
    v[16] = reinterpret_cast<const void*>(&cap_stop_user_record);
    v[17] = reinterpret_cast<const void*>(&cap_cancel_user_record);
    return v;
}();
ComSingleton kAppCaptureObj{kAppCaptureVtbl.data(), &kAppCaptureIid, "IXAppCapture"};

// --- XAppBroadcast* and XAppCaptureMetadata* (#775) ---
// A fifth key, separate from the XAppCapture one above; the slot order is from the authorized
// console runtime library. Contracts: the public XAppCapture.h header and its pages.
// Nothing broadcasts here: the status says a broadcast cannot start because the system has it
// disabled, the broadcast UI is refused, and the change notification never fires. Metadata is
// accepted and dropped: the pages say the platform keeps accepting events and states even with
// its storage full, and there is no capture for it to annotate. Nothing is stored, so the
// remaining storage never shrinks and the purge notification never fires.

constexpr GUID kAppCaptureMetadataGuid = {0x186D5592, 0xA72D, 0x45FB, {0x95, 0x60, 0x11, 0xAE, 0xD0, 0xE6, 0x64, 0x7A}};
// BetterXen's figure for the metadata storage left; it never decreases.
constexpr uint64_t kMetadataStorageBytes = 1024u * 1024u;

// Public XAppBroadcastStatus: nine bools.
struct XAppBroadcastStatusLayout {
    bool canStartBroadcast;
    bool isAnyAppBroadcasting;
    bool isCaptureResourceUnavailable;
    bool isGameStreamInProgress;
    bool isGpuConstrained;
    bool isAppInactive;
    bool isBlockedForApp;
    bool isDisabledByUser;
    bool isDisabledBySystem;
};
static_assert(sizeof(XAppBroadcastStatusLayout) == 9);

TokenSet broadcast_tokens;
TokenSet metadata_purged_tokens;

bool WINAPI broadcast_is_broadcasting(void*) {
    return false;
}
HRESULT WINAPI broadcast_show_ui(void*, void*) {
    BX_LOG_ONCE("XAppBroadcastShowUI", "refused: broadcasting not available offline");
    return kOfflineNotSupported;
}
HRESULT WINAPI broadcast_get_status(void*, void*, XAppBroadcastStatusLayout* status) {
    if (!status) return E_INVALIDARG;
    std::memset(status, 0, sizeof(*status));
    status->isDisabledBySystem = true;
    BX_LOG_ONCE("XAppBroadcastGetStatus", "canStartBroadcast=0 isDisabledBySystem=1");
    return S_OK;
}
HRESULT WINAPI broadcast_register_changed(void*, void*, void*, void* callback, uint64_t* token) {
    if (!callback) return E_INVALIDARG;
    return broadcast_tokens.add(token);
}
bool WINAPI broadcast_unregister_changed(void*, uint64_t token, bool) {
    return broadcast_tokens.remove(token);
}
HRESULT metadata_accept(const char* name, const char* event) {
    if (!name) return E_INVALIDARG;
    BX_LOG_ONCE(event, "accepted, dropped offline");
    return S_OK;
}
HRESULT WINAPI metadata_add_string(void*, const char* name, const char* value, uint8_t) {
    if (!value) return E_INVALIDARG;
    return metadata_accept(name, "XAppCaptureMetadataAddStringEvent");
}
HRESULT WINAPI metadata_add_int32(void*, const char* name, int32_t, uint8_t) {
    return metadata_accept(name, "XAppCaptureMetadataAddInt32Event");
}
HRESULT WINAPI metadata_add_double(void*, const char* name, double, uint8_t) {
    return metadata_accept(name, "XAppCaptureMetadataAddDoubleEvent");
}
HRESULT WINAPI metadata_start_string(void*, const char* name, const char* value, uint8_t) {
    if (!value) return E_INVALIDARG;
    return metadata_accept(name, "XAppCaptureMetadataStartStringState");
}
HRESULT WINAPI metadata_start_int32(void*, const char* name, int32_t, uint8_t) {
    return metadata_accept(name, "XAppCaptureMetadataStartInt32State");
}
HRESULT WINAPI metadata_start_double(void*, const char* name, double, uint8_t) {
    return metadata_accept(name, "XAppCaptureMetadataStartDoubleState");
}
HRESULT WINAPI metadata_stop_state(void*, const char* name) {
    return metadata_accept(name, "XAppCaptureMetadataStopState");
}
HRESULT WINAPI metadata_stop_all(void*) {
    return S_OK;
}
HRESULT WINAPI metadata_remaining_storage(void*, uint64_t* value) {
    if (!value) return E_INVALIDARG;
    *value = kMetadataStorageBytes;
    return S_OK;
}
HRESULT WINAPI metadata_register_purged(void*, void*, void*, void* callback, uint64_t* token) {
    if (!callback) return E_INVALIDARG;
    return metadata_purged_tokens.add(token);
}
bool WINAPI metadata_unregister_purged(void*, uint64_t token, bool) {
    return metadata_purged_tokens.remove(token);
}

const std::array<const void*, 24> kAppCaptureMetadataVtbl = [] {
    auto v = make_default_vtbl<24>();
    v[3] = reinterpret_cast<const void*>(&broadcast_is_broadcasting);
    v[4] = reinterpret_cast<const void*>(&broadcast_show_ui);
    v[5] = reinterpret_cast<const void*>(&broadcast_get_status);
    v[6] = reinterpret_cast<const void*>(&broadcast_register_changed);
    v[7] = reinterpret_cast<const void*>(&broadcast_unregister_changed);
    v[8] = reinterpret_cast<const void*>(&metadata_add_string);
    v[9] = reinterpret_cast<const void*>(&metadata_add_int32);
    v[10] = reinterpret_cast<const void*>(&metadata_add_double);
    v[11] = reinterpret_cast<const void*>(&metadata_start_string);
    v[12] = reinterpret_cast<const void*>(&metadata_start_int32);
    v[13] = reinterpret_cast<const void*>(&metadata_start_double);
    v[14] = reinterpret_cast<const void*>(&metadata_stop_state);
    v[15] = reinterpret_cast<const void*>(&metadata_stop_all);
    v[16] = reinterpret_cast<const void*>(&metadata_remaining_storage);
    v[17] = reinterpret_cast<const void*>(&metadata_register_purged);
    v[18] = reinterpret_cast<const void*>(&metadata_unregister_purged);
    return v;
}();
ComSingleton kAppCaptureMetadataObj{kAppCaptureMetadataVtbl.data(), &kAppCaptureMetadataGuid,
                                    "IXAppCaptureMetadata"};

// --- XGameEventWrite ---
// Events go to the title's service configuration online; offline they are accepted and
// dropped, as the service drops events whose names it does not know.
HRESULT WINAPI game_event_write(void*, void*, const char* scid, const char* session, const char* name,
                                const char*, const char*) {
    if (!scid || !session || !name) return E_INVALIDARG;
    BX_LOG_ONCE("XGameEventWrite", "accepted, dropped offline");
    return S_OK;
}

const std::array<const void*, 8> kGameEventVtbl = [] {
    auto v = make_default_vtbl<8>();
    v[3] = reinterpret_cast<const void*>(&game_event_write);
    return v;
}();
ComSingleton kGameEventObj{kGameEventVtbl.data(), &kGameEventGuid, "IXGameEvent"};

#undef BX_LOG_ONCE

struct PublicEntry {
    const GUID* clsid;
    const GUID* iid;
    ComSingleton* obj;
};

const PublicEntry kPublicEntries[] = {
    {&kCoreGuid, &kCoreGuid, &kCoreObj},
    {&kFeatureGuid, &kFeatureGuid, &kFeatureObj},
    {&kSystemClsid, &kSystemIid, &kSystemObj},
    {&kAnalyticsGuid, &kAnalyticsGuid, &kAnalyticsObj},
    {&kDisplayClsid, &kDisplayIid, &kDisplayObj},
    {&kErrorGuid, &kErrorGuid, &kErrorObj},
    {&kPlsClsid, &kPlsIid, &kPlsObj},
    {&kUserClsid, &kUserClsid, &kUserObj},
    {&kUserClsid, &kUserGamertagIid, &kUserGamertagObj},
    {&kStoreClsid, &kStoreIid, &kStoreObj},
    {&kStoreClsid, &kStoreDurablesIid, &kStoreDurablesObj},
    {&kGameUiClsid, &kGameUiIid, &kGameUiObj},
    {&kNetworkingClsid, &kNetworkingIid, &kNetworkingObj},
    {&kGameClsid, &kGameIid, &kGameObj},
    {&kGameSaveClsid, &kGameSaveClsid, &kGameSaveObj},
    {&kGameSaveClsid, &kGameSaveIid2, &kGameSaveObj},
    {&kGameSaveClsid, &kGameSaveIid3, &kGameSaveObj},
    {&kPackageClsid, &kPackageIid, &kPackageObj},
    {&kPackageClsid, &kPackageIid2, &kPackageObj},
    {&kPackageClsid, &kPackageIid3, &kPackageObj},
    {&kPackageClsid, &kPackageIid4, &kPackageObj},
    {&kAccessibilityClsid, &kAccessibilityIid, &kAccessibilityObj},
    {&kLauncherGuid, &kLauncherGuid, &kLauncherObj},
    {&kAppCaptureClsid, &kAppCaptureIid, &kAppCaptureObj},
    {&kGameEventGuid, &kGameEventGuid, &kGameEventObj},
    {&kAppCaptureMetadataGuid, &kAppCaptureMetadataGuid, &kAppCaptureMetadataObj},
};

} // namespace

bool query_public_gdk_interface(const GUID* clsid, const GUID* iid, void** out, bool* clsid_known) {
    *clsid_known = false;
    for (const auto& entry : kPublicEntries) {
        if (guid_eq(*clsid, *entry.clsid)) {
            *clsid_known = true;
            if (guid_eq(*iid, *entry.iid) || guid_eq(*iid, kIUnknown)) {
                *out = entry.obj;
                char detail[96];
                std::snprintf(detail, sizeof(detail), "dispatch public_com=%s", entry.obj->name);
                bx_log_emit(BX_LOG_INFO, "xgameruntime", "QueryApiImpl", detail);
                return true;
            }
        }
    }
    return false;
}

} // namespace bx::gdk

// Exports with the public GDK signatures (#775). The title reaches the same functions through
// QueryApiImpl; these serve callers that import them by name.
extern "C" {

HRESULT WINAPI XStoreQueryAssociatedProductsAsync(void* ctx, uint32_t kinds, uint32_t max_items, void* async) {
    return bx::gdk::store_assoc_async(nullptr, ctx, kinds, max_items, async);
}
HRESULT WINAPI XStoreQueryAssociatedProductsResult(void* async, void** query) {
    return bx::gdk::store_assoc_result(nullptr, async, query);
}
HRESULT WINAPI XStoreQueryEntitledProductsAsync(void* ctx, uint32_t kinds, uint32_t max_items, void* async) {
    return bx::gdk::store_entitled_async(nullptr, ctx, kinds, max_items, async);
}
HRESULT WINAPI XStoreQueryEntitledProductsResult(void* async, void** query) {
    return bx::gdk::store_entitled_result(nullptr, async, query);
}
HRESULT WINAPI XStoreAcquireLicenseForPackageAsync(void* ctx, const char* package, void* async) {
    return bx::gdk::store_pkg_lic_async(nullptr, ctx, package, async);
}
HRESULT WINAPI XStoreAcquireLicenseForPackageResult(void* async, void** license) {
    return bx::gdk::store_pkg_lic_result(nullptr, async, license);
}
HRESULT WINAPI XStoreAcquireLicenseForDurablesAsync(void* ctx, const char* store_id, void* async) {
    return bx::gdk::store_dur_lic_async(nullptr, ctx, store_id, async);
}
HRESULT WINAPI XStoreAcquireLicenseForDurablesResult(void* async, void** license) {
    return bx::gdk::store_dur_lic_result(nullptr, async, license);
}
HRESULT WINAPI XGameUiShowPlayerProfileCardAsync(void* async, void* user, uint64_t target) {
    return bx::gdk::gameui_profile_async(nullptr, async, user, target);
}
HRESULT WINAPI XGameUiShowTextEntryAsync(void* async, const char* title, const char* description,
                                         const char* default_text, uint32_t scope, uint32_t max_length) {
    return bx::gdk::gameui_text_async(nullptr, async, title, description, default_text, scope, max_length);
}
HRESULT WINAPI XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync(void* async) {
    return bx::gdk::net_udp_port_async(nullptr, async);
}
HRESULT WINAPI XNetworkingQuerySecurityInformationForUrlAsync(const char* url, void* async) {
    return bx::gdk::net_sec_info_async(nullptr, url, async);
}

} // extern "C"
