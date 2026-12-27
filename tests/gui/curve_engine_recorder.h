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

extern Channel gradation[4];
extern Channel hue[4];

void clear();

} // namespace curve_engine_recorder

#endif // MLV_APP_CURVE_ENGINE_RECORDER_H
