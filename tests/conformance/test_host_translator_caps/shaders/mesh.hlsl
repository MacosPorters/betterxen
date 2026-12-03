// SPDX-License-Identifier: GPL-3.0-or-later
// #671 check 4: amplification -> mesh -> pixel. The amplification shader launches two mesh
// groups and passes a colour in its payload; each mesh group emits one triangle covering half
// of a 4x4 render target. The pixel shader writes the payload colour plus the group index.
struct Payload { uint colour; };
groupshared Payload g_payload;

[numthreads(1, 1, 1)]
void as_main()
{
    g_payload.colour = 0x40u;
    DispatchMesh(2, 1, 1, g_payload);
}

struct VOut { float4 pos : SV_Position; nointerpolation uint colour : COLOR0; };

[outputtopology("triangle")]
[numthreads(3, 1, 1)]
void ms_main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID, in payload Payload pl,
             out vertices VOut verts[3], out indices uint3 tris[1])
{
    SetMeshOutputCounts(3, 1);
    // Group 0: the lower-left half of the viewport (x + y < 0 in NDC), group 1 the upper-right
    // half (x + y > 0). They meet on the diagonal, which no pixel centre of a 4x4 target lies on.
    const float2 a = gid == 0 ? float2(-1, -1) : float2(1, 1);
    const float2 c0 = gid == 0 ? float2(-1, 1) : float2(1, -1);
    const float2 c1 = gid == 0 ? float2(1, -1) : float2(-1, 1);
    const float2 pos = gtid == 0 ? a : (gtid == 1 ? c0 : c1);
    verts[gtid].pos = float4(pos, 0, 1);
    verts[gtid].colour = pl.colour + gid;
    if (gtid == 0) tris[0] = uint3(0, 1, 2);
}

uint ps_main(VOut v) : SV_Target { return v.colour; }
