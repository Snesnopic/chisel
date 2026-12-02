#include <metal_stdlib>
using namespace metal;

struct PriceParams {
    uint bsize;
    uint count;
};

// per candidate, from the host: order, shift, whether every partial sum fits an int32 (the bound
// compute_lpc_residuals uses, which gives the same residuals faster), finest partition order
struct CandidateInfo {
    int order;
    int shift;
    int narrow;
    int max_p;
};

constant uint kMaxParts = 256;
// per-partition costs above this can't make the cheapest coding: method 1 never costs more than
// 34 bits per residual (k = 30), and a block holds at most 65535 residuals, under 2^22 bits in all
constant uint kCostCap = 1u << 22;

static inline uint zigzag(int r) {
    return (as_type<uint>(r) << 1) ^ as_type<uint>(r >> 31);
}

static inline void add_sums(uint u, thread uint* s, thread uint& ors) {
    ors |= u;
    for (int k = 0; k < 15; ++k) s[k] += u >> k;
    if ((u >> 15) != 0) {
        for (int k = 15; k < 32; ++k) s[k] += u >> k;
    }
}

static inline uint fold_residual(int sample, int pred) {
    return zigzag(as_type<int>(as_type<uint>(sample) - as_type<uint>(pred)));
}

// one thread per (candidate, finest partition), in threadgroups of 32 candidates by 8 partitions: the
// candidates of a SIMD group sit side by side and read the same samples, their coefficients are staged
// in threadgroup memory, and eight (then four) residuals are computed at a time, each tap's sample read
// once for all of them. Writes how many of the partition's folded residuals have each bit set, into counts
// [candidate][partition][bit]
kernel void lpc_counts(device const int* shifted [[buffer(0)]],
                       device const int* qc [[buffer(1)]],
                       device const CandidateInfo* info [[buffer(2)]],
                       device ushort* counts [[buffer(3)]],
                       constant PriceParams& params [[buffer(4)]],
                       uint2 gid [[thread_position_in_grid]],
                       uint2 tpos [[thread_position_in_threadgroup]]) {
    threadgroup int taps[32][32];
    const uint cand = gid.x;
    const uint q = gid.y;
    const uint count = params.count;
    const bool real = cand < count;
    const CandidateInfo ci = real ? info[cand] : CandidateInfo{0, 0, 1, 0};
    for (uint j = tpos.y; j < 32; j += 8) taps[j][tpos.x] = (real && int(j) < ci.order) ? qc[j * count + cand] : 0;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!real) return;
    const uint parts = 1u << ci.max_p;
    if (q >= parts) return;
    const uint p_size = params.bsize >> ci.max_p;
    const uint end = (q + 1) * p_size;
    const uint first = max(q * p_size, uint(ci.order));
    const int ord = ci.order;
    const int shift = ci.shift;
    const uint lane = tpos.x;

    // sum(u >> k) for k = 0..31 in 32-bit lanes, the high half only where it is non-zero
    uint s[32];
    for (int k = 0; k < 32; ++k) s[k] = 0;
    uint ors = 0;
    uint i = first;
    if (ci.narrow != 0) {
        for (; i + 8 <= end; i += 8) {
            int a[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            // w[t] = shifted[i - 1 - j + t], slid down one tap at a time
            int w[8];
            for (int t = 1; t < 8; ++t) w[t] = shifted[i - 1 + t];
            for (int j = 0; j < ord; ++j) {
                w[0] = shifted[i - 1 - j];
                const int c = taps[j][lane];
                for (int t = 0; t < 8; ++t) a[t] += c * w[t];
                for (int t = 7; t > 0; --t) w[t] = w[t - 1];
            }
            for (int t = 0; t < 8; ++t) add_sums(fold_residual(shifted[i + t], a[t] >> shift), s, ors);
        }
        for (; i + 4 <= end; i += 4) {
            int a0 = 0, a1 = 0, a2 = 0, a3 = 0;
            int w1 = shifted[i], w2 = shifted[i + 1], w3 = shifted[i + 2];
            for (int j = 0; j < ord; ++j) {
                const int w0 = shifted[i - 1 - j];
                const int c = taps[j][lane];
                a0 += c * w0;
                a1 += c * w1;
                a2 += c * w2;
                a3 += c * w3;
                w3 = w2;
                w2 = w1;
                w1 = w0;
            }
            add_sums(fold_residual(shifted[i], a0 >> shift), s, ors);
            add_sums(fold_residual(shifted[i + 1], a1 >> shift), s, ors);
            add_sums(fold_residual(shifted[i + 2], a2 >> shift), s, ors);
            add_sums(fold_residual(shifted[i + 3], a3 >> shift), s, ors);
        }
        for (; i < end; ++i) {
            int a = 0;
            for (int j = 0; j < ord; ++j) a += taps[j][lane] * shifted[i - 1 - j];
            add_sums(fold_residual(shifted[i], a >> shift), s, ors);
        }
    } else {
        for (; i + 8 <= end; i += 8) {
            long a[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            int w[8];
            for (int t = 1; t < 8; ++t) w[t] = shifted[i - 1 + t];
            for (int j = 0; j < ord; ++j) {
                w[0] = shifted[i - 1 - j];
                const long c = taps[j][lane];
                for (int t = 0; t < 8; ++t) a[t] += c * long(w[t]);
                for (int t = 7; t > 0; --t) w[t] = w[t - 1];
            }
            for (int t = 0; t < 8; ++t) {
                add_sums(fold_residual(shifted[i + t], as_type<int>(uint(as_type<ulong>(a[t] >> shift)))), s, ors);
            }
        }
        for (; i + 4 <= end; i += 4) {
            long a0 = 0, a1 = 0, a2 = 0, a3 = 0;
            long w1 = shifted[i], w2 = shifted[i + 1], w3 = shifted[i + 2];
            for (int j = 0; j < ord; ++j) {
                const long w0 = shifted[i - 1 - j];
                const long c = taps[j][lane];
                a0 += c * w0;
                a1 += c * w1;
                a2 += c * w2;
                a3 += c * w3;
                w3 = w2;
                w2 = w1;
                w1 = w0;
            }
            add_sums(fold_residual(shifted[i], as_type<int>(uint(as_type<ulong>(a0 >> shift)))), s, ors);
            add_sums(fold_residual(shifted[i + 1], as_type<int>(uint(as_type<ulong>(a1 >> shift)))), s, ors);
            add_sums(fold_residual(shifted[i + 2], as_type<int>(uint(as_type<ulong>(a2 >> shift)))), s, ors);
            add_sums(fold_residual(shifted[i + 3], as_type<int>(uint(as_type<ulong>(a3 >> shift)))), s, ors);
        }
        for (; i < end; ++i) {
            long a = 0;
            for (int j = 0; j < ord; ++j) a += long(taps[j][lane]) * long(shifted[i - 1 - j]);
            add_sums(fold_residual(shifted[i], as_type<int>(uint(as_type<ulong>(a >> shift)))), s, ors);
        }
    }
    device ushort* out = counts + (ulong(cand) * kMaxParts + q) * 32;
    if (ulong(end - first) * ulong(ors) <= 0xFFFFFFFFul) {
        // the 32-bit sums held, and c[k] = s[k] - 2*s[k+1]
        for (int k = 0; k < 31; ++k) out[k] = ushort(s[k] - 2 * s[k + 1]);
        out[31] = ushort(s[31]);
    } else {
        // they may not have: count the bits directly, over the residuals again
        uint bits[32];
        for (int k = 0; k < 32; ++k) bits[k] = 0;
        for (uint r = first; r < end; ++r) {
            long a = 0;
            for (int j = 0; j < ord; ++j) a += long(taps[j][lane]) * long(shifted[r - 1 - j]);
            const uint u = fold_residual(shifted[r], as_type<int>(uint(as_type<ulong>(a >> shift))));
            for (int k = 0; k < 32; ++k) bits[k] += (u >> k) & 1u;
        }
        for (int k = 0; k < 32; ++k) out[k] = ushort(bits[k]);
    }
}

// bits of one partition with 4-bit (method 0) and 5-bit (method 1) Rice parameters, escape included,
// from its residual count and how many residuals have each bit set (c[b]). sum(u >> k) follows from those
// as s[k] = 2*s[k+1] + c[k]. calculate_rice_cost scans k upward and stops at the first k that doesn't
// improve; bits(k) = n*(1+k) + s[k] is exactly convex in k, so that is the minimum over k <= 14 for
// method 0, and for method 1, which goes on past 14 only when the minimum is at 14, the minimum over
// k <= 30. It considers method 1 only when some residual reaches 2^15; without one, k = 15 can't beat
// k = 14 and method 1 costs a bit more per partition than method 0, so the cheapest total is the same.
// The escape codes residuals verbatim at the width of the largest, unless that needs more than 31 bits;
// the OR of the folded residuals has its highest bit at the highest b with c[b] != 0.
static inline void partition_bits(uint n, thread const uint* c, thread uint& bits0, thread uint& bits1) {
    ulong s = c[31];
    int high = c[31] ? 31 : -1;
    ulong best1 = ~0ul;
    ulong best0 = ~0ul;
    for (int k = 30; k >= 0; --k) {
        s = 2 * s + c[k];
        if (high < 0 && c[k] != 0) high = k;
        const ulong bits = ulong(n) * ulong(1 + k) + s;
        best1 = min(best1, bits);
        if (k <= 14) best0 = min(best0, bits);
    }
    if (high <= 30) {
        int escape_bps = high >= 1 ? high + 1 : 1;
        if (high < 0) escape_bps = 0;
        const ulong escape_bits = 5ul + ulong(escape_bps) * ulong(n);
        best0 = min(best0, escape_bits);
        best1 = min(best1, escape_bits);
    }
    bits0 = uint(min(best0, ulong(kCostCap)));
    bits1 = uint(min(best1, ulong(kCostCap)));
}

// one SIMD group per candidate: the cheapest Rice coding over every partition order. Levels with more than
// 32 partitions are folded by each lane over its own run of finest partitions; from 32 partitions down,
// a lane holds one partition and pairs are summed across lanes
kernel void lpc_fold(device const ushort* counts [[buffer(0)]],
                     device const CandidateInfo* info [[buffer(1)]],
                     device uint* rice_out [[buffer(2)]],
                     constant PriceParams& params [[buffer(3)]],
                     uint gid [[thread_position_in_grid]],
                     uint lane [[thread_index_in_simdgroup]]) {
    const uint cand = gid / 32;
    if (cand >= params.count) return;
    const CandidateInfo ci = info[cand];
    const int max_p = ci.max_p;
    const uint p_size = params.bsize >> max_p;
    const int top = min(max_p, 5);
    const int local = max_p - top;
    const uint per_lane = 1u << local;
    const uint lane_parts = 1u << top;
    device const ushort* base = counts + ulong(cand) * kMaxParts * 32;
    uint best = 0xFFFFFFFFu;

    // levels max_p .. top + 1, each lane over its own finest partitions [lane * per_lane, (lane + 1) * per_lane)
    for (int d = 0; d < local; ++d) {
        const uint span = 1u << d;
        uint b0 = 0;
        uint b1 = 0;
        for (uint m = 0; m < (per_lane >> d); ++m) {
            const uint first = lane * per_lane + m * span;
            uint c[32];
            for (int k = 0; k < 32; ++k) c[k] = 0;
            for (uint t = 0; t < span; ++t) {
                device const ushort* in = base + (first + t) * 32;
                for (int k = 0; k < 32; ++k) c[k] += in[k];
            }
            const uint n = span * p_size - (first == 0 ? uint(ci.order) : 0u);
            uint p0;
            uint p1;
            partition_bits(n, c, p0, p1);
            b0 += p0;
            b1 += p1;
        }
        const uint2 t = simd_sum(uint2(b0, b1));
        const uint parts = 1u << (max_p - d);
        best = min(best, min(4 * parts + t.x, 5 * parts + t.y));
    }

    // the lane's partition at level top
    uint c[32];
    for (int k = 0; k < 32; ++k) c[k] = 0;
    uint n = 0;
    if (lane < lane_parts) {
        for (uint t = 0; t < per_lane; ++t) {
            device const ushort* in = base + (lane * per_lane + t) * 32;
            for (int k = 0; k < 32; ++k) c[k] += in[k];
        }
        n = per_lane * p_size - (lane == 0 ? uint(ci.order) : 0u);
    }
    for (int level = top; level >= 0; --level) {
        const uint parts = 1u << level;
        uint b0 = 0;
        uint b1 = 0;
        if (lane < parts) partition_bits(n, c, b0, b1);
        const uint2 t = simd_sum(uint2(b0, b1));
        best = min(best, min(4 * parts + t.x, 5 * parts + t.y));
        if (level == 0) break;
        const ushort left = ushort((2 * lane) & 31);
        const ushort right = ushort((2 * lane + 1) & 31);
        for (int k = 0; k < 32; ++k) c[k] = simd_shuffle(c[k], left) + simd_shuffle(c[k], right);
        n = simd_shuffle(n, left) + simd_shuffle(n, right);
    }
    if (lane == 0) rice_out[cand] = best;
}
