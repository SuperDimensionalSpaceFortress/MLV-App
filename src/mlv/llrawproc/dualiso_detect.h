#ifndef DUALISO_DETECT_H
#define DUALISO_DETECT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Fast, allocation-free detector for Magic Lantern Dual-ISO period-4 row interlacing.
 *
 * In Dual-ISO RAW footage, two adjacent rows share one ISO gain and the next two
 * share another (either [D,B,B,D] or [B,B,D,D] depending on crop/sensor phase).
 * Comparing row y against y+2 and y+1 against y+3 compares SAME Bayer color filters
 * at OPPOSITE ISO exposures.
 *
 * Returns 1 when strong, spatially consistent period-4 interlacing is present:
 *   - at least 16 valid 4-row tiles sampled in the central region,
 *   - above-black bright signal clears the noise floor (ignores lens-cap noise),
 *   - global bright/dark ratio >= 1.50,
 *   - >= 78% of sampled 4-row tiles agree on the exact same alternation polarity.
 * Returns 0 otherwise (normal scenes, gradients, random noise, NULL/tiny buffers).
 */
static inline int llrpDetectPeriod4DualIsoInterlacing(
    const uint16_t *raw,
    int width,
    int height,
    int raw_black,
    int raw_white,
    double *out_ratio,
    double *out_consistency)
{
    if (out_ratio) *out_ratio = 1.0;
    if (out_consistency) *out_consistency = 0.0;
    if (!raw || width < 32 || height < 32) return 0;

    int range = raw_white - raw_black;
    if (range < 256) range = 256;
    double noise_floor = (double)(range / 64);
    if (noise_floor < 24.0) noise_floor = 24.0;

    /* Central 60% avoids optical black borders and edge vignetting. */
    int x0 = (width * 2) / 10;
    int x1 = (width * 8) / 10;
    int y0 = ((height * 2) / 10) & ~3;
    int y1 = ((height * 8) / 10) & ~3;
    if (x1 - x0 < 16 || y1 - y0 < 64) return 0;

    int x_step = (x1 - x0) / 128;
    if (x_step < 1) x_step = 1;
    int tile_count = (y1 - y0) / 4;
    int y_step = (tile_count > 128) ? (tile_count / 128) * 4 : 4;
    if (y_step < 4) y_step = 4;

    double sum_d0_b2 = 0.0, sum_d2_b0 = 0.0; /* row y vs y+2 */
    double sum_even_diff = 0.0, sum_odd_diff = 0.0;
    double total_pair_a = 0.0, total_pair_b = 0.0; /* (r0+r3) vs (r1+r2) for [D,B,B,D] */
    double total_pair_c = 0.0, total_pair_d = 0.0; /* (r0+r1) vs (r2+r3) for [D,D,B,B] */
    int valid_tiles = 0;
    int votes_ab_pos = 0, votes_ab_neg = 0;
    int votes_cd_pos = 0, votes_cd_neg = 0;

    for (int y = y0; y + 3 < y1; y += y_step)
    {
        const uint16_t *r0 = raw + (size_t)y * (size_t)width;
        const uint16_t *r1 = raw + (size_t)(y + 1) * (size_t)width;
        const uint16_t *r2 = raw + (size_t)(y + 2) * (size_t)width;
        const uint16_t *r3 = raw + (size_t)(y + 3) * (size_t)width;

        double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
        int n = 0;
        for (int x = x0; x < x1; x += x_step)
        {
            double v0 = (double)r0[x] - (double)raw_black;
            double v1 = (double)r1[x] - (double)raw_black;
            double v2 = (double)r2[x] - (double)raw_black;
            double v3 = (double)r3[x] - (double)raw_black;
            if (v0 < 0.0) v0 = 0.0;
            if (v1 < 0.0) v1 = 0.0;
            if (v2 < 0.0) v2 = 0.0;
            if (v3 < 0.0) v3 = 0.0;
            s0 += v0;
            s1 += v1;
            s2 += v2;
            s3 += v3;
            n++;
        }
        if (n < 8) continue;
        s0 /= (double)n;
        s1 /= (double)n;
        s2 /= (double)n;
        s3 /= (double)n;

        double max_r = s0;
        if (s1 > max_r) max_r = s1;
        if (s2 > max_r) max_r = s2;
        if (s3 > max_r) max_r = s3;
        if (max_r < noise_floor) continue;

        double a = 0.5 * (s0 + s3);
        double b = 0.5 * (s1 + s2);
        double c = 0.5 * (s0 + s1);
        double d = 0.5 * (s2 + s3);

        total_pair_a += a;
        total_pair_b += b;
        total_pair_c += c;
        total_pair_d += d;

        sum_even_diff += (s2 - s0);
        sum_odd_diff  += (s3 - s1);
        if (s2 > s0) sum_d0_b2 += 1.0; else if (s0 > s2) sum_d2_b0 += 1.0;

        if (b > a * 1.15) votes_ab_pos++;
        else if (a > b * 1.15) votes_ab_neg++;

        if (d > c * 1.15) votes_cd_pos++;
        else if (c > d * 1.15) votes_cd_neg++;

        valid_tiles++;
    }

    (void)sum_d0_b2;
    (void)sum_d2_b0;
    (void)sum_even_diff;
    (void)sum_odd_diff;

    if (valid_tiles < 16) return 0;

    /* Evaluate [D,B,B,D]/[B,D,D,B] polarity */
    double ratio_ab = (total_pair_b >= total_pair_a)
        ? (total_pair_b / (total_pair_a > 1.0 ? total_pair_a : 1.0))
        : (total_pair_a / (total_pair_b > 1.0 ? total_pair_b : 1.0));
    int best_ab_votes = (votes_ab_pos >= votes_ab_neg) ? votes_ab_pos : votes_ab_neg;
    double cons_ab = (double)best_ab_votes / (double)valid_tiles;

    /* Evaluate [D,D,B,B]/[B,B,D,D] polarity */
    double ratio_cd = (total_pair_d >= total_pair_c)
        ? (total_pair_d / (total_pair_c > 1.0 ? total_pair_c : 1.0))
        : (total_pair_c / (total_pair_d > 1.0 ? total_pair_d : 1.0));
    int best_cd_votes = (votes_cd_pos >= votes_cd_neg) ? votes_cd_pos : votes_cd_neg;
    double cons_cd = (double)best_cd_votes / (double)valid_tiles;

    double best_ratio = (cons_ab >= cons_cd) ? ratio_ab : ratio_cd;
    double best_cons  = (cons_ab >= cons_cd) ? cons_ab  : cons_cd;

    if (out_ratio) *out_ratio = best_ratio;
    if (out_consistency) *out_consistency = best_cons;

    return (best_ratio >= 1.50 && best_cons >= 0.78) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif

#endif /* DUALISO_DETECT_H */
