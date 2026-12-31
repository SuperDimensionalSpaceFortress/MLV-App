#ifndef MLV_APP_CURVE_TEXT_CASES_H
#define MLV_APP_CURVE_TEXT_CASES_H

/* CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: the curve texts a receipt can hold, and what the two readers must make of
 * each one. gui_tests (the widgets of the player) and pipeline_tests (the engine tables of the batch) walk this one
 * table, so a reader that treats a listed text differently fails a row.
 *
 *  - holds: what the widget's configuration() must return after the text, in the widget's own number format.
 *    nullptr = the text has no usable curve of its own, so the widget holds the default curve.
 *  - refused: the batch refuses the receipt (exit 5) and leaves the engine's curve alone. The other texts are applied.
 *
 * The expected texts are literals on purpose: nothing here calls the code under test. */

#include <QPointF>
#include <QString>
#include <QStringList>
#include <QVector>

#include <vector>

namespace curve_text_cases {

struct Case
{
    const char *name;
    const char *text;
    const char *holds;
    bool refused;

    bool healthy() const { return holds != nullptr; }
};

/* The defaults of ReceiptSettings, as the widgets write them. */
constexpr const char *kDefaultGradation =
    "1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;";
constexpr const char *kDefaultHue = "0;0;1;0;";

/* The curves of the clip that was open before. No case below holds one of them. */
constexpr const char *kOtherClipGradation = "0;0;0.4;0.7;1;1;?0;0;1;0.9;?0;0.1;1;1;?0;0.05;1;0.8;";
constexpr const char *kOtherClipHue = "0;0.1;0.25;-0.2;0.7;0.3;1;0.1;";

inline const std::vector<Case> &gradation()
{
    static const std::vector<Case> cases = {
        { "default-1e-5", "1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;", kDefaultGradation, false },
        { "default-1e-05", kDefaultGradation, kDefaultGradation, false },
        { "user-curve", "0;0;0.5;0.62;1;1;?0;0;1;1;?0;0.02;1;1;?0;0;1;0.95;",
          "0;0;0.5;0.62;1;1;?0;0;1;1;?0;0.02;1;1;?0;0;1;0.95;", false },
        { "no-semicolon-at-the-end", "0;0;0.5;0.62;1;1?0;0;1;1?0;0;1;1?0;0;1;0.95",
          "0;0;0.5;0.62;1;1;?0;0;1;1;?0;0;1;1;?0;0;1;0.95;", false },
        { "empty-last-line-three-marks", "0;0;1;0.5;?0;0;1;1;?0;0;1;1;?", "0;0;1;0.5;?0;0;1;1;?0;0;1;1;??", false },
        { "empty-last-line-four-marks", "0;0;1;0.5;?0;0;1;1;?0;0;1;1;??", "0;0;1;0.5;?0;0;1;1;?0;0;1;1;??", false },
        { "empty", "", nullptr, false },
        { "white-space", " \t\n ", nullptr, false },
        { "one-line", "0;0;1;0.5;", nullptr, true },
        { "three-lines", "0;0;1;0.5;?0;0;1;1;?0;0;1;1;", nullptr, true },
        { "five-lines", "0;0;1;0.5;?0;0;1;1;?0;0;1;1;?0;0;1;1;?0;0;1;1;", nullptr, true },
        { "x-without-y", "0;0;1;0.5;?0;0;1;?0;0;1;1;?0;0;1;1;", nullptr, true },
        { "not-a-number", "0;0;oops;0.5;?0;0;1;1;?0;0;1;1;?0;0;1;1;", nullptr, true },
        { "nan", "0;0;1;nan;?0;0;1;1;?0;0;1;1;?0;0;1;1;", nullptr, true },
        { "x-the-spline-refuses", "100;0;100;1;?0;0;1;1;?0;0;1;1;?0;0;1;1;", nullptr, true },
    };
    return cases;
}

inline const std::vector<Case> &hue()
{
    static const std::vector<Case> cases = {
        { "default", kDefaultHue, kDefaultHue, false },
        /* the two user curves of receipts/bluetonewedding.marxml */
        { "bluetonewedding-hue", "0;0;0.47561;-0.00555556;0.597561;-0.127778;0.707317;0.0111111;1;0;",
          "0;0;0.47561;-0.00555556;0.597561;-0.127778;0.707317;0.0111111;1;0;", false },
        { "bluetonewedding-saturation", "0;0;0.430894;-0.00555556;0.552846;0.216667;0.707317;0;1;0;",
          "0;0;0.430894;-0.00555556;0.552846;0.216667;0.707317;0;1;0;", false },
        { "no-semicolon-at-the-end", "0;0;0.5;0.3;1;0", "0;0;0.5;0.3;1;0;", false },
        /* adversary r1 A1: the spline of the gradation needs growing x values, the hue interpolation does not */
        { "x-that-does-not-grow", "0;0.25;1;0.5;32;0;32;0;", "0;0.25;1;0.5;32;0;32;0;", false },
        /* sol r3: a reader takes a blank behind the last ';' as one more point (0,0), and such a curve was always drawn so */
        { "blank-at-the-end", "0;0.1;0.5;0.25; ", "0;0.1;0.5;0.25;0;0;", false },
        { "tab-at-the-end", "0;0.1;0.5;0.25;\t", "0;0.1;0.5;0.25;0;0;", false },
        { "one-point-and-a-blank", "0;0.1; ", "0;0.1;0;0;", false },
        { "empty", "", nullptr, false },
        { "white-space", " \t\n ", nullptr, false },
        { "question-mark", "?", nullptr, false },
        { "one-point", "0.5;0.2;", nullptr, false },
        { "last-number-missing", "0;0.3;1;", nullptr, true },
        { "not-a-number", "0;0;oops;0.2;1;0;", nullptr, true },
        { "nan", "0;0;0.5;nan;1;0;", nullptr, true },
    };
    return cases;
}

inline QString text(const Case &c) { return QString::fromLatin1(c.text); }

inline QString expected(const Case &c, const char *defaultText)
{
    return QString::fromLatin1(c.holds ? c.holds : defaultText);
}

/* The points of one line ("x;y;x;y;") of an expected text, as the readers hand them to the engine: in float. */
inline QVector<QPointF> points(const QString &line)
{
    const QStringList tokens = line.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    QVector<QPointF> result;
    for( int i = 0; i + 1 < tokens.size(); i += 2 )
        result.append(QPointF(tokens.at(i).toFloat(), tokens.at(i + 1).toFloat()));
    return result;
}

/* The points of the default curve in one gradation channel. */
inline QVector<QPointF> defaultGradationPoints(int channel)
{
    return points(QString::fromLatin1(kDefaultGradation).section(QLatin1Char('?'), channel, channel));
}

/* The calls the gradation widget makes into the engine when it puts the default curve in place of a text, with the white
 * line active: one install per channel, in the order of the paint. The engine keeps its old table when an install fails,
 * so that channel then goes to the straight line, which needs no memory; else the curve of the clip before would stay in
 * the picture. A straight line before an install, or after one that succeeds, is wrong: a render that runs at the same
 * time reads it (sol r3). failing: bit n = the install of channel n fails.
 * gui_tests pins that the widget makes exactly these calls. pipeline_tests makes them on the real engine while each
 * allocation of an install fails, and compares the tables. */
struct GradationCall
{
    int channel;
    bool straightLine;   // no points; else the points of the default curve

    QVector<QPointF> points() const { return straightLine ? QVector<QPointF>() : defaultGradationPoints(channel); }
};

inline std::vector<GradationCall> defaultGradationCalls(unsigned failing)
{
    std::vector<GradationCall> calls;
    for( const int channel : { 3, 2, 1, 0 } )
    {
        calls.push_back({ channel, false });
        if( failing & ( 1u << channel ) ) calls.push_back({ channel, true });
    }
    return calls;
}

} // namespace curve_text_cases

#endif // MLV_APP_CURVE_TEXT_CASES_H
