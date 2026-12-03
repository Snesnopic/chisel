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

static inline uint fold_residual(int sample, int pred) {
    return zigzag(as_type<int>(as_type<uint>(sample) - as_type<uint>(pred)));
}

// what the folded residuals of a partition are reduced to: how many have each bit set, written as
// counts[candidate][partition][bit]. Three ways of getting there, chosen by the partition's size.

// sum(u >> k) for k = 0..31 in 32-bit lanes, the high half only where it is non-zero; the counts follow as
// c[k] = s[k] - 2*s[k+1] when n * (OR of all u) fits 32 bits, which bounds every sum
struct SumsAcc {
    uint s[32];
    uint ors;
    uint n;
    void init() {
        for (int k = 0; k < 32; ++k) s[k] = 0;
        ors = 0;
        n = 0;
    }
    void add8(thread const uint* u) {
        for (int t = 0; t < 8; ++t) add(u[t]);
    }
    void add(uint u) {
        ors |= u;
        for (int k = 0; k < 15; ++k) s[k] += u >> k;
        if ((u >> 15) != 0) {
            for (int k = 15; k < 32; ++k) s[k] += u >> k;
        }
        n += 1;
    }
    bool exact() const { return ulong(n) * ulong(ors) <= 0xFFFFFFFFul; }
    void write(device ushort* out) const {
        for (int k = 0; k < 31; ++k) out[k] = ushort(s[k] - 2 * s[k + 1]);
        out[31] = ushort(s[31]);
    }
};

// every bit counted directly, for when the sums could have wrapped
struct BitsAcc {
    uint c[32];
    void init() {
        for (int k = 0; k < 32; ++k) c[k] = 0;
    }
    void add8(thread const uint* u) {
        for (int t = 0; t < 8; ++t) add(u[t]);
    }
    void add(uint u) {
        for (int k = 0; k < 32; ++k) c[k] += (u >> k) & 1u;
    }
    void write(device ushort* out) const {
        for (int k = 0; k < 32; ++k) out[k] = ushort(c[k]);
    }
};

// 32 counters bit-sliced into M words, word l holding bit l of every bit position's count: adding u is a
// ripple carry through M words. Exact for counts below 2^M, so M covers the partition's size.
template <int M>
struct SlicedAcc {
    uint v[M];
    void init() {
        for (int l = 0; l < M; ++l) v[l] = 0;
    }
    void add(uint u) {
        uint carry = u;
        for (int l = 0; l < M; ++l) {
            const uint t = v[l] & carry;
            v[l] ^= carry;
            carry = t;
        }
    }
    // eight values at once: a carry-save tree turns them into a 4-bit count per bit position, which is
    // then added into the counters with one carry chain
    void add8(thread const uint* u) {
        if (M < 4) {
            for (int t = 0; t < 8; ++t) add(u[t]);
            return;
        }
        uint x = u[0] ^ u[1];
        const uint s0 = x ^ u[2];
        const uint k0 = (u[0] & u[1]) | (x & u[2]);
        x = u[3] ^ u[4];
        const uint s1 = x ^ u[5];
        const uint k1 = (u[3] & u[4]) | (x & u[5]);
        x = s0 ^ s1;
        const uint s2 = x ^ u[6];
        const uint k2 = (s0 & s1) | (x & u[6]);
        const uint b0 = s2 ^ u[7];
        const uint k3 = s2 & u[7];
        x = k0 ^ k1;
        const uint t0 = x ^ k2;
        const uint m0 = (k0 & k1) | (x & k2);
        const uint b1 = t0 ^ k3;
        const uint m1 = t0 & k3;
        const uint b2 = m0 ^ m1;
        const uint b3 = m0 & m1;
        uint carry = v[0] & b0;
        v[0] ^= b0;
        const uint b[4] = {b0, b1, b2, b3};
        for (int l = 1; l < 4; ++l) {
            const uint y = v[l] ^ b[l];
            const uint c2 = (v[l] & b[l]) | (y & carry);
            v[l] = y ^ carry;
            carry = c2;
        }
        for (int l = 4; l < M; ++l) {
            const uint t = v[l] & carry;
            v[l] ^= carry;
            carry = t;
        }
    }
    // four counts at a time, one per byte (a count stays below 2^M <= 256)
    void write(device ushort* out) const {
        for (int b = 0; b < 8; ++b) {
            uint packed = 0;
            for (int l = 0; l < M; ++l) packed += ((v[l] >> b) & 0x01010101u) << l;
            out[b] = ushort(packed & 0xFFu);
            out[b + 8] = ushort((packed >> 8) & 0xFFu);
            out[b + 16] = ushort((packed >> 16) & 0xFFu);
            out[b + 24] = ushort(packed >> 24);
        }
    }
};

// the folded residuals of samples [first, end) into acc: eight (then four, then one) at a time, the
// coefficients from threadgroup memory. For eight, taps go four at a time over a window of samples indexed
// statically: sliding a window through registers one tap at a time cost more than the multiplies
template <typename Acc>
static inline void scan(device const int* shifted, threadgroup const int (*taps)[32], uint lane, int ord,
                        int shift, bool narrow, uint first, uint end, thread Acc& acc) {
    uint i = first;
    if (narrow) {
        for (; i + 8 <= end; i += 8) {
            int a[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            for (int j0 = 0; j0 < ord; j0 += 4) {
                // x[m] = shifted[i - 1 - j0 - 3 + m]; below 0 only where the coefficient is 0
                const int base = int(i) - 4 - j0;
                int x[11];
                for (int m = 0; m < 11; ++m) x[m] = shifted[max(base + m, 0)];
                for (int d = 0; d < 4; ++d) {
                    const int c = taps[j0 + d][lane];
                    for (int t = 0; t < 8; ++t) a[t] += c * x[3 + t - d];
                }
            }
            uint u[8];
            for (int t = 0; t < 8; ++t) u[t] = fold_residual(shifted[i + t], a[t] >> shift);
            acc.add8(u);
        }
        for (; i + 4 <= end; i += 4) {
            int a[4] = {0, 0, 0, 0};
            int w[4];
            for (int t = 1; t < 4; ++t) w[t] = shifted[i - 1 + t];
            for (int j = 0; j < ord; ++j) {
                w[0] = shifted[i - 1 - j];
                const int c = taps[j][lane];
                for (int t = 0; t < 4; ++t) a[t] += c * w[t];
                for (int t = 3; t > 0; --t) w[t] = w[t - 1];
            }
            for (int t = 0; t < 4; ++t) acc.add(fold_residual(shifted[i + t], a[t] >> shift));
        }
        for (; i < end; ++i) {
            int a = 0;
            for (int j = 0; j < ord; ++j) a += taps[j][lane] * shifted[i - 1 - j];
            acc.add(fold_residual(shifted[i], a >> shift));
        }
    } else {
        for (; i + 8 <= end; i += 8) {
            long a[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            for (int j0 = 0; j0 < ord; j0 += 4) {
                // x[m] = shifted[i - 1 - j0 - 3 + m]; below 0 only where the coefficient is 0
                const int base = int(i) - 4 - j0;
                int x[11];
                for (int m = 0; m < 11; ++m) x[m] = shifted[max(base + m, 0)];
                for (int d = 0; d < 4; ++d) {
                    const long c = taps[j0 + d][lane];
                    for (int t = 0; t < 8; ++t) a[t] += c * long(x[3 + t - d]);
                }
            }
            uint u[8];
            for (int t = 0; t < 8; ++t) {
                u[t] = fold_residual(shifted[i + t], as_type<int>(uint(as_type<ulong>(a[t] >> shift))));
            }
            acc.add8(u);
        }
        for (; i + 4 <= end; i += 4) {
            long a[4] = {0, 0, 0, 0};
            int w[4];
            for (int t = 1; t < 4; ++t) w[t] = shifted[i - 1 + t];
            for (int j = 0; j < ord; ++j) {
                w[0] = shifted[i - 1 - j];
                const long c = taps[j][lane];
                for (int t = 0; t < 4; ++t) a[t] += c * long(w[t]);
                for (int t = 3; t > 0; --t) w[t] = w[t - 1];
            }
            for (int t = 0; t < 4; ++t) {
                acc.add(fold_residual(shifted[i + t], as_type<int>(uint(as_type<ulong>(a[t] >> shift)))));
            }
        }
        for (; i < end; ++i) {
            long a = 0;
            for (int j = 0; j < ord; ++j) a += long(taps[j][lane]) * long(shifted[i - 1 - j]);
            acc.add(fold_residual(shifted[i], as_type<int>(uint(as_type<ulong>(a >> shift)))));
        }
    }
}

template <int M>
static inline void sliced(device const int* shifted, threadgroup const int (*taps)[32], uint lane, int ord,
                          int shift, bool narrow, uint first, uint end, device ushort* out) {
    SlicedAcc<M> acc;
    acc.init();
    scan(shifted, taps, lane, ord, shift, narrow, first, end, acc);
    acc.write(out);
}

// one thread per (candidate, finest partition), in threadgroups of 32 candidates by 8 partitions: the
// candidates of a SIMD group sit side by side and read the same samples, their coefficients staged in
// threadgroup memory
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
    const bool narrow = ci.narrow != 0;
    device ushort* out = counts + (ulong(cand) * kMaxParts + q) * 32;

    // bits enough for any count up to the partition's size
    switch (32 - clz(p_size)) {
        case 1: sliced<1>(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, out); return;
        case 2: sliced<2>(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, out); return;
        case 3: sliced<3>(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, out); return;
        case 4: sliced<4>(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, out); return;
        case 5: sliced<5>(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, out); return;
        case 6: sliced<6>(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, out); return;
        case 7: sliced<7>(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, out); return;
        case 8: sliced<8>(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, out); return;
        default: break;
    }
    // a partition of 256 residuals or more (blocks that aren't a power of two)
    SumsAcc sums;
    sums.init();
    scan(shifted, taps, tpos.x, ci.order, ci.shift, narrow, first, end, sums);
    if (sums.exact()) {
        sums.write(out);
        return;
    }
    BitsAcc bits;
    bits.init();
    scan(shifted, taps, tpos.x, ci.order, ci.shift, false, first, end, bits);
    bits.write(out);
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
    // 32-bit throughout: s saturates at kSat, and past it every bits(k) from there down is above kCostCap
    const uint kSat = 1u << 23;
    uint s = min(c[31], kSat);
    int high = c[31] ? 31 : -1;
    uint best1 = kCostCap;
    uint best0 = kCostCap;
    uint nk = n * 31;
    for (int k = 30; k >= 0; --k) {
        s = min(2 * s + c[k], kSat);
        if (high < 0 && c[k] != 0) high = k;
        const uint bits = nk + s;
        nk -= n;
        best1 = min(best1, bits);
        if (k <= 14) best0 = min(best0, bits);
    }
    if (high <= 30) {
        const uint escape_bps = high < 0 ? 0u : uint(max(high + 1, 1));
        const uint escape_bits = 5u + escape_bps * n;
        best0 = min(best0, escape_bits);
        best1 = min(best1, escape_bits);
    }
    bits0 = best0;
    bits1 = best1;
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
