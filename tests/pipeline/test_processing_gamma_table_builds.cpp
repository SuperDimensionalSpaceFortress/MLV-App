// PROCESSING-GAMMA-TABLE-REBUILD-COUNT-1: raw_processing.c builds pre_calc_gamma and pre_calc_gamma_gradient only when their
// inputs (the transfer function and the exposure factor of that table) changed. These tests count the builds and compare the
// tables of the finished object with the loops as they were before that change. No clock is read here.
#include "../common/minitest.h"

#include "mlv_pipeline_fixture.h"

#include "../../src/batch/ReceiptGradeApplier.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{

constexpr int kEntries = 65536;

struct FillCounts
{
    unsigned long main;
    unsigned long gradient;
};

FillCounts fillCounts()
{
    return { processingDebugGammaTableFillCount(), processingDebugGammaGradientTableFillCount() };
}

FillCounts fillsSince(const FillCounts & before)
{
    const FillCounts now = fillCounts();
    return { now.main - before.main, now.gradient - before.gradient };
}

std::string countText(const FillCounts & c)
{
    return "main=" + std::to_string(c.main) + " gradient=" + std::to_string(c.gradient);
}

struct ProcessingScope
{
    ProcessingScope() : p(initProcessingObject()) {}
    ~ProcessingScope() { freeProcessingObject(p); }
    ProcessingScope(const ProcessingScope &) = delete;
    ProcessingScope & operator=(const ProcessingScope &) = delete;
    processingObject_t * p;
};

// ---- The old loops -------------------------------------------------------------------------------------------------------

#define OLD_MIN(X, Y) (((X) < (Y)) ? (X) : (Y))
#define OLD_MAX(X, Y) (((X) > (Y)) ? (X) : (Y))
#define OLD_LIMIT16(X) OLD_MAX(OLD_MIN(X, 65535), 0)

// The bodies of processingSetGamma and processingSetGammaGradient before this card, on an expression compiled here from the
// object's formatted function, with the object's exposure values. OLD_LIMIT16 evaluates te_eval up to four times, as it did.
bool oldTables(const processingObject_t * processing, std::vector<uint16_t> * gamma, std::vector<uint16_t> * gradient)
{
    double x_value = 0.0;
    te_variable x = {};
    x.name = "x";
    x.address = &x_value;
    te_expr * transfer_function = te_compile(processing->transfer_function_string_formatted, &x, 1, nullptr);
    if (!transfer_function) return false;
    gamma->assign(kEntries, 0);
    gradient->assign(kEntries, 0);
    {
        double exposure_factor = pow(2.0, processing->exposure_stops);
        if (processing->exposure_stops < 0) exposure_factor = 1;
        for (int i = 0; i < 65536; ++i)
        {
            double pixel = (double)i/65535.0;
            pixel *= exposure_factor;
            x_value = pixel;
            pixel = te_eval(transfer_function) * 65535.0;
            pixel = OLD_LIMIT16(pixel);
            (*gamma)[i] = pixel;
        }
    }
    {
        double exposure_factor = pow(2.0, processing->exposure_stops+processing->gradient_exposure_stops);
        if (processing->exposure_stops < 0) exposure_factor = 1;
        for (int i = 0; i < 65536; ++i)
        {
            double pixel = (double)i/65535.0;
            pixel *= exposure_factor;
            x_value = pixel;
            (*gradient)[i] = (uint16_t)OLD_LIMIT16(65535.0 * te_eval(transfer_function));
        }
    }
    te_free(transfer_function);
    return true;
}

// "" when equal, else the case, the table, the first differing index and the number of differing entries.
std::string compareTable(const std::string & name, const char * table, const std::vector<uint16_t> & expected,
                         const uint16_t * actual)
{
    int first = -1;
    int count = 0;
    for (int i = 0; i < kEntries; ++i)
    {
        if (expected[i] == actual[i]) continue;
        if (count++ == 0) first = i;
    }
    if (count == 0) return std::string();
    return "\n  case=" + name + " table=" + table + " first_index=" + std::to_string(first) + " expected="
         + std::to_string(expected[first]) + " actual=" + std::to_string(actual[first]) + " differing_entries="
         + std::to_string(count);
}

std::string compareWithOldTables(const std::string & name, const processingObject_t * processing)
{
    std::vector<uint16_t> gamma;
    std::vector<uint16_t> gradient;
    if (!oldTables(processing, &gamma, &gradient)) return "\n  case=" + name + " the object's function does not compile";
    return compareTable(name, "pre_calc_gamma", gamma, processing->pre_calc_gamma)
         + compareTable(name, "pre_calc_gamma_gradient", gradient, processing->pre_calc_gamma_gradient);
}

// ---- The state digest ---------------------------------------------------------------------------------------------------

uint64_t fnv64(const void * data, std::size_t bytes)
{
    const unsigned char * p = static_cast<const unsigned char *>(data);
    uint64_t hash = 14695981039346656037ULL;
    for (std::size_t i = 0; i < bytes; ++i)
    {
        hash ^= p[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

void addField(std::string * line, const std::string & field, const void * data, std::size_t bytes)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(fnv64(data, bytes)));
    *line += " " + field + "=" + text;
}

std::string stateLine(const std::string & name, const processingObject_t * p)
{
    std::string line = "GAMMA_STATE case=" + name;
#define ADD_ARRAY(FIELD) addField(&line, #FIELD, p->FIELD, sizeof(p->FIELD))
#define ADD_VALUE(FIELD) addField(&line, #FIELD, &p->FIELD, sizeof(p->FIELD))
    ADD_ARRAY(pre_calc_gamma);
    ADD_ARRAY(pre_calc_gamma_gradient);
    ADD_ARRAY(pre_calc_levels);
    ADD_ARRAY(pre_calc_curve_r);
    ADD_ARRAY(pre_calc_curve_g);
    ADD_ARRAY(pre_calc_curve_b);
    for (int i = 0; i < 9; ++i)
        addField(&line, "pre_calc_matrix_" + std::to_string(i), p->pre_calc_matrix[i], kEntries * sizeof(int32_t));
    for (int i = 0; i < 9; ++i)
        addField(&line, "pre_calc_matrix_gradient_" + std::to_string(i), p->pre_calc_matrix_gradient[i],
                 kEntries * sizeof(int32_t));
    ADD_ARRAY(pre_calc_sat);
    ADD_ARRAY(pre_calc_vibrance);
    ADD_ARRAY(pre_calc_sharp_a);
    ADD_ARRAY(pre_calc_sharp_x);
    ADD_ARRAY(pre_calc_sharp_y);
    ADD_ARRAY(contrast_curve);
    ADD_ARRAY(clarity_curve);
    ADD_ARRAY(gradient_contrast_curve);
    ADD_ARRAY(shadows_highlights.shadow_highlight_curve);
    ADD_ARRAY(final_matrix);
    ADD_ARRAY(proper_wb_matrix);
    ADD_VALUE(highest_green);
    ADD_VALUE(highest_green_gradient);
    ADD_VALUE(gamma_power);
    ADD_VALUE(x_value);
#undef ADD_ARRAY
#undef ADD_VALUE
    addField(&line, "transfer_function_string", p->transfer_function_string, std::strlen(p->transfer_function_string) + 1);
    addField(&line, "transfer_function_string_formatted", p->transfer_function_string_formatted,
             std::strlen(p->transfer_function_string_formatted) + 1);
    return line;
}

// ---- The receipts --------------------------------------------------------------------------------------------------------

struct GradeCase
{
    std::string name;
    ReceiptSettings receipt;
    bool functionRefused = false;
};

ReceiptSettings defaultReceipt()
{
    ReceiptSettings r;
    r.setLookAssistEnabled(false);
    return r;
}

const char * const kTernary = "x < 0.018 ? x * 4.5 : 1.099 * pow(x, 0.45) - 0.099";
const char * const kRefusedFunction = "pow(x, 1/2.2"; // no closing bracket

// splitmix64 with a fixed seed.
struct Generator
{
    uint64_t state = 0x20261226ULL;
    int between(int first, int last)
    {
        state += 0x9E3779B97F4A7C15ULL;
        uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= z >> 31;
        return first + static_cast<int>(z % static_cast<uint64_t>(last - first + 1));
    }
};

std::vector<GradeCase> gradeCases()
{
    std::vector<GradeCase> cases;
    const auto add = [&cases](const std::string & name, const ReceiptSettings & receipt, bool refused = false)
    {
        GradeCase c;
        c.name = name;
        c.receipt = receipt;
        c.functionRefused = refused;
        cases.push_back(c);
    };

    add("default", defaultReceipt());
    for (const int gamma : { 1, 100, 315, 400 })
    {
        ReceiptSettings r = defaultReceipt();
        r.setGamma(gamma);
        add("gamma_" + std::to_string(gamma), r);
    }
    for (const int exposure : { -400, -121, -120, 0, 35, 400 })
        for (const int enabled : { 0, 1 })
            for (const int gradientExposure : { -400, -80, 0, 100, 400 })
            {
                ReceiptSettings r = defaultReceipt();
                r.setExposure(exposure);
                r.setGradientEnabled(enabled != 0);
                r.setGradientExposure(gradientExposure);
                add("exposure_" + std::to_string(exposure) + "_gradient_" + (enabled ? "on_" : "off_")
                    + std::to_string(gradientExposure), r);
            }
    const int profiles = processingGetImageProfileCount();
    for (int profile = 0; profile <= profiles; ++profile)
    {
        ReceiptSettings r = defaultReceipt();
        r.setProfile(profile);
        add("profile_" + std::to_string(profile), r);
    }
    for (int tonemap = -1; tonemap <= TONEMAP_PanasonicVLog; ++tonemap)
    {
        ReceiptSettings r = defaultReceipt();
        r.setTonemap(tonemap);
        add("tonemap_" + std::to_string(tonemap), r);
    }
    const int gamuts = processingGetGamutCount();
    for (int gamut = -1; gamut < gamuts; ++gamut)
    {
        ReceiptSettings r = defaultReceipt();
        r.setGamut(gamut);
        add("gamut_" + std::to_string(gamut), r);
    }
    const struct { const char * name; const char * text; bool refused; } functions[] = {
        { "transfer_linear", "x", false },
        { "transfer_pow", "pow(x, 1/2.2)", false },
        { "transfer_ternary", kTernary, false },
        { "transfer_refused", kRefusedFunction, true },
    };
    for (const auto & function : functions)
    {
        ReceiptSettings r = defaultReceipt();
        r.setTransferFunction(QString::fromLatin1(function.text));
        add(function.name, r, function.refused);
    }
    Generator g;
    for (int n = 0; n < 32; ++n)
    {
        ReceiptSettings r = defaultReceipt();
        r.setExposure(g.between(-400, 400));
        r.setGamma(g.between(1, 400));
        r.setGradientEnabled(g.between(0, 1) != 0);
        r.setGradientExposure(g.between(-400, 400));
        r.setGradientContrast(g.between(-100, 100));
        r.setProfile(g.between(0, profiles));
        r.setTonemap(g.between(-1, TONEMAP_PanasonicVLog));
        r.setGamut(g.between(-1, gamuts - 1));
        const int function = g.between(0, 6); // 4 and up: no function in the receipt
        if (function < 4) r.setTransferFunction(QString::fromLatin1(functions[function].text));
        r.setContrast(g.between(-100, 100));
        r.setPivot(g.between(0, 100));
        r.setTemperature(g.between(2000, 10000));
        r.setTint(g.between(-100, 100));
        r.setCamMatrixUsed(g.between(0, 2));
        r.setClarity(g.between(-100, 100));
        r.setVibrance(g.between(-100, 100));
        r.setSaturation(g.between(-100, 100));
        r.setDs(g.between(0, 100));
        r.setDr(g.between(0, 100));
        r.setLs(g.between(0, 100));
        r.setLr(g.between(0, 100));
        r.setLightening(g.between(0, 100));
        r.setShadows(g.between(-100, 100));
        r.setHighlights(g.between(-100, 100));
        r.setSharpen(g.between(0, 100));
        add("mixed_" + std::to_string(n), r, function == 3);
    }
    return cases;
}

struct GradeRun
{
    std::string setupError;
    std::string tableFailures;
    std::string refusalFailures;
    std::vector<std::string> stateLines;
    std::size_t cases = 0;
};

// Every case once, each on a fresh processing object; T4 and T6 read the same run.
const GradeRun & gradeRun()
{
    static const GradeRun run = []
    {
        GradeRun out;
        MlvPipelineFixture fixture;
        QString error;
        if (!fixture.openTinyDualIso(&error))
        {
            out.setupError = error.toStdString();
            return out;
        }
        std::vector<GradeCase> cases = gradeCases();
        out.cases = cases.size();
        for (GradeCase & c : cases)
        {
            if (!fixture.resetProcessing(&error))
            {
                out.setupError = error.toStdString();
                return out;
            }
            const ReceiptGradeResult result =
                ReceiptGradeApplier::applyGrade(&c.receipt, fixture.video(), fixture.processing());
            const bool refused = !result.unsupported.filter(QStringLiteral("transfer-function-invalid:")).isEmpty();
            if (refused != c.functionRefused) out.refusalFailures += "\n  case=" + c.name;
            out.tableFailures += compareWithOldTables(c.name, fixture.processing());
            out.stateLines.push_back(stateLine(c.name, fixture.processing()));
        }
        return out;
    }();
    return run;
}

// ---- The counting transfer function of T3 -------------------------------------------------------------------------------

unsigned long g_probeCalls = 0;

double probe(double)
{
    ++g_probeCalls;
    return 0.5;
}

} // namespace

// T1
TEST(ProcessingGammaTableBuilds, InitBuildsEachTableOnce)
{
    const FillCounts before = fillCounts();
    const ProcessingScope scope;
    const FillCounts fills = fillsSince(before);
    ASSERT_TRUE(scope.p != nullptr);
    ASSERT_EQ(std::string("main=1 gradient=1"), countText(fills));
}

// T2
TEST(ProcessingGammaTableBuilds, DefaultReceiptGradeBuildsEachTableOnce)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    ASSERT_TRUE(fixture.resetProcessing(&error));
    ReceiptSettings receipt = defaultReceipt();

    FillCounts before = fillCounts();
    ReceiptGradeApplier::applyGrade(&receipt, fixture.video(), fixture.processing());
    const FillCounts first = fillsSince(before);

    before = fillCounts();
    ReceiptGradeApplier::applyGrade(&receipt, fixture.video(), fixture.processing());
    const FillCounts second = fillsSince(before);

    ASSERT_EQ(std::string("first: main=1 gradient=1, second: main=0 gradient=0"),
              "first: " + countText(first) + ", second: " + countText(second));
}

// T3
TEST(ProcessingGammaTableBuilds, GradientFillEvaluatesTheCurveOncePerEntry)
{
    const ProcessingScope scope;
    processingObject_t * p = scope.p;
    te_variable variables[2] = {};
    variables[0].name = "x";
    variables[0].address = &p->x_value;
    variables[1].name = "probe";
    variables[1].address = reinterpret_cast<const void *>(&probe);
    variables[1].type = TE_FUNCTION1; // without TE_FLAG_PURE
    te_expr * counting = te_compile("probe(x)", variables, 2, nullptr);
    ASSERT_TRUE(counting != nullptr);

    te_expr * const own = p->transfer_function;
    p->transfer_function = counting;
    g_probeCalls = 0;
    processingSetGradientExposure(p, 0.5);
    const unsigned long calls = g_probeCalls;
    p->transfer_function = own;
    te_free(counting);

    ASSERT_EQ(65536ul, calls);
}

// T4
TEST(ProcessingGammaTableBuilds, TablesEqualTheOldFormula)
{
    const GradeRun & run = gradeRun();
    ASSERT_EQ(std::string(), run.setupError);
    std::printf("GAMMA_TABLES cases=%u\n", static_cast<unsigned>(run.cases));
    std::fflush(stdout);
    ASSERT_EQ(std::string(), run.refusalFailures);
    ASSERT_EQ(std::string(), run.tableFailures);
}

// T5
TEST(ProcessingGammaTableBuilds, StaleTableTraps)
{
    std::string failures;
    {
        const ProcessingScope scope;
        processingSetGradientExposure(scope.p, 0.5);
        failures += compareWithOldTables("exposure_a_b_a/gradient", scope.p);
        processingSetExposureStops(scope.p, 1.0);
        failures += compareWithOldTables("exposure_a_b_a/a", scope.p);
        processingSetExposureStops(scope.p, 2.5);
        failures += compareWithOldTables("exposure_a_b_a/b", scope.p);
        processingSetExposureStops(scope.p, 1.0);
        failures += compareWithOldTables("exposure_a_b_a/a_again", scope.p);
        processingSetGradientExposure(scope.p, 0.0);
        failures += compareWithOldTables("exposure_a_b_a/gradient_zero", scope.p);
    }
    {
        const ProcessingScope scope;
        char function[] = "pow(x, 1/2.2)";
        ASSERT_EQ(0, processingSetTransferFunction(scope.p, function));
        ASSERT_EQ(std::string(function), std::string(scope.p->transfer_function_string));
        failures += compareWithOldTables("new_function/set", scope.p);
        processingSetGamma(scope.p, 3.15);
        failures += compareWithOldTables("new_function/gamma", scope.p);
    }
    {
        const ProcessingScope scope;
        processingSetExposureStops(scope.p, 1.2);
        const std::string kept = scope.p->transfer_function_string_formatted;
        std::string function = kRefusedFunction;
        ASSERT_NE(0, processingSetTransferFunction(scope.p, &function[0]));
        ASSERT_EQ(kept, std::string(scope.p->transfer_function_string_formatted));
        failures += compareWithOldTables("refused_function/set", scope.p);
        processingSetGamma(scope.p, 3.15);
        failures += compareWithOldTables("refused_function/gamma", scope.p);
        processingSetExposureStops(scope.p, 0.3);
        failures += compareWithOldTables("refused_function/exposure", scope.p);
    }
    {
        const ProcessingScope scope;
        scope.p->exposure_stops = 1.7;
        processingSetGamma(scope.p, 3.15);
        failures += compareWithOldTables("exposure_written_directly", scope.p);
    }
    {
        const ProcessingScope scope;
        processingSetExposureStops(scope.p, 1.2);
        processingObject_t * clone = processingCloneForAnalysis(scope.p);
        ASSERT_TRUE(clone != nullptr);
        failures += compareWithOldTables("clone/copy", clone);
        processingSetGamma(clone, 3.15);
        failures += compareWithOldTables("clone/same_exposure", clone);
        processingSetExposureStops(clone, 0.4);
        failures += compareWithOldTables("clone/other_exposure", clone);
        char function[] = "x";
        const int refused = processingSetTransferFunction(clone, function);
        failures += compareWithOldTables("clone/other_function", clone);
        processingFreeClone(clone);
        ASSERT_EQ(0, refused);
        failures += compareWithOldTables("clone/source", scope.p);
    }
    {
        const ProcessingScope scope;
        processingSetExposureStops(scope.p, 1.0);
        processingSetGradientExposure(scope.p, 1.0);
        failures += compareWithOldTables("same_gradient_factor/before", scope.p);
        scope.p->exposure_stops = 2.0;
        scope.p->gradient_exposure_stops = 0.0;
        processingSetGamma(scope.p, 3.15);
        failures += compareWithOldTables("same_gradient_factor/after", scope.p);
        ASSERT_EQ(4.0, scope.p->x_value);
    }
    ASSERT_EQ(std::string(), failures);
}

// T5, the last trap counted: the factor of the gradient table stays 4 while the factor of the main table goes from 2 to 4.
TEST(ProcessingGammaTableBuilds, GradientTableStandsWhenOnlyTheMainFactorChanged)
{
    const ProcessingScope scope;
    processingSetExposureStops(scope.p, 1.0);
    processingSetGradientExposure(scope.p, 1.0);
    scope.p->exposure_stops = 2.0;
    scope.p->gradient_exposure_stops = 0.0;
    const FillCounts before = fillCounts();
    processingSetGamma(scope.p, 3.15);
    const FillCounts fills = fillsSince(before);
    ASSERT_EQ(4.0, scope.p->x_value);
    ASSERT_EQ(std::string("main=1 gradient=0"), countText(fills));
}

// T6: one line per T4 case. The lines of two builds are compared outside this test.
TEST(ProcessingGammaTableBuilds, StateDigest)
{
    const GradeRun & run = gradeRun();
    ASSERT_EQ(std::string(), run.setupError);
    for (const std::string & line : run.stateLines) std::printf("%s\n", line.c_str());
    std::fflush(stdout);
    ASSERT_TRUE(run.cases > 0);
    ASSERT_EQ(run.cases, run.stateLines.size());
}
