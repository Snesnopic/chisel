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

static inline uint residual(device const int* shifted, device const int* qc, uint count, uint cand,
                            int ord, int shift, bool narrow, uint i) {
    int pred;
    if (narrow) {
        int acc = 0;
        for (int j = 0; j < ord; ++j) acc += qc[j * count + cand] * shifted[i - 1 - j];
        pred = acc >> shift;
    } else {
        long acc = 0;
        for (int j = 0; j < ord; ++j) acc += long(qc[j * count + cand]) * long(shifted[i - 1 - j]);
        pred = as_type<int>(uint(as_type<ulong>(acc >> shift)));
    }
    return zigzag(as_type<int>(as_type<uint>(shifted[i]) - as_type<uint>(pred)));
}

// one thread per (candidate, finest partition), the candidates of a SIMD group side by side so they read
// the same samples: how many of the partition's folded residuals have each bit set, into counts
// [candidate][partition][bit]
kernel void lpc_counts(device const int* shifted [[buffer(0)]],
                       device const int* qc [[buffer(1)]],
                       device const CandidateInfo* info [[buffer(2)]],
                       device ushort* counts [[buffer(3)]],
                       constant PriceParams& params [[buffer(4)]],
                       uint2 gid [[thread_position_in_grid]]) {
    const uint cand = gid.x;
    const uint q = gid.y;
    const uint count = params.count;
    if (cand >= count) return;
    const CandidateInfo ci = info[cand];
    const uint parts = 1u << ci.max_p;
    if (q >= parts) return;
    const uint p_size = params.bsize >> ci.max_p;
    const uint end = (q + 1) * p_size;
    const uint first = max(q * p_size, uint(ci.order));

    // sum(u >> k) for k = 0..31 in 32-bit lanes, the high half only where it is non-zero
    uint s[32];
    for (int k = 0; k < 32; ++k) s[k] = 0;
    uint ors = 0;
    for (uint i = first; i < end; ++i) {
        const uint u = residual(shifted, qc, count, cand, ci.order, ci.shift, ci.narrow != 0, i);
        ors |= u;
        for (int k = 0; k < 15; ++k) s[k] += u >> k;
        if ((u >> 15) != 0) {
            for (int k = 15; k < 32; ++k) s[k] += u >> k;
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
        for (uint i = first; i < end; ++i) {
            const uint u = residual(shifted, qc, count, cand, ci.order, ci.shift, false, i);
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
static inline void partition_bits(uint n, threadgroup const ushort* c, thread uint& bits0, thread uint& bits1) {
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
    // escape: verbatim residuals of a width set by the largest, unless that needs more than 31 bits;
    // the OR of the folded residuals has its highest bit at the highest b with c[b] != 0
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

static inline uint2 group_sum(uint2 value, threadgroup uint2* partial, uint simd_lane, uint simd_group,
                              uint simd_groups) {
    const uint2 s = simd_sum(value);
    if (simd_lane == 0) partial[simd_group] = s;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint2 total = 0;
    for (uint g = 0; g < simd_groups; ++g) total += partial[g];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    return total;
}

// one threadgroup of 256 per candidate: the cheapest Rice coding over every partition order, folding the
// finest partitions' bit counts up two at a time, as calculate_rice_cost prices it
kernel void lpc_fold(device const ushort* counts [[buffer(0)]],
                     device const CandidateInfo* info [[buffer(1)]],
                     device uint* rice_out [[buffer(2)]],
                     constant PriceParams& params [[buffer(3)]],
                     uint cand [[threadgroup_position_in_grid]],
                     uint tid [[thread_position_in_threadgroup]],
                     uint simd_lane [[thread_index_in_simdgroup]],
                     uint simd_group [[simdgroup_index_in_threadgroup]],
                     uint simd_groups [[simdgroups_per_threadgroup]]) {
    threadgroup ushort tg_counts[kMaxParts][32];
    threadgroup ushort sizes[kMaxParts];
    threadgroup uint2 partial[32];

    const CandidateInfo ci = info[cand];
    const uint parts = 1u << ci.max_p;
    const uint p_size = params.bsize >> ci.max_p;
    if (tid < parts) {
        device const ushort* in = counts + (ulong(cand) * kMaxParts + tid) * 32;
        for (int k = 0; k < 32; ++k) tg_counts[tid][k] = in[k];
        // only the first partition holds warm-up samples, which aren't coded
        sizes[tid] = ushort(tid == 0 ? p_size - uint(ci.order) : p_size);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    uint best = 0xFFFFFFFFu;
    for (int level = ci.max_p; level >= 0; --level) {
        const uint level_parts = 1u << level;
        uint b0 = 0;
        uint b1 = 0;
        if (tid < level_parts) partition_bits(sizes[tid], tg_counts[tid], b0, b1);
        const uint2 totals = group_sum(uint2(b0, b1), partial, simd_lane, simd_group, simd_groups);
        best = min(best, min(4 * level_parts + totals.x, 5 * level_parts + totals.y));
        if (level == 0) break;

        // the next order's partitions, each the sum of two of these
        const uint next_parts = level_parts / 2;
        ushort merged[32];
        ushort merged_size = 0;
        if (tid < next_parts) {
            for (int k = 0; k < 32; ++k) merged[k] = ushort(tg_counts[2 * tid][k] + tg_counts[2 * tid + 1][k]);
            merged_size = ushort(sizes[2 * tid] + sizes[2 * tid + 1]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (tid < next_parts) {
            for (int k = 0; k < 32; ++k) tg_counts[tid][k] = merged[k];
            sizes[tid] = merged_size;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    if (tid == 0) rice_out[cand] = best;
}
