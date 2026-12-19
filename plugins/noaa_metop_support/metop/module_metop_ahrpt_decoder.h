#pragma once

#include "core/module.h"
#include "common/codings/deframing/bpsk_ccsds_deframer.h"
#include "common/codings/viterbi/viterbi_3_4.h"
#include <fstream>

#include "common/ccsds/ccsds_aos/vcdu.h"
#include "common/ccsds/ccsds_aos/demuxer.h"
#include "../instruments/avhrr/avhrr_reader.h"
#include "../instruments/mhs/mhs_reader.h"
#include "instruments/ascat/ascat_reader.h"
#include "instruments/iasi/iasi_reader.h"
#include "instruments/iasi/iasi_imaging_reader.h"
#include "../instruments/amsu/amsu_reader.h"
#include "instruments/gome/gome_reader.h"
#include "instruments/sem/sem_reader.h"

namespace metop
{
    class MetOpAHRPTDecoderModule : public ProcessingModule
    {
    protected:
        int d_viterbi_outsync_after;
        float d_viterbi_ber_thresold;

        uint8_t *viterbi_out;
        int8_t *soft_buffer;

        std::ifstream data_in;
        std::ofstream data_out;
        std::atomic<uint64_t> filesize;
        std::atomic<uint64_t> progress;

        viterbi::Viterbi3_4 viterbi;
        deframing::BPSK_CCSDS_Deframer deframer;

        int errors[4];

        // Optional all-instrument preview. Readers are only allocated and fed
        // when the pipeline parameter "preview_all" is enabled.
        bool prevew_all = false;
        noaa_metop::avhrr::AVHRRReader *avhrr_reader = nullptr;
        noaa_metop::mhs::MHSReader *mhs_reader = nullptr;
        ascat::ASCATReader *ascat_reader = nullptr;
        iasi::IASIReader *iasi_reader = nullptr;
        iasi::IASIIMGReader *iasi_reader_img = nullptr;
        noaa_metop::amsu::AMSUReader *amsu_reader = nullptr;
        gome::GOMEReader *gome_reader = nullptr;
        sem::SEMReader *sem_reader = nullptr;
        int preview_admin_msg_count = 0;
        ccsds::ccsds_aos::Demuxer *demuxer_vcid3 = nullptr;
        ccsds::ccsds_aos::Demuxer *demuxer_vcid9 = nullptr;
        ccsds::ccsds_aos::Demuxer *demuxer_vcid10 = nullptr;
        ccsds::ccsds_aos::Demuxer *demuxer_vcid12 = nullptr;
        ccsds::ccsds_aos::Demuxer *demuxer_vcid15 = nullptr;
        ccsds::ccsds_aos::Demuxer *demuxer_vcid24 = nullptr;
        ccsds::ccsds_aos::Demuxer *demuxer_vcid34 = nullptr;

        // UI Stuff
        float ber_history[200];
        int8_t const_iq[2048 * 2];
        double last_const_time = 0;
        float const_gain = 1.0f;
        bool const_gain_ready = false;

    public:
        MetOpAHRPTDecoderModule(std::string input_file, std::string output_file_hint, nlohmann::json parameters);
        ~MetOpAHRPTDecoderModule();
        void process();
        void drawUI(bool window);
        std::vector<ModuleDataType> getInputTypes();
        std::vector<ModuleDataType> getOutputTypes();

    public:
        static std::string getID();
        virtual std::string getIDM() { return getID(); };
        static std::vector<std::string> getParameters();
        static std::shared_ptr<ProcessingModule> getInstance(std::string input_file, std::string output_file_hint, nlohmann::json parameters);
    };
} // namespace metop