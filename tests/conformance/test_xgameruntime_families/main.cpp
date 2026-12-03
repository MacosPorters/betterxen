// Accessibility, launcher, app capture and game event families through QueryApiImpl (#775).
//
// This fixture declares its own copies of the keys, slot numbers and structure layouts
// instead of including the shim's sources, so a mistake there fails here. Which key and which
// slot each public function uses was read from the authorized console runtime library, where
// every public function asks QueryApiImpl for one class and interface id and calls one slot.
// Signatures and layouts follow the public GDK headers (XAccessibility.h,
// XSpeechSynthesizer.h, XLauncher.h, XDisplay.h, XAppCapture.h, XGameEvent.h); behaviour
// follows their reference pages:
// - XClosedCaptionGetProperties succeeds only while closed captions are enabled, which the
//   title flags with XClosedCaptionSetEnabled.
// - XSpeechSynthesizerEnumerateInstalledVoices calls the callback once per installed voice.
// - XLaunchUri returns E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER when no app handles the URI.
// - XDisplayCloseTimeoutDeferralHandle returns nothing.
// Offline choices (no voices installed, app capture refused) are BetterXen's, and are checked
// only as "fails and clears its outputs".
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

#define CHECK(expr) do { \
    if (!(expr)) { std::fprintf(stderr, "FAIL: test_xgameruntime_families line %d: %s\n", __LINE__, #expr); std::exit(1); } \
} while (false)

extern "C" {
HRESULT WINAPI XGameRuntimeInitialize();
void WINAPI XGameRuntimeUninitialize();
HRESULT WINAPI QueryApiImpl(const GUID*, const GUID*, void**);
}

const GUID kIUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID kAccessibilityClsid = {0x3E241977, 0x6237, 0x41E9, {0x85, 0x59, 0x10, 0x2C, 0x2D, 0x99, 0x83, 0xF1}};
const GUID kAccessibilityIid = {0xD722B373, 0x8C4D, 0x4692, {0x9E, 0x51, 0xD6, 0xAD, 0x9B, 0x37, 0xAA, 0x7D}};
const GUID kLauncher = {0x1B339674, 0x328D, 0x4283, {0xA2, 0x00, 0x31, 0x71, 0xF1, 0x8D, 0x36, 0x39}};
const GUID kAppCaptureClsid = {0xA4F1AEE2, 0x4BF1, 0x4485, {0xB0, 0x08, 0xA7, 0xC2, 0x6D, 0x52, 0xAC, 0x27}};
const GUID kAppCaptureIid = {0x22E672D7, 0xB4E3, 0x406C, {0xBD, 0x50, 0x8F, 0x0D, 0x25, 0x23, 0x6F, 0x9E}};
const GUID kGameEvent = {0xBBFBDCC7, 0xBFE7, 0x409B, {0xA5, 0xCA, 0xED, 0xF0, 0x54, 0x96, 0x0B, 0x4D}};

constexpr HRESULT kNoPackageIdentifier = static_cast<HRESULT>(0x89245208L);  // XGameErr.h

// XAccessibility.h
struct ClosedCaptionProperties {
    uint32_t background, font, window;   // XColor
    uint32_t edge, style;
    float scale;
    bool enabled;
};
static_assert(sizeof(ClosedCaptionProperties) == 28);

// XAppCapture.h
struct ScreenshotResult {
    char local_id[250];
    uint16_t formats;
};
struct VideoCaptureSettings {
    uint32_t width, height;
    uint64_t max_duration;
    uint8_t encoding, color;
    bool allowed;
};
static_assert(sizeof(VideoCaptureSettings) == 24);

template <typename F>
F slot(void* api, size_t index) {
    return reinterpret_cast<F>((*static_cast<void***>(api))[index]);
}

void* query(const GUID& clsid, const GUID& iid) {
    void* api = nullptr;
    CHECK(QueryApiImpl(&clsid, &iid, &api) == S_OK && api);
    void* again = nullptr;
    CHECK(QueryApiImpl(&clsid, &kIUnknown, &again) == S_OK && again == api);
    return api;
}

unsigned voice_callbacks = 0;
bool CALLBACK count_voice(const void*, void*) {
    ++voice_callbacks;
    return true;
}

void accessibility() {
    void* api = query(kAccessibilityClsid, kAccessibilityIid);
    auto cc_get = slot<HRESULT(WINAPI*)(void*, ClosedCaptionProperties*)>(api, 3);
    auto cc_set = slot<HRESULT(WINAPI*)(void*, bool)>(api, 4);
    auto hc_get = slot<HRESULT(WINAPI*)(void*, uint32_t*)>(api, 5);
    auto stt_position = slot<HRESULT(WINAPI*)(void*, uint32_t)>(api, 6);
    auto stt_send = slot<HRESULT(WINAPI*)(void*, const char*, const char*, uint32_t)>(api, 7);
    auto ss_enum = slot<HRESULT(WINAPI*)(void*, void*, bool (CALLBACK*)(const void*, void*))>(api, 8);
    auto ss_create = slot<HRESULT(WINAPI*)(void*, void**)>(api, 9);
    auto ss_close = slot<HRESULT(WINAPI*)(void*, void*)>(api, 10);
    auto ss_default = slot<HRESULT(WINAPI*)(void*, void*)>(api, 11);
    auto ss_text = slot<HRESULT(WINAPI*)(void*, void*, const char*, void**)>(api, 13);
    auto ss_size = slot<HRESULT(WINAPI*)(void*, void*, size_t*)>(api, 15);
    auto stt_begin = slot<HRESULT(WINAPI*)(void*, const char*, const char*, uint32_t, uint32_t*)>(api, 17);
    auto stt_update = slot<HRESULT(WINAPI*)(void*, uint32_t, const char*)>(api, 18);
    auto stt_finalize = slot<HRESULT(WINAPI*)(void*, uint32_t, const char*)>(api, 19);
    auto stt_cancel = slot<HRESULT(WINAPI*)(void*, uint32_t)>(api, 20);
    auto ss_ssml = slot<HRESULT(WINAPI*)(void*, void*, const char*, void**)>(api, 21);

    // Closed captions: refused until the title enables them, then reported enabled.
    ClosedCaptionProperties props;
    std::memset(&props, 0xA5, sizeof(props));
    CHECK(FAILED(cc_get(api, &props)));
    CHECK(cc_set(api, true) == S_OK);
    CHECK(cc_get(api, &props) == S_OK && props.enabled);
    CHECK(cc_set(api, false) == S_OK);
    CHECK(FAILED(cc_get(api, &props)));

    uint32_t mode = 0xFFFFFFFFu;
    CHECK(hc_get(api, &mode) == S_OK && mode == 0);   // XHighContrastMode::Off

    CHECK(stt_position(api, 0) == S_OK);    // BottomCenter
    CHECK(stt_send(api, "speaker", "text", 1) == S_OK);
    uint32_t hypothesis = 0;
    CHECK(stt_begin(api, "speaker", "hel", 0, &hypothesis) == S_OK);
    uint32_t second = 0;
    CHECK(stt_begin(api, "speaker", "x", 0, &second) == S_OK && second != hypothesis);
    CHECK(stt_update(api, hypothesis, "hello") == S_OK);
    CHECK(stt_finalize(api, hypothesis, "hello world") == S_OK);
    CHECK(stt_cancel(api, second) == S_OK);

    // Speech synthesis: the callback runs once per installed voice; with none, never.
    voice_callbacks = 0;
    CHECK(ss_enum(api, nullptr, &count_voice) == S_OK && voice_callbacks == 0);
    void* synth = nullptr;
    CHECK(ss_create(api, &synth) == S_OK && synth);
    CHECK(ss_default(api, synth) == S_OK);
    void* stream = reinterpret_cast<void*>(uintptr_t{0x1234});
    CHECK(FAILED(ss_text(api, synth, "hello", &stream)) && stream == nullptr);
    stream = reinterpret_cast<void*>(uintptr_t{0x1234});
    CHECK(FAILED(ss_ssml(api, synth, "<speak/>", &stream)) && stream == nullptr);
    size_t size = 77;
    CHECK(FAILED(ss_size(api, reinterpret_cast<void*>(uintptr_t{0x1234}), &size)) && size == 0);
    CHECK(ss_close(api, synth) == S_OK);
    CHECK(ss_close(api, nullptr) == S_OK);      // _In_opt_
    CHECK(FAILED(ss_default(api, synth)));      // closed
}

void launcher() {
    void* api = query(kLauncher, kLauncher);
    auto launch = slot<HRESULT(WINAPI*)(void*, void*, const char*)>(api, 3);
    auto acquire = slot<HRESULT(WINAPI*)(void*, void**)>(api, 4);
    auto close = slot<void(WINAPI*)(void*, void*)>(api, 5);

    CHECK(launch(api, nullptr, "ms-settings:privacy") == kNoPackageIdentifier);

    void* first = nullptr;
    void* second = nullptr;
    CHECK(acquire(api, &first) == S_OK && first);
    CHECK(acquire(api, &second) == S_OK && second && second != first);
    close(api, first);
    close(api, second);
}

void app_capture() {
    void* api = query(kAppCaptureClsid, kAppCaptureIid);
    auto screenshot = slot<HRESULT(WINAPI*)(void*, void*, ScreenshotResult*)>(api, 5);
    auto settings = slot<HRESULT(WINAPI*)(void*, VideoCaptureSettings*)>(api, 11);
    auto start_record = slot<HRESULT(WINAPI*)(void*, void*, uint32_t, char*)>(api, 15);

    ScreenshotResult shot;
    std::memset(&shot, 'x', sizeof(shot));
    CHECK(FAILED(screenshot(api, nullptr, &shot)) && shot.local_id[0] == '\0');
    VideoCaptureSettings video;
    std::memset(&video, 0xA5, sizeof(video));
    CHECK(FAILED(settings(api, &video)) && !video.allowed && video.width == 0);
    char local_id[16] = "stale";
    CHECK(FAILED(start_record(api, nullptr, sizeof(local_id), local_id)) && local_id[0] == '\0');
}

void game_event() {
    void* api = query(kGameEvent, kGameEvent);
    auto write = slot<HRESULT(WINAPI*)(void*, void*, const char*, const char*, const char*, const char*,
                                       const char*)>(api, 3);
    CHECK(write(api, nullptr, "00000000-0000-0000-0000-000000000000", "session", "Event", "{\"a\":1}",
                nullptr) == S_OK);
}

} // namespace

int main() {
    CHECK(XGameRuntimeInitialize() == S_OK);
    accessibility();
    launcher();
    app_capture();
    game_event();
    XGameRuntimeUninitialize();
    std::printf("test_xgameruntime_families: PASS\n");
    return 0;
}
