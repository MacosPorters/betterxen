/*
 * Console rectangle lists.
 *
 * The Xbox Series headers add primitive topologies PC Direct3D 12 does not have. A title draws
 * its full-screen passes with D3D_PRIMITIVE_TOPOLOGY_RECTLIST (17): three vertices per rectangle,
 * the fourth corner being v0 + v2 - v1, in pipelines whose topology type is
 * D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT (19). The host knows neither value. Passed through, the
 * pipeline is created anyway and the three vertices are drawn as one triangle: half of every
 * rectangle is missing and no error is reported.
 *
 * Here a rectangle list is drawn as triangle strips:
 *   - the pipeline's topology type becomes TRIANGLE when it is created (pipelines.cpp);
 *   - IASetPrimitiveTopology(RECTLIST) sets TRIANGLESTRIP on the host and is remembered;
 *   - a non-indexed draw builds four vertices per rectangle, in the order v1, v2, v0, v3 (which
 *     keeps the winding of v0, v1, v2), in a host upload buffer and draws them. The vertices are
 *     read from the title's memory behind vertex-buffer slot 0, and v3 is computed element by
 *     element from the pipeline's input layout.
 *
 * Limits, each logged as unimplemented when reached: indexed rectangle lists; layouts with
 * per-vertex elements outside slot 0; element formats other than 32-bit float and 8-bit
 * normalised (those elements take the third vertex's value). Quad lists, quad strips and line
 * loops are not emulated.
 */
#include "xbox_facade.h"
#include "title_memory.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

constexpr int kRectList = 17;   // D3D_PRIMITIVE_TOPOLOGY_RECTLIST (Xbox extension)

struct Element {
    DXGI_FORMAT format;
    UINT slot;
    UINT offset;
    bool per_vertex;
};

struct ListState {
    int topology = 0;                       // the title's last IASetPrimitiveTopology value
    D3D12_VERTEX_BUFFER_VIEW vb0{};         // the title's view of slot 0 (title address)
    ID3D12PipelineState* pipeline = nullptr;   // host pipeline bound, or nullptr
};

std::mutex g_lock;
std::unordered_map<const void*, ListState> g_lists;
std::unordered_map<const void*, std::vector<Element>> g_layouts;   // host pipeline -> input elements

bool readable(uint64_t address, uint64_t size) {
    return bx_title_memory_present(address, size);
}

/* Space for generated vertices: one upload buffer used as a ring. A position is reused after the
   ring wraps, which is 4 MiB of generated rectangles later; frames use a few hundred bytes. */
bool ring_place(ID3D12Device* device, const uint8_t* data, size_t size, D3D12_GPU_VIRTUAL_ADDRESS* address) {
    constexpr uint64_t kRing = 4ull << 20;
    static std::mutex lock;
    static ID3D12Resource* ring = nullptr;
    static uint8_t* mapped = nullptr;
    static uint64_t cursor = 0;
    if (size == 0 || size > kRing) return false;
    std::lock_guard<std::mutex> guard(lock);
    if (!ring) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kRing;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* created = nullptr;
        void* base = nullptr;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   __uuidof(ID3D12Resource), reinterpret_cast<void**>(&created))) ||
            !created) {
            return false;
        }
        if (FAILED(created->Map(0, nullptr, &base)) || !base) {
            created->Release();
            return false;
        }
        ring = created;
        mapped = static_cast<uint8_t*>(base);
    }
    const uint64_t aligned = (size + 15) & ~15ull;
    if (cursor + aligned > kRing) cursor = 0;
    std::memcpy(mapped + cursor, data, size);
    bx_title_copy_count(BxTitleCopy::RectList, size);
    *address = ring->GetGPUVirtualAddress() + cursor;
    cursor += aligned;
    return true;
}

void unimplemented(const char* what) { BX_STUB_LOG("d3d12_xs.dll", what); }

} // namespace

void bx_xbox_rect_pipeline_created(ID3D12PipelineState* host, const D3D12_INPUT_ELEMENT_DESC* elements, UINT count) {
    if (!host) return;
    std::vector<Element> layout;
    for (UINT i = 0; elements && i < count; ++i) {
        layout.push_back({elements[i].Format, elements[i].InputSlot, elements[i].AlignedByteOffset,
                          elements[i].InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA});
    }
    std::lock_guard<std::mutex> guard(g_lock);
    g_layouts[host] = std::move(layout);   // also replaces a released pipeline's entry at a reused address
}

D3D12_PRIMITIVE_TOPOLOGY bx_xbox_rect_note_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY topology) {
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_lists[list].topology = static_cast<int>(topology);
    }
    return static_cast<int>(topology) == kRectList ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : topology;
}

void bx_xbox_rect_note_vertex_buffers(ID3D12GraphicsCommandList* list, UINT start, UINT count,
                                      const D3D12_VERTEX_BUFFER_VIEW* views) {
    if (start != 0 || count == 0) return;
    std::lock_guard<std::mutex> guard(g_lock);
    g_lists[list].vb0 = views ? views[0] : D3D12_VERTEX_BUFFER_VIEW{};
}

void bx_xbox_rect_note_pipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* host) {
    std::lock_guard<std::mutex> guard(g_lock);
    g_lists[list].pipeline = host;
}

void bx_xbox_rect_list_reset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* host) {
    std::lock_guard<std::mutex> guard(g_lock);
    g_lists[list] = ListState{};
    g_lists[list].pipeline = host;
}

void bx_xbox_rect_list_forget(ID3D12GraphicsCommandList* list) {
    std::lock_guard<std::mutex> guard(g_lock);
    g_lists.erase(list);
}

bool bx_xbox_rect_list_bound(ID3D12GraphicsCommandList* list) {
    std::lock_guard<std::mutex> guard(g_lock);
    auto it = g_lists.find(list);
    return it != g_lists.end() && it->second.topology == kRectList;
}

/* True when the list's topology is the rectangle list: the draw was done here, or could not be
   and was logged as unimplemented. Either way the caller must not issue its own draw. */
bool bx_xbox_draw_rect_list(ID3D12GraphicsCommandList* list, UINT vertices, UINT instances, UINT first_vertex,
                            UINT first_instance) {
    ListState state;
    std::vector<Element> layout;
    bool have_layout = false;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        auto it = g_lists.find(list);
        if (it == g_lists.end() || it->second.topology != kRectList) return false;
        state = it->second;
        auto found = g_layouts.find(state.pipeline);
        if (found != g_layouts.end()) {
            layout = found->second;
            have_layout = true;
        }
    }
    const UINT stride = state.vb0.StrideInBytes;
    const UINT rects = vertices / 3;
    if (rects == 0) return true;
    if (!have_layout || !state.vb0.BufferLocation || stride == 0 || stride > 1024) {
        unimplemented("DrawInstanced(rectangle list without a known input layout or slot-0 vertex buffer)");
        return true;
    }
    for (const Element& e : layout) {
        if (e.per_vertex && e.slot != 0) {
            unimplemented("DrawInstanced(rectangle list with per-vertex elements outside slot 0)");
            return true;
        }
    }
    const uint64_t source = state.vb0.BufferLocation + static_cast<uint64_t>(first_vertex) * stride;
    if (!readable(source, static_cast<uint64_t>(rects) * 3 * stride)) {
        unimplemented("DrawInstanced(rectangle list whose vertices are not readable title memory)");
        return true;
    }
    std::vector<uint8_t> out(static_cast<size_t>(rects) * 4 * stride);
    for (UINT r = 0; r < rects; ++r) {
        const auto* v0 = reinterpret_cast<const uint8_t*>(source + static_cast<uint64_t>(3 * r) * stride);
        const uint8_t* v1 = v0 + stride;
        const uint8_t* v2 = v1 + stride;
        uint8_t* dst = &out[static_cast<size_t>(r) * 4 * stride];
        std::memcpy(dst, v1, stride);
        std::memcpy(dst + stride, v2, stride);
        std::memcpy(dst + 2 * stride, v0, stride);
        uint8_t* v3 = dst + 3 * stride;
        std::memcpy(v3, v2, stride);
        for (const Element& e : layout) {
            if (!e.per_vertex || e.offset >= stride) continue;
            unsigned floats = 0, bytes = 0;
            switch (e.format) {
            case DXGI_FORMAT_R32G32B32A32_FLOAT: floats = 4; break;
            case DXGI_FORMAT_R32G32B32_FLOAT: floats = 3; break;
            case DXGI_FORMAT_R32G32_FLOAT: floats = 2; break;
            case DXGI_FORMAT_R32_FLOAT: floats = 1; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM: bytes = 4; break;
            default: unimplemented("DrawInstanced(rectangle list element format; third vertex's value used)"); break;
            }
            for (unsigned i = 0; i < floats && e.offset + 4 * (i + 1) <= stride; ++i) {
                float a, b, c;
                std::memcpy(&a, v0 + e.offset + 4 * i, 4);
                std::memcpy(&b, v1 + e.offset + 4 * i, 4);
                std::memcpy(&c, v2 + e.offset + 4 * i, 4);
                const float d = a + c - b;
                std::memcpy(v3 + e.offset + 4 * i, &d, 4);
            }
            for (unsigned i = 0; i < bytes && e.offset + i < stride; ++i) {
                const int d = static_cast<int>(v0[e.offset + i]) + v2[e.offset + i] - v1[e.offset + i];
                v3[e.offset + i] = static_cast<uint8_t>(d < 0 ? 0 : d > 255 ? 255 : d);
            }
        }
    }
    ID3D12Device* device = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS placed = 0;
    const bool ok = SUCCEEDED(list->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) && device &&
                    ring_place(device, out.data(), out.size(), &placed);
    if (device) device->Release();
    if (!ok) {
        unimplemented("DrawInstanced(rectangle list: no host buffer for the generated vertices)");
        return true;
    }
    const D3D12_VERTEX_BUFFER_VIEW generated{placed, static_cast<UINT>(out.size()), stride};
    list->IASetVertexBuffers(0, 1, &generated);
    for (UINT r = 0; r < rects; ++r) list->DrawInstanced(4, instances, 4 * r, first_instance);
    // Put the title's own slot-0 binding back.
    D3D12_VERTEX_BUFFER_VIEW title = state.vb0;
    if (bx_xbox_try_host_gpu_va(state.vb0.BufferLocation, &title.BufferLocation)) {
        list->IASetVertexBuffers(0, 1, &title);
    } else {
        list->IASetVertexBuffers(0, 1, nullptr);
    }
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "rect_list",
                    "console rectangle lists are drawn as triangle strips (fourth corner v0 + v2 - v1); later draws are not logged");
    }
    return true;
}
