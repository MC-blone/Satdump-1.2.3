#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace metop
{
    /*
     * Coasting CCSDS ASM framer used by the MetOp "use_fix" path.
     *
     * Behaviour:
     *  - looks for ASMs with up to `max_asm_errors` bit errors, in either
     *    polarity;
     *  - once `lock_syncs` (default 5) ASMs have been found *consecutively*,
     *    exactly CADU_SIZE bits apart, the framer locks;
     *  - from then on it emits a CADU at *every predicted ASM position*, even
     *    when the ASM is missing or corrupted ("coasting"). That keeps
     *    Reed-Solomon decoding continuously instead of dropping a frame each
     *    time the ASM is hit;
     *  - the predicted position is the last confirmed ASM position + N *
     *    CADU_SIZE, i.e. it always continues from the last place that locked;
     *  - a small forward snap (a few bits) re-aligns the prediction if the bit
     *    stream slipped;
     *  - a bit ring buffer keeps CADUs that straddle two input blocks.
     *
     * Frames emitted without a confirmed ASM are flagged through `asm_ok`, so
     * the caller can count "coasted" frames separately.
     *
     * The framer never touches the normal deframer: the caller only uses its
     * output while the main deframer is NOSYNC.
     */
    class ASMFixFramer
    {
    public:
        ASMFixFramer(int cadu_bits, uint32_t asm_word = 0x1ACFFC1Du, int max_asm_errors = 4, int lock_syncs = 5)
            : d_cadu_bits(cadu_bits < 64 ? 64 : cadu_bits),
              d_max_errors(clamp_int(max_asm_errors, 0, 12)),
              d_lock_syncs(clamp_int(lock_syncs, 1, 100)),
              d_asm(asm_word),
              d_asm_inv(asm_word ^ 0xFFFFFFFFu)
        {
            int ring = 64;
            while (ring < d_cadu_bits + 64)
                ring <<= 1;
            d_ring_mask = (uint64_t)ring - 1;
            d_ring.assign((size_t)ring, 0);
        }

        void reset()
        {
            d_pos = 0;
            d_shifter = 0;
            d_locked = false;
            d_consec = 0;
            d_have_last = false;
            d_last_start = 0;
            d_next_start = 0;
            d_next_inv = false;
            d_next_asm_ok = false;
            d_block_best = 32;
            d_block_hits = 0;
            d_total_hits = 0;
            d_frames = 0;
            d_coasted = 0;
            d_dropped = 0;
        }

        bool canWork() const { return (d_cadu_bits % 8) == 0; }
        int  caduBits() const { return d_cadu_bits; }
        int  caduBytes() const { return d_cadu_bits / 8; }
        int  maxASMErrors() const { return d_max_errors; }
        int  lockSyncs() const { return d_lock_syncs; }

        bool locked() const { return d_locked; }
        int  consecutive() const { return d_consec; }

        int      lastBlockBestDistance() const { return d_block_best; }
        int      lastBlockHits() const { return d_block_hits; }
        uint64_t asmHits() const { return d_total_hits; }
        uint64_t framesEmitted() const { return d_frames; }
        uint64_t framesCoasted() const { return d_coasted; }
        uint64_t dropped() const { return d_dropped; }

        /*
         * Feed unpacked bits (one byte per bit, Viterbi3_4 output layout) and
         * collect CADUs as packed bytes. `asm_ok` (optional) receives one flag
         * per emitted frame: 1 = ASM confirmed, 0 = coasted.
         */
        int work(const uint8_t *input, int size, uint8_t *output, int max_frames, uint8_t *asm_ok = nullptr)
        {
            d_block_best = 32;
            d_block_hits = 0;

            if (!canWork() || size <= 0)
                return 0;

            const int frame_bytes = d_cadu_bits / 8;
            const uint64_t cadu_bits = (uint64_t)d_cadu_bits;
            int frames = 0;

            for (int i = 0; i < size; i++)
            {
                const uint8_t bit = input[i] ? 1 : 0;
                d_ring[(size_t)(d_pos & d_ring_mask)] = bit;
                d_shifter = (d_shifter << 1) | (uint32_t)bit;
                d_pos++;

                if (d_pos < 32)
                    continue;

                const uint64_t window_start = d_pos - 32;

                // ---- ASM bookkeeping ----
                if (!d_locked)
                {
                    int e_norm, e_inv;
                    asm_distance(e_norm, e_inv);
                    const int best = e_norm < e_inv ? e_norm : e_inv;
                    if (best < d_block_best)
                        d_block_best = best;

                    if (best <= d_max_errors)
                    {
                        d_block_hits++;
                        d_total_hits++;

                        if (d_have_last && window_start == d_last_start + cadu_bits)
                            d_consec++;
                        else
                            d_consec = 1;

                        d_last_start = window_start;
                        d_prev_inv = (e_inv < e_norm);
                        d_have_last = true;

                        if (d_consec >= d_lock_syncs)
                        {
                            // Lock: the CADU that starts on this (the N-th
                            // confirmed) ASM is the first one we emit.
                            d_locked = true;
                            d_next_start = window_start;
                            d_next_inv = d_prev_inv;
                            d_next_asm_ok = true;
                        }
                    }
                }
                else if (window_start >= d_next_start && window_start - d_next_start <= 16)
                {
                    // Confirm (or re-align) the ASM of the CADU we are about to emit.
                    int e_norm, e_inv;
                    asm_distance(e_norm, e_inv);
                    const int best = e_norm < e_inv ? e_norm : e_inv;
                    if (best < d_block_best)
                        d_block_best = best;

                    if (best <= d_max_errors)
                    {
                        d_block_hits++;
                        d_total_hits++;
                        d_next_start = window_start; // forward snap on bit slip
                        d_next_inv = (e_inv < e_norm);
                        d_next_asm_ok = true;
                    }
                }

                // ---- Emit the CADU that ends on this bit ----
                if (d_locked && d_pos == d_next_start + cadu_bits)
                {
                    if (frames < max_frames && output)
                    {
                        write_frame(d_next_start, d_next_inv, output + (size_t)frames * frame_bytes);
                        if (asm_ok)
                            asm_ok[frames] = d_next_asm_ok ? 1 : 0;
                        d_frames++;
                        if (!d_next_asm_ok)
                            d_coasted++;
                        frames++;
                    }
                    else
                    {
                        d_dropped++;
                    }

                    d_next_start += cadu_bits;
                    d_next_asm_ok = false;
                }
            }

            return frames;
        }

    private:
        int      d_cadu_bits;
        int      d_max_errors;
        int      d_lock_syncs;
        uint32_t d_asm;
        uint32_t d_asm_inv;

        std::vector<uint8_t> d_ring; // one byte per bit, circular
        uint64_t d_ring_mask = 0;
        uint64_t d_pos = 0;
        uint32_t d_shifter = 0;

        bool     d_locked = false;
        int      d_consec = 0;
        bool     d_have_last = false;
        uint64_t d_last_start = 0;
        bool     d_prev_inv = false;

        uint64_t d_next_start = 0;
        bool     d_next_inv = false;
        bool     d_next_asm_ok = false;

        int      d_block_best = 32;
        int      d_block_hits = 0;
        uint64_t d_total_hits = 0;
        uint64_t d_frames = 0;
        uint64_t d_coasted = 0;
        uint64_t d_dropped = 0;

        static int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

        void asm_distance(int &e_norm, int &e_inv) const
        {
            e_norm = popcount32(d_shifter ^ d_asm);
            e_inv = popcount32(d_shifter ^ d_asm_inv);
        }

        static int popcount32(uint32_t v)
        {
#if defined(__GNUC__) || defined(__clang__)
            return __builtin_popcount(v);
#else
            v = v - ((v >> 1) & 0x55555555u);
            v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
            return (int)((((v + (v >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24);
#endif
        }

        void write_frame(uint64_t start, bool inv, uint8_t *out) const
        {
            const int frame_bytes = d_cadu_bits / 8;
            std::memset(out, 0, (size_t)frame_bytes);

            out[0] = (uint8_t)(d_asm >> 24);
            out[1] = (uint8_t)(d_asm >> 16);
            out[2] = (uint8_t)(d_asm >> 8);
            out[3] = (uint8_t)(d_asm >> 0);

            for (int b = 32; b < d_cadu_bits; b++)
            {
                const uint8_t bit = (uint8_t)(d_ring[(size_t)((start + (uint64_t)b) & d_ring_mask)] ^ (inv ? 1 : 0));
                if (bit)
                    out[b >> 3] |= (uint8_t)(1u << (7 - (b & 7)));
            }
        }
    };
} // namespace metop
