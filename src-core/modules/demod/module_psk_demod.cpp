#include "module_psk_demod.h"
#include "common/dsp/filter/firdes.h"
#include "logger.h"
#include "imgui/imgui.h"
#include <cmath>

namespace demod
{
    PSKDemodModule::PSKDemodModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters) : BaseDemodModule(input_file, output_file_hint, parameters)
    {
        // Buffers
        sym_buffer = new int8_t[d_buffer_size * 4];

        // Parse params
        if (parameters.count("constellation") > 0)
            constellation_type = parameters["constellation"].get<std::string>();
        else
            throw satdump_exception("Constellation type parameter must be present!");

        if (parameters.count("rrc_alpha") > 0)
            d_rrc_alpha = parameters["rrc_alpha"].get<float>();
        else
            throw satdump_exception("RRC Alpha parameter must be present!");

        if (parameters.count("rrc_taps") > 0)
            d_rrc_taps = parameters["rrc_taps"].get<int>();

        if (parameters.count("pll_bw") > 0)
            d_loop_bw = parameters["pll_bw"].get<float>();
        else
            throw satdump_exception("PLL BW parameter must be present!");

        if (parameters.count("post_costas_dc") > 0)
            d_post_costas_dc_blocking = parameters["post_costas_dc"].get<bool>();

        if (parameters.count("has_carrier") > 0)
            d_has_carrier = parameters["has_carrier"].get<bool>();

        if (parameters.count("clock_alpha") > 0)
        {
            float clock_alpha = parameters["clock_alpha"].get<float>();
            d_clock_gain_omega = pow(clock_alpha, 2) / 4.0;
            d_clock_gain_mu = clock_alpha;
        }

        if (parameters.count("clock_gain_omega") > 0)
            d_clock_gain_omega = parameters["clock_gain_omega"].get<float>();

        if (parameters.count("clock_mu") > 0)
            d_clock_mu = parameters["clock_mu"].get<float>();

        if (parameters.count("clock_gain_mu") > 0)
            d_clock_gain_mu = parameters["clock_gain_mu"].get<float>();

        if (parameters.count("clock_omega_relative_limit") > 0)
            d_clock_omega_relative_limit = parameters["clock_omega_relative_limit"].get<float>();

        // The "2" variants are the soft-output versions. Only oqpsk2 has a
        // dedicated low-SNR path for now; bpsk2/qpsk2 are accepted and use
        // the normal PSK path with the same soft output.
        is_oqpsk2 = constellation_type == "oqpsk2";
        is_soft = is_oqpsk2 || constellation_type == "bpsk2" || constellation_type == "qpsk2";
        is_bpsk = constellation_type == "bpsk" || constellation_type == "bpsk2";

        // OQPSK Stuff
        is_oqpsk = constellation_type == "oqpsk" || is_oqpsk2;
        if (is_oqpsk)
        {
            MIN_SPS = 1.6;
            MAX_SPS = 2.4;
        }

        // Soft output settings
        if (parameters.count("soft_llr") > 0)
            d_soft_llr = parameters["soft_llr"].get<bool>();
        else
            d_soft_llr = is_oqpsk2;

        if (parameters.count("soft_scale") > 0)
            d_soft_scale = parameters["soft_scale"].get<float>();

        if (parameters.count("oqpsk_delay_i") > 0)
            d_oqpsk_delay_i = parameters["oqpsk_delay_i"].get<bool>();

        // Window Name in the UI
        if (is_oqpsk2)
            name = "OQPSK2 Soft Demodulator";
        else if (is_bpsk)
            name = "BPSK Demodulator";
        else if (constellation_type == "qpsk" || constellation_type == "qpsk2")
            name = "QPSK Demodulator";
        else if (constellation_type == "oqpsk")
            name = "OQPSK Demodulator";
        else if (constellation_type == "8psk")
            name = "8PSK Demodulator";

        // Show freq
        show_freq = true;
    }

    void PSKDemodModule::init()
    {
        BaseDemodModule::initb();

        // RRC
        rrc = std::make_shared<dsp::FIRBlock<complex_t>>(agc->output_stream, dsp::firdes::root_raised_cosine(1, final_samplerate, d_symbolrate, d_rrc_alpha, d_rrc_taps));

        if (d_has_carrier)
        {
            if (!is_bpsk)
                throw satdump_exception("For carrier mode, constellation must be BPSK!");

            float d_carrier_pll_bw;
            if (d_parameters.count("carrier_pll_bw") > 0)
                d_carrier_pll_bw = d_parameters["carrier_pll_bw"].get<float>();
            else
                throw satdump_exception("Carrier PLL Bw parameter must be present!");

            float d_carrier_pll_max_offset = 3.14;
            if (d_parameters.count("carrier_pll_max_offset") > 0)
                d_carrier_pll_max_offset = d_parameters["carrier_pll_max_offset"].get<float>();

            // PLL
            carrier_pll = std::make_shared<dsp::PLLCarrierTrackingBlock>(rrc->output_stream, d_carrier_pll_bw, d_carrier_pll_max_offset, -d_carrier_pll_max_offset);

            // DC
            carrier_dc = std::make_shared<dsp::CorrectIQBlock<complex_t>>(carrier_pll->output_stream);
        }

        // PLL
        float costas_max_offset = d_has_carrier ? 0.2 : 1.0; // The offset in frequency should already be resolved on AM subcarriers
        if (d_parameters.count("costas_max_offset") > 0)
            costas_max_offset = dsp::hz_to_rad(d_parameters["costas_max_offset"].get<float>(), final_samplerate);

        std::shared_ptr<dsp::stream<complex_t>> demod_stream = d_has_carrier ? carrier_dc->output_stream : rrc->output_stream;

        // OQPSK2 : compensate the half-symbol offset BEFORE carrier recovery,
        // so the Costas loop sees a clean QPSK constellation. Fractional delay
        // means we do NOT need to force the sample rate to 2 SPS.
        if (is_oqpsk2)
        {
            frac_delay = std::make_shared<dsp::FractionalDelayBlock>(demod_stream, final_sps * 0.5f, d_oqpsk_delay_i);
            demod_stream = frac_delay->output_stream;
        }

        // oqpsk2 acquires with a wider loop, then tracks with the narrow one.
        // This is what makes a -2 dB lock practical: a narrow loop alone takes
        // far too long to pull in, a wide loop alone is too noisy to hold.
        float pll_acq_bw = 0.0f;
        int pll_acq_samples = 0;
        if (is_oqpsk2)
        {
            if (d_parameters.count("pll_acquire_bw") > 0)
                pll_acq_bw = d_parameters["pll_acquire_bw"].get<float>();
            else
                pll_acq_bw = d_loop_bw * 8.0f > 0.01f ? d_loop_bw * 8.0f : 0.01f;

            if (d_parameters.count("pll_acquire_samples") > 0)
                pll_acq_samples = d_parameters["pll_acquire_samples"].get<int>();
            else
                pll_acq_samples = (int)(final_samplerate * 0.002f);
        }

        if (is_bpsk)
            pll = std::make_shared<dsp::CostasLoopBlock>(demod_stream, d_loop_bw, 2, costas_max_offset);
        else if (constellation_type == "qpsk" || constellation_type == "qpsk2" || is_oqpsk)
            pll = std::make_shared<dsp::CostasLoopBlock>(demod_stream, d_loop_bw, 4, costas_max_offset, pll_acq_bw, pll_acq_samples);
        else if (constellation_type == "8psk")
            pll = std::make_shared<dsp::CostasLoopBlock>(demod_stream, d_loop_bw, 8, costas_max_offset);

        std::shared_ptr<dsp::stream<complex_t>> pll_stream = pll->output_stream;
        if (d_post_costas_dc_blocking)
        {
            post_pll_dc = std::make_shared<dsp::CorrectIQBlock<complex_t>>(pll_stream);
            pll_stream = post_pll_dc->output_stream;
        }

        // Legacy OQPSK keeps its existing one-sample delay at the current SPS.
        // oqpsk2 already did the offset correction before the carrier loop.
        if (is_oqpsk && !is_oqpsk2)
        {
            delay = std::make_shared<dsp::DelayOneImagBlock>(pll_stream);
            pll_stream = delay->output_stream;
        }

        // Clock recovery
        rec = std::make_shared<dsp::MMClockRecoveryBlock<complex_t>>(pll_stream,
                                                                     final_sps, d_clock_gain_omega, d_clock_mu, d_clock_gain_mu, d_clock_omega_relative_limit);
    }

    PSKDemodModule::~PSKDemodModule()
    {
        delete[] sym_buffer;
    }

    void PSKDemodModule::process()
    {
        if (input_data_type == DATA_FILE)
            filesize = file_source->getFilesize();
        else
            filesize = 0;

        if (output_data_type == DATA_FILE)
        {
            data_out = std::ofstream(d_output_file_hint + ".soft", std::ios::binary);
            d_output_files.push_back(d_output_file_hint + ".soft");
        }

        logger->info("Constellation : " + constellation_type);
        logger->info("Using input baseband " + d_input_file);
        logger->info("Demodulating to " + d_output_file_hint + ".soft");
        logger->info("Buffer size : %d", d_buffer_size);

        time_t lastTime = 0;

        // Start
        BaseDemodModule::start();
        rrc->start();
        if (d_has_carrier)
        {
            carrier_pll->start();
            carrier_dc->start();
        }
        if (is_oqpsk2)
            frac_delay->start();
        pll->start();
        if (d_post_costas_dc_blocking)
            post_pll_dc->start();
        if (is_oqpsk && !is_oqpsk2)
            delay->start();
        rec->start();

        int dat_size = 0;
        while (demod_should_run())
        {
            dat_size = rec->output_stream->read();

            if (dat_size <= 0)
            {
                rec->output_stream->flush();
                continue;
            }

            // Push into constellation
            constellation.pushComplex(rec->output_stream->readBuf, dat_size);

            // Estimate SNR
            snr_estimator.update(rec->output_stream->readBuf, dat_size);
            snr = snr_estimator.snr();

            if (snr > peak_snr)
                peak_snr = snr;

            // Update freq
            display_freq = dsp::rad_to_hz(pll->getFreq(), final_samplerate);

            const complex_t *sym = rec->output_stream->readBuf;
            float scale = is_soft ? d_soft_scale : (is_bpsk ? 50.0f : 100.0f);

            // Soft output ("2" constellations) : normalize by the estimated
            // signal amplitude so the soft bits keep LLR-proportional values
            // over the whole int8 range, including at very low SNR.
            if (is_soft && d_soft_llr)
            {
                float sig_db = snr_estimator.signal();
                if (std::isfinite(sig_db))
                {
                    float sig_pwr = powf(10.0f, sig_db / 10.0f);
                    if (sig_pwr > 1e-3f && sig_pwr < 1e3f)
                        scale *= 1.0f / sqrtf(sig_pwr);
                }
            }

            if (is_bpsk) // BPSK Only uses the Q branch... So don't output useless data
            {
#pragma omp simd
                for (int i = 0; i < dat_size; i++)
                    sym_buffer[i] = clamp(sym[i].real * scale);
            }
            else // Otherwise, for all other consts, we need both
            {
#pragma omp simd
                for (int i = 0; i < dat_size; i++)
                {
                    sym_buffer[i * 2] = clamp(sym[i].real * scale);
                    sym_buffer[i * 2 + 1] = clamp(sym[i].imag * scale);
                }
            }

            rec->output_stream->flush();

            if (output_data_type == DATA_FILE)
                data_out.write((char *)sym_buffer, is_bpsk ? dat_size : dat_size * 2);
            else
                output_fifo->write((uint8_t *)sym_buffer, is_bpsk ? dat_size : dat_size * 2);

            // Update module stats
            module_stats["snr"] = snr;
            module_stats["peak_snr"] = peak_snr;
            module_stats["freq"] = display_freq;

            if (input_data_type == DATA_FILE)
                progress = file_source->getPosition();
            if (time(NULL) % 10 == 0 && lastTime != time(NULL))
            {
                lastTime = time(NULL);
                logger->info("Progress " + std::to_string(round(((double)progress / (double)filesize) * 1000.0) / 10.0) + "%%, SNR : " + std::to_string(snr) + "dB," + " Peak SNR: " + std::to_string(peak_snr) + "dB");
            }
        }

        logger->info("Demodulation finished");

        if (input_data_type == DATA_FILE)
            stop();
    }

    void PSKDemodModule::stop()
    {
        // Stop
        BaseDemodModule::stop();

        rrc->stop();
        if (d_has_carrier)
        {
            carrier_pll->stop();
            carrier_dc->stop();
        }
        if (is_oqpsk2)
            frac_delay->stop();
        pll->stop();
        if (d_post_costas_dc_blocking)
            post_pll_dc->stop();
        if (is_oqpsk && !is_oqpsk2)
            delay->stop();
        rec->stop();
        rec->output_stream->stopReader();

        if (output_data_type == DATA_FILE)
            data_out.close();
    }

    std::string PSKDemodModule::getID()
    {
        return "psk_demod";
    }

    std::vector<std::string> PSKDemodModule::getParameters()
    {
        std::vector<std::string> params = {"rrc_alpha", "rrc_taps", "pll_bw", "clock_gain_omega", "clock_mu", "clock_gain_mu", "clock_omega_relative_limit", "soft_scale", "soft_llr", "oqpsk_delay_i", "pll_acquire_bw", "pll_acquire_samples"};
        params.insert(params.end(), BaseDemodModule::getParameters().begin(), BaseDemodModule::getParameters().end());
        return params;
    }

    std::shared_ptr<ProcessingModule> PSKDemodModule::getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters)
    {
        return std::make_shared<PSKDemodModule>(input_file, output_file_hint, parameters);
    }
}