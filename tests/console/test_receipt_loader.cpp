#include "../common/minitest.h"
#include "../common/hash_helpers.h"
#include "../common/repo_paths.h"
#include "../common/test_artifacts.h"

#include "../../src/batch/ReceiptLoader.h"
#include "../../platform/qt/ReceiptSettings.h"

#include <QDir>
#include <QFile>
#include <QTextStream>
#include <QTemporaryDir>
#include <QString>

static QString repo_receipt_path(const QString & name)
{
    return repo_file_path(QStringLiteral("receipts/%1").arg(name));
}

static QString receipt_summary(ReceiptSettings & receipt)
{
    QString summary;
    summary += QStringLiteral("pivot=%1;").arg(receipt.pivot());
    summary += QStringLiteral("rawFixes=%1;").arg(receipt.rawFixesEnabled());
    summary += QStringLiteral("lookAssist=%1;").arg(receipt.lookAssistEnabled());
    summary += QStringLiteral("lookAssistBase=%1;").arg(receipt.lookAssistBaselineValid());
    summary += QStringLiteral("lookAssistStretchX=%1;").arg(receipt.lookAssistBaselineStretchX());
    summary += QStringLiteral("lookAssistStretchY=%1;").arg(receipt.lookAssistBaselineStretchY());
    summary += QStringLiteral("focusPixels=%1;").arg(receipt.focusPixels());
    summary += QStringLiteral("dualIso=%1;").arg(receipt.dualIso());
    summary += QStringLiteral("alias=%1;").arg(receipt.dualIsoAliasMap());
    summary += QStringLiteral("fullres=%1;").arg(receipt.dualIsoFrBlending());
    summary += QStringLiteral("rawBlack=%1;").arg(receipt.rawBlack());
    summary += QStringLiteral("rawWhite=%1;").arg(receipt.rawWhite());
    summary += QStringLiteral("cutOut=%1;").arg(receipt.cutOut());
    summary += QStringLiteral("debayer=%1;").arg(receipt.debayer());
    return summary;
}

TEST(ReceiptLoader, LoadsFastProxyReceipt)
{
    ReceiptSettings receipt;
    QString error_message;

    ASSERT_TRUE(ReceiptLoader::loadFromFile(repo_receipt_path(QStringLiteral("FastProxy.marxml")),
                                            &receipt,
                                            &error_message));
    ASSERT_FALSE(receipt.wasNeverLoaded());
    ASSERT_EQ(75, receipt.pivot());
    ASSERT_TRUE(receipt.rawFixesEnabled());
    ASSERT_EQ(1, receipt.focusPixels());
    ASSERT_EQ(143u, receipt.cutOut());
    ASSERT_EQ(static_cast<unsigned int>(2), static_cast<unsigned int>(receipt.debayer()));
    ASSERT_EQ(20470, receipt.rawBlack());
    ASSERT_EQ(2840, receipt.rawWhite());
    ASSERT_TRUE(receipt.lookAssistEnabled());
    ASSERT_FALSE(receipt.lookAssistBaselineValid());

    test_artifacts::record("receipt.fast_proxy",
                           sha256_qstring(receipt_summary(receipt)));
}

TEST(ReceiptLoader, LoadsFastProxyRcdReceipt)
{
    ReceiptSettings receipt;
    QString error_message;

    ASSERT_TRUE(ReceiptLoader::loadFromFile(repo_receipt_path(QStringLiteral("FastProxyRCD.marxml")),
                                            &receipt,
                                            &error_message));
    ASSERT_EQ(static_cast<unsigned int>(7), static_cast<unsigned int>(receipt.debayer()));
    ASSERT_EQ(1, receipt.dualIsoAliasMap());
    ASSERT_EQ(1, receipt.dualIsoFrBlending());

    test_artifacts::record("receipt.fast_proxy_rcd",
                           sha256_qstring(receipt_summary(receipt)));
}

TEST(ReceiptLoader, LoadsLookAssistReceiptState)
{
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());

    const QString receiptPath = tempDir.filePath(QStringLiteral("lookassist.marxml"));
    QFile file(receiptPath);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Text));

    QTextStream out(&file);
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out << "<receipt version=\"4\" mlvapp=\"test\">\n";
    out << "  <exposure>34</exposure>\n";
    out << "  <contrast>12</contrast>\n";
    out << "  <pivot>58</pivot>\n";
    out << "  <rawFixesEnabled>1</rawFixesEnabled>\n";
    out << "  <rawBlack>20470</rawBlack>\n";
    out << "  <rawWhite>2840</rawWhite>\n";
    out << "  <lookAssistEnabled>0</lookAssistEnabled>\n";
    out << "  <lookAssistBaselineValid>1</lookAssistBaselineValid>\n";
    out << "  <lookAssistBaselineExposure>10</lookAssistBaselineExposure>\n";
    out << "  <lookAssistBaselineContrast>-4</lookAssistBaselineContrast>\n";
    out << "  <lookAssistBaselinePivot>47</lookAssistBaselinePivot>\n";
    out << "  <lookAssistBaselineTemperature>5200</lookAssistBaselineTemperature>\n";
    out << "  <lookAssistBaselineTint>-7</lookAssistBaselineTint>\n";
    out << "  <lookAssistBaselineVibrance>5</lookAssistBaselineVibrance>\n";
    out << "  <lookAssistBaselineShadows>18</lookAssistBaselineShadows>\n";
    out << "  <lookAssistBaselineHighlights>-12</lookAssistBaselineHighlights>\n";
    out << "  <lookAssistBaselineRawBlack>20490</lookAssistBaselineRawBlack>\n";
    out << "  <lookAssistBaselineRawWhite>3021</lookAssistBaselineRawWhite>\n";
    out << "  <lookAssistBaselineStretchX>1</lookAssistBaselineStretchX>\n";
    out << "  <lookAssistBaselineStretchY>0.3333</lookAssistBaselineStretchY>\n";
    out << "</receipt>\n";
    file.close();

    ReceiptSettings receipt;
    QString error_message;
    ASSERT_TRUE(ReceiptLoader::loadFromFile(receiptPath, &receipt, &error_message));
    ASSERT_TRUE(error_message.isEmpty());
    ASSERT_FALSE(receipt.lookAssistEnabled());
    ASSERT_TRUE(receipt.lookAssistBaselineValid());
    ASSERT_EQ(10, receipt.lookAssistBaselineExposure());
    ASSERT_EQ(-4, receipt.lookAssistBaselineContrast());
    ASSERT_EQ(47, receipt.lookAssistBaselinePivot());
    ASSERT_EQ(5200, receipt.lookAssistBaselineTemperature());
    ASSERT_EQ(-7, receipt.lookAssistBaselineTint());
    ASSERT_EQ(5, receipt.lookAssistBaselineVibrance());
    ASSERT_EQ(18, receipt.lookAssistBaselineShadows());
    ASSERT_EQ(-12, receipt.lookAssistBaselineHighlights());
    ASSERT_EQ(20490, receipt.lookAssistBaselineRawBlack());
    ASSERT_EQ(3021, receipt.lookAssistBaselineRawWhite());
    ASSERT_NEAR(1.0, receipt.lookAssistBaselineStretchX(), 0.0001);
    ASSERT_NEAR(0.3333, receipt.lookAssistBaselineStretchY(), 0.0001);
}

// EXPORT-PRORES-LOOK-ASSIST-1, adversary A1 on 76653777: a compact receipt (no whitespace between elements) loses no
// element. Before the fix the walk stepped past <lookAssistEnabled> and stopped at its end element.
static bool loadReceiptText(const QByteArray & text, ReceiptSettings * receipt)
{
    QTemporaryDir tempDir;
    if (!tempDir.isValid()) return false;
    const QString receiptPath = tempDir.filePath(QStringLiteral("compact.marxml"));
    QFile file(receiptPath);
    if (!file.open(QIODevice::WriteOnly)) return false;
    file.write(text);
    file.close();
    QString error_message;
    return ReceiptLoader::loadFromFile(receiptPath, receipt, &error_message) && error_message.isEmpty();
}

// r12 (fable r11 RECEIPT-LOOKASSIST-SCAN-WALKED-AFTER-ERROR-1 = opus key3 r11 RECEIPT-OPTOUT-SCAN-WALK-ERROR-ABORT-1):
// a receipt whose base walk stops on an XML error (readElementText meets a child element). The load fails, but the
// receipt object keeps what the walk and the opt-out scan set, and the batch auto-default route (BatchRunner "using
// defaults"), the GUI default receipt and GUI Import Receipt go on with it. True when the load failed with the typed XML
// parse error, so a row that stops proving the error-stop route fails here rather than passing on another route.
static bool loadReceiptTextStoppedByError(const QByteArray & text, ReceiptSettings * receipt)
{
    QTemporaryDir tempDir;
    if (!tempDir.isValid()) return false;
    const QString receiptPath = tempDir.filePath(QStringLiteral("error-stop.marxml"));
    QFile file(receiptPath);
    if (!file.open(QIODevice::WriteOnly)) return false;
    file.write(text);
    file.close();
    QString error_message;
    const bool loaded = ReceiptLoader::loadFromFile(receiptPath, receipt, &error_message);
    return !loaded && error_message.startsWith(QStringLiteral("XML parse error"));
}

TEST(ReceiptLoader, ACompactReceiptLosesNoOptOut)
{
    ReceiptSettings receipt;
    ASSERT_TRUE(receipt.lookAssistEnabled());   // the default the skipped element used to leave
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled>0</lookAssistEnabled></receipt>"), &receipt));
    ASSERT_EQ(1u, receipt.cutIn());
    ASSERT_FALSE(receipt.lookAssistEnabled());
}

// r2 B1 (sol r1 on ed129ee1): every field other than the Look Assist opt-out is read token for token as on base
// 1a65d592, whose walk reads a compact receipt's first element and stops at the end of the next one. Reading the rest
// changed the rendered frame range with Look Assist off (base exports 1..clip end for this receipt, not 2..2).
TEST(ReceiptLoader, ACompactOffReceiptKeepsTheBaseFrameRange)
{
    ReceiptSettings defaults;
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><cutIn>2</cutIn><cutOut>2</cutOut></receipt>"),
        &receipt));
    ASSERT_FALSE(receipt.lookAssistEnabled());
    ASSERT_EQ(defaults.cutIn(), receipt.cutIn());
    ASSERT_EQ(defaults.cutOut(), receipt.cutOut());

    ReceiptSettings flavored;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><lookAssistEnabled>1</lookAssistEnabled><lookAssistFlavor>film</lookAssistFlavor>"
        "<unknownFutureTag>7</unknownFutureTag><cutIn>3</cutIn><cutOut>9</cutOut></receipt>"), &flavored));
    ASSERT_TRUE(flavored.lookAssistEnabled());
    ASSERT_EQ(defaults.lookAssistFlavor().toStdString(), flavored.lookAssistFlavor().toStdString());
    ASSERT_EQ(defaults.cutIn(), flavored.cutIn());
    ASSERT_EQ(defaults.cutOut(), flavored.cutOut());
}

// r2 B2a (sol r1 on ed129ee1): a compact namespaced extension between cutIn and the plain opt-out hides nothing.
TEST(ReceiptLoader, AnExtensionBeforeACompactOptOutDoesNotHideIt)
{
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\" xmlns:x=\"urn:metadata\"><cutIn>1</cutIn><x:lookAssistEnabled>1</x:lookAssistEnabled>"
        "<lookAssistEnabled>0</lookAssistEnabled></receipt>"), &receipt));
    ASSERT_FALSE(receipt.lookAssistEnabled());
}

// r2 B2b (sol r1 on ed129ee1): an indented extension after the plain opt-out does not overwrite it.
TEST(ReceiptLoader, AnIndentedExtensionAfterTheOptOutDoesNotOverwriteIt)
{
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\" xmlns:x=\"urn:metadata\">\n<lookAssistEnabled>0</lookAssistEnabled>\n"
        "<x:lookAssistEnabled>1</x:lookAssistEnabled>\n</receipt>\n"), &receipt));
    ASSERT_FALSE(receipt.lookAssistEnabled());

    // The last plain element still wins when it opts back in, as on base; CRLF reads the same.
    ReceiptSettings optIn;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\">\r\n<lookAssistEnabled>0</lookAssistEnabled>\r\n<lookAssistEnabled>1</lookAssistEnabled>\r\n"
        "</receipt>\r\n"), &optIn));
    ASSERT_TRUE(optIn.lookAssistEnabled());

    // With no plain element the walk's value stands: an extension opt-out base honoured stays honoured.
    ReceiptSettings extensionOff;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\" xmlns:x=\"urn:metadata\">\n<x:lookAssistEnabled>0</x:lookAssistEnabled>\n<cutIn>4</cutIn>\n"
        "</receipt>\n"), &extensionOff));
    ASSERT_FALSE(extensionOff.lookAssistEnabled());
    ASSERT_EQ(4u, extensionOff.cutIn());
}

// Adversary A5 on 16d54744: a compact namespaced extension tag with a known local name does not overwrite the field.
TEST(ReceiptLoader, ACompactNamespacedTagDoesNotOverwriteAField)
{
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\" xmlns:x=\"urn:metadata\"><lookAssistEnabled>0</lookAssistEnabled>"
        "<x:lookAssistEnabled>1</x:lookAssistEnabled></receipt>"), &receipt));
    ASSERT_FALSE(receipt.lookAssistEnabled());
}

TEST(ReceiptLoader, AnIndentedReceiptReadsAsBefore)
{
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\">\n  <cutIn>2</cutIn>\n  <lookAssistEnabled>0</lookAssistEnabled>\n  <cutOut>5</cutOut>\n</receipt>\n"),
        &receipt));
    ASSERT_EQ(2u, receipt.cutIn());
    ASSERT_FALSE(receipt.lookAssistEnabled());
    ASSERT_EQ(5u, receipt.cutOut());
}

// r3 (r2 adversary A1 on 40efaff7): a nested element named like the receipt, which the walk steps past and whose end
// stops the walk, does not hide the opt-out after it. r2 compared the stop element's name with the receipt's.
TEST(ReceiptLoader, ANestedReceiptElementDoesNotDefeatTheOptOut)
{
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><receipt/><lookAssistEnabled>0</lookAssistEnabled></receipt>"), &receipt));
    ASSERT_EQ(1u, receipt.cutIn());
    ASSERT_FALSE(receipt.lookAssistEnabled());
}

// r3 (r2 adversary A2 on 40efaff7): a malformed earlier lookAssistEnabled (a child element inside it) does not end
// the scan before a later scalar opt-out on a receipt the walk accepts.
TEST(ReceiptLoader, AMalformedEarlierOptOutDoesNotHideALaterOne)
{
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled><value/></lookAssistEnabled>"
        "<lookAssistEnabled>0</lookAssistEnabled></receipt>"), &receipt));
    ASSERT_FALSE(receipt.lookAssistEnabled());
}

// r4 (sol r3 B1 on 875d5e40): a lookAssistEnabled the base walk never reached (the compact receipt makes the walk stop
// at </cutOut>, so only the recovery scan reads it) with no integer in it (a child element, an empty element, garbage
// text) is no value, never a valid 0: Look Assist keeps its documented default (on), as on base. r10 (fable r5 B1,
// RECEIPT-LOOKASSIST-ENABLED-NONINTEGER-BASE-PARITY-1): an element the walk's own handler reads (the indented rows) reads
// as base read it, (bool)toInt() of its text, so text with no integer in it is OFF, never on.
TEST(ReceiptLoader, AMalformedOptOutNeverSwitchesLookAssistOff)
{
    ReceiptSettings defaults;
    ASSERT_TRUE(defaults.lookAssistEnabled());
    const char *const compact[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled><value/></lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled></lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled/></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>garbage</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0x</lookAssistEnabled></receipt>",
    };
    for (const char *text : compact)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_TRUE(receipt.lookAssistEnabled());
    }
    const char *const indented[] = {
        "<receipt version=\"4\">\n  <lookAssistEnabled></lookAssistEnabled>\n  <cutIn>2</cutIn>\n</receipt>\n",
        "<receipt version=\"4\">\n  <lookAssistEnabled/>\n  <cutIn>2</cutIn>\n</receipt>\n",
        "<receipt version=\"4\">\n  <lookAssistEnabled>garbage</lookAssistEnabled>\n  <cutIn>2</cutIn>\n</receipt>\n",
    };
    for (const char *text : indented)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());   // r10: base's toInt("")/toInt("garbage") is 0
        ASSERT_EQ(2u, receipt.cutIn());
    }
    // A child element inside the indented handler's element is the typed XML parse failure, as on base.
    ReceiptSettings nested;
    ASSERT_FALSE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\">\n  <lookAssistEnabled><value/></lookAssistEnabled>\n</receipt>\n"), &nested));
}

// r10 (fable r5 B1, RECEIPT-LOOKASSIST-ENABLED-NONINTEGER-BASE-PARITY-1; re-confirmed by opus r9 and fable key3 r9 on
// 632aba7b): a lookAssistEnabled the base walk reads itself reads exactly as base read it, (bool)readElementText().toInt().
// Text toInt cannot parse (false, garbage, empty, whitespace-only, self-closing) is OFF; an integer is (bool)value. Base
// read <lookAssistEnabled>false</lookAssistEnabled> as off; 632aba7b read it as on.
static QByteArray indentedFlagReceipt(const QByteArray & element)
{
    return QByteArrayLiteral("<receipt version=\"4\">\n  ") + element
         + QByteArrayLiteral("\n  <cutIn>2</cutIn>\n</receipt>\n");
}

TEST(ReceiptLoader, AFlagTheWalkReadsReadsAsBaseRead)
{
    const char *const off[] = {
        "<lookAssistEnabled>false</lookAssistEnabled>",
        "<lookAssistEnabled>garbage</lookAssistEnabled>",
        "<lookAssistEnabled></lookAssistEnabled>",
        "<lookAssistEnabled>   </lookAssistEnabled>",
        "<lookAssistEnabled/>",
        "<lookAssistEnabled> 0 </lookAssistEnabled>",
        "<lookAssistEnabled>0x1</lookAssistEnabled>",
        "<lookAssistEnabled>true</lookAssistEnabled>",
    };
    for (const char *element : off)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(indentedFlagReceipt(QByteArray(element)), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
        ASSERT_EQ(2u, receipt.cutIn());
    }
    const char *const on[] = {
        "<lookAssistEnabled>1</lookAssistEnabled>",
        "<lookAssistEnabled> 1 </lookAssistEnabled>",
        "<lookAssistEnabled>-1</lookAssistEnabled>",
        "<lookAssistEnabled>7</lookAssistEnabled>",
    };
    for (const char *element : on)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(indentedFlagReceipt(QByteArray(element)), &receipt));
        ASSERT_TRUE(receipt.lookAssistEnabled());
        ASSERT_EQ(2u, receipt.cutIn());
    }

    // The compact first element is read by the walk too (base read it, then stopped at the next element's end).
    const char *const compactOff[] = {
        "<receipt version=\"4\"><lookAssistEnabled>false</lookAssistEnabled><cutIn>2</cutIn></receipt>",
        "<receipt version=\"4\"><lookAssistEnabled/><cutIn>2</cutIn></receipt>",
        "<receipt version=\"4\"><lookAssistEnabled>garbage</lookAssistEnabled></receipt>",
        // A later element the walk never reached, with no integer in it, changes nothing (r4, sol r3 B1).
        "<receipt version=\"4\"><lookAssistEnabled>false</lookAssistEnabled><cutIn>1</cutIn>"
        "<lookAssistEnabled>garbage</lookAssistEnabled></receipt>",
    };
    for (const char *text : compactOff)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
    }
    // A later direct integer the walk never reached still wins, as a compact 0 then 1 does.
    ReceiptSettings later;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><lookAssistEnabled>false</lookAssistEnabled><cutIn>1</cutIn>"
        "<lookAssistEnabled>1</lookAssistEnabled></receipt>"), &later));
    ASSERT_TRUE(later.lookAssistEnabled());

    // Sibling in the recovery scan: when an extension makes the scan run, a plain element the walk read keeps base's
    // value there too, so a walked false is the last plain value (as a walked 0 is, r2 B2b) and never skipped for an
    // earlier 1.
    const char *const extensionOff[] = {
        "<receipt version=\"4\" xmlns:x=\"urn:metadata\">\n<lookAssistEnabled>1</lookAssistEnabled>\n"
        "<lookAssistEnabled>false</lookAssistEnabled>\n<x:lookAssistEnabled>0</x:lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\" xmlns:x=\"urn:metadata\">\n<lookAssistEnabled>1</lookAssistEnabled>\n"
        "<lookAssistEnabled>false</lookAssistEnabled>\n<x:lookAssistEnabled>1</x:lookAssistEnabled>\n</receipt>\n",
    };
    for (const char *text : extensionOff)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
    }
}

// r10 (FIX-ROUND-CLASS-SWEEP-1 item 4): a differential test over generated text. The oracle is an exact decimal reader
// written independently of Qt: surrounding XML whitespace, one optional sign, ASCII digits, a value inside int; anything
// else is no integer. It is checked against base's own expression, (bool)QString::toInt(), on every input, and the loader
// must agree with it in every layout: an element the walk reads is base's value (no integer is OFF); an element only the
// recovery scan reaches counts only when it holds an integer (otherwise the default, on, stands: r4, sol r3 B1).
static bool exactFlagInteger(const QByteArray & text, bool * nonZero)
{
    int begin = 0;
    int end = text.size();
    auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n'; };
    while (begin < end && space(text[begin])) ++begin;
    while (end > begin && space(text[end - 1])) --end;
    bool negative = false;
    if (begin < end && (text[begin] == '+' || text[begin] == '-'))
    {
        negative = text[begin] == '-';
        ++begin;
    }
    if (begin == end) return false;
    long long value = 0;
    for (int i = begin; i < end; ++i)
    {
        if (text[i] < '0' || text[i] > '9') return false;
        value = value * 10 + (text[i] - '0');
        if (value > 2147483648LL) return false;
    }
    if (!negative && value > 2147483647LL) return false;
    *nonZero = value != 0;
    return true;
}

TEST(ReceiptLoader, TheFlagMatchesAnExactOracleOnGeneratedText)
{
    QList<QByteArray> inputs = {
        "", " ", "\t\n", "0", "1", "-1", "+1", "-0", "+0", "00", "007", " 1 ", "\n0\n", "false", "true", "1 2", "--1",
        "+-1", "- 1", "1-", "0x1", "1e3", "0.5", "2147483647", "2147483648", "-2147483648", "-2147483649",
        "99999999999", "000000000001", "a", "1a",
    };
    static const char alphabet[] = " \t\n+-0123456789aefx01";
    quint32 state = 0x2545F491u;
    for (int i = 0; i < 240; ++i)
    {
        state = state * 1664525u + 1013904223u;
        const int length = int((state >> 24) % 7u);
        QByteArray text;
        for (int k = 0; k < length; ++k)
        {
            state = state * 1664525u + 1013904223u;
            text += alphabet[(state >> 24) % (sizeof(alphabet) - 1)];
        }
        inputs << text;
    }

    int index = 0;
    for (const QByteArray & text : inputs)
    {
        bool nonZero = false;
        const bool integer = exactFlagInteger(text, &nonZero);
        const bool baseValue = (bool)QString::fromLatin1(text).toInt();
        ASSERT_EQ(integer && nonZero, baseValue);   // the oracle is base's rule

        const QByteArray element = QByteArrayLiteral("<lookAssistEnabled>") + text
                                 + QByteArrayLiteral("</lookAssistEnabled>");
        const QByteArray extension = (index++ % 2) ? QByteArrayLiteral("1") : QByteArrayLiteral("0");
        const QByteArray walked[] = {
            indentedFlagReceipt(element),
            QByteArrayLiteral("<receipt version=\"4\">") + element + QByteArrayLiteral("<cutIn>2</cutIn></receipt>"),
            QByteArrayLiteral("<receipt version=\"4\" xmlns:x=\"urn:metadata\">\n") + element
                + QByteArrayLiteral("\n<x:lookAssistEnabled>") + extension
                + QByteArrayLiteral("</x:lookAssistEnabled>\n</receipt>\n"),
        };
        for (const QByteArray & receiptText : walked)
        {
            ReceiptSettings receipt;
            ASSERT_TRUE(loadReceiptText(receiptText, &receipt));
            ASSERT_EQ(baseValue, receipt.lookAssistEnabled());
        }

        ReceiptSettings scanned;
        ASSERT_TRUE(loadReceiptText(QByteArrayLiteral("<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut>")
                                    + element + QByteArrayLiteral("</receipt>"), &scanned));
        ASSERT_EQ(integer ? nonZero : true, scanned.lookAssistEnabled());

        // r12 error-stop layouts (fable r11 / opus key3 r11): the walk stops on an XML error. An element after the
        // error is no value at all (r14, adversary A1 on 4f7e7de7: the load failed and base read nothing after it), so
        // the default on stands for every generated text; one before it, and the one the walk stopped in (base's handler
        // read its text up to the child), keep base's value.
        const QByteArray afterError[] = {
            QByteArrayLiteral("<receipt version=\"4\">\n  <unknownFutureTag><child/></unknownFutureTag>\n  ") + element
                + QByteArrayLiteral("\n</receipt>\n"),
            QByteArrayLiteral("<receipt version=\"4\">\n  <cutIn>1<x/></cutIn>\n  ") + element
                + QByteArrayLiteral("\n</receipt>\n"),
            QByteArrayLiteral("<receipt version=\"4\"><cutIn>1<x/></cutIn>") + element + QByteArrayLiteral("</receipt>"),
        };
        for (const QByteArray & receiptText : afterError)
        {
            ReceiptSettings receipt;
            ASSERT_TRUE(loadReceiptTextStoppedByError(receiptText, &receipt));
            ASSERT_TRUE(receipt.lookAssistEnabled());
        }
        const QByteArray beforeError[] = {
            QByteArrayLiteral("<receipt version=\"4\">\n  ") + element
                + QByteArrayLiteral("\n  <unknownFutureTag><a/></unknownFutureTag>\n"
                                    "  <lookAssistEnabled>garbage</lookAssistEnabled>\n</receipt>\n"),
            QByteArrayLiteral("<receipt version=\"4\">\n  <lookAssistEnabled>") + extension
                + QByteArrayLiteral("</lookAssistEnabled>\n  <lookAssistEnabled>") + text
                + QByteArrayLiteral("<v/></lookAssistEnabled>\n  <lookAssistEnabled>false</lookAssistEnabled>\n</receipt>\n"),
            // r14 (adversary A1 on 92184b32): a nested flag the compact walk reads after stepping past its parent, ended
            // by the error: base set it from the text before the child, over an earlier direct flag.
            QByteArrayLiteral("<receipt version=\"4\"><lookAssistEnabled>") + extension
                + QByteArrayLiteral("</lookAssistEnabled><unknownFutureTag><lookAssistEnabled>") + text
                + QByteArrayLiteral("<v/></lookAssistEnabled></unknownFutureTag><lookAssistEnabled>1</lookAssistEnabled>"
                                    "</receipt>"),
        };
        for (const QByteArray & receiptText : beforeError)
        {
            ReceiptSettings receipt;
            ASSERT_TRUE(loadReceiptTextStoppedByError(receiptText, &receipt));
            ASSERT_EQ(baseValue, receipt.lookAssistEnabled());
        }
    }
}

// r4 (r4 adversary A1 on 07462a6a): text around a child element (mixed content) is no scalar either. The scan read
// 0<value/> as 0 (the child skipped, the text kept): it switched Look Assist off, and a later 1<value/> hid a valid
// opt-out before it.
TEST(ReceiptLoader, AMixedContentOptOutIsNoValue)
{
    const char *const on[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0<value/></lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled><value/>0</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0<value>1</value></lookAssistEnabled></receipt>",
    };
    for (const char *text : on)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_TRUE(receipt.lookAssistEnabled());
    }
    ReceiptSettings off;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0</lookAssistEnabled>"
        "<lookAssistEnabled>1<value/></lookAssistEnabled></receipt>"), &off));
    ASSERT_FALSE(off.lookAssistEnabled());
}

// r4: a valid scalar keeps its meaning next to a malformed one, in either order and either layout; surrounding
// whitespace is still a value.
TEST(ReceiptLoader, AValidOptOutSurvivesAMalformedNeighbour)
{
    const char *const off[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0</lookAssistEnabled>"
        "<lookAssistEnabled>garbage</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled/>"
        "<lookAssistEnabled>0</lookAssistEnabled></receipt>",
        "<receipt version=\"4\">\n<lookAssistEnabled>0</lookAssistEnabled>\n<lookAssistEnabled>garbage</lookAssistEnabled>\n"
        "</receipt>\n",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled> 0 </lookAssistEnabled></receipt>",
    };
    for (const char *text : off)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
    }
}

// r6 (sol r5 B1 on feabee0a): a flag element nested inside another element is no value either. The compact walk steps
// past the outer element and its handler used to read the inner zero, which the scan (direct children only) could not
// undo; a later well-formed direct element is honoured by the scan's last-wins rule, toward off only.
TEST(ReceiptLoader, ANestedFlagIsNoValue)
{
    const char *const on[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled>"
        "</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled>"
        "</lookAssistEnabled><lookAssistEnabled>1</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><unknownFutureTag><lookAssistEnabled>0</lookAssistEnabled>"
        "</unknownFutureTag></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><unknownFutureTag><lookAssistEnabled>0</lookAssistEnabled>"
        "</unknownFutureTag><lookAssistEnabled>1</lookAssistEnabled></receipt>",
    };
    for (const char *text : on)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_EQ(1u, receipt.cutIn());
        ASSERT_TRUE(receipt.lookAssistEnabled());
    }
    const char *const off[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled>"
        "</lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><unknownFutureTag><lookAssistEnabled>1</lookAssistEnabled>"
        "</unknownFutureTag><lookAssistEnabled>0</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><lookAssistEnabled>"
        "<lookAssistEnabled>1</lookAssistEnabled></lookAssistEnabled></receipt>",
    };
    for (const char *text : off)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
    }
    // Indented, the handler reaches the outer element itself: a child element in it is the typed XML parse failure, as
    // on base.
    ReceiptSettings indented;
    ASSERT_FALSE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\">\n  <lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled></lookAssistEnabled>\n"
        "</receipt>\n"), &indented));
}

// r12 (fable r11 RECEIPT-LOOKASSIST-SCAN-WALKED-AFTER-ERROR-1 = opus key3 r11 RECEIPT-OPTOUT-SCAN-WALK-ERROR-ABORT-1).
// Catalogue row: an indented receipt whose walk stops on an XML error (a direct element holding a child element), then a
// direct lookAssistEnabled with no integer in it, leaves the flag as base left it (the default, on), never off. Base
// 1a65d592 never read an element after the error; r10 read it with base's toInt rule because nothing was stepped past.
// r14 (adversary A1 on 4f7e7de7): an element after the error is no value at all, integer or not, because the load
// failed and the caller goes on with this receipt; one before it was read by the walk and keeps base's value, including
// the element the walk stopped in (base's handler read the text before its child).
TEST(ReceiptLoader, AFlagAfterTheWalkStoppedOnAnErrorNeverSwitchesLookAssistOff)
{
    const char *const on[] = {
        // The two literal inputs of the blocker.
        "<receipt version=\"4\">\n  <unknownFutureTag><child/></unknownFutureTag>\n"
        "  <lookAssistEnabled>garbage</lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\">\n  <unknownFutureTag><a/></unknownFutureTag>\n"
        "  <lookAssistEnabled>false</lookAssistEnabled>\n</receipt>\n",
        // Every no-integer spelling after the error.
        "<receipt version=\"4\">\n  <unknownFutureTag><a/></unknownFutureTag>\n"
        "  <lookAssistEnabled>true</lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\">\n  <unknownFutureTag><a/></unknownFutureTag>\n"
        "  <lookAssistEnabled></lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\">\n  <unknownFutureTag><a/></unknownFutureTag>\n  <lookAssistEnabled/>\n</receipt>\n",
        // Sibling: the walk stops in a flag holding mixed content (base read its text before the child: on).
        "<receipt version=\"4\">\n  <lookAssistEnabled>1<v/></lookAssistEnabled>\n"
        "  <lookAssistEnabled>garbage</lookAssistEnabled>\n</receipt>\n",
        // Sibling: mixed content in a known-field handler before the flag.
        "<receipt version=\"4\">\n  <cutIn>1<x/></cutIn>\n  <lookAssistEnabled>garbage</lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\">\n  <cutIn>1<x/></cutIn>\n  <lookAssistEnabled>false</lookAssistEnabled>\n</receipt>\n",
        // Compact: the walk stops in its first element, before any pass ends on a start element.
        "<receipt version=\"4\"><cutIn>1<x/></cutIn><lookAssistEnabled>garbage</lookAssistEnabled></receipt>",
        // r14 (adversary A1 on 4f7e7de7): an integer after the error is no value either. The load failed and base read
        // nothing after the error; the auto-default route goes on "using defaults" with this receipt, so an integer 0
        // there switched Look Assist off where base left it on. The literal input of A1, then its siblings.
        "<receipt version=\"4\">\n<unknownFutureTag><child/></unknownFutureTag>\n"
        "<lookAssistEnabled>0</lookAssistEnabled>\n</receipt>",
        "<receipt version=\"4\">\n  <unknownFutureTag><a/></unknownFutureTag>\n"
        "  <lookAssistEnabled>0</lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\">\n  <cutIn>1<x/></cutIn>\n  <lookAssistEnabled> 0 </lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\"><cutIn>1<x/></cutIn><lookAssistEnabled>0</lookAssistEnabled></receipt>",
        "<receipt version=\"4\">\n  <lookAssistEnabled>1<v/></lookAssistEnabled>\n"
        "  <lookAssistEnabled>0</lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\">\n  <unknownFutureTag><a/></unknownFutureTag>\n"
        "  <lookAssistEnabled>1</lookAssistEnabled>\n</receipt>\n",
        // r14 (adversary A1 on 92184b32): a nested flag the compact walk read before the error is base's value too, here
        // on over an earlier direct 0.
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><unknownFutureTag><lookAssistEnabled>1<c/>"
        "</lookAssistEnabled></unknownFutureTag></receipt>",
        // The element the walk stopped in keeps base's value, the text before its child, over an earlier walked 0.
        "<receipt version=\"4\">\n  <lookAssistEnabled>0</lookAssistEnabled>\n"
        "  <lookAssistEnabled>1<v/></lookAssistEnabled>\n</receipt>\n",
    };
    for (const char *text : on)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArray(text), &receipt));
        ASSERT_TRUE(receipt.lookAssistEnabled());
    }
    const char *const off[] = {
        // A walked opt-out before the error stands: base read it, and nothing after the error is a value (an integer 1
        // after it included, r14).
        "<receipt version=\"4\">\n  <lookAssistEnabled>0</lookAssistEnabled>\n  <unknownFutureTag><a/></unknownFutureTag>\n"
        "  <lookAssistEnabled>1</lookAssistEnabled>\n</receipt>\n",
        // r14 (adversary A1 on 92184b32, its literal input): the compact walk steps past unknownFutureTag, base's handler
        // reads the nested flag's 0 before the child and sets it off, then the error ends the load.
        "<receipt version=\"4\"><cutIn>1</cutIn><unknownFutureTag><lookAssistEnabled>0<child/></lookAssistEnabled>"
        "</unknownFutureTag></receipt>",
        "<receipt version=\"4\">\n  <lookAssistEnabled>0</lookAssistEnabled>\n  <unknownFutureTag><a/></unknownFutureTag>\n"
        "  <lookAssistEnabled>garbage</lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\">\n  <lookAssistEnabled>false</lookAssistEnabled>\n  <cutIn>1<x/></cutIn>\n"
        "  <lookAssistEnabled>true</lookAssistEnabled>\n</receipt>\n",
        // The element the walk stopped in: base read 0 before the child.
        "<receipt version=\"4\">\n  <lookAssistEnabled>1</lookAssistEnabled>\n"
        "  <lookAssistEnabled>0<v/></lookAssistEnabled>\n</receipt>\n",
        "<receipt version=\"4\">\n  <lookAssistEnabled>garbage<v/></lookAssistEnabled>\n"
        "  <lookAssistEnabled>garbage</lookAssistEnabled>\n</receipt>\n",
    };
    for (const char *text : off)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
    }
}

// r6 (adversary A1 on 624f97d7): the last plain direct element wins on or off in every layout. A direct 0, a nested 1
// the compact walk stopped in, then a direct 1 stayed off; so did a compact 0 then 1 (indented reads on), and an
// extension 0 after a plain 1 overwrote it.
TEST(ReceiptLoader, TheLastDirectFlagWinsInEveryLayout)
{
    const char *const on[] = {
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><unknownFutureTag><lookAssistEnabled>1"
        "</lookAssistEnabled></unknownFutureTag><lookAssistEnabled>1</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><lookAssistEnabled>1</lookAssistEnabled></receipt>",
        "<receipt version=\"4\" xmlns:x=\"urn:metadata\">\n<lookAssistEnabled>1</lookAssistEnabled>\n"
        "<x:lookAssistEnabled>0</x:lookAssistEnabled>\n</receipt>\n",
    };
    for (const char *text : on)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_TRUE(receipt.lookAssistEnabled());
    }
    ReceiptSettings off;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><lookAssistEnabled>1</lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled></receipt>"),
        &off));
    ASSERT_FALSE(off.lookAssistEnabled());
}

// The GUI's copy of the reader (MainWindow::readXmlElementsFromFile, not linked here) keeps the base walk and applies
// the same opt-out scan after it (r2 B1/B2), observing every pass at the loop bottom (r3 A1).
static const QString kOptOutScanCall = QStringLiteral(
    "        optOutWatch.endOfPass( Rxml );\n    }\n\n");
static const QString kOptOutApply = QStringLiteral(
    "    bool lookAssistDirect = true;\n"
    "    if( optOutWatch.lastDirectValue( Rxml, &lookAssistDirect ) )\n"
    "        receipt->setLookAssistEnabled( lookAssistDirect );");
// r6 (sol r5 B1): both handlers take a value only from a direct child of the receipt, so the GUI reader (no console
// seam) is pinned to the batch reader's guarded handler. r10 (fable r5 B1): both handlers read the value with base's
// rule through the one shared helper, (bool)toInt() of the text, so text with no integer in it is OFF in the batch
// (CDNG and rendered) and GUI readers alike; r4's skip-on-no-integer stays only in the scan, for elements base never read.
static const QString kOptOutHandler = QStringLiteral(
    "            optOutWatch.sawLookAssistEnabled( Rxml );\n"
    "            const QString lookAssistText = Rxml->readElementText();\n"
    "            optOutWatch.baseRead( lookAssistText );\n"
    "            if( optOutWatch.atDirectChild() )\n"
    "                receipt->setLookAssistEnabled( ReceiptXmlWalk::lookAssistEnabledBaseValue( lookAssistText ) );");

// r3 (r2 adversary A3 on 40efaff7): the opt-out scan re-reads the bytes the walk parsed, never the file, so a file
// saved between two reads cannot mix two versions. Every caller of the two element readers parses a QBuffer filled
// by one read of the file, and the helper opens no file.
static int countOf(const QString & text, const QString & needle)
{
    int n = 0;
    for (int at = text.indexOf(needle); at >= 0; at = text.indexOf(needle, at + needle.size())) ++n;
    return n;
}

TEST(ReceiptLoader, TheOptOutScanReadsTheWalksOwnBytes)
{
    QFile header(repo_file_path(QStringLiteral("src/batch/ReceiptXmlWalk.h")));
    ASSERT_TRUE(header.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString helper = QString::fromUtf8(header.readAll());
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("QFile file")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral(".open(")));
    ASSERT_TRUE(helper.indexOf(QStringLiteral("qobject_cast<QBuffer *>( reader->device() )")) >= 0);
    // r4 (r4 adversary A1): the scan reads the element token by token, so a child inside it is seen (readElementText
    // with SkipChildElements kept the text around a skipped child); A2's later scalar is still reached (pinned above).
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("readElementText(")));
    // r10 (fable r5 B1): base's rule is one helper, byte for byte base's expression; the scan reads an element the walk
    // read with it, and an element only the scan reaches with r4's integer-only rule (sol r3 B1), never toInt() bare.
    ASSERT_TRUE(helper.indexOf(QStringLiteral(
        "inline bool lookAssistEnabledBaseValue( const QString &text )\n{\n    return (bool)text.toInt();\n}")) >= 0);
    ASSERT_EQ(1, countOf(helper, QStringLiteral("toInt()")));
    ASSERT_TRUE(helper.indexOf(QStringLiteral(
        "if( walkedElement ) lastValue = lookAssistEnabledBaseValue( text ) ? 1 : 0;")) >= 0);
    ASSERT_TRUE(helper.indexOf(QStringLiteral(
        "else if( lookAssistEnabledValue( text, &on ) ) lastValue = on ? 1 : 0;")) >= 0);
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("text.toInt() != 0")));
    // r14 (adversary A1 on 4f7e7de7, superseding r12's integer-after-error rule): after an XML error the scan answers
    // nothing, before it touches the bytes, so the flag is what base's handler last set at any depth (A1 on 92184b32).
    const int errorReturn = helper.indexOf(QStringLiteral(
        "        if( reader->hasError() )\n        {\n            if( !m_baseRead ) return false;\n"
        "            *value = m_baseValue;\n            return true;\n        }\n"));
    ASSERT_TRUE(errorReturn >= 0);
    ASSERT_TRUE(errorReturn < helper.indexOf(QStringLiteral("qobject_cast<QBuffer *>( reader->device() )")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("walkStopOffset = reader->characterOffset();")));
    ASSERT_TRUE(helper.indexOf(QStringLiteral(
        "const bool walkedElement = walkStopOffset < 0 || scan.characterOffset() < walkStopOffset;")) >= 0);

    QFile loader(repo_file_path(QStringLiteral("src/batch/ReceiptLoader.cpp")));
    ASSERT_TRUE(loader.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString batch = QString::fromUtf8(loader.readAll());
    ASSERT_EQ(1, countOf(batch, QStringLiteral("Rxml.setDevice(&receiptBuffer);")));
    ASSERT_EQ(0, countOf(batch, QStringLiteral("Rxml.setDevice(&file);")));

    QFile gui(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(gui.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString window = QString::fromUtf8(gui.readAll());
    // Session load, default receipt and import receipt: the three callers of readXmlElementsFromFile.
    ASSERT_EQ(3, countOf(window, QStringLiteral("readXmlElementsFromFile( &Rxml,")));
    ASSERT_EQ(1, countOf(window, QStringLiteral("Rxml.setDevice(&sessionBuffer);")));
    ASSERT_EQ(2, countOf(window, QStringLiteral("Rxml.setDevice(&receiptBuffer);")));
    ASSERT_EQ(0, countOf(window, QStringLiteral("Rxml.setDevice(&file);")));
}

TEST(ReceiptLoader, TheGuiReaderUsesTheSameWalk)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(file.readAll());
    const int at = source.indexOf(QStringLiteral("void MainWindow::readXmlElementsFromFile("));
    ASSERT_TRUE(at >= 0);
    const int end = source.indexOf(QStringLiteral("\n}"), at);
    ASSERT_TRUE(end > at);
    const QString body = source.mid(at, end - at);
    const int offset = body.indexOf(QStringLiteral("ReceiptXmlWalk::OptOutWatch optOutWatch( Rxml );"));
    const int walk = body.indexOf(QStringLiteral(
        "    while( !Rxml->atEnd() && !Rxml->isEndElement() )\n    {\n        Rxml->readNext();\n\n"
        "        if( Rxml->isStartElement() && Rxml->name() == QString( \"exposure\" ) )"));
    const int scan = body.indexOf(kOptOutScanCall);
    const int apply = body.indexOf(kOptOutApply);
    ASSERT_TRUE(body.indexOf(kOptOutHandler) >= 0);
    ASSERT_TRUE(offset >= 0);
    ASSERT_TRUE(walk > offset);
    ASSERT_TRUE(scan > walk);
    ASSERT_TRUE(scan > body.lastIndexOf(QStringLiteral("Rxml->readElementText();")));
    ASSERT_TRUE(apply > scan);
    ASSERT_EQ(-1, body.indexOf(QStringLiteral("continue;")));
    ASSERT_EQ(-1, body.indexOf(QStringLiteral("walk.next(")));
    ASSERT_EQ(-1, body.indexOf(QStringLiteral("walk.settle(")));
}

// The batch reader carries the same two pieces (its behaviour is pinned by the tests above).
TEST(ReceiptLoader, TheBatchReaderKeepsTheBaseWalk)
{
    QFile file(repo_file_path(QStringLiteral("src/batch/ReceiptLoader.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(file.readAll());
    ASSERT_EQ(-1, source.indexOf(QStringLiteral("walk.next(")));
    ASSERT_EQ(-1, source.indexOf(QStringLiteral("walk.settle(")));
    const int scan = source.indexOf(kOptOutScanCall);
    ASSERT_TRUE(scan >= 0);
    ASSERT_TRUE(source.indexOf(kOptOutApply) > scan);
    ASSERT_TRUE(source.indexOf(kOptOutHandler) >= 0);
}

TEST(ReceiptLoader, MissingReceiptReturnsUsefulError)
{
    ReceiptSettings receipt;
    QString error_message;

    ASSERT_FALSE(ReceiptLoader::loadFromFile(repo_receipt_path(QStringLiteral("missing.marxml")),
                                             &receipt,
                                             &error_message));
    ASSERT_TRUE(!error_message.isEmpty());
}

TEST(ReceiptLoader, LoadsDualIsoPreviewReceiptMode)
{
    ReceiptSettings receipt;
    QString error_message;

    ASSERT_TRUE(ReceiptLoader::loadFromFile(repo_file_path(QStringLiteral("tests/fixtures/receipts/large_dual_iso_preview.marxml")),
                                            &receipt,
                                            &error_message));
    ASSERT_EQ(2, receipt.dualIso());
    ASSERT_EQ(1, receipt.dualIsoAutoCorrected());
    ASSERT_EQ(1, receipt.dualIsoInterpolation());
    ASSERT_EQ(0, receipt.dualIsoAliasMap());
    ASSERT_EQ(0, receipt.dualIsoFrBlending());
}
