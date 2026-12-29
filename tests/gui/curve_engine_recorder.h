#ifndef MLV_APP_CURVE_ENGINE_RECORDER_H
#define MLV_APP_CURVE_ENGINE_RECORDER_H

/* gui_tests links no engine: curve_engine_recorder.cpp stands in for the two curve setters the widgets call and keeps
 * the points of the last call of each channel. calls = how often the channel was set since the last clear(). */

#include <QPointF>
#include <QVector>

namespace curve_engine_recorder {

struct Channel
{
    int calls = 0;
    QVector<QPointF> points;
};

struct Call
{
    int channel;
    QVector<QPointF> points;
};

extern Channel gradation[4];
extern Channel hue[4];
extern QVector<Call> gradationCalls;   // every call since the last clear(), in order, with the refused ones

/* true = the engine finds no memory: as in raw_processing.c, a call with two points or more then changes nothing, and a
 * call with fewer still resets the channel, because it allocates nothing. */
extern bool outOfMemory;
extern unsigned failingGradation;   // the same for some gradation channels only: bit n = channel n

void clear();   // forgets every call and ends the two failures

} // namespace curve_engine_recorder

#endif // MLV_APP_CURVE_ENGINE_RECORDER_H
