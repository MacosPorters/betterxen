// SPDX-License-Identifier: GPL-3.0-or-later
// #671 check 1: SM 6.6 dynamic resources. Every resource and the sampler come from the
// descriptor heaps by index (ResourceDescriptorHeap / SamplerDescriptorHeap), the binding
// model a translator of console code that reads descriptors from memory relies on.
struct Indices { uint out_uav; uint raw_srv; uint typed_srv; uint tex_srv; };
ConstantBuffer<Indices> idx : register(b0);

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    RWStructuredBuffer<uint> outb = ResourceDescriptorHeap[idx.out_uav];
    ByteAddressBuffer raw = ResourceDescriptorHeap[idx.raw_srv];
    Buffer<uint> typed = ResourceDescriptorHeap[idx.typed_srv];
    outb[id.x] = raw.Load(4 * id.x) * 3u + typed[id.x];
    if (id.x == 0) {
        Texture2D<float> tex = ResourceDescriptorHeap[idx.tex_srv];
        SamplerState point_clamp = SamplerDescriptorHeap[0];
        // Texel (1,0) of a 2x2 texture, sampled at its centre with point filtering.
        outb[64] = asuint(tex.SampleLevel(point_clamp, float2(0.75, 0.25), 0));
    }
}
