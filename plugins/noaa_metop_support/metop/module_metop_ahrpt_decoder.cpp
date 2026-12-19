#include "module_metop_ahrpt_decoder.h"
#include "common/codings/reedsolomon/reedsolomon.h"
#include "logger.h"
#include "common/widgets/themed_widgets.h"
#include "common/codings/randomization.h"
#include "common/utils.h"
#include <cmath>

#define BUFFER_SIZE 8192 * 2

// Return filesize
uint64_t getFilesize(std::string filepath);

namespace metop
{
    MetOpAHRPTDecoderModule::MetOpAHRPTDecoderModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters) : ProcessingModule(input_file, output_file_hint, parameters),
                                                                                                                                        d_viterbi_outsync_after(parameters["viterbi_outsync_after"].get<int>()),
                                                                                                                                        d_viterbi_ber_thresold(parameters["viterbi_ber_thresold"].get<float>()),
                                                                                                                                        viterbi(d_viterbi_ber_thresold, d_viterbi_outsync_after, BUFFER_SIZE)
    {
        viterbi_out = new uint8_t[BUFFER_SIZE * 2];
        soft_buffer = new int8_t[BUFFER_SIZE];
        deframer.STATE_SYNCED = 18;

        prevew_all = parameters.contains("preview_all") ? parameters["preview_all"].get<bool>() : false;
        if (prevew_all)
        {
            avhrr_reader = new noaa_metop::avhrr::AVHRRReader(false, -1);
            mhs_reader = new noaa_metop::mhs::MHSReader();
            ascat_reader = new ascat::ASCATReader();
            iasi_reader = new iasi::IASIReader();
            iasi_reader_img = new iasi::IASIIMGReader();
            amsu_reader = new noaa_metop::amsu::AMSUReader();
            gome_reader = new gome::GOMEReader();
            sem_reader = new sem::SEMReader();

            demuxer_vcid3 = new ccsds::ccsds_aos::Demuxer(882, true);
            demuxer_vcid9 = new ccsds::ccsds_aos::Demuxer(882, true);
            demuxer_vcid10 = new ccsds::ccsds_aos::Demuxer(882, true);
            demuxer_vcid12 = new ccsds::ccsds_aos::Demuxer(882, true);
            demuxer_vcid15 = new ccsds::ccsds_aos::Demuxer(882, true);
            demuxer_vcid24 = new ccsds::ccsds_aos::Demuxer(882, true);
            demuxer_vcid34 = new ccsds::ccsds_aos::Demuxer(882, true);
            logger->info("MetOp preview all instruments enabled");
        }
    }

    std::vector<ModuleDataType> MetOpAHRPTDecoderModule::getInputTypes()
    {
        return {DATA_FILE, DATA_STREAM};
    }

    std::vector<ModuleDataType> MetOpAHRPTDecoderModule::getOutputTypes()
    {
        return {DATA_FILE};
    }

    MetOpAHRPTDecoderModule::~MetOpAHRPTDecoderModule()
    {
        delete[] viterbi_out;
        delete[] soft_buffer;

        delete avhrr_reader;
        delete mhs_reader;
        delete ascat_reader;
        delete iasi_reader;
        delete iasi_reader_img;
        delete amsu_reader;
        delete gome_reader;
        delete sem_reader;
        delete demuxer_vcid3;
        delete demuxer_vcid9;
        delete demuxer_vcid10;
        delete demuxer_vcid12;
        delete demuxer_vcid15;
        delete demuxer_vcid24;
        delete demuxer_vcid34;
    }

    void MetOpAHRPTDecoderModule::process()
    {
        if (input_data_type == DATA_FILE)
            filesize = getFilesize(d_input_file);
        else
            filesize = 0;
        if (input_data_type == DATA_FILE)
            data_in = std::ifstream(d_input_file, std::ios::binary);
        data_out = std::ofstream(d_output_file_hint + ".cadu", std::ios::binary);
        d_output_files.push_back(d_output_file_hint + ".cadu");

        logger->info("Using input symbols " + d_input_file);
        logger->info("Decoding to " + d_output_file_hint + ".cadu");

        time_t lastTime = 0;

        reedsolomon::ReedSolomon rs(reedsolomon::RS223);

        uint8_t frame_buffer[1024 * 10];

        int noSyncsRuns = 0;

        while (input_data_type == DATA_FILE ? !data_in.eof() : input_active.load())
        {
            // Read a buffer
            if (input_data_type == DATA_FILE)
                data_in.read((char *)soft_buffer, BUFFER_SIZE);
            else
                input_fifo->read((uint8_t *)soft_buffer, BUFFER_SIZE);

            // Perform Viterbi decoding
            int num_samp = viterbi.work(soft_buffer, BUFFER_SIZE, viterbi_out);

            // Reconstruct into bytes and write to output file
            if (num_samp > 0)
            {
                // Deframe / derand
                int frames = deframer.work(viterbi_out, num_samp, frame_buffer);

                // Rare case where the viterbi might stay locked on
                // a bad phase at high SNR starting in the middle of a baseband
                // If it stays that way a bit too long, reset.
                if (deframer.getState() == deframer.STATE_NOSYNC)
                {
                    noSyncsRuns++;

                    if (noSyncsRuns >= 10)
                    {
                        viterbi.reset();
                        noSyncsRuns = 0;
                    }
                }
                else
                {
                    noSyncsRuns = 0;
                }

                for (int i = 0; i < frames; i++)
                {
                    uint8_t *cadu = &frame_buffer[i * 1024];

                    derand_ccsds(&cadu[4], 1024 - 4);

                    // RS Correction
                    rs.decode_interlaved(&cadu[4], true, 4, errors);

                    // Write it out
                    data_out.write((char *)cadu, 1024);

                    if (prevew_all)
                    {
                        ccsds::ccsds_aos::VCDU vcdu = ccsds::ccsds_aos::parseVCDU(cadu);

                        if (vcdu.vcid == 9) // AVHRR/3
                        {
                            std::vector<ccsds::CCSDSPacket> pkts = demuxer_vcid9->work(cadu);
                            for (ccsds::CCSDSPacket &pkt : pkts)
                                if (pkt.header.apid == 103 || pkt.header.apid == 104)
                                    avhrr_reader->work_metop(pkt);
                        }
                        else if (vcdu.vcid == 12) // MHS
                        {
                            std::vector<ccsds::CCSDSPacket> pkts = demuxer_vcid12->work(cadu);
                            for (ccsds::CCSDSPacket &pkt : pkts)
                                if (pkt.header.apid == 34)
                                    mhs_reader->work_metop(pkt);
                        }
                        else if (vcdu.vcid == 15) // ASCAT
                        {
                            std::vector<ccsds::CCSDSPacket> pkts = demuxer_vcid15->work(cadu);
                            for (ccsds::CCSDSPacket &pkt : pkts)
                                ascat_reader->work(pkt);
                        }
                        else if (vcdu.vcid == 10) // IASI
                        {
                            std::vector<ccsds::CCSDSPacket> pkts = demuxer_vcid10->work(cadu);
                            for (ccsds::CCSDSPacket &pkt : pkts)
                            {
                                if (pkt.header.apid == 150)
                                    iasi_reader_img->work(pkt);
                                else if (pkt.header.apid == 130 || pkt.header.apid == 135 || pkt.header.apid == 140 || pkt.header.apid == 145)
                                    iasi_reader->work(pkt);
                                else if (pkt.header.apid == 180)
                                    iasi_reader_img->work_calib(pkt);
                            }
                        }
                        else if (vcdu.vcid == 3) // AMSU / SEM
                        {
                            std::vector<ccsds::CCSDSPacket> pkts = demuxer_vcid3->work(cadu);
                            for (ccsds::CCSDSPacket &pkt : pkts)
                            {
                                if (pkt.header.apid == 39 || pkt.header.apid == 40)
                                    amsu_reader->work_metop(pkt);
                                else if (pkt.header.apid == 37)
                                    sem_reader->work(pkt);
                            }
                        }
                        else if (vcdu.vcid == 24) // GOME
                        {
                            std::vector<ccsds::CCSDSPacket> pkts = demuxer_vcid24->work(cadu);
                            for (ccsds::CCSDSPacket &pkt : pkts)
                                if (pkt.header.apid == 384)
                                    gome_reader->work(pkt);
                        }
                        else if (vcdu.vcid == 34) // Admin Messages
                        {
                            std::vector<ccsds::CCSDSPacket> pkts = demuxer_vcid34->work(cadu);
                            for (ccsds::CCSDSPacket &pkt : pkts)
                                if (pkt.header.apid == 6)
                                    preview_admin_msg_count++;
                        }
                    }
                }
            }

            if (input_data_type == DATA_FILE)
                progress = data_in.tellg();

            // Update module stats
            module_stats["deframer_lock"] = deframer.getState() == deframer.STATE_SYNCED;
            module_stats["viterbi_ber"] = viterbi.ber();
            module_stats["viterbi_lock"] = viterbi.getState();
            module_stats["rs_avg"] = (errors[0] + errors[1] + errors[2] + errors[3]) / 4;

            if (prevew_all)
            {
                module_stats["avhrr_lines"] = avhrr_reader->lines;
                module_stats["mhs_lines"] = mhs_reader->line;
                module_stats["ascat_lines"] = ascat_reader->lines[0];
                module_stats["iasi_lines"] = iasi_reader->lines;
                module_stats["iasi_img_lines"] = iasi_reader_img->lines * 64;
                module_stats["amsu_a1_lines"] = amsu_reader->linesA1;
                module_stats["amsu_a2_lines"] = amsu_reader->linesA2;
                module_stats["gome_lines"] = gome_reader->lines;
                module_stats["sem_lines"] = sem_reader->samples;
                module_stats["admin_msg_lines"] = preview_admin_msg_count;
            }

            if (time(NULL) % 10 == 0 && lastTime != time(NULL))
            {
                lastTime = time(NULL);
                std::string viterbi_state = viterbi.getState() == 0 ? "NOSYNC" : "SYNCED";
                std::string deframer_state = deframer.getState() == deframer.STATE_NOSYNC ? "NOSYNC" : (deframer.getState() == deframer.STATE_SYNCING ? "SYNCING" : "SYNCED");
                logger->info("Progress " + std::to_string(round(((double)progress / (double)filesize) * 1000.0) / 10.0) + "%%, Viterbi : " + viterbi_state + " BER : " + std::to_string(viterbi.ber()) + ", Deframer : " + deframer_state);
            }
        }

        data_out.close();
        if (output_data_type == DATA_FILE)
            data_in.close();
    }

    void MetOpAHRPTDecoderModule::drawUI(bool window)
    {
        ImGui::Begin("MetOp AHRPT Decoder", NULL, window ? 0 : NOWINDOW_FLAGS);

        float ber = viterbi.ber();

        ImGui::BeginGroup();
        {
            // Constellation: smaller box, smooth AGC, clamped coordinates and
            // throttled refresh so the signal changes are readable.
            {
                ImDrawList *draw_list = ImGui::GetWindowDrawList();
                ImVec2 rect_min = ImGui::GetCursorScreenPos();
                const float constellation_size = 160 * ui_scale;
                ImVec2 rect_max = { rect_min.x + constellation_size, rect_min.y + constellation_size };
                draw_list->AddRectFilled(rect_min, rect_max, style::theme.widget_bg);
                draw_list->PushClipRect(rect_min, rect_max);

                double now = getTime();
                if (last_const_time == 0 || now - last_const_time >= 0.16)
                {
                    last_const_time = now;
                    float rms = 0.0f;
                    for (int i = 0; i < 2048; i++)
                    {
                        int8_t vi = soft_buffer[i * 2 + 0];
                        int8_t vq = soft_buffer[i * 2 + 1];
                        const_iq[i * 2 + 0] = vi;
                        const_iq[i * 2 + 1] = vq;
                        float fi = vi / 127.0f;
                        float fq = vq / 127.0f;
                        rms += fi * fi + fq * fq;
                    }
                    rms = sqrtf(rms / (2048.0f * 2.0f));
                    if (rms > 1e-4f)
                    {
                        float target = 0.78f / rms;
                        if (!const_gain_ready)
                        {
                            const_gain = target;
                            const_gain_ready = true;
                        }
                        else
                            const_gain += 0.2f * (target - const_gain);
                        if (const_gain < 0.2f)
                            const_gain = 0.2f;
                        else if (const_gain > 4.0f)
                            const_gain = 4.0f;
                    }
                }

                const float half = constellation_size / 2.0f;
                for (int i = 0; i < 2048; i++)
                {
                    float px = rect_min.x + half + (const_iq[i * 2 + 0] / 127.0f) * half * const_gain;
                    float py = rect_min.y + half + (const_iq[i * 2 + 1] / 127.0f) * half * const_gain;
                    if (px < rect_min.x)
                        px = rect_min.x;
                    else if (px > rect_max.x - 1)
                        px = rect_max.x - 1;
                    if (py < rect_min.y)
                        py = rect_min.y;
                    else if (py > rect_max.y - 1)
                        py = rect_max.y - 1;
                    draw_list->AddCircleFilled(ImVec2(px, py), 1.6f * ui_scale, style::theme.constellation);
                }

                draw_list->PopClipRect();
                ImGui::Dummy(ImVec2(constellation_size + 3, constellation_size + 3));
            }
        }
        ImGui::EndGroup();

        ImGui::SameLine();

        ImGui::BeginGroup();
        {
            ImGui::Button("Viterbi", {200 * ui_scale, 20 * ui_scale});
            {
                ImGui::Text("State : ");

                ImGui::SameLine();

                if (viterbi.getState() == 0)
                    ImGui::TextColored(style::theme.red, "NOSYNC");
                else
                    ImGui::TextColored(style::theme.green, "SYNCED");

                ImGui::Text("BER   : ");
                ImGui::SameLine();
                ImGui::TextColored(viterbi.getState() == 0 ? style::theme.red : style::theme.green, UITO_C_STR(ber));

                std::memmove(&ber_history[0], &ber_history[1], (200 - 1) * sizeof(float));
                ber_history[200 - 1] = ber;

                widgets::ThemedPlotLines(style::theme.plot_bg.Value, "", ber_history, IM_ARRAYSIZE(ber_history), 0, "", 0.0f, 1.0f,
                                         ImVec2(200 * ui_scale, 50 * ui_scale));
            }

            ImGui::Spacing();

            ImGui::Button("Deframer", {200 * ui_scale, 20 * ui_scale});
            {
                ImGui::Text("State : ");

                ImGui::SameLine();

                if (viterbi.getState() == 0)
                {
                    ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "NOSYNC");
                }
                else
                {
                    if (deframer.getState() == deframer.STATE_NOSYNC)
                        ImGui::TextColored(style::theme.red, "NOSYNC");
                    else if (deframer.getState() == deframer.STATE_SYNCING)
                        ImGui::TextColored(style::theme.orange, "SYNCING");
                    else
                        ImGui::TextColored(style::theme.green, "SYNCED");
                }
            }

            ImGui::Spacing();

            ImGui::Button("Reed-Solomon", {200 * ui_scale, 20 * ui_scale});
            {
                ImGui::Text("RS    : ");
                for (int i = 0; i < 4; i++)
                {
                    ImGui::SameLine();

                    if (viterbi.getState() == 0 || deframer.getState() == deframer.STATE_NOSYNC)
                    {
                        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "%i ", i);
                    }
                    else
                    {
                        if (errors[i] == -1)
                            ImGui::TextColored(style::theme.red, "%i ", i);
                        else if (errors[i] > 0)
                            ImGui::TextColored(style::theme.orange, "%i ", i);
                        else
                            ImGui::TextColored(style::theme.green, "%i ", i);
                    }
                }
            }

            if (prevew_all)
            {
                ImGui::Spacing();
                ImGui::Button("Previews", {200 * ui_scale, 20 * ui_scale});
                {
                    ImGui::Text("AVHRR    : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", avhrr_reader->lines);
                    ImGui::Text("MHS      : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", mhs_reader->line);
                    ImGui::Text("ASCAT    : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", ascat_reader->lines[0]);
                    ImGui::Text("IASI     : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", iasi_reader->lines);
                    ImGui::Text("IASI-IMG : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", iasi_reader_img->lines * 64);
                    ImGui::Text("AMSU A1  : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", amsu_reader->linesA1);
                    ImGui::Text("AMSU A2  : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", amsu_reader->linesA2);
                    ImGui::Text("GOME     : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", gome_reader->lines);
                    ImGui::Text("SEM      : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", sem_reader->samples);
                    ImGui::Text("Admin    : "); ImGui::SameLine(); ImGui::TextColored(style::theme.green, "%d", preview_admin_msg_count);
                }
            }
        }
        ImGui::EndGroup();

        if (!streamingInput)
            ImGui::ProgressBar((double)progress / (double)filesize, ImVec2(ImGui::GetContentRegionAvail().x, 20 * ui_scale));

        ImGui::End();
    }

    std::string MetOpAHRPTDecoderModule::getID()
    {
        return "metop_ahrpt_decoder";
    }

    std::vector<std::string> MetOpAHRPTDecoderModule::getParameters()
    {
        return {"viterbi_outsync_after", "viterbi_ber_thresold", "preview_all"};
    }

    std::shared_ptr<ProcessingModule> MetOpAHRPTDecoderModule::getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters)
    {
        return std::make_shared<MetOpAHRPTDecoderModule>(input_file, output_file_hint, parameters);
    }
} // namespace metop