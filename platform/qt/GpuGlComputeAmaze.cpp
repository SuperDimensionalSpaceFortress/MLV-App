/*!
 * \file GpuGlComputeAmaze.cpp
 * \brief OpenGL 4.3+ Compute Shader AMaZE debayering pipeline.
 */
#include "GpuGlComputeAmaze.h"
#include "GpuDebayer.h"

#include <string>

#ifndef GL_TEXTURE_SPARSE_ARB
#define GL_TEXTURE_SPARSE_ARB 0x91A6
#endif
#ifndef GL_READ_ONLY
#define GL_READ_ONLY 0x88B8
#endif
#ifndef GL_WRITE_ONLY
#define GL_WRITE_ONLY 0x88B9
#endif
#ifndef GL_RGBA16
#define GL_RGBA16 0x805B
#endif
#ifndef GL_R16
#define GL_R16 0x822A
#endif
#ifndef GL_TEXTURE_BINDING_2D
#define GL_TEXTURE_BINDING_2D 0x8069
#endif
#ifndef GL_TEXTURE_WIDTH
#define GL_TEXTURE_WIDTH 0x1000
#endif
#ifndef GL_TEXTURE_HEIGHT
#define GL_TEXTURE_HEIGHT 0x1001
#endif
#ifndef GL_TEXTURE_INTERNAL_FORMAT
#define GL_TEXTURE_INTERNAL_FORMAT 0x1003
#endif
#ifndef GL_TEXTURE_MIN_FILTER
#define GL_TEXTURE_MIN_FILTER 0x2801
#endif
#ifndef GL_TEXTURE_MAX_LEVEL
#define GL_TEXTURE_MAX_LEVEL 0x813D
#endif
#ifndef GL_TEXTURE_BASE_LEVEL
#define GL_TEXTURE_BASE_LEVEL 0x813C
#endif
#ifndef GL_TEXTURE_BORDER
#define GL_TEXTURE_BORDER 0x1005
#endif

namespace
{

constexpr int kFloatWs0Count = GpuGlComputeAmaze::kFloatPlaneSamples;
constexpr int kFloatWs1Count = 13 * GpuGlComputeAmaze::kTileSamples;
constexpr int kUintWsCount = 9 * GpuGlComputeAmaze::kHalfTileSamples;

/* r2 A32: the shared header is a plain raw string, never a macro. GCC 8 (the Qt 5.15.2 +
 * MinGW 8.1 release toolchain) rejects a multi-line raw string inside a #define. Each kSrc*
 * below is a shader BODY only; shaderSpecs() builds header + body once. */
const char kGlslAmazeCommonHeader[] = R"GLSL(
#version 430
#define TILE_SIZE 512
#define TILE_HALF 256
#define TILE_SAMPLES 262144
#define HALF_TILE_SAMPLES 131072
#define KEPS 1.0e-5
#define K_ADAPTIVE_RATIO_THRESHOLD 0.75
#define K_CLIP_POINT 1.0
#define K_CLIP_POINT8 0.8
#define K_NYQUIST_THRESHOLD 0.5

#define OFF_CFA        0
#define OFF_RGBGREEN   262144
#define OFF_RED        524288
#define OFF_GREEN      786432
#define OFF_BLUE       1048576
#define OFF_DIRWTS0    1310720
#define OFF_DIRWTS1    1572864
#define OFF_DELHVSQSUM 1835008
#define OFF_VCD        2097152
#define OFF_HCD        2359296
#define OFF_VCDALT     2621440
#define OFF_HCDALT     2883584
#define OFF_DGINTV     3145728

#define OFF_DGINTH     0
#define OFF_CDDIFFSQ   262144
#define OFF_VAR_H0     524288
#define OFF_VAR_H1     786432
#define OFF_VAR_V0     1048576
#define OFF_VAR_V1     1310720
#define OFF_DELP       1572864
#define OFF_DELM       1703936
#define OFF_DGRBSQ1P   1835008
#define OFF_DGRBSQ1M   1966080
#define OFF_HVWT       2097152
#define OFF_DGRB0      2228224
#define OFF_DGRB1      2359296
#define OFF_DGRB2H     2490368
#define OFF_DGRB2V     2621440
#define OFF_RBM        2752512
#define OFF_RBP        2883584
#define OFF_PMWT       3014656
#define OFF_PMWTALT    3145728
#define OFF_RBINT      3276800

#define OFF_NYQUIST      0
#define OFF_VAR_H_MAP    131072
#define OFF_VAR_V_MAP    393216
#define OFF_VAR_H_CHOICE 655360
#define OFF_VAR_V_CHOICE 917504

#define FLOAT_WS0_STRIDE 3407872
#define FLOAT_WS1_STRIDE 3407872
#define UINT_WS_STRIDE   1179648

layout(std430, binding = 0) coherent buffer WsFloat0 { float f0[]; };
layout(std430, binding = 1) coherent buffer WsFloat1 { float f1[]; };
layout(std430, binding = 2) coherent buffer WsUint   { uint  u0[]; };
layout(std430, binding = 4) readonly buffer AmazeTileGrid
{
    int uWidth;
    int uHeight;
    int uTilesX;
    int uTileStartIdx;
};

#define F0(idx) f0[int(gl_GlobalInvocationID.z) * FLOAT_WS0_STRIDE + (idx)]
#define F1(idx) f1[int(gl_GlobalInvocationID.z) * FLOAT_WS1_STRIDE + (idx)]
#define U0(idx) u0[int(gl_GlobalInvocationID.z) * UINT_WS_STRIDE + (idx)]

void getTileBounds(out int top, out int left, out int rr1, out int cc1)
{
    int globalTile = int(gl_GlobalInvocationID.z) + uTileStartIdx;
    int tileY = globalTile / uTilesX;
    int tileX = globalTile - tileY * uTilesX;
    top = -16 + tileY * 480;
    left = -16 + tileX * 480;
    int bottom = min(top + TILE_SIZE, uHeight + 16);
    int right = min(left + TILE_SIZE, uWidth + 16);
    rr1 = bottom - top;
    cc1 = right - left;
}

void getTileDims(out int rr1, out int cc1)
{
    int top, left;
    getTileBounds(top, left, rr1, cc1);
}

int reflect_index(int value, int limit)
{
    if (value < 0) return -value;
    if (value >= limit) return 2 * limit - value - 2;
    return value;
}

// Match the four corner fills in src/debayer/amaze_demosaic.c. At a
// doubled border the CPU indexes top and left from 32 minus the tile
// coordinate. A single reflected edge uses 16 minus that coordinate.
void sourcePixel(int y, int x, out int row, out int col)
{
    row = reflect_index(y, uHeight);
    col = reflect_index(x, uWidth);
    if (y < 0 && (x < 0 || x >= uWidth)) row += 16;
    if (x < 0 && (y < 0 || y >= uHeight)) col += 16;
}

int fc_rggb(int row, int col)
{
    int row2 = row & 1;
    int col2 = col & 1;
    if (row2 == 0 && col2 == 0) return 0;
    if (row2 == 1 && col2 == 1) return 2;
    return 1;
}

float sqr_f(float value) { return value * value; }

float coerce_f(float x, float lo, float hi)
{
    return max(min(x, hi), lo);
}

float ulim_f(float a, float b, float c)
{
    return (b < c) ? coerce_f(a, b, c) : coerce_f(a, c, b);
}

float xdiv2f_probe(float value)
{
    uint u = floatBitsToUint(value);
    if ((u & 0x7fffffffu) != 0u) u -= (1u << 23);
    return uintBitsToFloat(u);
}

float xmul2f_probe(float value)
{
    uint u = floatBitsToUint(value);
    if ((u & 0x7fffffffu) != 0u) u += (1u << 23);
    return uintBitsToFloat(u);
}

float xdivf_probe(float value, int exponentDelta)
{
    uint u = floatBitsToUint(value);
    if ((u & 0x7fffffffu) != 0u) u -= (uint(exponentDelta) << 23);
    return uintBitsToFloat(u);
}

float double_twice_div_probe(float value, float denominator)
{
    return float((double(value) * 2.0) / double(denominator));
}

float gauss_odd(int index)
{
    if (index == 0) return 0.14659727707323927;
    if (index == 1) return 0.103592713382435;
    if (index == 2) return 0.0732036125103057;
    return 0.0365543548389495;
}

float gauss_grad(int index)
{
    if (index == 0) return 0.07384411893421103;
    if (index == 1) return 0.06207511968171489;
    if (index == 2) return 0.0521818194747806;
    if (index == 3) return 0.03687419286733595;
    if (index == 4) return 0.03099732204057846;
    return 0.018413194161458882;
}

float gquinc(int index)
{
    if (index == 0) return 0.169917;
    if (index == 1) return 0.108947;
    if (index == 2) return 0.069855;
    return 0.0287182;
}

float gauss_seven(int index)
{
    return (index == 0) ? 0.13719494435797422 : 0.05640252782101291;
}
)GLSL";

const char *kSrcClearTile = R"GLSL(
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i < uint(13 * TILE_SAMPLES))
    {
        F0(int(i)) = 0.0;
        F1(int(i)) = 0.0;
    }
    if (i < uint(9 * HALF_TILE_SAMPLES))
    {
        U0(int(i)) = 0u;
    }
}
)GLSL";

const char *kSrcClearNyquistScratch = R"GLSL(
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i < uint(HALF_TILE_SAMPLES))
    {
        U0(OFF_NYQUIST + int(i)) = 0u;
        F1(OFF_DGRB0 + int(i)) = 0.0;
        F1(OFF_DGRB1 + int(i)) = 0.0;
        F1(OFF_DGRB2H + int(i)) = 0.0;
        F1(OFF_DGRB2V + int(i)) = 0.0;
        F1(OFF_RBM + int(i)) = 0.0;
        F1(OFF_RBP + int(i)) = 0.0;
        F1(OFF_PMWT + int(i)) = 0.0;
        F1(OFF_PMWTALT + int(i)) = 0.0;
        F1(OFF_RBINT + int(i)) = 0.0;
    }
}
)GLSL";

const char *kSrcTileLoadFloat = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 3) readonly buffer InputFloat { float inRaw[]; };
void main()
{
    int uTop, uLeft, uRr1, uCc1;
    getTileBounds(uTop, uLeft, uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr >= uRr1 || cc >= uCc1) return;

    int row, col;
    sourcePixel(uTop + rr, uLeft + cc, row, col);
    int idx = rr * TILE_SIZE + cc;
    float normalized = inRaw[row * uWidth + col] / 65535.0;
    F0(OFF_CFA + idx) = normalized;
    F0(OFF_RGBGREEN + idx) = (fc_rggb(rr, cc) == 1) ? normalized : 0.0;
}
)GLSL";

const char *kSrcTileLoadBayer16SsboPostWb = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 3) readonly buffer InputBayer16 { uint inBayer16[]; };
uniform int uBlackLevel;
uniform uvec2 uWbR; // the double's bits (low word first), unpacked with packDouble2x32
uniform uvec2 uWbG;
uniform uvec2 uWbB;
void main()
{
    int uTop, uLeft, uRr1, uCc1;
    getTileBounds(uTop, uLeft, uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr >= uRr1 || cc >= uCc1) return;

    int row, col;
    sourcePixel(uTop + rr, uLeft + cc, row, col);
    int channel = fc_rggb(row, col);
    double wb = (channel == 0) ? packDouble2x32(uWbR) : ((channel == 2) ? packDouble2x32(uWbB) : packDouble2x32(uWbG));
    int srcIdx = row * uWidth + col;
    uint packedPair = inBayer16[uint(srcIdx) >> 1u];
    uint rawU16 = (packedPair >> ((uint(srcIdx) & 1u) * 16u)) & 0xffffu;
    float normalized = float((double(rawU16) - double(uBlackLevel)) * wb) / 65535.0;
    int idx = rr * TILE_SIZE + cc;
    F0(OFF_CFA + idx) = normalized;
    F0(OFF_RGBGREEN + idx) = (fc_rggb(rr, cc) == 1) ? normalized : 0.0;
}
)GLSL";

const char *kSrcTileLoadBayer16ImagePostWb = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(binding = 1, r16) readonly uniform image2D uInR16;
uniform int uBlackLevel;
uniform uvec2 uWbR; // the double's bits (low word first), unpacked with packDouble2x32
uniform uvec2 uWbG;
uniform uvec2 uWbB;
void main()
{
    int uTop, uLeft, uRr1, uCc1;
    getTileBounds(uTop, uLeft, uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr >= uRr1 || cc >= uCc1) return;

    int row, col;
    sourcePixel(uTop + rr, uLeft + cc, row, col);
    int channel = fc_rggb(row, col);
    double wb = (channel == 0) ? packDouble2x32(uWbR) : ((channel == 2) ? packDouble2x32(uWbB) : packDouble2x32(uWbG));
    double rawVal = round(double(imageLoad(uInR16, ivec2(col, row)).r) * 65535.0);
    float normalized = float((rawVal - double(uBlackLevel)) * wb) / 65535.0;
    int idx = rr * TILE_SIZE + cc;
    F0(OFF_CFA + idx) = normalized;
    F0(OFF_RGBGREEN + idx) = (fc_rggb(rr, cc) == 1) ? normalized : 0.0;
}
)GLSL";

const char *kSrcGradients = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 2 || rr >= uRr1 - 2 || cc < 2 || cc >= uCc1 - 2) return;

    int v1 = TILE_SIZE;
    int v2 = 2 * TILE_SIZE;
    int idx = rr * TILE_SIZE + cc;
    float delh = abs(F0(OFF_CFA + idx + 1) - F0(OFF_CFA + idx - 1));
    float delv = abs(F0(OFF_CFA + idx + v1) - F0(OFF_CFA + idx - v1));
    F0(OFF_DIRWTS0 + idx) =
        KEPS + abs(F0(OFF_CFA + idx + v2) - F0(OFF_CFA + idx)) +
        abs(F0(OFF_CFA + idx) - F0(OFF_CFA + idx - v2)) + delv;
    F0(OFF_DIRWTS1 + idx) =
        KEPS + abs(F0(OFF_CFA + idx + 2) - F0(OFF_CFA + idx)) +
        abs(F0(OFF_CFA + idx) - F0(OFF_CFA + idx - 2)) + delh;
    F0(OFF_DELHVSQSUM + idx) = sqr_f(delh) + sqr_f(delv);
}
)GLSL";

const char *kSrcDiagonalPrecursors = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 6 || rr >= uRr1 - 6 || cc < 6 || cc >= uCc1 - 6) return;
    if (((cc - 6) & 1) != 0) return;

    int p1 = -TILE_SIZE + 1;
    int m1 = TILE_SIZE + 1;
    int idx = rr * TILE_SIZE + cc;
    int halfIdx = idx >> 1;
    if ((fc_rggb(rr, 2) & 1) == 0)
    {
        F1(OFF_DELP + halfIdx) = abs(F0(OFF_CFA + idx + p1) - F0(OFF_CFA + idx - p1));
        F1(OFF_DELM + halfIdx) = abs(F0(OFF_CFA + idx + m1) - F0(OFF_CFA + idx - m1));
        F1(OFF_DGRBSQ1P + halfIdx) =
            sqr_f(F0(OFF_CFA + idx + 1) - F0(OFF_CFA + idx + 1 - p1)) +
            sqr_f(F0(OFF_CFA + idx + 1) - F0(OFF_CFA + idx + 1 + p1));
        F1(OFF_DGRBSQ1M + halfIdx) =
            sqr_f(F0(OFF_CFA + idx + 1) - F0(OFF_CFA + idx + 1 - m1)) +
            sqr_f(F0(OFF_CFA + idx + 1) - F0(OFF_CFA + idx + 1 + m1));
    }
    else
    {
        F1(OFF_DGRBSQ1P + halfIdx) =
            sqr_f(F0(OFF_CFA + idx) - F0(OFF_CFA + idx - p1)) +
            sqr_f(F0(OFF_CFA + idx) - F0(OFF_CFA + idx + p1));
        F1(OFF_DGRBSQ1M + halfIdx) =
            sqr_f(F0(OFF_CFA + idx) - F0(OFF_CFA + idx - m1)) +
            sqr_f(F0(OFF_CFA + idx) - F0(OFF_CFA + idx + m1));
        F1(OFF_DELP + halfIdx) = abs(F0(OFF_CFA + idx + 1 + p1) - F0(OFF_CFA + idx + 1 - p1));
        F1(OFF_DELM + halfIdx) = abs(F0(OFF_CFA + idx + 1 + m1) - F0(OFF_CFA + idx + 1 - m1));
    }
}
)GLSL";

const char *kSrcGreenInterpolation = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 4 || rr >= uRr1 - 4 || cc < 4 || cc >= uCc1 - 4) return;

    int v1 = TILE_SIZE;
    int v2 = 2 * TILE_SIZE;
    int idx = rr * TILE_SIZE + cc;

    float cfaIdx = F0(OFF_CFA + idx);
    float cru = F0(OFF_CFA + idx - v1) * (F0(OFF_DIRWTS0 + idx - v2) + F0(OFF_DIRWTS0 + idx)) /
        (F0(OFF_DIRWTS0 + idx - v2) * (KEPS + cfaIdx) + F0(OFF_DIRWTS0 + idx) * (KEPS + F0(OFF_CFA + idx - v2)));
    float crd = F0(OFF_CFA + idx + v1) * (F0(OFF_DIRWTS0 + idx + v2) + F0(OFF_DIRWTS0 + idx)) /
        (F0(OFF_DIRWTS0 + idx + v2) * (KEPS + cfaIdx) + F0(OFF_DIRWTS0 + idx) * (KEPS + F0(OFF_CFA + idx + v2)));
    float crl = F0(OFF_CFA + idx - 1) * (F0(OFF_DIRWTS1 + idx - 2) + F0(OFF_DIRWTS1 + idx)) /
        (F0(OFF_DIRWTS1 + idx - 2) * (KEPS + cfaIdx) + F0(OFF_DIRWTS1 + idx) * (KEPS + F0(OFF_CFA + idx - 2)));
    float crr = F0(OFF_CFA + idx + 1) * (F0(OFF_DIRWTS1 + idx + 2) + F0(OFF_DIRWTS1 + idx)) /
        (F0(OFF_DIRWTS1 + idx + 2) * (KEPS + cfaIdx) + F0(OFF_DIRWTS1 + idx) * (KEPS + F0(OFF_CFA + idx + 2)));

    float guha = F0(OFF_CFA + idx - v1) + xdiv2f_probe(cfaIdx - F0(OFF_CFA + idx - v2));
    float gdha = F0(OFF_CFA + idx + v1) + xdiv2f_probe(cfaIdx - F0(OFF_CFA + idx + v2));
    float glha = F0(OFF_CFA + idx - 1) + xdiv2f_probe(cfaIdx - F0(OFF_CFA + idx - 2));
    float grha = F0(OFF_CFA + idx + 1) + xdiv2f_probe(cfaIdx - F0(OFF_CFA + idx + 2));

    float guar = (abs(1.0 - cru) < K_ADAPTIVE_RATIO_THRESHOLD) ? cfaIdx * cru : guha;
    float gdar = (abs(1.0 - crd) < K_ADAPTIVE_RATIO_THRESHOLD) ? cfaIdx * crd : gdha;
    float glar = (abs(1.0 - crl) < K_ADAPTIVE_RATIO_THRESHOLD) ? cfaIdx * crl : glha;
    float grar = (abs(1.0 - crr) < K_ADAPTIVE_RATIO_THRESHOLD) ? cfaIdx * crr : grha;

    float hwt = F0(OFF_DIRWTS1 + idx - 1) / (F0(OFF_DIRWTS1 + idx - 1) + F0(OFF_DIRWTS1 + idx + 1));
    float vwt = F0(OFF_DIRWTS0 + idx - v1) / (F0(OFF_DIRWTS0 + idx + v1) + F0(OFF_DIRWTS0 + idx - v1));
    float gintvha = vwt * gdha + (1.0 - vwt) * guha;
    float ginthha = hwt * grha + (1.0 - hwt) * glha;
    float vinterp = vwt * gdar + (1.0 - vwt) * guar;
    float hinterp = hwt * grar + (1.0 - hwt) * glar;

    if ((fc_rggb(rr, cc) & 1) != 0)
    {
        F0(OFF_VCD + idx) = cfaIdx - vinterp;
        F0(OFF_HCD + idx) = cfaIdx - hinterp;
        F0(OFF_VCDALT + idx) = cfaIdx - gintvha;
        F0(OFF_HCDALT + idx) = cfaIdx - ginthha;
    }
    else
    {
        F0(OFF_VCD + idx) = vinterp - cfaIdx;
        F0(OFF_HCD + idx) = hinterp - cfaIdx;
        F0(OFF_VCDALT + idx) = gintvha - cfaIdx;
        F0(OFF_HCDALT + idx) = ginthha - cfaIdx;
    }

    if (cfaIdx > K_CLIP_POINT8 || gintvha > K_CLIP_POINT8 || ginthha > K_CLIP_POINT8)
    {
        guar = guha;
        gdar = gdha;
        glar = glha;
        grar = grha;
        F0(OFF_VCD + idx) = F0(OFF_VCDALT + idx);
        F0(OFF_HCD + idx) = F0(OFF_HCDALT + idx);
    }

    F0(OFF_DGINTV + idx) = min(sqr_f(guha - gdha), sqr_f(guar - gdar));
    F1(OFF_DGINTH + idx) = min(sqr_f(glha - grha), sqr_f(glar - grar));
}
)GLSL";

const char *kSrcVarianceCandidateFinals = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

float finish_h(float h, int rr, int cc, int idx)
{
    float cfaIdx = F0(OFF_CFA + idx);
    float cfaL = F0(OFF_CFA + idx - 1);
    float cfaR = F0(OFF_CFA + idx + 1);
    if ((fc_rggb(rr, cc) & 1) != 0)
    {
        float ginth = -h + cfaIdx;
        if (h > 0.0)
        {
            float bounded = -ulim_f(ginth, cfaL, cfaR) + cfaIdx;
            if (3.0 * h > (ginth + cfaIdx))
                h = bounded;
            else
            {
                float hwt = 1.0 - 3.0 * h / (KEPS + ginth + cfaIdx);
                h = hwt * h + (1.0 - hwt) * bounded;
            }
        }
        if (ginth > K_CLIP_POINT)
            h = -ulim_f(ginth, cfaL, cfaR) + cfaIdx;
    }
    else
    {
        float ginth = h + cfaIdx;
        if (h < 0.0)
        {
            float bounded = ulim_f(ginth, cfaL, cfaR) - cfaIdx;
            if (3.0 * h < -(ginth + cfaIdx))
                h = bounded;
            else
            {
                float hwt = 1.0 + 3.0 * h / (KEPS + ginth + cfaIdx);
                h = hwt * h + (1.0 - hwt) * bounded;
            }
        }
        if (ginth > K_CLIP_POINT)
            h = ulim_f(ginth, cfaL, cfaR) - cfaIdx;
    }
    return h;
}

float finish_v(float v, int rr, int cc, int idx)
{
    int v1 = TILE_SIZE;
    float cfaIdx = F0(OFF_CFA + idx);
    float cfaU = F0(OFF_CFA + idx - v1);
    float cfaD = F0(OFF_CFA + idx + v1);
    if ((fc_rggb(rr, cc) & 1) != 0)
    {
        float gintv = -v + cfaIdx;
        if (v > 0.0)
        {
            float bounded = -ulim_f(gintv, cfaU, cfaD) + cfaIdx;
            if (3.0 * v > (gintv + cfaIdx))
                v = bounded;
            else
            {
                float vwt = 1.0 - 3.0 * v / (KEPS + gintv + cfaIdx);
                v = vwt * v + (1.0 - vwt) * bounded;
            }
        }
        if (gintv > K_CLIP_POINT)
            v = -ulim_f(gintv, cfaU, cfaD) + cfaIdx;
    }
    else
    {
        float gintv = v + cfaIdx;
        if (v < 0.0)
        {
            float bounded = ulim_f(gintv, cfaU, cfaD) - cfaIdx;
            if (3.0 * v < -(gintv + cfaIdx))
                v = bounded;
            else
            {
                float vwt = 1.0 + 3.0 * v / (KEPS + gintv + cfaIdx);
                v = vwt * v + (1.0 - vwt) * bounded;
            }
        }
        if (gintv > K_CLIP_POINT)
            v = ulim_f(gintv, cfaU, cfaD) - cfaIdx;
    }
    return v;
}

void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 4 || rr >= uRr1 - 4 || cc < 4 || cc >= uCc1 - 4) return;
    int idx = rr * TILE_SIZE + cc;
    F1(OFF_VAR_H0 + idx) = finish_h(F0(OFF_HCD + idx), rr, cc, idx);
    F1(OFF_VAR_H1 + idx) = finish_h(F0(OFF_HCDALT + idx), rr, cc, idx);
    F1(OFF_VAR_V0 + idx) = finish_v(F0(OFF_VCD + idx), rr, cc, idx);
    F1(OFF_VAR_V1 + idx) = finish_v(F0(OFF_VCDALT + idx), rr, cc, idx);
}
)GLSL";

const char *kSrcVarianceBuildMaps = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

uint variance_h_choice_map(float left, int idx)
{
    float h = F0(OFF_HCD + idx);
    float hr = F0(OFF_HCD + idx + 2);
    float hal = F0(OFF_HCDALT + idx - 2);
    float ha = F0(OFF_HCDALT + idx);
    float har = F0(OFF_HCDALT + idx + 2);
    float hcdvar = 3.0 * (sqr_f(left) + sqr_f(h) + sqr_f(hr)) - sqr_f(left + h + hr);
    float hcdaltvar = 3.0 * (sqr_f(hal) + sqr_f(ha) + sqr_f(har)) - sqr_f(hal + ha + har);
    return (hcdaltvar < hcdvar) ? 1u : 0u;
}

uint variance_v_choice_map(float up, int idx)
{
    int v2 = 2 * TILE_SIZE;
    float v = F0(OFF_VCD + idx);
    float vd = F0(OFF_VCD + idx + v2);
    float vau = F0(OFF_VCDALT + idx - v2);
    float va = F0(OFF_VCDALT + idx);
    float vad = F0(OFF_VCDALT + idx + v2);
    float vcdvar = 3.0 * (sqr_f(up) + sqr_f(v) + sqr_f(vd)) - sqr_f(up + v + vd);
    float vcdaltvar = 3.0 * (sqr_f(vau) + sqr_f(va) + sqr_f(vad)) - sqr_f(vau + va + vad);
    return (vcdaltvar < vcdvar) ? 1u : 0u;
}

void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 4 || rr >= uRr1 - 4 || cc < 4 || cc >= uCc1 - 4) return;
    int idx = rr * TILE_SIZE + cc;

    float left0 = F0(OFF_HCD + idx - 2);
    float left1 = left0;
    if (cc - 2 >= 4)
    {
        left0 = F1(OFF_VAR_H0 + idx - 2);
        left1 = F1(OFF_VAR_H1 + idx - 2);
    }
    uint hOut0 = variance_h_choice_map(left0, idx);
    uint hOut1 = variance_h_choice_map(left1, idx);
    U0(OFF_VAR_H_MAP + idx) = hOut0 | (hOut1 << 1u);

    int v2 = 2 * TILE_SIZE;
    float up0 = F0(OFF_VCD + idx - v2);
    float up1 = up0;
    if (rr - 2 >= 4)
    {
        up0 = F1(OFF_VAR_V0 + idx - v2);
        up1 = F1(OFF_VAR_V1 + idx - v2);
    }
    uint vOut0 = variance_v_choice_map(up0, idx);
    uint vOut1 = variance_v_choice_map(up1, idx);
    U0(OFF_VAR_V_MAP + idx) = vOut0 | (vOut1 << 1u);
}
)GLSL";

const char *kSrcVarianceHRowPrefix = R"GLSL(
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
shared uint maps[TILE_HALF];

uint binary_map_apply(uint m, uint inp) { return (m >> (inp & 1u)) & 1u; }
uint binary_map_compose(uint before, uint after)
{
    uint out0 = binary_map_apply(after, binary_map_apply(before, 0u));
    uint out1 = binary_map_apply(after, binary_map_apply(before, 1u));
    return out0 | (out1 << 1u);
}

void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int rr = int(gl_WorkGroupID.x);
    int ccParity = int(gl_WorkGroupID.y);
    if (rr < 4 || rr >= uRr1 - 4 || ccParity > 1) return;

    int tid = int(gl_LocalInvocationID.x);
    int ccStart = 4;
    if ((ccStart & 1) != ccParity) ++ccStart;
    if (ccStart >= uCc1 - 4) return;
    int count = ((uCc1 - 5 - ccStart) / 2) + 1;

    if (tid < TILE_HALF)
    {
        if (tid < count)
        {
            int idx = rr * TILE_SIZE + ccStart + 2 * tid;
            maps[tid] = U0(OFF_VAR_H_MAP + idx);
        }
        else
        {
            maps[tid] = 2u;
        }
    }
    memoryBarrierShared();
    barrier();

    for (int offset = 1; offset < TILE_HALF; offset <<= 1)
    {
        uint combined = 2u;
        if (tid < TILE_HALF)
        {
            uint mine = maps[tid];
            uint before = (tid >= offset) ? maps[tid - offset] : 2u;
            combined = binary_map_compose(before, mine);
        }
        memoryBarrierShared();
        barrier();
        if (tid < TILE_HALF && tid >= offset)
        {
            maps[tid] = combined;
        }
        memoryBarrierShared();
        barrier();
    }

    if (tid < count)
    {
        int idx = rr * TILE_SIZE + ccStart + 2 * tid;
        U0(OFF_VAR_H_CHOICE + idx) = binary_map_apply(maps[tid], 0u);
    }
}
)GLSL";

const char *kSrcVarianceVColumnPrefix = R"GLSL(
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
shared uint maps[TILE_HALF];

uint binary_map_apply(uint m, uint inp) { return (m >> (inp & 1u)) & 1u; }
uint binary_map_compose(uint before, uint after)
{
    uint out0 = binary_map_apply(after, binary_map_apply(before, 0u));
    uint out1 = binary_map_apply(after, binary_map_apply(before, 1u));
    return out0 | (out1 << 1u);
}

void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_WorkGroupID.x);
    int rrParity = int(gl_WorkGroupID.y);
    if (cc < 4 || cc >= uCc1 - 4 || rrParity > 1) return;

    int tid = int(gl_LocalInvocationID.x);
    int rrStart = 4;
    if ((rrStart & 1) != rrParity) ++rrStart;
    if (rrStart >= uRr1 - 4) return;
    int count = ((uRr1 - 5 - rrStart) / 2) + 1;

    if (tid < TILE_HALF)
    {
        if (tid < count)
        {
            int idx = (rrStart + 2 * tid) * TILE_SIZE + cc;
            maps[tid] = U0(OFF_VAR_V_MAP + idx);
        }
        else
        {
            maps[tid] = 2u;
        }
    }
    memoryBarrierShared();
    barrier();

    for (int offset = 1; offset < TILE_HALF; offset <<= 1)
    {
        uint combined = 2u;
        if (tid < TILE_HALF)
        {
            uint mine = maps[tid];
            uint before = (tid >= offset) ? maps[tid - offset] : 2u;
            combined = binary_map_compose(before, mine);
        }
        memoryBarrierShared();
        barrier();
        if (tid < TILE_HALF && tid >= offset)
        {
            maps[tid] = combined;
        }
        memoryBarrierShared();
        barrier();
    }

    if (tid < count)
    {
        int idx = (rrStart + 2 * tid) * TILE_SIZE + cc;
        U0(OFF_VAR_V_CHOICE + idx) = binary_map_apply(maps[tid], 0u);
    }
}
)GLSL";

const char *kSrcVarianceFinalizePrefix = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 4 || rr >= uRr1 - 4 || cc < 4 || cc >= uCc1 - 4) return;
    int idx = rr * TILE_SIZE + cc;
    float hVal = (U0(OFF_VAR_H_CHOICE + idx) != 0u) ? F1(OFF_VAR_H1 + idx) : F1(OFF_VAR_H0 + idx);
    float vVal = (U0(OFF_VAR_V_CHOICE + idx) != 0u) ? F1(OFF_VAR_V1 + idx) : F1(OFF_VAR_V0 + idx);
    F0(OFF_HCD + idx) = hVal;
    F0(OFF_VCD + idx) = vVal;
    if ((fc_rggb(rr, cc) & 1) == 0)
    {
        F1(OFF_CDDIFFSQ + idx) = sqr_f(vVal - hVal);
    }
}
)GLSL";

const char *kSrcHvwtAdaptiveWeights = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 6 || rr >= uRr1 - 6) return;

    int ccStart = 6 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 6 || ((cc - ccStart) & 1) != 0) return;

    int v1 = TILE_SIZE;
    int v2 = 2 * TILE_SIZE;
    int v3 = 3 * TILE_SIZE;
    float epssq = KEPS * KEPS;
    int idx = rr * TILE_SIZE + cc;

    float v0 = F0(OFF_VCD + idx);
    float vu1 = F0(OFF_VCD + idx - v1);
    float vu2 = F0(OFF_VCD + idx - v2);
    float vu3 = F0(OFF_VCD + idx - v3);
    float vd1 = F0(OFF_VCD + idx + v1);
    float vd2 = F0(OFF_VCD + idx + v2);
    float vd3 = F0(OFF_VCD + idx + v3);

    float h0 = F0(OFF_HCD + idx);
    float hl1 = F0(OFF_HCD + idx - 1);
    float hl2 = F0(OFF_HCD + idx - 2);
    float hl3 = F0(OFF_HCD + idx - 3);
    float hr1 = F0(OFF_HCD + idx + 1);
    float hr2 = F0(OFF_HCD + idx + 2);
    float hr3 = F0(OFF_HCD + idx + 3);

    float uave = v0 + vu1 + vu2 + vu3;
    float dave = v0 + vd1 + vd2 + vd3;
    float lave = h0 + hl1 + hl2 + hl3;
    float rave = h0 + hr1 + hr2 + hr3;

    float dgrbvvaru = sqr_f(v0 - uave) + sqr_f(vu1 - uave) + sqr_f(vu2 - uave) + sqr_f(vu3 - uave);
    float dgrbvvard = sqr_f(v0 - dave) + sqr_f(vd1 - dave) + sqr_f(vd2 - dave) + sqr_f(vd3 - dave);
    float dgrbhvarl = sqr_f(h0 - lave) + sqr_f(hl1 - lave) + sqr_f(hl2 - lave) + sqr_f(hl3 - lave);
    float dgrbhvarr = sqr_f(h0 - rave) + sqr_f(hr1 - rave) + sqr_f(hr2 - rave) + sqr_f(hr3 - rave);

    float hwt = F0(OFF_DIRWTS1 + idx - 1) / (F0(OFF_DIRWTS1 + idx - 1) + F0(OFF_DIRWTS1 + idx + 1));
    float vwt = F0(OFF_DIRWTS0 + idx - v1) / (F0(OFF_DIRWTS0 + idx + v1) + F0(OFF_DIRWTS0 + idx - v1));

    float vcdvar = epssq + vwt * dgrbvvard + (1.0 - vwt) * dgrbvvaru;
    float hcdvar = epssq + hwt * dgrbhvarr + (1.0 - hwt) * dgrbhvarl;

    float dgrbvvaru1 = F0(OFF_DGINTV + idx) + F0(OFF_DGINTV + idx - v1) + F0(OFF_DGINTV + idx - v2);
    float dgrbvvard1 = F0(OFF_DGINTV + idx) + F0(OFF_DGINTV + idx + v1) + F0(OFF_DGINTV + idx + v2);
    float dgrbhvarl1 = F1(OFF_DGINTH + idx) + F1(OFF_DGINTH + idx - 1) + F1(OFF_DGINTH + idx - 2);
    float dgrbhvarr1 = F1(OFF_DGINTH + idx) + F1(OFF_DGINTH + idx + 1) + F1(OFF_DGINTH + idx + 2);

    float vcdvar1 = epssq + vwt * dgrbvvard1 + (1.0 - vwt) * dgrbvvaru1;
    float hcdvar1 = epssq + hwt * dgrbhvarr1 + (1.0 - hwt) * dgrbhvarl1;

    float varwt = hcdvar / (vcdvar + hcdvar);
    float diffwt = hcdvar1 / (vcdvar1 + hcdvar1);
    if ((0.5 - varwt) * (0.5 - diffwt) > 0.0 && abs(0.5 - diffwt) < abs(0.5 - varwt))
        F1(OFF_HVWT + (idx >> 1)) = varwt;
    else
        F1(OFF_HVWT + (idx >> 1)) = diffwt;
}
)GLSL";

const char *kSrcNyquistTest = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 6 || rr >= uRr1 - 6) return;

    int ccStart = 6 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 6 || ((cc - ccStart) & 1) != 0) return;

    int v1 = TILE_SIZE;
    int v2 = 2 * TILE_SIZE;
    int p1 = -TILE_SIZE + 1;
    int m1 = TILE_SIZE + 1;
    int p2 = -2 * TILE_SIZE + 2;
    int m2 = 2 * TILE_SIZE + 2;
    int idx = rr * TILE_SIZE + cc;

    float nyqtest =
        gauss_odd(0) * F1(OFF_CDDIFFSQ + idx) +
        gauss_odd(1) * (F1(OFF_CDDIFFSQ + idx - m1) + F1(OFF_CDDIFFSQ + idx + p1) +
                        F1(OFF_CDDIFFSQ + idx - p1) + F1(OFF_CDDIFFSQ + idx + m1)) +
        gauss_odd(2) * (F1(OFF_CDDIFFSQ + idx - v2) + F1(OFF_CDDIFFSQ + idx - 2) +
                        F1(OFF_CDDIFFSQ + idx + 2) + F1(OFF_CDDIFFSQ + idx + v2)) +
        gauss_odd(3) * (F1(OFF_CDDIFFSQ + idx - m2) + F1(OFF_CDDIFFSQ + idx + p2) +
                        F1(OFF_CDDIFFSQ + idx - p2) + F1(OFF_CDDIFFSQ + idx + m2));

    nyqtest -=
        K_NYQUIST_THRESHOLD *
        (gauss_grad(0) * F0(OFF_DELHVSQSUM + idx) +
         gauss_grad(1) * (F0(OFF_DELHVSQSUM + idx - v1) + F0(OFF_DELHVSQSUM + idx + 1) +
                          F0(OFF_DELHVSQSUM + idx - 1) + F0(OFF_DELHVSQSUM + idx + v1)) +
         gauss_grad(2) * (F0(OFF_DELHVSQSUM + idx - m1) + F0(OFF_DELHVSQSUM + idx + p1) +
                          F0(OFF_DELHVSQSUM + idx - p1) + F0(OFF_DELHVSQSUM + idx + m1)) +
         gauss_grad(3) * (F0(OFF_DELHVSQSUM + idx - v2) + F0(OFF_DELHVSQSUM + idx - 2) +
                          F0(OFF_DELHVSQSUM + idx + 2) + F0(OFF_DELHVSQSUM + idx + v2)) +
         gauss_grad(4) * (F0(OFF_DELHVSQSUM + idx - 2 * TILE_SIZE - 1) +
                          F0(OFF_DELHVSQSUM + idx - 2 * TILE_SIZE + 1) +
                          F0(OFF_DELHVSQSUM + idx - TILE_SIZE - 2) +
                          F0(OFF_DELHVSQSUM + idx - TILE_SIZE + 2) +
                          F0(OFF_DELHVSQSUM + idx + TILE_SIZE - 2) +
                          F0(OFF_DELHVSQSUM + idx + TILE_SIZE + 2) +
                          F0(OFF_DELHVSQSUM + idx + 2 * TILE_SIZE - 1) +
                          F0(OFF_DELHVSQSUM + idx + 2 * TILE_SIZE + 1)) +
         gauss_grad(5) * (F0(OFF_DELHVSQSUM + idx - m2) + F0(OFF_DELHVSQSUM + idx + p2) +
                          F0(OFF_DELHVSQSUM + idx - p2) + F0(OFF_DELHVSQSUM + idx + m2)));

    if (nyqtest > 0.0)
    {
        U0(OFF_NYQUIST + (idx >> 1)) = 1u;
    }
}
)GLSL";

const char *kSrcNyquistRefineRowPrefix = R"GLSL(
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
shared uint maps[TILE_HALF];
shared uint rowBoundaryLeft;

uint nyquist_refine_result(uint nyquisttemp, uint current)
{
    if (nyquisttemp > 4u) return 1u;
    if (nyquisttemp < 4u) return 0u;
    return (current != 0u) ? 1u : 0u;
}
uint nyquist_refine_apply_map(uint m, uint inp) { return (m >> (inp & 1u)) & 1u; }
uint nyquist_refine_compose_maps(uint before, uint after)
{
    uint out0 = nyquist_refine_apply_map(after, nyquist_refine_apply_map(before, 0u));
    uint out1 = nyquist_refine_apply_map(after, nyquist_refine_apply_map(before, 1u));
    return out0 | (out1 << 1u);
}
uint nyquist_refine_build_map(uint sumNoLeft, uint current)
{
    uint out0 = nyquist_refine_result(sumNoLeft, current);
    uint out1 = nyquist_refine_result(sumNoLeft + 1u, current);
    return out0 | (out1 << 1u);
}

void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    if (gl_WorkGroupID.x != 0u || gl_WorkGroupID.y != 0u) return;

    int v2 = 2 * TILE_SIZE;
    int p1 = -TILE_SIZE + 1;
    int m1 = TILE_SIZE + 1;
    int tid = int(gl_LocalInvocationID.x);

    for (int rr = 8; rr < uRr1 - 8; ++rr)
    {
        int ccStart = 8 + (fc_rggb(rr, 2) & 1);
        if (ccStart >= uCc1 - 8) continue;
        int count = ((uCc1 - 9 - ccStart) / 2) + 1;

        if (tid == 0)
        {
            int idxStart = rr * TILE_SIZE + ccStart;
            rowBoundaryLeft = U0(OFF_NYQUIST + ((idxStart - 2) >> 1));
        }

        if (tid < TILE_HALF)
        {
            if (tid < count)
            {
                int cc = ccStart + 2 * tid;
                int idx = rr * TILE_SIZE + cc;
                uint cur = U0(OFF_NYQUIST + (idx >> 1));
                uint sumNoLeft =
                    U0(OFF_NYQUIST + ((idx - v2) >> 1)) +
                    U0(OFF_NYQUIST + ((idx - m1) >> 1)) +
                    U0(OFF_NYQUIST + ((idx + p1) >> 1)) +
                    cur +
                    U0(OFF_NYQUIST + ((idx + 2) >> 1)) +
                    U0(OFF_NYQUIST + ((idx - p1) >> 1)) +
                    U0(OFF_NYQUIST + ((idx + m1) >> 1)) +
                    U0(OFF_NYQUIST + ((idx + v2) >> 1));
                maps[tid] = nyquist_refine_build_map(sumNoLeft, cur);
            }
            else
            {
                maps[tid] = 2u;
            }
        }
        memoryBarrierShared();
        barrier();

        for (int offset = 1; offset < TILE_HALF; offset <<= 1)
        {
            uint combined = 2u;
            if (tid < TILE_HALF)
            {
                uint mine = maps[tid];
                uint before = (tid >= offset) ? maps[tid - offset] : 2u;
                combined = nyquist_refine_compose_maps(before, mine);
            }
            memoryBarrierShared();
            barrier();
            if (tid < TILE_HALF && tid >= offset)
            {
                maps[tid] = combined;
            }
            memoryBarrierShared();
            barrier();
        }

        if (tid < count)
        {
            int cc = ccStart + 2 * tid;
            int idx = rr * TILE_SIZE + cc;
            U0(OFF_NYQUIST + (idx >> 1)) = nyquist_refine_apply_map(maps[tid], rowBoundaryLeft);
        }
        memoryBarrierBuffer();
        barrier();
    }
}
)GLSL";

const char *kSrcNyquistAreaInterpolation = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 8 || rr >= uRr1 - 8) return;

    int ccStart = 8 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 8 || ((cc - ccStart) & 1) != 0) return;

    int v1 = TILE_SIZE;
    float epssq = KEPS * KEPS;
    int idx = rr * TILE_SIZE + cc;
    if (U0(OFF_NYQUIST + (idx >> 1)) == 0u) return;

    float sumh = 0.0;
    float sumv = 0.0;
    float sumsqh = 0.0;
    float sumsqv = 0.0;
    float areawt = 0.0;
    for (int i = -6; i < 7; i += 2)
    {
        for (int j = -6; j < 7; j += 2)
        {
            int idx1 = (rr + i) * TILE_SIZE + cc + j;
            if (U0(OFF_NYQUIST + (idx1 >> 1)) != 0u)
            {
                float c = F0(OFF_CFA + idx1);
                float cl = F0(OFF_CFA + idx1 - 1);
                float cr = F0(OFF_CFA + idx1 + 1);
                float cu = F0(OFF_CFA + idx1 - v1);
                float cd = F0(OFF_CFA + idx1 + v1);
                sumh += c - xdiv2f_probe(cl + cr);
                sumv += c - xdiv2f_probe(cu + cd);
                sumsqh += xdiv2f_probe(sqr_f(c - cl) + sqr_f(c - cr));
                sumsqv += xdiv2f_probe(sqr_f(c - cu) + sqr_f(c - cd));
                areawt += 1.0;
            }
        }
    }
    float hcdvar = epssq + abs(areawt * sumsqh - sumh * sumh);
    float vcdvar = epssq + abs(areawt * sumsqv - sumv * sumv);
    F1(OFF_HVWT + (idx >> 1)) = hcdvar / (vcdvar + hcdvar);
}
)GLSL";

const char *kSrcGreenPlaneHvwtRefinement = R"GLSL(
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int tid = int(gl_LocalInvocationID.x);
    int p1 = -TILE_SIZE + 1;
    int m1 = TILE_SIZE + 1;

    for (int rr = 8; rr < uRr1 - 8; ++rr)
    {
        int ccStart = 8 + (fc_rggb(rr, 2) & 1);
        for (int cc = ccStart + 2 * tid; cc < uCc1 - 8; cc += 2 * 256)
        {
            int idx = rr * TILE_SIZE + cc;
            float hvwtalt = xdivf_probe(
                F1(OFF_HVWT + ((idx - m1) >> 1)) +
                F1(OFF_HVWT + ((idx + p1) >> 1)) +
                F1(OFF_HVWT + ((idx - p1) >> 1)) +
                F1(OFF_HVWT + ((idx + m1) >> 1)), 2);
            if (abs(0.5 - F1(OFF_HVWT + (idx >> 1))) < abs(0.5 - hvwtalt))
            {
                F1(OFF_HVWT + (idx >> 1)) = hvwtalt;
            }
        }
        memoryBarrierBuffer();
        barrier();
    }
}
)GLSL";

const char *kSrcGreenPlaneAssemblyGrid = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 8 || rr >= uRr1 - 8) return;

    int ccStart = 8 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 8 || ((cc - ccStart) & 1) != 0) return;

    int v1 = TILE_SIZE;
    int idx = rr * TILE_SIZE + cc;
    int halfIdx = idx >> 1;

    float d0 = F0(OFF_HCD + idx) * (1.0 - F1(OFF_HVWT + halfIdx)) + F0(OFF_VCD + idx) * F1(OFF_HVWT + halfIdx);
    F1(OFF_DGRB0 + halfIdx) = d0;
    float g = F0(OFF_CFA + idx) + d0;
    F0(OFF_RGBGREEN + idx) = g;

    if (U0(OFF_NYQUIST + halfIdx) != 0u)
    {
        F1(OFF_DGRB2H + halfIdx) = sqr_f(g - xdiv2f_probe(F0(OFF_RGBGREEN + idx - 1) + F0(OFF_RGBGREEN + idx + 1)));
        F1(OFF_DGRB2V + halfIdx) = sqr_f(g - xdiv2f_probe(F0(OFF_RGBGREEN + idx - v1) + F0(OFF_RGBGREEN + idx + v1)));
    }
    else
    {
        F1(OFF_DGRB2H + halfIdx) = 0.0;
        F1(OFF_DGRB2V + halfIdx) = 0.0;
    }
}
)GLSL";

const char *kSrcNyquistGreenRefinement = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 8 || rr >= uRr1 - 8) return;

    int ccStart = 8 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 8 || ((cc - ccStart) & 1) != 0) return;

    int v2 = 2 * TILE_SIZE;
    int p1 = -TILE_SIZE + 1;
    int m1 = TILE_SIZE + 1;
    int p2 = -2 * TILE_SIZE + 2;
    int m2 = 2 * TILE_SIZE + 2;
    float epssq = KEPS * KEPS;
    int idx = rr * TILE_SIZE + cc;
    if (U0(OFF_NYQUIST + (idx >> 1)) == 0u) return;

    float gvarh = epssq + (
        gquinc(0) * F1(OFF_DGRB2H + (idx >> 1)) +
        gquinc(1) * (F1(OFF_DGRB2H + ((idx - m1) >> 1)) + F1(OFF_DGRB2H + ((idx + p1) >> 1)) +
                     F1(OFF_DGRB2H + ((idx - p1) >> 1)) + F1(OFF_DGRB2H + ((idx + m1) >> 1))) +
        gquinc(2) * (F1(OFF_DGRB2H + ((idx - v2) >> 1)) + F1(OFF_DGRB2H + ((idx - 2) >> 1)) +
                     F1(OFF_DGRB2H + ((idx + 2) >> 1)) + F1(OFF_DGRB2H + ((idx + v2) >> 1))) +
        gquinc(3) * (F1(OFF_DGRB2H + ((idx - m2) >> 1)) + F1(OFF_DGRB2H + ((idx + p2) >> 1)) +
                     F1(OFF_DGRB2H + ((idx - p2) >> 1)) + F1(OFF_DGRB2H + ((idx + m2) >> 1))));
    float gvarv = epssq + (
        gquinc(0) * F1(OFF_DGRB2V + (idx >> 1)) +
        gquinc(1) * (F1(OFF_DGRB2V + ((idx - m1) >> 1)) + F1(OFF_DGRB2V + ((idx + p1) >> 1)) +
                     F1(OFF_DGRB2V + ((idx - p1) >> 1)) + F1(OFF_DGRB2V + ((idx + m1) >> 1))) +
        gquinc(2) * (F1(OFF_DGRB2V + ((idx - v2) >> 1)) + F1(OFF_DGRB2V + ((idx - 2) >> 1)) +
                     F1(OFF_DGRB2V + ((idx + 2) >> 1)) + F1(OFF_DGRB2V + ((idx + v2) >> 1))) +
        gquinc(3) * (F1(OFF_DGRB2V + ((idx - m2) >> 1)) + F1(OFF_DGRB2V + ((idx + p2) >> 1)) +
                     F1(OFF_DGRB2V + ((idx - p2) >> 1)) + F1(OFF_DGRB2V + ((idx + m2) >> 1))));

    float d0 = (F0(OFF_HCD + idx) * gvarv + F0(OFF_VCD + idx) * gvarh) / (gvarv + gvarh);
    F1(OFF_DGRB0 + (idx >> 1)) = d0;
    F0(OFF_RGBGREEN + idx) = F0(OFF_CFA + idx) + d0;
}
)GLSL";

const char *kSrcDiagonalRbInterpolation = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 8 || rr >= uRr1 - 8) return;

    int ccStart = 8 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 8 || ((cc - ccStart) & 1) != 0) return;

    int v1 = TILE_SIZE;
    int v2 = 2 * TILE_SIZE;
    int p1 = -TILE_SIZE + 1;
    int m1 = TILE_SIZE + 1;
    int p2 = -2 * TILE_SIZE + 2;
    int m2 = 2 * TILE_SIZE + 2;
    float epssq = KEPS * KEPS;
    int idx = rr * TILE_SIZE + cc;
    int halfIdx = idx >> 1;

    float cfaIdx = F0(OFF_CFA + idx);
    float crse = xmul2f_probe(F0(OFF_CFA + idx + m1)) / (KEPS + cfaIdx + F0(OFF_CFA + idx + m2));
    float crnw = xmul2f_probe(F0(OFF_CFA + idx - m1)) / (KEPS + cfaIdx + F0(OFF_CFA + idx - m2));
    float crne = xmul2f_probe(F0(OFF_CFA + idx + p1)) / (KEPS + cfaIdx + F0(OFF_CFA + idx + p2));
    float crsw = xmul2f_probe(F0(OFF_CFA + idx - p1)) / (KEPS + cfaIdx + F0(OFF_CFA + idx - p2));

    float rbse = (abs(1.0 - crse) < K_ADAPTIVE_RATIO_THRESHOLD)
        ? cfaIdx * crse : F0(OFF_CFA + idx + m1) + xdiv2f_probe(cfaIdx - F0(OFF_CFA + idx + m2));
    float rbnw = (abs(1.0 - crnw) < K_ADAPTIVE_RATIO_THRESHOLD)
        ? cfaIdx * crnw : F0(OFF_CFA + idx - m1) + xdiv2f_probe(cfaIdx - F0(OFF_CFA + idx - m2));
    float rbne = (abs(1.0 - crne) < K_ADAPTIVE_RATIO_THRESHOLD)
        ? cfaIdx * crne : F0(OFF_CFA + idx + p1) + xdiv2f_probe(cfaIdx - F0(OFF_CFA + idx + p2));
    float rbsw = (abs(1.0 - crsw) < K_ADAPTIVE_RATIO_THRESHOLD)
        ? cfaIdx * crsw : F0(OFF_CFA + idx - p1) + xdiv2f_probe(cfaIdx - F0(OFF_CFA + idx - p2));

    float wtse = KEPS + F1(OFF_DELM + halfIdx) + F1(OFF_DELM + ((idx + m1) >> 1)) + F1(OFF_DELM + ((idx + m2) >> 1));
    float wtnw = KEPS + F1(OFF_DELM + halfIdx) + F1(OFF_DELM + ((idx - m1) >> 1)) + F1(OFF_DELM + ((idx - m2) >> 1));
    float wtne = KEPS + F1(OFF_DELP + halfIdx) + F1(OFF_DELP + ((idx + p1) >> 1)) + F1(OFF_DELP + ((idx + p2) >> 1));
    float wtsw = KEPS + F1(OFF_DELP + halfIdx) + F1(OFF_DELP + ((idx - p1) >> 1)) + F1(OFF_DELP + ((idx - p2) >> 1));

    float rbmVal = (wtse * rbnw + wtnw * rbse) / (wtse + wtnw);
    float rbpVal = (wtne * rbsw + wtsw * rbne) / (wtne + wtsw);

    float rbvarm = epssq + (
        gauss_seven(0) * (F1(OFF_DGRBSQ1M + ((idx - v1) >> 1)) + F1(OFF_DGRBSQ1M + ((idx - 1) >> 1)) +
                          F1(OFF_DGRBSQ1M + ((idx + 1) >> 1)) + F1(OFF_DGRBSQ1M + ((idx + v1) >> 1))) +
        gauss_seven(1) * (F1(OFF_DGRBSQ1M + ((idx - v2 - 1) >> 1)) + F1(OFF_DGRBSQ1M + ((idx - v2 + 1) >> 1)) +
                          F1(OFF_DGRBSQ1M + ((idx - 2 - v1) >> 1)) + F1(OFF_DGRBSQ1M + ((idx + 2 - v1) >> 1)) +
                          F1(OFF_DGRBSQ1M + ((idx - 2 + v1) >> 1)) + F1(OFF_DGRBSQ1M + ((idx + 2 + v1) >> 1)) +
                          F1(OFF_DGRBSQ1M + ((idx + v2 - 1) >> 1)) + F1(OFF_DGRBSQ1M + ((idx + v2 + 1) >> 1))));
    float rbvarp = epssq + (
        gauss_seven(0) * (F1(OFF_DGRBSQ1P + ((idx - v1) >> 1)) + F1(OFF_DGRBSQ1P + ((idx - 1) >> 1)) +
                          F1(OFF_DGRBSQ1P + ((idx + 1) >> 1)) + F1(OFF_DGRBSQ1P + ((idx + v1) >> 1))) +
        gauss_seven(1) * (F1(OFF_DGRBSQ1P + ((idx - v2 - 1) >> 1)) + F1(OFF_DGRBSQ1P + ((idx - v2 + 1) >> 1)) +
                          F1(OFF_DGRBSQ1P + ((idx - 2 - v1) >> 1)) + F1(OFF_DGRBSQ1P + ((idx + 2 - v1) >> 1)) +
                          F1(OFF_DGRBSQ1P + ((idx - 2 + v1) >> 1)) + F1(OFF_DGRBSQ1P + ((idx + 2 + v1) >> 1)) +
                          F1(OFF_DGRBSQ1P + ((idx + v2 - 1) >> 1)) + F1(OFF_DGRBSQ1P + ((idx + v2 + 1) >> 1))));
    F1(OFF_PMWT + halfIdx) = rbvarm / (rbvarp + rbvarm);

    if (rbpVal < cfaIdx)
    {
        float bounded = ulim_f(rbpVal, F0(OFF_CFA + idx - p1), F0(OFF_CFA + idx + p1));
        if (xmul2f_probe(rbpVal) < cfaIdx)
            rbpVal = bounded;
        else
        {
            float pwt = xmul2f_probe(cfaIdx - rbpVal) / (KEPS + rbpVal + cfaIdx);
            rbpVal = pwt * rbpVal + (1.0 - pwt) * bounded;
        }
    }
    if (rbmVal < cfaIdx)
    {
        float bounded = ulim_f(rbmVal, F0(OFF_CFA + idx - m1), F0(OFF_CFA + idx + m1));
        if (xmul2f_probe(rbmVal) < cfaIdx)
            rbmVal = bounded;
        else
        {
            float mwt = xmul2f_probe(cfaIdx - rbmVal) / (KEPS + rbmVal + cfaIdx);
            rbmVal = mwt * rbmVal + (1.0 - mwt) * bounded;
        }
    }
    if (rbpVal > K_CLIP_POINT)
        rbpVal = ulim_f(rbpVal, F0(OFF_CFA + idx - p1), F0(OFF_CFA + idx + p1));
    if (rbmVal > K_CLIP_POINT)
        rbmVal = ulim_f(rbmVal, F0(OFF_CFA + idx - m1), F0(OFF_CFA + idx + m1));

    F1(OFF_RBM + halfIdx) = rbmVal;
    F1(OFF_RBP + halfIdx) = rbpVal;
}
)GLSL";

const char *kSrcPmwtRefinement = R"GLSL(
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    if (gl_WorkGroupID.x != 0u) return;
    int tid = int(gl_LocalInvocationID.x);
    int p1 = -TILE_SIZE + 1;
    int m1 = TILE_SIZE + 1;

    for (int rr = 10; rr < uRr1 - 10; ++rr)
    {
        int ccStart = 10 + (fc_rggb(rr, 2) & 1);
        for (int cc = ccStart + 2 * tid; cc < uCc1 - 10; cc += 2 * 256)
        {
            int idx = rr * TILE_SIZE + cc;
            int halfIdx = idx >> 1;
            float alt = xdivf_probe(
                F1(OFF_PMWT + ((idx - m1) >> 1)) +
                F1(OFF_PMWT + ((idx + p1) >> 1)) +
                F1(OFF_PMWT + ((idx - p1) >> 1)) +
                F1(OFF_PMWT + ((idx + m1) >> 1)), 2);
            F1(OFF_PMWTALT + halfIdx) = alt;
            if (abs(0.5 - F1(OFF_PMWT + halfIdx)) < abs(0.5 - alt))
            {
                F1(OFF_PMWT + halfIdx) = alt;
            }
        }
        memoryBarrierBuffer();
        barrier();
    }
}
)GLSL";

const char *kSrcRbintAssemblyGrid = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 10 || rr >= uRr1 - 10) return;

    int ccStart = 10 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 10 || ((cc - ccStart) & 1) != 0) return;

    int idx = rr * TILE_SIZE + cc;
    int halfIdx = idx >> 1;
    float pm = F1(OFF_PMWT + halfIdx);
    F1(OFF_RBINT + halfIdx) = xdiv2f_probe(
        F0(OFF_CFA + idx) + F1(OFF_RBM + halfIdx) * (1.0 - pm) + F1(OFF_RBP + halfIdx) * pm);
}
)GLSL";

const char *kSrcDiagonalGreenCorrection = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 12 || rr >= uRr1 - 12) return;

    int ccStart = 12 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 12 || ((cc - ccStart) & 1) != 0) return;

    int v1 = TILE_SIZE;
    int idx = rr * TILE_SIZE + cc;
    int halfIdx = idx >> 1;
    if (abs(0.5 - F1(OFF_PMWT + halfIdx)) < abs(0.5 - F1(OFF_HVWT + halfIdx))) return;

    float rbC = F1(OFF_RBINT + halfIdx);
    float rbU = F1(OFF_RBINT + halfIdx - v1);
    float rbD = F1(OFF_RBINT + halfIdx + v1);
    float rbL = F1(OFF_RBINT + halfIdx - 1);
    float rbR = F1(OFF_RBINT + halfIdx + 1);

    float cfaU = F0(OFF_CFA + idx - v1);
    float cfaD = F0(OFF_CFA + idx + v1);
    float cfaL = F0(OFF_CFA + idx - 1);
    float cfaR = F0(OFF_CFA + idx + 1);

    float cru = double_twice_div_probe(cfaU, KEPS + rbC + rbU);
    float crd = double_twice_div_probe(cfaD, KEPS + rbC + rbD);
    float crl = double_twice_div_probe(cfaL, KEPS + rbC + rbL);
    float crr = double_twice_div_probe(cfaR, KEPS + rbC + rbR);

    float gu = (abs(1.0 - cru) < K_ADAPTIVE_RATIO_THRESHOLD) ? rbC * cru : cfaU + xdiv2f_probe(rbC - rbU);
    float gd = (abs(1.0 - crd) < K_ADAPTIVE_RATIO_THRESHOLD) ? rbC * crd : cfaD + xdiv2f_probe(rbC - rbD);
    float gl = (abs(1.0 - crl) < K_ADAPTIVE_RATIO_THRESHOLD) ? rbC * crl : cfaL + xdiv2f_probe(rbC - rbL);
    float gr = (abs(1.0 - crr) < K_ADAPTIVE_RATIO_THRESHOLD) ? rbC * crr : cfaR + xdiv2f_probe(rbC - rbR);

    float gintv = (F0(OFF_DIRWTS0 + idx - v1) * gd + F0(OFF_DIRWTS0 + idx + v1) * gu) /
                  (F0(OFF_DIRWTS0 + idx + v1) + F0(OFF_DIRWTS0 + idx - v1));
    float ginth = (F0(OFF_DIRWTS1 + idx - 1) * gr + F0(OFF_DIRWTS1 + idx + 1) * gl) /
                  (F0(OFF_DIRWTS1 + idx - 1) + F0(OFF_DIRWTS1 + idx + 1));

    if (gintv < rbC)
    {
        if (2.0 * gintv < rbC)
            gintv = ulim_f(gintv, cfaU, cfaD);
        else
        {
            float vwt = double_twice_div_probe(rbC - gintv, KEPS + gintv + rbC);
            gintv = vwt * gintv + (1.0 - vwt) * ulim_f(gintv, cfaU, cfaD);
        }
    }
    if (ginth < rbC)
    {
        if (2.0 * ginth < rbC)
            ginth = ulim_f(ginth, cfaL, cfaR);
        else
        {
            float hwt = double_twice_div_probe(rbC - ginth, KEPS + ginth + rbC);
            ginth = hwt * ginth + (1.0 - hwt) * ulim_f(ginth, cfaL, cfaR);
        }
    }
    if (ginth > K_CLIP_POINT) ginth = ulim_f(ginth, cfaL, cfaR);
    if (gintv > K_CLIP_POINT) gintv = ulim_f(gintv, cfaU, cfaD);

    float hv = F1(OFF_HVWT + halfIdx);
    float g = ginth * (1.0 - hv) + gintv * hv;
    F0(OFF_RGBGREEN + idx) = g;
    F1(OFF_DGRB0 + halfIdx) = g - F0(OFF_CFA + idx);
}
)GLSL";

const char *kSrcChrominanceCosetSplit = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);

    int ex = 0;
    int ey = 0;
    if (fc_rggb(0, 0) == 1)
    {
        if (fc_rggb(0, 1) == 0) { ey = 0; ex = 1; }
        else { ey = 1; ex = 0; }
    }
    else
    {
        if (fc_rggb(0, 0) == 0) { ey = 0; ex = 0; }
        else { ey = 1; ex = 1; }
    }

    if (rr < 13 - ey || rr >= uRr1 - 12 || ((rr - (13 - ey)) & 1) != 0) return;
    if (cc < 13 - ex || cc >= uCc1 - 12 || ((cc - (13 - ex)) & 1) != 0) return;

    int halfIdx = (rr * TILE_SIZE + cc) >> 1;
    F1(OFF_DGRB1 + halfIdx) = F1(OFF_DGRB0 + halfIdx);
    F1(OFF_DGRB0 + halfIdx) = 0.0;
}
)GLSL";

const char *kSrcFancyChrominanceInterpolation = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 14 || rr >= uRr1 - 14) return;

    int ccStart = 14 + (fc_rggb(rr, 2) & 1);
    if (cc < ccStart || cc >= uCc1 - 14 || ((cc - ccStart) & 1) != 0) return;

    int v2 = 2 * TILE_SIZE;
    int p1 = -TILE_SIZE + 1;
    int m1 = TILE_SIZE + 1;
    int p3 = -3 * TILE_SIZE + 3;
    int m3 = 3 * TILE_SIZE + 3;
    int idx = rr * TILE_SIZE + cc;
    int channel = 1 - fc_rggb(rr, cc) / 2;
    int base = (channel == 0) ? OFF_DGRB0 : OFF_DGRB1;

    float d_mm1 = F1(base + ((idx - m1) >> 1));
    float d_pm1 = F1(base + ((idx + m1) >> 1));
    float d_mm3 = F1(base + ((idx - m3) >> 1));
    float d_pm3 = F1(base + ((idx + m3) >> 1));
    float d_pp1 = F1(base + ((idx + p1) >> 1));
    float d_mp1 = F1(base + ((idx - p1) >> 1));
    float d_pp3 = F1(base + ((idx + p3) >> 1));
    float d_mp3 = F1(base + ((idx - p3) >> 1));

    float wtnw = 1.0 / (KEPS + abs(d_mm1 - d_pm1) + abs(d_mm1 - d_mm3) + abs(d_pm1 - d_mm3));
    float wtne = 1.0 / (KEPS + abs(d_pp1 - d_mp1) + abs(d_pp1 - d_pp3) + abs(d_mp1 - d_pp3));
    float wtsw = 1.0 / (KEPS + abs(d_mp1 - d_pp1) + abs(d_mp1 - d_pm3) + abs(d_pp1 - d_mp3));
    float wtse = 1.0 / (KEPS + abs(d_pm1 - d_mm1) + abs(d_pm1 - d_mp3) + abs(d_mm1 - d_pm3));

    F1(base + (idx >> 1)) =
        (wtnw * (1.325 * d_mm1 - 0.175 * d_mm3 - 0.075 * F1(base + ((idx - m1 - 2) >> 1)) - 0.075 * F1(base + ((idx - m1 - v2) >> 1))) +
         wtne * (1.325 * d_pp1 - 0.175 * d_pp3 - 0.075 * F1(base + ((idx + p1 + 2) >> 1)) - 0.075 * F1(base + ((idx + p1 + v2) >> 1))) +
         wtsw * (1.325 * d_mp1 - 0.175 * d_mp3 - 0.075 * F1(base + ((idx - p1 - 2) >> 1)) - 0.075 * F1(base + ((idx - p1 - v2) >> 1))) +
         wtse * (1.325 * d_pm1 - 0.175 * d_pm3 - 0.075 * F1(base + ((idx + m1 + 2) >> 1)) - 0.075 * F1(base + ((idx + m1 + v2) >> 1)))) /
        (wtnw + wtne + wtsw + wtse);
}
)GLSL";

const char *kSrcFinalOutputPlanes = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
void main()
{
    int uRr1, uCc1;
    getTileDims(uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 16 || rr >= uRr1 - 16 || cc < 16 || cc >= uCc1 - 16) return;

    int idx = rr * TILE_SIZE + cc;
    float g = F0(OFF_RGBGREEN + idx);
    if ((fc_rggb(rr, cc) & 1) != 0)
    {
        float wU = F1(OFF_HVWT + ((idx - TILE_SIZE) >> 1));
        float wR = 1.0 - F1(OFF_HVWT + ((idx + 1) >> 1));
        float wL = 1.0 - F1(OFF_HVWT + ((idx - 1) >> 1));
        float wD = F1(OFF_HVWT + ((idx + TILE_SIZE) >> 1));
        float temp = 1.0 / (wU + wR + wL + wD);

        F0(OFF_RED + idx) = 65535.0 * (g - (
            wU * F1(OFF_DGRB0 + ((idx - TILE_SIZE) >> 1)) +
            wR * F1(OFF_DGRB0 + ((idx + 1) >> 1)) +
            wL * F1(OFF_DGRB0 + ((idx - 1) >> 1)) +
            wD * F1(OFF_DGRB0 + ((idx + TILE_SIZE) >> 1))) * temp);
        F0(OFF_BLUE + idx) = 65535.0 * (g - (
            wU * F1(OFF_DGRB1 + ((idx - TILE_SIZE) >> 1)) +
            wR * F1(OFF_DGRB1 + ((idx + 1) >> 1)) +
            wL * F1(OFF_DGRB1 + ((idx - 1) >> 1)) +
            wD * F1(OFF_DGRB1 + ((idx + TILE_SIZE) >> 1))) * temp);
    }
    else
    {
        F0(OFF_RED + idx) = 65535.0 * (g - F1(OFF_DGRB0 + (idx >> 1)));
        F0(OFF_BLUE + idx) = 65535.0 * (g - F1(OFF_DGRB1 + (idx >> 1)));
    }
    F0(OFF_GREEN + idx) = 65535.0 * g;
}
)GLSL";

const char *kSrcStoreTileRgba16PostWbUndo = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(binding = 0, rgba16) writeonly uniform image2D uOutRgba16;
uniform int uBlackLevel;
uniform uvec2 uWbR; // the double's bits (low word first), unpacked with packDouble2x32
uniform uvec2 uWbG;
uniform uvec2 uWbB;

uint truncate_amaze_float_to_u16(float value)
{
    if (!(value > 0.0)) return 0u;
    if (!(value < 65535.0)) return 65535u;
    return uint(value);
}

float undo_wb_norm(uint u16Val, double wbMul, double blackLvl)
{
    double v = (double(u16Val) / wbMul) + blackLvl;
    if (v <= 0.0) return 0.0;
    if (v >= 65535.0) return 1.0;
    return float(uint(v)) / 65535.0;
}

void main()
{
    int uTop, uLeft, uRr1, uCc1;
    getTileBounds(uTop, uLeft, uRr1, uCc1);
    int cc = int(gl_GlobalInvocationID.x);
    int rr = int(gl_GlobalInvocationID.y);
    if (rr < 16 || rr >= uRr1 - 16 || cc < 16 || cc >= uCc1 - 16) return;

    int row = uTop + rr;
    int col = uLeft + cc;
    if (row < 0 || row >= uHeight || col < 0 || col >= uWidth) return;

    int tileIndex = rr * TILE_SIZE + cc;
    uint r = truncate_amaze_float_to_u16(F0(OFF_RED + tileIndex));
    uint g = truncate_amaze_float_to_u16(F0(OFF_GREEN + tileIndex));
    uint b = truncate_amaze_float_to_u16(F0(OFF_BLUE + tileIndex));

    double bl = double(uBlackLevel);
    vec4 rgba = vec4(
        undo_wb_norm(r, packDouble2x32(uWbR), bl),
        undo_wb_norm(g, packDouble2x32(uWbG), bl),
        undo_wb_norm(b, packDouble2x32(uWbB), bl),
        1.0);
    imageStore(uOutRgba16, ivec2(col, row), rgba);
}
)GLSL";

inline int imin_i(int a, int b) { return a < b ? a : b; }

void setUniform1i(QOpenGLExtraFunctions *gl, GLuint prog, const char *name, int val)
{
    const GLint loc = gl->glGetUniformLocation(prog, name);
    if (loc >= 0) gl->glUniform1i(loc, val);
}

/* r1 A20: a WB gain is passed as its exact double bits (glUniform1d is not in
 * QOpenGLExtraFunctions), so the shader sees the same double the CUDA path uses. */
void setUniformDoubleBits(QOpenGLExtraFunctions *gl, GLuint prog, const char *name, double val)
{
    const GLint loc = gl->glGetUniformLocation(prog, name);
    if (loc < 0) return;
    uint32_t lo = 0;
    uint32_t hi = 0;
    GpuGlComputeAmaze::doubleBitsWords(val, &lo, &hi);
    gl->glUniform2ui(loc, lo, hi);
}

/* r1 A10 (Grok G4): the GL calls return before the kernels run, so a CPU stopwatch around them
 * measures submission, not execution. Phase 1 has no GL_TIME_ELAPSED query, so it publishes no
 * timing at all rather than CPU submit time under the kernel field. */
void markGpuTimingUnmeasured(GpuAmazeDebayerBackendTiming *timing)
{
    if (!timing) return;
    *timing = GpuAmazeDebayerBackendTiming();
    timing->available = false;
}

} // namespace

const std::vector<GpuGlComputeAmaze::ShaderSpec> &GpuGlComputeAmaze::shaderSpecs()
{
    static const ShaderSpec bodies[] = {
        { "k_clear_tile", kSrcClearTile },
        { "k_clear_nyquist_scratch", kSrcClearNyquistScratch },
        { "k_tile_load_float", kSrcTileLoadFloat },
        { "k_tile_load_bayer16_ssbo_post_wb", kSrcTileLoadBayer16SsboPostWb },
        { "k_tile_load_bayer16_post_wb", kSrcTileLoadBayer16ImagePostWb },
        { "k_gradients", kSrcGradients },
        { "k_diagonal_precursors", kSrcDiagonalPrecursors },
        { "k_green_interpolation", kSrcGreenInterpolation },
        { "k_variance_selection_candidate_finals", kSrcVarianceCandidateFinals },
        { "k_variance_selection_build_maps", kSrcVarianceBuildMaps },
        { "k_variance_selection_h_row_prefix", kSrcVarianceHRowPrefix },
        { "k_variance_selection_v_column_prefix", kSrcVarianceVColumnPrefix },
        { "k_variance_selection_finalize_prefix", kSrcVarianceFinalizePrefix },
        { "k_hvwt_adaptive_weights", kSrcHvwtAdaptiveWeights },
        { "k_nyquist_test", kSrcNyquistTest },
        { "k_nyquist_refine_row_prefix", kSrcNyquistRefineRowPrefix },
        { "k_nyquist_area_interpolation", kSrcNyquistAreaInterpolation },
        { "k_green_plane_hvwt_refinement_row_parallel", kSrcGreenPlaneHvwtRefinement },
        { "k_green_plane_assembly_grid", kSrcGreenPlaneAssemblyGrid },
        { "k_nyquist_green_refinement", kSrcNyquistGreenRefinement },
        { "k_diagonal_rb_interpolation", kSrcDiagonalRbInterpolation },
        { "k_pmwt_refinement_row_parallel", kSrcPmwtRefinement },
        { "k_rbint_assembly_grid", kSrcRbintAssemblyGrid },
        { "k_diagonal_green_correction", kSrcDiagonalGreenCorrection },
        { "k_chrominance_coset_split", kSrcChrominanceCosetSplit },
        { "k_fancy_chrominance_interpolation", kSrcFancyChrominanceInterpolation },
        { "k_final_output_planes", kSrcFinalOutputPlanes },
        { "k_store_tile_rgba16_post_wb_undo", kSrcStoreTileRgba16PostWbUndo }
    };
    // r2 A32: each full source is the common header followed by its body, built once. The
    // static strings own the bytes for the life of the process, so the specs' pointers stay valid.
    static const std::vector<std::string> sources = []()
    {
        std::vector<std::string> out;
        for (const ShaderSpec &body : bodies)
        {
            out.push_back(std::string(kGlslAmazeCommonHeader) + body.source);
        }
        return out;
    }();
    static const std::vector<ShaderSpec> specs = []()
    {
        std::vector<ShaderSpec> out;
        for (size_t i = 0; i < sources.size(); ++i)
        {
            out.push_back({ bodies[i].name, sources[i].c_str() });
        }
        return out;
    }();
    return specs;
}

bool GpuGlComputeAmaze::ensurePrograms(GpuGlComputeContext &ctx, QString *reason)
{
    if (m_shaderFailed)
    {
        if (reason) *reason = m_lastError;
        return false;
    }
    if (!ctx.isReady())
    {
        m_lastError = QStringLiteral("GL 4.3 compute context is not ready");
        if (reason) *reason = m_lastError;
        return false;
    }
    if (!resourcesUsableIn(m_ownerGeneration, ctx.generation(), ctx.isCurrent()))
    {
        // r1b A19: the cached names belong to another context; never use them here.
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE programs belong to another GL context");
        return false;
    }
    if (m_programsReady)
    {
        if (reason) reason->clear();
        return true;
    }
    m_ownerGeneration = ctx.generation();

    const auto &specs = shaderSpecs();
    for (int i = 0; i < kKernelCount; ++i)
    {
        QString log;
        const char *source = specs[static_cast<size_t>(i)].source;
#ifdef MLVAPP_GL_RECON_PARITY_PROBE
        if (failSecondProgramForTest && i == 1)
            source = "#version 430\n#error intentional_amaze_compile_failure\n";
#endif
        m_programs[i] = ctx.compileComputeProgram(
            QString::fromLatin1(specs[static_cast<size_t>(i)].name),
            source,
            &log);
        if (m_programs[i] == 0)
        {
            m_lastError = log.isEmpty()
                ? QStringLiteral("Failed to compile AMaZE compute shader %1")
                      .arg(QString::fromLatin1(specs[static_cast<size_t>(i)].name))
                : log;
            // cleanup() resets the sticky state; keep the failure and its diagnostic (A12, Grok G3).
            const QString failure = m_lastError;
            cleanup(ctx);
            m_shaderFailed = true;
            m_lastError = failure;
            if (reason) *reason = m_lastError;
            return false;
        }
    }

    m_programsReady = true;
    if (reason) reason->clear();
    return true;
}

void GpuGlComputeAmaze::cleanup(GpuGlComputeContext &ctx)
{
    if (resourcesUsableIn(m_ownerGeneration, ctx.generation(), ctx.isCurrent()))
    {
        for (int i = 0; i < kKernelCount; ++i)
        {
            ctx.deleteProgram(m_programs[i]);
        }
        m_wsFloat0.destroy(ctx);
        m_wsFloat1.destroy(ctx);
        m_wsUint.destroy(ctx);
        m_tileGridSsbo.destroy(ctx);
        m_inputSsbo.destroy(ctx);
    }
    else
    {
        // r1b A19: the names live in another context; deleting them here would free that
        // context's unrelated objects. Forget them (they go with their own context).
        for (int i = 0; i < kKernelCount; ++i) m_programs[i] = 0;
        m_wsFloat0 = GpuGlComputeContext::Ssbo();
        m_wsFloat1 = GpuGlComputeContext::Ssbo();
        m_wsUint = GpuGlComputeContext::Ssbo();
        m_tileGridSsbo = GpuGlComputeContext::Ssbo();
        m_inputSsbo = GpuGlComputeContext::Ssbo();
    }
    m_allocatedTileCapacity = 0;
    m_ownerGeneration = 0;
    m_programsReady = false;
    m_shaderFailed = false;
    m_lastError.clear();
}

bool GpuGlComputeAmaze::ensureWorkspaceBuffers(GpuGlComputeContext &ctx, int tileCount)
{
    if (tileCount <= 0) return false;
    if (m_allocatedTileCapacity >= tileCount
        && m_wsFloat0.id != 0
        && m_wsFloat1.id != 0
        && m_wsUint.id != 0
        && m_tileGridSsbo.id != 0)
    {
        return true;
    }
    m_allocatedTileCapacity = 0;
    const size_t tiles = static_cast<size_t>(tileCount);
    const bool ok = m_wsFloat0.ensureAllocated(ctx, tiles * static_cast<size_t>(kFloatWs0Count) * sizeof(float))
#ifdef MLVAPP_GL_RECON_PARITY_PROBE
        && !(failLargeSecondStoreForTest && tiles > 1)
#endif
        && m_wsFloat1.ensureAllocated(ctx, tiles * static_cast<size_t>(kFloatWs1Count) * sizeof(float))
        && m_wsUint.ensureAllocated(ctx, tiles * static_cast<size_t>(kUintWsCount) * sizeof(uint32_t))
        && m_tileGridSsbo.ensureAllocated(ctx, 4 * sizeof(int));
    if (ok)
    {
        m_allocatedTileCapacity = tileCount;
    }
    return ok;
}

bool GpuGlComputeAmaze::texturesMatchRequest(GpuGlComputeContext &ctx,
                                             unsigned int outRgba16GlTexture,
                                             unsigned int inR16GlTexture,
                                             int width,
                                             int height,
                                             QString *reason)
{
    QOpenGLExtraFunctions *gl = ctx.gl();
    if (!gl || !ctx.isCurrent()) return false;
    const bool supportsSparse = QOpenGLContext::currentContext()->hasExtension(
        QByteArrayLiteral("GL_ARB_sparse_texture"));
    ctx.drainGlErrors(); // r1c A29: an earlier, unrelated error is not this check's failure
    GLint previous = 0;
    gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    auto level0Matches = [&](GLuint texture, int internalFormat)
    {
        GLint tw = 0;
        GLint th = 0;
        GLint tf = 0;
        GLint minFilter = 0;
        GLint maxLevel = -1;
        GLint baseLevel = -1;
        GLint border = -1;
        GLint sparse = GL_FALSE;
        gl->glBindTexture(GL_TEXTURE_2D, texture);
        if (supportsSparse)
            gl->glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SPARSE_ARB, &sparse);
        gl->glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
        gl->glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
        gl->glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &tf);
        gl->glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_BORDER, &border);
        gl->glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &minFilter);
        gl->glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &maxLevel);
        gl->glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &baseLevel);
        return textureExtentMatches(tw, th, tf, width, height, internalFormat)
            && sparse == GL_FALSE
            && level0IsTheBaseLevel(baseLevel) // r2b A34
            && level0HasNoBorder(border)       // r2c A39
            && level0OnlyTextureComplete(minFilter, maxLevel);
    };
    // Reconstruction calls this with just its R16 destination. AMaZE
    // render entries independently require a nonzero RGBA destination.
    const bool outOk = outRgba16GlTexture ? level0Matches(outRgba16GlTexture, GL_RGBA16)
                                          : inR16GlTexture != 0;
    const bool inOk = inR16GlTexture == 0 || level0Matches(inR16GlTexture, GL_R16);
    gl->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous));
    if (!ctx.drainGlErrors() || !outOk || !inOk)
    {
        if (reason)
        {
            *reason = QStringLiteral("GL 4.3 compute AMaZE texture extent or format does not match %1x%2")
                          .arg(width)
                          .arg(height);
        }
        return false;
    }
    return true;
}

bool GpuGlComputeAmaze::executeTilePipeline(GpuGlComputeContext &ctx,
                                            int loadKernel,
                                            int width,
                                            int height,
                                            int blackLevel,
                                            const double wbMultipliers[3],
                                            unsigned int outRgba16GlTexture,
                                            unsigned int inR16GlTexture)
{
    QOpenGLExtraFunctions *gl = ctx.gl();
    if (!gl) return false;

    const int tilesX = (width + kTileHalo + kTileStep - 1) / kTileStep;
    const int tilesY = (height + kTileHalo + kTileStep - 1) / kTileStep;
    const int totalTiles = tilesX * tilesY;
    if (totalTiles <= 0) return false;

    if (!ctx.workOk()) return false;
    // A successful allocation alone does not establish that a shader can
    // address the entire block. Each float workspace needs 13 MiB per tile.
    GLint64 maxBlockBytes = 0;
    gl->glGetInteger64v(0x90DE /* GL_MAX_SHADER_STORAGE_BLOCK_SIZE */, &maxBlockBytes);
    int batchCapacity = imin_i(totalTiles, blockLimitedTiles(maxBlockBytes));
    if (!ctx.workOk() || batchCapacity < 1) return false;
#ifdef MLVAPP_GL_RECON_PARITY_PROBE
    batchCapacity = imin_i(batchCapacity, batchLimitForTest);
#endif
    while (batchCapacity > 1 && !ensureWorkspaceBuffers(ctx, batchCapacity))
    {
        // A failed second store can leave the first large allocation live.
        // Release the partial batch before trying a smaller capacity.
        m_wsFloat0.destroy(ctx);
        m_wsFloat1.destroy(ctx);
        m_wsUint.destroy(ctx);
        m_tileGridSsbo.destroy(ctx);
        if (!ctx.workOk()) return false;
        batchCapacity /= 2;
    }
    if (!ensureWorkspaceBuffers(ctx, batchCapacity))
    {
        return false;
    }

    m_wsFloat0.bindBase(ctx, 0);
    m_wsFloat1.bindBase(ctx, 1);
    m_wsUint.bindBase(ctx, 2);
    if (m_inputSsbo.id != 0)
    {
        m_inputSsbo.bindBase(ctx, 3);
    }
    m_tileGridSsbo.bindBase(ctx, 4);

    gl->glBindImageTexture(0, outRgba16GlTexture, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16);
    if (inR16GlTexture != 0)
    {
        gl->glBindImageTexture(1, inR16GlTexture, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R16);
    }

    if (!ctx.workOk()) return false;
    ctx.memoryBarrierImage();
    const double wbR = wbMultipliers[0];
    const double wbG = wbMultipliers[1];
    const double wbB = wbMultipliers[2];

    if (loadKernel != kTileLoadFloat)
    {
        ctx.useProgram(m_programs[loadKernel]);
        setUniform1i(gl, m_programs[loadKernel], "uBlackLevel", blackLevel);
        setUniformDoubleBits(gl, m_programs[loadKernel], "uWbR", wbR);
        setUniformDoubleBits(gl, m_programs[loadKernel], "uWbG", wbG);
        setUniformDoubleBits(gl, m_programs[loadKernel], "uWbB", wbB);
    }
    ctx.useProgram(m_programs[kStoreTileRgba16PostWbUndo]);
    setUniform1i(gl, m_programs[kStoreTileRgba16PostWbUndo], "uBlackLevel", blackLevel);
    setUniformDoubleBits(gl, m_programs[kStoreTileRgba16PostWbUndo], "uWbR", wbR);
    setUniformDoubleBits(gl, m_programs[kStoreTileRgba16PostWbUndo], "uWbG", wbG);
    setUniformDoubleBits(gl, m_programs[kStoreTileRgba16PostWbUndo], "uWbB", wbB);

    const GLuint tileGroupsX = static_cast<GLuint>(kTileSize / 16);
    const GLuint tileGroupsY = static_cast<GLuint>(kTileSize / 16);
    const GLuint clearTileGroupsX = static_cast<GLuint>((kFloatWs0Count + 255) / 256);
    const GLuint clearNyquistGroupsX = static_cast<GLuint>((kHalfTileSamples + 255) / 256);

    for (int tileStart = 0; tileStart < totalTiles; tileStart += batchCapacity)
    {
        const int batchTiles = imin_i(batchCapacity, totalTiles - tileStart);
        const GLuint zGroups = static_cast<GLuint>(batchTiles);
        const int grid[4] = { width, height, tilesX, tileStart };
        if (!ctx.workOk() || !m_tileGridSsbo.upload(ctx, sizeof(grid), grid))
        {
            ctx.useProgram(0);
            return false;
        }

        // Clear tile workspace for all tiles in batch
        ctx.useProgram(m_programs[kClearTile]);
        ctx.dispatchGroups(clearTileGroupsX, 1, zGroups);
        ctx.memoryBarrierSsbo();

        // Load all tiles in batch
        ctx.useProgram(m_programs[loadKernel]);
        ctx.dispatchGroups(tileGroupsX, tileGroupsY, zGroups);
        ctx.memoryBarrierSsbo();

        auto dispatchTile2D = [&](int k)
        {
            ctx.useProgram(m_programs[k]);
            ctx.dispatchGroups(tileGroupsX, tileGroupsY, zGroups);
            ctx.memoryBarrierSsbo();
        };

        dispatchTile2D(kGradients);
        dispatchTile2D(kDiagonalPrecursors);
        dispatchTile2D(kGreenInterpolation);
        dispatchTile2D(kVarianceCandidateFinals);
        dispatchTile2D(kVarianceBuildMaps);

        ctx.useProgram(m_programs[kVarianceHRowPrefix]);
        ctx.dispatchGroups(static_cast<GLuint>(kTileSize), 2, zGroups);
        ctx.memoryBarrierSsbo();

        ctx.useProgram(m_programs[kVarianceVColumnPrefix]);
        ctx.dispatchGroups(static_cast<GLuint>(kTileSize), 2, zGroups);
        ctx.memoryBarrierSsbo();

        dispatchTile2D(kVarianceFinalizePrefix);
        dispatchTile2D(kHvwtAdaptiveWeights);

        ctx.useProgram(m_programs[kClearNyquistScratch]);
        ctx.dispatchGroups(clearNyquistGroupsX, 1, zGroups);
        ctx.memoryBarrierSsbo();

        dispatchTile2D(kNyquistTest);

        ctx.useProgram(m_programs[kNyquistRefineRowPrefix]);
        ctx.dispatchGroups(1, 1, zGroups);
        ctx.memoryBarrierSsbo();

        dispatchTile2D(kNyquistAreaInterpolation);

        ctx.useProgram(m_programs[kGreenPlaneHvwtRefinement]);
        ctx.dispatchGroups(1, 1, zGroups);
        ctx.memoryBarrierSsbo();

        dispatchTile2D(kGreenPlaneAssemblyGrid);
        dispatchTile2D(kNyquistGreenRefinement);
        dispatchTile2D(kDiagonalRbInterpolation);

        ctx.useProgram(m_programs[kPmwtRefinement]);
        ctx.dispatchGroups(1, 1, zGroups);
        ctx.memoryBarrierSsbo();

        dispatchTile2D(kRbintAssemblyGrid);
        dispatchTile2D(kDiagonalGreenCorrection);
        dispatchTile2D(kChrominanceCosetSplit);
        dispatchTile2D(kFancyChrominanceInterpolation);
        dispatchTile2D(kFinalOutputPlanes);

        ctx.useProgram(m_programs[kStoreTileRgba16PostWbUndo]);
        ctx.dispatchGroups(tileGroupsX, tileGroupsY, zGroups);
        ctx.memoryBarrierImage();
        ctx.memoryBarrierSsbo(); // finish the store reads before clearing the next batch
        if (!ctx.workOk())
        {
            ctx.useProgram(0);
            return false;
        }
    }

    ctx.useProgram(0);
    return ctx.workOk();
}

bool GpuGlComputeAmaze::renderPostWbGlTexture(GpuGlComputeContext &ctx,
                                              const float *rawFrame,
                                              unsigned int outRgba16GlTexture,
                                              int width,
                                              int height,
                                              int blackLevel,
                                              const double wbMultipliers[3],
                                              QString *reason,
                                              QString *rendererDescription,
                                              GpuAmazeDebayerBackendTiming *timing)
{
    // r1b A22: a failed attempt never leaves an earlier frame's renderer or timing as its result.
    markGpuTimingUnmeasured(timing);
    if (rendererDescription) rendererDescription->clear();
    if (!rawFrame || outRgba16GlTexture == 0 || !inputGeometryAccepted(width, height)
        || !wbGainsAccepted(wbMultipliers))
    {
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE invalid input");
        return false;
    }
    blackLevel = effectiveBlackLevel(blackLevel);

    if (!ctx.beginWork())
    {
        if (reason) *reason = QStringLiteral("OpenGL compute not ready, failed or suppressed");
        return false;
    }
    if (!ensurePrograms(ctx, reason)) return false;
    if (!texturesMatchRequest(ctx, outRgba16GlTexture, 0, width, height, reason)) return false;

    const size_t inputBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * sizeof(float);
    if (!m_inputSsbo.upload(ctx, inputBytes, rawFrame))
    {
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE input SSBO upload failed");
        return false;
    }

    const bool ok = executeTilePipeline(
        ctx, kTileLoadFloat, width, height, blackLevel, wbMultipliers, outRgba16GlTexture, 0);
    if (!ok)
    {
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE tile dispatch failed");
        return false;
    }

    if (rendererDescription)
    {
        *rendererDescription = QStringLiteral("OpenGL 4.3 Compute AMaZE (%1)").arg(ctx.rendererDescription());
    }
    markGpuTimingUnmeasured(timing);
    if (reason) reason->clear();
    return true;
}

bool GpuGlComputeAmaze::renderPostWbGlTextureFromR16GlTexture(GpuGlComputeContext &ctx,
                                                              unsigned int inR16GlTexture,
                                                              unsigned int outRgba16GlTexture,
                                                              int width,
                                                              int height,
                                                              int blackLevel,
                                                              const double wbMultipliers[3],
                                                              QString *reason,
                                                              QString *rendererDescription,
                                                              GpuAmazeDebayerBackendTiming *timing)
{
    markGpuTimingUnmeasured(timing);
    if (rendererDescription) rendererDescription->clear();
    if (inR16GlTexture == 0 || outRgba16GlTexture == 0 || !inputGeometryAccepted(width, height)
        || !wbGainsAccepted(wbMultipliers))
    {
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE invalid R16 texture input");
        return false;
    }
    blackLevel = effectiveBlackLevel(blackLevel);

    if (!ctx.beginWork())
    {
        if (reason) *reason = QStringLiteral("OpenGL compute not ready, failed or suppressed");
        return false;
    }
    if (!ensurePrograms(ctx, reason)) return false;
    if (!texturesMatchRequest(ctx, outRgba16GlTexture, inR16GlTexture, width, height, reason)) return false;

    const bool ok = executeTilePipeline(
        ctx, kTileLoadBayer16ImagePostWb, width, height, blackLevel, wbMultipliers, outRgba16GlTexture, inR16GlTexture);
    if (!ok)
    {
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE R16 tile dispatch failed");
        return false;
    }

    if (rendererDescription)
    {
        *rendererDescription = QStringLiteral("OpenGL 4.3 Compute AMaZE (%1)").arg(ctx.rendererDescription());
    }
    markGpuTimingUnmeasured(timing);
    if (reason) reason->clear();
    return true;
}

bool GpuGlComputeAmaze::renderPostWbGlTextureFromBayer16(GpuGlComputeContext &ctx,
                                                         const uint16_t *bayer16,
                                                         unsigned int outRgba16GlTexture,
                                                         int width,
                                                         int height,
                                                         int blackLevel,
                                                         const double wbMultipliers[3],
                                                         QString *reason,
                                                         QString *rendererDescription,
                                                         GpuAmazeDebayerBackendTiming *timing)
{
    markGpuTimingUnmeasured(timing);
    if (rendererDescription) rendererDescription->clear();
    if (!bayer16 || outRgba16GlTexture == 0 || !inputGeometryAccepted(width, height)
        || !wbGainsAccepted(wbMultipliers))
    {
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE invalid Bayer16 input");
        return false;
    }
    blackLevel = effectiveBlackLevel(blackLevel);

    if (!ctx.beginWork())
    {
        if (reason) *reason = QStringLiteral("OpenGL compute not ready, failed or suppressed");
        return false;
    }
    if (!ensurePrograms(ctx, reason)) return false;
    if (!texturesMatchRequest(ctx, outRgba16GlTexture, 0, width, height, reason)) return false;

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t uintCount = (pixelCount + 1u) / 2u;
    if (!m_inputSsbo.ensureAllocated(ctx, uintCount * sizeof(uint32_t))
        || !m_inputSsbo.upload(ctx, pixelCount * sizeof(uint16_t), bayer16))
    {
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE Bayer16 SSBO upload failed");
        return false;
    }

    const bool ok = executeTilePipeline(
        ctx, kTileLoadBayer16SsboPostWb, width, height, blackLevel, wbMultipliers, outRgba16GlTexture, 0);
    if (!ok)
    {
        if (reason) *reason = QStringLiteral("GL 4.3 compute AMaZE Bayer16 tile dispatch failed");
        return false;
    }

    if (rendererDescription)
    {
        *rendererDescription = QStringLiteral("OpenGL 4.3 Compute AMaZE (%1)").arg(ctx.rendererDescription());
    }
    markGpuTimingUnmeasured(timing);
    if (reason) reason->clear();
    return true;
}
