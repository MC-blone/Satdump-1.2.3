#pragma once

#include "core/module.h"
#include "common/codings/deframing/bpsk_ccsds_deframer.h"
#include "common/codings/viterbi/viterbi_3_4.h"
#include "metop_fix_framer.h"
#include <fstream>
#include <ctime>
#include <atomic>
#include <cstdint>

#include "common/ccsds/ccsds_aos/demuxer.h"
#include "../instruments/avhrr/avhrr_reader.h"
#include "instruments/iasi/iasi_imaging_reader.h"

namespace metop
{
    class MetOpAHRPTDecoderModule : public ProcessingModule
    {
    public:
        // What the fix path is currently doing, for the UI.
        enum FixUiState
        {
            FIX_OFF = 0,      // use_fix disabled
            FIX_WAIT_VITERBI, // Viterbi not locked, nothing to fix
            FIX_NORMAL_SYNC,  // deframer SYNCED, fix not used (normal decoding)
            FIX_LOCKING,      // collecting the first N consecutive ASMs
            FIX_ACTIVE,       // locked, injecting CADUs at the predicted positions
            FIX_SUSPENDED     // main decoder has been NOSYNC for too long
        };

    protected:
        int   d_viterbi_outsync_after;
        float d_viterbi_ber_thresold;
        int   d_cadu_size;
        int   d_fix_asm_errors;
        int   d_fix_lock_syncs;
        int   d_fix_timeout;

        uint8_t *viterbi_out;
        int8_t  *soft_buffer;

        std::ifstream data_in;
        std::ofstream data_out;
        std::atomic<uint64_t> filesize;
        std::atomic<uint64_t> progress;

        viterbi::Viterbi3_4 viterbi;
        deframing::BPSK_CCSDS_Deframer deframer;
        // Completely separate framer for the fix path: the original deframer
        // is never fed anything artificial.
        deframing::BPSK_CCSDS_Deframer fix_deframer;
        ASMFixFramer fix_framer;

        int errors[4];

        noaa_metop::avhrr::AVHRRReader avhrr_reader;
        iasi::IASIIMGReader iasi_reader_img;

        ccsds::ccsds_aos::Demuxer demuxer_vcid9;
        ccsds::ccsds_aos::Demuxer demuxer_vcid10;

        // Fix state
        bool     use_fix           = false;
        bool     fix_suspended     = false;
        uint64_t consecutive_syncs = 0;
        time_t   last_sync_time    = 0;
        time_t   last_normal_sync  = 0;
        time_t   last_fix_time     = 0;
        time_t   last_asm_seen     = 0;

        std::atomic<bool>     fixing_active{false};
        std::atomic<uint64_t> fixed_sync_count{0};
        std::atomic<uint64_t> fix_coasted_count{0};
        std::atomic<uint64_t> fix_duplicates{0};
        std::atomic<uint64_t> fix_asm_hits{0};
        std::atomic<int>      fix_asm_best{32};
        std::atomic<int>      fix_lock_progress{0};
        std::atomic<int>      fix_ui_state{FIX_OFF};

        // UI
        bool   show_fix_window   = false;
        float  ber_history[200];

    public:
        MetOpAHRPTDecoderModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters);
        ~MetOpAHRPTDecoderModule();
        void init() override;
        void stop() override;
        void process() override;
        void drawUI(bool window) override;
        std::vector<ModuleDataType> getInputTypes();
        std::vector<ModuleDataType> getOutputTypes();

    public:
        static std::string getID();
        virtual std::string getIDM() { return getID(); };
        static std::vector<std::string> getParameters();
        static std::shared_ptr<ProcessingModule> getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters);
    };
} // namespace metop
