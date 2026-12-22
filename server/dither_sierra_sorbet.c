#include <stdint.h>
#include <stdlib.h>

static inline float clamp_pixel(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 255.0f) return 255.0f;
    return v;
}

void dither_sierra_sorbet(
    const uint8_t* src_rgb,
    int width,
    int height,
    uint8_t* dst_indices
) {
    static const float palette[6][3] = {
        {255.0f, 255.0f, 255.0f}, // 0: White
        {0.0f, 0.0f, 0.0f},       // 1: Black
        {255.0f, 0.0f, 0.0f},     // 2: Red
        {255.0f, 255.0f, 0.0f},   // 3: Yellow
        {0.0f, 255.0f, 0.0f},     // 4: Green
        {0.0f, 0.0f, 255.0f}      // 5: Blue
    };

    float* buf = (float*)malloc(width * height * 3 * sizeof(float));
    if (!buf) return;

    for (int i = 0; i < width * height * 3; i++) {
        buf[i] = (float)src_rgb[i];
    }

    const float weight_r = 0.299f;
    const float weight_g = 0.587f;
    const float weight_b = 0.095f;

    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            int idx = (y * width + x) * 3;
            float r = buf[idx];
            float g = buf[idx + 1];
            float b = buf[idx + 2];

            float gray = r * 0.299f + g * 0.587f + b * 0.114f;
            int nearest_idx = 0;

            if (gray > 250.0f) {
                nearest_idx = 0;
            } else if (gray < 5.0f) {
                nearest_idx = 1;
            } else {
                float min_dist = 1e10f;
                for (int i = 0; i < 6; i++) {
                    float dr = (palette[i][0] - r) * weight_r;
                    float dg = (palette[i][1] - g) * weight_g;
                    float db = (palette[i][2] - b) * weight_b;
                    float dist = dr * dr + dg * dg + db * db;

                    if (i == 5 && gray > 200.0f) {
                        dist += 400.0f;
                    }

                    if (dist < min_dist) {
                        min_dist = dist;
                        nearest_idx = i;
                    }
                }
            }

            dst_indices[y * width + x] = (uint8_t)nearest_idx;

            float er = r - palette[nearest_idx][0];
            float eg = g - palette[nearest_idx][1];
            float eb = b - palette[nearest_idx][2];

            if (nearest_idx == 5) {
                er *= 0.7f;
                eg *= 0.7f;
                eb *= 0.7f;
            }

            // Current line
            if (x + 1 < width) {
                int n_idx = (y * width + (x + 1)) * 3;
                buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (4.5f / 32.0f));
                buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (4.5f / 32.0f));
                buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (4.5f / 32.0f));
            }
            if (x + 2 < width) {
                int n_idx = (y * width + (x + 2)) * 3;
                buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (2.8f / 32.0f));
                buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (2.8f / 32.0f));
                buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (2.8f / 32.0f));
            }

            // Next line (y + 1)
            if (y + 1 < height) {
                if (x - 2 >= 0) {
                    int n_idx = ((y + 1) * width + (x - 2)) * 3;
                    buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (1.8f / 32.0f));
                    buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (1.8f / 32.0f));
                    buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (1.8f / 32.0f));
                }
                if (x - 1 >= 0) {
                    int n_idx = ((y + 1) * width + (x - 1)) * 3;
                    buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (3.8f / 32.0f));
                    buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (3.8f / 32.0f));
                    buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (3.8f / 32.0f));
                }
                {
                    int n_idx = ((y + 1) * width + x) * 3;
                    buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (4.5f / 32.0f));
                    buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (4.5f / 32.0f));
                    buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (4.5f / 32.0f));
                }
                if (x + 1 < width) {
                    int n_idx = ((y + 1) * width + (x + 1)) * 3;
                    buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (3.8f / 32.0f));
                    buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (3.8f / 32.0f));
                    buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (3.8f / 32.0f));
                }
                if (x + 2 < width) {
                    int n_idx = ((y + 1) * width + (x + 2)) * 3;
                    buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (1.8f / 32.0f));
                    buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (1.8f / 32.0f));
                    buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (1.8f / 32.0f));
                }
            }

            // Next line (y + 2)
            if (y + 2 < height) {
                if (x - 1 >= 0) {
                    int n_idx = ((y + 2) * width + (x - 1)) * 3;
                    buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (1.8f / 32.0f));
                    buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (1.8f / 32.0f));
                    buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (1.8f / 32.0f));
                }
                {
                    int n_idx = ((y + 2) * width + x) * 3;
                    buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (2.8f / 32.0f));
                    buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (2.8f / 32.0f));
                    buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (2.8f / 32.0f));
                }
                if (x + 1 < width) {
                    int n_idx = ((y + 2) * width + (x + 1)) * 3;
                    buf[n_idx]     = clamp_pixel(buf[n_idx]     + er * (1.8f / 32.0f));
                    buf[n_idx + 1] = clamp_pixel(buf[n_idx + 1] + eg * (1.8f / 32.0f));
                    buf[n_idx + 2] = clamp_pixel(buf[n_idx + 2] + eb * (1.8f / 32.0f));
                }
            }
        }
    }
    free(buf);
}
