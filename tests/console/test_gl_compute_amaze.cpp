#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/GpuDebayer.h"
#include "../../platform/qt/GpuGlComputeAmaze.h"
#include "../../platform/qt/GpuGlComputeContext.h"

#include <QByteArray>
#include <QDataStream>
#include <QFile>
#include <QIODevice>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace
{
QString readRepoText(const char *relativePath)
{
    QFile file(repo_file_path(QString::fromLatin1(relativePath)));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        return QString();
    }
    return QString::fromUtf8(file.readAll());
}

/* Text of one C++ function body, from its signature prefix to the first line that is a lone
 * closing brace at column 0. Empty when the signature is absent. */
QString functionBody(const QString &text, const QString &signaturePrefix)
{
    const int start = text.indexOf(signaturePrefix);
    if (start < 0) return QString();
    const int end = text.indexOf(QStringLiteral("\n}\n"), start);
    if (end < 0) return QString();
    return text.mid(start, end - start + 2);
}

/* Shader text with // and block comments removed, so a word in a comment is not read as an
 * identifier. */
std::string stripGlslComments(const char *source)
{
    std::string out;
    const std::string s(source);
    for (size_t i = 0; i < s.size();)
    {
        if (s.compare(i, 2, "//") == 0)
        {
            while (i < s.size() && s[i] != '\n') ++i;
        }
        else if (s.compare(i, 2, "/*") == 0)
        {
            const size_t close = s.find("*/", i + 2);
            i = (close == std::string::npos) ? s.size() : close + 2;
        }
        else
        {
            out.push_back(s[i]);
            ++i;
        }
    }
    return out;
}

std::set<std::string> glslIdentifierTokens(const char *source)
{
    const std::string s = stripGlslComments(source);
    std::set<std::string> tokens;
    std::string current;
    auto flush = [&]()
    {
        if (!current.empty() && !(current[0] >= '0' && current[0] <= '9')) tokens.insert(current);
        current.clear();
    };
    for (char ch : s)
    {
        const bool word = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
            || (ch >= '0' && ch <= '9') || ch == '_';
        if (word) current.push_back(ch);
        else flush();
    }
    flush();
    return tokens;
}

/* True when every field equals a default-constructed GpuAmazeDebayerBackendTiming. */
bool timingEqualsDefault(const GpuAmazeDebayerBackendTiming &t)
{
    const GpuAmazeDebayerBackendTiming d;
    return t.available == d.available && t.uploadMs == d.uploadMs && t.kernelMs == d.kernelMs
        && t.downloadMs == d.downloadMs && t.totalMs == d.totalMs && t.probeAvailable == d.probeAvailable
        && t.probeValid == d.probeValid && t.smMhzBefore == d.smMhzBefore && t.smMhzAfter == d.smMhzAfter
        && t.deviceMs == d.deviceMs;
}

const char *shaderSource(const char *name)
{
    for (const auto &spec : GpuGlComputeAmaze::shaderSpecs())
    {
        if (std::strcmp(spec.name, name) == 0) return spec.source;
    }
    return "";
}
} // namespace

TEST(GlComputeContext, EligibilityRequiresGl43NonSoftwareNonCore)
{
    ASSERT_TRUE(GpuGlComputeContext::isEligible(4, 3, false, false));
    ASSERT_TRUE(GpuGlComputeContext::isEligible(4, 5, false, false));
    ASSERT_TRUE(GpuGlComputeContext::isEligible(4, 6, false, false));
    ASSERT_TRUE(GpuGlComputeContext::isEligible(5, 0, false, false));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(4, 3, false, false)),
              std::string(""));

    ASSERT_FALSE(GpuGlComputeContext::isEligible(4, 2, false, false));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(4, 2, false, false)),
              std::string("opengl_below_4_3"));

    ASSERT_FALSE(GpuGlComputeContext::isEligible(3, 3, false, false));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(3, 3, false, false)),
              std::string("opengl_below_4_3"));

    ASSERT_FALSE(GpuGlComputeContext::isEligible(4, 6, true, false));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(4, 6, true, false)),
              std::string("software_renderer"));

    ASSERT_FALSE(GpuGlComputeContext::isEligible(4, 6, false, true));
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(4, 6, false, true)),
              std::string("core_profile_unsupported"));

    // Software renderer takes precedence over core profile and version.
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(3, 2, true, true)),
              std::string("software_renderer"));
    // Core profile takes precedence over version.
    ASSERT_EQ(std::string(GpuGlComputeContext::computeRefusalReason(3, 2, false, true)),
              std::string("core_profile_unsupported"));
}

TEST(GlComputeContext, InitializeFailsClosedOnNullContext)
{
    GpuGlComputeContext ctx;
    QString reason;
    ASSERT_FALSE(ctx.initialize(nullptr, QStringLiteral("Test GPU"), false, &reason));
    ASSERT_FALSE(ctx.isReady());
    ASSERT_FALSE(reason.isEmpty());
}

TEST(GlComputeContext, CacheHashChangesWithInputs)
{
    const char *srcA = "#version 430\nlayout(local_size_x = 16) in; void main() {}\n";
    const char *srcB = "#version 430\nlayout(local_size_x = 32) in; void main() {}\n";

    const QString h1 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("AMD Radeon"), 4, 6, QStringLiteral("k_test"), srcA);
    const QString h2 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("Intel Arc"), 4, 6, QStringLiteral("k_test"), srcA);
    const QString h3 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("AMD Radeon"), 4, 5, QStringLiteral("k_test"), srcA);
    const QString h4 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("AMD Radeon"), 4, 6, QStringLiteral("k_other"), srcA);
    const QString h5 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("AMD Radeon"), 4, 6, QStringLiteral("k_test"), srcB);

    ASSERT_EQ(h1.size(), 64);
    ASSERT_NE(h1.toStdString(), h2.toStdString());
    ASSERT_NE(h1.toStdString(), h3.toStdString());
    ASSERT_NE(h1.toStdString(), h4.toStdString());
    ASSERT_NE(h1.toStdString(), h5.toStdString());
}

TEST(GlComputeAmaze, TileConstantsMatchPipelineContract)
{
    ASSERT_EQ(GpuGlComputeAmaze::kTileSize, 512);
    ASSERT_EQ(GpuGlComputeAmaze::kTileHalf, 256);
    ASSERT_EQ(GpuGlComputeAmaze::kTileHalo, 16);
    ASSERT_EQ(GpuGlComputeAmaze::kTileStep, 480);
    ASSERT_EQ(GpuGlComputeAmaze::kTileSamples, 512 * 512);
    ASSERT_EQ(GpuGlComputeAmaze::kHalfTileSamples, 512 * 256);
}

TEST(GlComputeAmaze, AllShadersHaveValidGlsl430ComputeStructure)
{
    const auto &specs = GpuGlComputeAmaze::shaderSpecs();
    ASSERT_EQ(specs.size(), static_cast<size_t>(28));

    std::set<std::string> names;
    for (const auto &spec : specs)
    {
        ASSERT_TRUE(spec.name != nullptr && spec.name[0] != '\0');
        ASSERT_TRUE(spec.source != nullptr && spec.source[0] != '\0');
        names.insert(std::string(spec.name));

        const QString src = QString::fromUtf8(spec.source).trimmed();
        ASSERT_TRUE(src.startsWith(QStringLiteral("#version 430")));
        ASSERT_TRUE(src.contains(QStringLiteral("layout(local_size_x =")));
        ASSERT_TRUE(src.contains(QStringLiteral("void main()")));

        // Ensure no untranslated CUDA keywords remain.
        ASSERT_FALSE(src.contains(QStringLiteral("__global__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__device__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__shared__")));
        ASSERT_FALSE(src.contains(QStringLiteral("__syncthreads")));
        ASSERT_FALSE(src.contains(QStringLiteral("blockIdx")));
        ASSERT_FALSE(src.contains(QStringLiteral("threadIdx")));
        ASSERT_FALSE(src.contains(QStringLiteral("fabsf")));
        ASSERT_FALSE(src.contains(QStringLiteral("fminf")));
    }

    ASSERT_EQ(names.size(), specs.size());
    ASSERT_TRUE(names.count("k_tile_load_float") == 1);
    ASSERT_TRUE(names.count("k_tile_load_bayer16_post_wb") == 1);
    ASSERT_TRUE(names.count("k_tile_load_bayer16_ssbo_post_wb") == 1);
    ASSERT_TRUE(names.count("k_store_tile_rgba16_post_wb_undo") == 1);

    bool checkedStore = false;
    bool checkedLoadR16 = false;
    bool checkedLoadSsbo = false;
    for (const auto &spec : specs)
    {
        const QString src = QString::fromUtf8(spec.source);
        if (std::strcmp(spec.name, "k_store_tile_rgba16_post_wb_undo") == 0)
        {
            ASSERT_TRUE(src.contains(QStringLiteral("rgba16")));
            ASSERT_TRUE(src.contains(QStringLiteral("imageStore")));
            checkedStore = true;
        }
        else if (std::strcmp(spec.name, "k_tile_load_bayer16_post_wb") == 0)
        {
            ASSERT_TRUE(src.contains(QStringLiteral("r16")));
            ASSERT_TRUE(src.contains(QStringLiteral("imageLoad")));
            checkedLoadR16 = true;
        }
        else if (std::strcmp(spec.name, "k_tile_load_bayer16_ssbo_post_wb") == 0)
        {
            ASSERT_TRUE(src.contains(QStringLiteral("inBayer16")));
            checkedLoadSsbo = true;
        }
    }
    ASSERT_TRUE(checkedStore);
    ASSERT_TRUE(checkedLoadR16);
    ASSERT_TRUE(checkedLoadSsbo);
}

TEST(GlComputeAmaze, ProjectAndDisplayWindowWiringPresent)
{
    const QString mlvPro = readRepoText("platform/qt/MLVApp.pro");
    ASSERT_FALSE(mlvPro.isEmpty());
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeContext.cpp")));
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeAmaze.cpp")));
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeContext.h")));
    ASSERT_TRUE(mlvPro.contains(QStringLiteral("GpuGlComputeAmaze.h")));

    const QString winH = readRepoText("platform/qt/GpuDisplayWindow.h");
    ASSERT_FALSE(winH.isEmpty());
    ASSERT_TRUE(winH.contains(QStringLiteral("m_supportsGl43Compute")));
    ASSERT_TRUE(winH.contains(QStringLiteral("m_gl43ComputeShaderFailed")));
    ASSERT_TRUE(winH.contains(QStringLiteral("supportsGl43ComputeIfActive")));

    const QString winCpp = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    ASSERT_FALSE(winCpp.isEmpty());
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeContext.initialize(")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeAmaze.renderPostWbGlTexture(")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_glComputeAmaze.cleanup(m_glComputeContext)")));
    ASSERT_TRUE(winCpp.contains(QStringLiteral("m_gl43ComputeShaderFailed = true")));
}

/* ---- GL-COMPUTE-AMAZE-PHASE1-1 r1: rows for adversary pass r1 on 84e4a627 (A1..A16) and Grok
 * G3/G5/G7. A finding that needs a live GL 4.3 driver is pinned at the decision it names. ---- */

TEST(GlComputeAmazeR1, A1A3PresentRouteIsOneNamedDecisionNotSelectedBySuppression)
{
    const QString winCpp = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    const QString body = functionBody(
        winCpp, QStringLiteral("bool GpuDisplayWindow::setPresentedAmazePostWbTexture("));
    ASSERT_FALSE(body.isEmpty());
    // A3: device-loss suppression must never select the GL compute route.
    ASSERT_FALSE(body.contains(QStringLiteral("llrpGpuCudaSuppressed() != 0 ||")));
    // G5: no CUDA backend probe on every presented frame.
    ASSERT_FALSE(body.contains(QStringLiteral("gpuAmazeDebayerProbeBackend()")));
    // A1: the route goes through the one admission decision.
    ASSERT_TRUE(body.contains(QStringLiteral("GpuGlComputeAmaze::presentRouteSelected(")));
}

TEST(GlComputeAmazeR1, A4FailedStoreIsNotCachedAndGpuErrorsRefuseTheFrame)
{
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    const QString alloc = functionBody(
        ctxCpp, QStringLiteral("bool GpuGlComputeContext::Ssbo::ensureAllocated("));
    ASSERT_FALSE(alloc.isEmpty());
    const int check = alloc.lastIndexOf(QStringLiteral("drainGlErrors()"));
    const int record = alloc.indexOf(QStringLiteral("byteSize = bytes;"));
    ASSERT_TRUE(check >= 0);
    // Capacity is recorded only after the store is known good.
    ASSERT_TRUE(record > check);
    ASSERT_TRUE(alloc.contains(QStringLiteral("byteSize = 0;")));

    const QString upload = functionBody(
        ctxCpp, QStringLiteral("bool GpuGlComputeContext::Ssbo::upload("));
    ASSERT_TRUE(upload.contains(QStringLiteral("drainGlErrors()")));

    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString pipeline = functionBody(
        amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::executeTilePipeline("));
    ASSERT_TRUE(pipeline.contains(QStringLiteral("drainGlErrors()")));
}

TEST(GlComputeAmazeR1, A5EveryEntryUsesTheCudaLowBlackLevelConvention)
{
    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const char *entries[] = {
        "bool GpuGlComputeAmaze::renderPostWbGlTexture(",
        "bool GpuGlComputeAmaze::renderPostWbGlTextureFromR16GlTexture(",
        "bool GpuGlComputeAmaze::renderPostWbGlTextureFromBayer16(",
    };
    for (const char *entry : entries)
    {
        const QString body = functionBody(amazeCpp, QString::fromLatin1(entry));
        ASSERT_FALSE(body.isEmpty());
        ASSERT_TRUE(body.contains(QStringLiteral("effectiveBlackLevel(blackLevel)")));
    }
}

TEST(GlComputeAmazeR1, A6InputsInsideTheHaloReflectionLimitAreRefused)
{
    GpuGlComputeContext ctx; // never initialised: no GL call is reachable
    GpuGlComputeAmaze amaze;
    std::vector<float> raw(64 * 64, 1.0f);
    std::vector<uint16_t> bayer(64 * 64, 1u);
    const double wb[3] = { 1.0, 1.0, 1.0 };
    const int dims[][2] = { { 16, 64 }, { 64, 16 }, { 32, 64 }, { 64, 32 }, { 32, 32 } };
    for (const auto &d : dims)
    {
        QString reason;
        ASSERT_FALSE(amaze.renderPostWbGlTexture(
            ctx, raw.data(), 1u, d[0], d[1], 0, wb, &reason, nullptr, nullptr));
        ASSERT_TRUE(reason.contains(QStringLiteral("invalid")));
        reason.clear();
        ASSERT_FALSE(amaze.renderPostWbGlTextureFromBayer16(
            ctx, bayer.data(), 1u, d[0], d[1], 0, wb, &reason, nullptr, nullptr));
        ASSERT_TRUE(reason.contains(QStringLiteral("invalid")));
        reason.clear();
        ASSERT_FALSE(amaze.renderPostWbGlTextureFromR16GlTexture(
            ctx, 1u, 2u, d[0], d[1], 0, wb, &reason, nullptr, nullptr));
        ASSERT_TRUE(reason.contains(QStringLiteral("invalid")));
    }
    // 33x33 clears the geometry gate and stops at the context gate.
    QString reason;
    ASSERT_FALSE(amaze.renderPostWbGlTexture(
        ctx, raw.data(), 1u, 33, 33, 0, wb, &reason, nullptr, nullptr));
    ASSERT_TRUE(reason.contains(QStringLiteral("not ready")));
}

TEST(GlComputeAmazeR1, A7ShippedShadersUseNoGlsl430ReservedWord)
{
    // GLSL 4.30 section 3.6: keywords reserved for future use; using one is a compile error.
    const char *reserved[] = {
        "common", "partition", "active", "asm", "class", "union", "enum", "typedef", "template",
        "this", "packed", "resource", "goto", "inline", "noinline", "public", "static", "extern",
        "external", "interface", "long", "short", "half", "fixed", "unsigned", "superp", "input",
        "output", "hvec2", "hvec3", "hvec4", "fvec2", "fvec3", "fvec4", "sampler3DRect",
        "filter", "sizeof", "cast", "namespace", "using", "row_major",
    };
    for (const auto &spec : GpuGlComputeAmaze::shaderSpecs())
    {
        const std::set<std::string> tokens = glslIdentifierTokens(spec.source);
        for (const char *word : reserved)
        {
            if (tokens.count(word) != 0)
            {
                throw minitest::Failure(std::string(spec.name) + " uses GLSL 4.30 reserved word '"
                                        + word + "'");
            }
        }
    }
}

TEST(GlComputeAmazeR1, A8CacheRecordIsBoundToTheRequestedProgramIdentity)
{
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    const QString load = functionBody(
        ctxCpp, QStringLiteral("bool GpuGlComputeContext::tryLoadProgramBinary("));
    ASSERT_FALSE(load.isEmpty());
    ASSERT_TRUE(load.contains(QStringLiteral("decodeProgramBinaryCacheRecord(")));
    const QString save = functionBody(
        ctxCpp, QStringLiteral("void GpuGlComputeContext::saveProgramBinary("));
    ASSERT_TRUE(save.contains(QStringLiteral("encodeProgramBinaryCacheRecord(")));
}

TEST(GlComputeAmazeR1, A9R16LoaderRoundsTheNormalisedCodeValue)
{
    const QString src = QString::fromUtf8(shaderSource("k_tile_load_bayer16_post_wb"));
    ASSERT_FALSE(src.isEmpty());
    ASSERT_TRUE(src.contains(QStringLiteral("round(double(imageLoad(uInR16")));
}

TEST(GlComputeAmazeR1, A10CpuSubmitTimeIsNotPublishedAsKernelTime)
{
    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const char *entries[] = {
        "bool GpuGlComputeAmaze::renderPostWbGlTexture(",
        "bool GpuGlComputeAmaze::renderPostWbGlTextureFromR16GlTexture(",
        "bool GpuGlComputeAmaze::renderPostWbGlTextureFromBayer16(",
    };
    for (const char *entry : entries)
    {
        const QString body = functionBody(amazeCpp, QString::fromLatin1(entry));
        ASSERT_FALSE(body.isEmpty());
        ASSERT_FALSE(body.contains(QStringLiteral("QElapsedTimer kernelTimer")));
        ASSERT_FALSE(body.contains(QStringLiteral("timing->available = true")));
    }
}

TEST(GlComputeAmazeR1, A11WorkspaceBuffersAreCoherentAcrossInvocations)
{
    const QString src = QString::fromUtf8(shaderSource("k_clear_tile"));
    ASSERT_TRUE(src.contains(QStringLiteral("coherent buffer WsFloat0")));
    ASSERT_TRUE(src.contains(QStringLiteral("coherent buffer WsFloat1")));
    ASSERT_TRUE(src.contains(QStringLiteral("coherent buffer WsUint")));
}

TEST(GlComputeAmazeR1, A12CompileFailureKeepsItsDiagnosticAcrossCleanup)
{
    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString body = functionBody(
        amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::ensurePrograms("));
    const int cleanupAt = body.indexOf(QStringLiteral("cleanup(ctx);"));
    ASSERT_TRUE(cleanupAt >= 0);
    const int returnAt = body.indexOf(QStringLiteral("return false;"), cleanupAt);
    ASSERT_TRUE(returnAt > cleanupAt);
    ASSERT_TRUE(body.mid(cleanupAt, returnAt - cleanupAt).contains(QStringLiteral("m_lastError = failure;")));
}

TEST(GlComputeAmazeR1, A13CacheHashSeparatesFieldsUnambiguously)
{
    const char *src = "#version 430\nlayout(local_size_x = 16) in; void main() {}\n";
    const QString t1 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("A"), 4, 3, QStringLiteral("B|4.3|C"), src);
    const QString t2 = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("A|4.3|B"), 4, 3, QStringLiteral("C"), src);
    ASSERT_NE(t1.toStdString(), t2.toStdString());
}

TEST(GlComputeAmazeR1, G7CacheHashCarriesTheDriverVersion)
{
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    const QString body = functionBody(
        ctxCpp, QStringLiteral("QString GpuGlComputeContext::computeCacheHash("));
    ASSERT_TRUE(body.contains(QStringLiteral("driverVersion")));
}

TEST(GlComputeAmazeR1, A16DispatchRoundUpDoesNotUseSignedAddition)
{
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    ASSERT_FALSE(ctxCpp.contains(QStringLiteral("(width + localSizeX - 1)")));
    ASSERT_FALSE(ctxCpp.contains(QStringLiteral("(height + localSizeY - 1)")));
    ASSERT_FALSE(ctxCpp.contains(QStringLiteral("(count + localSizeX - 1)")));
}

/* ---- r1 decision rows for the seams the fix adds (exhaustive or generated against an exact
 * oracle, FIX-ROUND-CLASS-SWEEP-1 item 4). ---- */

TEST(GlComputeAmazeR1, A1A3PresentRouteDecisionTruthTable)
{
    for (int bits = 0; bits < 16; ++bits)
    {
        const bool admitted = (bits & 1) != 0;
        const bool supports = (bits & 2) != 0;
        const bool failed = (bits & 4) != 0;
        const bool suppressed = (bits & 8) != 0;
        const bool expected = admitted && supports && !failed && !suppressed;
        ASSERT_EQ(expected, GpuGlComputeAmaze::presentRouteSelected(admitted, supports, failed, suppressed));
        // A3: suppression never selects the GL compute route.
        if (suppressed) ASSERT_FALSE(GpuGlComputeAmaze::presentRouteSelected(admitted, supports, failed, suppressed));
        // A1 scope: phase 1 does not admit the route, so no input selects it.
        ASSERT_FALSE(GpuGlComputeAmaze::presentRouteSelected(
            GpuGlComputeAmaze::kPresentRouteAdmitted, supports, failed, suppressed));
    }
    static_assert(!GpuGlComputeAmaze::kPresentRouteAdmitted,
                  "GL compute present route must stay off until admission is wired (A1_SCOPE)");
}

TEST(GlComputeAmazeR1, A5EffectiveBlackLevelMatchesCudaConventionOverRange)
{
    for (int b = -70000; b <= 70000; b += 7)
    {
        const int oracle = (b < 1000) ? -1000 : b;
        ASSERT_EQ(oracle, GpuGlComputeAmaze::effectiveBlackLevel(b));
    }
    ASSERT_EQ(-1000, GpuGlComputeAmaze::effectiveBlackLevel(999));
    ASSERT_EQ(1000, GpuGlComputeAmaze::effectiveBlackLevel(1000));
    // The adversary's site: post-WB 4096, black 0, WB 1 undoes to 3096 (CUDA), not 4096.
    const double undone = 4096.0 / 1.0 + static_cast<double>(GpuGlComputeAmaze::effectiveBlackLevel(0));
    ASSERT_EQ(3096, static_cast<int>(undone));
}

TEST(GlComputeAmazeR1, A6GeometryGateMatchesCudaBound)
{
    for (int w = -2; w <= 70; ++w)
    {
        for (int h = -2; h <= 70; ++h)
        {
            ASSERT_EQ(w > 32 && h > 32, GpuGlComputeAmaze::inputGeometryAccepted(w, h));
        }
    }
}

TEST(GlComputeAmazeR1, A16DispatchGroupCountMatchesWideOracle)
{
    const int counts[] = { 1, 2, 15, 16, 17, 255, 256, 257, 512, 4096, 1 << 20,
                           INT_MAX - 256, INT_MAX - 255, INT_MAX - 1, INT_MAX };
    const int locals[] = { 1, 2, 3, 16, 64, 255, 256, 1024 };
    for (int c : counts)
    {
        for (int l : locals)
        {
            const long long oracle = (static_cast<long long>(c) + l - 1) / l;
            ASSERT_EQ(static_cast<unsigned long long>(oracle),
                      static_cast<unsigned long long>(GpuGlComputeContext::dispatchGroupCount(c, l)));
        }
    }
    unsigned int seed = 12345u;
    for (int i = 0; i < 20000; ++i)
    {
        seed = seed * 1103515245u + 12345u;
        const int c = static_cast<int>(seed & 0x7fffffffu);
        seed = seed * 1103515245u + 12345u;
        const int l = 1 + static_cast<int>(seed % 4096u);
        const long long oracle = (static_cast<long long>(c) + l - 1) / l;
        ASSERT_EQ(static_cast<unsigned long long>(oracle),
                  static_cast<unsigned long long>(GpuGlComputeContext::dispatchGroupCount(c, l)));
    }
    ASSERT_EQ(0u, GpuGlComputeContext::dispatchGroupCount(0, 256));
    ASSERT_EQ(0u, GpuGlComputeContext::dispatchGroupCount(-5, 256));
    ASSERT_EQ(0u, GpuGlComputeContext::dispatchGroupCount(5, 0));
}

TEST(GlComputeAmazeR1, A8CacheRecordRefusesAnotherProgramsBinary)
{
    const QByteArray clearBinary("clear-tile-binary-bytes");
    const QString clearId = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("GPU"), 4, 6, QStringLiteral("k_clear_tile"), "src-clear", QStringLiteral("4.6 drv 1"));
    const QString loadId = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("GPU"), 4, 6, QStringLiteral("k_tile_load_float"), "src-load", QStringLiteral("4.6 drv 1"));
    const QByteArray record = GpuGlComputeContext::encodeProgramBinaryCacheRecord(clearId, 0x1234u, clearBinary);

    quint32 format = 0;
    QByteArray binary;
    ASSERT_TRUE(GpuGlComputeContext::decodeProgramBinaryCacheRecord(record, clearId, &format, &binary));
    ASSERT_EQ(0x1234u, format);
    ASSERT_TRUE(binary == clearBinary);

    // The adversary's case: k_tile_load_float's file holds k_clear_tile's record.
    ASSERT_FALSE(GpuGlComputeContext::decodeProgramBinaryCacheRecord(record, loadId, &format, &binary));
    ASSERT_FALSE(GpuGlComputeContext::decodeProgramBinaryCacheRecord(record, QString(), &format, &binary));
    // Truncated and trailing-garbage records are refused.
    ASSERT_FALSE(GpuGlComputeContext::decodeProgramBinaryCacheRecord(record.left(record.size() - 3), clearId, &format, &binary));
    ASSERT_FALSE(GpuGlComputeContext::decodeProgramBinaryCacheRecord(record + QByteArray("x"), clearId, &format, &binary));
    // A v1 record (magic, version 1, format, binary; no identity) is refused.
    QByteArray v1;
    {
        QDataStream s(&v1, QIODevice::WriteOnly);
        s.setVersion(QDataStream::Qt_5_6);
        s << quint32(0x4D4C5643u) << quint32(1u) << quint32(0x1234u) << clearBinary;
    }
    ASSERT_FALSE(GpuGlComputeContext::decodeProgramBinaryCacheRecord(v1, clearId, &format, &binary));
    const QString malformedIdentity(1, QChar(0xD800));
    ASSERT_TRUE(GpuGlComputeContext::encodeProgramBinaryCacheRecord(malformedIdentity, 1u, clearBinary).isEmpty());
    ASSERT_FALSE(GpuGlComputeContext::decodeProgramBinaryCacheRecord(record, malformedIdentity, &format, &binary));
}

TEST(GlComputeAmazeR1, G7DriverVersionChangesTheCacheHash)
{
    const char *src = "#version 430\nlayout(local_size_x = 16) in; void main() {}\n";
    const QString a = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("GPU"), 4, 6, QStringLiteral("k"), src, QStringLiteral("4.6.0 Driver 31.0.101"));
    const QString b = GpuGlComputeContext::computeCacheHash(
        QStringLiteral("GPU"), 4, 6, QStringLiteral("k"), src, QStringLiteral("4.6.0 Driver 31.0.102"));
    ASSERT_NE(a.toStdString(), b.toStdString());
}

/* ---- r1b rows: adversary pass 2 on 7f874116 (A17..A25). ---- */

TEST(GlComputeAmazeR1b, A17TextureExtentMustMatchTheRequest)
{
    const int rgba16 = 0x805B;
    const int r16 = 0x822A;
    ASSERT_TRUE(GpuGlComputeAmaze::textureExtentMatches(64, 64, rgba16, 64, 64, rgba16));
    ASSERT_FALSE(GpuGlComputeAmaze::textureExtentMatches(48, 64, rgba16, 64, 64, rgba16));
    ASSERT_FALSE(GpuGlComputeAmaze::textureExtentMatches(64, 48, rgba16, 64, 64, rgba16));
    ASSERT_FALSE(GpuGlComputeAmaze::textureExtentMatches(96, 64, rgba16, 64, 64, rgba16));
    ASSERT_FALSE(GpuGlComputeAmaze::textureExtentMatches(64, 64, r16, 64, 64, rgba16));
    ASSERT_TRUE(GpuGlComputeAmaze::textureExtentMatches(64, 64, r16, 64, 64, r16));

    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const char *entries[] = {
        "bool GpuGlComputeAmaze::renderPostWbGlTexture(",
        "bool GpuGlComputeAmaze::renderPostWbGlTextureFromR16GlTexture(",
        "bool GpuGlComputeAmaze::renderPostWbGlTextureFromBayer16(",
    };
    for (const char *entry : entries)
    {
        const QString body = functionBody(amazeCpp, QString::fromLatin1(entry));
        const int check = body.indexOf(QStringLiteral("texturesMatchRequest(ctx, outRgba16GlTexture"));
        const int dispatch = body.indexOf(QStringLiteral("executeTilePipeline("));
        ASSERT_TRUE(check >= 0 && dispatch > check);
    }
    const QString r16Body = functionBody(
        amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::renderPostWbGlTextureFromR16GlTexture("));
    ASSERT_TRUE(r16Body.contains(QStringLiteral("texturesMatchRequest(ctx, outRgba16GlTexture, inR16GlTexture")));
}

TEST(GlComputeAmazeR1b, A18OutputImageStoresAreOrderedAfterEarlierFetches)
{
    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString body = functionBody(
        amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::executeTilePipeline("));
    const int barrier = body.indexOf(QStringLiteral("ctx.memoryBarrierImage();"));
    const int firstDispatch = body.indexOf(QStringLiteral("ctx.dispatch"));
    ASSERT_TRUE(barrier >= 0 && firstDispatch > barrier);
}

TEST(GlComputeAmazeR1b, A19ResourcesAreUsedAndDeletedOnlyInTheirOwnContext)
{
    // (owner generation, current generation, wrapper context is current), exhaustive over a small domain.
    for (quint64 owner = 0; owner < 4; ++owner)
    {
        for (quint64 current = 0; current < 4; ++current)
        {
            for (int bound = 0; bound < 2; ++bound)
            {
                const bool expected = bound != 0 && current != 0 && (owner == 0 || owner == current);
                ASSERT_EQ(expected, GpuGlComputeAmaze::resourcesUsableIn(owner, current, bound != 0));
            }
        }
    }
    // r1c A27: a re-created native context re-initialises the wrapper and gets a new generation.
    ASSERT_FALSE(GpuGlComputeAmaze::resourcesUsableIn(1, 2, true));
    // Another context current (cleanup(ctxA) while B is bound): never delete.
    ASSERT_FALSE(GpuGlComputeAmaze::resourcesUsableIn(1, 1, false));

    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString ensure = functionBody(amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::ensurePrograms("));
    const QString ownerCall = QStringLiteral("resourcesUsableIn(m_ownerGeneration, ctx.generation(), ctx.isCurrent())");
    const int ownerCheck = ensure.indexOf(ownerCall);
    const int readyShortcut = ensure.indexOf(QStringLiteral("if (m_programsReady)"));
    ASSERT_TRUE(ownerCheck >= 0 && readyShortcut > ownerCheck);
    const QString cleanup = functionBody(amazeCpp, QStringLiteral("void GpuGlComputeAmaze::cleanup("));
    const int guard = cleanup.indexOf(ownerCall);
    const int del = cleanup.indexOf(QStringLiteral("ctx.deleteProgram("));
    ASSERT_TRUE(guard >= 0 && del > guard);
}

TEST(GlComputeAmazeR1b, A20WbGainsKeepTheirDoubleValueAndNonPositiveGainsAreRefused)
{
    const double ok[3] = { 1.0, 1.0 + 1.0 / 33554432.0, 1.0 };
    const double zero[3] = { 1.0, 0.0, 1.0 };
    const double negative[3] = { 1.0, 1.0, -2.0 };
    const double nanGain[3] = { 1.0, std::nan(""), 1.0 };
    ASSERT_TRUE(GpuGlComputeAmaze::wbGainsAccepted(ok));
    ASSERT_FALSE(GpuGlComputeAmaze::wbGainsAccepted(zero));
    ASSERT_FALSE(GpuGlComputeAmaze::wbGainsAccepted(negative));
    ASSERT_FALSE(GpuGlComputeAmaze::wbGainsAccepted(nanGain));
    ASSERT_FALSE(GpuGlComputeAmaze::wbGainsAccepted(nullptr));

    // Exact bit transport, checked against the reconstructed double (oracle: memcpy back).
    unsigned long long seed = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 20000; ++i)
    {
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        const double value = (i == 0) ? ok[1] : 0.25 + static_cast<double>(seed % 1000000007ull) / 1000000007.0 * 8.0;
        uint32_t lo = 0;
        uint32_t hi = 0;
        GpuGlComputeAmaze::doubleBitsWords(value, &lo, &hi);
        const uint64_t bits = (static_cast<uint64_t>(hi) << 32) | lo;
        double back = 0.0;
        std::memcpy(&back, &bits, sizeof(back));
        ASSERT_TRUE(back == value);
    }

    // No shader narrows a gain to float.
    for (const auto &spec : GpuGlComputeAmaze::shaderSpecs())
    {
        ASSERT_FALSE(QString::fromUtf8(spec.source).contains(QStringLiteral("uniform float uWb")));
    }
    ASSERT_TRUE(QString::fromUtf8(shaderSource("k_store_tile_rgba16_post_wb_undo"))
                    .contains(QStringLiteral("packDouble2x32(uWbG)")));

    // A zero gain is refused at the entry, never replaced by 1.
    GpuGlComputeContext ctx;
    GpuGlComputeAmaze amaze;
    std::vector<float> raw(64 * 64, 4096.0f);
    QString reason;
    ASSERT_FALSE(amaze.renderPostWbGlTexture(ctx, raw.data(), 1u, 64, 64, 2048, zero, &reason, nullptr, nullptr));
    ASSERT_TRUE(reason.contains(QStringLiteral("invalid")));
}

TEST(GlComputeAmazeR1b, A22FailedRenderClearsEarlierRendererAndTiming)
{
    GpuGlComputeContext ctx;
    GpuGlComputeAmaze amaze;
    std::vector<float> raw(64 * 64, 4096.0f);
    std::vector<uint16_t> bayer(64 * 64, 6144u);
    const double wb[3] = { 1.0, 1.0, 1.0 };
    for (int route = 0; route < 3; ++route)
    {
        QString renderer = QStringLiteral("CUDA fixture");
        GpuAmazeDebayerBackendTiming timing;
        timing.available = true;
        timing.kernelMs = 17.0;
        QString reason;
        bool ok = true;
        if (route == 0)
            ok = amaze.renderPostWbGlTexture(ctx, raw.data(), 1u, 64, 64, 2048, wb, &reason, &renderer, &timing);
        else if (route == 1)
            ok = amaze.renderPostWbGlTextureFromR16GlTexture(ctx, 1u, 2u, 64, 64, 2048, wb, &reason, &renderer, &timing);
        else
            ok = amaze.renderPostWbGlTextureFromBayer16(ctx, bayer.data(), 1u, 64, 64, 2048, wb, &reason, &renderer, &timing);
        ASSERT_FALSE(ok);
        ASSERT_TRUE(renderer.isEmpty());
        ASSERT_FALSE(timing.available);
        // The earlier frame's fields are reset (a reset check, not a duration claim).
        ASSERT_TRUE(timingEqualsDefault(timing));
    }
}

TEST(GlComputeAmazeR1b, A24SourceGuardsAreNotDefeatedBySpacingOrAnEntryOnlyDrain)
{
    const QString winCpp = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    const QString present = functionBody(
        winCpp, QStringLiteral("bool GpuDisplayWindow::setPresentedAmazePostWbTexture("));
    // r2 (pass r2 advisory A38): any mention, so `(gpuAmazeDebayerProbeBackend)()` or a
    // qualified call cannot slip past a call-shaped pattern.
    ASSERT_FALSE(present.contains(QRegularExpression(QStringLiteral("\\bgpuAmazeDebayerProbeBackend\\b"))));

    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString pipeline = functionBody(
        amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::executeTilePipeline("));
    ASSERT_TRUE(pipeline.trimmed().endsWith(QStringLiteral("return ctx.drainGlErrors();\n}")));
}

TEST(GlComputeAmazeR1b, A25LoneSurrogateKeysHashDistinctly)
{
    const char *src = "#version 430\nlayout(local_size_x = 16) in; void main() {}\n";
    const QString k1(QChar(static_cast<char16_t>(0xD800)));
    const QString k2(QChar(static_cast<char16_t>(0xD801)));
    const QString h1 = GpuGlComputeContext::computeCacheHash(QStringLiteral("GPU"), 4, 6, k1, src, QStringLiteral("4.6"));
    const QString h2 = GpuGlComputeContext::computeCacheHash(QStringLiteral("GPU"), 4, 6, k2, src, QStringLiteral("4.6"));
    ASSERT_NE(h1.toStdString(), h2.toStdString());
}

/* ---- r1c rows: adversary pass 3 on 62f7e93e (A26..A30). ---- */

TEST(GlComputeAmazeR1c, A26OnlyALevel0CompleteTextureIsAccepted)
{
    const int nearest = 0x2600, linear = 0x2601, nearestMipLinear = 0x2702, linearMipLinear = 0x2703;
    ASSERT_TRUE(GpuGlComputeAmaze::level0OnlyTextureComplete(nearest, 1000));
    ASSERT_TRUE(GpuGlComputeAmaze::level0OnlyTextureComplete(linear, 1000));
    ASSERT_TRUE(GpuGlComputeAmaze::level0OnlyTextureComplete(nearestMipLinear, 0));
    // The default min filter with the default max level (1000): incomplete with only level 0.
    ASSERT_FALSE(GpuGlComputeAmaze::level0OnlyTextureComplete(nearestMipLinear, 1000));
    ASSERT_FALSE(GpuGlComputeAmaze::level0OnlyTextureComplete(linearMipLinear, 1));

    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString body = functionBody(amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::texturesMatchRequest("));
    ASSERT_TRUE(body.contains(QStringLiteral("level0OnlyTextureComplete(minFilter, maxLevel)")));
}

TEST(GlComputeAmazeR1c, A28NextTileClearIsOrderedAfterTheStoreReads)
{
    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString body = functionBody(amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::executeTilePipeline("));
    const int store = body.lastIndexOf(QStringLiteral("ctx.dispatch2D(kTileSize, kTileSize, 16, 16);"));
    const int ssbo = body.indexOf(QStringLiteral("ctx.memoryBarrierSsbo();"), store);
    const int loopEnd = body.indexOf(QStringLiteral("ctx.useProgram(0);"), store);
    ASSERT_TRUE(store >= 0 && ssbo > store && loopEnd > ssbo);
}

TEST(GlComputeAmazeR1c, A29RejectedBinaryAndEarlierErrorsDoNotFailTheExtentCheck)
{
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    const QString load = functionBody(ctxCpp, QStringLiteral("bool GpuGlComputeContext::tryLoadProgramBinary("));
    const int bin = load.indexOf(QStringLiteral("glProgramBinary("));
    ASSERT_TRUE(bin >= 0 && load.indexOf(QStringLiteral("drainGlErrors()"), bin) > bin);

    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString check = functionBody(amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::texturesMatchRequest("));
    const int drain = check.indexOf(QStringLiteral("ctx.drainGlErrors();"));
    const int firstQuery = check.indexOf(QStringLiteral("glGetIntegerv("));
    ASSERT_TRUE(drain >= 0 && firstQuery > drain);
}

TEST(GlComputeAmazeR1c, A21A30BinaryCacheIsNeitherReadNorWritten)
{
    static_assert(!GpuGlComputeContext::kProgramBinaryCacheEnabled,
                  "a self-labelled cache record can install another program (A21/A30)");
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    const QString init = functionBody(ctxCpp, QStringLiteral("bool GpuGlComputeContext::initialize("));
    ASSERT_TRUE(init.contains(QStringLiteral("m_supportsProgramBinary = kProgramBinaryCacheEnabled")));
}

TEST(GlComputeAmazeR3, NativeResourceAndPresentationLifetime)
{
    const QString ctx = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    const QString destroy = functionBody(ctx, QStringLiteral("void GpuGlComputeContext::Ssbo::destroy("));
    ASSERT_TRUE(destroy.contains(QStringLiteral("ctx.isCurrent()")));
    ASSERT_TRUE(destroy.contains(QStringLiteral("ownerGeneration != ctx.generation()")));
    for (const char *name : { "GpuDisplayWindow", "GpuDisplayViewport" })
    {
        const QString path = QStringLiteral("platform/qt/") + QString::fromLatin1(name) + QStringLiteral(".cpp");
        const QString source = readRepoText(path.toLatin1().constData());
        const QString slot = QStringLiteral("&") + QString::fromLatin1(name) + QStringLiteral("::cleanupGLResources");
        ASSERT_TRUE(source.contains(slot + QStringLiteral(", Qt::UniqueConnection")));
        ASSERT_TRUE(source.contains(slot + QStringLiteral(");")));
    }
}

TEST(GlComputeAmazeR3, PartialWritesMustFitTheExistingStore)
{
    using Buffer = GpuGlComputeContext::Ssbo;
    ASSERT_TRUE(Buffer::uploadFits(4, 0, 5));
    ASSERT_TRUE(Buffer::uploadFits(4, 1, 3));
    ASSERT_FALSE(Buffer::uploadFits(4, 4, 1));
    ASSERT_FALSE(Buffer::uploadFits(4, 1, size_t(-1)));
    ASSERT_FALSE(Buffer::uploadFits(4, size_t(-1), 1));
    ASSERT_FALSE(Buffer::uploadFits(4, 0, 0));
}

/* ---- r2 rows: adversary pass 4 on b064c142 (A31, A32): toolchain portability. ---- */

namespace
{
/* The card's translation units, as compiled by MLVApp.pro, console_tests.pro and gui_tests.pro. */
const char *const kGlComputeCardFiles[] = {
    "platform/qt/GpuGlComputeAmaze.cpp",
    "platform/qt/GpuGlComputeAmaze.h",
    "platform/qt/GpuGlComputeContext.cpp",
    "platform/qt/GpuGlComputeContext.h",
    "tests/console/test_gl_compute_amaze.cpp",
};

/* The first #define (one logical line: backslash continuations joined) that holds a raw-string
 * opener of any encoding prefix (R", u8R", uR", UR", LR"), or empty when there is none. */
QString defineWithRawString(const QString &text)
{
    const QStringList lines = text.split(QLatin1Char('\n'));
    const QRegularExpression directive(QStringLiteral("^\\s*#\\s*define\\b"));
    const QRegularExpression rawOpener(QStringLiteral("(^|[^A-Za-z0-9_])(u8|u|U|L)?R\""));
    for (int i = 0; i < lines.size(); ++i)
    {
        QString logical = lines[i];
        while (logical.endsWith(QLatin1Char('\\')) && i + 1 < lines.size())
        {
            logical.chop(1);
            logical += lines[++i];
        }
        if (directive.match(logical).hasMatch() && rawOpener.match(logical).hasMatch()) return logical;
    }
    return QString();
}
} // namespace

TEST(GlComputeAmazeR2, A31NoQDataStreamVersionNewerThanTheDocumentedQt5Minimum)
{
    // docs/02-developer-guide.md: the documented Qt 5 minimum is 5.13.2, so a QDataStream
    // version enumerator for Qt 5.14 or later (or any Qt 6 one) does not compile there.
    const QRegularExpression tooNew(QStringLiteral("QDataStream::Qt_(5_1[4-9]|6_\\d+)\\b"));
    for (const char *path : kGlComputeCardFiles)
    {
        const QString text = readRepoText(path);
        ASSERT_FALSE(text.isEmpty());
        const QRegularExpressionMatch m = tooNew.match(text);
        if (m.hasMatch())
        {
            std::fprintf(stderr, "A31: %s uses %s\n", path, m.captured(0).toLatin1().constData());
        }
        ASSERT_FALSE(m.hasMatch());
    }
    // r2b A33 narrowed the encoder and decoder to the Qt 5.6 stream format (quint32 and
    // QByteArray serialise the same way from Qt 5.6 to Qt 6); see the A33 row.
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    ASSERT_EQ(2, ctxCpp.count(QStringLiteral("stream.setVersion(QDataStream::Qt_5_6);")));
}

TEST(GlComputeAmazeR2, A32NoRawStringLiteralInsideAPreprocessorDefinition)
{
    // GCC 8 (the Qt 5.15.2 + MinGW 8.1 release toolchain) rejects a multi-line raw string in a
    // #define replacement list as an unterminated raw string. Any raw string in a directive is
    // refused here, single-line included, so the class cannot come back.
    // r2 (pass r2 advisory A37): the check reads each directive as one logical line (backslash
    // continuations joined) and looks for any raw-string opener, encoding prefixes included.
    for (const char *path : kGlComputeCardFiles)
    {
        const QString text = readRepoText(path);
        ASSERT_FALSE(text.isEmpty());
        const QString hit = defineWithRawString(text);
        if (!hit.isEmpty())
        {
            std::fprintf(stderr, "A32: %s has %s\n", path, hit.toLatin1().constData());
        }
        ASSERT_TRUE(hit.isEmpty());
    }
    // The checker catches every bypass shape the pass named.
    const char *const bypasses[] = {
        "#define H R\"G(\nx\n)G\"\n",
        "#  define H u8R\"G(\nx\n)G\"\n",
        "#define H LR\"G(x)G\"\n",
        "#define H \\\n    uR\"G(x)G\"\n",
        "  #\tdefine H UR\"G(x)G\"\n",
    };
    for (const char *bypass : bypasses)
    {
        ASSERT_FALSE(defineWithRawString(QString::fromLatin1(bypass)).isEmpty());
    }
    ASSERT_TRUE(defineWithRawString(QStringLiteral("#define TILE 512\nconst char *s = R\"G(x)G\";\n")).isEmpty());
    // No shader definition is spliced from a macro or an identifier: each kSrc body is one raw string.
    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    ASSERT_FALSE(amazeCpp.contains(
        QRegularExpression(QStringLiteral("kSrc\\w+\\s*=\\s*[A-Za-z_]\\w*\\s+(u8|u|U|L)?R\""))));
}

TEST(GlComputeAmazeR2, A32EverySourceIsTheCommonHeaderFollowedByItsBody)
{
    // Control row (green before and after the A32 fix): the 28 shader sources keep their
    // bytes. Each starts with the shared header and carries exactly one #version line and
    // exactly one main(); the specs are built once and keep stable storage.
    const auto &specs = GpuGlComputeAmaze::shaderSpecs();
    ASSERT_EQ(static_cast<size_t>(28), specs.size()); // kKernelCount (private) is 28
    const std::string headerStart("\n#version 430\n#define TILE_SIZE 512\n");
    const std::string headerEnd("    return (index == 0) ? 0.13719494435797422 : 0.05640252782101291;\n}\n");
    std::set<std::string> names;
    for (const auto &spec : specs)
    {
        const std::string src(spec.source);
        ASSERT_EQ(0u, static_cast<unsigned>(src.compare(0, headerStart.size(), headerStart)));
        const size_t endAt = src.find(headerEnd);
        ASSERT_TRUE(endAt != std::string::npos);
        ASSERT_EQ(src.find("#version"), src.rfind("#version"));
        const size_t mainAt = src.find("void main()");
        ASSERT_TRUE(mainAt != std::string::npos && mainAt > endAt);
        ASSERT_EQ(mainAt, src.rfind("void main()"));
        ASSERT_TRUE(names.insert(spec.name).second);
    }
    const auto &again = GpuGlComputeAmaze::shaderSpecs();
    ASSERT_TRUE(&again == &specs);
    for (size_t i = 0; i < specs.size(); ++i)
    {
        ASSERT_TRUE(again[i].source == specs[i].source);
    }
}

/* ---- r2b rows: adversary pass r2 on 199fdb70 (A33, A34, A35). ---- */

TEST(GlComputeAmazeR2b, A33OnlyTheQt56StreamVersionAndNoApiNewerThanQt56)
{
    // docs/02-developer-guide.md: Qt 5.6 is the macOS/Linux minimum, so the only QDataStream
    // version the card may name is Qt_5_6 (quint32 and QByteArray serialise the same way from
    // Qt 5.6 to Qt 6), and no Qt API added after 5.6 may appear in the card's units.
    const QRegularExpression anyVersion(QStringLiteral("QDataStream::Qt_\\w+"));
    // Each name is split so this file does not match its own list.
    const QString newerThanQt56[] = {
        QStringLiteral("qsize") + QStringLiteral("type"),         // Qt 5.10
        QStringLiteral("QString") + QStringLiteral("View"),       // Qt 5.10
        QStringLiteral("QByteArray") + QStringLiteral("View"),    // Qt 6
        QStringLiteral("qAs") + QStringLiteral("Const"),          // Qt 5.7
        QStringLiteral("QOver") + QStringLiteral("load"),         // Qt 5.7
        QStringLiteral("qOver") + QStringLiteral("load"),         // Qt 5.7
        QStringLiteral("QRecursive") + QStringLiteral("Mutex"),   // Qt 5.14
        QStringLiteral("SkipEmpty") + QStringLiteral("Parts"),    // Qt namespace, Qt 5.14
        QStringLiteral("QRandom") + QStringLiteral("Generator"),  // Qt 5.10
        QStringLiteral("horizontal") + QStringLiteral("Advance"), // Qt 5.11
    };
    for (const char *path : kGlComputeCardFiles)
    {
        const QString text = readRepoText(path);
        ASSERT_FALSE(text.isEmpty());
        QRegularExpressionMatchIterator it = anyVersion.globalMatch(text);
        while (it.hasNext())
        {
            const QString version = it.next().captured(0);
            if (version != QStringLiteral("QDataStream::Qt_5_6"))
            {
                std::fprintf(stderr, "A33: %s uses %s\n", path, version.toLatin1().constData());
            }
            ASSERT_TRUE(version == QStringLiteral("QDataStream::Qt_5_6"));
        }
        for (const QString &name : newerThanQt56)
        {
            const bool found = text.contains(QRegularExpression(QStringLiteral("\\b") + name + QStringLiteral("\\b")));
            if (found)
            {
                std::fprintf(stderr, "A33: %s uses %s\n", path, name.toLatin1().constData());
            }
            ASSERT_FALSE(found);
        }
    }
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    ASSERT_EQ(2, ctxCpp.count(QStringLiteral("stream.setVersion(QDataStream::Qt_5_6);")));
}

TEST(GlComputeAmazeR2b, A34TextureCheckRequiresLevel0ToBeTheBaseLevel)
{
    // Image units bind level 0; with GL_TEXTURE_BASE_LEVEL above 0 the stores are ignored and
    // the loads read zero while no GL error is raised, so the check must read the base level.
    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString body = functionBody(amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::texturesMatchRequest("));
    const int query = body.indexOf(QStringLiteral("glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &baseLevel)"));
    const int decision = body.indexOf(QStringLiteral("level0IsTheBaseLevel(baseLevel)"));
    ASSERT_TRUE(query >= 0 && decision > query);
    ASSERT_TRUE(body.contains(QStringLiteral("GLint baseLevel = -1;")));
}

TEST(GlComputeAmazeR2b, A35WrapperResetsWhenItsNativeContextIsDestroyed)
{
    // QOpenGLContext::create() on a created context destroys the native context first (emitting
    // aboutToBeDestroyed) and keeps the same QObject address, so the wrapper must drop its
    // generation on that signal instead of trusting the pointer.
    const QString ctxCpp = readRepoText("platform/qt/GpuGlComputeContext.cpp");
    ASSERT_TRUE(ctxCpp.contains(QStringLiteral("&QOpenGLContext::aboutToBeDestroyed")));
    const QString init = functionBody(ctxCpp, QStringLiteral("bool GpuGlComputeContext::initialize("));
    const int watch = init.indexOf(QStringLiteral("watchNativeContext(context);"));
    const int ready = init.indexOf(QStringLiteral("m_ready = true;"));
    ASSERT_TRUE(watch >= 0 && ready > watch);
    const QString reset = functionBody(ctxCpp, QStringLiteral("void GpuGlComputeContext::reset("));
    ASSERT_TRUE(reset.contains(QStringLiteral("QObject::disconnect(m_nativeContextWatch);")));
    const QString dtor = functionBody(ctxCpp, QStringLiteral("GpuGlComputeContext::~GpuGlComputeContext("));
    ASSERT_TRUE(dtor.contains(QStringLiteral("QObject::disconnect(m_nativeContextWatch);")));
}

/* ---- r2c rows: adversary pass r2 on b7861f31 (A39, A40). ---- */

TEST(GlComputeAmazeR2c, A39TextureCheckRefusesABorderedLevel0)
{
    // A bordered level 0 (compatibility profile) discards image stores and reads zero with no
    // GL error, so the check must read GL_TEXTURE_BORDER and refuse anything but 0.
    const QString amazeCpp = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    const QString body = functionBody(amazeCpp, QStringLiteral("bool GpuGlComputeAmaze::texturesMatchRequest("));
    const int query = body.indexOf(QStringLiteral("glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_BORDER, &border)"));
    const int decision = body.indexOf(QStringLiteral("level0HasNoBorder(border)"));
    ASSERT_TRUE(query >= 0 && decision > query);
    ASSERT_TRUE(body.contains(QStringLiteral("GLint border = -1;")));
}

TEST(GlComputeAmazeR2c, A39BorderPredicateAcceptsOnlyBorderZero)
{
    // Exhaustive over -2..2 (GL allows border 0 or 1; -1 is a failed query's sentinel).
    for (int border = -2; border <= 2; ++border)
    {
        ASSERT_EQ(border == 0, GpuGlComputeAmaze::level0HasNoBorder(border));
    }
    ASSERT_FALSE(GpuGlComputeAmaze::level0HasNoBorder(INT_MIN));
    ASSERT_FALSE(GpuGlComputeAmaze::level0HasNoBorder(INT_MAX));
}

TEST(GlComputeAmazeR2c, A40NoConditionalRenderIsActiveAroundTheDispatches)
{
    // GL discards compute dispatches inside a conditional render whose query passed no samples,
    // with no error, so an entry would report a frame it never wrote. GL has no query for "is a
    // conditional render active", so the entries state the precondition, and no code in the
    // product ever begins a conditional render (so no caller can be inside one).
    const QString amazeH = readRepoText("platform/qt/GpuGlComputeAmaze.h");
    ASSERT_TRUE(amazeH.contains(QStringLiteral("Precondition (r2c A40): no conditional render is active")));
    const char *const glCallers[] = {
        "platform/qt/GpuGlComputeAmaze.cpp",
        "platform/qt/GpuGlComputeContext.cpp",
        "platform/qt/GpuDisplayWindow.cpp",
        "platform/qt/GpuDisplayViewport.cpp",
        "platform/qt/GpuPreviewProcessing.cpp",
    };
    const QRegularExpression begin(QStringLiteral("\\bglBeginConditionalRender\\w*\\b"));
    for (const char *path : glCallers)
    {
        const QString text = readRepoText(path);
        ASSERT_FALSE(text.isEmpty());
        ASSERT_FALSE(text.contains(begin));
    }
}

TEST(GlComputeAmazeR2b, A34BaseLevelPredicateAcceptsOnlyLevelZero)
{
    // Exhaustive over the queried range (-2 = a failed query's sentinel side, up to GL's default
    // max level 1000): only base level 0 lets the level-0 image binding read and write.
    for (int baseLevel = -2; baseLevel <= 1000; ++baseLevel)
    {
        ASSERT_EQ(baseLevel == 0, GpuGlComputeAmaze::level0IsTheBaseLevel(baseLevel));
    }
    ASSERT_FALSE(GpuGlComputeAmaze::level0IsTheBaseLevel(INT_MIN));
    ASSERT_FALSE(GpuGlComputeAmaze::level0IsTheBaseLevel(INT_MAX));
}

TEST(GlComputeAmazeR4, ReinitializeBeforeHybridSubmitAndRetryLostUploads)
{
    const auto win = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    const auto submit = win.section("bool GpuDisplayWindow::setPresentedRgb16(", 1, 1)
                           .section("bool GpuDisplayWindow::setPresentedAmazePostWbTexture(", 0, 0);
    ASSERT_TRUE(submit.contains("if ( !m_glInitialized ) initializeGL();"));
    ASSERT_FALSE(submit.contains("m_glInitialized = true"));
    const auto upload = win.section("void GpuDisplayWindow::updateTextureIfNeeded()", 1, 1).section("if ( m_pendingImage.isNull()", 0, 0);
    ASSERT_TRUE(upload.contains("m_replayRetryPending"));
    ASSERT_TRUE(upload.contains("scheduleFailClosedToCpuView();"));
    ASSERT_TRUE(upload.contains("update();"));
}

TEST(GlComputeAmazeR5, RetainedUploadsRefuseLostContextsOrFailedTransfers)
{
    const auto win = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    const auto vp = readRepoText("platform/qt/GpuDisplayViewport.cpp");
    ASSERT_FALSE(win.contains("while ( glGetError() != GL_NO_ERROR )"));
    for (const auto &src : {win, vp})
    {
        ASSERT_TRUE(src.contains("GpuPixelUnpackScope unpack"));
        ASSERT_TRUE(src.contains("!unpack.succeeded()"));
        ASSERT_TRUE(src.contains("GpuCurrentContextRestorer restore"));
    }
    ASSERT_TRUE(vp.contains("!viewport->hasPendingFrame()"));
    ASSERT_TRUE(vp.contains("m_uploadRetryPending = true;"));
    ASSERT_TRUE(vp.contains("!gpuPreviewProcessingLutTextureSetReady(m_lutSet, m_presentationOptions.previewProcessing)"));
    const auto viewportRetry = vp.section("const auto retryUpload = ", 1, 1).section("};", 0, 0);
    ASSERT_TRUE(viewportRetry.contains("destroyProcessingTextures();"));
    const auto windowRetry = win.section("const auto retryUpload = ", 1, 1).section("};", 0, 0);
    ASSERT_TRUE(windowRetry.contains("m_pendingDisplayHeight = pendingDisplaySize.height();"));
    ASSERT_TRUE(win.contains("QOpenGLContext::currentContext() != glContext || glContext->surface() != win"));
    const auto overlay = win.section("void GpuDisplayWindow::drawLookLabel(", 1, 1).section("void GpuDisplayWindow::paintGL(", 0, 0);
    ASSERT_TRUE(overlay.contains("GpuPixelUnpackScope unpack"));
    ASSERT_TRUE(overlay.contains("if (!unpack.succeeded()) return;"));
}

TEST(GlComputeAmazeR4, AcquisitionAndPendingPaintFailClosed)
{
    const auto amaze = readRepoText("platform/qt/GpuGlComputeAmaze.cpp");
    ASSERT_TRUE(amaze.contains("GL_TEXTURE_SPARSE_ARB, &sparse"));
    ASSERT_TRUE(amaze.contains("&& sparse == GL_FALSE"));
    const auto win = readRepoText("platform/qt/GpuDisplayWindow.cpp");
    const auto vp = readRepoText("platform/qt/GpuDisplayViewport.cpp");
    ASSERT_FALSE(win.contains("makeCurrent(), true"));
    ASSERT_FALSE(vp.contains("makeCurrent(), true"));
    const auto framebuffer = win.section("explicit WindowFramebufferScope(", 1, 1)
        .section("void bindWindow(", 0, 0);
    const int ownerCheck = framebuffer.indexOf("QOpenGLContext::currentContext() != owner");
    ASSERT_TRUE(ownerCheck >= 0);
    ASSERT_TRUE(framebuffer.indexOf("owner->functions()") > ownerCheck);
    ASSERT_TRUE(framebuffer.indexOf("owner->hasExtension(") > ownerCheck);
    ASSERT_TRUE(win.section("bool GpuDisplayWindow::paintPendingNowIfActive(", 1, 1)
                   .section("void GpuDisplayWindow::exposeEvent(", 0, 0).contains("m_composedPaint.pendingFor("));
}

TEST(GlComputeAmazeR2b, A35DestroyedNativeContextResetsTheWrapperOnce)
{
    // A never-created QOpenGLContext stands in for the native context; its aboutToBeDestroyed
    // signal is what QOpenGLContext::destroy() (and create() on a created context) emits.
    QOpenGLContext native;
    {
        GpuGlComputeContext wrapper;
        wrapper.watchNativeContext(&native);
        ASSERT_EQ(0u, static_cast<unsigned>(wrapper.nativeContextDestroyedCount()));
        emit native.aboutToBeDestroyed();
        ASSERT_EQ(1u, static_cast<unsigned>(wrapper.nativeContextDestroyedCount()));
        ASSERT_FALSE(wrapper.isReady());
        ASSERT_EQ(0u, static_cast<unsigned>(wrapper.generation()));
        ASSERT_TRUE(wrapper.glContext() == nullptr);
        ASSERT_FALSE(wrapper.isCurrent());
        // The reset disconnected the watch: a second destruction is not counted.
        emit native.aboutToBeDestroyed();
        ASSERT_EQ(1u, static_cast<unsigned>(wrapper.nativeContextDestroyedCount()));
        // Watching again and resetting by hand also disconnects.
        wrapper.watchNativeContext(&native);
        wrapper.reset();
        emit native.aboutToBeDestroyed();
        ASSERT_EQ(1u, static_cast<unsigned>(wrapper.nativeContextDestroyedCount()));
        wrapper.watchNativeContext(&native);
    }
    // The destroyed wrapper disconnected itself: emitting now touches no freed object.
    emit native.aboutToBeDestroyed();
    // A wrapper never watching anything ignores a null context.
    GpuGlComputeContext idle;
    idle.watchNativeContext(nullptr);
    ASSERT_EQ(0u, static_cast<unsigned>(idle.nativeContextDestroyedCount()));
}
