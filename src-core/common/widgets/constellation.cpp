#include "constellation.h"
#include <cstring>
#include "core/style.h"
#include "common/dsp/block.h"

namespace widgets
{
    ConstellationViewer::ConstellationViewer(float hscale, float vscale, int constellation_size) : d_constellation_size(constellation_size), d_hscale(hscale), d_vscale(vscale)
    {
    }

    ConstellationViewer::~ConstellationViewer()
    {
    }

    void ConstellationViewer::pushComplexScaled(complex_t *buffer, int size, float scale)
    {
        int to_copy = std::min<int>(CONST_SIZE, size);
        int to_move = size >= CONST_SIZE ? 0 : CONST_SIZE - size;

        if (to_move > 0)
            std::memmove(&sample_buffer_complex_float[size], sample_buffer_complex_float, to_move * sizeof(complex_t));

        for (int i = 0; i < to_copy; i++)
            sample_buffer_complex_float[i] = buffer[i] * scale;
    }

    void ConstellationViewer::pushComplex(complex_t *buffer, int size)
    {
        int to_copy = std::min<int>(CONST_SIZE, size);
        int to_move = size >= CONST_SIZE ? 0 : CONST_SIZE - size;

        if (to_move > 0)
            std::memmove(&sample_buffer_complex_float[size], sample_buffer_complex_float, to_move * sizeof(complex_t));

        std::memcpy(sample_buffer_complex_float, buffer, to_copy * sizeof(complex_t));
    }

    void ConstellationViewer::pushFloatAndGaussian(float *buffer, int size)
    {
        int to_copy = std::min<int>(CONST_SIZE, size);
        int to_move = size >= CONST_SIZE ? 0 : CONST_SIZE - size;

        if (to_move > 0)
            std::memmove(&sample_buffer_complex_float[size], sample_buffer_complex_float, to_move * sizeof(complex_t));

        for (int i = 0; i < to_copy; i++)
            sample_buffer_complex_float[i] = complex_t(buffer[i], rng.gasdev());
    }

    void ConstellationViewer::pushSofttAndGaussian(int8_t *buffer, float scale, int size)
    {
        int to_copy = std::min<int>(CONST_SIZE, size);
        int to_move = size >= CONST_SIZE ? 0 : CONST_SIZE - size;

        if (to_move > 0)
            std::memmove(&sample_buffer_complex_float[size], sample_buffer_complex_float, to_move * sizeof(complex_t));

        // Optional two-point AGC: estimate the positive and negative cluster
        // means and map them near the far left and far right edges.
        if (d_agc_enabled)
        {
            float pos_sum = 0.0f, neg_sum = 0.0f;
            int pos_n = 0, neg_n = 0;
            for (int i = 0; i < to_copy; i++)
            {
                float v = buffer[i] / scale;
                if (v > 0.0f)
                {
                    pos_sum += v;
                    pos_n++;
                }
                else if (v < 0.0f)
                {
                    neg_sum += v;
                    neg_n++;
                }
            }
            if (pos_n > 0 && neg_n > 0)
            {
                float pos = pos_sum / pos_n;
                float neg = neg_sum / neg_n;
                float diff = pos - neg;
                if (diff > 1e-4f)
                {
                    float center = 0.5f * (pos + neg);
                    float gain = 0.90f / (0.5f * diff);
                    if (!d_agc_ready)
                    {
                        d_agc_center = center;
                        d_agc_gain = gain;
                        d_agc_ready = true;
                    }
                    else
                    {
                        d_agc_center += 0.15f * (center - d_agc_center);
                        d_agc_gain += 0.15f * (gain - d_agc_gain);
                    }
                    if (d_agc_gain < 0.1f)
                        d_agc_gain = 0.1f;
                    else if (d_agc_gain > 10.0f)
                        d_agc_gain = 10.0f;
                }
            }
        }

        for (int i = 0; i < to_copy; i++)
        {
            float v = buffer[i] / scale;
            if (d_agc_enabled)
            {
                v = (v - d_agc_center) * d_agc_gain;
                if (v > 1.0f)
                    v = 1.0f;
                else if (v < -1.0f)
                    v = -1.0f;
            }
            sample_buffer_complex_float[i] = complex_t(v, rng.gasdev());
        }
    }

    void ConstellationViewer::draw()
    {
        ImDrawList *draw_list = ImGui::GetWindowDrawList();
        ImVec2 rect_min = ImGui::GetCursorScreenPos();
        ImVec2 rect_max = { rect_min.x + d_constellation_size * ui_scale, rect_min.y + d_constellation_size * ui_scale };
        draw_list->AddRectFilled(rect_min, rect_max, style::theme.widget_bg);
        draw_list->PushClipRect(rect_min, rect_max);

        for (int i = 0; i < CONST_SIZE; i++)
        {
            float px = ImGui::GetCursorScreenPos().x + ((d_constellation_size / 2) * ui_scale + sample_buffer_complex_float[i].real * (d_constellation_size / 2) * d_hscale * ui_scale);
            float py = ImGui::GetCursorScreenPos().y + ((d_constellation_size / 2) * ui_scale + sample_buffer_complex_float[i].imag * (d_constellation_size / 2) * d_vscale * ui_scale);
            if (px < rect_min.x)
                px = rect_min.x;
            else if (px > rect_max.x - 1)
                px = rect_max.x - 1;
            if (py < rect_min.y)
                py = rect_min.y;
            else if (py > rect_max.y - 1)
                py = rect_max.y - 1;
            draw_list->AddCircleFilled(ImVec2(px, py),
                                       2 * ui_scale * (d_constellation_size / 200.0f),
                                       style::theme.constellation);
        }

        draw_list->PopClipRect();
        ImGui::Dummy(ImVec2(d_constellation_size * ui_scale + 3, d_constellation_size * ui_scale + 3));
    }
}