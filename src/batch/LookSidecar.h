#ifndef LOOKSIDECAR_H
#define LOOKSIDECAR_H

/* CDNG-LOOK-ASSIST-SIDECAR-1: the clip's Look Assist look, shipped BESIDE a CinemaDNG export.
 *
 * The DNG frames stay raw: nothing here runs before the last frame is written, and nothing here writes into
 * a DNG. The look travels as a 33^3 .cube LUT (plus a plain-text notes file) next to the clip's DNG folder,
 * for Resolve and other NLEs.
 *
 * What the LUT maps (the "input transform" it expects):
 *   INPUT  = the clip decoded display-referred: Rec.709 primaries (D65), BT.709 OETF, full-range data
 *            levels 0..1, white balance = the DNG's AsShotNeutral (which Look Assist writes), exposure
 *            as decoded with NO BaselineExposure applied, highlight recovery off. In Resolve: Camera RAW,
 *            Decode Using "Clip", White Balance "As Shot", Color Space "Rec.709", Gamma "Rec.709".
 *   OUTPUT = MLV App's graded render of the same pixel, in the receipt's own output profile.
 * The input side is MLV App's own neutral decode: the same processing pipeline with every creative
 * control at its default, profile Rec.709, AgX off, and the receipt's white balance and camera matrix.
 * It is inverted numerically on the lattice, so LUT(neutral(x)) = graded(x) for every camera colour x the
 * neutral decode reaches.
 *
 * Both sides are rendered by processingApplyFlatField, the per-pixel core of the real pipeline: anything a
 * per-pixel LUT cannot hold (sharpening, denoise, vignette, the linear gradient, CA, chroma blur, grain,
 * highlight reconstruction) is not in the LUT, and the shadows/highlights and clarity controls are honoured
 * as they act on a large uniform area. The notes file lists which of those the receipt uses.
 *
 * No Adobe metadata is written. DNG profile tags (ProfileToneCurve, ProfileLookTableData) would change the
 * DNG bytes (they are not sidecars), and a Camera Raw .xmp would have to restate the look in Adobe's own
 * controls, whose math is not MLV App's: neither represents the look faithfully. */

#include "../../src/mlv_include.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <vector>

class ReceiptSettings;

namespace look_sidecar {

constexpr int kLatticeSize = 33;

struct LookLut
{
    int size = 0;
    /* size^3 RGB triples in .cube order (red index fastest), output 0..1. */
    std::vector<float> rgb;
    /* Lattice self-check: |neutral(x) - y| for the camera colour x found for lattice point y, in 0..1
     * units, over the points the neutral decode reaches (unreachableCount points are excluded). */
    double neutralErrorMax = 0.0;
    double neutralErrorMean = 0.0;
    int unreachableCount = 0;
    /* Per lattice point (same order as rgb / 3): the neutral decode shows that colour for some camera colour.
     * An unreachable point holds the graded render of the closest camera colour the search found. */
    std::vector<uint8_t> reachable;
};

/* The decode the LUT input assumes: default controls, the graded receipt's white balance and camera matrix,
 * profile Rec.709, AgX off. graded must already be resolved (temperature and camera matrix not -1). */
ReceiptSettings neutralDecodeReceipt(ReceiptSettings &graded);

/* Build the LUT from two processing objects (neither is modified in a way that survives the call). */
bool buildLookLut(processingObject_t *graded, processingObject_t *neutral, int size, LookLut *lut,
                  QString *error);

/* Trilinear sample of lut at in (0..1 per channel, clamped). */
void sampleLut(const LookLut &lut, const double in[3], double out[3]);

QByteArray cubeText(const LookLut &lut, const QString &title, const QStringList &commentLines);
/* Read a 3D .cube (TITLE, LUT_3D_SIZE, DOMAIN_MIN/MAX 0..1, comments). */
bool parseCube(const QByteArray &text, LookLut *lut, QString *error);

/* <DNG folder>.look-assist.cube and .look-assist.txt, beside the folder. */
QString cubePathFor(const QString &dngFolder);
QString notesPathFor(const QString &dngFolder);

/* The two processing objects the sidecar renders with, built from baseProcessing (the clip's processing
 * object with its raw half applied). The graded one is baseProcessing as it stands when
 * gradeAlreadyApplied (the GUI: what the viewer shows), else the receipt's grade applied to a clone (the
 * headless runner, which never grades a CDNG export). Neither touches mlvObject's state. The caller frees
 * both with processingFreeClone. unsupported gets the grade stages the headless engine refused. */
bool makeProcessingPair(ReceiptSettings *receipt, mlvObject_t *mlvObject,
                        const processingObject_t *baseProcessing, bool gradeAlreadyApplied,
                        processingObject_t **graded, processingObject_t **neutral,
                        QStringList *unsupported, QString *error);

struct SidecarResult
{
    bool written = false;
    QString skippedReason; /* set when nothing was written on purpose */
    QString error;         /* set when writing failed */
    QString cubePath;
    QString notesPath;
    LookLut lut;
};

/* Write the sidecar for one exported clip. lookAssistApplied: the export carried the Look Assist DNG
 * defaults (AsShotNeutral / BaselineExposure), which the LUT's input side assumes; without them there is no
 * Look Assist look to ship and nothing is written. Call only AFTER exportCdngSequence has returned. */
SidecarResult writeForCdngExport(ReceiptSettings *receipt, mlvObject_t *mlvObject,
                                 const processingObject_t *baseProcessing, bool gradeAlreadyApplied,
                                 bool lookAssistApplied, const QString &dngFolder);

/* One "[BATCH] LOOK_SIDECAR ..." log line for a result. */
QString logLine(const QString &clipBaseName, const SidecarResult &result);

} // namespace look_sidecar

#endif // LOOKSIDECAR_H
