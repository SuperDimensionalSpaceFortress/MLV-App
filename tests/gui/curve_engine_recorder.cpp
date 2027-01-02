#include "curve_engine_recorder.h"

#include "../../src/mlv_include.h"

namespace curve_engine_recorder {

Channel gradation[4];
Channel hue[4];
QVector<Call> gradationCalls;
bool outOfMemory = false;
unsigned failingGradation = 0;

void clear()
{
    outOfMemory = false;
    failingGradation = 0;
    gradationCalls.clear();
    for( Channel &channel : gradation ) channel = Channel();
    for( Channel &channel : hue ) channel = Channel();
}

static QVector<QPointF> pointsOf(int num, const float *xs, const float *ys)
{
    QVector<QPointF> points;
    for( int i = 0; i < num; i++ ) points.append(QPointF(xs[i], ys[i]));
    return points;
}

/* false = refused, the channel stays as it is */
static bool record(Channel (&channels)[4], int num, const float *xs, const float *ys, uint8_t channel)
{
    if( channel > 3 || ( outOfMemory && num >= 2 ) ) return false;
    channels[channel].calls++;
    channels[channel].points = pointsOf(num, xs, ys);
    return true;
}

} // namespace curve_engine_recorder

extern "C" int processingSetGCurve(processingObject_t *, int num, float *pXin, float *pYin, uint8_t channel)
{
    using namespace curve_engine_recorder;
    gradationCalls.append({ channel, pointsOf(num, pXin, pYin) });
    if( num >= 2 && ( failingGradation & ( 1u << channel ) ) ) return 1;
    return record(gradation, num, pXin, pYin, channel) ? 0 : 1;
}

extern "C" void processingSetHueVsCurves(processingObject_t *, int num, float *pXin, float *pYin, uint8_t channel)
{
    curve_engine_recorder::record(curve_engine_recorder::hue, num, pXin, pYin, channel);
}
