#include "module_noaa2_hrpt_demod.h"
#include "common/dsp/filter/firdes.h"
#include "core/config.h"
#include "core/style.h"
#include "logger.h"
#include "imgui/imgui.h"
#include <volk/volk.h>
#include <vector>
#include <numeric>
#include <cmath>
#include <cstring>
#include <algorithm>

namespace noaa2_hrpt
{
    NOAA2HRPTDemodModule::NOAA2HRPTDemodModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters)
        : BaseDemodModule(input_file, output_file_hint, parameters)
    {
        if (parameters.count("save_wav") > 0)
            save_wav = parameters["save_wav"].get<bool>();
        if (parameters.count("save_audio") > 0)
            save_audio = parameters["save_audio"].get<bool>();
        if (parameters.count("audio_samplerate") > 0)
            audio_samplerate = parameters["audio_samplerate"].get<long>();

        // Keep the base class from forcing a resample (as generic_analog_demod does).
        MIN_SPS = 0.5f;
        MAX_SPS = 1e9f;

        // Fall back to d_samplerate so input_sps = 1.0 and does not throw.
        if (parameters.count("symbolrate") > 0)
            d_symbolrate = parameters["symbolrate"].get<int>();
        else
            d_symbolrate = (int)d_samplerate;

        name = "NOAA-2 HRPT Demodulator (FM)";
        show_freq = false;

        constellation.d_hscale = 1.0f;
        constellation.d_vscale = 0.5f;

        play_audio = true; // playback is on by default; the UI button mutes it
    }

    NOAA2HRPTDemodModule::~NOAA2HRPTDemodModule() {}

    void NOAA2HRPTDemodModule::init()
    {
        // Build the base class file source / AGC / FFT chain.  MIN_SPS/MAX_SPS are
        // wide enough that the input is not resampled; agc keeps the input rate.
        BaseDemodModule::initb();

        const double subcarrier = 99000.0;
        const double bw = 200000.0;

        // The 99 kHz subcarrier only carries ~200 kHz, so there is no point in
        // running the rest of the chain at the full input rate. Decimate right
        // after the band-pass to ~500 kS/s (x6 at 3 MS/s, x5 at 2.4 MS/s).
        // This is the single biggest speedup: both FIRs used to run at 3 MS/s.
        fe_decim = std::max(1, (int)std::lround(d_samplerate / 500000.0));
        fe_rate = d_samplerate / (double)fe_decim;
        while (fe_decim > 1 && fe_rate < 450000.0)
        {
            fe_decim--;
            fe_rate = d_samplerate / (double)fe_decim;
        }

        // 99 kHz subcarrier band-pass (200 kHz wide), decimating in the same
        // block so the filter only runs once per output sample.
        filt1 = std::make_shared<dsp::DecimatingFIRBlock<complex_t>>(
            agc->output_stream,
            dsp::firdes::band_pass(1.0, d_samplerate,
                                   subcarrier - bw / 2.0,
                                   subcarrier + bw / 2.0,
                                   10000.0),
            fe_decim);

        // First FM demodulation.
        fm1 = std::make_shared<dsp::QuadratureDemodBlock>(filt1->output_stream, 2.0f / float(M_PI));

        // real -> complex
        rtc = std::make_shared<dsp::RealToComplexBlock>(fm1->output_stream);

        // Shift the subcarrier to 0 Hz (at the decimated rate).
        fsh = std::make_shared<dsp::FreqShiftBlock>(rtc->output_stream, fe_rate, -subcarrier);

        // 40 kHz low-pass, now at ~500 kS/s instead of 3 MS/s.
        filt_lp = std::make_shared<dsp::FIRBlock<complex_t>>(
            fsh->output_stream,
            dsp::firdes::low_pass(1.0, fe_rate, 40000.0, 10000.0));

        // Second FM demodulation. A quadrature discriminator output scales with
        // 1/sample_rate, so compensate by fe_decim to keep exactly the same
        // output level the old 3 MS/s chain produced (otherwise the video would
        // clip inside the +/-1 clamp and decoding would break).
        // QuadratureDemodBlock stores 1/gain and multiplies by it, and the
        // phase step itself grows with 1/sample_rate: to keep the old output
        // level the gain ARGUMENT has to be multiplied by the decimation.
        fm2 = std::make_shared<dsp::QuadratureDemodBlock>(filt_lp->output_stream,
                                                          (2.0f / float(M_PI)) * (float)fe_decim);

        // Resample to the requested audio rate.
        const unsigned fe_int = (unsigned)std::lround(fe_rate);
        const unsigned g = std::gcd((unsigned)audio_samplerate, fe_int);
        rsp = std::make_shared<dsp::RationalResamplerBlock<float>>(
            fm2->output_stream,
            (unsigned)(audio_samplerate / g),
            (unsigned)(fe_int / g));

        // Playback only: proper anti-alias + interpolation to 44100.
        play_rs.setup((double)audio_samplerate, (double)play_samplerate);

        logger->info("Front-end : x" + std::to_string(fe_decim) + " decimation, " +
                     std::to_string((int)std::lround(fe_rate)) + " S/s");
        logger->info("Audio out : " + std::to_string(audio_samplerate) +
                     " Hz, playback " + std::to_string(play_samplerate) + " Hz");
    }

    void NOAA2HRPTDemodModule::PlayResampler::setup(double in_rate, double out_rate)
    {
        const double cutoff = out_rate * 0.36;
        const double transition = out_rate * 0.08;
        taps = dsp::firdes::low_pass(1.0, in_rate, cutoff, transition);
        hist.assign(taps.size() > 0 ? taps.size() - 1 : 0, 0.0f);
        buf.clear();
        filtered.clear();
        step = in_rate / out_rate;
        rel = 0.0;
        prev = 0.0f;
    }

    void NOAA2HRPTDemodModule::PlayResampler::process(const int16_t *in, int n, std::vector<int16_t> &out)
    {
        out.clear();
        if (n <= 0 || taps.empty() || step <= 0.0)
            return;

        const int nt = (int)taps.size();
        const size_t hsz = hist.size();

        buf.resize(hsz + (size_t)n);
        if (hsz)
            std::memcpy(buf.data(), hist.data(), hsz * sizeof(float));
        for (int i = 0; i < n; i++)
            buf[hsz + (size_t)i] = (float)in[i];

        filtered.resize((size_t)n);
        for (int i = 0; i < n; i++)
        {
            const float *src = &buf[(size_t)i];
            float acc = 0.0f;
            for (int j = 0; j < nt; j++)
                acc += src[j] * taps[(size_t)j];
            filtered[(size_t)i] = acc;
        }

        if (hsz)
            std::memcpy(hist.data(), &buf[hsz + (size_t)n - hsz], hsz * sizeof(float));

        out.reserve((size_t)((double)n / step) + 4);
        double p = rel;
        for (;;)
        {
            const int i = (int)std::floor(p);
            if (i + 1 > n - 1)
                break;

            const float a = (i < 0) ? prev : filtered[(size_t)i];
            const float b = filtered[(size_t)(i + 1)];
            const float f = (float)(p - (double)i);
            const float v = a + (b - a) * f;

            int iv = (int)std::lrintf(v);
            if (iv > 32767) iv = 32767;
            else if (iv < -32768) iv = -32768;
            out.push_back((int16_t)iv);

            p += step;
        }

        rel = p - (double)n;
        prev = filtered[(size_t)(n - 1)];
    }

    void NOAA2HRPTDemodModule::process()
    {
        if (input_data_type == DATA_FILE)
            filesize = file_source->getFilesize();
        else
            filesize = 0;

        const bool write_wav = save_wav || output_data_type == DATA_FILE;
        if (write_wav)
        {
            data_out = std::ofstream(d_output_file_hint + ".wav", std::ios::binary);
            d_output_files.push_back(d_output_file_hint + ".wav");
        }
        if (save_audio)
        {
            audio_out = std::ofstream(d_output_file_hint + "_audio.u8", std::ios::binary);
            d_output_files.push_back(d_output_file_hint + "_audio.u8");
        }

        logger->info("Using input baseband " + d_input_file);
        logger->info("Demodulating to " + d_output_file_hint + ".wav");
        logger->info("Buffer size : " + std::to_string(d_buffer_size));

        time_t lastTime = 0;

        BaseDemodModule::start();
        filt1->start();
        fm1->start();
        rtc->start();
        fsh->start();
        filt_lp->start();
        fm2->start();
        rsp->start();

        int16_t *output_wav_buffer = new int16_t[d_buffer_size * 100];
        std::vector<uint8_t> output_u8_buffer(d_buffer_size * 100);
        uint64_t final_data_size = 0;

        dsp::WavWriter wave_writer(data_out);
        if (write_wav)
            wave_writer.write_header(audio_samplerate, 1);

        if (input_data_type != DATA_FILE && audio::has_sink())
        {
            enable_audio = true;
            audio_sink = audio::get_default_sink();
            audio_sink->set_samplerate((uint64_t)play_samplerate);
            audio_sink->start();
        }

        while (demod_should_run())
        {
            int dat_size = rsp->output_stream->read();
            if (dat_size <= 0)
            {
                rsp->output_stream->flush();
                continue;
            }

            constellation.pushFloatAndGaussian(rsp->output_stream->readBuf, dat_size);

            for (int i = 0; i < dat_size; i++)
            {
                if (rsp->output_stream->readBuf[i] > 1.0f)
                    rsp->output_stream->readBuf[i] = 1.0f;
                if (rsp->output_stream->readBuf[i] < -1.0f)
                    rsp->output_stream->readBuf[i] = -1.0f;
            }

            volk_32f_s32f_convert_16i(output_wav_buffer, (float *)rsp->output_stream->readBuf, 32767, dat_size);

            if (save_audio && audio_out.is_open())
            {
                for (int i = 0; i < dat_size; i++)
                {
                    int32_t val = (output_wav_buffer[i] >> 8) + 128;
                    output_u8_buffer[i] = (uint8_t)std::clamp(val, 0, 255);
                }
                audio_out.write(reinterpret_cast<const char *>(output_u8_buffer.data()), dat_size);
            }

            // Live playback only. The WAV file, _audio.u8 dump and FIFO output
            // above stay untouched, so saving/decoding is unchanged.
            if (enable_audio && play_audio && audio_volume > 0.0f)
            {
                static thread_local std::vector<int16_t> play_buf;
                static thread_local std::vector<int16_t> play_out;
                if ((int)play_buf.size() < dat_size)
                    play_buf.resize(dat_size);

                const double playback_shift_hz = 2400.0;
                const double phase_inc = 2.0 * M_PI * playback_shift_hz / (double)audio_samplerate;
                for (int i = 0; i < dat_size; i++)
                {
                    double carrier = std::cos(audio_phase);
                    audio_phase += phase_inc;
                    if (audio_phase >= 2.0 * M_PI)
                        audio_phase -= 2.0 * M_PI;

                    int32_t v = (int32_t)(output_wav_buffer[i] * audio_volume * carrier);
                    play_buf[i] = (int16_t)std::clamp(v, -32768, 32767);
                }
                play_rs.process(play_buf.data(), dat_size, play_out);
                if (!play_out.empty())
                    audio_sink->push_samples(play_out.data(), (int)play_out.size());
            }

            if (write_wav)
            {
                data_out.write(reinterpret_cast<char *>(output_wav_buffer), dat_size * sizeof(int16_t));
                final_data_size += dat_size * sizeof(int16_t);
            }
            if (output_data_type != DATA_FILE)
            {
                output_fifo->write(reinterpret_cast<uint8_t *>(output_wav_buffer), dat_size * sizeof(int16_t));
            }

            rsp->output_stream->flush();

            if (input_data_type == DATA_FILE)
                progress = file_source->getPosition();

            if (time(NULL) % 10 == 0 && lastTime != time(NULL))
            {
                lastTime = time(NULL);
                logger->info("Progress " + std::to_string(round(((double)progress / (double)filesize) * 1000.0) / 10.0) + "%%");
            }
        }

        if (enable_audio && audio_sink)
            audio_sink->stop();

        if (write_wav)
        {
            wave_writer.finish_header(final_data_size);
            data_out.close();
        }
        if (audio_out.is_open())
            audio_out.close();

        delete[] output_wav_buffer;

        logger->info("Demodulation finished");

        if (input_data_type == DATA_FILE)
            stop();
    }

    void NOAA2HRPTDemodModule::stop()
    {
        BaseDemodModule::stop();
        filt1->stop();
        fm1->stop();
        rtc->stop();
        fsh->stop();
        filt_lp->stop();
        fm2->stop();
        rsp->stop();
        rsp->output_stream->stopReader();
    }

    void NOAA2HRPTDemodModule::drawUI(bool window)
    {
        ImGui::Begin(name.c_str(), NULL, window ? 0 : NOWINDOW_FLAGS);

        ImGui::BeginGroup();
        constellation.draw();
        ImGui::EndGroup();

        ImGui::SameLine();

        ImGui::BeginGroup();
        {
            ImGui::Button("Signal", {200 * ui_scale, 20 * ui_scale});
            if (!streamingInput)
                if (ImGui::Checkbox("Show FFT", &show_fft))
                    fft_splitter->set_enabled("fft", show_fft);

            if (enable_audio)
            {
                const bool on = play_audio;
                ImGui::PushStyleColor(ImGuiCol_Text, on ? style::theme.green.Value : style::theme.red.Value);
                if (ImGui::Button(on ? u8"\uF028##noaa2audio" : u8"\uF026##noaa2audio"))
                    play_audio = !play_audio;
                ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::TextUnformatted(on ? "Audio On (2400 Hz up)" : "Audio Muted");

                ImGui::SetNextItemWidth(150 * ui_scale);
                ImGui::SliderFloat("Volume", &audio_volume, 0.0f, 2.0f, "%.2fx");
            }
        }
        ImGui::EndGroup();

        if (!streamingInput)
            ImGui::ProgressBar((double)progress / (double)filesize, ImVec2(ImGui::GetContentRegionAvail().x, 20 * ui_scale));

        drawStopButton();
        ImGui::End();
        drawFFT();
    }

    std::string NOAA2HRPTDemodModule::getID()
    {
        return "noaa2_hrpt_demod";
    }

    std::vector<std::string> NOAA2HRPTDemodModule::getParameters()
    {
        return {"save_wav", "save_audio", "audio_samplerate"};
    }

    std::shared_ptr<ProcessingModule> NOAA2HRPTDemodModule::getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters)
    {
        return std::make_shared<NOAA2HRPTDemodModule>(input_file, output_file_hint, parameters);
    }
}