// zopfli's longest match cache, one thread per position: the chain walk of ZopfliFindLongestMatch (limit 258,
// hash2 switch, 8192 chain hits, `same` skip) over hash arrays the host builds with zopfli's own hash, and the
// result in the cache's layout. every index is relative to the first byte the hash covers

constant uint kZopfliWindow = 32768;
constant uint kZopfliMaxMatch = 258;
constant int kZopfliChainHits = 8192;
constant uint kZopfliCacheLength = 16;

// matches ZopfliParams in metal_gpu.mm
struct ZopfliParams {
    uint instart;
    uint inend;
    uint first;
    uint count;
};

kernel void zopfli_walk(device const uchar* in [[buffer(0)]],
                        device const ushort* same [[buffer(1)]],
                        device const ushort* val2 [[buffer(2)]],
                        device const ushort* prev1 [[buffer(3)]],
                        device const ushort* prev2 [[buffer(4)]],
                        device ushort* out_len [[buffer(5)]],
                        device ushort* out_dist [[buffer(6)]],
                        device uchar* out_sub [[buffer(7)]],
                        constant ZopfliParams& prm [[buffer(8)]],
                        uint tid [[thread_position_in_grid]]) {
    if (tid >= prm.count) return;
    const uint pos = prm.first + tid;
    const uint size = prm.inend;
    const uint limit = kZopfliMaxMatch;
    uint bestlength = 1;
    uint bestdist = 0;
    uint nseg = 0;
    uchar seg_len[16];
    ushort seg_dist[16];
    const uint same0 = same[pos];
    const uint myval2 = val2[pos];
    const uchar first = in[pos];
    bool second = false;
    int chain = kZopfliChainHits;
    const uint delta = prev1[pos];
    uint p = pos - delta;
    uint dist = delta == 0 ? kZopfliWindow : delta;
    while (dist < kZopfliWindow) {
        const uint m = pos - dist;
        uint cur = 0;
        if (pos + bestlength >= size || in[pos + bestlength] == in[m + bestlength]) {
            uint l = 0;
            if (same0 > 2 && first == in[m]) l = min(min(same0, uint(same[m])), limit);
            while (l < limit && in[pos + l] == in[m + l]) l++;
            cur = l;
        }
        if (cur > bestlength) {
            if (cur >= 3 && nseg < kZopfliCacheLength) {
                seg_len[nseg] = uchar(cur - 3);
                seg_dist[nseg] = ushort(dist);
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
    const uint at = pos - prm.instart;
    out_len[at] = bestlength < 3 ? 0 : ushort(bestlength);
    out_dist[at] = bestlength < 3 ? 0 : ushort(bestdist);
    device uchar* c = out_sub + at * kZopfliCacheLength * 3;
    for (uint j = 0; j < kZopfliCacheLength * 3; ++j) c[j] = 0;
    if (bestlength < 3) return;
    for (uint j = 0; j < nseg; ++j) {
        c[j * 3] = seg_len[j];
        c[j * 3 + 1] = uchar(seg_dist[j] & 255);
        c[j * 3 + 2] = uchar(seg_dist[j] >> 8);
    }
    if (nseg < kZopfliCacheLength) c[(kZopfliCacheLength - 1) * 3] = uchar(bestlength - 3);
}
