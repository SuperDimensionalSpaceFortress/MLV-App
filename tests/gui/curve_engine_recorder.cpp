#include "curve_engine_recorder.h"

#include "../../src/mlv_include.h"

namespace curve_engine_recorder {

Channel gradation[4];
Channel hue[4];
bool outOfMemory = false;

void clear()
{
    outOfMemory = false;
    for( Channel &channel : gradation ) channel = Channel();
    for( Channel &channel : hue ) channel = Channel();
}

static void record(Channel (&channels)[4], int num, const float *xs, const float *ys, uint8_t channel)
{
    if( channel > 3 || ( outOfMemory && num >= 2 ) ) return;
    channels[channel].calls++;
    channels[channel].points.clear();
    for( int i = 0; i < num; i++ ) channels[channel].points.append(QPointF(xs[i], ys[i]));
}

} // namespace curve_engine_recorder

extern "C" int processingSetGCurve(processingObject_t *, int num, float *pXin, float *pYin, uint8_t channel)
{
    curve_engine_recorder::record(curve_engine_recorder::gradation, num, pXin, pYin, channel);
    return 0;
}

extern "C" void processingSetHueVsCurves(processingObject_t *, int num, float *pXin, float *pYin, uint8_t channel)
{
    curve_engine_recorder::record(curve_engine_recorder::hue, num, pXin, pYin, channel);
}
