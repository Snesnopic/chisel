// OpenCL C 1.2 version of zopfli_match.metal, the same walk

#define ZOPFLI_WINDOW 32768u
#define ZOPFLI_MAX_MATCH 258u
#define ZOPFLI_CHAIN_HITS 8192
#define ZOPFLI_CACHE_LENGTH 16u

__kernel void zopfli_walk(__global const uchar* in, __global const ushort* same, __global const ushort* val2,
                          __global const ushort* prev1, __global const ushort* prev2, __global ushort* out_len,
                          __global ushort* out_dist, __global uchar* out_sub, const uint instart, const uint inend,
                          const uint first_pos, const uint count) {
    const uint tid = (uint)get_global_id(0);
    if (tid >= count) return;
    const uint pos = first_pos + tid;
    const uint size = inend;
    const uint limit = ZOPFLI_MAX_MATCH;
    uint bestlength = 1;
    uint bestdist = 0;
    uint nseg = 0;
    uchar seg_len[16];
    ushort seg_dist[16];
    const uint same0 = same[pos];
    const uint myval2 = val2[pos];
    const uchar first = in[pos];
    bool second = false;
    int chain = ZOPFLI_CHAIN_HITS;
    const uint delta = prev1[pos];
    uint p = pos - delta;
    uint dist = delta == 0 ? ZOPFLI_WINDOW : delta;
    while (dist < ZOPFLI_WINDOW) {
        const uint m = pos - dist;
        uint cur = 0;
        if (pos + bestlength >= size || in[pos + bestlength] == in[m + bestlength]) {
            uint l = 0;
            if (same0 > 2 && first == in[m]) l = min(min(same0, (uint)same[m]), limit);
            while (l < limit && in[pos + l] == in[m + l]) l++;
            cur = l;
        }
        if (cur > bestlength) {
            if (cur >= 3 && nseg < ZOPFLI_CACHE_LENGTH) {
                seg_len[nseg] = (uchar)(cur - 3);
                seg_dist[nseg] = (ushort)dist;
                nseg++;
            }
            bestdist = dist;
            bestlength = cur;
            if (cur >= limit) break;
        }
        if (!second && bestlength >= same0 && myval2 == val2[p]) second = true;
        const uint d = second ? prev2[p] : prev1[p];
        if (d == 0) break;
        p -= d;
        dist += d;
        if (--chain <= 0) break;
    }
    const uint at = pos - instart;
    out_len[at] = bestlength < 3 ? 0 : (ushort)bestlength;
    out_dist[at] = bestlength < 3 ? 0 : (ushort)bestdist;
    __global uchar* c = out_sub + at * ZOPFLI_CACHE_LENGTH * 3;
    for (uint j = 0; j < ZOPFLI_CACHE_LENGTH * 3; ++j) c[j] = 0;
    if (bestlength < 3) return;
    for (uint j = 0; j < nseg; ++j) {
        c[j * 3] = seg_len[j];
        c[j * 3 + 1] = (uchar)(seg_dist[j] & 255);
        c[j * 3 + 2] = (uchar)(seg_dist[j] >> 8);
    }
    if (nseg < ZOPFLI_CACHE_LENGTH) c[(ZOPFLI_CACHE_LENGTH - 1) * 3] = (uchar)(bestlength - 3);
}
