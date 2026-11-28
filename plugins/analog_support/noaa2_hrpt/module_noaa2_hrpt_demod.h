#pragma once

#include "modules/demod/module_demod_base.h"
#include "common/dsp/demod/quadrature_demod.h"
#include "common/dsp/utils/real_to_complex.h"
#include "common/dsp/utils/freq_shift.h"
#include "common/dsp/filter/fir.h"
#include "common/dsp/filter/decimating_fir.h"
#include "common/dsp/resamp/rational_resampler.h"
#include "common/dsp/io/wav_writer.h"
#include "common/audio/audio_sink.h"

#include <vector>

namespace noaa2_hrpt
{
    class NOAA2HRPTDemodModule : public demod::BaseDemodModule
    {
    protected:
        // Front-end runs at d_samplerate and decimates to ~500 kS/s before the
        // FM demodulators: the 99 kHz subcarrier only needs ~200 kHz, and the
        // 3 MS/s FIRs were the whole bottleneck on a phone.
        std::shared_ptr<dsp::DecimatingFIRBlock<complex_t>> filt1;
        std::shared_ptr<dsp::QuadratureDemodBlock> fm1;
        std::shared_ptr<dsp::RealToComplexBlock> rtc;
        std::shared_ptr<dsp::FreqShiftBlock> fsh;
        std::shared_ptr<dsp::FIRBlock<complex_t>> filt_lp;
        std::shared_ptr<dsp::QuadratureDemodBlock> fm2;
        std::shared_ptr<dsp::RationalResamplerBlock<float>> rsp;

        double fe_rate = 0.0; // rate after the front-end decimation
        int fe_decim = 1;

        // Playback-only path: anti-alias FIR + linear interpolation from
        // audio_samplerate down to play_samplerate (44100). The WAV / _audio.u8
        // output and the FIFO to the decoder stay at audio_samplerate.
        struct PlayResampler
        {
            std::vector<float> taps;
            std::vector<float> hist;
            std::vector<float> buf;
            std::vector<float> filtered;
            double step = 1.0;
            double rel = 0.0;
            float prev = 0.0f;

            void setup(double in_rate, double out_rate);
            void process(const int16_t *in, int n, std::vector<int16_t> &out);
        } play_rs;

        long play_samplerate = 44100;

        std::ofstream audio_out;

        bool save_wav = false;
        bool save_audio = false;
        bool play_audio = true;
        float audio_volume = 1.0f;
        double audio_phase = 0.0;
        std::shared_ptr<audio::AudioSink> audio_sink;

        long audio_samplerate = 120000;

    public:
        NOAA2HRPTDemodModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters);
        ~NOAA2HRPTDemodModule();
        void init();
        void stop();
        void process();
        void drawUI(bool window);

        bool enable_audio = false;

    public:
        static std::string getID();
        virtual std::string getIDM() { return getID(); };
        static std::vector<std::string> getParameters();
        static std::shared_ptr<ProcessingModule> getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters);
    };
}
