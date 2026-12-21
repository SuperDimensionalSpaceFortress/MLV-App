// GPU-PREVIEW-PRESENTATION-RUNTIME-1: drives the app's own evidence writer (platform/qt/PreviewPresentationEvidence.cpp,
// linked unchanged) through scripted presentation sequences and writes the JSONL it produces. The Python test
// (tools/repo_hygiene/test_preview_presentation_runtime.py) feeds that output to the matrix producer.
//
// What is scripted: the order in which presentation facts and paints reach the writer (both orders, as the GL
// window delivers them), clip switches with their request-serial boundaries, phases, seeks, pauses and readbacks.
// What is not real: the pixels. Each paint's digest is preview_evidence::referencePresentedDigest over a
// deterministic image of the clip's display size; the venue run digests the presented frame on the GPU instead.
//
//   preview_evidence_fixture --out DIR --scenario NAME --source SHA40 --exe SHA64 --dll SHA64 --host HOST
//                            --clip-a TOKEN:WxH --clip-b TOKEN:WxH
// Scenarios: good (8 sessions) and one mutated session per failure scenario (see kScenarios below).
#include "../../platform/qt/PreviewPresentationEvidence.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QStringList>
#include <QTextStream>

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace preview_evidence;

namespace
{

struct Clip
{
    QString token;
    int width = 0;
    int height = 0;
};

struct Args
{
    QString out, scenario, source, exe, dll, host;
    Clip a, b;
};

const char *const kScenarios[] = {
    "good", "stale-paint", "missing-paint", "digest-failure", "bad-aspect", "readback", "capture-readback",
    "silent-fallback", "gl-compute-claim", "cross-clip", "loop", "truncated", "self-check-mismatch",
    "validation-readback", "offscreen-capture-failed", "dll-unresolved",
    "paint-before-window", "paint-after-window",   // r2 continuation (adversary 88dd8c7e A1)
};

// The deterministic stand-in image for (clip, frame, actual scale) at the clip's display size, RGBA top row first.
// Mirrored by pixels_for() in the Python test so the digest definition is checked from both sides.
std::vector<uint8_t> imageFor(const Clip &clip, qint64 frame, int actual)
{
    const QByteArray key = QStringLiteral("%1:%2:%3").arg(clip.token).arg(frame).arg(actual).toLatin1();
    const QByteArray h = QCryptographicHash::hash(key, QCryptographicHash::Sha256);
    const quint32 seed = (static_cast<quint32>(static_cast<uint8_t>(h[0])) << 24)
                       | (static_cast<quint32>(static_cast<uint8_t>(h[1])) << 16)
                       | (static_cast<quint32>(static_cast<uint8_t>(h[2])) << 8)
                       | static_cast<quint32>(static_cast<uint8_t>(h[3]));
    std::vector<uint8_t> px(static_cast<size_t>(clip.width) * clip.height * 4);
    for ( int y = 0; y < clip.height; ++y )
        for ( int x = 0; x < clip.width; ++x )
        {
            uint8_t *p = &px[(static_cast<size_t>(y) * clip.width + x) * 4];
            p[0] = static_cast<uint8_t>((x * 7 + y * 13 + seed) & 0xFF);
            p[1] = static_cast<uint8_t>(((x * 3) ^ (y * 5) ^ (seed >> 8)) & 0xFF);
            p[2] = static_cast<uint8_t>((x + y + (seed >> 16)) & 0xFF);
            p[3] = 0x7F;   // ignored by the digest (written as 0xFF), as the presenter's alpha is
        }
    return px;
}

class Script
{
public:
    Script(const Args &args, int scale, const QString &name, const QString &mutation)
        : m_args(args), m_scale(scale), m_mutation(mutation)
    {
        // as the app: the DLL and the clip tokens are not known at open; they are set once loaded (r2, A3/A5)
        SessionHeader h;
        h.source = args.source;
        h.exeSha256 = args.exe;
        h.host = args.host;
        h.pid = (name.startsWith(QStringLiteral("main")) ? 100 : 200) + scale;
        h.requestedScale = scale;
        QString error;
        if ( !m_writer.open(QDir(args.out).filePath(name), h, &error) )
        {
            std::fprintf(stderr, "open %s: %s\n", qPrintable(name), qPrintable(error));
            std::exit(3);
        }
        m_writer.setClip(QStringLiteral("A"), args.a.token);
        m_writer.setClip(QStringLiteral("B"), args.b.token);
    }

    const Clip &clip(const QString &token) const { return token == m_args.a.token ? m_args.a : m_args.b; }

    void open(const Clip &c) { m_loaded = c.token; m_writer.clipOpen(c.token, m_nextSerial); }
    void phase(const char *mode) { m_writer.phase(QString::fromLatin1(mode)); }
    void seek(qint64 target) { m_writer.seek(target, m_nextSerial - 1); }
    void pause(qint64 frame) { m_writer.pause(frame); }

    // One presentation of `frame` of the loaded clip at `actual` scale on `route`; facts and paint reach the writer
    // in alternating order, as a paint-per-submit window (paint first) and a deferred paint (facts first) deliver them.
    enum class Capture { None, Committed, Failed };   // an offscreen capture paint: swapped (committed) or not

    void present(qint64 frame, int actual, RouteKind route = RouteKind::TextureNoReadback, bool glCompute = false,
                 const QString &fallback = QString(), int paintWidthDelta = 0, bool paint = true, bool digestOk = true,
                 bool validationReadback = false, Capture capture = Capture::None)
    {
        Presentation p;
        p.serial = m_nextSerial++;
        p.clipToken = m_writer.clipForSerial(p.serial);
        p.frame = frame;
        p.requestedScale = m_scale;
        p.actualScale = actual;
        classifyPresentation(route, glCompute, fallback, &p);
        if ( classifiedRoute(p) == RouteKind::Readback ) m_writer.noteProcessingReadback();
        // the output validation (or reuse verification) downloads the frame at its own site: one processing readback
        if ( validationReadback ) m_writer.noteProcessingReadback();
        const Clip &c = clip(p.clipToken);
        PaintDigest d;
        d.serial = p.serial;
        d.width = c.width + paintWidthDelta;
        d.height = c.height;
        d.basis = QString::fromLatin1(kBasisGpu);
        d.ok = digestOk;
        if ( digestOk )
        {
            const std::vector<uint8_t> px = imageFor(c, frame, actual);
            d.sha256 = referencePresentedDigest(px.data(), c.width, c.height, c.width * 4);
        }
        else d.failure = QStringLiteral("gpu_digest_no_compute_shader");
        // the presenter's once-per-cold-session self-check (GpuDisplayWindow::paintGL): one counted capture readback
        if ( paint && d.ok && m_writer.wantsDigestSelfCheck() )
        {
            m_writer.noteCaptureReadback();
            m_writer.noteDigestSelfCheck(!mutation("self-check-mismatch"), QStringLiteral("mismatch"));
        }
        if ( capture != Capture::None )
        {
            // GpuDisplayWindow::grabPresentedFramebufferIfActive: the facts are in, the capture paints offscreen, then
            // either swaps (commit under the swapped serial) or fails its read (drop)
            m_writer.notePresentation(p);
            m_writer.holdOffscreenPaint(d);
            if ( capture == Capture::Committed ) m_writer.commitOffscreenPaint(p.serial);
            else m_writer.dropOffscreenPaint();
            return;
        }
        const bool paintFirst = (p.serial % 2) == 0;
        if ( paint && paintFirst ) m_writer.notePaint(d);
        m_writer.notePresentation(p);
        if ( paint && !paintFirst ) m_writer.notePaint(d);
    }

    // A presentation requested BEFORE the latest clip switch but presented after it (a stale cross-clip frame).
    void presentStaleFromBeforeSwitch(qint64 frame, int actual, quint64 staleSerial)
    {
        Presentation p;
        p.serial = staleSerial;
        p.clipToken = m_writer.clipForSerial(p.serial);
        p.frame = frame;
        p.requestedScale = m_scale;
        p.actualScale = actual;
        classifyPresentation(RouteKind::TextureNoReadback, false, QString(), &p);
        const Clip &c = clip(p.clipToken);
        const std::vector<uint8_t> px = imageFor(c, frame, actual);
        PaintDigest d{ p.serial, true, QString::fromLatin1(kBasisGpu),
                       referencePresentedDigest(px.data(), c.width, c.height, c.width * 4), c.width, c.height, QString() };
        m_writer.notePresentation(p);
        m_writer.notePaint(d);
    }

    // The facts of serial N arrive, then the paint of N+1 lands first: N was superseded before it was ever painted.
    void presentSuperseded(qint64 frame, qint64 nextFrame, int actual)
    {
        Presentation p;
        p.serial = m_nextSerial++;
        p.clipToken = m_writer.clipForSerial(p.serial);
        p.frame = frame;
        p.requestedScale = m_scale;
        p.actualScale = actual;
        classifyPresentation(RouteKind::TextureNoReadback, false, QString(), &p);
        m_writer.notePresentation(p);
        present(nextFrame, actual);
    }

    // r2 continuation (adversary 88dd8c7e A1), the opening edge: the Play's start-up paints a frame (paint-per-submit,
    // inside its present call) before the measured clock starts and the phase opens; its facts arrive inside the phase
    void presentPaintedBeforePhase(qint64 frame, int actual, const char *mode)
    {
        Presentation p;
        p.serial = m_nextSerial++;
        p.clipToken = m_writer.clipForSerial(p.serial);
        p.frame = frame;
        p.requestedScale = m_scale;
        p.actualScale = actual;
        classifyPresentation(RouteKind::TextureNoReadback, false, QString(), &p);
        m_writer.notePaint(paintOf(p, frame, actual));
        phase(mode);
        m_writer.notePresentation(p);
    }

    // ... and the closing edge: the facts arrive inside the window, intake stops, and the frame's only paint is a held
    // capture paint (a post-window screenshot) committed by the capture's swap; its readback is not counted
    void presentCapturedAfterWindow(qint64 frame, int actual)
    {
        Presentation p;
        p.serial = m_nextSerial++;
        p.clipToken = m_writer.clipForSerial(p.serial);
        p.frame = frame;
        p.requestedScale = m_scale;
        p.actualScale = actual;
        classifyPresentation(RouteKind::TextureNoReadback, false, QString(), &p);
        m_writer.notePresentation(p);
        m_writer.stopIntake();
        m_writer.holdOffscreenPaint(paintOf(p, frame, actual));
        m_writer.noteCaptureReadback();   // the capture's glReadPixels: intake is closed, so it is not counted
        m_writer.commitOffscreenPaint(p.serial);
    }

    PaintDigest paintOf(const Presentation &p, qint64 frame, int actual) const
    {
        const Clip &c = clip(p.clipToken);
        const std::vector<uint8_t> px = imageFor(c, frame, actual);
        return PaintDigest{ p.serial, true, QString::fromLatin1(kBasisGpu),
                            referencePresentedDigest(px.data(), c.width, c.height, c.width * 4), c.width, c.height,
                            QString() };
    }

    quint64 reserveSerial() { return m_nextSerial++; }
    void captureReadback() { m_writer.noteCaptureReadback(); }
    void loop() { m_writer.loop(); }
    // as the app: the DLL identity is the loaded module's, set at the end (r2, A3); "dll-unresolved" has none
    void end() { m_writer.setDllSha256(mutation("dll-unresolved") ? QString() : m_args.dll); m_writer.end(); }
    bool mutation(const char *name) const { return m_mutation == QLatin1String(name); }

private:
    const Args &m_args;
    int m_scale;
    QString m_mutation;
    QString m_loaded;
    quint64 m_nextSerial = 1;
    Writer m_writer;
};

void mainSession(const Args &args, int s, const QString &mutation)
{
    const int full = s == 8 ? 1 : s;   // the CUDA texture route clamps 8x to 1x
    const int still = 1;               // paused / sought texture frames resolve to 1x
    Script m(args, s, QStringLiteral("main-s%1.jsonl").arg(s), mutation);
    m.open(args.a);
    if ( m.mutation("paint-before-window") ) m.presentPaintedBeforePhase(10, full, "cold");
    else m.phase("cold");
    if ( m.mutation("stale-paint") )
    {
        m.presentSuperseded(10, 11, full);
        m.present(12, full);
    }
    else
    {
        if ( !m.mutation("paint-before-window") ) m.present(10, full);
        if ( m.mutation("silent-fallback") ) m.present(11, full, RouteKind::Cpu);
        else if ( m.mutation("gl-compute-claim") ) m.present(11, full, RouteKind::TextureNoReadback, true);
        else if ( m.mutation("digest-failure") ) m.present(11, full, RouteKind::TextureNoReadback, false, QString(), 0, true, false);
        else if ( m.mutation("bad-aspect") ) m.present(11, full, RouteKind::TextureNoReadback, false, QString(), -1);
        else if ( m.mutation("offscreen-capture-failed") )
            m.present(11, full, RouteKind::TextureNoReadback, false, QString(), 0, true, true, false, Script::Capture::Failed);
        else m.present(11, full);
        m.present(12, full);
    }
    m.phase("warm");
    m.present(10, full);
    // a capture-triggered paint that the capture's swap put on screen counts like any other paint
    m.present(11, full, RouteKind::TextureNoReadback, false, QString(), 0, true, true, false, Script::Capture::Committed);
    m.present(12, full);
    m.phase("seek");
    m.seek(40);
    m.present(40, still);
    m.seek(5);
    m.present(5, still);
    m.phase("pause");
    m.present(20, full);
    m.present(21, full);
    m.pause(21);
    m.present(21, still);
    m.phase("aba");
    m.present(10, full);
    if ( m.mutation("cross-clip") )
    {
        const quint64 stale = m.reserveSerial();   // requested while A was loaded ...
        m.open(args.b);                            // ... the switch to B ...
        m.presentStaleFromBeforeSwitch(10, full, stale);   // ... and A's frame lands after it
    }
    else
    {
        m.open(args.b);
        m.present(10, full);
    }
    m.open(args.a);
    if ( m.mutation("paint-after-window") ) m.presentCapturedAfterWindow(10, full);
    else m.present(10, full);
    if ( m.mutation("loop") ) m.loop();
    if ( !m.mutation("truncated") ) m.end();
}

void noReadbackSession(const Args &args, int s, const QString &mutation)
{
    const int full = s == 8 ? 1 : s;
    Script n(args, s, QStringLiteral("noreadback-s%1.jsonl").arg(s), mutation);
    n.open(args.a);
    n.phase("no-readback");
    n.present(30, full);
    if ( n.mutation("readback") ) n.present(31, full, RouteKind::Readback);
    else if ( n.mutation("validation-readback") )   // texture route, but the output validation downloaded it
        n.present(31, full, RouteKind::TextureNoReadback, false, QString(), 0, true, true, true);
    else n.present(31, full);
    if ( n.mutation("capture-readback") ) n.captureReadback();
    n.present(32, full, RouteKind::TextureNoReadback, false, QString(), 0, !n.mutation("missing-paint"));
    n.end();
}

bool parseClip(const QString &spec, Clip *c)
{
    const QStringList parts = spec.split(QLatin1Char(':'));
    if ( parts.size() != 2 ) return false;
    const QStringList dims = parts[1].split(QLatin1Char('x'));
    if ( dims.size() != 2 ) return false;
    c->token = parts[0];
    c->width = dims[0].toInt();
    c->height = dims[1].toInt();
    return c->width > 1 && c->height > 1;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QStringList a = app.arguments();
    // --token-of FILE: the clip token from the path (clipTokenForFile) and from the MLVI block as loaded into memory
    // (clipTokenForMlviBlock over the first 52 bytes, sizeof(mlv_file_hdr_t)), one per line
    if ( a.size() == 3 && a[1] == QLatin1String("--token-of") )
    {
        QString error;
        const QString fromPath = clipTokenForFile(a[2], &error);
        QFile f(a[2]);
        const QByteArray loaded = f.open(QIODevice::ReadOnly) ? f.read(52) : QByteArray();
        std::printf("%s\n%s\n", qPrintable(fromPath.isEmpty() ? error : fromPath),
                    qPrintable(clipTokenForMlviBlock(loaded)));
        return 0;
    }
    // r2 continuation (adversary 88dd8c7e A19) --publish-check DIR MODE: one small session through the real end() / abandon(),
    // MODE whole (every byte accepted), short-write (the disk accepts a prefix, then fails) or abandon (a typed failing
    // exit). Prints "ok=<0|1> error=<lastError>"; the test then lists DIR.
    if ( a.size() == 4 && a[1] == QLatin1String("--publish-check") )
    {
        const QString mode = a[3];
        if ( mode != QLatin1String("whole") && mode != QLatin1String("short-write") && mode != QLatin1String("abandon")
          && mode != QLatin1String("replaced") && mode != QLatin1String("replaced-after-check")
          && mode != QLatin1String("replaced-in-gap") && mode != QLatin1String("staging-replaced-in-gap") )
            return 2;
        Writer w;
        SessionHeader h;
        h.source = QString(40, QLatin1Char('a'));
        h.host = QStringLiteral("bachelor");
        h.requestedScale = 1;
        QString error;
        if ( !w.open(QDir(a[2]).filePath(QStringLiteral("s.jsonl")), h, &error) )
        {
            std::fprintf(stderr, "open: %s\n", qPrintable(error));
            return 3;
        }
        w.clipOpen(QStringLiteral("0123456789abcdef"), 1);
        w.phase(QStringLiteral("cold"));
        Presentation p;
        p.serial = 1;
        p.clipToken = QStringLiteral("0123456789abcdef");
        p.frame = 0;
        p.requestedScale = p.actualScale = 1;
        classifyPresentation(RouteKind::TextureNoReadback, false, QString(), &p);
        w.notePresentation(p);
        bool ok = false;
        if ( mode == QLatin1String("abandon") ) w.abandon(QStringLiteral("PREVIEW_EVIDENCE_SOURCE_CHANGED (fixture)"));
        else
        {
            if ( mode == QLatin1String("short-write") ) w.setWriteLimitForTest(40);
            // r2 continuation (adversary e5edc7ad A19): another writer replaces the path between the reservation's close
            // and the publication; its file must survive untouched
            const QString path = QDir(a[2]).filePath(QStringLiteral("s.jsonl"));
            if ( mode == QLatin1String("replaced") )
                w.setBeforePublishForTest([path]() {
                    QFile::remove(path);
                    QFile other(path);
                    if ( other.open(QIODevice::WriteOnly) ) other.write("other-writer\n");
                });
            // r6 (adversary 8b07f68d A6): the same other writer, in the instant after the ownership check
            // (replaced-after-check) or (Windows) after the reservation left the name (replaced-in-gap). It reports
            // whether its own replacement landed, so the test can tell which file must survive.
            bool otherWrote = false;
            const auto otherWriter = [path, &otherWrote]() {
                QFile::remove(path);
                QFile other(path);
                if ( other.open(QIODevice::WriteOnly | QIODevice::NewOnly) )
                    otherWrote = other.write("other-writer\n") == 13;
            };
            if ( mode == QLatin1String("replaced-after-check") ) w.setAfterOwnershipCheckForTest(otherWriter);
            if ( mode == QLatin1String("replaced-in-gap") ) w.setAfterReservationMovedForTest(otherWriter);
            // r17 (adversary 3f565770 A4): another writer swaps the session's TEMPORARY file for "{}\n" after its last
            // byte and before it is published (every name in the folder with "publish" in it). It reports whether its
            // bytes landed; they must never be published as a success.
            bool stagingSwapped = false;
            const QString folder = a[2];
            if ( mode == QLatin1String("staging-replaced-in-gap") )
                w.setAfterReservationMovedForTest([folder, &stagingSwapped]() {
                    const QStringList names = QDir(folder).entryList(QDir::Files | QDir::Hidden | QDir::System);
                    for ( const QString &name : names )
                    {
                        if ( !name.contains(QLatin1String("publish")) ) continue;
                        const QString staged = QDir(folder).filePath(name);
                        QFile::remove(staged);
                        QFile other(staged);
                        if ( other.open(QIODevice::WriteOnly | QIODevice::NewOnly) )
                            stagingSwapped = other.write("{}\n") == 3 || stagingSwapped;
                    }
                });
            ok = w.end();
            if ( mode == QLatin1String("replaced-after-check") || mode == QLatin1String("replaced-in-gap") )
                std::printf("other_wrote=%d ", otherWrote ? 1 : 0);
            if ( mode == QLatin1String("staging-replaced-in-gap") )
                std::printf("staging_swapped=%d ", stagingSwapped ? 1 : 0);
        }
        std::printf("ok=%d error=%s\n", ok ? 1 : 0, qPrintable(w.lastError()));
        return 0;
    }
    Args args;
    for ( int i = 1; i + 1 < a.size(); i += 2 )
    {
        const QString k = a[i], v = a[i + 1];
        if ( k == QLatin1String("--out") ) args.out = v;
        else if ( k == QLatin1String("--scenario") ) args.scenario = v;
        else if ( k == QLatin1String("--source") ) args.source = v;
        else if ( k == QLatin1String("--exe") ) args.exe = v;
        else if ( k == QLatin1String("--dll") ) args.dll = v;
        else if ( k == QLatin1String("--host") ) args.host = v;
        else if ( k == QLatin1String("--clip-a") ) { if ( !parseClip(v, &args.a) ) return 2; }
        else if ( k == QLatin1String("--clip-b") ) { if ( !parseClip(v, &args.b) ) return 2; }
        else return 2;
    }
    bool known = false;
    for ( const char *s : kScenarios ) known = known || args.scenario == QLatin1String(s);
    if ( !known || args.out.isEmpty() || args.a.token.isEmpty() || args.b.token.isEmpty() ) return 2;
    QDir().mkpath(args.out);
    const QString &mutation = args.scenario;
    if ( mutation == QLatin1String("good") )
    {
        for ( int s : { 1, 2, 4, 8 } )
        {
            mainSession(args, s, mutation);
            noReadbackSession(args, s, mutation);
        }
        return 0;
    }
    // a failure scenario writes only the one session it mutates (scale 2); the test swaps it into the good set
    const bool noReadbackMutation = mutation == QLatin1String("readback") || mutation == QLatin1String("capture-readback")
                                 || mutation == QLatin1String("missing-paint")
                                 || mutation == QLatin1String("validation-readback");
    if ( noReadbackMutation ) noReadbackSession(args, 2, mutation);
    else mainSession(args, 2, mutation);
    return 0;
}
