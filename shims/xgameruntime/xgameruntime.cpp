#include "com_dispatch.h"
#include "runtime_internal.h"
#include "synthetic_keys.h"
#include "task_queue.h"

#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <map>
#include <mutex>
#include <new>
#include <unordered_set>

#include "bx_config.h"
#include "bx_log.h"

namespace {

using namespace bx::gdk;

// ABI values and layouts checked against Microsoft's public PC GDK 2510.5.6322.
constexpr HRESULT runtime_not_initialized = kRuntimeNotInitialized;
constexpr HRESULT runtime_invalid_handle = kRuntimeInvalidHandle;
constexpr HRESULT illegal_method_call = kIllegalMethodCall;
constexpr HRESULT insufficient_buffer = kInsufficientBuffer;

struct AsyncBlock {
    void* queue;
    void* context;
    void (CALLBACK* callback)(AsyncBlock*);
    unsigned char internal[4 * sizeof(void*)];
};

struct RuntimeOptions {
    uint32_t config_source;
    const char* config;
};

struct GameLicense {
    char store_sku_id[18];
    bool active;
    bool trial_owned_by_user;
    bool disc;
    bool trial;
    uint32_t trial_seconds;
    char trial_id[64];
    int64_t expiration_date;
};
static_assert(offsetof(GameLicense, active) == 18);
static_assert(offsetof(GameLicense, expiration_date) == 96);
static_assert(sizeof(GameLicense) == 104);

struct SpaceInfo {
    uint64_t available_free_bytes;
    uint64_t total_free_bytes;
    uint64_t used_bytes;
    uint64_t total_bytes;
};

// custom: an AsyncOp from another translation unit (XGameSave), see runtime_internal.h.
// provider: a title-implemented XAsyncProvider started with XAsyncBegin (#775).
enum class Operation : uint32_t { add_user, game_license, custom, provider };

struct AsyncState {
    const AsyncBlock* owner;
    uint64_t sequence;
    HRESULT status;
    Operation operation;
    uint32_t runtime_generation;
    bool cancel_requested;
    bool callback_pending;
    bool result_consumed;
    bool entitled;
};
static_assert(sizeof(AsyncState) == sizeof(AsyncBlock::internal));

std::mutex state_mutex;
std::condition_variable state_changed;
size_t runtime_refs = 0;
uint32_t runtime_generation = 0;
uint64_t next_operation = 1;
uintptr_t next_handle = 2;
std::unordered_set<void*> users;
std::unordered_set<void*> stores;
// Finished custom operations awaiting their Result call, keyed by AsyncState::sequence.
std::map<uint64_t, std::unique_ptr<AsyncOp>> finished_ops;
struct ProviderCall;
// XAsyncBegin calls from XAsyncBegin until their result is read (or the block is reused),
// keyed by AsyncState::sequence.
std::map<uint64_t, std::shared_ptr<ProviderCall>> provider_calls;

HRESULT create_handle(std::unordered_set<void*>& handles, void** out) {
    auto handle = reinterpret_cast<void*>(next_handle);
    next_handle += 2;
    try {
        handles.insert(handle);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    *out = handle;
    return S_OK;
}

AsyncState read_state(const AsyncBlock* block) {
    AsyncState state{};
    std::memcpy(&state, block->internal, sizeof(state));
    return state;
}

struct StatusWaiter {
    uint64_t sequence;
    HRESULT status;
    bool callback_pending;
    StatusWaiter* next;
};

StatusWaiter* status_waiters = nullptr;

void write_state(AsyncBlock* block, const AsyncState& state) {
    std::memcpy(block->internal, &state, sizeof(state));
    for (auto* waiter = status_waiters; waiter; waiter = waiter->next) {
        if (waiter->sequence == state.sequence) {
            waiter->status = state.status;
            waiter->callback_pending = state.callback_pending;
        }
    }
    state_changed.notify_all();
}

class CompletionTask;
CompletionTask* running_callbacks = nullptr;

class CompletionTask final : public Task {
public:
    AsyncBlock* block;
    decltype(AsyncBlock::callback) callback;
    uint64_t sequence = 0;
    DWORD thread = 0;
    CompletionTask* running_next = nullptr;

    explicit CompletionTask(AsyncBlock* block) : block(block), callback(block->callback) {}

    void run(const QueueRef&) override {
        {
            std::lock_guard lock(state_mutex);
            auto state = read_state(block);
            thread = GetCurrentThreadId();
            running_next = running_callbacks;
            running_callbacks = this;
            state.callback_pending = false;
            write_state(block, state);
        }
        callback(block);

        // The callback may free or reuse the block. Only access our own task now.
        std::lock_guard lock(state_mutex);
        auto** link = &running_callbacks;
        while (*link != this) link = &(*link)->running_next;
        *link = running_next;
        state_changed.notify_all();
    }
};

bool fixture_entitlement();
bool callback_running(uint64_t sequence, DWORD caller);

class AsyncTask final : public Task {
public:
    AsyncBlock* block;
    Operation operation;
    std::unique_ptr<AsyncOp> op;
    std::unique_ptr<CompletionTask> completion;
    // The queue the block named. A composite queue forwards its ports to other queues, and a
    // task runs with the queue that owns the lane, so the completion must go back through
    // this one to reach the composite's completion port.
    QueueRef origin;
    bool queued = false;

    AsyncTask(AsyncBlock* block, Operation operation, std::unique_ptr<AsyncOp> op)
        : block(block), operation(operation), op(std::move(op)) {}

    ~AsyncTask() override {
        if (!queued) return;
        // Submission lost the race with queue close. No callback was accepted.
        std::lock_guard lock(state_mutex);
        auto state = read_state(block);
        state.status = E_HANDLE;
        state.callback_pending = false;
        write_state(block, state);
    }

    void run(const QueueRef& queue) override {
        finish(queue, false);
    }

    void cancel(const QueueRef& queue) override {
        finish(queue, true);
    }

private:
    void finish(const QueueRef& queue, bool canceled) {
        const bool entitled = !canceled && operation == Operation::game_license && fixture_entitlement();
        bool cancel_requested;
        bool stale;
        {
            std::lock_guard lock(state_mutex);
            const auto state = read_state(block);
            cancel_requested = state.cancel_requested;
            stale = !runtime_refs || state.runtime_generation != runtime_generation;
        }
        // The block stays E_PENDING meanwhile, so the caller cannot reuse it. Once an op has
        // run, a later XAsyncCancel or uninitialize cannot undo it, so its own status is
        // reported. An op whose runtime was uninitialized before it ran is not run.
        const bool executed = op && !canceled && !cancel_requested && !stale;
        const HRESULT op_status = executed ? op->execute() : S_OK;
        {
            std::lock_guard lock(state_mutex);
            auto state = read_state(block);
            state.status = executed                              ? op_status
                           : canceled || state.cancel_requested ? E_ABORT
                           : op && stale                        ? runtime_not_initialized
                                                                : S_OK;
            state.entitled = entitled;
            if (op && SUCCEEDED(state.status) && state.runtime_generation == runtime_generation && runtime_refs) {
                try {
                    finished_ops[state.sequence] = std::move(op);
                } catch (const std::bad_alloc&) {
                    state.status = E_OUTOFMEMORY;
                }
            }
            if (completion) completion->sequence = state.sequence;
            queued = false;
            write_state(block, state);
        }
        if (completion) submit(origin ? origin : queue, Port::completion, std::move(completion), true);
    }
};

HRESULT begin(AsyncBlock* block, Operation operation, void* store = nullptr, std::unique_ptr<AsyncOp> op = nullptr) {
    if (!block) return E_POINTER;
    const auto queue = acquire_queue(block->queue);
    if (!queue) return block->queue ? E_HANDLE : E_OUTOFMEMORY;

    auto work = std::unique_ptr<AsyncTask>(new (std::nothrow) AsyncTask(block, operation, std::move(op)));
    if (!work) return E_OUTOFMEMORY;
    work->origin = queue;
    if (block->callback) {
        work->completion.reset(new (std::nothrow) CompletionTask(block));
        if (!work->completion) return E_OUTOFMEMORY;
    }

    {
        std::lock_guard lock(state_mutex);
        if (!runtime_refs) return runtime_not_initialized;
        if (operation == Operation::game_license && !stores.contains(store)) {
            return runtime_invalid_handle;
        }
        const auto previous = read_state(block);
        if (previous.owner == block &&
            (previous.status == E_PENDING || previous.callback_pending ||
             callback_running(previous.sequence, GetCurrentThreadId()))) {
            return illegal_method_call;
        }
        // An unconsumed result of an earlier operation on this block is abandoned.
        if (previous.owner == block) {
            finished_ops.erase(previous.sequence);
            provider_calls.erase(previous.sequence);
        }
        write_state(block, {block, next_operation++, E_PENDING, operation, runtime_generation,
                            false, block->callback != nullptr, false, false});
        work->queued = true;
    }
    return submit(queue, Port::work, std::move(work)) ? S_OK : E_HANDLE;
}

HRESULT check_result(AsyncBlock* block, Operation expected, AsyncState& state) {
    if (!block) return E_POINTER;
    state = read_state(block);
    if (state.owner != block || state.operation != expected || state.result_consumed) {
        return illegal_method_call;
    }
    if (!runtime_refs || state.runtime_generation != runtime_generation) return runtime_not_initialized;
    return state.status;
}

bool callback_running(uint64_t sequence, DWORD caller) {
    for (auto* callback = running_callbacks; callback; callback = callback->running_next) {
        if (callback->sequence == sequence && callback->thread != caller) return true;
    }
    return false;
}

// --- XAsyncProvider (XAsyncBegin, XAsyncSchedule, XAsyncComplete, XAsyncGetResult; #775) ---
// Contract: the public XAsyncProvider.h header and its reference pages. The provider is called
// with Begin inside XAsyncBegin, with DoWork for every XAsyncSchedule, with Cancel for
// XAsyncCancel, with GetResult from XAsyncGetResult, and with Cleanup once at the end: right
// after completion when there is no payload (a failure or a zero size), otherwise after the
// payload was read. A completed call queues the block's completion callback.

// Public XAsyncProviderData and XAsyncOp.
struct ProviderData {
    AsyncBlock* async;
    size_t bufferSize;
    void* buffer;
    void* context;
};
enum ProviderOp : uint32_t { kProviderBegin, kProviderDoWork, kProviderGetResult, kProviderCancel, kProviderCleanup };
using ProviderFn = HRESULT (CALLBACK*)(uint32_t op, const ProviderData* data);

// Public XAsync docs: XAsyncGetResult on a call with no payload.
constexpr HRESULT kNotSupported = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);

struct ProviderCall {
    ProviderFn provider = nullptr;
    ProviderData data{};
    const void* identity = nullptr;
    uint64_t sequence = 0;
    QueueRef queue;
    std::unique_ptr<CompletionTask> completion;
    size_t required = 0;
    bool completed = false;   // guarded by state_mutex
    bool cleaned = false;     // guarded by state_mutex
};

// Caller holds state_mutex.
size_t provider_required_size(const ProviderCall& call) {
    return call.required;
}

// Caller holds state_mutex.
std::shared_ptr<ProviderCall> find_provider_call(const AsyncBlock* block) {
    const auto state = read_state(block);
    if (state.owner != block || state.operation != Operation::provider) return nullptr;
    const auto found = provider_calls.find(state.sequence);
    return found == provider_calls.end() ? nullptr : found->second;
}

void complete_provider_call(const std::shared_ptr<ProviderCall>& call, HRESULT result, size_t required) {
    // E_PENDING means the provider has more work and will schedule it.
    if (result == E_PENDING) return;
    std::unique_ptr<CompletionTask> completion;
    bool cleanup_now = false;
    QueueRef queue;
    {
        std::lock_guard lock(state_mutex);
        if (call->completed) return;
        call->completed = true;
        call->required = SUCCEEDED(result) ? required : 0;
        cleanup_now = FAILED(result) || call->required == 0;
        call->cleaned = cleanup_now;
        auto state = read_state(call->data.async);
        if (state.owner == call->data.async && state.sequence == call->sequence) {
            state.status = result;
            completion = std::move(call->completion);
            if (completion) completion->sequence = state.sequence;
            write_state(call->data.async, state);
        }
        // Without a payload nothing is left to read: the block state alone answers
        // XAsyncGetStatus and XAsyncGetResult, so the call is not kept (a title need not call
        // XAsyncGetResult for such a call, and may free the block).
        if (cleanup_now) provider_calls.erase(call->sequence);
        // The queue is only needed to queue the completion; do not keep it alive past that.
        queue = std::move(call->queue);
    }
    if (cleanup_now) call->provider(kProviderCleanup, &call->data);
    if (completion) submit(queue, Port::completion, std::move(completion), true);
}

void cancel_provider_call(const std::shared_ptr<ProviderCall>& call) {
    {
        std::lock_guard lock(state_mutex);
        if (call->completed) return;
    }
    call->provider(kProviderCancel, &call->data);
}

// One XAsyncSchedule: DoWork on the block's work port. A failure other than E_PENDING
// completes the call with that failure.
class ProviderWorkTask final : public Task {
public:
    explicit ProviderWorkTask(std::shared_ptr<ProviderCall> call) : call_(std::move(call)) {}

    void run(const QueueRef&) override {
        {
            std::lock_guard lock(state_mutex);
            if (call_->completed) return;
        }
        const HRESULT hr = call_->provider(kProviderDoWork, &call_->data);
        if (FAILED(hr) && hr != E_PENDING) complete_provider_call(call_, hr, 0);
    }

    // The queue was closed or terminated before the work ran.
    void cancel(const QueueRef&) override {
        cancel_provider_call(call_);
        complete_provider_call(call_, E_ABORT, 0);
    }

private:
    std::shared_ptr<ProviderCall> call_;
};

HRESULT copy_text(const char* text, size_t size, char* out, size_t* used) {
    if (used) *used = 0;
    if (!out) return E_POINTER;
    const auto required = std::strlen(text) + 1;
    if (size < required) return insufficient_buffer;
    std::memcpy(out, text, required);
    if (used) *used = required;
    return S_OK;
}

constexpr wchar_t storage_root[] = L"C:\\bx_pls";
constexpr wchar_t fixture_name[] = L"test_xgameruntime.exe";

HRESULT executable_name(wchar_t (&module)[MAX_PATH], const wchar_t*& name) {
    const auto size = GetModuleFileNameW(nullptr, module, MAX_PATH);
    if (!size) return HRESULT_FROM_WIN32(GetLastError());
    if (size == MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    const auto slash = std::wcsrchr(module, L'\\');
    name = slash ? slash + 1 : module;
    return S_OK;
}

bool fixture_entitlement() {
    // The original conformance executable explicitly identifies its synthetic SKU.
    wchar_t module[MAX_PATH];
    const wchar_t* name = nullptr;
    return SUCCEEDED(executable_name(module, name)) &&
           std::wcscmp(name, fixture_name) == 0 &&
           GetProcAddress(GetModuleHandleW(nullptr), "BetterXenSyntheticStoreFixture") != nullptr;
}

HRESULT storage_path(wchar_t (&path)[MAX_PATH]) {
    wchar_t module[MAX_PATH];
    const wchar_t* name = nullptr;
    const auto hr = executable_name(module, name);
    if (FAILED(hr)) return hr;
    // Hash the full Windows path so identically named workloads in separate
    // directories get distinct storage within the same bottle.
    wchar_t normalized[MAX_PATH];
    if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, module, -1,
                       normalized, MAX_PATH, nullptr, nullptr, 0)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    const uint64_t path_id = bx::gdk::fnv1a(normalized);
    const auto length = std::swprintf(path, MAX_PATH, L"%ls\\%016llx", storage_root,
                                      static_cast<unsigned long long>(path_id));
    return length < 0 ? HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE) : S_OK;
}

HRESULT create_storage(const wchar_t* path) {
    const auto hr = ensure_directory(storage_root);
    return FAILED(hr) ? hr : ensure_directory(path);
}

// Caller holds state_mutex. Same transition XGameRuntimeUninitialize uses.
bool release_runtime_ref() {
    if (!runtime_refs) return false;
    if (!--runtime_refs) {
        users.clear();
        stores.clear();
        finished_ops.clear();
        provider_calls.clear();
        bx::gdk::release_game_save_state();
        bx::gdk::release_package_state();
    }
    return true;
}

bool runtime_active() {
    std::lock_guard lock(state_mutex);
    return runtime_refs != 0;
}

/*
 * Loader export provenance, checked 2026-11-26.
 *
 * Public Microsoft Learn pages that were opened:
 * XGameRuntimeInitialize, XGameRuntimeUninitialize, and
 * XGameRuntimeInitializeWithOptions (header named there: XGameRuntimeInit.h),
 * XGameRuntimeOptions { XGameRuntimeGameConfigSource gameConfigSource; const char* gameConfig },
 * and XGameRuntimeGameConfigSource : uint32_t { Default, Inline, File }.
 * Those pages also say the DLL init is ref-counted and that an XErrorReport is
 * emitted when uninit fails with live objects. They do not give a prototype
 * for XErrorReport. The XError member list names only XErrorCallback,
 * XErrorSetCallback, and XErrorSetOptions. XErrorCallback is
 * bool(HRESULT, const char*, void*).
 * https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xgameruntimeinit/functions/xgameruntimeinitialize
 * https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xgameruntimeinit/functions/xgameruntimeuninitialize
 * https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xgameruntimeinit/functions/xgameruntimeinitializewithoptions
 * https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xgameruntimeinit/structures/xgameruntimeoptions
 * https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xgameruntimeinit/enumerations/xgameruntimegameconfigsource
 * https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xerror/xerror_members
 * https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xerror/functions/xerrorcallback
 *
 * InitializeApiImpl, InitializeApiImplEx, InitializeApiImplEx2, QueryApiImpl,
 * UninitializeApiImpl, and a callable XErrorReport prototype were not found
 * on those pages, and https://github.com/microsoft/GDK/main/include/XGameRuntimeInit.h
 * returned 404. Their names and parameter lists below are BetterXen-defined
 * so a static loader can resolve the exports. ApiInitOptions is not the
 * public XGameRuntimeOptions struct. RuntimeOptions above matches that
 * public two-field layout. No Microsoft source was copied.
 */
struct ApiInitOptions {
    uint32_t unknown;
    uint8_t is_inline;
    uint8_t pad[3];
    const char* game_config;
};
static_assert(offsetof(ApiInitOptions, game_config) == 8);

// The synthetic key encoding is defined in synthetic_keys.h.
bool synthetic_guid(const GUID* guid) {
    return guid->Data2 == synthetic::kData2 && guid->Data3 == synthetic::kData3 &&
           std::memcmp(guid->Data4, synthetic::kData4, sizeof(synthetic::kData4)) == 0;
}

void format_guid(char* dst, size_t cap, const GUID* guid) {
    std::snprintf(dst, cap, "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                  static_cast<unsigned long>(guid->Data1), static_cast<unsigned>(guid->Data2),
                  static_cast<unsigned>(guid->Data3), guid->Data4[0], guid->Data4[1], guid->Data4[2],
                  guid->Data4[3], guid->Data4[4], guid->Data4[5], guid->Data4[6], guid->Data4[7]);
}

bool utf8_continuation(unsigned char c) { return (c & 0xC0) == 0x80; }

/* Byte length of one well-formed UTF-8 character at s, or 0 if s is not one. */
size_t utf8_len(const unsigned char* s) {
    const unsigned char c = s[0];
    size_t len = 0;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) len = 2;
    else if (c == 0xE0 || (c >= 0xE1 && c <= 0xEC) || c == 0xED || (c >= 0xEE && c <= 0xEF)) len = 3;
    else if (c == 0xF0 || (c >= 0xF1 && c <= 0xF3) || c == 0xF4) len = 4;
    else return 0;
    for (size_t i = 1; i < len; ++i) {
        if (s[i] == 0 || !utf8_continuation(s[i])) return 0;
    }
    if (c == 0xE0 && s[1] < 0xA0) return 0;
    if (c == 0xED && s[1] > 0x9F) return 0;
    if (c == 0xF0 && s[1] < 0x90) return 0;
    if (c == 0xF4 && s[1] > 0x8F) return 0;
    return len;
}

/*
 * Append src as JSON string content and valid UTF-8.
 * A quote or backslash is escaped. Bytes below 0x20 and an invalid UTF-8
 * byte are written as \u00XX, which stays ASCII. A character that does not
 * fit is left out, so a multi-byte sequence is never split.
 */
void append_escaped(char* dst, size_t cap, size_t* used, const char* src) {
    size_t u = *used;
    if (!src) src = "(null)";
    const auto* p = reinterpret_cast<const unsigned char*>(src);
    while (*p) {
        auto fits = [&](size_t n) { return u + n < cap; };
        const unsigned char c = *p;
        if (c < 0x20 || c == 0x7F) {
            if (!fits(6)) break;
            u += static_cast<size_t>(std::snprintf(dst + u, cap - u, "\\u%04X", c));
            ++p;
            continue;
        }
        if (c == '"' || c == '\\') {
            if (!fits(2)) break;
            dst[u++] = '\\';
            dst[u++] = static_cast<char>(c);
            ++p;
            continue;
        }
        const size_t len = c < 0x80 ? 1 : utf8_len(p);
        if (len == 0) {
            if (!fits(6)) break;
            u += static_cast<size_t>(std::snprintf(dst + u, cap - u, "\\u%04X", c));
            ++p;
            continue;
        }
        if (!fits(len)) break;
        std::memcpy(dst + u, p, len);
        u += len;
        p += len;
    }
    if (u < cap) dst[u] = '\0';
    else if (cap) dst[cap - 1] = '\0';
    *used = u < cap ? u : cap - 1;
}

HRESULT check_loader_versions(uint32_t gdk_ver, uint32_t gs_ver, const char* event) {
    if (gdk_ver == 0 || gs_ver == 0) {
        bx_log_emit(BX_LOG_WARN, "xgameruntime", event, "invalid_args");
        return E_INVALIDARG;
    }
    return S_OK;
}

} // namespace

namespace bx::gdk {

HRESULT ensure_directory(const wchar_t* path) {
    if (CreateDirectoryW(path, nullptr)) return S_OK;
    const auto error = GetLastError();
    if (error != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(error);

    const auto attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
    if ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
        return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
    }
    return S_OK;
}

uint64_t fnv1a(const wchar_t* text) {
    uint64_t hash = 14695981039346656037ULL;
    for (auto* ch = text; *ch; ++ch) {
        hash ^= static_cast<uint16_t>(*ch);
        hash *= 1099511628211ULL;
    }
    return hash;
}

HRESULT executable_path(wchar_t (&path)[MAX_PATH]) {
    const wchar_t* name = nullptr;
    return executable_name(path, name);
}

HRESULT title_storage_directory(wchar_t (&path)[MAX_PATH]) {
    const auto hr = storage_path(path);
    return FAILED(hr) ? hr : create_storage(path);
}

uint32_t active_runtime_generation() {
    std::lock_guard lock(state_mutex);
    return runtime_refs ? runtime_generation : 0;
}

bool is_valid_user(void* user) {
    std::lock_guard lock(state_mutex);
    return runtime_refs && users.contains(user);
}

HRESULT begin_async_op(void* block, std::unique_ptr<AsyncOp> op) {
    if (!op) return E_OUTOFMEMORY;
    return begin(static_cast<AsyncBlock*>(block), Operation::custom, nullptr, std::move(op));
}

HRESULT consume_async_op(void* block, uint32_t kind, const std::function<HRESULT(AsyncOp&)>& consume) {
    auto* async = static_cast<AsyncBlock*>(block);
    std::lock_guard lock(state_mutex);
    AsyncState state{};
    const auto hr = check_result(async, Operation::custom, state);
    if (FAILED(hr)) return hr;
    const auto found = finished_ops.find(state.sequence);
    if (found == finished_ops.end() || found->second->kind() != kind) return illegal_method_call;

    const auto result = consume(*found->second);
    if (SUCCEEDED(result)) {
        finished_ops.erase(found);
        state.result_consumed = true;
        write_state(async, state);
    }
    return result;
}

} // namespace bx::gdk

extern "C" {

HRESULT WINAPI XGameRuntimeInitialize() {
    std::lock_guard lock(state_mutex);
    if (!runtime_refs++) ++runtime_generation;
    return S_OK;
}

HRESULT WINAPI XGameRuntimeInitializeWithOptions(const RuntimeOptions* options) {
    if (!options) return E_POINTER;
    if (options->config_source > 2 || (options->config_source == 0) != (options->config == nullptr)) {
        return E_INVALIDARG;
    }
    if (options->config_source != 0) {
        BX_STUB_LOG("xgameruntime.dll", "XGameRuntimeInitializeWithOptions");
        return E_NOTIMPL;
    }
    return XGameRuntimeInitialize();
}

void WINAPI XGameRuntimeUninitialize() {
    std::lock_guard lock(state_mutex);
    release_runtime_ref();
}

HRESULT WINAPI XAsyncGetStatus(AsyncBlock* block, bool wait) {
    if (!block) return E_POINTER;
    std::unique_lock lock(state_mutex);
    const auto state = read_state(block);
    if (state.owner != block) return E_INVALIDARG;
    if (!wait) return state.status;

    // A callback can recycle the same block before this waiter wakes up.
    StatusWaiter waiter{state.sequence, state.status, state.callback_pending, status_waiters};
    status_waiters = &waiter;
    const auto caller = GetCurrentThreadId();
    state_changed.wait(lock, [&] {
        return waiter.status != E_PENDING && !waiter.callback_pending &&
               !callback_running(waiter.sequence, caller);
    });
    auto** link = &status_waiters;
    while (*link != &waiter) link = &(*link)->next;
    *link = waiter.next;
    return waiter.status;
}

HRESULT WINAPI XAsyncGetResultSize(AsyncBlock* block, size_t* size) {
    if (!size) return E_POINTER;
    *size = 0;
    if (!block) return E_POINTER;
    std::lock_guard lock(state_mutex);
    const auto state = read_state(block);
    if (state.owner != block || state.result_consumed) return illegal_method_call;
    if (SUCCEEDED(state.status)) {
        switch (state.operation) {
            case Operation::add_user: *size = sizeof(void*); break;
            case Operation::game_license: *size = sizeof(GameLicense); break;
            case Operation::custom: {
                const auto found = finished_ops.find(state.sequence);
                if (found == finished_ops.end()) return illegal_method_call;
                *size = found->second->result_size();
                break;
            }
            case Operation::provider: {
                // A call without payload is forgotten when it completes (size 0).
                const auto found = provider_calls.find(state.sequence);
                *size = found == provider_calls.end() ? 0 : provider_required_size(*found->second);
                break;
            }
        }
    }
    return state.status;
}

void WINAPI XAsyncCancel(AsyncBlock* block) {
    if (!block) return;
    std::shared_ptr<ProviderCall> call;
    {
        std::lock_guard lock(state_mutex);
        auto state = read_state(block);
        if (state.owner == block && state.status == E_PENDING) {
            state.cancel_requested = true;
            write_state(block, state);
            if (state.operation == Operation::provider) call = find_provider_call(block);
        }
    }
    // A provider cancels its own work and reports it with XAsyncComplete(E_ABORT).
    if (call) cancel_provider_call(call);
}

// Not exported: XAsyncBegin, XAsyncSchedule, XAsyncComplete and XAsyncGetResult are reached
// through IXGameRuntimeCore slots 7, 9, 10 and 11 (com_dispatch.cpp).
HRESULT WINAPI XAsyncBegin(AsyncBlock* block, void* context, const void* identity, const char* /*name*/,
                           ProviderFn provider) {
    if (!block || !provider) return E_INVALIDARG;
    const auto queue = acquire_queue(block->queue);
    if (!queue) return block->queue ? E_HANDLE : E_OUTOFMEMORY;
    std::shared_ptr<ProviderCall> call;
    try {
        call = std::make_shared<ProviderCall>();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    call->provider = provider;
    call->data = {block, 0, nullptr, context};
    call->identity = identity;
    call->queue = queue;
    if (block->callback) {
        call->completion.reset(new (std::nothrow) CompletionTask(block));
        if (!call->completion) return E_OUTOFMEMORY;
    }
    {
        std::lock_guard lock(state_mutex);
        if (!runtime_refs) return runtime_not_initialized;
        const auto previous = read_state(block);
        if (previous.owner == block &&
            (previous.status == E_PENDING || previous.callback_pending ||
             callback_running(previous.sequence, GetCurrentThreadId()))) {
            return illegal_method_call;
        }
        if (previous.owner == block) {
            finished_ops.erase(previous.sequence);
            provider_calls.erase(previous.sequence);
        }
        call->sequence = next_operation++;
        try {
            provider_calls[call->sequence] = call;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        write_state(block, {block, call->sequence, E_PENDING, Operation::provider, runtime_generation, false,
                            block->callback != nullptr, false, false});
    }
    const HRESULT hr = provider(kProviderBegin, &call->data);
    if (FAILED(hr)) {
        // The call did not start: the block reports the failure, no completion callback runs.
        {
            std::lock_guard lock(state_mutex);
            auto state = read_state(block);
            if (state.owner == block && state.sequence == call->sequence && !call->completed) {
                call->completed = true;
                call->cleaned = true;
                state.status = hr;
                state.callback_pending = false;
                state.result_consumed = true;
                write_state(block, state);
            }
            provider_calls.erase(call->sequence);
        }
        provider(kProviderCleanup, &call->data);
        return hr;
    }
    return S_OK;
}

HRESULT WINAPI XAsyncSchedule(AsyncBlock* block, uint32_t delay_ms) {
    if (!block) return E_INVALIDARG;
    std::shared_ptr<ProviderCall> call;
    QueueRef queue;
    {
        std::lock_guard lock(state_mutex);
        call = find_provider_call(block);
        if (!call) return E_INVALIDARG;
        if (call->completed) return illegal_method_call;
        queue = call->queue;
    }
    auto task = std::unique_ptr<Task>(new (std::nothrow) ProviderWorkTask(call));
    if (!task) return E_OUTOFMEMORY;
    task->due_ms = delay_ms == 0 ? 0 : GetTickCount64() + delay_ms;
    return submit(queue, Port::work, std::move(task)) ? S_OK : E_ABORT;
}

void WINAPI XAsyncComplete(AsyncBlock* block, HRESULT result, size_t required) {
    if (!block) return;
    std::shared_ptr<ProviderCall> call;
    {
        std::lock_guard lock(state_mutex);
        call = find_provider_call(block);
    }
    if (call) complete_provider_call(call, result, required);
}

HRESULT WINAPI XAsyncGetResult(AsyncBlock* block, const void* identity, size_t size, void* buffer, size_t* used) {
    if (used) *used = 0;
    if (!block) return E_INVALIDARG;
    std::shared_ptr<ProviderCall> call;
    size_t required = 0;
    {
        std::lock_guard lock(state_mutex);
        auto state = read_state(block);
        if (state.owner != block) return E_INVALIDARG;
        if (state.status == E_PENDING) return E_PENDING;
        if (state.operation != Operation::provider || state.result_consumed) return illegal_method_call;
        const auto found = provider_calls.find(state.sequence);
        if (found == provider_calls.end()) {
            // Completed without payload, so the call was released at completion. (The identity
            // check needs the call, so it applies only to calls with a payload.)
            return FAILED(state.status) ? state.status : kNotSupported;
        }
        call = found->second;
        // An identity given to XAsyncBegin must be given again here.
        if (call->identity && call->identity != identity) return E_INVALIDARG;
        if (FAILED(state.status)) return state.status;
        if (call->required == 0) return kNotSupported;
        if (!buffer) return E_INVALIDARG;
        if (size < call->required) return insufficient_buffer;
        required = call->required;
        // Taken now, so a second XAsyncGetResult cannot read the payload again.
        state.result_consumed = true;
        write_state(block, state);
        provider_calls.erase(found);
    }
    call->data.buffer = buffer;
    call->data.bufferSize = size;
    const HRESULT hr = call->provider(kProviderGetResult, &call->data);
    call->data.buffer = nullptr;
    call->data.bufferSize = 0;
    call->provider(kProviderCleanup, &call->data);
    if (SUCCEEDED(hr) && used) *used = required;
    return hr;
}

HRESULT WINAPI XUserAddAsync(uint32_t options, AsyncBlock* block) {
    if (options & ~7u) return E_INVALIDARG;
    return begin(block, Operation::add_user);
}

HRESULT WINAPI XUserAddResult(AsyncBlock* block, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    std::lock_guard lock(state_mutex);
    AsyncState state{};
    const auto hr = check_result(block, Operation::add_user, state);
    if (FAILED(hr)) return hr;

    const auto result = create_handle(users, out);
    if (SUCCEEDED(result)) {
        state.result_consumed = true;
        write_state(block, state);
    }
    return result;
}

// Not exported: XUserDuplicateHandle is reached through IXUser (com_dispatch.cpp). A duplicate is
// a new handle to the same (single, offline) user; each handle is closed separately.
HRESULT WINAPI bx_xuser_duplicate_handle(void* user, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    std::lock_guard lock(state_mutex);
    if (!users.contains(user)) return runtime_invalid_handle;
    return create_handle(users, out);
}

bool WINAPI bx_xuser_is_handle(void* user) {
    std::lock_guard lock(state_mutex);
    return users.contains(user);
}

// The one offline user's ids: its Xbox user id (XUserGetId) and its local id (XUserGetLocalId).
// Every handle to that user, duplicates included, reports the same two ids.
constexpr uint64_t kOfflineUserId = 0x0009000000000001ULL;
constexpr uint64_t kOfflineLocalId = 1;
// XGameErr.h: E_GAMEUSER_USER_NOT_FOUND, "User matching the id was not found".
constexpr HRESULT kUserNotFound = static_cast<HRESULT>(0x89245104L);

// Not exported: reached through IXUser slot 9.
HRESULT WINAPI bx_xuser_get_local_id(void* user, uint64_t* local_id) {
    if (!local_id) return E_POINTER;
    std::lock_guard lock(state_mutex);
    if (!users.contains(user)) return runtime_invalid_handle;
    *local_id = kOfflineLocalId;
    return S_OK;
}

// Not exported: XUserFindUserByLocalId (IXUser slot 10) and XUserFindUserById (slot 12). A
// user is found while the title holds a handle to it; the result is a new handle, which the
// title closes on its own. The not-found codes are the documented ones: ERROR_NOT_FOUND for a
// local id (XUserFindUserByLocalId page), E_GAMEUSER_USER_NOT_FOUND for an id.
HRESULT WINAPI bx_xuser_find(bool by_local_id, uint64_t value, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    std::lock_guard lock(state_mutex);
    if (!runtime_refs) return runtime_not_initialized;
    const bool match = !users.empty() && value == (by_local_id ? kOfflineLocalId : kOfflineUserId);
    if (!match) return by_local_id ? HRESULT_FROM_WIN32(ERROR_NOT_FOUND) : kUserNotFound;
    return create_handle(users, out);
}

// Not exported: whether store is an open XStoreContextHandle.
bool WINAPI bx_xstore_is_context(void* store) {
    std::lock_guard lock(state_mutex);
    return runtime_refs && stores.contains(store);
}

void WINAPI XUserCloseHandle(void* user) {
    std::lock_guard lock(state_mutex);
    users.erase(user);
}

HRESULT WINAPI XUserGetId(void* user, uint64_t* id) {
    if (!id) return E_POINTER;
    std::lock_guard lock(state_mutex);
    if (!users.contains(user)) return runtime_invalid_handle;
    *id = kOfflineUserId;
    return S_OK;
}

HRESULT WINAPI XUserGetGamertag(void* user, uint32_t component, size_t size, char* out, size_t* used) {
    std::lock_guard lock(state_mutex);
    if (!users.contains(user)) return runtime_invalid_handle;
    if (component > 3) return E_INVALIDARG;
    return copy_text(component == 2 ? "" : "BetterXenLocal", size, out, used);
}

HRESULT WINAPI XStoreCreateContext(void* user, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    std::lock_guard lock(state_mutex);
    if (!runtime_refs) return runtime_not_initialized;
    if (user && !users.contains(user)) return runtime_invalid_handle;
    return create_handle(stores, out);
}

void WINAPI XStoreCloseContextHandle(void* store) {
    std::lock_guard lock(state_mutex);
    stores.erase(store);
}

HRESULT WINAPI XStoreQueryGameLicenseAsync(void* store, AsyncBlock* block) {
    return begin(block, Operation::game_license, store);
}

HRESULT WINAPI XStoreQueryGameLicenseResult(AsyncBlock* block, GameLicense* out) {
    if (!out) return E_POINTER;
    std::lock_guard lock(state_mutex);
    AsyncState state{};
    const auto hr = check_result(block, Operation::game_license, state);
    if (FAILED(hr)) return hr;

    std::memset(out, 0, sizeof(*out));
    if (state.entitled) {
        constexpr char sku[] = "BXTEST000001/0001";
        static_assert(sizeof(sku) <= sizeof(out->store_sku_id));
        std::memcpy(out->store_sku_id, sku, sizeof(sku));
        out->active = true;
        out->expiration_date = INT64_MAX;
    }
    state.result_consumed = true;
    write_state(block, state);
    return S_OK;
}

HRESULT WINAPI XSystemGetConsoleId(size_t size, char* out, size_t* used) {
    constexpr char id[39] = "00000000.00000000.00000000.00000000.00";
    if (used) *used = 0;
    if (!out) return E_POINTER;
    if (size < sizeof(id)) return insufficient_buffer;
    std::memcpy(out, id, sizeof(id));
    if (used) *used = sizeof(id);
    return S_OK;
}

uint32_t WINAPI XSystemGetDeviceType() {
    const auto* config = bx_get_runtime_config();
    return config && config->profile == BX_PROFILE_ANACONDA ? 7u : 6u;
}

HRESULT WINAPI XSystemGetXboxLiveSandboxId(size_t size, char* out, size_t* used) {
    return copy_text("RETAIL", size, out, used);
}

HRESULT WINAPI XPersistentLocalStorageGetPathSize(size_t* size) {
    if (!size) return E_POINTER;
    *size = 0;
    wchar_t path[MAX_PATH];
    const auto hr = storage_path(path);
    if (FAILED(hr)) return hr;
    const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, nullptr, 0, nullptr, nullptr);
    if (!bytes) return HRESULT_FROM_WIN32(GetLastError());
    *size = static_cast<size_t>(bytes);
    return S_OK;
}

HRESULT WINAPI XPersistentLocalStorageGetPath(size_t size, char* out, size_t* used) {
    if (used) *used = 0;
    if (!out) return E_POINTER;
    size_t required;
    auto hr = XPersistentLocalStorageGetPathSize(&required);
    if (FAILED(hr)) return hr;
    if (size < required) return insufficient_buffer;

    wchar_t path[MAX_PATH];
    hr = storage_path(path);
    if (FAILED(hr)) return hr;
    hr = create_storage(path);
    if (FAILED(hr)) return hr;

    const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, out,
                                           static_cast<int>(required), nullptr, nullptr);
    if (!bytes) return HRESULT_FROM_WIN32(GetLastError());
    if (used) *used = static_cast<size_t>(bytes);
    return S_OK;
}

HRESULT WINAPI XPersistentLocalStorageGetSpaceInfo(SpaceInfo* out) {
    if (!out) return E_POINTER;
    wchar_t path[MAX_PATH];
    auto hr = storage_path(path);
    if (FAILED(hr)) return hr;
    hr = create_storage(path);
    if (FAILED(hr)) return hr;

    ULARGE_INTEGER available, total, free;
    if (!GetDiskFreeSpaceExW(path, &available, &total, &free)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    // The bottle shares its volume with other data and has no title storage quota.
    *out = {available.QuadPart, free.QuadPart,
            total.QuadPart >= free.QuadPart ? total.QuadPart - free.QuadPart : 0, total.QuadPart};
    return S_OK;
}

#define OFFLINE_STUB(symbol, args) \
    HRESULT WINAPI symbol args { BX_STUB_LOG("xgameruntime.dll", #symbol); return E_NOTIMPL; }

OFFLINE_STUB(XUserGetTokenAndSignatureAsync, (void*, uint32_t, const char*, const char*, size_t, const void*, size_t, const void*, AsyncBlock*))
OFFLINE_STUB(XUserGetTokenAndSignatureResultSize, (AsyncBlock*, size_t*))
OFFLINE_STUB(XUserGetTokenAndSignatureResult, (AsyncBlock*, size_t, void*, void**, size_t*))
OFFLINE_STUB(XUserResolvePrivilegeWithUiAsync, (void*, uint32_t, uint32_t, AsyncBlock*))
OFFLINE_STUB(XUserResolvePrivilegeWithUiResult, (AsyncBlock*))
// The XStore, XGameUi and XNetworking exports are in com_dispatch.cpp (#775).

#undef OFFLINE_STUB

HRESULT WINAPI XTaskQueueCreate(bx::gdk::DispatchMode, bx::gdk::DispatchMode, void**);
void WINAPI XTaskQueueCloseHandle(void*);
bool WINAPI XTaskQueueDispatch(void*, bx::gdk::Port, uint32_t);
HRESULT WINAPI XTaskQueueSubmitCallback(void*, bx::gdk::Port, void*, void (CALLBACK*)(void*, bool));
HRESULT WINAPI XTaskQueueSubmitDelayedCallback(void*, bx::gdk::Port, uint32_t, void*,
                                                           void (CALLBACK*)(void*, bool));
bool WINAPI XTaskQueueGetCurrentProcessTaskQueue(void**);

HRESULT WINAPI InitializeApiImpl(uint32_t gdk_ver, uint32_t gs_ver) {
    const auto hr = check_loader_versions(gdk_ver, gs_ver, "InitializeApiImpl");
    return FAILED(hr) ? hr : XGameRuntimeInitialize();
}

HRESULT WINAPI InitializeApiImplEx(uint32_t gdk_ver, uint32_t gs_ver, char /*mode*/) {
    const auto hr = check_loader_versions(gdk_ver, gs_ver, "InitializeApiImplEx");
    return FAILED(hr) ? hr : XGameRuntimeInitialize();
}

HRESULT WINAPI InitializeApiImplEx2(uint32_t gdk_ver, uint32_t gs_ver, char /*mode*/, const ApiInitOptions* options) {
    const auto hr = check_loader_versions(gdk_ver, gs_ver, "InitializeApiImplEx2");
    if (FAILED(hr)) return hr;
    if (options && options->is_inline && !options->game_config) {
        bx_log_emit(BX_LOG_WARN, "xgameruntime", "InitializeApiImplEx2", "invalid_args");
        return E_INVALIDARG;
    }
    // Custom game config is the same unimplemented path as XGameRuntimeInitializeWithOptions.
    if (options && (options->is_inline || options->game_config)) {
        BX_STUB_LOG("xgameruntime.dll", "InitializeApiImplEx2");
        return E_NOTIMPL;
    }
    return XGameRuntimeInitialize();
}

HRESULT WINAPI UninitializeApiImpl() {
    bool released;
    {
        std::lock_guard lock(state_mutex);
        released = release_runtime_ref();
    }
    if (!released) {
        bx_log_emit(BX_LOG_WARN, "xgameruntime", "UninitializeApiImpl", "not_initialized");
        return runtime_not_initialized;
    }
    return S_OK;
}

void WINAPI XErrorReport(HRESULT hr, const char* message) {
    char detail[480];
    const auto prefix = std::snprintf(detail, sizeof(detail), "hr=0x%08lX msg=",
                                      static_cast<unsigned long>(static_cast<uint32_t>(hr)));
    size_t used = prefix > 0 ? static_cast<size_t>(prefix) : 0;
    if (used >= sizeof(detail)) used = sizeof(detail) - 1;
    append_escaped(detail, sizeof(detail), &used, message);
    bx_log_emit(BX_LOG_ERROR, "xgameruntime", "XErrorReport", detail);
}

struct TaskQueueDispatch {
    decltype(&XTaskQueueCreate) create;
    decltype(&XTaskQueueCloseHandle) close_handle;
    decltype(&XTaskQueueDispatch) dispatch;
    decltype(&XTaskQueueSubmitCallback) submit;
    decltype(&XTaskQueueGetCurrentProcessTaskQueue) current;
};
struct AsyncDispatch {
    decltype(&XAsyncGetStatus) get_status;
    decltype(&XAsyncGetResultSize) get_result_size;
    decltype(&XAsyncCancel) cancel;
};
struct UserDispatch {
    decltype(&XUserAddAsync) add_async;
    decltype(&XUserAddResult) add_result;
    decltype(&XUserGetId) get_id;
    decltype(&XUserGetGamertag) get_gamertag;
};
struct StoreDispatch {
    decltype(&XStoreCreateContext) create_context;
    decltype(&XStoreQueryGameLicenseAsync) query_license_async;
    decltype(&XStoreQueryGameLicenseResult) query_license_result;
};
struct SystemDispatch {
    decltype(&XSystemGetDeviceType) get_device_type;
    decltype(&XSystemGetConsoleId) get_console_id;
    decltype(&XSystemGetXboxLiveSandboxId) get_sandbox_id;
};
struct StorageDispatch {
    decltype(&XPersistentLocalStorageGetPathSize) get_path_size;
    decltype(&XPersistentLocalStorageGetPath) get_path;
    decltype(&XPersistentLocalStorageGetSpaceInfo) get_space_info;
};

const TaskQueueDispatch task_queue_api{&XTaskQueueCreate, &XTaskQueueCloseHandle, &XTaskQueueDispatch,
                                       &XTaskQueueSubmitCallback, &XTaskQueueGetCurrentProcessTaskQueue};
const AsyncDispatch async_api{&XAsyncGetStatus, &XAsyncGetResultSize, &XAsyncCancel};
const UserDispatch user_api{&XUserAddAsync, &XUserAddResult, &XUserGetId, &XUserGetGamertag};
const StoreDispatch store_api{&XStoreCreateContext, &XStoreQueryGameLicenseAsync, &XStoreQueryGameLicenseResult};
const SystemDispatch system_api{&XSystemGetDeviceType, &XSystemGetConsoleId, &XSystemGetXboxLiveSandboxId};
const StorageDispatch storage_api{&XPersistentLocalStorageGetPathSize, &XPersistentLocalStorageGetPath,
                                  &XPersistentLocalStorageGetSpaceInfo};

struct Family {
    uint32_t clsid;
    uint32_t iid;
    const char* name;
    const void* table;
    bool com;  // table is a COM object, so IID_IUnknown also reaches it
};

// Synthetic BetterXen dispatch keys, not Microsoft CLSIDs. All keys and the COM slot
// orders live in synthetic_keys.h.
const Family families[] = {
    {synthetic::kTaskQueue.clsid, synthetic::kTaskQueue.iid, "xtaskqueue", &task_queue_api, false},
    {synthetic::kAsync.clsid, synthetic::kAsync.iid, "xasync", &async_api, false},
    {synthetic::kUser.clsid, synthetic::kUser.iid, "xuser", &user_api, false},
    {synthetic::kStore.clsid, synthetic::kStore.iid, "xstore", &store_api, false},
    {synthetic::kSystem.clsid, synthetic::kSystem.iid, "xsystem", &system_api, false},
    {synthetic::kPersistentLocalStorage.clsid, synthetic::kPersistentLocalStorage.iid, "xpersistentlocalstorage",
     &storage_api, false},
    {synthetic::kGameSave.clsid, synthetic::kGameSave.iid, "xgamesave", bx::gdk::game_save_object, true},
    {synthetic::kPackage.clsid, synthetic::kPackage.iid, "xpackage", bx::gdk::package_object, true},
};

const Family* find_family(const GUID* clsid) {
    if (!synthetic_guid(clsid)) return nullptr;
    for (const auto& family : families) {
        if (clsid->Data1 == family.clsid) return &family;
    }
    return nullptr;
}

HRESULT WINAPI QueryApiImpl(const GUID* clsid, const GUID* iid, void** out) {
    if (!out) {
        bx_log_emit(BX_LOG_WARN, "xgameruntime", "QueryApiImpl", "invalid_args");
        return E_POINTER;
    }
    *out = nullptr;
    if (!clsid || !iid) {
        bx_log_emit(BX_LOG_WARN, "xgameruntime", "QueryApiImpl", "invalid_args");
        return E_INVALIDARG;
    }
    if (!runtime_active()) {
        bx_log_emit(BX_LOG_WARN, "xgameruntime", "QueryApiImpl", "not_initialized");
        return runtime_not_initialized;
    }

    bool public_clsid_known = false;
    if (bx::gdk::query_public_gdk_interface(clsid, iid, out, &public_clsid_known)) {
        return S_OK;
    }

    const auto* family = find_family(clsid);
    if (family && ((synthetic_guid(iid) && iid->Data1 == family->iid) ||
                   (family->com && IsEqualGUID(*iid, bx::gdk::kIUnknownIid)))) {
        *out = const_cast<void*>(family->table);
        char detail[64];
        std::snprintf(detail, sizeof(detail), "dispatch family=%s", family->name);
        bx_log_emit(BX_LOG_INFO, "xgameruntime", "QueryApiImpl", detail);
        return S_OK;
    }

    char clsid_text[48], iid_text[48], detail[192], symbol[160];
    format_guid(clsid_text, sizeof(clsid_text), clsid);
    format_guid(iid_text, sizeof(iid_text), iid);
    std::snprintf(symbol, sizeof(symbol), "QueryApiImpl(%s/%s)", clsid_text, iid_text);
    if (family) {
        std::snprintf(detail, sizeof(detail), "iid_mismatch family=%s clsid=%s iid=%s", family->name, clsid_text,
                      iid_text);
    } else if (public_clsid_known) {
        std::snprintf(detail, sizeof(detail), "public_iid_mismatch clsid=%s iid=%s", clsid_text, iid_text);
    } else {
        std::snprintf(detail, sizeof(detail), "unsupported clsid=%s iid=%s", clsid_text, iid_text);
    }
    bx_log_emit(BX_LOG_WARN, "xgameruntime", "QueryApiImpl", detail);
    BX_STUB_LOG("xgameruntime.dll", symbol);
    return E_NOINTERFACE;
}

} // extern "C"
