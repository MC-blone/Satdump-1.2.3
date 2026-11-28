#include "module_metop_ahrpt_decoder.h"
#include "common/codings/reedsolomon/reedsolomon.h"
#include "logger.h"
#include "common/widgets/themed_widgets.h"
#include "common/codings/randomization.h"

#include "common/ccsds/ccsds_aos/vcdu.h"
#include "common/ccsds/ccsds_aos/demuxer.h"
#include "../instruments/avhrr/avhrr_reader.h"
#include "instruments/iasi/iasi_imaging_reader.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

#define BUFFER_SIZE 8192 * 2

// CCSDS ASM
static const uint32_t CCSDS_SYNC_WORD = 0x1ACFFC1D;

// Human-readable count with SI suffix; the counter itself is uint64_t and is
// saturating, so this never overflows when dividing.
static std::string format_count(uint64_t value)
{
    static const char *suffix[] = {"", "k", "M", "G", "T", "P", "E"};
    if (value < 1000)
        return std::to_string(value);

    double v = (double)value;
    int s = 0;
    while (v >= 1000.0 && s < 6)
    {
        v /= 1000.0;
        ++s;
    }

    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f%s", v, suffix[s]);
    return std::string(buf);
}

// Return filesize
uint64_t getFilesize(std::string filepath);

namespace metop
{
    MetOpAHRPTDecoderModule::MetOpAHRPTDecoderModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters)
        : ProcessingModule(input_file, output_file_hint, parameters),
          d_viterbi_outsync_after(parameters["viterbi_outsync_after"].get<int>()),
          d_viterbi_ber_thresold(parameters["viterbi_ber_thresold"].get<float>()),
          d_cadu_size(parameters.contains("cadu_size") ? parameters["cadu_size"].get<int>() : 1024),
          viterbi(d_viterbi_ber_thresold, d_viterbi_outsync_after, BUFFER_SIZE),
          deframer(d_cadu_size * 8),
          avhrr_reader(false, -1),
          demuxer_vcid9(882, true),
          demuxer_vcid10(882, true)
    {
        viterbi_out = new uint8_t[BUFFER_SIZE * 2];
        soft_buffer = new int8_t[BUFFER_SIZE];
        deframer.STATE_SYNCED = 18;

        // Parameter name: use_fix
        use_fix = d_parameters.contains("use_fix") ? d_parameters["use_fix"].get<bool>() : false;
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
    }

    void MetOpAHRPTDecoderModule::init() {}

    // Stop live input: release the FIFO reader and clear input_active.
    void MetOpAHRPTDecoderModule::stop()
    {
        input_active = false;
        if (input_data_type != DATA_FILE && input_fifo)
            input_fifo->stopReader();
    }

    void MetOpAHRPTDecoderModule::process()
    {
        if (input_data_type == DATA_FILE)
            filesize = getFilesize(d_input_file);
        else
            filesize = 0;

        if (input_data_type == DATA_FILE)
            data_in = std::ifstream(d_input_file, std::ios::binary);

        std::string out_dir = d_output_file_hint;
        size_t slash = out_dir.rfind('/');
        if (slash != std::string::npos)
            out_dir = out_dir.substr(0, slash);
        else
            out_dir = ".";

        std::string cadu_path = out_dir + "/metop_ahrpt_raw.cadu";
        data_out = std::ofstream(cadu_path, std::ios::binary);
        d_output_files.push_back(cadu_path);

        logger->info("Using input symbols " + d_input_file);
        logger->info("Decoding to " + cadu_path);
        logger->info("CADU size: " + std::to_string(d_cadu_size));
        logger->info("use_fix  : " + std::string(use_fix ? "true" : "false"));

        time_t lastTime = 0;

        reedsolomon::ReedSolomon rs(reedsolomon::RS223);

        std::vector<uint8_t> frame_buffer(d_cadu_size * 10);

        int noSyncsRuns = 0;

        while (input_data_type == DATA_FILE ? !data_in.eof() : input_active.load())
        {
            // Live input: check input_active and the FIFO read result so we can exit promptly.
            if (input_data_type == DATA_FILE)
            {
                data_in.read((char *)soft_buffer, BUFFER_SIZE);
            }
            else
            {
                if (!input_active.load()) break;
                if (input_fifo->read((uint8_t *)soft_buffer, BUFFER_SIZE) < 0) break;
                if (!input_active.load()) break;
            }

            // ================= Viterbi =================
            int num_samp = viterbi.work(soft_buffer, BUFFER_SIZE, viterbi_out);
            // viterbi_out holds one byte per decoded bit; num_samp is a bit count.
            // Clamp defensively in case the decoder changes its output format.
            if (num_samp > BUFFER_SIZE * 2)
                num_samp = BUFFER_SIZE * 2;
            // ==================================================================

            if (num_samp > 0)
            {
                // ============ Normal decoding path ============
                int frames = deframer.work(viterbi_out, num_samp, frame_buffer.data());

                // ============ Fix state (after Viterbi, before Deframer NOSYNC) ============
                int def_state = deframer.getState();
                int vit_state = viterbi.getState();

                // Keep the written buffer bounded even if the deframer returns more.
                const int max_frames = d_cadu_size > 0 ? (int)(frame_buffer.size() / d_cadu_size) : 0;
                if (frames > max_frames) frames = max_frames;
                if (frames < 0) frames = 0;

                // 1) Real sync resumed -> leave fix mode.
                if (def_state == deframer.STATE_SYNCED && vit_state != 0)
                {
                    if (consecutive_syncs != UINT64_MAX)
                        consecutive_syncs++;
                    last_sync_time = time(NULL);
                    fixing_active.store(false);
                }

                // 2) If Viterbi is unlocked, there is nothing to fix.
                if (vit_state == 0)
                    fixing_active.store(false);

                // 3) Fix: Viterbi is locked, the deframer is unsynced and this
                //    block produced no frame. Scan the decoded *bit* stream for
                //    the CCSDS ASM and copy one complete CADU.
                if (use_fix && vit_state != 0
                            && def_state == deframer.STATE_NOSYNC
                            && frames == 0
                            && d_cadu_size >= 4 && d_cadu_size <= 65536
                            && (int)frame_buffer.size() >= d_cadu_size)
                {
                    const int total_bits = std::min(num_samp, BUFFER_SIZE * 2);
                    const int cadu_bits  = d_cadu_size * 8;
                    uint32_t  window     = 0;
                    int       found_bit  = -1;
                    bool      found_inv  = false;

                    if (cadu_bits > 0 && total_bits >= cadu_bits + 32)
                    {
                        for (int b = 0; b < total_bits; b++)
                        {
                            // viterbi_out is one byte per bit (0 or 1), not packed.
                            int bit = viterbi_out[b] ? 1 : 0;
                            window = (window << 1) | (uint32_t)bit;
                            if (b >= 31 && (window == CCSDS_SYNC_WORD ||
                                            window == (CCSDS_SYNC_WORD ^ 0xFFFFFFFFu)))
                            {
                                int start_bit = b - 31;
                                if (total_bits - start_bit >= cadu_bits)
                                {
                                    found_bit = start_bit;
                                    found_inv = (window != CCSDS_SYNC_WORD);
                                    break;
                                }
                            }
                        }
                    }

                    if (found_bit >= 0)
                    {
                        // Same layout as BPSK_CCSDS_Deframer::reset_frame(): the
                        // output CADU always starts with the normal ASM, then the
                        // data bits follow (inverted back if the ASM was inverted).
                        std::memset(frame_buffer.data(), 0, d_cadu_size);
                        frame_buffer[0] = (uint8_t)(CCSDS_SYNC_WORD >> 24);
                        frame_buffer[1] = (uint8_t)(CCSDS_SYNC_WORD >> 16);
                        frame_buffer[2] = (uint8_t)(CCSDS_SYNC_WORD >> 8);
                        frame_buffer[3] = (uint8_t)(CCSDS_SYNC_WORD >> 0);

                        for (int i = 32; i < cadu_bits; i++)
                        {
                            int src = found_bit + i;
                            int bit = (viterbi_out[src] ? 1 : 0) ^ (found_inv ? 1 : 0);
                            if (bit)
                                frame_buffer[i >> 3] |= (uint8_t)(1u << (7 - (i & 7)));
                        }

                        frames         = 1;
                        last_fix_time  = time(NULL);
                        fixing_active.store(true);
                        noSyncsRuns    = 0; // keep Viterbi locked while fixing

                        uint64_t c = fixed_sync_count.load();
                        if (c != UINT64_MAX)
                            fixed_sync_count.store(c + 1);
                    }
                }

                // Drop the visual FIX state if no fixed frame arrived for a while.
                if (fixing_active.load() && last_fix_time != 0 &&
                    time(NULL) - last_fix_time > 2)
                    fixing_active.store(false);
                // ====================================================================
                // Reset Viterbi after 10 unsynced blocks (unless fixing keeps it alive).
                if (deframer.getState() == deframer.STATE_NOSYNC && !fixing_active.load())
                {
                    noSyncsRuns++;
                    if (noSyncsRuns >= 10) { viterbi.reset(); noSyncsRuns = 0; }
                }
                else
                {
                    noSyncsRuns = 0;
                }

                for (int i = 0; i < frames; i++)
                {
                    uint8_t *cadu = &frame_buffer[i * d_cadu_size];

                    derand_ccsds(&cadu[4], d_cadu_size - 4);
                    rs.decode_interlaved(&cadu[4], true, 4, errors);
                    data_out.write((char *)cadu, d_cadu_size);

                    ccsds::ccsds_aos::VCDU vcdu = ccsds::ccsds_aos::parseVCDU(cadu);

                    if (vcdu.vcid == 9)
                    {
                        std::vector<ccsds::CCSDSPacket> ccsdsFrames = demuxer_vcid9.work(cadu);
                        for (ccsds::CCSDSPacket &pkt : ccsdsFrames)
                            if (pkt.header.apid == 103 || pkt.header.apid == 104)
                                avhrr_reader.work_metop(pkt);
                    }
                    else if (vcdu.vcid == 10)
                    {
                        std::vector<ccsds::CCSDSPacket> ccsdsFrames = demuxer_vcid10.work(cadu);
                        for (ccsds::CCSDSPacket &pkt : ccsdsFrames)
                            if (pkt.header.apid == 150)
                                iasi_reader_img.work(pkt);
                    }
                }
            }

            if (input_data_type == DATA_FILE)
                progress = data_in.tellg();

            module_stats["deframer_lock"]  = deframer.getState() == deframer.STATE_SYNCED;
            module_stats["viterbi_ber"]    = viterbi.ber();
            module_stats["viterbi_lock"]   = viterbi.getState();
            module_stats["rs_avg"]         = (errors[0] + errors[1] + errors[2] + errors[3]) / 4;
            module_stats["avhrr_lines"]    = avhrr_reader.lines;
            module_stats["iasi_img_lines"] = iasi_reader_img.lines * 64;

            if (time(NULL) % 10 == 0 && lastTime != time(NULL))
            {
                lastTime = time(NULL);
                std::string viterbi_state = viterbi.getState() == 0 ? "NOSYNC" : "SYNCED";

                std::string deframer_state;
                if (viterbi.getState() == 0)                            deframer_state = "NOSYNC";
                else if (fixing_active.load())                          deframer_state = "SYNCED(FIX)";
                else if (deframer.getState() == deframer.STATE_NOSYNC)  deframer_state = "NOSYNC";
                else if (deframer.getState() == deframer.STATE_SYNCING) deframer_state = "SYNCING";
                else                                                    deframer_state = "SYNCED";

                logger->info("Progress " + std::to_string(round(((double)progress / (double)filesize) * 1000.0) / 10.0) + "%, Viterbi : " + viterbi_state + " BER : " + std::to_string(viterbi.ber()) + ", Deframer : " + deframer_state +
                             ", AVHRR : " + std::to_string(avhrr_reader.lines) + " lines" +
                             ", IASI-IMG : " + std::to_string(iasi_reader_img.lines * 64) + " lines");
            }
        }

        data_out.close();
        if (input_data_type == DATA_FILE)
            data_in.close();

        logger->info("AVHRR lines    : " + std::to_string(avhrr_reader.lines));
        logger->info("IASI-IMG lines : " + std::to_string(iasi_reader_img.lines * 64));
    }

    void MetOpAHRPTDecoderModule::drawUI(bool window)
    {
        ImGui::Begin("MetOp AHRPT Decoder", NULL, window ? 0 : NOWINDOW_FLAGS);

        float ber = viterbi.ber();

        ImGui::BeginGroup();
        {
            ImDrawList *draw_list = ImGui::GetWindowDrawList();
            ImVec2 rect_min = ImGui::GetCursorScreenPos();
            ImVec2 rect_max = { rect_min.x + 200 * ui_scale, rect_min.y + 200 * ui_scale };
            draw_list->AddRectFilled(rect_min, rect_max, style::theme.widget_bg);
            draw_list->PushClipRect(rect_min, rect_max);

            for (int i = 0; i < 2048; i++)
            {
                draw_list->AddCircleFilled(ImVec2(ImGui::GetCursorScreenPos().x + (int)(100 * ui_scale + (((int8_t *)soft_buffer)[i * 2 + 0] / 127.0) * 100 * ui_scale) % int(200 * ui_scale),
                                                  ImGui::GetCursorScreenPos().y + (int)(100 * ui_scale + (((int8_t *)soft_buffer)[i * 2 + 1] / 127.0) * 100 * ui_scale) % int(200 * ui_scale)),
                                           2 * ui_scale,
                                           style::theme.constellation);
            }

            draw_list->PopClipRect();
            ImGui::Dummy(ImVec2(200 * ui_scale + 3, 200 * ui_scale + 3));
        }
        ImGui::EndGroup();

        ImGui::SameLine();

        ImGui::BeginGroup();
        {
            // Viterbi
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

            // Deframer
            ImGui::Button("Deframer", {200 * ui_scale, 20 * ui_scale});
            {
                ImGui::Text("State : ");
                ImGui::SameLine();

                if (viterbi.getState() == 0)
                    ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "NOSYNC");
                else if (fixing_active.load())
                    ImGui::TextColored(style::theme.green, "SYNCED(FIX)");
                else if (deframer.getState() == deframer.STATE_NOSYNC)
                    ImGui::TextColored(style::theme.red, "NOSYNC");
                else if (deframer.getState() == deframer.STATE_SYNCING)
                    ImGui::TextColored(style::theme.orange, "SYNCING");
                else
                    ImGui::TextColored(style::theme.green, "SYNCED");

                ImGui::Text("Fixed : %s", format_count(fixed_sync_count.load()).c_str());
            }

            ImGui::Spacing();

            // Reed-Solomon
            ImGui::Button("Reed-Solomon", {200 * ui_scale, 20 * ui_scale});
            {
                ImGui::Text("RS    : ");
                for (int i = 0; i < 4; i++)
                {
                    ImGui::SameLine();
                    if (viterbi.getState() == 0 || deframer.getState() == deframer.STATE_NOSYNC)
                        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "%i ", i);
                    else
                    {
                        if (errors[i] == -1)      ImGui::TextColored(style::theme.red,    "%i ", i);
                        else if (errors[i] > 0)   ImGui::TextColored(style::theme.orange, "%i ", i);
                        else                      ImGui::TextColored(style::theme.green,  "%i ", i);
                    }
                }
            }

            ImGui::Spacing();
            ImGui::Checkbox("Show Fix Info", &show_fix_window);
        }
        ImGui::EndGroup();

        if (!streamingInput)
            ImGui::ProgressBar((double)progress / (double)filesize, ImVec2(ImGui::GetContentRegionAvail().x, 20 * ui_scale));

        ImGui::End();

        // Fix info window
        if (show_fix_window)
        {
            if (ImGui::Begin("MetOp AHRPT Fix Info", &show_fix_window))
            {
                ImGui::Text("use_fix : ");
                ImGui::SameLine();
                if (use_fix) ImGui::TextColored(style::theme.green, "Enabled");
                else         ImGui::TextColored(style::theme.red,   "Disabled");

                // This window shows the real, pre-fix deframer state. The main
                // decoder window shows the effective (post-fix) state instead.
                ImGui::Text("Deframer : ");
                ImGui::SameLine();
                if (viterbi.getState() == 0)
                    ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "NOSYNC");
                else if (deframer.getState() == deframer.STATE_NOSYNC)
                    ImGui::TextColored(style::theme.red, "NOSYNC");
                else if (deframer.getState() == deframer.STATE_SYNCING)
                    ImGui::TextColored(style::theme.orange, "SYNCING");
                else
                    ImGui::TextColored(style::theme.green, "SYNCED");

                ImGui::Text("Fixing  : ");
                ImGui::SameLine();
                if (!use_fix)
                    ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "-");
                else if (fixing_active.load())
                    ImGui::TextColored(style::theme.green, "ACTIVE");
                else
                    ImGui::TextColored(style::theme.orange, "IDLE");

                ImGui::Text("Fixed syncs : %s", format_count(fixed_sync_count.load()).c_str());
                ImGui::Text("Normal syncs: %s", format_count(consecutive_syncs).c_str());
                ImGui::Text("CADU sz : %d", d_cadu_size);

                ImGui::Separator();
                ImGui::TextColored(style::theme.green, "AVHRR    : %d lines", avhrr_reader.lines);
                ImGui::TextColored(style::theme.green, "IASI-IMG : %d lines", iasi_reader_img.lines * 64);
            }
            ImGui::End();
        }
    }

    std::string MetOpAHRPTDecoderModule::getID()
    {
        return "metop_ahrpt_decoder";
    }

    std::vector<std::string> MetOpAHRPTDecoderModule::getParameters()
    {
        return {"viterbi_outsync_after", "viterbi_ber_thresold", "use_fix", "cadu_size"};
    }

    std::shared_ptr<ProcessingModule> MetOpAHRPTDecoderModule::getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters)
    {
        return std::make_shared<MetOpAHRPTDecoderModule>(input_file, output_file_hint, parameters);
    }
} // namespace metop