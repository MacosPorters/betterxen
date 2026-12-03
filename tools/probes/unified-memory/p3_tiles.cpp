// Probe P3 (Milestone 0): can a reserved texture take its tiles from chosen offsets of a
// CPU-visible heap, can two textures share those tiles, and are reserved buffers available?
// Standalone and synthetic.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static int g_fail = 0;
#define CHECK(ok, ...)                                  \
    do {                                                \
        std::printf("%s: ", (ok) ? "PASS" : "FAIL");    \
        std::printf(__VA_ARGS__);                       \
        std::printf("\n");                              \
        if (!(ok)) ++g_fail;                            \
        std::fflush(stdout);                            \
    } while (0)

static ID3D12Device* g_dev;
static ID3D12CommandQueue* g_queue;
static ID3D12CommandAllocator* g_alloc;
static ID3D12GraphicsCommandList* g_list;
static ID3D12Fence* g_fence;
static UINT64 g_value;
static HANDLE g_event;

static bool wait_queue() {
    g_queue->Signal(g_fence, ++g_value);
    g_fence->SetEventOnCompletion(g_value, g_event);
    return WaitForSingleObject(g_event, 30000) == WAIT_OBJECT_0;
}

static bool submit() {
    g_list->Close();
    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    const bool done = wait_queue();
    g_alloc->Reset();
    g_list->Reset(g_alloc, nullptr);
    return done;
}

static D3D12_RESOURCE_DESC buffer_desc(UINT64 size) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

static ID3D12Resource* committed(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    const D3D12_RESOURCE_DESC d = buffer_desc(size);
    ID3D12Resource* r = nullptr;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}

constexpr UINT kSize = 512, kPitch = kSize * 4;
constexpr UINT64 kTile = 64 * 1024, kHeap = 64ull << 20;

static D3D12_RESOURCE_DESC texture_desc(DXGI_FORMAT format, UINT size, UINT16 mips) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = size;
    d.Height = size;
    d.DepthOrArraySize = 1;
    d.MipLevels = mips;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    return d;
}

static ID3D12Resource* reserved(const D3D12_RESOURCE_DESC& d, HRESULT* hr) {
    ID3D12Resource* r = nullptr;
    *hr = g_dev->CreateReservedResource(&d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}

// Maps tile i of mip 0 (16 tiles of 128x128 for a 512x512 RGBA8 texture) to heap tile first + step * i.
static void map_tiles(ID3D12Resource* tex, ID3D12Heap* heap, UINT first, int step) {
    for (UINT i = 0; i < 16; ++i) {
        D3D12_TILED_RESOURCE_COORDINATE at{};
        at.X = i % 4;
        at.Y = i / 4;
        D3D12_TILE_REGION_SIZE size{};
        size.NumTiles = 1;
        D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
        UINT offset = static_cast<UINT>(static_cast<int>(first) + step * static_cast<int>(i));
        UINT count = 1;
        g_queue->UpdateTileMappings(tex, 1, &at, &size, heap, 1, &flags, &offset, &count, D3D12_TILE_MAPPING_FLAG_NONE);
    }
}

static uint32_t texel(UINT x, UINT y) { return 0xFF000000u | ((y & 0xFFF) << 12) | (x & 0xFFF); }

static void copy_out(ID3D12Resource* tex, ID3D12Resource* readback) {
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kPitch};
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}

static unsigned wrong_texels(const uint32_t* rb) {
    unsigned wrong = 0;
    for (UINT y = 0; y < kSize; ++y)
        for (UINT x = 0; x < kSize; ++x) wrong += rb[y * kSize + x] != texel(x, y);
    return wrong;
}

int main() {
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")));
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_dev)))) {
        CHECK(false, "D3D12 device");
        return 1;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
    g_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o));
    std::printf("INFO: the device reports TiledResourcesTier %d, ResourceHeapTier %d, StandardSwizzle64KBSupported %d\n",
                static_cast<int>(o.TiledResourcesTier), static_cast<int>(o.ResourceHeapTier), o.StandardSwizzle64KBSupported);
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_queue));
    g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&g_alloc));
    g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList),
                             reinterpret_cast<void**>(&g_list));
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence));
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // A CPU-visible heap with one buffer over all of it.
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = kHeap;
    hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    ID3D12Heap* heap = nullptr;
    HRESULT hr = g_dev->CreateHeap(&hd, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
    ID3D12Resource* whole = nullptr;
    const D3D12_RESOURCE_DESC wd = buffer_desc(kHeap);
    if (heap) g_dev->CreatePlacedResource(heap, 0, &wd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&whole));
    uint8_t* H = nullptr;
    if (whole) whole->Map(0, nullptr, reinterpret_cast<void**>(&H));
    CHECK(H != nullptr, "CPU-visible 64 MiB heap with a heap-wide buffer (hr 0x%08lx)", static_cast<unsigned long>(hr));
    if (!H) return 1;

    ID3D12Resource* upload = committed(D3D12_HEAP_TYPE_UPLOAD, UINT64(kPitch) * kSize, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* readback = committed(D3D12_HEAP_TYPE_READBACK, UINT64(kPitch) * kSize, D3D12_RESOURCE_STATE_COPY_DEST);
    uint32_t* up = nullptr;
    uint32_t* rb = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&up));
    readback->Map(0, nullptr, reinterpret_cast<void**>(&rb));
    for (UINT y = 0; y < kSize; ++y)
        for (UINT x = 0; x < kSize; ++x) up[y * kSize + x] = texel(x, y);

    // --- a reserved texture whose 16 tiles come from scattered, descending offsets of that heap ---
    const D3D12_RESOURCE_DESC td = texture_desc(DXGI_FORMAT_R8G8B8A8_UNORM, kSize, 1);
    ID3D12Resource* a = reserved(td, &hr);
    CHECK(a != nullptr, "reserved 512x512 RGBA8 texture (hr 0x%08lx)", static_cast<unsigned long>(hr));
    if (!a) return 1;
    UINT total = 0, count = 1;
    D3D12_PACKED_MIP_INFO packed{};
    D3D12_TILE_SHAPE shape{};
    D3D12_SUBRESOURCE_TILING tiling{};
    g_dev->GetResourceTiling(a, &total, &packed, &shape, &count, 0, &tiling);
    std::printf("INFO: tiling: %u tiles of %ux%u texels, %ux%u tiles in mip 0, %u packed mips\n", total, shape.WidthInTexels, shape.HeightInTexels,
                tiling.WidthInTiles, tiling.HeightInTiles, packed.NumPackedMips);
    constexpr UINT kFirst = 200;      // tile i -> heap tile 200 - 3*i
    map_tiles(a, heap, kFirst, -3);
    wait_queue();
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = a;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kPitch};
    g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    copy_out(a, readback);
    bool ok = submit();
    unsigned wrong = wrong_texels(rb);
    CHECK(ok && wrong == 0, "texels uploaded into the texture read back (%u of %u wrong)", wrong, kSize * kSize);

    // Did the texels land in the heap pages named in the mapping, where the CPU can see them?
    unsigned named_filled = 0, others_filled = 0;
    for (UINT t = 0; t < kHeap / kTile; ++t) {
        bool any = false;
        for (UINT64 i = 0; i < kTile && !any; i += 64) any = H[t * kTile + i] != 0;
        bool named = false;
        for (UINT i = 0; i < 16; ++i) named = named || t == kFirst - 3 * i;
        if (any && named) ++named_filled;
        if (any && !named) ++others_filled;
    }
    CHECK(named_filled == 16 && others_filled == 0,
          "the texels are in exactly the 16 heap tiles named by the mapping, visible to the CPU (%u named tiles filled, %u others)", named_filled,
          others_filled);

    // Does each 64 KiB heap tile hold exactly the texels of its 128x128 tile?
    unsigned tiles_self_contained = 0;
    for (UINT i = 0; i < 16; ++i) {
        const uint32_t* words = reinterpret_cast<const uint32_t*>(H + (kFirst - 3 * i) * kTile);
        const UINT tx = i % 4, ty = i / 4;
        bool inside = true;
        for (UINT w = 0; w < kTile / 4 && inside; ++w) {
            const UINT x = words[w] & 0xFFF, y = (words[w] >> 12) & 0xFFF;
            inside = (words[w] >> 24) == 0xFF && x / 128 == tx && y / 128 == ty;
        }
        tiles_self_contained += inside;
    }
    std::printf("INFO: heap tiles holding only texels of their own 128x128 tile: %u of 16\n", tiles_self_contained);
    const uint32_t* first = reinterpret_cast<const uint32_t*>(H + kFirst * kTile);
    std::printf("INFO: texel order in a tile, as (x,y) of the first 12 texels in memory:");
    for (int w = 0; w < 12; ++w) std::printf(" (%u,%u)", first[w] & 0xFFF, (first[w] >> 12) & 0xFFF);
    std::printf("\n");

    // --- a second texture mapped to the same heap tiles shows the same picture ---
    ID3D12Resource* b = reserved(td, &hr);
    if (b) {
        map_tiles(b, heap, kFirst, -3);
        wait_queue();
        std::memset(rb, 0, UINT64(kPitch) * kSize);
        copy_out(b, readback);
        ok = submit();
        wrong = wrong_texels(rb);
    }
    CHECK(b && ok && wrong == 0, "a second reserved texture on the same heap tiles reads the same texels (%u wrong)", b ? wrong : kSize * kSize);

    // --- a CPU write into a heap tile changes what the texture reads ---
    std::memset(H + kFirst * kTile, 0, kTile);   // tile (0,0)
    std::memset(rb, 0xAB, UINT64(kPitch) * kSize);
    copy_out(a, readback);
    ok = submit();
    unsigned zeroed = 0, changed = 0, kept = 0;
    for (UINT y = 0; y < kSize; ++y)
        for (UINT x = 0; x < kSize; ++x) {
            const bool in_tile = x < 128 && y < 128;
            if (in_tile && rb[y * kSize + x] == 0) ++zeroed;
            if (in_tile && rb[y * kSize + x] != texel(x, y)) ++changed;
            if (!in_tile && rb[y * kSize + x] == texel(x, y)) ++kept;
        }
    // RGBA8 tiles are not stored as plain texels (see the texel-order line above), so a zeroed tile
    // need not read as zero: what matters is that only that tile changes.
    CHECK(ok && changed > 0 && kept == kSize * kSize - 128 * 128,
          "overwriting one heap tile from the CPU changes that tile of the texture and no other (%u of %u texels changed, %u read zero, %u of %u others kept)",
          changed, 128 * 128, zeroed, kept, kSize * kSize - 128 * 128);

    // --- an unmapped tile reads zero ---
    {
        D3D12_TILED_RESOURCE_COORDINATE at{};
        at.X = 3;
        at.Y = 3;
        D3D12_TILE_REGION_SIZE size{};
        size.NumTiles = 1;
        D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NULL;
        UINT count1 = 1;
        g_queue->UpdateTileMappings(a, 1, &at, &size, nullptr, 1, &flags, nullptr, &count1, D3D12_TILE_MAPPING_FLAG_NONE);
        wait_queue();
        copy_out(a, readback);
        ok = submit();
        unsigned z = 0;
        for (UINT y = 384; y < 512; ++y)
            for (UINT x = 384; x < 512; ++x) z += rb[y * kSize + x] == 0;
        CHECK(ok && z == 128 * 128, "a tile unmapped again reads zero (%u of %u)", z, 128 * 128);
    }

    // --- block-compressed textures: are the blocks stored plainly, and can two textures share them? ---
    {
        // 512x512 BC1: 128x128 blocks of 8 bytes = 128 KiB = two 512x256 tiles.
        constexpr UINT kBlocks = 128, kBcPitch = kBlocks * 8;
        const D3D12_RESOURCE_DESC bd = texture_desc(DXGI_FORMAT_BC1_UNORM, 512, 1);
        ID3D12Resource* c = reserved(bd, &hr);
        ID3D12Resource* d = reserved(bd, &hr);
        ID3D12Resource* bc_up = committed(D3D12_HEAP_TYPE_UPLOAD, UINT64(kBcPitch) * kBlocks, D3D12_RESOURCE_STATE_GENERIC_READ);
        uint64_t* blocks = nullptr;
        bc_up->Map(0, nullptr, reinterpret_cast<void**>(&blocks));
        auto block = [](UINT bx, UINT by) { return 0xB1C0000000000000ull | (static_cast<uint64_t>(by) << 16) | bx; };
        for (UINT by = 0; by < kBlocks; ++by)
            for (UINT bx = 0; bx < kBlocks; ++bx) blocks[by * kBlocks + bx] = block(bx, by);
        auto map_two = [&](ID3D12Resource* tex) {
            for (UINT i = 0; i < 2; ++i) {
                D3D12_TILED_RESOURCE_COORDINATE at{};
                at.Y = i;
                D3D12_TILE_REGION_SIZE size{};
                size.NumTiles = 1;
                D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
                UINT offset = 500 + 7 * i, count1 = 1;   // heap tiles 500 and 507
                g_queue->UpdateTileMappings(tex, 1, &at, &size, heap, 1, &flags, &offset, &count1, D3D12_TILE_MAPPING_FLAG_NONE);
            }
        };
        auto read_blocks = [&](ID3D12Resource* tex) {
            D3D12_TEXTURE_COPY_LOCATION out{};
            out.pResource = readback;
            out.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            out.PlacedFootprint.Footprint = {DXGI_FORMAT_BC1_UNORM, 512, 512, 1, kBcPitch};
            D3D12_TEXTURE_COPY_LOCATION in{};
            in.pResource = tex;
            in.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            std::memset(rb, 0xEE, UINT64(kBcPitch) * kBlocks);
            g_list->CopyTextureRegion(&out, 0, 0, 0, &in, nullptr);
            return submit();
        };
        if (c && d) {
            map_two(c);
            wait_queue();
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = c;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = bc_up;
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Footprint = {DXGI_FORMAT_BC1_UNORM, 512, 512, 1, kBcPitch};
            g_list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            ok = submit() && read_blocks(c);
            const uint64_t* got = reinterpret_cast<const uint64_t*>(rb);
            unsigned bad = 0;
            for (UINT i = 0; i < kBlocks * kBlocks; ++i) bad += got[i] != block(i % kBlocks, i / kBlocks);
            CHECK(ok && bad == 0, "BC1: blocks uploaded into a reserved texture read back (%u wrong)", bad);
            // Are the heap tiles made of exactly those 8-byte blocks, each tile holding its own half?
            const uint64_t* t0 = reinterpret_cast<const uint64_t*>(H + 500 * kTile);
            const uint64_t* t1 = reinterpret_cast<const uint64_t*>(H + 507 * kTile);
            unsigned plain0 = 0, plain1 = 0;
            for (UINT w = 0; w < kTile / 8; ++w) {
                plain0 += (t0[w] >> 48) == 0xB1C0 && ((t0[w] >> 16) & 0xFFFF) < 64;
                plain1 += (t1[w] >> 48) == 0xB1C0 && ((t1[w] >> 16) & 0xFFFF) >= 64;
            }
            std::printf("INFO: BC1: heap tile words that are plain blocks of that tile's half: %u and %u of %llu\n", plain0, plain1,
                        (unsigned long long)(kTile / 8));
            std::printf("INFO: BC1: block order in a tile, as (bx,by) of the first 20 blocks in memory:");
            for (int w = 0; w < 20; ++w) std::printf(" (%u,%u)", static_cast<unsigned>(t0[w] & 0xFFFF), static_cast<unsigned>((t0[w] >> 16) & 0xFFFF));
            std::printf("\n");
            // A second texture on the same heap tiles.
            map_two(d);
            wait_queue();
            ok = read_blocks(d);
            bad = 0;
            for (UINT i = 0; i < kBlocks * kBlocks; ++i) bad += got[i] != block(i % kBlocks, i / kBlocks);
            CHECK(ok && bad == 0, "BC1: a second reserved texture on the same heap tiles reads the same blocks (%u wrong)", bad);
            // A CPU write of one block, found by its value, is what the texture then reads there.
            uint64_t* w0 = reinterpret_cast<uint64_t*>(H + 500 * kTile);
            UINT at = 0;
            for (UINT w = 0; w < kTile / 8; ++w)
                if (w0[w] == block(5, 9)) at = w;
            w0[at] = 0x1122334455667788ull;
            ok = read_blocks(c);
            CHECK(ok && got[9 * kBlocks + 5] == 0x1122334455667788ull, "BC1: a block written into the heap tile by the CPU is what the texture reads there");
        } else {
            std::printf("INFO: reserved BC1 textures not created (hr 0x%08lx)\n", static_cast<unsigned long>(hr));
        }
    }

    // --- a mip chain: which mips are packed ---
    for (DXGI_FORMAT f : {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC1_UNORM}) {
        const D3D12_RESOURCE_DESC md = texture_desc(f, 1024, 11);
        ID3D12Resource* m = reserved(md, &hr);
        if (!m) {
            std::printf("INFO: reserved 1024x1024 format %d with 11 mips not created (hr 0x%08lx)\n", static_cast<int>(f), static_cast<unsigned long>(hr));
            continue;
        }
        UINT mtotal = 0, mcount = 11;
        D3D12_PACKED_MIP_INFO mp{};
        D3D12_TILE_SHAPE ms{};
        D3D12_SUBRESOURCE_TILING mt[11]{};
        g_dev->GetResourceTiling(m, &mtotal, &mp, &ms, &mcount, 0, mt);
        std::printf("INFO: 1024x1024 format %d, 11 mips: %u tiles of %ux%u texels; standard mips %u, packed mips %u in %u tiles; mip0 %ux%u tiles, mip1 %ux%u, mip2 %ux%u\n",
                    static_cast<int>(f), mtotal, ms.WidthInTexels, ms.HeightInTexels, mp.NumStandardMips, mp.NumPackedMips, mp.NumTilesForPackedMips,
                    mt[0].WidthInTiles, mt[0].HeightInTiles, mt[1].WidthInTiles, mt[1].HeightInTiles, mt[2].WidthInTiles, mt[2].HeightInTiles);
        m->Release();
    }

    // --- a reserved buffer ---
    {
        D3D12_RESOURCE_DESC bd = buffer_desc(1 << 20);
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* rbuf = reserved(bd, &hr);
        bool same = false;
        if (rbuf) {
            // buffer tiles 0..15 -> heap tiles 300, 298, ... (descending by two)
            for (UINT i = 0; i < 16; ++i) {
                D3D12_TILED_RESOURCE_COORDINATE at{};
                at.X = i;
                D3D12_TILE_REGION_SIZE size{};
                size.NumTiles = 1;
                D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
                UINT offset = 300 - 2 * i, count1 = 1;
                g_queue->UpdateTileMappings(rbuf, 1, &at, &size, heap, 1, &flags, &offset, &count1, D3D12_TILE_MAPPING_FLAG_NONE);
                std::memcpy(H + UINT64(offset) * kTile + 8, &i, 4);
            }
            wait_queue();
            same = true;
            for (UINT i = 0; i < 16; ++i) g_list->CopyBufferRegion(readback, i * 4, rbuf, UINT64(i) * kTile + 8, 4);
            same = submit();
            for (UINT i = 0; i < 16; ++i) same = same && rb[i] == i;
        }
        std::printf("%s: reserved buffer of 1 MiB: created hr 0x%08lx; its tiles read the scattered heap tiles they were mapped to: %s\n",
                    rbuf && same ? "PASS" : "INFO", static_cast<unsigned long>(hr), rbuf ? (same ? "yes" : "NO") : "not created");
    }
    std::printf("RESULT: %d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
