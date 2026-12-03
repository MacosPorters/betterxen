// Runtime slots the title calls that answered the generic E_NOTIMPL stub (#775 part 2).
//
// This fixture declares its own copies of the keys, slot numbers and structure layouts
// instead of including the shim's sources, so a mistake there fails here. Which key and which
// slot each public function uses was read from the authorized console runtime library, where
// every public function asks QueryApiImpl for one class and interface id and calls one slot.
// Signatures and layouts follow the public GDK headers (XAsyncProvider.h, XTaskQueue.h,
// XUser.h, XStore.h, XGameUI.h, XNetworking.h, XGame.h, XGameSave.h, XAppCapture.h).
// Expected behaviour is the documented one:
// - XAsyncBegin calls the provider with Begin; XAsyncSchedule leads to DoWork; a DoWork that
//   returns E_PENDING may schedule more work; XAsyncCancel calls the provider with Cancel and
//   the provider completes with E_ABORT; XAsyncGetResult needs the identity given to
//   XAsyncBegin (E_INVALIDARG otherwise), returns E_NOT_SUPPORTED for a call without payload,
//   and delivers the payload through GetResult; Cleanup ends every call.
// - XTaskQueueTerminate dispatches every pending callback of both ports, work port first,
//   with canceled = true, and then invokes the termination callback from the completion thread
//   (for a manual completion port: the thread that calls XTaskQueueDispatch); later
//   submissions fail with E_ABORT; with wait it returns after termination is complete.
// - XUserFindUserByLocalId returns HRESULT_FROM_WIN32(ERROR_NOT_FOUND) for an unknown local id;
//   a found user is a new handle that is closed on its own.
// - XStoreAcquireLicenseForPackageAsync returns E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER when the
//   package is not installed (no content package is installed offline); the first durable
//   license acquisition needs the store service, so it fails offline.
// - XNetworkingQueryPreferredLocalUdpMultiplayerPort defaults to 3074; the security
//   information holds only WinHTTP TLS protocol flags and thumbprintCount thumbprints;
//   registering for connectivity hint changes sends one initial notification.
// - XLaunchNewGame always ends the calling process and starts the named executable, whose
//   path is absolute or relative to the current directory.
// - XGameSaveEnumerateBlobInfo(ByName) reports the submitted blobs (with the prefix) and
//   their sizes, and stops when the callback returns false.
// - XAppCapture metadata keeps being accepted; XAppBroadcastIsAppBroadcasting is false when
//   no broadcast was started.
// Offline choices that no page names a code for (store service calls, the system UI, the
// broadcast UI) are BetterXen's and are checked only as "fails and clears its outputs".
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

#define CHECK(expr) do { \
    if (!(expr)) { std::fprintf(stderr, "FAIL: test_xgameruntime_slots line %d: %s\n", __LINE__, #expr); std::exit(1); } \
} while (false)

struct Async {   // XAsyncBlock
    void* queue;
    void* context;
    void (CALLBACK* callback)(Async*);
    unsigned char internal[4 * sizeof(void*)];
};

extern "C" {
HRESULT WINAPI XGameRuntimeInitialize();
void WINAPI XGameRuntimeUninitialize();
HRESULT WINAPI QueryApiImpl(const GUID*, const GUID*, void**);
HRESULT WINAPI XAsyncGetStatus(Async*, bool);
HRESULT WINAPI XAsyncGetResultSize(Async*, size_t*);
void WINAPI XAsyncCancel(Async*);
HRESULT WINAPI XUserAddAsync(uint32_t, Async*);
HRESULT WINAPI XUserAddResult(Async*, void**);
HRESULT WINAPI XUserGetId(void*, uint64_t*);
void WINAPI XUserCloseHandle(void*);
HRESULT WINAPI XStoreCreateContext(void*, void**);
void WINAPI XStoreCloseContextHandle(void*);
}

const GUID kIUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID kCore = {0x073B7DCB, 0x1FCF, 0x4030, {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28}};
const GUID kUser = {0x01ACD177, 0x91F9, 0x4763, {0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0}};
const GUID kStoreClsid = {0x0DD112AC, 0x7C24, 0x448C, {0xB9, 0x2B, 0x39, 0x60, 0xFB, 0x5B, 0xD3, 0x0C}};
const GUID kStoreIid = {0xB09D803C, 0x2414, 0x4A05, {0x82, 0xC6, 0x66, 0xDF, 0xDC, 0x9E, 0x9A, 0x44}};
const GUID kStoreDurablesIid = {0x2D42FEA5, 0xE71D, 0x4B76, {0x97, 0xCD, 0xC5, 0x0A, 0xFB, 0xB3, 0xAE, 0x5D}};
const GUID kGameUiClsid = {0xDFCD4649, 0x4FF8, 0x4043, {0xBA, 0x07, 0x35, 0xD6, 0x07, 0xDF, 0x98, 0xB0}};
const GUID kGameUiIid = {0xEAF669DF, 0x5542, 0x4590, {0x99, 0xA3, 0x8D, 0xC0, 0x61, 0xF8, 0x37, 0xCC}};
const GUID kNetClsid = {0x37E56907, 0x2F10, 0x41E8, {0xB7, 0x2F, 0x36, 0xED, 0xB1, 0x85, 0x33, 0x1A}};
const GUID kNetIid = {0xBF2346B2, 0x39AF, 0x4658, {0xB5, 0xEA, 0x44, 0x71, 0x3C, 0x7E, 0x83, 0xB3}};
const GUID kGameClsid = {0x973A344E, 0x24BF, 0x4D0F, {0x84, 0x57, 0x56, 0xC5, 0x34, 0x89, 0x2B, 0x29}};
const GUID kGameIid = {0x2549F142, 0x6419, 0x4A06, {0x97, 0xB5, 0x93, 0x1A, 0xAB, 0x7C, 0x2F, 0x34}};
const GUID kGameSaveClsid = {0x704C3F58, 0xE629, 0x4CC2, {0xB1, 0x97, 0x30, 0x51, 0x1B, 0x99, 0x6F, 0xE2}};
const GUID kGameSaveIid = {0x1BFFF3AF, 0xF14A, 0x40A3, {0x8E, 0x35, 0x9A, 0xDA, 0x90, 0x65, 0x93, 0xF9}};
const GUID kAppCaptureMetadata = {0x186D5592, 0xA72D, 0x45FB, {0x95, 0x60, 0x11, 0xAE, 0xD0, 0xE6, 0x64, 0x7A}};

constexpr HRESULT kNotSupported = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);          // XAsyncGetResult page
constexpr HRESULT kNoPackageIdentifier = static_cast<HRESULT>(0x89245208L);          // XGameErr.h
constexpr uint32_t kTlsFlags = 0x00000080u | 0x00000200u | 0x00000800u | 0x00002000u;  // WinHTTP TLS 1.0-1.3

template <typename F>
F slot(void* api, size_t index) {
    return reinterpret_cast<F>((*static_cast<void***>(api))[index]);
}

void* query(const GUID& clsid, const GUID& iid) {
    void* api = nullptr;
    CHECK(QueryApiImpl(&clsid, &iid, &api) == S_OK && api);
    return api;
}

// --- XAsyncProvider ---

struct ProviderData {   // XAsyncProviderData
    Async* async;
    size_t bufferSize;
    void* buffer;
    void* context;
};
enum : uint32_t { kOpBegin, kOpDoWork, kOpGetResult, kOpCancel, kOpCleanup };   // XAsyncOp
using ProviderFn = HRESULT (CALLBACK*)(uint32_t, const ProviderData*);

void* g_core = nullptr;
using BeginFn = HRESULT(WINAPI*)(void*, Async*, void*, const void*, const char*, ProviderFn);
using ScheduleFn = HRESULT(WINAPI*)(void*, Async*, uint32_t);
using CompleteFn = void(WINAPI*)(void*, Async*, HRESULT, size_t);
using GetResultFn = HRESULT(WINAPI*)(void*, Async*, const void*, size_t, void*, size_t*);

struct Call {
    uint32_t payload_size = 0;     // what DoWork completes with
    bool schedule_in_begin = true;
    bool pend_once = false;        // first DoWork reschedules and returns E_PENDING
    std::atomic<int> ops[5] = {};
    std::atomic<int> completions{0};
};

HRESULT CALLBACK provider(uint32_t op, const ProviderData* data) {
    auto* call = static_cast<Call*>(data->context);
    CHECK(op <= kOpCleanup);
    const int seen = ++call->ops[op];
    switch (op) {
        case kOpBegin:
            return call->schedule_in_begin ? slot<ScheduleFn>(g_core, 9)(g_core, data->async, 0) : S_OK;
        case kOpDoWork:
            if (call->pend_once && seen == 1) {
                CHECK(slot<ScheduleFn>(g_core, 9)(g_core, data->async, 20) == S_OK);
                return E_PENDING;
            }
            slot<CompleteFn>(g_core, 10)(g_core, data->async, S_OK, call->payload_size);
            return S_OK;
        case kOpGetResult:
            CHECK(data->buffer && data->bufferSize >= call->payload_size);
            std::memset(data->buffer, 0x5A, call->payload_size);
            return S_OK;
        case kOpCancel:
            slot<CompleteFn>(g_core, 10)(g_core, data->async, E_ABORT, 0);
            return S_OK;
        default:
            return S_OK;
    }
}

void CALLBACK count_completion(Async* async) {
    ++static_cast<Call*>(async->context)->completions;
}

const int g_identity = 0;

void async_provider() {
    auto begin = slot<BeginFn>(g_core, 7);
    auto get_result = slot<GetResultFn>(g_core, 11);

    // A call with a payload, whose first DoWork asks for more time.
    {
        Call call;
        call.payload_size = 4;
        call.pend_once = true;
        Async async{nullptr, &call, &count_completion, {}};
        CHECK(begin(g_core, &async, &call, &g_identity, "payload", &provider) == S_OK);
        CHECK(XAsyncGetStatus(&async, true) == S_OK);
        CHECK(call.ops[kOpBegin] == 1 && call.ops[kOpDoWork] == 2 && call.completions == 1);
        size_t size = 0;
        CHECK(XAsyncGetResultSize(&async, &size) == S_OK && size == 4);
        uint8_t buffer[8] = {};
        size_t used = 77;
        CHECK(get_result(g_core, &async, nullptr, sizeof(buffer), buffer, &used) == E_INVALIDARG);
        CHECK(FAILED(get_result(g_core, &async, &g_identity, 2, buffer, &used)));
        CHECK(call.ops[kOpGetResult] == 0 && call.ops[kOpCleanup] == 0);
        CHECK(get_result(g_core, &async, &g_identity, sizeof(buffer), buffer, &used) == S_OK && used == 4);
        CHECK(buffer[0] == 0x5A && buffer[3] == 0x5A && buffer[4] == 0);
        CHECK(call.ops[kOpGetResult] == 1 && call.ops[kOpCleanup] == 1);
        // The block is no longer associated with the call.
        CHECK(FAILED(get_result(g_core, &async, &g_identity, sizeof(buffer), buffer, &used)));
        CHECK(call.ops[kOpGetResult] == 1);
    }

    // A call without a payload: XAsyncGetResult has nothing to return.
    {
        Call call;
        Async async{nullptr, &call, &count_completion, {}};
        CHECK(begin(g_core, &async, &call, nullptr, nullptr, &provider) == S_OK);
        CHECK(XAsyncGetStatus(&async, true) == S_OK && call.completions == 1);
        uint8_t buffer[4];
        CHECK(get_result(g_core, &async, nullptr, sizeof(buffer), buffer, nullptr) == kNotSupported);
        CHECK(call.ops[kOpGetResult] == 0 && call.ops[kOpCleanup] == 1);
    }

    // Cancel: work started by exterior means is canceled by the provider.
    {
        Call call;
        call.schedule_in_begin = false;
        Async async{nullptr, &call, &count_completion, {}};
        CHECK(begin(g_core, &async, &call, nullptr, nullptr, &provider) == S_OK);
        CHECK(XAsyncGetStatus(&async, false) == E_PENDING);
        XAsyncCancel(&async);
        CHECK(XAsyncGetStatus(&async, true) == E_ABORT);
        CHECK(call.ops[kOpCancel] == 1 && call.ops[kOpDoWork] == 0 && call.ops[kOpCleanup] == 1);
        CHECK(call.completions == 1);
    }
}

// --- XTaskQueueTerminate ---

struct Counters {
    std::atomic<int> canceled{0};
    std::atomic<int> ran{0};
    std::atomic<int> terminated{0};
    std::atomic<int> canceled_at_termination{-1};
    DWORD termination_thread = 0;
    HANDLE done = nullptr;
};
void CALLBACK queue_callback(void* context, bool canceled) {
    auto* counters = static_cast<Counters*>(context);
    ++(canceled ? counters->canceled : counters->ran);
}
void CALLBACK on_terminated(void* context) {
    auto* counters = static_cast<Counters*>(context);
    counters->canceled_at_termination = counters->canceled.load();
    counters->termination_thread = GetCurrentThreadId();
    ++counters->terminated;
    if (counters->done) SetEvent(counters->done);
}

void task_queue_terminate() {
    using CreateFn = HRESULT(WINAPI*)(void*, uint32_t, uint32_t, void**);
    using CloseFn = void(WINAPI*)(void*, void*);
    using SubmitFn = HRESULT(WINAPI*)(void*, void*, uint32_t, void*, void (CALLBACK*)(void*, bool));
    using SubmitDelayedFn = HRESULT(WINAPI*)(void*, void*, uint32_t, uint32_t, void*, void (CALLBACK*)(void*, bool));
    using TerminateFn = HRESULT(WINAPI*)(void*, void*, bool, void*, void (CALLBACK*)(void*));
    auto create = slot<CreateFn>(g_core, 12);
    auto close = slot<CloseFn>(g_core, 17);
    auto submit = slot<SubmitFn>(g_core, 18);
    auto submit_delayed = slot<SubmitDelayedFn>(g_core, 19);
    auto terminate = slot<TerminateFn>(g_core, 22);
    enum : uint32_t { kManual = 0, kThreadPool = 1 };
    enum : uint32_t { kWork = 0, kCompletion = 1 };

    using DispatchFn = bool(WINAPI*)(void*, void*, uint32_t, uint32_t);
    auto dispatch = slot<DispatchFn>(g_core, 16);

    // Manual queue, not waited: the canceled callbacks and the termination callback are
    // dispatched by the title's own XTaskQueueDispatch calls, the completion port last.
    {
        Counters counters;
        void* queue = nullptr;
        CHECK(create(g_core, kManual, kManual, &queue) == S_OK && queue);
        CHECK(submit(g_core, queue, kWork, &counters, &queue_callback) == S_OK);
        CHECK(submit(g_core, queue, kWork, &counters, &queue_callback) == S_OK);
        CHECK(submit_delayed(g_core, queue, kCompletion, 60000, &counters, &queue_callback) == S_OK);
        CHECK(terminate(g_core, queue, false, &counters, &on_terminated) == S_OK);
        CHECK(counters.canceled == 0 && counters.ran == 0 && counters.terminated == 0);
        CHECK(submit(g_core, queue, kWork, &counters, &queue_callback) == E_ABORT);
        CHECK(submit(g_core, queue, kCompletion, &counters, &queue_callback) == E_ABORT);
        int work_dispatched = 0;
        while (dispatch(g_core, queue, kWork, 0)) ++work_dispatched;
        CHECK(work_dispatched >= 2 && counters.canceled == 2 && counters.terminated == 0);
        int completion_dispatched = 0;
        while (dispatch(g_core, queue, kCompletion, 0)) ++completion_dispatched;
        CHECK(completion_dispatched >= 2);
        CHECK(counters.canceled == 3 && counters.ran == 0 && counters.terminated == 1);
        CHECK(counters.canceled_at_termination == 3);
        CHECK(counters.termination_thread == GetCurrentThreadId());
        CHECK(!dispatch(g_core, queue, kWork, 0) && !dispatch(g_core, queue, kCompletion, 0));
        close(g_core, queue);
    }

    // Thread-pool queue, not waited: a callback delayed by a minute is canceled at once, and
    // the termination callback follows it on a pool thread.
    {
        Counters counters;
        counters.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(counters.done);
        void* queue = nullptr;
        CHECK(create(g_core, kThreadPool, kThreadPool, &queue) == S_OK && queue);
        CHECK(submit_delayed(g_core, queue, kWork, 60000, &counters, &queue_callback) == S_OK);
        const ULONGLONG start = GetTickCount64();
        CHECK(terminate(g_core, queue, false, &counters, &on_terminated) == S_OK);
        CHECK(WaitForSingleObject(counters.done, 10000) == WAIT_OBJECT_0);
        CHECK(GetTickCount64() - start < 10000);
        CHECK(counters.canceled == 1 && counters.ran == 0 && counters.terminated == 1);
        CHECK(counters.canceled_at_termination == 1);
        CHECK(counters.termination_thread != GetCurrentThreadId());
        CHECK(submit(g_core, queue, kWork, &counters, &queue_callback) == E_ABORT);
        close(g_core, queue);
        CloseHandle(counters.done);
    }

    // Thread-pool queue, waited: termination is complete when the call returns.
    {
        Counters counters;
        void* queue = nullptr;
        CHECK(create(g_core, kThreadPool, kThreadPool, &queue) == S_OK && queue);
        CHECK(submit_delayed(g_core, queue, kWork, 60000, &counters, &queue_callback) == S_OK);
        CHECK(submit_delayed(g_core, queue, kCompletion, 60000, &counters, &queue_callback) == S_OK);
        CHECK(terminate(g_core, queue, true, &counters, &on_terminated) == S_OK);
        CHECK(counters.canceled == 2 && counters.ran == 0 && counters.terminated == 1);
        CHECK(counters.canceled_at_termination == 2);
        close(g_core, queue);
    }

    // A thread-pool callback of the queue terminates it and waits: the termination must not
    // wait for that callback, which returns only after termination.
    {
        struct Inner {
            Counters counters;
            TerminateFn terminate;
            void* queue = nullptr;
            HRESULT result = E_FAIL;
            HANDLE returned = nullptr;
        } inner;
        inner.terminate = terminate;
        inner.returned = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(inner.returned);
        CHECK(create(g_core, kThreadPool, kThreadPool, &inner.queue) == S_OK && inner.queue);
        CHECK(submit_delayed(g_core, inner.queue, kWork, 60000, &inner.counters, &queue_callback) == S_OK);
        auto from_callback = [](void* context, bool) {
            auto* in = static_cast<Inner*>(context);
            in->result = in->terminate(g_core, in->queue, true, &in->counters, &on_terminated);
            SetEvent(in->returned);
        };
        CHECK(submit(g_core, inner.queue, kWork, &inner, +from_callback) == S_OK);
        CHECK(WaitForSingleObject(inner.returned, 10000) == WAIT_OBJECT_0);
        CHECK(inner.result == S_OK && inner.counters.terminated == 1 && inner.counters.canceled == 1);
        close(g_core, inner.queue);
        CloseHandle(inner.returned);
    }

    // A composite queue whose ports belong to a queue that was closed: nothing is left to
    // dispatch there, and a waited termination still ends and calls its callback.
    {
        using GetPortFn = HRESULT(WINAPI*)(void*, void*, uint32_t, void**);
        using CompositeFn = HRESULT(WINAPI*)(void*, void*, void*, void**);
        Counters counters;
        void* base = nullptr;
        CHECK(create(g_core, kThreadPool, kThreadPool, &base) == S_OK && base);
        void* work_port = nullptr;
        void* completion_port = nullptr;
        CHECK(slot<GetPortFn>(g_core, 14)(g_core, base, kWork, &work_port) == S_OK && work_port);
        CHECK(slot<GetPortFn>(g_core, 14)(g_core, base, kCompletion, &completion_port) == S_OK && completion_port);
        void* composite = nullptr;
        CHECK(slot<CompositeFn>(g_core, 13)(g_core, work_port, completion_port, &composite) == S_OK && composite);
        close(g_core, base);
        struct Waited {
            TerminateFn terminate;
            void* queue;
            Counters* counters;
            HRESULT result = E_FAIL;
        } waited{terminate, composite, &counters};
        const HANDLE thread = CreateThread(nullptr, 0, [](void* context) -> DWORD {
            auto* w = static_cast<Waited*>(context);
            w->result = w->terminate(g_core, w->queue, true, w->counters, &on_terminated);
            return 0;
        }, &waited, 0, nullptr);
        CHECK(thread);
        CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
        CloseHandle(thread);
        CHECK(waited.result == S_OK && counters.terminated == 1);
        CHECK(submit(g_core, composite, kWork, &counters, &queue_callback) == E_ABORT);
        close(g_core, composite);
    }
}

// --- XUser ---

void* add_user() {
    Async async{};
    CHECK(XUserAddAsync(1, &async) == S_OK);   // AddDefaultUserSilently
    CHECK(XAsyncGetStatus(&async, true) == S_OK);
    void* user = nullptr;
    CHECK(XUserAddResult(&async, &user) == S_OK && user);
    return user;
}

void user_find(void* user) {
    void* api = query(kUser, kUser);
    auto get_local_id = slot<HRESULT(WINAPI*)(void*, void*, uint64_t*)>(api, 9);
    auto find_by_local_id = slot<HRESULT(WINAPI*)(void*, uint64_t, void**)>(api, 10);
    auto find_by_id = slot<HRESULT(WINAPI*)(void*, uint64_t, void**)>(api, 12);

    uint64_t local_id = 0;
    CHECK(get_local_id(api, user, &local_id) == S_OK);
    uint64_t xuid = 0;
    CHECK(XUserGetId(user, &xuid) == S_OK);

    void* by_local = nullptr;
    CHECK(find_by_local_id(api, local_id, &by_local) == S_OK && by_local);
    uint64_t found_xuid = 0;
    CHECK(XUserGetId(by_local, &found_xuid) == S_OK && found_xuid == xuid);
    uint64_t found_local = ~0ull;
    CHECK(get_local_id(api, by_local, &found_local) == S_OK && found_local == local_id);

    void* by_id = nullptr;
    CHECK(find_by_id(api, xuid, &by_id) == S_OK && by_id);
    CHECK(XUserGetId(by_id, &found_xuid) == S_OK && found_xuid == xuid);

    // Each found handle is closed on its own; the original stays valid.
    XUserCloseHandle(by_local);
    CHECK(XUserGetId(by_id, &found_xuid) == S_OK);
    XUserCloseHandle(by_id);
    CHECK(XUserGetId(user, &found_xuid) == S_OK);

    void* missing = reinterpret_cast<void*>(uintptr_t{0x1234});
    CHECK(find_by_local_id(api, local_id + 1000, &missing) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && !missing);
    missing = reinterpret_cast<void*>(uintptr_t{0x1234});
    CHECK(FAILED(find_by_id(api, xuid + 1000, &missing)) && !missing);
}

// --- XStore ---

template <typename Start>
HRESULT run(Async& async, Start start) {
    async = Async{};
    const HRESULT hr = start(&async);
    if (FAILED(hr)) return hr;
    return XAsyncGetStatus(&async, true);
}

int g_products = 0;
bool CALLBACK count_product(const void*, void*) {
    ++g_products;
    return true;
}

void store(void* user) {
    void* api = query(kStoreClsid, kStoreIid);
    void* durables = query(kStoreClsid, kStoreDurablesIid);
    void* ctx = nullptr;
    CHECK(XStoreCreateContext(user, &ctx) == S_OK && ctx);

    using QueryAsyncFn = HRESULT(WINAPI*)(void*, void*, uint32_t, uint32_t, Async*);
    using QueryResultFn = HRESULT(WINAPI*)(void*, Async*, void**);
    auto enumerate = slot<HRESULT(WINAPI*)(void*, void*, void*, bool (CALLBACK*)(const void*, void*))>(api, 15);
    auto has_more = slot<bool(WINAPI*)(void*, void*)>(api, 16);
    auto next_async = slot<HRESULT(WINAPI*)(void*, void*, Async*)>(api, 17);
    auto close_query = slot<void(WINAPI*)(void*, void*)>(api, 19);

    // Associated (slots 5/6) and entitled (9/10) products: a query that can be enumerated,
    // has no further page, and is closed.
    for (const size_t start : {size_t{5}, size_t{9}}) {
        Async async;
        CHECK(run(async, [&](Async* a) { return slot<QueryAsyncFn>(api, start)(api, ctx, 0xFFu, 25, a); }) == S_OK);
        void* query_handle = nullptr;
        CHECK(slot<QueryResultFn>(api, start + 1)(api, &async, &query_handle) == S_OK && query_handle);
        g_products = 0;
        CHECK(enumerate(api, query_handle, nullptr, &count_product) == S_OK);
        CHECK(!has_more(api, query_handle));
        Async next{};
        CHECK(FAILED(next_async(api, query_handle, &next)));
        close_query(api, query_handle);
    }

    // Package license (20): no content package is installed.
    Async async{};
    CHECK(slot<HRESULT(WINAPI*)(void*, void*, const char*, Async*)>(api, 20)(api, ctx, "BXPKG.1", &async) ==
          kNoPackageIdentifier);

    // Durables license (IXStoreDurables 71/72): needs the store service the first time.
    void* license = reinterpret_cast<void*>(uintptr_t{0x1234});
    const HRESULT durable = run(async, [&](Async* a) {
        return slot<HRESULT(WINAPI*)(void*, void*, const char*, Async*)>(durables, 71)(durables, ctx, "9NBLGGH4R315", a);
    });
    CHECK(FAILED(durable));
    CHECK(FAILED(slot<QueryResultFn>(durables, 72)(durables, &async, &license)) && !license);
    CHECK(!slot<bool(WINAPI*)(void*, void*)>(api, 22)(api, nullptr));   // XStoreIsLicenseValid
    slot<void(WINAPI*)(void*, void*)>(api, 23)(api, nullptr);             // XStoreCloseLicenseHandle

    // Consumables (33/34, 35/36) and the collections id (37/38/39) are store service data.
    struct Consumable { uint32_t quantity; };
    Consumable consumable{77};
    CHECK(FAILED(run(async, [&](Async* a) {
        return slot<HRESULT(WINAPI*)(void*, void*, const char*, Async*)>(api, 33)(api, ctx, "9NBLGGH4R316", a);
    })));
    CHECK(FAILED(slot<HRESULT(WINAPI*)(void*, Async*, Consumable*)>(api, 34)(api, &async, &consumable)));
    CHECK(consumable.quantity == 0);
    const GUID tracking = {0x775B0001, 0x0001, 0x0002, {1, 2, 3, 4, 5, 6, 7, 8}};
    consumable.quantity = 77;
    CHECK(FAILED(run(async, [&](Async* a) {
        return slot<HRESULT(WINAPI*)(void*, void*, const char*, uint32_t, GUID, Async*)>(api, 35)(
            api, ctx, "9NBLGGH4R316", 1, tracking, a);
    })));
    CHECK(FAILED(slot<HRESULT(WINAPI*)(void*, Async*, Consumable*)>(api, 36)(api, &async, &consumable)));
    CHECK(consumable.quantity == 0);
    CHECK(FAILED(run(async, [&](Async* a) {
        return slot<HRESULT(WINAPI*)(void*, void*, const char*, const char*, Async*)>(api, 37)(api, ctx, "ticket",
                                                                                              "publisher", a);
    })));
    size_t size = 77;
    CHECK(FAILED(slot<HRESULT(WINAPI*)(void*, Async*, size_t*)>(api, 38)(api, &async, &size)) && size == 0);
    char text[8] = "xxxxxxx";
    CHECK(FAILED(slot<HRESULT(WINAPI*)(void*, Async*, size_t, char*)>(api, 39)(api, &async, sizeof(text), text)));
    CHECK(text[0] == '\0');

    // The console runtime library calls IXStore up to slot 83: every slot is callable.
    for (size_t index = 80; index < 84; ++index) {
        CHECK(slot<HRESULT(WINAPI*)(void*)>(api, index)(api) == E_NOTIMPL);
    }
    XStoreCloseContextHandle(ctx);
}

// --- XGameUi ---

void game_ui(void* user) {
    void* api = query(kGameUiClsid, kGameUiIid);
    Async async;
    CHECK(FAILED(run(async, [&](Async* a) {
        return slot<HRESULT(WINAPI*)(void*, Async*, void*, uint64_t)>(api, 7)(api, a, user, 0x0009000000000002ull);
    })));
    CHECK(FAILED(slot<HRESULT(WINAPI*)(void*, Async*)>(api, 8)(api, &async)));

    CHECK(FAILED(run(async, [&](Async* a) {
        return slot<HRESULT(WINAPI*)(void*, Async*, const char*, const char*, const char*, uint32_t, uint32_t)>(api, 17)(
            api, a, "Title", "Description", "Default", 0, 32);
    })));
    uint32_t size = 77;
    CHECK(FAILED(slot<HRESULT(WINAPI*)(void*, Async*, uint32_t*)>(api, 18)(api, &async, &size)) && size == 0);
    char text[8] = "xxxxxxx";
    uint32_t used = 77;
    CHECK(FAILED(slot<HRESULT(WINAPI*)(void*, Async*, uint32_t, char*, uint32_t*)>(api, 19)(api, &async, sizeof(text),
                                                                                          text, &used)));
    CHECK(text[0] == '\0' && used == 0);
}

// --- XNetworking ---

struct Hint {   // XNetworkingConnectivityHint
    uint32_t level, cost, iana;
    bool initialized, approaching, over, roaming;
};
struct Thumbprint {   // XNetworkingThumbprint
    uint32_t type;
    size_t size;
    uint8_t* buffer;
};
struct SecurityInformation {   // XNetworkingSecurityInformation
    uint32_t protocols;
    size_t count;
    Thumbprint* thumbprints;
};
static_assert(sizeof(SecurityInformation) == 24);

struct HintSeen {
    std::atomic<int> calls{0};
    Hint hint{};
    HANDLE event = nullptr;
};
void CALLBACK on_hint(void* context, const Hint* hint) {
    auto* seen = static_cast<HintSeen*>(context);
    seen->hint = *hint;
    ++seen->calls;
    SetEvent(seen->event);
}

void networking() {
    void* api = query(kNetClsid, kNetIid);
    uint16_t port = 0;
    CHECK(slot<HRESULT(WINAPI*)(void*, uint16_t*)>(api, 3)(api, &port) == S_OK && port == 3074);
    Async async;
    CHECK(run(async, [&](Async* a) { return slot<HRESULT(WINAPI*)(void*, Async*)>(api, 4)(api, a); }) == S_OK);
    port = 0;
    CHECK(slot<HRESULT(WINAPI*)(void*, Async*, uint16_t*)>(api, 5)(api, &async, &port) == S_OK && port == 3074);

    CHECK(run(async, [&](Async* a) {
        return slot<HRESULT(WINAPI*)(void*, const char*, Async*)>(api, 8)(api, "https://example.invalid/", a);
    }) == S_OK);
    size_t size = 0;
    CHECK(slot<HRESULT(WINAPI*)(void*, Async*, size_t*)>(api, 9)(api, &async, &size) == S_OK);
    CHECK(size >= sizeof(SecurityInformation));
    using SecResultFn = HRESULT(WINAPI*)(void*, Async*, size_t, size_t*, uint8_t*, SecurityInformation**);
    std::vector<uint8_t> buffer(size + 16);
    SecurityInformation* info = nullptr;
    size_t used = 0;
    CHECK(FAILED(slot<SecResultFn>(api, 10)(api, &async, sizeof(SecurityInformation) - 1, &used, buffer.data(), &info)));
    CHECK(slot<SecResultFn>(api, 10)(api, &async, size, &used, buffer.data(), &info) == S_OK && info);
    CHECK(used <= size && reinterpret_cast<uint8_t*>(info) >= buffer.data() &&
          reinterpret_cast<uint8_t*>(info) + sizeof(SecurityInformation) <= buffer.data() + size);
    CHECK((info->protocols & ~kTlsFlags) == 0);
    CHECK(info->count == 0 || info->thumbprints);
    for (size_t i = 0; i < info->count; ++i) CHECK(info->thumbprints[i].type <= 2);
    auto verify = slot<HRESULT(WINAPI*)(void*, void*, const SecurityInformation*)>(api, 14);
    CHECK(FAILED(verify(api, nullptr, info)));

    // Registering sends one initial notification with the current hint.
    Hint current{};
    CHECK(slot<HRESULT(WINAPI*)(void*, Hint*)>(api, 15)(api, &current) == S_OK);
    HintSeen seen;
    seen.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(seen.event);
    uint64_t token = 0;
    using RegisterFn = HRESULT(WINAPI*)(void*, void*, void*, void (CALLBACK*)(void*, const Hint*), uint64_t*);
    using UnregisterFn = bool(WINAPI*)(void*, uint64_t, bool);
    CHECK(slot<RegisterFn>(api, 16)(api, nullptr, &seen, &on_hint, &token) == S_OK && token);
    CHECK(WaitForSingleObject(seen.event, 10000) == WAIT_OBJECT_0);
    CHECK(seen.hint.level == current.level && seen.hint.initialized == current.initialized);
    CHECK(slot<UnregisterFn>(api, 17)(api, token, true));
    CHECK(!slot<UnregisterFn>(api, 17)(api, token, true));
    Sleep(100);
    CHECK(seen.calls == 1);
    CloseHandle(seen.event);
}

// --- XGameSave blob information ---

struct BlobInfo {   // XGameSaveBlobInfo
    const char* name;
    uint32_t size;
};
struct BlobList {
    std::vector<std::pair<std::string, uint32_t>> seen;
    size_t stop_after = SIZE_MAX;
};
bool CALLBACK collect_blob(const BlobInfo* info, void* context) {
    auto* list = static_cast<BlobList*>(context);
    list->seen.emplace_back(info->name, info->size);
    return list->seen.size() < list->stop_after;
}

void game_save_blobs(void* user) {
    void* api = query(kGameSaveClsid, kGameSaveIid);
    using InitFn = HRESULT(WINAPI*)(void*, void*, const char*, bool, void**);
    using CreateFn = HRESULT(WINAPI*)(void*, void*, const char*, void**);
    using CloseFn = void(WINAPI*)(void*, void*);
    using WriteFn = HRESULT(WINAPI*)(void*, void*, const char*, const uint8_t*, size_t);
    using SubmitFn = HRESULT(WINAPI*)(void*, void*);
    using EnumFn = HRESULT(WINAPI*)(void*, void*, void*, bool (CALLBACK*)(const BlobInfo*, void*));
    using EnumByNameFn = HRESULT(WINAPI*)(void*, void*, const char*, void*, bool (CALLBACK*)(const BlobInfo*, void*));

    void* provider = nullptr;
    CHECK(slot<InitFn>(api, 3)(api, user, "00000000-0000-0000-0000-00000775b002", false, &provider) == S_OK && provider);
    void* container = nullptr;
    CHECK(slot<CreateFn>(api, 16)(api, provider, "slots775", &container) == S_OK && container);
    void* update = nullptr;
    CHECK(slot<CreateFn>(api, 23)(api, container, "Slots", &update) == S_OK && update);
    const uint8_t bytes[5] = {1, 2, 3, 4, 5};
    CHECK(slot<WriteFn>(api, 25)(api, update, "alpha", bytes, 3) == S_OK);
    CHECK(slot<WriteFn>(api, 25)(api, update, "beta", bytes, 5) == S_OK);
    CHECK(slot<WriteFn>(api, 25)(api, update, "alps", bytes, 1) == S_OK);
    CHECK(slot<SubmitFn>(api, 27)(api, update) == S_OK);
    slot<CloseFn>(api, 24)(api, update);

    const auto has = [](const BlobList& list, const char* name, uint32_t size) {
        for (const auto& [seen, seen_size] : list.seen) {
            if (seen == name) return seen_size == size;
        }
        return false;
    };
    BlobList all;
    CHECK(slot<EnumFn>(api, 18)(api, container, &all, &collect_blob) == S_OK);
    CHECK(all.seen.size() == 3 && has(all, "alpha", 3) && has(all, "beta", 5) && has(all, "alps", 1));
    BlobList prefixed;
    CHECK(slot<EnumByNameFn>(api, 19)(api, container, "al", &prefixed, &collect_blob) == S_OK);
    CHECK(prefixed.seen.size() == 2 && has(prefixed, "alpha", 3) && has(prefixed, "alps", 1));
    BlobList first;
    first.stop_after = 1;
    CHECK(slot<EnumByNameFn>(api, 19)(api, container, nullptr, &first, &collect_blob) == S_OK);
    CHECK(first.seen.size() == 1);
    BlobList none;
    CHECK(slot<EnumByNameFn>(api, 19)(api, container, "zz", &none, &collect_blob) == S_OK && none.seen.empty());

    slot<CloseFn>(api, 17)(api, container);
    slot<CloseFn>(api, 6)(api, provider);
}

// --- XAppBroadcast and XAppCapture metadata ---

struct BroadcastStatus {   // XAppBroadcastStatus
    bool canStart, anyBroadcasting, resourceUnavailable, streaming, gpuConstrained, inactive, blocked,
        disabledByUser, disabledBySystem;
};
static_assert(sizeof(BroadcastStatus) == 9);
void CALLBACK ignore_event(void*) {}

void app_capture_metadata(void* user) {
    void* api = query(kAppCaptureMetadata, kAppCaptureMetadata);
    void* again = nullptr;
    CHECK(QueryApiImpl(&kAppCaptureMetadata, &kIUnknown, &again) == S_OK && again == api);

    CHECK(!slot<bool(WINAPI*)(void*)>(api, 3)(api));   // nothing was broadcast
    BroadcastStatus status;
    std::memset(&status, 0xA5, sizeof(status));
    CHECK(slot<HRESULT(WINAPI*)(void*, void*, BroadcastStatus*)>(api, 5)(api, user, &status) == S_OK);
    CHECK(!status.anyBroadcasting);
    CHECK(status.canStart || status.resourceUnavailable || status.streaming || status.gpuConstrained ||
          status.inactive || status.blocked || status.disabledByUser || status.disabledBySystem);
    if (!status.canStart) CHECK(FAILED(slot<HRESULT(WINAPI*)(void*, void*)>(api, 4)(api, user)));

    using RegisterFn = HRESULT(WINAPI*)(void*, void*, void*, void (CALLBACK*)(void*), uint64_t*);
    using UnregisterFn = bool(WINAPI*)(void*, uint64_t, bool);
    for (const size_t reg : {size_t{6}, size_t{17}}) {
        uint64_t token = 0;
        CHECK(slot<RegisterFn>(api, reg)(api, nullptr, nullptr, &ignore_event, &token) == S_OK && token);
        CHECK(slot<UnregisterFn>(api, reg + 1)(api, token, true));
        CHECK(!slot<UnregisterFn>(api, reg + 1)(api, token, true));
    }

    // Metadata is accepted, also past any storage limit.
    using StrFn = HRESULT(WINAPI*)(void*, const char*, const char*, uint8_t);
    using IntFn = HRESULT(WINAPI*)(void*, const char*, int32_t, uint8_t);
    using DblFn = HRESULT(WINAPI*)(void*, const char*, double, uint8_t);
    CHECK(slot<StrFn>(api, 8)(api, "event", "value", 0) == S_OK);
    CHECK(slot<IntFn>(api, 9)(api, "event", 7, 1) == S_OK);
    CHECK(slot<DblFn>(api, 10)(api, "event", 0.5, 0) == S_OK);
    CHECK(slot<StrFn>(api, 11)(api, "state_s", "value", 0) == S_OK);
    CHECK(slot<IntFn>(api, 12)(api, "state_i", 7, 0) == S_OK);
    CHECK(slot<DblFn>(api, 13)(api, "state_d", 0.5, 1) == S_OK);
    CHECK(slot<HRESULT(WINAPI*)(void*, const char*)>(api, 14)(api, "state_s") == S_OK);
    CHECK(slot<HRESULT(WINAPI*)(void*)>(api, 15)(api) == S_OK);
    uint64_t remaining = 0;
    CHECK(slot<HRESULT(WINAPI*)(void*, uint64_t*)>(api, 16)(api, &remaining) == S_OK);
}

// --- XLaunchNewGame ---

std::string module_path() {
    char path[MAX_PATH];
    const DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
    CHECK(length > 0 && length < MAX_PATH);
    return path;
}

// The child runs from the temporary folder and names a copy of this executable that sits in a
// subfolder of it, by a path relative to the current directory. Resolved against the running
// executable's folder instead, the same path names no file.
int launch_child(const char* folder, const char* relative, const char* marker) {
    CHECK(XGameRuntimeInitialize() == S_OK);
    void* api = query(kGameClsid, kGameIid);
    CHECK(SetCurrentDirectoryA(folder));
    const std::string args = std::string("--relaunched ") + marker;
    slot<void(WINAPI*)(void*, const char*, const char*, void*)>(api, 4)(api, relative, args.c_str(), nullptr);
    return 99;   // XLaunchNewGame never returns
}

void launch_new_game() {
    char temp[MAX_PATH];
    CHECK(GetTempPathA(MAX_PATH, temp) > 0);
    const std::string folder = temp;
    char sub[64];
    std::snprintf(sub, sizeof(sub), "bx_launch_%lu", GetCurrentProcessId());
    const std::string relative = std::string(sub) + "\\relaunch.exe";
    const std::string copy = folder + relative;
    const std::string marker = folder + sub + ".marker";
    CreateDirectoryA((folder + sub).c_str(), nullptr);
    DeleteFileA(marker.c_str());
    const std::string self = module_path();
    CHECK(CopyFileA(self.c_str(), copy.c_str(), FALSE));

    // No trailing backslash before a closing quote, which would escape it.
    const std::string folder_arg = folder.substr(0, folder.find_last_not_of('\\') + 1);
    std::string command = "\"" + self + "\" --launch-child \"" + folder_arg + "\" \"" + relative + "\" \"" + marker + "\"";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    CHECK(CreateProcessA(self.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child));
    CHECK(WaitForSingleObject(child.hProcess, 60000) == WAIT_OBJECT_0);
    DWORD code = 0;
    CHECK(GetExitCodeProcess(child.hProcess, &code) && code != 99 && code != STILL_ACTIVE);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);

    bool relaunched = false;
    for (int i = 0; i < 600 && !relaunched; ++i) {
        relaunched = GetFileAttributesA(marker.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!relaunched) Sleep(100);
    }
    CHECK(relaunched);
    DeleteFileA(marker.c_str());
    for (int i = 0; i < 50 && !DeleteFileA(copy.c_str()); ++i) Sleep(100);   // the copy may still be exiting
    RemoveDirectoryA((folder + sub).c_str());
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--relaunched") == 0) {
        const HANDLE file = CreateFileA(argv[2], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return 2;
        CloseHandle(file);
        return 0;
    }
    if (argc == 5 && std::strcmp(argv[1], "--launch-child") == 0) return launch_child(argv[2], argv[3], argv[4]);

    CHECK(XGameRuntimeInitialize() == S_OK);
    g_core = query(kCore, kCore);
    void* user = add_user();

    app_capture_metadata(user);
    async_provider();
    task_queue_terminate();
    user_find(user);
    store(user);
    game_ui(user);
    networking();
    game_save_blobs(user);
    launch_new_game();

    XUserCloseHandle(user);
    XGameRuntimeUninitialize();
    std::puts("test_xgameruntime_slots: conformance passed");
    return 0;
}
