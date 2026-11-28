#include "module_metop_ahrpt_decoder.h"
#include "common/codings/reedsolomon/reedsolomon.h"
#include "logger.h"
#include "common/widgets/themed_widgets.h"
#include "common/codings/randomization.h"
#include "metop_fix_framer.h"

#include "common/ccsds/ccsds_aos/vcdu.h"
#include "common/ccsds/ccsds_aos/demuxer.h"
#include "../instruments/avhrr/avhrr_reader.h"
#include "instruments/iasi/iasi_imaging_reader.h"

#include <algorithm>
#include <array>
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
          d_fix_asm_errors(parameters.contains("fix_asm_errors") ? parameters["fix_asm_errors"].get<int>() : 4),
          d_fix_lock_syncs(parameters.contains("fix_lock_syncs") ? parameters["fix_lock_syncs"].get<int>() : 5),
          d_fix_timeout(parameters.contains("fix_timeout") ? parameters["fix_timeout"].get<int>() : 120),
          viterbi(d_viterbi_ber_thresold, d_viterbi_outsync_after, BUFFER_SIZE),
          deframer(d_cadu_size * 8),
          fix_framer(d_cadu_size * 8, CCSDS_SYNC_WORD, d_fix_asm_errors, d_fix_lock_syncs),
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
        logger->info("use_fix  : " + std::string(use_fix ? "true" : "false") +
                     ", ASM tolerance: " + std::to_string(d_fix_asm_errors) + " bit" +
                     ", lock after: " + std::to_string(d_fix_lock_syncs) + " syncs" +
                     ", timeout: " + std::to_string(d_fix_timeout) + " s");

        time_t lastTime = 0;

        reedsolomon::ReedSolomon rs(reedsolomon::RS223);

        std::vector<uint8_t> frame_buffer(d_cadu_size * 10);

        int noSyncsRuns = 0;

        // Buffers used by the fix path. At most two CADUs can complete per
        // block (block bits / CADU bits), keep some slack.
        std::vector<uint8_t> fix_buffer((size_t)d_cadu_size * 4);

        // Recently emitted VCDU headers (8 bytes after the ASM, derandomized)
        // used to suppress frames emitted twice: once by the deframer and once
        // by the fix path.
        std::array<uint64_t, 256> recent_headers;
        recent_headers.fill(0);
        size_t recent_header_pos = 0;

        std::vector<uint8_t> fix_ok(fix_buffer.size() / (size_t)d_cadu_size + 1);
        std::vector<uint8_t> fix_bits((size_t)d_cadu_size * 8 * 4);

        last_normal_sync = time(NULL);
        last_asm_seen = time(NULL);

        uint64_t hits_snapshot = 0;
        time_t   hits_time = time(NULL);

        auto emit_cadu = [&](uint8_t *cadu, bool from_fix, bool asm_ok = true)
        {
            if (d_cadu_size < 8)
                return;

            derand_ccsds(&cadu[4], d_cadu_size - 4);
            rs.decode_interlaved(&cadu[4], true, 4, errors);

            uint64_t key = 0;
            for (int i = 0; i < 8; i++)
                key = (key << 8) | cadu[4 + i];

            if (from_fix)
            {
                bool duplicate = false;
                for (size_t i = 0; i < recent_headers.size(); i++)
                    if (recent_headers[i] == key) { duplicate = true; break; }

                if (duplicate)
                {
                    uint64_t d = fix_duplicates.load();
                    if (d != UINT64_MAX)
                        fix_duplicates.store(d + 1);
                    return;
                }

                uint64_t c = fixed_sync_count.load();
                if (c != UINT64_MAX)
                    fixed_sync_count.store(c + 1);

                if (!asm_ok)
                {
                    uint64_t k = fix_coasted_count.load();
                    if (k != UINT64_MAX)
                        fix_coasted_count.store(k + 1);
                }

                last_fix_time = time(NULL);
                fixing_active.store(true);
            }

            recent_headers[recent_header_pos] = key;
            recent_header_pos = (recent_header_pos + 1) % recent_headers.size();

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
        };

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

                int def_state = deframer.getState();
                int vit_state = viterbi.getState();

                // Keep the written buffer bounded even if the deframer returns more.
                const int max_frames = d_cadu_size > 0 ? (int)(frame_buffer.size() / d_cadu_size) : 0;
                if (frames > max_frames) frames = max_frames;
                if (frames < 0) frames = 0;

                // 1) Real sync -> count it.
                if (def_state == deframer.STATE_SYNCED && vit_state != 0)
                {
                    if (consecutive_syncs != UINT64_MAX)
                        consecutive_syncs++;
                    last_sync_time = time(NULL);
                }

                // 2) Viterbi unlocked -> nothing can be fixed.
                if (vit_state == 0)
                    fixing_active.store(false);

                for (int i = 0; i < frames; i++)
                    emit_cadu(&frame_buffer[(size_t)i * d_cadu_size], false);

                // 3) Fix path. It does not touch the deframer at all: it
                //    looks for ASMs in the raw Viterbi bits, locks after N
                //    consecutive ones and then injects a CADU at every
                //    predicted ASM position (coasting), so Reed-Solomon keeps
                //    decoding through the gaps. Injection happens only while
                //    the main deframer is NOSYNC: normal decoding is untouched.
                const time_t now = time(NULL);

                if (use_fix)
                {
                    // "Main decoder is not unsynced" keeps the timeout clock
                    // alive: only a hard NOSYNC counts against it.
                    if (def_state != deframer.STATE_NOSYNC)
                    {
                        // The fix is only ever a stand-in for the real
                        // deframer. Release it the moment the deframer is
                        // SYNCING or SYNCED again, so it can never stay on
                        // (and hold the Viterbi hostage while coasting).
                        last_normal_sync = now;
                        fix_suspended = false;
                        fix_framer.reset();
                        fixing_active.store(false);
                    }
                    else if (d_fix_timeout > 0 && now - last_normal_sync > d_fix_timeout)
                    {
                        // Main decoder unsynced for too long: stop injecting.
                        fix_suspended = true;
                        fix_framer.reset();
                        fixing_active.store(false);
                    }
                    else if (fix_framer.locked() && last_asm_seen != 0 && now - last_asm_seen > 3)
                    {
                        // Locked but no confirmed ASM for a while: drop the
                        // coast and let Viterbi re-acquire by itself.
                        fix_framer.reset();
                        fixing_active.store(false);
                    }

                    if (vit_state != 0 && !fix_suspended)
                    {
                        const int max_fix = (int)(fix_buffer.size() / d_cadu_size);
                        int nfix = fix_framer.work(viterbi_out, num_samp, fix_buffer.data(),
                                                   max_fix, fix_ok.data());
                        fix_asm_best.store(fix_framer.lastBlockBestDistance());
                        fix_asm_hits.store(fix_framer.asmHits());
                        if (fix_framer.lastBlockHits() > 0)
                            last_asm_seen = now;
                        fix_lock_progress.store(fix_framer.locked() ? d_fix_lock_syncs
                                                                    : fix_framer.consecutive());

                        if (def_state == deframer.STATE_NOSYNC && nfix > 0)
                        {
                            // Put 1ACFFC1D back at the expected position and
                            // feed the result to the ORIGINAL deframer, exactly
                            // like a normal block: it frames, we then run
                            // Reed-Solomon and clear the cache.
                            const int cadu_bits = d_cadu_size * 8;
                            int nbits = 0;
                            for (int i = 0; i < nfix && i < max_fix; i++)
                            {
                                const uint8_t *c = &fix_buffer[(size_t)i * d_cadu_size];
                                for (int b = 0; b < cadu_bits && nbits < (int)fix_bits.size(); b++)
                                    fix_bits[nbits++] = (uint8_t)((c[b >> 3] >> (7 - (b & 7))) & 1);
                            }

                            int fframes = deframer.work(fix_bits.data(), nbits, frame_buffer.data());
                            for (int i = 0; i < fframes; i++)
                                emit_cadu(&frame_buffer[(size_t)i * d_cadu_size], true, true);
                        }
                    }
                    else
                    {
                        fix_framer.reset();
                        fix_asm_best.store(32);
                        fix_asm_hits.store(0);
                        fix_lock_progress.store(0);
                    }
                }
                else
                {
                    fix_framer.reset();
                    fix_asm_best.store(32);
                    fix_asm_hits.store(0);
                    fix_lock_progress.store(0);
                }

                // Drop the visual FIX state if no fixed frame arrived for a while.
                if (fixing_active.load() && last_fix_time != 0 && now - last_fix_time > 2)
                    fixing_active.store(false);

                // 4) UI state, so "why is it IDLE" is visible at a glance.
                int ui_state;
                if (!use_fix)                                ui_state = FIX_OFF;
                else if (vit_state == 0)                     ui_state = FIX_WAIT_VITERBI;
                else if (fix_suspended)                      ui_state = FIX_SUSPENDED;
                else if (def_state == deframer.STATE_SYNCED) ui_state = FIX_NORMAL_SYNC;
                else if (fix_framer.locked())                ui_state = FIX_ACTIVE;
                else                                         ui_state = FIX_LOCKING;
                fix_ui_state.store(ui_state);

                // Reset Viterbi after 10 unsynced blocks, but never while the
                // fix path is holding the stream: it needs a stable bit phase.
                bool fix_holding = use_fix && !fix_suspended &&
                                   last_asm_seen != 0 && now - last_asm_seen <= 2;
                if (deframer.getState() == deframer.STATE_NOSYNC && !fix_holding)
                {
                    noSyncsRuns++;
                    if (noSyncsRuns >= 10) { viterbi.reset(); noSyncsRuns = 0; }
                }
                else
                {
                    noSyncsRuns = 0;
                }

                // Fake-lock recovery: Viterbi says SYNCED but no ASM has been
                // seen for seconds while trying to lock (wrong phase or wrong
                // puncturing shift). Force a re-acquisition.
                if (use_fix && vit_state != 0 && !fix_framer.locked() &&
                    def_state != deframer.STATE_SYNCED)
                {
                    uint64_t hits = fix_asm_hits.load();
                    if (hits != hits_snapshot)
                    {
                        hits_snapshot = hits;
                        hits_time = now;
                    }
                    else if (now - hits_time > 5)
                    {
                        hits_time = now;
                        viterbi.reset();
                        fix_framer.reset();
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
                             ", Fixed : " + format_count(fixed_sync_count.load()) +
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

                if (use_fix)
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
            if (use_fix)
                ImGui::Checkbox("Show Fix Info", &show_fix_window);
        }
        ImGui::EndGroup();

        if (!streamingInput)
            ImGui::ProgressBar((double)progress / (double)filesize, ImVec2(ImGui::GetContentRegionAvail().x, 20 * ui_scale));

        ImGui::End();

        // Fix info window
        if (use_fix && show_fix_window)
        {
            if (ImGui::Begin("MetOp AHRPT Fix Info", &show_fix_window))
            {
                ImGui::Text("use_fix : ");
                ImGui::SameLine();
                if (use_fix) ImGui::TextColored(style::theme.green, "Enabled");
                else         ImGui::TextColored(style::theme.red,   "Disabled");
                ImGui::SameLine();
                ImGui::Text(" (ASM tol %d bit)", d_fix_asm_errors);

                // Real, pre-fix states. The main decoder window shows the
                // effective (post-fix) state instead.
                ImGui::Text("Viterbi : ");
                ImGui::SameLine();
                if (viterbi.getState() == 0)
                    ImGui::TextColored(style::theme.red, "NOSYNC");
                else
                    ImGui::TextColored(style::theme.green, "SYNCED");
                ImGui::SameLine();
                ImGui::Text(" BER %.3f", viterbi.ber());

                ImGui::Text("Deframer: ");
                ImGui::SameLine();
                if (viterbi.getState() == 0)
                    ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "NOSYNC");
                else if (deframer.getState() == deframer.STATE_NOSYNC)
                    ImGui::TextColored(style::theme.red, "NOSYNC");
                else if (deframer.getState() == deframer.STATE_SYNCING)
                    ImGui::TextColored(style::theme.orange, "SYNCING");
                else
                    ImGui::TextColored(style::theme.green, "SYNCED");

                ImGui::Text("Fix     : ");
                ImGui::SameLine();
                switch (fix_ui_state.load())
                {
                case FIX_OFF:
                    ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "DISABLED");
                    break;
                case FIX_WAIT_VITERBI:
                    ImGui::TextColored(style::theme.red, "WAIT VITERBI");
                    break;
                case FIX_NORMAL_SYNC:
                    ImGui::TextColored(style::theme.green, "NORMAL SYNC");
                    break;
                case FIX_SUSPENDED:
                    ImGui::TextColored(style::theme.red, "STOPPED (%ds no sync)", d_fix_timeout);
                    break;
                case FIX_ACTIVE:
                    ImGui::TextColored(style::theme.green, "ACTIVE (coasting)");
                    break;
                default:
                    ImGui::TextColored(style::theme.orange, "LOCKING %d/%d",
                                       fix_lock_progress.load(), d_fix_lock_syncs);
                    break;
                }

                ImGui::Text("ASM best: %d/32  hits %s", fix_asm_best.load(),
                            format_count(fix_asm_hits.load()).c_str());
                ImGui::Text("Fixed   : %s  (coast %s)", format_count(fixed_sync_count.load()).c_str(),
                            format_count(fix_coasted_count.load()).c_str());
                ImGui::Text("Normal syncs: %s", format_count(consecutive_syncs).c_str());
                ImGui::Text("CADU sz : %d", d_cadu_size);

                if (use_fix && fix_ui_state.load() == FIX_LOCKING && fix_asm_hits.load() == 0)
                {
                    ImGui::Separator();
                    ImGui::TextColored(style::theme.red, "No ASM in the bit stream.");
                    ImGui::TextWrapped("Viterbi lock is fake, or demod / symbol rate is wrong.");
                }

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
        return {"viterbi_outsync_after", "viterbi_ber_thresold", "use_fix", "fix_asm_errors",
                "fix_lock_syncs", "fix_timeout", "cadu_size"};
    }

    std::shared_ptr<ProcessingModule> MetOpAHRPTDecoderModule::getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters)
    {
        return std::make_shared<MetOpAHRPTDecoderModule>(input_file, output_file_hint, parameters);
    }
} // namespace metop