// SPDX-License-Identifier: GPL-3.0-or-later
//
// BetterXen synthetic compute kernel (original source), for the conformance tests that need a
// UAV counter. Every thread takes one slot from the counter of u0 and writes its dispatch index
// plus one there; a test reads the counter and the words back.
//
// Compile (DXC v1.9.2609, from the DirectXShaderCompiler release of that tag):
//   dxc -T cs_6_6 -E main -Vn g_counter_cs66 -Fh counter_cs66.h counter_cs66.hlsl

RWStructuredBuffer<uint> Out : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint slot = Out.IncrementCounter();
    Out[slot] = id.x + 1;
}
