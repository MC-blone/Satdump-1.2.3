#include "fractional_delay.h"
#include <algorithm>
#include <cmath>

namespace dsp
{
    FractionalDelayBlock::FractionalDelayBlock(std::shared_ptr<dsp::stream<complex_t>> input, float delay, bool delay_real)
        : Block(input), delay_real(delay_real)
    {
        // A full symbol of delay is the most we ever need (OQPSK = half a
        // symbol), keep some room for the interpolation history.
        delay = std::max(0.0f, std::min(delay, (float)(HIST_SIZE - 8)));
        delay_int = (int)floorf(delay);
        delay_frac = delay - (float)delay_int;

        for (int i = 0; i < HIST_SIZE; i++)
            hist[i] = 0.0f;
    }

    void FractionalDelayBlock::work()
    {
        int nsamples = input_stream->read();
        if (nsamples <= 0)
        {
            input_stream->flush();
            return;
        }

        const complex_t *in = input_stream->readBuf;
        complex_t *out = output_stream->writeBuf;

        // The interpolator needs x[n-delay-2] .. x[n-delay+1], so 4 samples
        // have to be buffered before the first interpolated output.
        const int needed = delay_int + 4;
        const float u = 1.0f - delay_frac;

        for (int i = 0; i < nsamples; i++)
        {
            float current = delay_real ? in[i].real : in[i].imag;
            float other = delay_real ? in[i].imag : in[i].real;
            hist[hist_idx] = current;

            // Same 2-sample latency as the interpolation, applied to the
            // branch that is not delayed. Without this the relative offset
            // would be delay + 2 samples instead of delay.
            float other_delayed = other_prev2;
            other_prev2 = other_prev1;
            other_prev1 = other;

            float delayed;
            if (hist_count >= needed)
            {
                float p0 = hist[(hist_idx + HIST_SIZE - (delay_int + 4)) & HIST_MASK];
                float p1 = hist[(hist_idx + HIST_SIZE - (delay_int + 3)) & HIST_MASK];
                float p2 = hist[(hist_idx + HIST_SIZE - (delay_int + 2)) & HIST_MASK];
                float p3 = hist[(hist_idx + HIST_SIZE - (delay_int + 1)) & HIST_MASK];

                // Catmull-Rom between p1 and p2, evaluated at 1-frac.
                delayed = p1 + 0.5f * u * (p2 - p0 + u * (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3 +
                                                          u * (3.0f * (p1 - p2) + p3 - p0)));
            }
            else
            {
                // Warm-up: keep the branch aligned with the other one.
                delayed = other_delayed;
            }

            if (delay_real)
            {
                out[i].real = delayed;
                out[i].imag = other_delayed;
            }
            else
            {
                out[i].real = other_delayed;
                out[i].imag = delayed;
            }

            hist_idx = (hist_idx + 1) & HIST_MASK;
            if (hist_count < HIST_SIZE)
                hist_count++;
        }

        input_stream->flush();
        output_stream->swap(nsamples);
    }
}
