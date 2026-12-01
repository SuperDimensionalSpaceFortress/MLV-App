#ifndef RECEIPTGRADEAPPLIER_H
#define RECEIPTGRADEAPPLIER_H

/* BATCH-RECEIPT-ENGINE-UNIFY-1: the headless grade half of the receipt engine.
 *
 * ReceiptApplier::applyToMlv applies the RAW half of a receipt (raw fixes, dual ISO, dark frame, levels,
 * transform, AgX) -- all a CDNG export needs. A RENDERED export also needs the grade: exposure, contrast,
 * white balance, saturation, curves, LUT, filters, sharpening, vignette, CA, denoise, grain, toning, and
 * the profile / tonemap / gamut / transfer function. applyGrade sets every one of them on the processing
 * object in the order MainWindow::setSliders fires its handlers, through the receipt_grade mapping both
 * sides share (ReceiptGradeMapping.h). The GUI's per-slider handlers call the same mapping functions, so
 * the numbers have one definition.
 *
 * Widget-free: no MainWindow, no QWidget, safe in a --batch child process. */

#include "../../src/mlv_include.h"

#include <QList>
#include <QString>
#include <QStringList>
#include <QVector>

class ReceiptSettings;

struct ReceiptGradeResult
{
    /* Stages the receipt asked for that the headless path cannot honour (each a short token such as
     * "vidstab" or "lut-missing:<path>"). Empty = the grade applied as the GUI would apply it. */
    QStringList unsupported;
    /* Plain-language warnings (a LUT that failed to load, ...). */
    QStringList warnings;
};

class ReceiptGradeApplier
{
public:
    /* Apply the grade half of the receipt. Call AFTER ReceiptApplier::applyToMlv (and after headless Look
     * Assist, which rewrites grade fields of the receipt). receipt is non-const: like setSliders, a
     * temperature of -1 or a camera-matrix mode of -1 is resolved from the clip and written back. */
    static ReceiptGradeResult applyGrade(ReceiptSettings *receipt,
                                         mlvObject_t *mlvObject,
                                         processingObject_t *processingObject);

    /* The receipt's debayer choice on the clip (MainWindow::startExportPipe's receipt branch). An id outside
     * DebayerAlgorithm changes nothing; applyGrade refuses it (debayer-out-of-range). */
    static void applyDebayer(ReceiptSettings *receipt, mlvObject_t *mlvObject);

    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (sol r8b A4): every receipt value applyGrade hands to the engine as a
     * native table index or enum id, checked against that table's real size before any native call: profile
     * (1..processingGetImageProfileCount(), 0 keeps), gamut (0..processingGetGamutCount()-1, -1 keeps), tonemap
     * (TONEMAP_None..TONEMAP_PanasonicVLog, -1 keeps), filter (FILTER_FILM_FJ..FILTER_CINE3), denoiser-window
     * (the 6 combo windows 2..7), debayer (DebayerAlgorithm None..DCB), cam-matrix (0..2, -1 is resolved from the
     * clip). Each value outside is one token "<field>-out-of-range:<value>"; applyGrade puts them in
     * result.unsupported (exit 5 RECEIPT_UNSUPPORTED) and does not hand that value to the engine. Never a clamp. */
    static QStringList receiptIndexRefusals(ReceiptSettings *receipt);

    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r3 (sol r1 B2): the transfer-function step of applyGrade. The text reaches
     * processingSetTransferFunction only when raw_processing.c's ternary rewrite takes it; otherwise, and when the
     * native parser refuses it, it appends "transfer-function-invalid:<text>" to result->unsupported and the engine
     * keeps the function it had. r4: exposed so a test can check many expressions without a whole grade each (one
     * applyGrade re-runs the 65536-entry gamma table dozens of times). r6: a text holding a line break (\n or \r) is
     * refused the same way before the native parser, which would read the break as white space. */
    static void applyTransferFunction(processingObject_t *processingObject, const QString &text,
                                      ReceiptGradeResult *result);

    /* Parse a Curves / HueVsDiagram configuration string ("x;y;x;y;...?x;y;...") into its lines. Each line
     * is a flat x,y,x,y list. Exposed for tests. */
    static QList<QVector<float>> parseCurveConfiguration(const QString &config, int maxLines);

    /* sol r7b A1: true when the effective stretch pair is exactly one the GUI's stretch combos can show
     * (MainWindow::setSliders compares with ==, and shows any other X as 2.0 and any other Y as the 1/3
     * squeeze). applyGrade refuses any other pair (stretch-unmappable), never approximates it. */
    static bool stretchMapsExactly(double stretchX, double stretchY);

    /* sol r7b A1: the stretch pair MainWindow::setSliders puts in the combos for this receipt and clip
     * (receipt stretchFactorX/Y, getMlvAspectRatio), as combo factors (getHorizontal/VerticalStretchFactor(true)).
     * applyGrade refuses a receipt whose effective pair (CdngSequenceExport::effectiveStretchFactors) differs. */
    static void guiStretchPair(double receiptStretchX, double receiptStretchY, float clipAspectRatio,
                               double *stretchX, double *stretchY);

    /* One FINGERPRINT-style line of the applied grade, for logs and the parity check. */
    static QString gradeFingerprint(processingObject_t *processingObject);

private:
    ReceiptGradeApplier() = delete;
};

#endif // RECEIPTGRADEAPPLIER_H
