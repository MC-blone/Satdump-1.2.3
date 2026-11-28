#include "module_noaa2_hrpt_decoder.h"
#include "logger.h"
#include "imgui/imgui.h"
#include "common/utils.h"
#include "common/image/io.h"
#include "common/image/processing.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <ctime>
#include <vector>

namespace noaa2_hrpt
{
    NOAA2HRPTDecoderModule::NOAA2HRPTDecoderModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters)
        : ProcessingModule(input_file, output_file_hint, parameters)
    {
        if (parameters.contains("samples_per_line")) samples_per_line = parameters["samples_per_line"].get<int>();
        if (samples_per_line < 1) samples_per_line = 13107;
        line_width = samples_per_line * 2;
        full_imagebuf.reserve((size_t)line_width * 2048);
        current_line.reserve(line_width);
        filesize = 0;
        progress = 0;
    }

    NOAA2HRPTDecoderModule::~NOAA2HRPTDecoderModule() {
        if (textureBuffer != nullptr) { delete[] textureBuffer; textureBuffer = nullptr; }
        if (textureID != 0) deleteImageTexture(textureID);
    }

    // The preview is built incrementally: only newly decoded lines are converted
    // and only the preview texture is refreshed, never the full-resolution image.
    void NOAA2HRPTDecoderModule::update_preview(bool force)
    {
        std::lock_guard<std::mutex> lock(img_mtx);
        if (line_cnt <= 0 || line_width <= 0 || full_imagebuf.empty() || textureBuffer == nullptr)
            return;

        // The saved image is resized from line_width to samples_per_line, i.e.
        // two input samples per output pixel. Preview the same geometry so the
        // live image is not horizontally stretched.
        const int preview_cols = std::max(1, line_width / 2);
        preview_w = std::min(preview_cols, MAX_PREVIEW_W);
        if (preview_w <= 0)
            return;

        // Keep at most MAX_PREVIEW_H rows. Once the image is taller, decimate
        // vertically by a power of two instead of scrolling/copying every row.
        int vstep = 1;
        while ((int64_t)line_cnt > (int64_t)MAX_PREVIEW_H * vstep)
            vstep <<= 1;

        bool rebuild = force || vstep != preview_vstep || rendered_lines == 0;
        if (rebuild)
        {
            preview_vstep = vstep;
            rendered_lines = 0;
        }

        preview_h = (int)std::min<int64_t>(((int64_t)line_cnt + vstep - 1) / vstep, MAX_PREVIEW_H);
        if (preview_h <= 0)
            return;

        aspect_ratio = (float)preview_cols / (float)std::max(1, line_cnt);

        // Recompute the (sampled) stretch range only on a full rebuild, so old
        // and new rows keep a consistent brightness while decoding live.
        if (rebuild)
        {
            int vmin = 255, vmax = 0;
            int row_step = std::max(1, line_cnt / 512);
            int col_step = std::max(1, line_width / 64);
            for (int y = 0; y < line_cnt; y += row_step)
            {
                const uint8_t *row = &full_imagebuf[(size_t)y * line_width];
                for (int x = 0; x < line_width; x += col_step)
                {
                    uint8_t v = row[x];
                    if (v < vmin) vmin = v;
                    if (v > vmax) vmax = v;
                }
            }
            if (vmax <= vmin) vmax = vmin + 1;
            preview_vmin = vmin;
            preview_vmax = vmax;
        }

        const uint32_t alpha = 255u << 24;
        const int range = preview_vmax - preview_vmin;
        bool changed = rebuild;

        for (int y = rebuild ? 0 : rendered_lines; y < line_cnt; ++y)
        {
            int py = y / vstep;
            if (py >= MAX_PREVIEW_H)
                break;
            // In decimated mode only one line per output row is needed, but make
            // sure the newest partial row is filled too.
            if (vstep > 1 && (y % vstep) != 0 && y != line_cnt - 1)
                continue;

            const uint8_t *row = &full_imagebuf[(size_t)y * line_width];
            uint32_t *dst = &textureBuffer[(size_t)py * MAX_PREVIEW_W];
            for (int px = 0; px < preview_w; ++px)
            {
                int sx = (int)((int64_t)px * preview_cols / preview_w) * 2;
                int v = ((int)row[sx] + (int)row[sx + 1] + 1) / 2;
                int stretched = (v - preview_vmin) * 255 / range;
                if (stretched < 0) stretched = 0;
                if (stretched > 255) stretched = 255;
                dst[px] = alpha | ((uint32_t)stretched << 16) |
                          ((uint32_t)stretched << 8) | (uint32_t)stretched;
            }
            changed = true;
        }

        rendered_lines = line_cnt;
        if (changed)
            texture_dirty = true;
    }

    void NOAA2HRPTDecoderModule::apply_stretch_and_save(const std::vector<uint8_t>& raw_data, int w, int h, float p_low, float p_high, const std::string& filename) {
        // Estimate the percentiles from a sample instead of sorting every pixel
        // (the original full sort took tens of seconds on a phone).
        // About one million samples is enough for 8-bit data.
        const size_t TARGET_SAMPLES = 1000000;
        size_t step = std::max<size_t>(1, raw_data.size() / TARGET_SAMPLES);

        std::vector<uint8_t> sample;
        sample.reserve(raw_data.size() / step + 1);
        for (size_t i = 0; i < raw_data.size(); i += step)
            sample.push_back(raw_data[i]);
        std::sort(sample.begin(), sample.end());

        int pmin = 0, pmax = 255;
        if (!sample.empty()) {
            size_t lo_idx = (size_t)(sample.size() * (p_low / 100.0));
            size_t hi_idx = (size_t)(sample.size() * (p_high / 100.0));
            if (lo_idx >= sample.size()) lo_idx = sample.size() - 1;
            if (hi_idx >= sample.size()) hi_idx = sample.size() - 1;
            pmin = sample[lo_idx];
            pmax = sample[hi_idx];
            if (pmax <= pmin) pmax = pmin + 1;
        }

        logger->debug("Stretch [%s]: raw=%zu, sample=%zu, step=%zu, pmin=%d, pmax=%d",
                      filename.c_str(), raw_data.size(), sample.size(), step, pmin, pmax);

        // Full linear stretch (O(N), not a bottleneck).
        std::vector<uint8_t> stretched(raw_data.size());
        for (size_t i = 0; i < raw_data.size(); ++i) {
            stretched[i] = (uint8_t)std::clamp((raw_data[i] - pmin) * 255 / (pmax - pmin), 0, 255);
        }

        image::Image img(stretched.data(), 8, w, h, 1);
        if (w != samples_per_line) img.resize(samples_per_line, h);
        image::save_img(img, filename);
    }

    void NOAA2HRPTDecoderModule::process() {
        filesize = input_data_type == DATA_FILE ? getFilesize(d_input_file) : 0;
        progress = filesize.load();
        line_cnt = 0;
        full_imagebuf.clear();
        current_line.clear();
        decode_status = DECODING;

        std::string main_dir = d_output_file_hint;
        size_t slash = main_dir.find_last_of("/\\");
        if (slash != std::string::npos) main_dir.resize(slash);
        else main_dir = ".";

        std::ifstream in;
        bool is_u8 = false;
        const int sp_out = line_width; // decoded samples per image line

        if (input_data_type == DATA_FILE) {
            in.open(d_input_file, std::ios::binary);
            char header[44];
            in.read(header, 44);
            if (in.gcount() == 44 && std::memcmp(header, "RIFF", 4) == 0 && std::memcmp(header + 8, "WAVE", 4) == 0) {
                is_u8 = false;
            } else {
                in.seekg(0, std::ios::beg);
                is_u8 = true;
            }
        }

        std::vector<uint8_t> raw(65536);
        std::vector<uint8_t> conv;   // 8-bit image samples for one input chunk
        conv.reserve(raw.size());
        time_t last_log = 0;

        while (input_data_type == DATA_FILE ? (bool)in : input_active.load()) {
            size_t bytes_read = 0;
            if (input_data_type == DATA_FILE) {
                in.read((char *)raw.data(), raw.size());
                bytes_read = (size_t)in.gcount();
                if (bytes_read == 0) break;
                progress = (uint64_t)in.tellg();
                if (filesize.load() > 0 && progress.load() > filesize.load()) progress = filesize.load();
            } else {
                if (!input_active.load()) break;
                if (input_fifo->read(raw.data(), raw.size()) < 0) break;
                bytes_read = raw.size();
            }

            // Convert outside the image lock: the lock is only held for the
            // bulk append below, so the UI never has to wait for a 64 KB
            // sample-by-sample loop.
            if (is_u8) {
                conv.assign(raw.begin(), raw.begin() + bytes_read);
            } else {
                const size_t n = (bytes_read & ~(size_t)1) / 2;
                conv.resize(n);
                const uint8_t *src = raw.data();
                for (size_t i = 0; i < n; ++i) {
                    int16_t sample;
                    std::memcpy(&sample, src + i * 2, sizeof(sample));
                    int value = ((int)sample >> 8) + 128;
                    conv[i] = (uint8_t)(value < 0 ? 0 : (value > 255 ? 255 : value));
                }
            }

            {
                std::lock_guard<std::mutex> lock(img_mtx);
                const size_t total = conv.size();
                size_t off = 0;
                while (off < total) {
                    const size_t need = (size_t)sp_out - current_line.size();
                    const size_t take = std::min(need, total - off);
                    current_line.insert(current_line.end(), conv.begin() + off, conv.begin() + off + take);
                    off += take;
                    if ((int)current_line.size() >= sp_out) {
                        full_imagebuf.insert(full_imagebuf.end(), current_line.begin(), current_line.end());
                        current_line.clear();
                        ++line_cnt;
                    }
                }
            }

            preview_dirty.store(true);

            time_t now = time(nullptr);
            if (now != last_log && now % 5 == 0) {
                last_log = now;
                double pct = filesize.load() > 0 ? std::min(100.0, (double)progress.load() * 100.0 / (double)filesize.load()) : 0.0;
                logger->info("Progress %.1f%% | Lines: %d", pct, line_cnt);
            }
        }

        if (in.is_open()) in.close();

        decode_status = PROCESSING;
        {
            std::lock_guard<std::mutex> lock(img_mtx);
            if (!current_line.empty()) {
                current_line.resize(sp_out, 0);
                full_imagebuf.insert(full_imagebuf.end(), current_line.begin(), current_line.end());
                current_line.clear(); ++line_cnt;
            }
        }

        if (line_cnt > 0) {
            preview_dirty.store(true);
            decode_status = SAVING;

            time_t now = time(nullptr);
            std::tm tm_now{};
#if defined(_WIN32)
            localtime_s(&tm_now, &now);
#else
            localtime_r(&now, &tm_now);
#endif

            std::stringstream ss;
            ss << std::setfill('0') << std::setw(4) << tm_now.tm_year + 1900 << "-" << std::setw(2) << tm_now.tm_mon + 1 << "-" << std::setw(2) << tm_now.tm_mday << "_" << std::setw(2) << tm_now.tm_hour << "-" << std::setw(2) << tm_now.tm_min << "-" << std::setw(2) << tm_now.tm_sec;

            std::string base_name = main_dir + "/" + ss.str() + "_noaa_2_hrpt_fm";

            logger->info("Applying percentiles stretch and saving...");
            {
                std::lock_guard<std::mutex> lock(img_mtx);
                apply_stretch_and_save(full_imagebuf, sp_out, line_cnt, 0.1f, 99.9f, base_name + "_raw.png");
                apply_stretch_and_save(full_imagebuf, sp_out, line_cnt, 2.0f, 98.0f, base_name + "_Wibt.png");
                std::vector<uint8_t>().swap(full_imagebuf);
            }
            logger->info("Decode complete and images saved.");
        } else {
            logger->error("No complete image lines decoded");
        }

        decode_status = DONE;
    }

    void NOAA2HRPTDecoderModule::drawUI(bool window) {
        ImGui::Begin("NOAA-2 HRPT Decoder", nullptr, window ? 0 : NOWINDOW_FLAGS);

        if (textureBuffer == nullptr || textureID == 0)
        {
            textureBuffer = new uint32_t[(size_t)MAX_PREVIEW_W * MAX_PREVIEW_H];
            for (size_t i = 0; i < (size_t)MAX_PREVIEW_W * MAX_PREVIEW_H; ++i)
                textureBuffer[i] = 0xFF000000u;
            textureID = makeImageTexture();
            updateImageTexture(textureID, textureBuffer, MAX_PREVIEW_W, MAX_PREVIEW_H);
        }

        if (preview_dirty.exchange(false))
            update_preview(false);

        // Full texture uploads are expensive on phones. Batch them to a few Hz;
        // the CPU work above only touches the newly decoded rows.
        double now = ImGui::GetTime();
        if (texture_dirty && (last_texture_upload < 0.0 || now - last_texture_upload >= 0.25))
        {
            updateImageTexture(textureID, textureBuffer, MAX_PREVIEW_W, MAX_PREVIEW_H);
            texture_dirty = false;
            last_texture_upload = now;
        }

        float avail_width = std::max(100.0f, ImGui::GetContentRegionAvail().x - 100 * ui_scale);
        float avail_height = 300 * ui_scale;
        ImGui::BeginChild("ImageScroll", ImVec2(avail_width, avail_height), true, ImGuiWindowFlags_HorizontalScrollbar);

        float ratio = aspect_ratio > 0 ? aspect_ratio : 1.0f;
        float display_height = avail_height * zoom;
        float display_width = display_height * ratio;
        if (display_width > avail_width * zoom) {
            display_width = avail_width * zoom;
            display_height = display_width / ratio;
        }

        if (textureID != 0 && textureBuffer != nullptr && preview_w > 0 && preview_h > 0) {
            // Show only the valid part of the fixed-size texture.
            ImVec2 uv0(0.0f, 0.0f);
            ImVec2 uv1((float)preview_w / (float)MAX_PREVIEW_W,
                       (float)preview_h / (float)MAX_PREVIEW_H);
            ImGui::Image((void *)(intptr_t)textureID, ImVec2(display_width, display_height), uv0, uv1);
            if (ImGui::IsItemHovered() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
                ImVec2 delta = ImGui::GetIO().MouseDelta;
                ImGui::SetScrollX(ImGui::GetScrollX() - delta.x);
                ImGui::SetScrollY(ImGui::GetScrollY() - delta.y);
            }
        }
        ImGui::EndChild();
        ImGui::SameLine();

        ImGui::BeginGroup();
        ImGui::Button("Controls", ImVec2(80 * ui_scale, 20 * ui_scale));
        if (ImGui::Button("Zoom +", ImVec2(80 * ui_scale, 30 * ui_scale))) zoom = std::min(zoom + 0.2f, 5.0f);
        if (ImGui::Button("Zoom -", ImVec2(80 * ui_scale, 30 * ui_scale))) zoom = std::max(zoom - 0.2f, 0.1f);
        if (ImGui::Button("Reset", ImVec2(80 * ui_scale, 30 * ui_scale))) { zoom = 1.0f; ImGui::SetScrollX(0); ImGui::SetScrollY(0); }
        ImGui::Spacing();
        ImGui::Button("Status", ImVec2(80 * ui_scale, 20 * ui_scale));
        drawStatus(decode_status);
        ImGui::Spacing();
        ImGui::Text("Lines : %d", line_cnt);
        ImGui::Text("Preview: %d x %d", preview_w, preview_h);
        ImGui::Text("Ratio : %.2f", aspect_ratio);
        ImGui::Text("Zoom  : %.1fx", zoom);
        ImGui::EndGroup();

        if (input_data_type == DATA_FILE) {
            float pct = filesize.load() > 0 ? std::min(1.0f, (float)progress.load() / (float)filesize.load()) : 0.0f;
            ImGui::ProgressBar(pct, ImVec2(ImGui::GetContentRegionAvail().x, 20 * ui_scale));
        }
        ImGui::End();
    }

    std::string NOAA2HRPTDecoderModule::getID() { return "noaa2_hrpt_decoder"; }
    std::vector<std::string> NOAA2HRPTDecoderModule::getParameters() { return {"samples_per_line"}; }
    std::shared_ptr<ProcessingModule> NOAA2HRPTDecoderModule::getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters) { return std::make_shared<NOAA2HRPTDecoderModule>(input_file, output_file_hint, parameters); }
}