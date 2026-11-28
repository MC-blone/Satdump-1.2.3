#pragma once

#include "core/module.h"
#include "imgui/imgui_image.h"
#include "common/image/image.h"
#include <vector>
#include <string>
#include <mutex>

namespace noaa2_hrpt
{
    class NOAA2HRPTDecoderModule : public ProcessingModule
    {
    protected:
        // Fixed preview texture.  It never grows with the image; new lines are
        // converted incrementally and the texture is uploaded at a throttled rate.
        static constexpr int MAX_PREVIEW_W = 1024;
        static constexpr int MAX_PREVIEW_H = 2048;

        std::atomic<uint64_t> filesize;
        std::atomic<uint64_t> progress;

        int samples_per_line = 13107;
        int line_width = 26214; // decoded samples per line (2 * samples_per_line)
        int line_cnt = 0;

        // Full resolution data, only used for the final files.
        std::vector<uint8_t> full_imagebuf;
        std::vector<uint8_t> current_line;
        std::mutex img_mtx;

        instrument_status_t decode_status = DECODING;
        std::atomic<bool> preview_dirty{false};

        // Preview texture (fixed MAX_PREVIEW_W x MAX_PREVIEW_H)
        unsigned int textureID = 0;
        uint32_t *textureBuffer = nullptr;
        int preview_w = 0;
        int preview_h = 0;
        int preview_vstep = 1;
        int rendered_lines = 0;
        int preview_vmin = 0;
        int preview_vmax = 255;
        bool texture_dirty = false;
        double last_texture_upload = -1.0;

        float zoom = 1.0f;
        float aspect_ratio = 1.0f;

        void update_preview(bool force);
        void apply_stretch_and_save(const std::vector<uint8_t>& raw_data, int w, int h,
                                    float p_low, float p_high, const std::string& filename);

    public:
        NOAA2HRPTDecoderModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters);
        virtual ~NOAA2HRPTDecoderModule();
        void process();
        void drawUI(bool window);
        std::vector<ModuleDataType> getInputTypes() { return {DATA_FILE, DATA_STREAM}; }
        std::vector<ModuleDataType> getOutputTypes() { return {DATA_FILE}; }

    public:
        static std::string getID();
        virtual std::string getIDM() { return getID(); };
        static std::vector<std::string> getParameters();
        static std::shared_ptr<ProcessingModule> getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters);
    };
}