/*!
 * \file GpuGlComputeRecon.cpp
 * \brief OpenGL 4.3+ Compute Shader Dual-ISO reconstruction pipeline.
 */
#include "GpuGlComputeRecon.h"
#include "GpuGlComputeAmaze.h"
#include <string>

#include <QElapsedTimer>

#include <cmath>
#include <cstring>

#ifndef GL_WRITE_ONLY
#define GL_WRITE_ONLY 0x88B9
#endif
#ifndef GL_R16
#define GL_R16 0x822A
#endif
#ifndef GL_COPY_READ_BUFFER
#define GL_COPY_READ_BUFFER 0x8F36
#endif
#ifndef GL_COPY_WRITE_BUFFER
#define GL_COPY_WRITE_BUFFER 0x8F37
#endif

namespace
{

constexpr int kEvResolution = 65536;
constexpr int kEv2RawOrigin = 10 * kEvResolution;
constexpr int kMinReconWidth = 16;
constexpr int kMinReconHeight = 16;

const char kGlslReconCommonHeader[] = R"GLSL(
#version 430
#define EV_RESOLUTION 65536
#define EV2RAW_ORIGIN 655360
#define ALIAS_MAP_MAX 15000
#define HOST_FULLRES_THR 0.8

int icoerce(int x, int lo, int hi)
{
    return max(min(x, hi), lo);
}

int iabs_(int a)
{
    return a > 0 ? a : -a;
}

int mean2_noerr(int a, int b, int white_ev)
{
    if (a >= white_ev || b >= white_ev) return white_ev;
    return (a + b) / 2;
}

int mean3_noerr(int a, int b, int c, int white_ev)
{
    int m = (a + b + c) / 3;
    if (a >= white_ev || b >= white_ev || c >= white_ev) return max(m, white_ev);
    return m;
}
)GLSL";

const char *kSrcPromoteMatch = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) readonly  buffer InBayer14 { uint inBuf[]; };
layout(std430, binding = 1) writeonly buffer Raw32Buf  { uint raw32[]; };
layout(std430, binding = 2) writeonly buffer AliasBuf  { uint aliasMap[]; };
layout(std430, binding = 3) writeonly buffer OverBuf   { uint overMap[]; };
layout(std430, binding = 4) writeonly buffer OverAux   { uint overAux[]; };

uniform int uW;
uniform int uH;
uniform int uBlack;
uniform int uBlackDelta20;
uniform uvec2 uFactorBits;
uniform ivec4 uIsBright;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;

    uint i = uint(x) + uint(y) * uint(uW);
    uint packedWord = inBuf[i >> 1u];
    uint inVal = (packedWord >> ((i & 1u) * 16u)) & 0xFFFFu;
    int p = int((inVal << 6u) & 0xFFFFFu);
    if (p != 0)
    {
        const double factor = packDouble2x32(uFactorBits);
        int br = (y & 3) == 0 ? uIsBright.x :
                 (y & 3) == 1 ? uIsBright.y :
                 (y & 3) == 2 ? uIsBright.z : uIsBright.w;
        if (br != 0)
        {
            precise double matched = double(p - uBlack + uBlackDelta20) * factor + double(uBlack);
            p = int(matched);
        }
        else
        {
            precise double matched = double(p - uBlackDelta20) + double(uBlackDelta20) * factor;
            p = int(matched);
        }
    }
    raw32[i] = uint(icoerce(p, 0, 0xFFFFF));
    aliasMap[i] = 0u;
    overMap[i] = 0u;
    overAux[i] = 0u;
}
)GLSL";

const char *kSrcMean23 = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) readonly  buffer Raw32Buf  { uint raw32[]; };
layout(std430, binding = 1) writeonly buffer DarkBuf   { uint darkBuf[]; };
layout(std430, binding = 2) writeonly buffer BrightBuf { uint brightBuf[]; };
layout(std430, binding = 3) readonly  buffer Raw2EvBuf { int  raw2ev[]; };
layout(std430, binding = 4) readonly  buffer Ev2RawBuf { int  ev2raw[]; };

uniform int uW;
uniform int uH;
uniform int uWhite;
uniform int uWhiteDarkened;
uniform ivec4 uIsBright;

int isBrightRow(int y)
{
    int m = y & 3;
    return m == 0 ? uIsBright.x :
           m == 1 ? uIsBright.y :
           m == 2 ? uIsBright.z : uIsBright.w;
}

uint ev2rawAt(int ev)
{
    int c = icoerce(ev, -10 * EV_RESOLUTION, 14 * EV_RESOLUTION - 1);
    return uint(ev2raw[EV2RAW_ORIGIN + c]);
}

void main()
{
    int xi = int(gl_GlobalInvocationID.x);
    int y  = int(gl_GlobalInvocationID.y);
    if (y < 2 || y >= uH - 2) return;
    int x = 2 + 2 * xi;
    if (x >= uW - 3) return;

    int brightRow = isBrightRow(y);
    int rowOff = y * uW;
    int ym2Off = (y - 2) * uW;
    int yp2Off = (y + 2) * uW;
    bool isRg = ((y & 1) == 0);
    int rowWhiteEv = raw2ev[brightRow != 0 ? uWhite : uWhiteDarkened];
    int s = (isBrightRow(y) == isBrightRow(y + 1)) ? -1 : 1;
    int ysOff = (y + s) * uW;
    int yfarOff = (y - 2 * s) * uW;

    uint n0 = raw32[rowOff + x];
    uint n1 = raw32[rowOff + x + 1];
    uint i0 = 0u;
    uint i1 = 0u;
    if (isRg)
    {
        int ri = mean2_noerr(raw2ev[raw32[ym2Off + x]], raw2ev[raw32[yp2Off + x]], rowWhiteEv);
        int gi = mean3_noerr(raw2ev[raw32[ysOff + x + 2]], raw2ev[raw32[ysOff + x]], raw2ev[raw32[yfarOff + x + 1]], rowWhiteEv);
        i0 = ev2rawAt(ri);
        i1 = ev2rawAt(gi);
    }
    else
    {
        int bi = mean2_noerr(raw2ev[raw32[ym2Off + x + 1]], raw2ev[raw32[yp2Off + x + 1]], rowWhiteEv);
        int gi = mean3_noerr(raw2ev[raw32[ysOff + x + 1]], raw2ev[raw32[ysOff + x - 1]], raw2ev[raw32[yfarOff + x]], rowWhiteEv);
        i0 = ev2rawAt(gi);
        i1 = ev2rawAt(bi);
    }

    if (brightRow != 0)
    {
        brightBuf[rowOff + x]     = n0;
        brightBuf[rowOff + x + 1] = n1;
        darkBuf[rowOff + x]       = i0;
        darkBuf[rowOff + x + 1]   = i1;
    }
    else
    {
        darkBuf[rowOff + x]       = n0;
        darkBuf[rowOff + x + 1]   = n1;
        brightBuf[rowOff + x]     = i0;
        brightBuf[rowOff + x + 1] = i1;
    }
}
)GLSL";

const char *kSrcBorderTopRows = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) readonly  buffer Raw32Buf  { uint raw32[]; };
layout(std430, binding = 1) writeonly buffer DarkBuf   { uint darkBuf[]; };
layout(std430, binding = 2) writeonly buffer BrightBuf { uint brightBuf[]; };

uniform int uW;
uniform int uH;
uniform ivec4 uIsBright;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= 3) return;
    int m = y & 3;
    int br = m == 0 ? uIsBright.x : (m == 1 ? uIsBright.y : (m == 2 ? uIsBright.z : uIsBright.w));
    uint natVal = raw32[x + y * uW];
    uint intVal = raw32[x + (y + 2) * uW];
    if (br != 0)
    {
        brightBuf[x + y * uW] = natVal;
        darkBuf[x + y * uW]   = intVal;
    }
    else
    {
        darkBuf[x + y * uW]   = natVal;
        brightBuf[x + y * uW] = intVal;
    }
}
)GLSL";

const char *kSrcBorderBotRows = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) readonly  buffer Raw32Buf  { uint raw32[]; };
layout(std430, binding = 1) writeonly buffer DarkBuf   { uint darkBuf[]; };
layout(std430, binding = 2) writeonly buffer BrightBuf { uint brightBuf[]; };

uniform int uW;
uniform int uH;
uniform ivec4 uIsBright;

void main()
{
    int x  = int(gl_GlobalInvocationID.x);
    int yy = int(gl_GlobalInvocationID.y);
    if (x >= uW || yy >= 4) return;
    int y = uH - 4 + yy;
    int m = y & 3;
    int br = m == 0 ? uIsBright.x : (m == 1 ? uIsBright.y : (m == 2 ? uIsBright.z : uIsBright.w));
    uint natVal = raw32[x + y * uW];
    uint intVal = raw32[x + (y - 2) * uW];
    if (br != 0)
    {
        brightBuf[x + y * uW] = natVal;
        darkBuf[x + y * uW]   = intVal;
    }
    else
    {
        darkBuf[x + y * uW]   = natVal;
        brightBuf[x + y * uW] = intVal;
    }
}
)GLSL";

const char *kSrcBorderCols = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) readonly  buffer Raw32Buf  { uint raw32[]; };
layout(std430, binding = 1) writeonly buffer DarkBuf   { uint darkBuf[]; };
layout(std430, binding = 2) writeonly buffer BrightBuf { uint brightBuf[]; };

uniform int uW;
uniform int uH;
uniform ivec4 uIsBright;

void main()
{
    if (gl_GlobalInvocationID.x != 0u) return;
    int y = int(gl_GlobalInvocationID.y);
    if (y < 2 || y >= uH) return;
    int m = y & 3;
    int br = m == 0 ? uIsBright.x : (m == 1 ? uIsBright.y : (m == 2 ? uIsBright.z : uIsBright.w));
    for (int x = 0; x < 2; ++x)
    {
        uint natVal = raw32[x + y * uW];
        uint intVal = raw32[x + (y - 2) * uW];
        if (br != 0)
        {
            brightBuf[x + y * uW] = natVal;
            darkBuf[x + y * uW]   = intVal;
        }
        else
        {
            darkBuf[x + y * uW]   = natVal;
            brightBuf[x + y * uW] = intVal;
        }
    }
    for (int x = uW - 3; x < uW; ++x)
    {
        uint natVal = raw32[(x - 2) + y * uW];
        uint intVal = raw32[(x - 2) + (y - 2) * uW];
        if (br != 0)
        {
            brightBuf[x + y * uW] = natVal;
            darkBuf[x + y * uW]   = intVal;
        }
        else
        {
            darkBuf[x + y * uW]   = natVal;
            brightBuf[x + y * uW] = intVal;
        }
    }
}
)GLSL";

const char *kSrcChromaSmooth2x2 = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) readonly  buffer InpBuf    { uint inp[]; };
layout(std430, binding = 1) writeonly buffer OutBuf    { uint outBuf[]; };
layout(std430, binding = 2) readonly  buffer Raw2EvBuf { int  raw2ev[]; };
layout(std430, binding = 3) readonly  buffer Ev2RawBuf { int  ev2raw[]; };

uniform int uW;
uniform int uH;
uniform int uWhiteLevel;
uniform int uBlack;

int chroma_med5(int a0, int a1, int a2, int a3, int a4)
{
    int lo, hi;
    lo = min(a0, a1); hi = max(a0, a1); a0 = lo; a1 = hi;
    lo = min(a3, a4); hi = max(a3, a4); a3 = lo; a4 = hi;
    lo = min(a0, a3); hi = max(a0, a3); a0 = lo; a3 = hi;
    lo = min(a1, a4); hi = max(a1, a4); a1 = lo; a4 = hi;
    lo = min(a1, a2); hi = max(a1, a2); a1 = lo; a2 = hi;
    lo = min(a2, a3); hi = max(a2, a3); a2 = lo; a3 = hi;
    lo = min(a1, a2); hi = max(a1, a2); a1 = lo; a2 = hi;
    return a2;
}

uint chroma_ev2raw(int ev)
{
    int c = icoerce(ev, -10 * EV_RESOLUTION, 14 * EV_RESOLUTION - 1);
    return uint(ev2raw[EV2RAW_ORIGIN + c]);
}

void sample_h(int r0, int r1, int x0, inout int eh, out int mr, out int mb)
{
    int rr = raw2ev[inp[r0 + x0]];
    int bb = raw2ev[inp[r1 + x0 + 1]];
    int g1 = raw2ev[inp[r0 + x0 + 1]];
    int g2 = raw2ev[inp[r1 + x0]];
    int g3 = raw2ev[inp[r0 + x0 - 1]];
    int g5 = raw2ev[inp[r1 + x0 + 2]];
    int gr = (g1 + g3) / 2;
    int gb = (g2 + g5) / 2;
    eh += iabs_(g1 - g3) + iabs_(g2 - g5);
    mr = rr - gr;
    mb = bb - gb;
}

void sample_v(int r0, int r1, int rm1, int rp2, int x0, inout int ev, out int mr, out int mb)
{
    int rr = raw2ev[inp[r0 + x0]];
    int bb = raw2ev[inp[r1 + x0 + 1]];
    int g1 = raw2ev[inp[r0 + x0 + 1]];
    int g2 = raw2ev[inp[r1 + x0]];
    int g4 = raw2ev[inp[rm1 + x0]];
    int g6 = raw2ev[inp[rp2 + x0 + 1]];
    int gr = (g2 + g4) / 2;
    int gb = (g1 + g6) / 2;
    ev += iabs_(g2 - g4) + iabs_(g1 - g6);
    mr = rr - gr;
    mb = bb - gb;
}

void main()
{
    int x = 4 + 2 * int(gl_GlobalInvocationID.x);
    int y = 4 + 2 * int(gl_GlobalInvocationID.y);
    if (x >= uW - 4 || y >= uH - 5) return;

    int row_ym3 = (y - 3) * uW;
    int row_ym2 = (y - 2) * uW;
    int row_ym1 = (y - 1) * uW;
    int row_y   = y * uW;
    int row_yp1 = (y + 1) * uW;
    int row_yp2 = (y + 2) * uW;
    int row_yp3 = (y + 3) * uW;
    int row_yp4 = (y + 4) * uW;

    int r0 = int(inp[row_y + x]);
    int b0 = int(inp[row_yp1 + x + 1]);
    uint whiteU = uint(uWhiteLevel);
    bool writeR = uint(r0) < whiteU;
    bool writeB = uint(b0) < whiteU;
    if (!writeR && !writeB) return;

    int mr0, mr1, mr2, mr3, mr4;
    int mb0, mb1, mb2, mb3, mb4;
    int eh = 0;
    int ev = 0;

    sample_h(row_y,   row_yp1, x - 2, eh, mr0, mb0);
    sample_h(row_ym2, row_ym1, x,     eh, mr1, mb1);
    sample_h(row_y,   row_yp1, x,     eh, mr2, mb2);
    sample_h(row_yp2, row_yp3, x,     eh, mr3, mb3);
    sample_h(row_y,   row_yp1, x + 2, eh, mr4, mb4);
    int drh = chroma_med5(mr0, mr1, mr2, mr3, mr4);
    int dbh = chroma_med5(mb0, mb1, mb2, mb3, mb4);

    sample_v(row_y,   row_yp1, row_ym1, row_yp2, x - 2, ev, mr0, mb0);
    sample_v(row_ym2, row_ym1, row_ym3, row_y,   x,     ev, mr1, mb1);
    sample_v(row_y,   row_yp1, row_ym1, row_yp2, x,     ev, mr2, mb2);
    sample_v(row_yp2, row_yp3, row_yp1, row_yp4, x,     ev, mr3, mb3);
    sample_v(row_y,   row_yp1, row_ym1, row_yp2, x + 2, ev, mr4, mb4);
    int drv = chroma_med5(mr0, mr1, mr2, mr3, mr4);
    int dbv = chroma_med5(mb0, mb1, mb2, mb3, mb4);

    int g1 = raw2ev[inp[row_y + x + 1]];
    int g2 = raw2ev[inp[row_yp1 + x]];
    int g3 = raw2ev[inp[row_y + x - 1]];
    int g4 = raw2ev[inp[row_ym1 + x]];
    int g5 = raw2ev[inp[row_yp1 + x + 2]];
    int g6 = raw2ev[inp[row_yp2 + x + 1]];

    int grv = (g2 + g4) / 2;
    int grh = (g1 + g3) / 2;
    int gbv = (g1 + g6) / 2;
    int gbh = (g2 + g5) / 2;
    bool chooseEvLtEh = (ev < eh);
    int dr = chooseEvLtEh ? drv : drh;
    int db = chooseEvLtEh ? dbv : dbh;

    int directionEvThr = 64;
    int blackThr = uBlack + 64 * 64;
    bool useAverage =
        (r0 < blackThr) ||
        (b0 < blackThr) ||
        (iabs_(drv - drh) < directionEvThr) ||
        (iabs_(grv - grh) < directionEvThr) ||
        (iabs_(gbv - gbh) < directionEvThr);

    int gr = 0;
    int gb = 0;
    if (useAverage)
    {
        if (writeR)
        {
            dr = (drv + drh) / 2;
            gr = (g1 + g2 + g3 + g4) / 4;
        }
        if (writeB)
        {
            db = (dbv + dbh) / 2;
            gb = (g1 + g2 + g5 + g6) / 4;
        }
    }
    else if (chooseEvLtEh)
    {
        if (writeR) gr = grv;
        if (writeB) gb = gbv;
    }
    else
    {
        if (writeR) gr = grh;
        if (writeB) gb = gbh;
    }

    if (writeR) outBuf[row_y + x]       = chroma_ev2raw(gr + dr);
    if (writeB) outBuf[row_yp1 + x + 1] = chroma_ev2raw(gb + db);
}
)GLSL";

const char *kSrcFullres = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer FullresBuf { uint fullres[]; };
layout(std430, binding = 1) readonly  buffer DarkBuf    { uint darkBuf[]; };
layout(std430, binding = 2) readonly  buffer BrightBuf  { uint brightBuf[]; };

uniform int uW;
uniform int uH;
uniform int uWhiteDarkened;
uniform ivec4 uIsBright;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    uint i = uint(x) + uint(y) * uint(uW);
    int m = y & 3;
    int br = m == 0 ? uIsBright.x : (m == 1 ? uIsBright.y : (m == 2 ? uIsBright.z : uIsBright.w));
    if (br != 0)
    {
        uint f = brightBuf[i];
        fullres[i] = (f < uint(uWhiteDarkened)) ? f : max(f, darkBuf[i]);
    }
    else
    {
        fullres[i] = darkBuf[i];
    }
}
)GLSL";

const char *kSrcFullresPhaseBalance = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer FullresBuf { uint fullres[]; };
layout(std430, binding = 1) readonly  buffer DarkBuf    { uint darkBuf[]; };
layout(std430, binding = 2) readonly  buffer BrightBuf  { uint brightBuf[]; };
layout(std430, binding = 3) readonly  buffer Raw2EvBuf  { int  raw2ev[]; };
layout(std430, binding = 4) readonly  buffer Ev2RawBuf  { int  ev2raw[]; };

uniform int uW;
uniform int uH;
uniform int uWhiteDarkened;
uniform ivec4 uIsBright;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    uint i = uint(x) + uint(y) * uint(uW);
    int m = y & 3;
    int br = m == 0 ? uIsBright.x : (m == 1 ? uIsBright.y : (m == 2 ? uIsBright.z : uIsBright.w));
    uint natVal = (br != 0) ? brightBuf[i] : darkBuf[i];
    uint oppVal = (br != 0) ? darkBuf[i]   : brightBuf[i];

    if (brightBuf[i] >= uint(uWhiteDarkened))
    {
        fullres[i] = (br != 0) ? max(natVal, oppVal) : natVal;
        return;
    }

    int natWeight = 1;
    int oppWeight = (((x ^ y) & 1) != 0) ? 3 : 1;
    int denom = natWeight + oppWeight;
    int evNat = raw2ev[min(natVal, 0xFFFFFu)];
    int evOpp = raw2ev[min(oppVal, 0xFFFFFu)];
    int ev = (evNat * natWeight + evOpp * oppWeight + denom / 2) / denom;
    ev = icoerce(ev, -10 * EV_RESOLUTION, 14 * EV_RESOLUTION - 1);
    fullres[i] = uint(ev2raw[EV2RAW_ORIGIN + ev]);
}
)GLSL";

const char *kSrcMixHalfres = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer HalfresBuf  { uint  halfres[]; };
layout(std430, binding = 1) readonly  buffer BrightBuf   { uint  brightBuf[]; };
layout(std430, binding = 2) readonly  buffer DarkBuf     { uint  darkBuf[]; };
layout(std430, binding = 3) readonly  buffer Raw2EvBuf   { int   raw2ev[]; };
layout(std430, binding = 4) readonly  buffer Ev2RawBuf   { int   ev2raw[]; };
layout(std430, binding = 5) readonly  buffer MixCurveBuf { float mixCurve[]; };

uniform int uW;
uniform int uH;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    uint i = uint(x) + uint(y) * uint(uW);

    uint b = brightBuf[i];
    uint d = darkBuf[i];
    int bev = raw2ev[min(b, 0xFFFFFu)];
    int dev = raw2ev[min(d, 0xFFFFFu)];
    float k = clamp(mixCurve[b & 0xFFFFFu], 0.0, 1.0);
    int mixed = int(float(bev) * (1.0 - k) + float(dev) * k);
    mixed = icoerce(mixed, -10 * EV_RESOLUTION, 14 * EV_RESOLUTION - 1);
    halfres[i] = uint(ev2raw[EV2RAW_ORIGIN + mixed]);
}
)GLSL";

const char *kSrcAliasInit = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer AliasBuf     { uint  aliasMap[]; };
layout(std430, binding = 1) readonly  buffer FullresSmBuf { uint  fullresSmooth[]; };
layout(std430, binding = 2) readonly  buffer HalfresSmBuf { uint  halfresSmooth[]; };
layout(std430, binding = 3) readonly  buffer BrightBuf    { uint  brightBuf[]; };
layout(std430, binding = 4) readonly  buffer Raw2EvBuf    { int   raw2ev[]; };
layout(std430, binding = 5) readonly  buffer FullresCurve { float fullresCurve[]; };

uniform int uW;
uniform int uH;
uniform int uDarkNoise;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    uint i = uint(x) + uint(y) * uint(uW);

    if (fullresCurve[brightBuf[i] & 0xFFFFFu] > HOST_FULLRES_THR) return;
    int f  = int(fullresSmooth[i]);
    int hh = int(halfresSmooth[i]);
    int fe = raw2ev[min(uint(f), 0xFFFFFu)];
    int he = raw2ev[min(uint(hh), 0xFFFFFu)];
    int eLin = max(iabs_(f - hh) - (uDarkNoise * 3) / 2, 0);
    int eLog = iabs_(fe - he);
    aliasMap[i] = uint(min(min(eLin / 2, eLog / 16), 65530));
}
)GLSL";

const char *kSrcAliasRank = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) readonly  buffer AliasBuf     { uint  aliasMap[]; };
layout(std430, binding = 1) writeonly buffer AliasAuxBuf  { uint  aliasAux[]; };
layout(std430, binding = 2) readonly  buffer BrightBuf    { uint  brightBuf[]; };
layout(std430, binding = 3) readonly  buffer FullresCurve { float fullresCurve[]; };

uniform int uW;
uniform int uH;

void top5Update(uint av, inout uint b0, inout uint b1, inout uint b2, inout uint b3, inout uint b4)
{
    if (av > b4)
    {
        if (av > b3)
        {
            b4 = b3;
            if (av > b2)
            {
                b3 = b2;
                if (av > b1)
                {
                    b2 = b1;
                    if (av > b0) { b1 = b0; b0 = av; }
                    else { b1 = av; }
                }
                else { b2 = av; }
            }
            else { b3 = av; }
        }
        else { b4 = av; }
    }
}

void main()
{
    int x = 6 + int(gl_GlobalInvocationID.x);
    int y = 6 + int(gl_GlobalInvocationID.y);
    if (x >= uW - 6 || y >= uH - 6) return;
    if (fullresCurve[brightBuf[x + y * uW] & 0xFFFFFu] > HOST_FULLRES_THR) return;

    uint b0 = 0u, b1 = 0u, b2 = 0u, b3 = 0u, b4 = 0u;
    int ym6 = (y - 6) * uW;
    int ym4 = (y - 4) * uW;
    int ym2 = (y - 2) * uW;
    int y0  = y * uW;
    int yp2 = (y + 2) * uW;
    int yp4 = (y + 4) * uW;
    int yp6 = (y + 6) * uW;

    top5Update(aliasMap[ym6 + x - 2], b0, b1, b2, b3, b4);
    top5Update(aliasMap[ym6 + x],     b0, b1, b2, b3, b4);
    top5Update(aliasMap[ym6 + x + 2], b0, b1, b2, b3, b4);

    top5Update(aliasMap[ym4 + x - 4], b0, b1, b2, b3, b4);
    top5Update(aliasMap[ym4 + x - 2], b0, b1, b2, b3, b4);
    top5Update(aliasMap[ym4 + x],     b0, b1, b2, b3, b4);
    top5Update(aliasMap[ym4 + x + 2], b0, b1, b2, b3, b4);
    top5Update(aliasMap[ym4 + x + 4], b0, b1, b2, b3, b4);

    for (int dx = -6; dx <= 6; dx += 2) top5Update(aliasMap[ym2 + x + dx], b0, b1, b2, b3, b4);
    for (int dx = -6; dx <= 6; dx += 2) top5Update(aliasMap[y0  + x + dx], b0, b1, b2, b3, b4);
    for (int dx = -6; dx <= 6; dx += 2) top5Update(aliasMap[yp2 + x + dx], b0, b1, b2, b3, b4);

    top5Update(aliasMap[yp4 + x - 4], b0, b1, b2, b3, b4);
    top5Update(aliasMap[yp4 + x - 2], b0, b1, b2, b3, b4);
    top5Update(aliasMap[yp4 + x],     b0, b1, b2, b3, b4);
    top5Update(aliasMap[yp4 + x + 2], b0, b1, b2, b3, b4);
    top5Update(aliasMap[yp4 + x + 4], b0, b1, b2, b3, b4);

    top5Update(aliasMap[yp6 + x - 2], b0, b1, b2, b3, b4);
    top5Update(aliasMap[yp6 + x],     b0, b1, b2, b3, b4);
    top5Update(aliasMap[yp6 + x + 2], b0, b1, b2, b3, b4);

    aliasAux[x + y * uW] = b4;
}
)GLSL";

const char *kSrcAliasGauss = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer AliasBuf     { uint  aliasMap[]; };
layout(std430, binding = 1) readonly  buffer AliasAuxBuf  { uint  aliasAux[]; };
layout(std430, binding = 2) readonly  buffer BrightBuf    { uint  brightBuf[]; };
layout(std430, binding = 3) readonly  buffer FullresCurve { float fullresCurve[]; };

uniform int uW;
uniform int uH;

int ax(int x, int y, int dx, int dy)
{
    return int(aliasAux[(x + dx) + (y + dy) * uW]);
}

void main()
{
    int x = 6 + int(gl_GlobalInvocationID.x);
    int y = 6 + int(gl_GlobalInvocationID.y);
    if (x >= uW - 6 || y >= uH - 6) return;
    if (fullresCurve[brightBuf[x + y * uW] & 0xFFFFFu] > HOST_FULLRES_THR) return;

    int c = ax(x, y, 0, 0)
        + (ax(x, y, 0, -2) + ax(x, y, -2, 0) + ax(x, y, 2, 0) + ax(x, y, 0, 2)) * 820 / 1024
        + (ax(x, y, -2, -2) + ax(x, y, 2, -2) + ax(x, y, -2, 2) + ax(x, y, 2, 2)) * 657 / 1024
        + (ax(x, y, 0, -2) + ax(x, y, -2, 0) + ax(x, y, 2, 0) + ax(x, y, 0, 2)) * 421 / 1024
        + (ax(x, y, -2, -2) + ax(x, y, 2, -2) + ax(x, y, -2, -2) + ax(x, y, 2, -2)
         + ax(x, y, -2, 2) + ax(x, y, 2, 2) + ax(x, y, -2, 2) + ax(x, y, 2, 2)) * 337 / 1024
        + (ax(x, y, -2, -2) + ax(x, y, 2, -2) + ax(x, y, -2, 2) + ax(x, y, 2, 2)) * 173 / 1024
        + (ax(x, y, 0, -6) + ax(x, y, -6, 0) + ax(x, y, 6, 0) + ax(x, y, 0, 6)) * 139 / 1024
        + (ax(x, y, -2, -6) + ax(x, y, 2, -6) + ax(x, y, -6, -2) + ax(x, y, 6, -2)
         + ax(x, y, -6, 2) + ax(x, y, 6, 2) + ax(x, y, -2, 6) + ax(x, y, 2, 6)) * 111 / 1024
        + (ax(x, y, -2, -6) + ax(x, y, 2, -6) + ax(x, y, -6, -2) + ax(x, y, 6, -2)
         + ax(x, y, -6, 2) + ax(x, y, 6, 2) + ax(x, y, -2, 6) + ax(x, y, 2, 6)) * 57 / 1024;
    aliasMap[x + y * uW] = uint(min(c, 0xFFFF));
}
)GLSL";

const char *kSrcAliasGray = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) buffer AliasBuf { uint aliasMap[]; };

uniform int uW;
uniform int uH;

void main()
{
    int x = 2 + 2 * int(gl_GlobalInvocationID.x);
    int y = 2 + 2 * int(gl_GlobalInvocationID.y);
    if (x >= uW - 2 || y >= uH - 2) return;

    int a = int(aliasMap[x     + y * uW]);
    int b = int(aliasMap[x + 1 + y * uW]);
    int c = int(aliasMap[x     + (y + 1) * uW]);
    int d = int(aliasMap[x + 1 + (y + 1) * uW]);
    int C = min(max(max(a, b), max(c, d)), ALIAS_MAP_MAX);
    aliasMap[x     + y * uW]       = uint(C);
    aliasMap[x + 1 + y * uW]       = uint(C);
    aliasMap[x     + (y + 1) * uW] = uint(C);
    aliasMap[x + 1 + (y + 1) * uW] = uint(C);
}
)GLSL";

const char *kSrcOverMark = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer OverAuxBuf { uint overAux[]; };
layout(std430, binding = 1) readonly  buffer BrightBuf  { uint brightBuf[]; };
layout(std430, binding = 2) readonly  buffer DarkBuf    { uint darkBuf[]; };

uniform int uW;
uniform int uH;
uniform int uWhite;
uniform int uWhiteDarkened;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    uint i = uint(x) + uint(y) * uint(uW);
    overAux[i] = (brightBuf[i] >= uint(uWhiteDarkened) || darkBuf[i] >= uint(uWhite)) ? 100u : 0u;
}
)GLSL";

const char *kSrcOverBorderCopy = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer OverBuf    { uint overMap[]; };
layout(std430, binding = 1) readonly  buffer OverAuxBuf { uint overAux[]; };

uniform int uW;
uniform int uH;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    if (y < 3 || y >= uH - 3 || x < 3 || x >= uW - 3)
    {
        uint i = uint(x) + uint(y) * uint(uW);
        overMap[i] = overAux[i];
    }
}
)GLSL";

const char *kSrcOverBlur = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer OverBuf    { uint overMap[]; };
layout(std430, binding = 1) readonly  buffer OverAuxBuf { uint overAux[]; };

uniform int uW;
uniform int uH;

int ox(int x, int y, int dx, int dy)
{
    return int(overAux[(x + dx) + (y + dy) * uW]);
}

void main()
{
    int x = 3 + int(gl_GlobalInvocationID.x);
    int y = 3 + int(gl_GlobalInvocationID.y);
    if (x >= uW - 3 || y >= uH - 3) return;
    int v = ox(x, y, 0, 0)
        + (ox(x, y, 0, -1) + ox(x, y, -1, 0) + ox(x, y, 1, 0) + ox(x, y, 0, 1)) * 820 / 1024
        + (ox(x, y, -1, -1) + ox(x, y, 1, -1) + ox(x, y, -1, 1) + ox(x, y, 1, 1)) * 657 / 1024;
    overMap[x + y * uW] = uint(v);
}
)GLSL";

const char *kSrcFinalBlend = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(std430, binding = 0) writeonly buffer Raw32Buf       { uint  raw32[]; };
layout(std430, binding = 1) readonly  buffer BrightBuf      { uint  brightBuf[]; };
layout(std430, binding = 2) readonly  buffer HalfresSmBuf   { uint  halfresSmooth[]; };
layout(std430, binding = 3) readonly  buffer FullresBuf     { uint  fullres[]; };
layout(std430, binding = 4) readonly  buffer FullresSmBuf   { uint  fullresSmooth[]; };
layout(std430, binding = 5) readonly  buffer DarkBuf        { uint  darkBuf[]; };
layout(std430, binding = 6) readonly  buffer OverBuf        { uint  overMap[]; };
layout(std430, binding = 7) readonly  buffer AliasBuf       { uint  aliasMap[]; };
layout(std430, binding = 8) readonly  buffer Raw2EvBuf      { int   raw2ev[]; };
layout(std430, binding = 9) readonly  buffer Ev2RawBuf      { int   ev2raw[]; };
layout(std430, binding = 10) readonly buffer FullresCurve   { float fullresCurve[]; };

uniform int uW;
uniform int uH;
uniform int uBlack;
uniform int uDarkNoise;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    uint i = uint(x) + uint(y) * uint(uW);

    uint b   = brightBuf[i];
    uint hr  = halfresSmooth[i];
    uint fr  = fullres[i];
    uint frs = fullresSmooth[i];
    int hrev  = raw2ev[min(hr, 0xFFFFFu)];
    int frev  = raw2ev[min(fr, 0xFFFFFu)];
    int frsev = raw2ev[min(frs, 0xFFFFFu)];

    float f = fullresCurve[b & 0xFFFFFu];
    float c = clamp(float(aliasMap[i]) / float(ALIAS_MAP_MAX), 0.0, 1.0);
    float ovf = clamp(float(overMap[i]) / 200.0, 0.0, 1.0);
    c = max(c, ovf);

    float noisyOrOver = max(ovf, 1.0 - f);
    f = max(f, c);
    float fev = noisyOrOver * float(frsev) + (1.0 - noisyOrOver) * float(frev);

    int sig = (int(darkBuf[i]) + int(b)) / 2;
    f = max(0.0, min(f, float(sig - uBlack) / float(4 * uDarkNoise)));

    int outputEv = int(float(hrev) * (1.0 - f) + fev * f);
    outputEv = icoerce(outputEv, -10 * EV_RESOLUTION, 14 * EV_RESOLUTION - 1);
    raw32[i] = uint(ev2raw[EV2RAW_ORIGIN + outputEv]);
}
)GLSL";

const char *kSrcConvert16 = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(binding = 0, r16) writeonly uniform image2D uOutImg;
layout(std430, binding = 0) readonly  buffer Raw32Buf  { uint  raw32[]; };
layout(std430, binding = 1) writeonly buffer Out16Buf  { uint  out16[]; };
layout(std430, binding = 2) readonly  buffer RandnBuf  { float randn05[]; };

uniform int uW;
uniform int uH;
uniform int uApplyDither;
uniform int uWriteSsbo;

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    uint i = uint(x) + uint(y) * uint(uW);

    float v = float(raw32[i]) / 16.0;
    float dither = (uApplyDither != 0) ? randn05[(y * 7 + x) & 1023] : 0.0;
    int o = icoerce(int(v + dither + 0.5), 0, 0xFFFF);
    if (uWriteSsbo != 0)
    {
        out16[i] = uint(o);
    }
    else
    {
        imageStore(uOutImg, ivec2(x, y), vec4(float(o) / 65535.0, 0.0, 0.0, 1.0));
    }
}
)GLSL";

const char *kSrcReducedIsoPeriodNotch = R"GLSL(
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(binding = 0, r16) writeonly uniform image2D uOutImg;
layout(std430, binding = 0) readonly buffer In16Buf { uint in16[]; };

uniform int uW;
uniform int uH;

int notch_tap_row(int y, int d, int H)
{
    int r = y + d;
    if (r < 0 || r >= H) r = y - d;
    return r;
}

void main()
{
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= uW || y >= uH) return;
    uint idx = uint(x) + uint(y) * uint(uW);

    if (uH < 14)
    {
        uint v0 = in16[idx];
        imageStore(uOutImg, ivec2(x, y), vec4(float(v0) / 65535.0, 0.0, 0.0, 1.0));
        return;
    }

    int u6 = int(in16[x + notch_tap_row(y, -6, uH) * uW]);
    int u4 = int(in16[x + notch_tap_row(y, -4, uH) * uW]);
    int u2 = int(in16[x + notch_tap_row(y, -2, uH) * uW]);
    int c0 = int(in16[idx]);
    int d2 = int(in16[x + notch_tap_row(y, 2, uH) * uW]);
    int d4 = int(in16[x + notch_tap_row(y, 4, uH) * uW]);
    int d6 = int(in16[x + notch_tap_row(y, 6, uH) * uW]);

    int s = 44 * c0 + 15 * (u2 + d2) - 6 * (u4 + d4) + (u6 + d6);
    int v = s < 0 ? 0 : ((s + 32) >> 6);
    int lo = min(c0, min(u2, d2));
    int hi = max(c0, max(u2, d2));
    v = clamp(v, lo, hi);
    imageStore(uOutImg, ivec2(x, y), vec4(float(v) / 65535.0, 0.0, 0.0, 1.0));
}
)GLSL";

void setUniform1i(QOpenGLExtraFunctions *gl, GLuint prog, const char *name, int v)
{
    const GLint loc = gl->glGetUniformLocation(prog, name);
    if (loc >= 0) gl->glUniform1i(loc, v);
}

void setUniformDoubleBits(QOpenGLExtraFunctions *gl, GLuint prog, const char *name, double v)
{
    const GLint loc = gl->glGetUniformLocation(prog, name);
    if (loc < 0) return;
    uint32_t low = 0;
    uint32_t high = 0;
    GpuGlComputeAmaze::doubleBitsWords(v, &low, &high);
    gl->glUniform2ui(loc, low, high);
}

void setUniform4i(QOpenGLExtraFunctions *gl, GLuint prog, const char *name, const int v[4])
{
    const GLint loc = gl->glGetUniformLocation(prog, name);
    if (loc >= 0) gl->glUniform4i(loc, v[0], v[1], v[2], v[3]);
}

bool copyBeforeShaderBarrier(GpuGlComputeContext &ctx,
                       const GpuGlComputeContext::Ssbo &src,
                       const GpuGlComputeContext::Ssbo &dst,
                       size_t bytes)
{
    QOpenGLExtraFunctions *gl = ctx.gl();
    if (!gl || !src.id || !dst.id || !bytes || bytes > src.byteSize || bytes > dst.byteSize
        || !ctx.workOk()) return false;
    ctx.memoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    gl->glBindBuffer(GL_COPY_READ_BUFFER, src.id);
    gl->glBindBuffer(GL_COPY_WRITE_BUFFER, dst.id);
    gl->glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, static_cast<GLsizeiptr>(bytes));
    gl->glBindBuffer(GL_COPY_READ_BUFFER, 0);
    gl->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    return ctx.workOk();
}

bool copySsbo(GpuGlComputeContext &ctx,
              const GpuGlComputeContext::Ssbo &src,
              const GpuGlComputeContext::Ssbo &dst,
              size_t bytes)
{
    if (!copyBeforeShaderBarrier(ctx, src, dst, bytes)) return false;
    ctx.memoryBarrierSsbo();
    return true;
}

} // namespace

const std::vector<GpuGlComputeRecon::ShaderSpec> &GpuGlComputeRecon::shaderSpecs()
{
    static const ShaderSpec bodies[] = {
        { "k_promote_match", kSrcPromoteMatch },
        { "k_mean23", kSrcMean23 },
        { "k_border_toprows", kSrcBorderTopRows },
        { "k_border_botrows", kSrcBorderBotRows },
        { "k_border_cols", kSrcBorderCols },
        { "k_chroma_smooth_2x2", kSrcChromaSmooth2x2 },
        { "k_fullres", kSrcFullres },
        { "k_fullres_phase_balance", kSrcFullresPhaseBalance },
        { "k_mix_halfres", kSrcMixHalfres },
        { "k_alias_init", kSrcAliasInit },
        { "k_alias_rank", kSrcAliasRank },
        { "k_alias_gauss", kSrcAliasGauss },
        { "k_alias_gray", kSrcAliasGray },
        { "k_over_mark", kSrcOverMark },
        { "k_over_bordercopy", kSrcOverBorderCopy },
        { "k_over_blur", kSrcOverBlur },
        { "k_final_blend", kSrcFinalBlend },
        { "k_convert16", kSrcConvert16 },
        { "k_reduced_iso_period_notch", kSrcReducedIsoPeriodNotch }
    };
    // r2 A32: each full source is the common header followed by its body, built once. The
    // static strings own the bytes for the life of the process, so the specs' pointers stay valid.
    static const std::vector<std::string> sources = []()
    {
        std::vector<std::string> out;
        for (const ShaderSpec &body : bodies)
        {
            out.push_back(std::string(kGlslReconCommonHeader) + body.source);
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

bool GpuGlComputeRecon::ensurePrograms(GpuGlComputeContext &ctx, QString *reason)
{
    if (m_shaderFailed)
    {
        if (reason) *reason = m_lastError;
        return false;
    }
    if (!ctx.isCurrent() || !ctx.isReady())
    {
        if (reason) *reason = QStringLiteral("GL compute context not ready or not current");
        return false;
    }
    if (m_ownerGeneration && m_ownerGeneration != ctx.generation()) cleanup(ctx);
    m_ownerGeneration = ctx.generation();
    if (m_programsReady)
    {
        if (reason) reason->clear();
        return true;
    }

    GLint blocks = 0, bindings = 0;
    ctx.gl()->glGetIntegerv(0x90DB /* GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS */, &blocks);
    ctx.gl()->glGetIntegerv(0x90DD /* GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS */, &bindings);
    if (!ctx.workOk() || !storageSupported(blocks, bindings))
    {
        if (reason) *reason = QStringLiteral("GL reconstruction requires 11 compute storage blocks and bindings");
        return false;
    }
    const auto &specs = shaderSpecs();
    for (int i = 0; i < kKernelCount; ++i)
    {
        QString log;
        const ShaderSpec &spec = specs[static_cast<size_t>(i)];
        const char *source = spec.source;
#ifdef MLVAPP_GL_RECON_PARITY_PROBE
        // Fail after the first shader so the probe also exercises partial cleanup.
        if (m_invalidKernelForTest && i == kMean23)
            source = "#version 430\n#error intentional_recon_compile_failure\n";
#endif
        m_programs[i] = ctx.compileComputeProgram(QString::fromLatin1(spec.name), source, &log);
        if (m_programs[i] == 0)
        {
            const QString preservedError = log.isEmpty()
                ? QStringLiteral("Failed to compile Dual-ISO recon compute shader %1")
                      .arg(QString::fromLatin1(specs[static_cast<size_t>(i)].name))
                : log;
            cleanup(ctx);
            m_shaderFailed = true;
            m_lastError = preservedError;
            if (reason) *reason = m_lastError;
            return false;
        }
    }

    m_programsReady = true;
    if (reason) reason->clear();
    return true;
}

void GpuGlComputeRecon::cleanup(GpuGlComputeContext &ctx)
{
    const bool owned = m_ownerGeneration && m_ownerGeneration == ctx.generation() && ctx.isCurrent();
    for (GLuint &program : m_programs)
    {
        if (owned) ctx.deleteProgram(program);
        program = 0;
    }
    GpuGlComputeContext::Ssbo *buffers[] = {
        &m_bufIn,
        &m_bufRaw32,
        &m_bufDark,
        &m_bufBright,
        &m_bufFullres,
        &m_bufHalfres,
        &m_bufFullresSmooth,
        &m_bufHalfresSmooth,
        &m_bufChromaTmp,
        &m_bufAlias,
        &m_bufAliasAux,
        &m_bufOver,
        &m_bufOverAux,
        &m_bufOut16,
        &m_lutRaw2ev,
        &m_lutEv2raw,
        &m_lutMixCurve,
        &m_lutFullresCurve,
        &m_lutRandn05,
    };
    for (auto *buffer : buffers)
    {
        if (owned) buffer->destroy(ctx);
        else *buffer = GpuGlComputeContext::Ssbo();
    }
    m_ownerGeneration = 0;
    m_allocatedWidth = 0;
    m_allocatedHeight = 0;
    m_cachedLutGeneration = 0;
    m_cachedRaw2evPtr = nullptr;
    m_cachedEv2rawPtr = nullptr;
    m_cachedMixCurvePtr = nullptr;
    m_cachedFullresCurvePtr = nullptr;
    m_cachedRandn05Ptr = nullptr;
    m_lutsUploaded = false;
    m_programsReady = false;
    m_shaderFailed = false;
    m_lastError.clear();
}

bool GpuGlComputeRecon::ensureClipBuffers(GpuGlComputeContext &ctx, int width, int height)
{
    const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t packedInBytes = ((n + 1) / 2) * sizeof(uint32_t);
    const size_t u32Bytes = n * sizeof(uint32_t);
    const bool ok = m_bufIn.ensureAllocated(ctx, packedInBytes)
        && m_bufRaw32.ensureAllocated(ctx, u32Bytes)
        && m_bufDark.ensureAllocated(ctx, u32Bytes)
        && m_bufBright.ensureAllocated(ctx, u32Bytes)
        && m_bufFullres.ensureAllocated(ctx, u32Bytes)
        && m_bufHalfres.ensureAllocated(ctx, u32Bytes)
        && m_bufFullresSmooth.ensureAllocated(ctx, u32Bytes)
        && m_bufHalfresSmooth.ensureAllocated(ctx, u32Bytes)
        && m_bufChromaTmp.ensureAllocated(ctx, u32Bytes)
        && m_bufAlias.ensureAllocated(ctx, u32Bytes)
        && m_bufAliasAux.ensureAllocated(ctx, u32Bytes)
        && m_bufOver.ensureAllocated(ctx, u32Bytes)
        && m_bufOverAux.ensureAllocated(ctx, u32Bytes)
        && m_bufOut16.ensureAllocated(ctx, u32Bytes);
    if (ok)
    {
        m_allocatedWidth = width;
        m_allocatedHeight = height;
    }
    return ok;
}

bool GpuGlComputeRecon::ensureLutsUploaded(GpuGlComputeContext &ctx,
                                           const llrpGpuPlaybackReconState_t *state)
{
    if (!state || !state->raw2ev || !state->ev2raw || !state->mix_curve || !state->fullres_curve)
    {
        return false;
    }

    const bool sameStamp = (state->lut_generation != 0)
        ? (m_lutsUploaded && state->lut_generation == m_cachedLutGeneration
           && state->raw2ev == m_cachedRaw2evPtr
           && state->ev2raw == m_cachedEv2rawPtr
           && state->mix_curve == m_cachedMixCurvePtr
           && state->fullres_curve == m_cachedFullresCurvePtr
           && state->randn05 == m_cachedRandn05Ptr)
        : (m_lutsUploaded && m_cachedLutGeneration == 0
           && state->raw2ev == m_cachedRaw2evPtr
           && state->ev2raw == m_cachedEv2rawPtr
           && state->mix_curve == m_cachedMixCurvePtr
           && state->fullres_curve == m_cachedFullresCurvePtr
           && state->randn05 == m_cachedRandn05Ptr);

    if (sameStamp)
    {
        return true;
    }

    const size_t raw2evBytes = static_cast<size_t>(LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT) * sizeof(int);
    const size_t ev2rawBytes = static_cast<size_t>(LLRP_GPU_PLAYBACK_RECON_EV2RAW_COUNT) * sizeof(int);
    const size_t curveBytes = static_cast<size_t>(LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT) * sizeof(float);
    const size_t randnBytes = static_cast<size_t>(LLRP_GPU_PLAYBACK_RECON_RANDN05_COUNT) * sizeof(float);

    if (!m_lutRaw2ev.ensureAllocated(ctx, raw2evBytes)
        || !m_lutEv2raw.ensureAllocated(ctx, ev2rawBytes)
        || !m_lutMixCurve.ensureAllocated(ctx, curveBytes)
        || !m_lutFullresCurve.ensureAllocated(ctx, curveBytes)
        || !m_lutRandn05.ensureAllocated(ctx, randnBytes))
    {
        return false;
    }

    const bool genChanged = (state->lut_generation != m_cachedLutGeneration) || !m_lutsUploaded;

    m_lutsUploaded = false; // A partial upload invalidates the preceding stamp.
    if (genChanged || state->mix_curve != m_cachedMixCurvePtr
                   || state->fullres_curve != m_cachedFullresCurvePtr)
    {
        try
        {
            m_curveScratch.resize(LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT);
        }
        catch (const std::bad_alloc &)
        {
            return false;
        }
    }
    if (genChanged || state->raw2ev != m_cachedRaw2evPtr)
    {
        if (!m_lutRaw2ev.upload(ctx, raw2evBytes, state->raw2ev)) return false;
    }
    if (genChanged || state->ev2raw != m_cachedEv2rawPtr)
    {
        if (!m_lutEv2raw.upload(ctx, ev2rawBytes, state->ev2raw)) return false;
    }
    if (genChanged || state->mix_curve != m_cachedMixCurvePtr)
    {
        for (size_t i = 0; i < LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT; ++i)
        {
            m_curveScratch[i] = static_cast<float>(state->mix_curve[i]);
        }
        if (!m_lutMixCurve.upload(ctx, curveBytes, m_curveScratch.data())) return false;
    }
    if (genChanged || state->fullres_curve != m_cachedFullresCurvePtr)
    {
        for (size_t i = 0; i < LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT; ++i)
        {
            m_curveScratch[i] = static_cast<float>(state->fullres_curve[i]);
        }
        if (!m_lutFullresCurve.upload(ctx, curveBytes, m_curveScratch.data())) return false;
    }
    if (state->randn05 && (genChanged || state->randn05 != m_cachedRandn05Ptr))
    {
        if (!m_lutRandn05.upload(ctx, randnBytes, state->randn05)) return false;
    }

    m_cachedLutGeneration = state->lut_generation;
    m_cachedRaw2evPtr = state->raw2ev;
    m_cachedEv2rawPtr = state->ev2raw;
    m_cachedMixCurvePtr = state->mix_curve;
    m_cachedFullresCurvePtr = state->fullres_curve;
    m_cachedRandn05Ptr = state->randn05;
    m_lutsUploaded = true;
    return true;
}

bool GpuGlComputeRecon::runToR16GlTexture(GpuGlComputeContext &ctx,
                                          const uint16_t *rawInputBayer14,
                                          size_t rawInputBayer14Words,
                                          const llrpGpuPlaybackReconState_t *state,
                                          unsigned int outR16GlTexture,
                                          llrpGpuPlaybackReconTiming_t *timing,
                                          QString *reason)
{
    if (timing) *timing = {};
    auto fail = [&](const QString &why) -> bool
    {
        if (reason) *reason = why;
        return false;
    };

    if (!state || !state->valid || !rawInputBayer14 || outR16GlTexture == 0)
    {
        return fail(QStringLiteral("GL compute recon input or state is invalid"));
    }
    // The CUDA chroma mesh and post-blend correction passes have no GL equivalent.
    if (state->chroma_smooth_method != 0 || state->interp_method != 1 || state->use_fullres != 1)
        return fail(QStringLiteral("Unsupported OpenGL Dual ISO reconstruction mode"));
    for (int i = 0; i < 2; ++i)
    {
        if ((state->is_bright[i] != 0 && state->is_bright[i] != 1)
            || state->is_bright[i + 2] != 1 - state->is_bright[i])
            return fail(QStringLiteral("Invalid OpenGL Dual ISO line phase"));
    }
    const int W = state->width;
    const int H = state->height;
    if (W < kMinReconWidth || H < kMinReconHeight)
    {
        return fail(QStringLiteral("GL compute recon clip dimensions are too small"));
    }
    const size_t n = static_cast<size_t>(W) * static_cast<size_t>(H);
    if (rawInputBayer14Words < n)
    {
        return fail(QStringLiteral("GL compute recon Bayer14 input is incomplete"));
    }

    constexpr int lutSize = LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT;
    if (state->black_level < 0 || state->black_level >= lutSize
        || state->white_level <= state->black_level || state->white_level >= lutSize
        || state->white_darkened <= 0 || state->white_darkened >= lutSize
        || state->black_delta <= -lutSize || state->black_delta >= lutSize
        || !std::isfinite(state->dark_noise) || state->dark_noise < 1 || state->dark_noise >= lutSize
        || !std::isfinite(state->ev_correction) || std::fabs(state->ev_correction) < 0.5)
    {
        return fail(QStringLiteral("GL compute recon frame constants are invalid"));
    }
    const int darkNoise20 = static_cast<int>(state->dark_noise);
    const double corrEv = std::fabs(state->ev_correction);
    const double factor = std::pow(2.0, -corrEv);

    if (!ctx.beginWork()) return fail(QStringLiteral("GL compute unavailable or suppressed"));
    if (!GpuGlComputeAmaze::texturesMatchRequest(ctx, 0, outR16GlTexture, W, H, reason))
        return false;
    if (!ensurePrograms(ctx, reason))
    {
        return false;
    }
    if (!ensureClipBuffers(ctx, W, H))
    {
        return fail(QStringLiteral("GL compute recon SSBO allocation failed"));
    }

    QElapsedTimer timer;
    timer.start();
    auto nowMs = [&timer]() -> double
    {
        return static_cast<double>(timer.nsecsElapsed()) / 1000000.0;
    };

    if (!ensureLutsUploaded(ctx, state))
    {
        return fail(QStringLiteral("GL compute recon LUT upload failed"));
    }

    const size_t packedWords = (n + 1) / 2;
    if ((n & 1u) == 0u)
    {
        if (!m_bufIn.upload(ctx, n * sizeof(uint16_t), rawInputBayer14))
        {
            return fail(QStringLiteral("GL compute recon Bayer14 upload failed"));
        }
    }
    else
    {
        m_packedInScratch.resize(packedWords);
        std::memcpy(m_packedInScratch.data(), rawInputBayer14, n * sizeof(uint16_t));
        m_packedInScratch.back() &= 0xFFFFu;
        if (!m_bufIn.upload(ctx, packedWords * sizeof(uint32_t), m_packedInScratch.data()))
        {
            return fail(QStringLiteral("GL compute recon Bayer14 upload failed"));
        }
    }
    const double afterUploadMs = nowMs();

    QOpenGLExtraFunctions *gl = ctx.gl();
    if (!gl)
    {
        return fail(QStringLiteral("GL 4.3 compute functions are unavailable"));
    }

    // 1. k_promote_match
    {
        const GLuint p = m_programs[kPromoteMatch];
        ctx.useProgram(p);
        m_bufIn.bindBase(ctx, 0);
        m_bufRaw32.bindBase(ctx, 1);
        m_bufAlias.bindBase(ctx, 2);
        m_bufOver.bindBase(ctx, 3);
        m_bufOverAux.bindBase(ctx, 4);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform1i(gl, p, "uBlack", state->black_level);
        setUniform1i(gl, p, "uBlackDelta20", state->black_delta);
        setUniformDoubleBits(gl, p, "uFactorBits", factor);
        setUniform4i(gl, p, "uIsBright", state->is_bright);
        ctx.dispatch2D(W, H, 16, 16);
        ctx.memoryBarrierSsbo();
    }

    // 2. k_mean23
    {
        const GLuint p = m_programs[kMean23];
        ctx.useProgram(p);
        m_bufRaw32.bindBase(ctx, 0);
        m_bufDark.bindBase(ctx, 1);
        m_bufBright.bindBase(ctx, 2);
        m_lutRaw2ev.bindBase(ctx, 3);
        m_lutEv2raw.bindBase(ctx, 4);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform1i(gl, p, "uWhite", state->white_level);
        setUniform1i(gl, p, "uWhiteDarkened", state->white_darkened);
        setUniform4i(gl, p, "uIsBright", state->is_bright);
        const int nx = (W - 3 - 2 + 1) / 2 + 1;
        ctx.dispatch2D(nx, H, 16, 16);
        ctx.memoryBarrierSsbo();
    }

    // 3. k_border_toprows, k_border_botrows, k_border_cols
    {
        const GLuint p = m_programs[kBorderTopRows];
        ctx.useProgram(p);
        m_bufRaw32.bindBase(ctx, 0);
        m_bufDark.bindBase(ctx, 1);
        m_bufBright.bindBase(ctx, 2);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform4i(gl, p, "uIsBright", state->is_bright);
        ctx.dispatch2D(W, 3, 16, 16);
    }
    {
        const GLuint p = m_programs[kBorderBotRows];
        ctx.useProgram(p);
        m_bufRaw32.bindBase(ctx, 0);
        m_bufDark.bindBase(ctx, 1);
        m_bufBright.bindBase(ctx, 2);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform4i(gl, p, "uIsBright", state->is_bright);
        ctx.dispatch2D(W, 4, 16, 16);
        ctx.memoryBarrierSsbo();
    }
    {
        const GLuint p = m_programs[kBorderCols];
        ctx.useProgram(p);
        m_bufRaw32.bindBase(ctx, 0);
        m_bufDark.bindBase(ctx, 1);
        m_bufBright.bindBase(ctx, 2);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform4i(gl, p, "uIsBright", state->is_bright);
        ctx.dispatch2D(1, H, 16, 16);
        ctx.memoryBarrierSsbo();
    }

    // 4. Optional 2x2 chroma smoothing
    const bool applyChromaSmooth = (state->chroma_smooth_method == 1);
    const GpuGlComputeContext::Ssbo *darkForMix = &m_bufDark;
    const GpuGlComputeContext::Ssbo *brightForMix = &m_bufBright;
    if (applyChromaSmooth)
    {
        const size_t u32Bytes = n * sizeof(uint32_t);
        if (!copyBeforeShaderBarrier(ctx, m_bufBright, m_bufFullresSmooth, u32Bytes)
            || !copyBeforeShaderBarrier(ctx, m_bufDark, m_bufHalfresSmooth, u32Bytes))
            return fail(QStringLiteral("GL compute chroma copy failed"));
        ctx.memoryBarrierSsbo();

        const GLuint p = m_programs[kChromaSmooth2x2];
        ctx.useProgram(p);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform1i(gl, p, "uBlack", state->black_level);
        m_lutRaw2ev.bindBase(ctx, 2);
        m_lutEv2raw.bindBase(ctx, 3);

        m_bufBright.bindBase(ctx, 0);
        m_bufFullresSmooth.bindBase(ctx, 1);
        setUniform1i(gl, p, "uWhiteLevel", state->white_darkened);
        ctx.dispatch2D(W / 2, H / 2, 16, 16);

        m_bufDark.bindBase(ctx, 0);
        m_bufHalfresSmooth.bindBase(ctx, 1);
        setUniform1i(gl, p, "uWhiteLevel", state->white_level);
        ctx.dispatch2D(W / 2, H / 2, 16, 16);
        ctx.memoryBarrierSsbo();

        brightForMix = &m_bufFullresSmooth;
        darkForMix = &m_bufHalfresSmooth;
    }

    // 5. Primary fullres + 6. Halfres mix (+ optional chroma fullres) write disjoint outputs
    {
        const GLuint p = applyChromaSmooth ? m_programs[kFullresPhaseBalance] : m_programs[kFullres];
        ctx.useProgram(p);
        m_bufFullres.bindBase(ctx, 0);
        m_bufDark.bindBase(ctx, 1);
        m_bufBright.bindBase(ctx, 2);
        if (applyChromaSmooth)
        {
            m_lutRaw2ev.bindBase(ctx, 3);
            m_lutEv2raw.bindBase(ctx, 4);
        }
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform1i(gl, p, "uWhiteDarkened", state->white_darkened);
        setUniform4i(gl, p, "uIsBright", state->is_bright);
        ctx.dispatch2D(W, H, 16, 16);
    }

    {
        const GLuint p = m_programs[kMixHalfres];
        ctx.useProgram(p);
        m_bufHalfres.bindBase(ctx, 0);
        brightForMix->bindBase(ctx, 1);
        darkForMix->bindBase(ctx, 2);
        m_lutRaw2ev.bindBase(ctx, 3);
        m_lutEv2raw.bindBase(ctx, 4);
        m_lutMixCurve.bindBase(ctx, 5);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        ctx.dispatch2D(W, H, 16, 16);
    }

    const GpuGlComputeContext::Ssbo *fullresSmooth = &m_bufFullres;
    if (applyChromaSmooth)
    {
        const GLuint p = m_programs[kFullres];
        ctx.useProgram(p);
        m_bufChromaTmp.bindBase(ctx, 0);
        darkForMix->bindBase(ctx, 1);
        brightForMix->bindBase(ctx, 2);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform1i(gl, p, "uWhiteDarkened", state->white_darkened);
        setUniform4i(gl, p, "uIsBright", state->is_bright);
        ctx.dispatch2D(W, H, 16, 16);
        fullresSmooth = &m_bufChromaTmp;
    }
    ctx.memoryBarrierSsbo();

    // 7. Alias map
    if (state->use_alias_map)
    {
        {
            const GLuint p = m_programs[kAliasInit];
            ctx.useProgram(p);
            m_bufAlias.bindBase(ctx, 0);
            fullresSmooth->bindBase(ctx, 1);
            m_bufHalfres.bindBase(ctx, 2);
            brightForMix->bindBase(ctx, 3);
            m_lutRaw2ev.bindBase(ctx, 4);
            m_lutFullresCurve.bindBase(ctx, 5);
            setUniform1i(gl, p, "uW", W);
            setUniform1i(gl, p, "uH", H);
            setUniform1i(gl, p, "uDarkNoise", darkNoise20);
            ctx.dispatch2D(W, H, 16, 16);
            ctx.memoryBarrierSsbo();
        }
        if (!copySsbo(ctx, m_bufAlias, m_bufAliasAux, n * sizeof(uint32_t)))
            return fail(QStringLiteral("GL compute alias copy failed"));
        if (W > 12 && H > 12)
        {
            {
                const GLuint p = m_programs[kAliasRank];
                ctx.useProgram(p);
                m_bufAlias.bindBase(ctx, 0);
                m_bufAliasAux.bindBase(ctx, 1);
                brightForMix->bindBase(ctx, 2);
                m_lutFullresCurve.bindBase(ctx, 3);
                setUniform1i(gl, p, "uW", W);
                setUniform1i(gl, p, "uH", H);
                ctx.dispatch2D(W - 12, H - 12, 16, 16);
                ctx.memoryBarrierSsbo();
            }
            {
                const GLuint p = m_programs[kAliasGauss];
                ctx.useProgram(p);
                m_bufAlias.bindBase(ctx, 0);
                m_bufAliasAux.bindBase(ctx, 1);
                brightForMix->bindBase(ctx, 2);
                m_lutFullresCurve.bindBase(ctx, 3);
                setUniform1i(gl, p, "uW", W);
                setUniform1i(gl, p, "uH", H);
                ctx.dispatch2D(W - 12, H - 12, 16, 16);
                ctx.memoryBarrierSsbo();
            }
        }
        if (W > 4 && H > 4)
        {
            const GLuint p = m_programs[kAliasGray];
            ctx.useProgram(p);
            m_bufAlias.bindBase(ctx, 0);
            setUniform1i(gl, p, "uW", W);
            setUniform1i(gl, p, "uH", H);
            const int nx = (W - 4) / 2 + 1;
            const int ny = (H - 4) / 2 + 1;
            ctx.dispatch2D(nx, ny, 16, 16);
            ctx.memoryBarrierSsbo();
        }
    }

    // 8. Overexposed map
    {
        const GLuint p = m_programs[kOverMark];
        ctx.useProgram(p);
        m_bufOverAux.bindBase(ctx, 0);
        brightForMix->bindBase(ctx, 1);
        darkForMix->bindBase(ctx, 2);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform1i(gl, p, "uWhite", state->white_level);
        setUniform1i(gl, p, "uWhiteDarkened", state->white_darkened);
        ctx.dispatch2D(W, H, 16, 16);
        ctx.memoryBarrierSsbo();
    }
    {
        const GLuint p = m_programs[kOverBorderCopy];
        ctx.useProgram(p);
        m_bufOver.bindBase(ctx, 0);
        m_bufOverAux.bindBase(ctx, 1);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        ctx.dispatch2D(W, H, 16, 16);
        ctx.memoryBarrierSsbo();
    }
    if (W > 6 && H > 6)
    {
        const GLuint p = m_programs[kOverBlur];
        ctx.useProgram(p);
        m_bufOver.bindBase(ctx, 0);
        m_bufOverAux.bindBase(ctx, 1);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        ctx.dispatch2D(W - 6, H - 6, 16, 16);
        ctx.memoryBarrierSsbo();
    }

    // 9. Final blend
    {
        const GLuint p = m_programs[kFinalBlend];
        ctx.useProgram(p);
        m_bufRaw32.bindBase(ctx, 0);
        m_bufBright.bindBase(ctx, 1);
        m_bufHalfres.bindBase(ctx, 2);
        m_bufFullres.bindBase(ctx, 3);
        fullresSmooth->bindBase(ctx, 4);
        m_bufDark.bindBase(ctx, 5);
        m_bufOver.bindBase(ctx, 6);
        m_bufAlias.bindBase(ctx, 7);
        m_lutRaw2ev.bindBase(ctx, 8);
        m_lutEv2raw.bindBase(ctx, 9);
        m_lutFullresCurve.bindBase(ctx, 10);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform1i(gl, p, "uBlack", state->black_level);
        setUniform1i(gl, p, "uDarkNoise", darkNoise20);
        ctx.dispatch2D(W, H, 16, 16);
        ctx.memoryBarrierSsbo();
    }

    // 10. Convert 20 -> 16 bit (+ optional reduced ISO-period notch)
    const bool applyNotch = (state->reduced_iso_notch == 1);
    const bool applyDither = (state->apply_dither != 0 && state->randn05 != nullptr);
    gl->glBindImageTexture(0, outR16GlTexture, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R16);
    {
        const GLuint p = m_programs[kConvert16];
        ctx.useProgram(p);
        m_bufRaw32.bindBase(ctx, 0);
        m_bufOut16.bindBase(ctx, 1);
        m_lutRandn05.bindBase(ctx, 2);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        setUniform1i(gl, p, "uApplyDither", applyDither ? 1 : 0);
        setUniform1i(gl, p, "uWriteSsbo", applyNotch ? 1 : 0);
        ctx.dispatch2D(W, H, 16, 16);
        if (applyNotch)
        {
            ctx.memoryBarrierSsbo();
        }
        else
        {
            ctx.memoryBarrierImage();
        }
    }

    if (applyNotch)
    {
        const GLuint p = m_programs[kReducedIsoPeriodNotch];
        ctx.useProgram(p);
        m_bufOut16.bindBase(ctx, 0);
        setUniform1i(gl, p, "uW", W);
        setUniform1i(gl, p, "uH", H);
        ctx.dispatch2D(W, H, 16, 16);
        ctx.memoryBarrierImage();
    }

    gl->glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R16);
    ctx.useProgram(0);

    if (!ctx.workOk()) return fail(QStringLiteral("GL compute reconstruction failed or suppressed"));
    const double totalMs = nowMs();
    if (timing)
    {
        std::memset(timing, 0, sizeof(*timing));
        timing->upload_ms = afterUploadMs;
        // No device timestamp query. The measured span is host submission only.
        timing->total_ms = totalMs;
    }
    if (reason) reason->clear();
    return true;
}
