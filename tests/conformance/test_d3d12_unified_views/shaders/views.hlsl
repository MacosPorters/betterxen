// SPDX-License-Identifier: GPL-3.0-or-later
// test_d3d12_unified_views: one thread per element copies what four views of title memory show
// into an output buffer, and writes an element through a fifth view.
struct E16 { uint v[4]; };
struct E12 { uint v[3]; };
struct E32 { uint v[8]; };

StructuredBuffer<E16> Fits : register(t0);       // 16-byte elements: whole from the 64 KiB page
StructuredBuffer<E12> Earlier : register(t1);    // 12-byte elements: whole from an earlier host page
StructuredBuffer<E32> Misfit : register(t2);     // 32-byte elements at an address that is 16 mod 32
StructuredBuffer<E12> OfBuffer : register(t3);   // 12-byte elements of a placed buffer, from its element 5
RWStructuredBuffer<uint> Out : register(u0);     // 16 words per thread
RWStructuredBuffer<E12> Written : register(u1);  // 12-byte elements, written here

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint i = id.x, o = 16 * id.x;
    const E16 a = Fits[i];
    const E12 b = Earlier[i];
    const E32 c = Misfit[i];
    const E12 d = OfBuffer[i];
    Out[o + 0] = a.v[0];
    Out[o + 1] = a.v[1];
    Out[o + 2] = a.v[2];
    Out[o + 3] = a.v[3];
    Out[o + 4] = b.v[0];
    Out[o + 5] = b.v[1];
    Out[o + 6] = b.v[2];
    Out[o + 7] = c.v[0];
    Out[o + 8] = c.v[7];
    Out[o + 9] = d.v[0];
    Out[o + 10] = d.v[1];
    Out[o + 11] = d.v[2];
    Out[o + 12] = 0x600D0000u + i;
    E12 w;
    w.v[0] = 0xA0000000u + i;
    w.v[1] = ~b.v[1];
    w.v[2] = d.v[2] + 1u;
    Written[i] = w;
}
