/*
 * Tone adjustment and error diffusion against measured panel colors.
 *
 * Ported to C from epdoptimize (https://github.com/paperlesspaper/epdoptimize),
 * Apache-2.0; see THIRD_PARTY_NOTICES.md. Changed from the original: only the
 * tone, range-fitting, RGB/Lab matching and Floyd-Steinberg/Stucki paths are
 * kept, for a fixed six-color palette, and the output is palette indices.
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define COLORS 6
#define MAX_EDGES 15 /* 6 choose 2 */
#define MAX_FACES 20 /* 6 choose 3 */
#define MAX_KERNEL_ROWS 3
#define LIGHTNESS_BINS 10001

typedef struct {
    uint8_t exposure[256];
    uint8_t tone[256];
    double saturation;
    double range_strength;
    double low_percentile; /* negative: use the full lightness scale */
    double high_percentile;
    int32_t lab_matching;
    int32_t kernel;
    int32_t diffuse;
} Settings;

typedef struct { double a[3], u[3], length; } Edge;
typedef struct { double a[3], u[3], v[3], normal[3], uu, uv, vv, inverse; } Face;
typedef struct {
    double colors[COLORS][3];
    Edge edges[MAX_EDGES];
    Face faces[MAX_FACES];
    int edge_count, face_count;
} Gamut;

typedef struct { int dx, dy; double factor; } Diffusion;

static const Diffusion FLOYD_STEINBERG[] = {
    {1, 0, 7 / 16.0}, {-1, 1, 3 / 16.0}, {0, 1, 5 / 16.0}, {1, 1, 1 / 16.0},
};
static const Diffusion STUCKI[] = {
    {1, 0, 8 / 42.0},  {2, 0, 4 / 42.0},
    {-2, 1, 2 / 42.0}, {-1, 1, 4 / 42.0}, {0, 1, 8 / 42.0}, {1, 1, 4 / 42.0}, {2, 1, 2 / 42.0},
    {-2, 2, 1 / 42.0}, {-1, 2, 2 / 42.0}, {0, 2, 4 / 42.0}, {1, 2, 2 / 42.0}, {2, 2, 1 / 42.0},
};

static double clamp(double v, double low, double high) {
    return v < low ? low : v > high ? high : v;
}

static uint8_t to_byte(double v) { return (uint8_t)(clamp(v, 0, 255) + 0.5); }

static double max3(double a, double b, double c) { return fmax(a, fmax(b, c)); }
static double min3(double a, double b, double c) { return fmin(a, fmin(b, c)); }

static double saturation_of(const uint8_t *p) {
    double high = max3(p[0], p[1], p[2]);
    return high > 0 ? (high - min3(p[0], p[1], p[2])) / high : 0;
}

static double luma_of(const uint8_t *p) {
    return 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
}

/* ---- Lab ---- */

static double to_linear(double v) {
    v /= 255;
    return v > 0.04045 ? pow((v + 0.055) / 1.055, 2.4) : v / 12.92;
}

static double lab_pivot(double v) { return v > 0.008856 ? cbrt(v) : 7.787 * v + 16 / 116.0; }

static void linear_to_lab(double r, double g, double b, double lab[3]) {
    double x = lab_pivot((r * 0.4124564 + g * 0.3575761 + b * 0.1804375) / 0.95047);
    double y = lab_pivot(r * 0.2126729 + g * 0.7151522 + b * 0.072175);
    double z = lab_pivot((r * 0.0193339 + g * 0.119192 + b * 0.9503041) / 1.08883);
    lab[0] = 116 * y - 16;
    lab[1] = 500 * (x - y);
    lab[2] = 200 * (y - z);
}

static void rgb_to_lab(const double rgb[3], double lab[3]) {
    linear_to_lab(to_linear(rgb[0]), to_linear(rgb[1]), to_linear(rgb[2]), lab);
}

static double lab_unpivot(double v) {
    return v > 0.206897 ? v * v * v : (v - 16 / 116.0) / 7.787;
}

static uint8_t from_linear(double v) {
    return to_byte(255 * (v > 0.0031308 ? 1.055 * pow(v, 1 / 2.4) - 0.055 : 12.92 * v));
}

static void lab_to_rgb(double l, double a, double b, uint8_t out[3]) {
    double fy = (l + 16) / 116;
    double x = lab_unpivot(a / 500 + fy) * 0.95047;
    double y = lab_unpivot(fy);
    double z = lab_unpivot(fy - b / 200) * 1.08883;
    out[0] = from_linear(x * 3.2404542 - y * 1.5371385 - z * 0.4985314);
    out[1] = from_linear(-x * 0.969266 + y * 1.8760108 + z * 0.041556);
    out[2] = from_linear(x * 0.0556434 - y * 0.2040259 + z * 1.0572252);
}

/* ---- Tone ---- */

static void apply_tone(uint8_t *p, const Settings *s) {
    for (int c = 0; c < 3; c++) p[c] = s->exposure[p[c]];
    double high = max3(p[0], p[1], p[2]), low = min3(p[0], p[1], p[2]);
    if (s->saturation != 1 && high > low) {
        /* Scale HSL saturation, limited to 1: hue and lightness are unchanged,
         * so every channel moves proportionally away from the lightness. */
        double lightness = (high + low) / 2;
        double span = lightness > 127.5 ? 510 - high - low : high + low;
        double scale = fmin(s->saturation, span / (high - low));
        for (int c = 0; c < 3; c++) p[c] = to_byte(lightness + (p[c] - lightness) * scale);
    }
    for (int c = 0; c < 3; c++) p[c] = s->tone[p[c]];
}

/* Brightening must not wash a colorful pixel out to gray. */
static int keeps_chroma(const uint8_t *source, const uint8_t *result) {
    double saturation = saturation_of(source);
    return saturation < 0.16 || saturation_of(result) >= fmax(0.12, saturation * 0.72) ||
           luma_of(result) <= luma_of(source) + 4;
}

static int fit_range(uint8_t *rgb, size_t pixels, const Settings *s, double black, double white) {
    double linear[256];
    for (int i = 0; i < 256; i++) linear[i] = to_linear(i);

    double low = 0, high = 100;
    if (s->low_percentile >= 0) {
        size_t *bins = calloc(LIGHTNESS_BINS, sizeof *bins);
        if (!bins) return -1;
        for (size_t i = 0; i < pixels; i++) {
            const uint8_t *p = rgb + i * 3;
            double lab[3];
            linear_to_lab(linear[p[0]], linear[p[1]], linear[p[2]], lab);
            bins[(int)(clamp(lab[0], 0, 100) * 100 + 0.5)]++;
        }
        size_t low_rank = (size_t)((pixels - 1) * s->low_percentile + 0.5);
        size_t high_rank = (size_t)((pixels - 1) * s->high_percentile + 0.5);
        size_t seen = 0;
        int found_low = 0;
        for (int i = 0; i < LIGHTNESS_BINS; i++) {
            seen += bins[i];
            if (!found_low && seen > low_rank) { low = i / 100.0; found_low = 1; }
            if (seen > high_rank) { high = i / 100.0; break; }
        }
        free(bins);
    }
    if (high - low <= 0.0001) return 0;

    for (size_t i = 0; i < pixels; i++) {
        uint8_t *p = rgb + i * 3;
        double lab[3];
        linear_to_lab(linear[p[0]], linear[p[1]], linear[p[2]], lab);
        double target = black + clamp((lab[0] - low) / (high - low), 0, 1) * (white - black);
        double t = clamp((saturation_of(p) - 0.18) / 0.5, 0, 1);
        double amount = s->range_strength * (1 - t * t * (3 - 2 * t) * 0.85);
        double shift = target - lab[0];

        uint8_t result[3];
        lab_to_rgb(lab[0] + shift * amount, lab[1], lab[2], result);
        if (shift > 0 && !keeps_chroma(p, result)) {
            double from = 0, to = amount;
            memcpy(result, p, 3);
            for (int step = 0; step < 5; step++) {
                double middle = (from + to) / 2;
                uint8_t candidate[3];
                lab_to_rgb(lab[0] + shift * middle, lab[1], lab[2], candidate);
                if (keeps_chroma(p, candidate)) {
                    from = middle;
                    memcpy(result, candidate, 3);
                } else {
                    to = middle;
                }
            }
        }
        memcpy(p, result, 3);
    }
    return 0;
}

/* ---- Gamut: the convex hull of the inks is every color dithering can reach ---- */

static double dot(const double a[3], const double b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void subtract(const double a[3], const double b[3], double out[3]) {
    for (int c = 0; c < 3; c++) out[c] = a[c] - b[c];
}

static void build_gamut(const uint8_t *palette, Gamut *g) {
    g->edge_count = g->face_count = 0;
    for (int i = 0; i < COLORS * 3; i++) g->colors[i / 3][i % 3] = palette[i];

    for (int i = 0; i < COLORS; i++) {
        for (int j = i + 1; j < COLORS; j++) {
            Edge *e = &g->edges[g->edge_count++];
            memcpy(e->a, g->colors[i], sizeof e->a);
            subtract(g->colors[j], e->a, e->u);
            e->length = dot(e->u, e->u);
            for (int k = j + 1; k < COLORS; k++) {
                Face f;
                memcpy(f.a, e->a, sizeof f.a);
                memcpy(f.u, e->u, sizeof f.u);
                subtract(g->colors[k], f.a, f.v);
                f.normal[0] = f.u[1] * f.v[2] - f.u[2] * f.v[1];
                f.normal[1] = f.u[2] * f.v[0] - f.u[0] * f.v[2];
                f.normal[2] = f.u[0] * f.v[1] - f.u[1] * f.v[0];
                int above = 0, below = 0;
                for (int n = 0; n < COLORS; n++) {
                    double offset[3];
                    subtract(g->colors[n], f.a, offset);
                    double side = dot(f.normal, offset);
                    above |= side > 1e-6;
                    below |= side < -1e-6;
                }
                if (above == below) continue; /* interior or degenerate triangle */
                if (above) for (int c = 0; c < 3; c++) f.normal[c] = -f.normal[c];
                f.uu = dot(f.u, f.u);
                f.uv = dot(f.u, f.v);
                f.vv = dot(f.v, f.v);
                f.inverse = 1 / (f.uu * f.vv - f.uv * f.uv);
                g->faces[g->face_count++] = f;
            }
        }
    }
}

static void consider(const double source[3], const double candidate[3], double *best, double out[3]) {
    double offset[3];
    subtract(source, candidate, offset);
    double distance = dot(offset, offset);
    if (distance < *best) {
        *best = distance;
        memcpy(out, candidate, 3 * sizeof *out);
    }
}

static void project(const Gamut *g, const double p[3], double out[3]) {
    double d[3], candidate[3], best = INFINITY;
    int inside = 1;
    for (int i = 0; i < g->face_count && inside; i++) {
        subtract(p, g->faces[i].a, d);
        inside = dot(g->faces[i].normal, d) <= 1e-6;
    }
    memcpy(out, p, 3 * sizeof *out);
    if (inside) return;
    for (int i = 0; i < g->edge_count; i++) {
        const Edge *e = &g->edges[i];
        subtract(p, e->a, d);
        double t = clamp(dot(d, e->u) / e->length, 0, 1);
        for (int c = 0; c < 3; c++) candidate[c] = e->a[c] + t * e->u[c];
        consider(p, candidate, &best, out);
    }
    for (int i = 0; i < g->face_count; i++) {
        const Face *f = &g->faces[i];
        subtract(p, f->a, d);
        double du = dot(d, f->u), dv = dot(d, f->v);
        double beta = (du * f->vv - dv * f->uv) * f->inverse;
        double gamma = (dv * f->uu - du * f->uv) * f->inverse;
        if (beta < 0 || gamma < 0 || beta + gamma > 1) continue;
        for (int c = 0; c < 3; c++) candidate[c] = f->a[c] + beta * f->u[c] + gamma * f->v[c];
        consider(p, candidate, &best, out);
    }
}

/* ---- Dithering ---- */

static int nearest(const double color[3], double palette[COLORS][3]) {
    int index = 0;
    double best = INFINITY;
    for (int i = 0; i < COLORS; i++) {
        double offset[3];
        subtract(color, palette[i], offset);
        double distance = dot(offset, offset);
        if (distance < best) { best = distance; index = i; }
    }
    return index;
}

/*
 * palette: six RGB triples as the panel really shows them, in wire-index order
 * with white first and black second. Returns 0 on success, -1 if out of memory.
 */
int dither_calibrated(const uint8_t *src_rgb, int width, int height, const uint8_t *palette,
                      const Settings *s, uint8_t *dst_indices) {
    size_t pixels = (size_t)width * height, row = (size_t)width * 3;
    uint8_t *rgb = malloc(pixels * 3);
    double *errors = calloc(row * MAX_KERNEL_ROWS, sizeof *errors);
    int status = rgb && errors ? 0 : -1;

    Gamut gamut;
    double match[COLORS][3];
    build_gamut(palette, &gamut);
    for (int i = 0; i < COLORS; i++) {
        if (s->lab_matching) rgb_to_lab(gamut.colors[i], match[i]);
        else memcpy(match[i], gamut.colors[i], sizeof match[i]);
    }

    if (status == 0) {
        memcpy(rgb, src_rgb, pixels * 3);
        for (size_t i = 0; i < pixels; i++) apply_tone(rgb + i * 3, s);
        if (s->range_strength > 0) {
            double white[3], black[3];
            rgb_to_lab(gamut.colors[0], white);
            rgb_to_lab(gamut.colors[1], black);
            status = fit_range(rgb, pixels, s, black[0], white[0]);
        }
    }

    const Diffusion *kernel = s->kernel ? STUCKI : FLOYD_STEINBERG;
    int kernel_size = s->kernel ? sizeof STUCKI / sizeof *STUCKI
                                : sizeof FLOYD_STEINBERG / sizeof *FLOYD_STEINBERG;

    for (int y = 0; status == 0 && y < height; y++) {
        double *current = errors + (y % MAX_KERNEL_ROWS) * row;
        int step = y % 2 ? -1 : 1; /* serpentine scan avoids directional worms */
        for (int n = 0, x = step > 0 ? 0 : width - 1; n < width; n++, x += step) {
            size_t pixel = (size_t)y * width + x;
            double color[3] = {rgb[pixel * 3], rgb[pixel * 3 + 1], rgb[pixel * 3 + 2]};
            if (s->diffuse) {
                double reachable[3];
                project(&gamut, color, reachable);
                for (int c = 0; c < 3; c++) color[c] = reachable[c] + current[x * 3 + c];
            }
            double key[3];
            if (s->lab_matching) rgb_to_lab(color, key);
            else memcpy(key, color, sizeof key);
            int index = nearest(key, match);
            dst_indices[pixel] = (uint8_t)index;
            if (!s->diffuse) continue;

            double error[3];
            subtract(color, gamut.colors[index], error);
            double scale = 255 / fmax(255, max3(fabs(error[0]), fabs(error[1]), fabs(error[2])));
            for (int i = 0; i < kernel_size; i++) {
                int nx = x + step * kernel[i].dx, ny = y + kernel[i].dy;
                if (nx < 0 || nx >= width || ny >= height) continue;
                double *target = errors + (ny % MAX_KERNEL_ROWS) * row + (size_t)nx * 3;
                for (int c = 0; c < 3; c++) target[c] += error[c] * scale * kernel[i].factor;
            }
        }
        memset(current, 0, row * sizeof *current);
    }

    free(rgb);
    free(errors);
    return status;
}
