// OpenCL C 1.2 version of flac_lpc.metal, with the same arithmetic, so any device gives the CPU's costs:
// its templates are macros here, and the fold's SIMD shuffles go through local memory

// per candidate, from the host: order, shift, whether every partial sum fits an int32, finest partition order
typedef struct {
    int order;
    int shift;
    int narrow;
    int max_p;
} CandidateInfo;

#define MAX_PARTS 256u
// per-partition costs above this can't make the cheapest coding (see flac_lpc.metal)
#define COST_CAP (1u << 22)

uint zigzag(int r) {
    return (as_uint(r) << 1) ^ as_uint(r >> 31);
}

uint fold_residual(int sample, int pred) {
    return zigzag(as_int(as_uint(sample) - as_uint(pred)));
}

int low32(long a) {
    return as_int((uint)as_ulong(a));
}

// sum(u >> k) for k = 0..31; the counts follow as c[k] = s[k] - 2*s[k+1] when n * (OR of all u) fits 32 bits
typedef struct {
    uint s[32];
    uint ors;
    uint n;
} SumsAcc;

void sums_init(SumsAcc* a) {
    for (int k = 0; k < 32; ++k) a->s[k] = 0;
    a->ors = 0;
    a->n = 0;
}

void sums_add(SumsAcc* a, uint u) {
    a->ors |= u;
    for (int k = 0; k < 15; ++k) a->s[k] += u >> k;
    if ((u >> 15) != 0) {
        for (int k = 15; k < 32; ++k) a->s[k] += u >> k;
    }
    a->n += 1;
}

void sums_add8(SumsAcc* a, const uint* u) {
    for (int t = 0; t < 8; ++t) sums_add(a, u[t]);
}

bool sums_exact(const SumsAcc* a) {
    return (ulong)a->n * (ulong)a->ors <= 0xFFFFFFFFul;
}

void sums_write(const SumsAcc* a, __global ushort* out) {
    for (int k = 0; k < 31; ++k) out[k] = (ushort)(a->s[k] - 2 * a->s[k + 1]);
    out[31] = (ushort)a->s[31];
}

// every bit counted directly, for when the sums could have wrapped
typedef struct {
    uint c[32];
} BitsAcc;

void bits_init(BitsAcc* a) {
    for (int k = 0; k < 32; ++k) a->c[k] = 0;
}

void bits_add(BitsAcc* a, uint u) {
    for (int k = 0; k < 32; ++k) a->c[k] += (u >> k) & 1u;
}

void bits_add8(BitsAcc* a, const uint* u) {
    for (int t = 0; t < 8; ++t) bits_add(a, u[t]);
}

void bits_write(const BitsAcc* a, __global ushort* out) {
    for (int k = 0; k < 32; ++k) out[k] = (ushort)a->c[k];
}

// 32 counters bit-sliced into M words, word l holding bit l of every bit position's count; eight values go in
// through a carry-save tree. Exact for counts below 2^M.
#define DEFINE_SLICED(M)                                                                                   \
    typedef struct {                                                                                       \
        uint v[(M) < 4 ? 4 : (M)];                                                                         \
    } Sliced##M;                                                                                           \
    void sliced##M##_init(Sliced##M* a) {                                                                  \
        for (int l = 0; l < (M); ++l) a->v[l] = 0;                                                         \
    }                                                                                                      \
    void sliced##M##_add(Sliced##M* a, uint u) {                                                           \
        uint carry = u;                                                                                    \
        for (int l = 0; l < (M); ++l) {                                                                    \
            const uint t = a->v[l] & carry;                                                                \
            a->v[l] ^= carry;                                                                              \
            carry = t;                                                                                     \
        }                                                                                                  \
    }                                                                                                      \
    void sliced##M##_add8(Sliced##M* a, const uint* u) {                                                   \
        if ((M) < 4) {                                                                                     \
            for (int t = 0; t < 8; ++t) sliced##M##_add(a, u[t]);                                          \
            return;                                                                                        \
        }                                                                                                  \
        uint x = u[0] ^ u[1];                                                                              \
        const uint s0 = x ^ u[2];                                                                          \
        const uint k0 = (u[0] & u[1]) | (x & u[2]);                                                        \
        x = u[3] ^ u[4];                                                                                   \
        const uint s1 = x ^ u[5];                                                                          \
        const uint k1 = (u[3] & u[4]) | (x & u[5]);                                                        \
        x = s0 ^ s1;                                                                                       \
        const uint s2 = x ^ u[6];                                                                          \
        const uint k2 = (s0 & s1) | (x & u[6]);                                                            \
        const uint b0 = s2 ^ u[7];                                                                         \
        const uint k3 = s2 & u[7];                                                                         \
        x = k0 ^ k1;                                                                                       \
        const uint t0 = x ^ k2;                                                                            \
        const uint m0 = (k0 & k1) | (x & k2);                                                              \
        const uint b1 = t0 ^ k3;                                                                           \
        const uint m1 = t0 & k3;                                                                           \
        const uint b2 = m0 ^ m1;                                                                           \
        const uint b3 = m0 & m1;                                                                           \
        uint carry = a->v[0] & b0;                                                                         \
        a->v[0] ^= b0;                                                                                     \
        const uint b[4] = {b0, b1, b2, b3};                                                                \
        for (int l = 1; l < 4; ++l) {                                                                      \
            const uint y = a->v[l] ^ b[l];                                                                 \
            const uint c2 = (a->v[l] & b[l]) | (y & carry);                                                \
            a->v[l] = y ^ carry;                                                                           \
            carry = c2;                                                                                    \
        }                                                                                                  \
        for (int l = 4; l < (M); ++l) {                                                                    \
            const uint t = a->v[l] & carry;                                                                \
            a->v[l] ^= carry;                                                                              \
            carry = t;                                                                                     \
        }                                                                                                  \
    }                                                                                                      \
    void sliced##M##_write(const Sliced##M* a, __global ushort* out) {                                     \
        for (int b = 0; b < 8; ++b) {                                                                      \
            uint packed = 0;                                                                               \
            for (int l = 0; l < (M); ++l) packed += ((a->v[l] >> b) & 0x01010101u) << l;                   \
            out[b] = (ushort)(packed & 0xFFu);                                                             \
            out[b + 8] = (ushort)((packed >> 8) & 0xFFu);                                                  \
            out[b + 16] = (ushort)((packed >> 16) & 0xFFu);                                                \
            out[b + 24] = (ushort)(packed >> 24);                                                          \
        }                                                                                                  \
    }

DEFINE_SLICED(1)
DEFINE_SLICED(2)
DEFINE_SLICED(3)
DEFINE_SLICED(4)
DEFINE_SLICED(5)
DEFINE_SLICED(6)
DEFINE_SLICED(7)
DEFINE_SLICED(8)

// the folded residuals of samples [first, end) into an accumulator, eight (then four, then one) at a time,
// as scan in flac_lpc.metal
#define DEFINE_SCAN(NAME, ACC, ADD, ADD8)                                                                  \
    void NAME(__global const int* shifted, __local const int (*taps)[32], uint lane, int ord, int shift,  \
              bool narrow, uint first, uint end, ACC* acc) {                                               \
        uint i = first;                                                                                    \
        if (narrow) {                                                                                      \
            for (; i + 8 <= end; i += 8) {                                                                 \
                int a[8] = {0, 0, 0, 0, 0, 0, 0, 0};                                                       \
                for (int j0 = 0; j0 < ord; j0 += 4) {                                                      \
                    const int base = (int)i - 4 - j0;                                                      \
                    int x[11];                                                                             \
                    for (int m = 0; m < 11; ++m) x[m] = shifted[max(base + m, 0)];                         \
                    for (int d = 0; d < 4; ++d) {                                                          \
                        const int c = taps[j0 + d][lane];                                                  \
                        for (int t = 0; t < 8; ++t) a[t] += c * x[3 + t - d];                              \
                    }                                                                                      \
                }                                                                                          \
                uint u[8];                                                                                 \
                for (int t = 0; t < 8; ++t) u[t] = fold_residual(shifted[i + t], a[t] >> shift);          \
                ADD8(acc, u);                                                                              \
            }                                                                                              \
            for (; i + 4 <= end; i += 4) {                                                                 \
                int a[4] = {0, 0, 0, 0};                                                                   \
                int w[4];                                                                                  \
                for (int t = 1; t < 4; ++t) w[t] = shifted[i - 1 + t];                                     \
                for (int j = 0; j < ord; ++j) {                                                            \
                    w[0] = shifted[i - 1 - j];                                                             \
                    const int c = taps[j][lane];                                                           \
                    for (int t = 0; t < 4; ++t) a[t] += c * w[t];                                          \
                    for (int t = 3; t > 0; --t) w[t] = w[t - 1];                                           \
                }                                                                                          \
                for (int t = 0; t < 4; ++t) ADD(acc, fold_residual(shifted[i + t], a[t] >> shift));       \
            }                                                                                              \
            for (; i < end; ++i) {                                                                         \
                int a = 0;                                                                                 \
                for (int j = 0; j < ord; ++j) a += taps[j][lane] * shifted[i - 1 - j];                     \
                ADD(acc, fold_residual(shifted[i], a >> shift));                                           \
            }                                                                                              \
        } else {                                                                                           \
            for (; i + 8 <= end; i += 8) {                                                                 \
                long a[8] = {0, 0, 0, 0, 0, 0, 0, 0};                                                      \
                for (int j0 = 0; j0 < ord; j0 += 4) {                                                      \
                    const int base = (int)i - 4 - j0;                                                      \
                    int x[11];                                                                             \
                    for (int m = 0; m < 11; ++m) x[m] = shifted[max(base + m, 0)];                         \
                    for (int d = 0; d < 4; ++d) {                                                          \
                        const long c = taps[j0 + d][lane];                                                 \
                        for (int t = 0; t < 8; ++t) a[t] += c * (long)x[3 + t - d];                        \
                    }                                                                                      \
                }                                                                                          \
                uint u[8];                                                                                 \
                for (int t = 0; t < 8; ++t) u[t] = fold_residual(shifted[i + t], low32(a[t] >> shift));   \
                ADD8(acc, u);                                                                              \
            }                                                                                              \
            for (; i + 4 <= end; i += 4) {                                                                 \
                long a[4] = {0, 0, 0, 0};                                                                  \
                int w[4];                                                                                  \
                for (int t = 1; t < 4; ++t) w[t] = shifted[i - 1 + t];                                     \
                for (int j = 0; j < ord; ++j) {                                                            \
                    w[0] = shifted[i - 1 - j];                                                             \
                    const long c = taps[j][lane];                                                          \
                    for (int t = 0; t < 4; ++t) a[t] += c * (long)w[t];                                    \
                    for (int t = 3; t > 0; --t) w[t] = w[t - 1];                                           \
                }                                                                                          \
                for (int t = 0; t < 4; ++t) {                                                              \
                    ADD(acc, fold_residual(shifted[i + t], low32(a[t] >> shift)));                         \
                }                                                                                          \
            }                                                                                              \
            for (; i < end; ++i) {                                                                         \
                long a = 0;                                                                                \
                for (int j = 0; j < ord; ++j) a += (long)taps[j][lane] * (long)shifted[i - 1 - j];         \
                ADD(acc, fold_residual(shifted[i], low32(a >> shift)));                                    \
            }                                                                                              \
        }                                                                                                  \
    }

DEFINE_SCAN(scan_sums, SumsAcc, sums_add, sums_add8)
DEFINE_SCAN(scan_bits, BitsAcc, bits_add, bits_add8)
DEFINE_SCAN(scan_sliced1, Sliced1, sliced1_add, sliced1_add8)
DEFINE_SCAN(scan_sliced2, Sliced2, sliced2_add, sliced2_add8)
DEFINE_SCAN(scan_sliced3, Sliced3, sliced3_add, sliced3_add8)
DEFINE_SCAN(scan_sliced4, Sliced4, sliced4_add, sliced4_add8)
DEFINE_SCAN(scan_sliced5, Sliced5, sliced5_add, sliced5_add8)
DEFINE_SCAN(scan_sliced6, Sliced6, sliced6_add, sliced6_add8)
DEFINE_SCAN(scan_sliced7, Sliced7, sliced7_add, sliced7_add8)
DEFINE_SCAN(scan_sliced8, Sliced8, sliced8_add, sliced8_add8)

#define SLICED_CASE(M)                                                                                     \
    case M: {                                                                                              \
        Sliced##M acc;                                                                                     \
        sliced##M##_init(&acc);                                                                            \
        scan_sliced##M(shifted, taps, lane, ci.order, ci.shift, narrow, first, end, &acc);                 \
        sliced##M##_write(&acc, out);                                                                      \
        return;                                                                                            \
    }

// one work-item per (candidate, finest partition), in work-groups 32 candidates wide: the coefficients of
// those 32 are staged in local memory
__kernel void lpc_counts(__global const int* shifted, __global const int* qc, __global const CandidateInfo* info,
                         __global ushort* counts, const uint bsize, const uint count) {
    __local int taps[32][32];
    const uint cand = get_global_id(0);
    const uint q = get_global_id(1);
    const uint lane = get_local_id(0);
    const bool real = cand < count;
    CandidateInfo ci = {0, 0, 1, 0};
    if (real) ci = info[cand];
    for (uint j = get_local_id(1); j < 32; j += get_local_size(1)) {
        taps[j][lane] = (real && (int)j < ci.order) ? qc[j * count + cand] : 0;
    }
    barrier(CLK_LOCAL_MEM_FENCE);
    if (!real) return;
    const uint parts = 1u << ci.max_p;
    if (q >= parts) return;
    const uint p_size = bsize >> ci.max_p;
    const uint end = (q + 1) * p_size;
    const uint first = max(q * p_size, (uint)ci.order);
    const bool narrow = ci.narrow != 0;
    __global ushort* out = counts + ((ulong)cand * MAX_PARTS + q) * 32;

    // bits enough for any count up to the partition's size
    switch (32 - clz(p_size)) {
        SLICED_CASE(1)
        SLICED_CASE(2)
        SLICED_CASE(3)
        SLICED_CASE(4)
        SLICED_CASE(5)
        SLICED_CASE(6)
        SLICED_CASE(7)
        SLICED_CASE(8)
        default: break;
    }
    // a partition of 256 residuals or more (blocks that aren't a power of two)
    SumsAcc sums;
    sums_init(&sums);
    scan_sums(shifted, taps, lane, ci.order, ci.shift, narrow, first, end, &sums);
    if (sums_exact(&sums)) {
        sums_write(&sums, out);
        return;
    }
    BitsAcc bits;
    bits_init(&bits);
    scan_bits(shifted, taps, lane, ci.order, ci.shift, false, first, end, &bits);
    bits_write(&bits, out);
}

// bits of one partition with 4-bit (method 0) and 5-bit (method 1) Rice parameters, escape included, from its
// residual count and how many residuals have each bit set: partition_bits in flac_lpc.metal
void partition_bits(uint n, const uint* c, uint* bits0, uint* bits1) {
    const uint sat = 1u << 23;
    uint s = min(c[31], sat);
    int high = c[31] ? 31 : -1;
    uint best1 = COST_CAP;
    uint best0 = COST_CAP;
    uint nk = n * 31;
    for (int k = 30; k >= 0; --k) {
        s = min(2 * s + c[k], sat);
        if (high < 0 && c[k] != 0) high = k;
        const uint bits = nk + s;
        nk -= n;
        best1 = min(best1, bits);
        if (k <= 14) best0 = min(best0, bits);
    }
    if (high <= 30) {
        const uint escape_bps = high < 0 ? 0u : (uint)max(high + 1, 1);
        const uint escape_bits = 5u + escape_bps * n;
        best0 = min(best0, escape_bits);
        best1 = min(best1, escape_bits);
    }
    *bits0 = best0;
    *bits1 = best1;
}

// one work-group of 32 per candidate: the cheapest Rice coding over every partition order, as lpc_fold in
// flac_lpc.metal, with the sums across lanes and the pairing of partitions done in local memory
__kernel void lpc_fold(__global const ushort* counts, __global const CandidateInfo* info, __global uint* rice_out,
                       const uint bsize, const uint count) {
    __local uint red0[32];
    __local uint red1[32];
    __local uint xc[32][32];
    __local uint xn[32];
    const uint cand = get_group_id(0);
    const uint lane = get_local_id(0);
    if (cand >= count) return;
    const CandidateInfo ci = info[cand];
    const int max_p = ci.max_p;
    const uint p_size = bsize >> max_p;
    const int top = min(max_p, 5);
    const int local_levels = max_p - top;
    const uint per_lane = 1u << local_levels;
    const uint lane_parts = 1u << top;
    __global const ushort* base = counts + (ulong)cand * MAX_PARTS * 32;
    uint best = 0xFFFFFFFFu;

    // levels max_p .. top + 1, each lane over its own finest partitions [lane * per_lane, (lane + 1) * per_lane)
    for (int d = 0; d < local_levels; ++d) {
        const uint span = 1u << d;
        uint b0 = 0;
        uint b1 = 0;
        for (uint m = 0; m < (per_lane >> d); ++m) {
            const uint first = lane * per_lane + m * span;
            uint c[32];
            for (int k = 0; k < 32; ++k) c[k] = 0;
            for (uint t = 0; t < span; ++t) {
                __global const ushort* in = base + (first + t) * 32;
                for (int k = 0; k < 32; ++k) c[k] += in[k];
            }
            const uint n = span * p_size - (first == 0 ? (uint)ci.order : 0u);
            uint p0;
            uint p1;
            partition_bits(n, c, &p0, &p1);
            b0 += p0;
            b1 += p1;
        }
        red0[lane] = b0;
        red1[lane] = b1;
        barrier(CLK_LOCAL_MEM_FENCE);
        if (lane == 0) {
            uint t0 = 0;
            uint t1 = 0;
            for (int l = 0; l < 32; ++l) {
                t0 += red0[l];
                t1 += red1[l];
            }
            const uint parts = 1u << (max_p - d);
            best = min(best, min(4 * parts + t0, 5 * parts + t1));
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }

    // the lane's partition at level top
    uint c[32];
    for (int k = 0; k < 32; ++k) c[k] = 0;
    uint n = 0;
    if (lane < lane_parts) {
        for (uint t = 0; t < per_lane; ++t) {
            __global const ushort* in = base + (lane * per_lane + t) * 32;
            for (int k = 0; k < 32; ++k) c[k] += in[k];
        }
        n = per_lane * p_size - (lane == 0 ? (uint)ci.order : 0u);
    }
    for (int level = top; level >= 0; --level) {
        const uint parts = 1u << level;
        uint b0 = 0;
        uint b1 = 0;
        if (lane < parts) partition_bits(n, c, &b0, &b1);
        red0[lane] = b0;
        red1[lane] = b1;
        if (level > 0) {
            for (int k = 0; k < 32; ++k) xc[k][lane] = c[k];
            xn[lane] = n;
        }
        barrier(CLK_LOCAL_MEM_FENCE);
        if (lane == 0) {
            uint t0 = 0;
            uint t1 = 0;
            for (int l = 0; l < 32; ++l) {
                t0 += red0[l];
                t1 += red1[l];
            }
            best = min(best, min(4 * parts + t0, 5 * parts + t1));
        }
        // lane l takes partitions 2l and 2l + 1 of this level, the lanes that hold the next level's partitions
        if (level > 0 && lane < 16) {
            for (int k = 0; k < 32; ++k) c[k] = xc[k][2 * lane] + xc[k][2 * lane + 1];
            n = xn[2 * lane] + xn[2 * lane + 1];
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }
    if (lane == 0) rice_out[cand] = best;
}
