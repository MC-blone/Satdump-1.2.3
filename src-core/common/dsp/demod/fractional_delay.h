#pragma once

#include "common/dsp/block.h"

/*
Delay one branch (I or Q) of a complex stream by a fractional number
of samples. Used to align the two branches of OQPSK without having to
force the sample rate to exactly 2 samples/symbol.

Uses 4-point Catmull-Rom interpolation. The interpolation needs 2
samples of look-ahead, so the output stream is delayed by 2 samples
(irrelevant for a continuous demodulator).
*/
namespace dsp
{
    class FractionalDelayBlock : public Block<complex_t, complex_t>
    {
    private:
        static constexpr int HIST_SIZE = 64;
        static constexpr int HIST_MASK = HIST_SIZE - 1;

        float hist[HIST_SIZE];
        int hist_idx = 0;
        int hist_count = 0;

        // The interpolation has 2 samples of look-ahead. Delay the other
        // branch by the same amount so the *relative* offset stays exact.
        float other_prev1 = 0.0f;
        float other_prev2 = 0.0f;

        int delay_int = 0;
        float delay_frac = 0.0f;
        bool delay_real = false;

        void work();

    public:
        FractionalDelayBlock(std::shared_ptr<dsp::stream<complex_t>> input, float delay, bool delay_real = false);
    };
}
