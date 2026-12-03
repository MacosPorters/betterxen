// SPDX-License-Identifier: GPL-3.0-or-later
// #671 check 2: 64-lane wave behaviour on hardware that runs narrower waves. A 64-thread group
// stands for one console wave of 64 lanes; lane = SV_GroupIndex. Two routes a translator can
// take are computed side by side:
//   shared - every 64-lane operation through groupshared memory and group barriers;
//   native - the host's own wave operations per hardware wave, merged across waves.
// Out[lane*8 + k] for k: 0 ballot lo, 1 ballot hi, 2 exclusive prefix sum, 3 read lane 37,
// 4 active sum   (shared route); 5 ballot lo, 6 ballot hi, 7 exclusive prefix sum (native).
RWStructuredBuffer<uint> Out : register(u0);

groupshared uint g_pred[64];
groupshared uint g_val[64];
groupshared uint g_wave_ballot[64];   // one 32-bit ballot word per hardware wave (up to 64 waves)
groupshared uint g_wave_sum[64];

uint value_of(uint lane) { return (lane * 7u + 3u) & 31u; }
bool pred_of(uint lane) { return ((lane * 13u + 5u) % 3u) == 0u; }

[numthreads(64, 1, 1)]
void main(uint lane : SV_GroupIndex)
{
    const uint v = value_of(lane);
    const bool p = pred_of(lane);

    // shared route
    g_pred[lane] = p ? 1u : 0u;
    g_val[lane] = v;
    GroupMemoryBarrierWithGroupSync();
    uint lo = 0, hi = 0, prefix = 0, total = 0;
    for (uint i = 0; i < 64; ++i) {
        if (g_pred[i]) { if (i < 32) lo |= 1u << i; else hi |= 1u << (i - 32); }
        if (i < lane) prefix += g_val[i];
        total += g_val[i];
    }
    Out[lane * 8 + 0] = lo;
    Out[lane * 8 + 1] = hi;
    Out[lane * 8 + 2] = prefix;
    Out[lane * 8 + 3] = g_val[37];
    Out[lane * 8 + 4] = total;

    // native route: host wave ops within each hardware wave, then merged through groupshared.
    const uint width = WaveGetLaneCount();
    const uint wave = lane / width;
    const uint4 b = WaveActiveBallot(p);
    const uint wave_prefix = WavePrefixSum(v);
    const uint wave_sum = WaveActiveSum(v);
    if (WaveIsFirstLane()) {
        g_wave_ballot[wave] = b.x;   // a 32-lane wave fills one word; wider waves are reported
        g_wave_sum[wave] = wave_sum;
    }
    GroupMemoryBarrierWithGroupSync();
    uint before = 0;
    for (uint w = 0; w < wave; ++w) before += g_wave_sum[w];
    uint nlo = 0, nhi = 0;
    if (width == 32) { nlo = g_wave_ballot[0]; nhi = g_wave_ballot[1]; }
    else if (width == 64) { nlo = b.x; nhi = b.y; }
    Out[lane * 8 + 5] = nlo;
    Out[lane * 8 + 6] = nhi;
    Out[lane * 8 + 7] = before + wave_prefix;
}
