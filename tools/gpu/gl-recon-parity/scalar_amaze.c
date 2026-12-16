// Test-only scalar reference, as in the ORACLE_SCALAR_DEMOSAIC mode.
// Keep it in its own C translation unit to avoid leaking SIMD settings to Qt.
#undef __SSE2__
#include "../../../src/debayer/amaze_demosaic.c"

int scalarAmaze(const uint16_t *input, int w, int h, int black, const double *gains, uint16_t *rgb)
{
    // The probe owns the three small deterministic fixtures.
    if (w < 33 || h < 33 || w > 2048 || h > 2048) return 0;
    const size_t samples = (size_t)w * h;
    float **rows = calloc(4 * (size_t)h, sizeof(*rows));
    float *planes = calloc(4 * samples, sizeof(*planes));
    if (!rows || !planes)
    {
        free(rows);
        free(planes);
        return 0;
    }
    for (int y = 0; y < 4 * h; ++y) rows[y] = planes + (size_t)y * w;
    amazeinfo_t frame = {0};
    frame.rawData = rows;
    frame.red = rows + h;
    frame.green = rows + 2 * h;
    frame.blue = rows + 3 * h;
    frame.winw = w;
    frame.winh = h;
    frame.blacklevel = black;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            rows[y][x] = (float)((input[y * w + x] - black) * gains[(x & 1) + (y & 1)]);
    const int ok = demosaic(&frame);
    if (ok)
    {
        for (size_t i = 0; i < samples; ++i)
            for (int c = 0; c < 3; ++c)
            {
                const float v = planes[(c + 1) * samples + i];
                const int level = !(v > 0) ? 0 : v >= 65535 ? 65535 : (int)v;
                const double value = level / gains[c] + black;
                rgb[3 * i + c] = (uint16_t)(value > 65535 ? 65535 : value);
            }
    }
    free(planes);
    free(rows);
    return ok;
}
