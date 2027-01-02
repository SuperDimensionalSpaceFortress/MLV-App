#include "../common/minitest.h"
#include "../common/curve_text_cases.h"
#include "../common/hash_helpers.h"
#include "../common/repo_paths.h"
#include "../common/test_artifacts.h"

#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../src/batch/ReceiptXmlWalk.h"
#include "../../platform/qt/ReceiptSettings.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QTextStream>
#include <QTemporaryDir>
#include <QString>
#include <QRegularExpression>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#include <cstdio>
#include <string>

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

static QString full_receipt_summary(ReceiptSettings & r);

// True when ReceiptLoader::loadFromFile fails with the typed XML parse error AND leaves the caller's ReceiptSettings
// untouched (sol K6 B1).
static bool loadReceiptTextStoppedByError(const QByteArray & text, ReceiptSettings * receipt)
{
    QTemporaryDir tempDir;
    if (!tempDir.isValid()) return false;
    const QString receiptPath = tempDir.filePath(QStringLiteral("error-stop.marxml"));
    QFile file(receiptPath);
    if (!file.open(QIODevice::WriteOnly)) return false;
    file.write(text);
    file.close();
    ReceiptSettings before = *receipt;
    QString error_message;
    const bool loaded = ReceiptLoader::loadFromFile(receiptPath, receipt, &error_message);
    return !loaded && error_message.startsWith(QStringLiteral("XML parse error"))
        && full_receipt_summary(*receipt) == full_receipt_summary(before);
}

// Drives the ReceiptXmlWalk::Advance + OptOutWatch element walk directly on a QBuffer to observe what the walk and
// OptOutWatch set before an XML error stops the walk (sol K6 B1 separates loadFromFile atomic commit from the
// inner element-walk error-stop behaviour).
static bool walkReceiptElementsStoppedByError(const QByteArray & text, ReceiptSettings * receipt)
{
    QByteArray bytes = text;
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::ReadOnly)) return false;
    QXmlStreamReader Rxml(&buffer);
    bool walked = false;
    while (!Rxml.atEnd())
    {
        Rxml.readNext();
        if (Rxml.isStartElement() && Rxml.name() == QStringLiteral("receipt"))
        {
            ReceiptXmlWalk::OptOutWatch optOutWatch(&Rxml);
            ReceiptXmlWalk::Advance advance;
            while (!Rxml.atEnd() && !Rxml.isEndElement())
            {
                advance.step(&Rxml);
                if (Rxml.isStartElement() && Rxml.name() == QStringLiteral("lookAssistEnabled"))
                {
                    optOutWatch.sawLookAssistEnabled(&Rxml);
                    const QString lookAssistText = Rxml.readElementText();
                    optOutWatch.baseRead(lookAssistText);
                    receipt->setLookAssistEnabled(ReceiptXmlWalk::lookAssistEnabledBaseValue(lookAssistText));
                    Rxml.readNext();
                }
                else if (Rxml.isStartElement() && Rxml.name() == QStringLiteral("cutIn"))
                {
                    receipt->setCutIn(Rxml.readElementText().toInt());
                    Rxml.readNext();
                }
                else if (Rxml.isStartElement() && Rxml.name() == QStringLiteral("cutOut"))
                {
                    receipt->setCutOut(Rxml.readElementText().toInt());
                    Rxml.readNext();
                }
                else if (Rxml.isStartElement())
                {
                    Rxml.readElementText();
                    Rxml.readNext();
                }
                advance.afterPass(&Rxml);
            }
            bool lookAssistDirect = true;
            if (optOutWatch.lastDirectValue(&Rxml, &lookAssistDirect))
                receipt->setLookAssistEnabled(lookAssistDirect);
            walked = true;
            break;
        }
    }
    return walked && Rxml.hasError();
}

// RECEIPT-XML-ADJACENT-ELEMENTS-1: true when text loads compact exactly as indented (defined with its rows below).
static bool compactLoadsAsIndented(const QByteArray & text);

TEST(ReceiptLoader, ACompactReceiptLosesNoOptOut)
{
    ReceiptSettings receipt;
    ASSERT_TRUE(receipt.lookAssistEnabled());   // the default the skipped element used to leave
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled>0</lookAssistEnabled></receipt>"), &receipt));
    ASSERT_EQ(1u, receipt.cutIn());
    ASSERT_FALSE(receipt.lookAssistEnabled());
}

// RECEIPT-XML-ADJACENT-ELEMENTS-1 retires the EXPORT-PRORES-LOOK-ASSIST-1 r2 B1 base-parity pin for compact receipts: a
// compact receipt reads every element, as the same receipt indented does, so the frame range and flavor are read.
TEST(ReceiptLoader, ACompactOffReceiptReadsTheWholeFrameRange)
{
    const QByteArray offText = QByteArrayLiteral(
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><cutIn>2</cutIn><cutOut>2</cutOut></receipt>");
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(offText, &receipt));
    ASSERT_FALSE(receipt.lookAssistEnabled());
    ASSERT_EQ(2u, receipt.cutIn());
    ASSERT_EQ(2u, receipt.cutOut());
    ASSERT_TRUE(compactLoadsAsIndented(offText));

    const QByteArray flavoredText = QByteArrayLiteral(
        "<receipt version=\"4\"><lookAssistEnabled>1</lookAssistEnabled><lookAssistFlavor>film</lookAssistFlavor>"
        "<unknownFutureTag>7</unknownFutureTag><cutIn>3</cutIn><cutOut>9</cutOut></receipt>");
    ReceiptSettings flavored;
    ASSERT_TRUE(loadReceiptText(flavoredText, &flavored));
    ASSERT_TRUE(flavored.lookAssistEnabled());
    ASSERT_EQ(std::string("film"), flavored.lookAssistFlavor().toStdString());
    ASSERT_EQ(3u, flavored.cutIn());
    ASSERT_EQ(9u, flavored.cutOut());
    ASSERT_TRUE(compactLoadsAsIndented(flavoredText));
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

// r3 (r2 adversary A2 on 40efaff7) row, RECEIPT-XML-ADJACENT-ELEMENTS-1: the walk now reaches a malformed earlier
// lookAssistEnabled (a child element inside it) in a compact receipt too, so the load is the typed XML parse failure,
// exactly as the same receipt indented; the flag is base's value of the text before the child (off).
TEST(ReceiptLoader, AMalformedEarlierOptOutStopsTheLoadAsIndented)
{
    const QByteArray text = QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled><value/></lookAssistEnabled>"
        "<lookAssistEnabled>0</lookAssistEnabled></receipt>");
    ReceiptSettings receipt;
    ASSERT_TRUE(walkReceiptElementsStoppedByError(text, &receipt));
    ASSERT_EQ(1u, receipt.cutOut());
    ASSERT_FALSE(receipt.lookAssistEnabled());
    ReceiptSettings unchanged;
    ASSERT_TRUE(loadReceiptTextStoppedByError(text, &unchanged));
    ASSERT_TRUE(compactLoadsAsIndented(text));
}

// r10 (fable r5 B1, RECEIPT-LOOKASSIST-ENABLED-NONINTEGER-BASE-PARITY-1): an element the walk's own handler reads reads
// as base read it, (bool)toInt() of its text, so text with no integer in it is OFF, never on. RECEIPT-XML-ADJACENT-
// ELEMENTS-1: the walk now reads every compact element too (r4's skip-on-no-integer existed only for elements the compact
// walk stepped past), so the compact rows read exactly as indented; a child element inside it is the XML parse failure.
TEST(ReceiptLoader, AMalformedOptOutReadsAsBaseInEveryLayout)
{
    ReceiptSettings defaults;
    ASSERT_TRUE(defaults.lookAssistEnabled());
    const char *const compact[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled></lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled/></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>garbage</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0x</lookAssistEnabled></receipt>",
    };
    for (const char *text : compact)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
        ASSERT_TRUE(compactLoadsAsIndented(QByteArray(text)));
    }
    ReceiptSettings compactNested;
    const QByteArray compactNestedText = QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled><value/></lookAssistEnabled></receipt>");
    ASSERT_TRUE(loadReceiptTextStoppedByError(compactNestedText, &compactNested));
    ASSERT_TRUE(compactLoadsAsIndented(compactNestedText));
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

        // RECEIPT-XML-ADJACENT-ELEMENTS-1: the compact walk reads an element after two siblings itself, so it is base's
        // value too (it used to be reached only by the recovery scan, with r4's integer-only rule).
        ReceiptSettings scanned;
        ASSERT_TRUE(loadReceiptText(QByteArrayLiteral("<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut>")
                                    + element + QByteArrayLiteral("</receipt>"), &scanned));
        ASSERT_EQ(baseValue, scanned.lookAssistEnabled());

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
            ASSERT_TRUE(walkReceiptElementsStoppedByError(receiptText, &receipt));
            ASSERT_TRUE(receipt.lookAssistEnabled());
            ASSERT_TRUE(loadReceiptTextStoppedByError(receiptText, &receipt));
        }
        const QByteArray beforeError[] = {
            QByteArrayLiteral("<receipt version=\"4\">\n  ") + element
                + QByteArrayLiteral("\n  <unknownFutureTag><a/></unknownFutureTag>\n"
                                    "  <lookAssistEnabled>garbage</lookAssistEnabled>\n</receipt>\n"),
            QByteArrayLiteral("<receipt version=\"4\">\n  <lookAssistEnabled>") + extension
                + QByteArrayLiteral("</lookAssistEnabled>\n  <lookAssistEnabled>") + text
                + QByteArrayLiteral("<v/></lookAssistEnabled>\n  <lookAssistEnabled>false</lookAssistEnabled>\n</receipt>\n"),
        };
        for (const QByteArray & receiptText : beforeError)
        {
            ReceiptSettings receipt;
            ASSERT_TRUE(walkReceiptElementsStoppedByError(receiptText, &receipt));
            ASSERT_EQ(baseValue, receipt.lookAssistEnabled());
            ReceiptSettings unchanged;
            ASSERT_TRUE(loadReceiptTextStoppedByError(receiptText, &unchanged));
        }
        // r14 row (adversary A1 on 92184b32), RECEIPT-XML-ADJACENT-ELEMENTS-1: the compact walk no longer steps past
        // unknownFutureTag into its nested flag; the catch-all reads unknownFutureTag and stops on the child element, as
        // indented, so the flag is the earlier direct one.
        const QByteArray nestedAfterDirect = QByteArrayLiteral("<receipt version=\"4\"><lookAssistEnabled>") + extension
            + QByteArrayLiteral("</lookAssistEnabled><unknownFutureTag><lookAssistEnabled>") + text
            + QByteArrayLiteral("<v/></lookAssistEnabled></unknownFutureTag><lookAssistEnabled>1</lookAssistEnabled>"
                                "</receipt>");
        ReceiptSettings nested;
        ASSERT_TRUE(walkReceiptElementsStoppedByError(nestedAfterDirect, &nested));
        ASSERT_EQ(extension == QByteArrayLiteral("1"), nested.lookAssistEnabled());
        ReceiptSettings unchangedNested;
        ASSERT_TRUE(loadReceiptTextStoppedByError(nestedAfterDirect, &unchangedNested));
        ASSERT_TRUE(compactLoadsAsIndented(nestedAfterDirect));
    }
}

// r4 (r4 adversary A1 on 07462a6a) rows, RECEIPT-XML-ADJACENT-ELEMENTS-1: the compact walk now reads a flag holding
// mixed content itself, as indented, so the load is the typed XML parse failure and the flag is base's value of the text
// before the child (the error-stop rule of r12/r14).
TEST(ReceiptLoader, AMixedContentOptOutStopsTheLoadAsIndented)
{
    const char *const off[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0<value/></lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled><value/>0</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0<value>1</value></lookAssistEnabled></receipt>",
    };
    for (const char *text : off)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(walkReceiptElementsStoppedByError(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
        ReceiptSettings unchanged;
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArray(text), &unchanged));
        ASSERT_TRUE(compactLoadsAsIndented(QByteArray(text)));
    }
    const QByteArray onText = QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><cutOut>1</cutOut><lookAssistEnabled>0</lookAssistEnabled>"
        "<lookAssistEnabled>1<value/></lookAssistEnabled></receipt>");
    ReceiptSettings on;
    ASSERT_TRUE(walkReceiptElementsStoppedByError(onText, &on));
    ASSERT_TRUE(on.lookAssistEnabled());
    ReceiptSettings unchangedOn;
    ASSERT_TRUE(loadReceiptTextStoppedByError(onText, &unchangedOn));
    ASSERT_TRUE(compactLoadsAsIndented(onText));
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

// r6 (sol r5 B1 on feabee0a) rows, RECEIPT-XML-ADJACENT-ELEMENTS-1: the compact walk no longer steps past the outer
// element into a nested flag; its handler (or the catch-all) reads the outer element and stops on the child element, so
// every row is the typed XML parse failure exactly as the same receipt indented. The flag is base's: the text before the
// child when the outer element is a lookAssistEnabled (empty: off), else the earlier direct value or the default.
TEST(ReceiptLoader, ANestedFlagStopsTheLoadAsIndented)
{
    const char *const on[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><unknownFutureTag><lookAssistEnabled>0</lookAssistEnabled>"
        "</unknownFutureTag></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><unknownFutureTag><lookAssistEnabled>0</lookAssistEnabled>"
        "</unknownFutureTag><lookAssistEnabled>1</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><unknownFutureTag><lookAssistEnabled>1</lookAssistEnabled>"
        "</unknownFutureTag><lookAssistEnabled>0</lookAssistEnabled></receipt>",
    };
    for (const char *text : on)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(walkReceiptElementsStoppedByError(QByteArray(text), &receipt));
        ASSERT_EQ(1u, receipt.cutIn());
        ASSERT_TRUE(receipt.lookAssistEnabled());
        ReceiptSettings unchanged;
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArray(text), &unchanged));
        ASSERT_TRUE(compactLoadsAsIndented(QByteArray(text)));
    }
    const char *const off[] = {
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled>"
        "</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled>"
        "</lookAssistEnabled><lookAssistEnabled>1</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled>"
        "</lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled></receipt>",
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><lookAssistEnabled>"
        "<lookAssistEnabled>1</lookAssistEnabled></lookAssistEnabled></receipt>",
    };
    for (const char *text : off)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(walkReceiptElementsStoppedByError(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
        ReceiptSettings unchanged;
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArray(text), &unchanged));
        ASSERT_TRUE(compactLoadsAsIndented(QByteArray(text)));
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
        // r14 (adversary A1 on 92184b32) row, RECEIPT-XML-ADJACENT-ELEMENTS-1: the compact walk no longer steps past
        // unknownFutureTag; the catch-all stops on its child element before any flag was read, as indented.
        "<receipt version=\"4\"><cutIn>1</cutIn><unknownFutureTag><lookAssistEnabled>0<child/></lookAssistEnabled>"
        "</unknownFutureTag></receipt>",
        // The element the walk stopped in keeps base's value, the text before its child, over an earlier walked 0.
        "<receipt version=\"4\">\n  <lookAssistEnabled>0</lookAssistEnabled>\n"
        "  <lookAssistEnabled>1<v/></lookAssistEnabled>\n</receipt>\n",
    };
    for (const char *text : on)
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(walkReceiptElementsStoppedByError(QByteArray(text), &receipt));
        ASSERT_TRUE(receipt.lookAssistEnabled());
        ReceiptSettings unchanged;
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArray(text), &unchanged));
    }
    const char *const off[] = {
        // A walked opt-out before the error stands: base read it, and nothing after the error is a value (an integer 1
        // after it included, r14).
        "<receipt version=\"4\">\n  <lookAssistEnabled>0</lookAssistEnabled>\n  <unknownFutureTag><a/></unknownFutureTag>\n"
        "  <lookAssistEnabled>1</lookAssistEnabled>\n</receipt>\n",
        // r14 (adversary A1 on 92184b32) row, RECEIPT-XML-ADJACENT-ELEMENTS-1: the walk read the direct 0, then the
        // catch-all stops on unknownFutureTag's child element, as indented; the nested 1 is never read.
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><unknownFutureTag><lookAssistEnabled>1<c/>"
        "</lookAssistEnabled></unknownFutureTag></receipt>",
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
        ASSERT_TRUE(walkReceiptElementsStoppedByError(QByteArray(text), &receipt));
        ASSERT_FALSE(receipt.lookAssistEnabled());
        ReceiptSettings unchanged;
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArray(text), &unchanged));
    }
}

// r6 (adversary A1 on 624f97d7): the last plain direct element wins on or off in every layout. A direct 0, a nested 1
// the compact walk stopped in, then a direct 1 stayed off; so did a compact 0 then 1 (indented reads on), and an
// extension 0 after a plain 1 overwrote it.
TEST(ReceiptLoader, TheLastDirectFlagWinsInEveryLayout)
{
    // RECEIPT-XML-ADJACENT-ELEMENTS-1: a nested element in unknownFutureTag is now read by the catch-all in the compact
    // layout too, so this row is the typed XML parse failure with the flag the walk read before it, as indented.
    const QByteArray nestedText = QByteArrayLiteral(
        "<receipt version=\"4\"><lookAssistEnabled>0</lookAssistEnabled><unknownFutureTag><lookAssistEnabled>1"
        "</lookAssistEnabled></unknownFutureTag><lookAssistEnabled>1</lookAssistEnabled></receipt>");
    ReceiptSettings nested;
    ASSERT_TRUE(walkReceiptElementsStoppedByError(nestedText, &nested));
    ASSERT_FALSE(nested.lookAssistEnabled());
    ReceiptSettings unchangedNested;
    ASSERT_TRUE(loadReceiptTextStoppedByError(nestedText, &unchangedNested));
    ASSERT_TRUE(compactLoadsAsIndented(nestedText));

    const char *const on[] = {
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

// RECEIPT-XML-ADJACENT-ELEMENTS-1 (PR 1008 adversary f89f0590 A14; PR 970 r22 sol finding 2): a receipt written with no
// whitespace between elements loads exactly as the same document indented. Each handler ends with readNext() after
// readElementText(); in compact XML that lands on the next sibling's start element, and the walk used to step past it.
// The oracle for every row: the same document re-serialised with indentation (QXmlStreamWriter auto-formatting).
template <typename T>
static void addReceiptField(QString & s, const char * name, T value)
{
    s += QString::fromLatin1(name) + QLatin1Char('=') + QString::number(static_cast<double>(value), 'g', 17)
       + QLatin1Char(';');
}
static void addReceiptField(QString & s, const char * name, const QString & value)
{
    s += QString::fromLatin1(name) + QStringLiteral("=\"") + value + QStringLiteral("\";");
}
#define RECEIPT_FIELD(getter) addReceiptField(s, #getter, r.getter())

// Every field the batch reader's handlers set (each receipt->setX in ReceiptLoader::parseXmlElements has its getter here).
static QString full_receipt_summary(ReceiptSettings & r)
{
    QString s;
    RECEIPT_FIELD(camMatrixUsed); RECEIPT_FIELD(dualIsoForced); RECEIPT_FIELD(dualIsoAutoCorrected);
    RECEIPT_FIELD(dualIsoPattern); RECEIPT_FIELD(dualIsoEvCorrection); RECEIPT_FIELD(dualIsoBlackDelta);
    RECEIPT_FIELD(dualIsoPixelCheck);
    RECEIPT_FIELD(exposure); RECEIPT_FIELD(contrast); RECEIPT_FIELD(pivot); RECEIPT_FIELD(temperature);
    RECEIPT_FIELD(tint); RECEIPT_FIELD(clarity); RECEIPT_FIELD(vibrance); RECEIPT_FIELD(saturation); RECEIPT_FIELD(ls);
    RECEIPT_FIELD(lr); RECEIPT_FIELD(ds); RECEIPT_FIELD(dr); RECEIPT_FIELD(lightening); RECEIPT_FIELD(shadows);
    RECEIPT_FIELD(highlights); RECEIPT_FIELD(gradationCurve); RECEIPT_FIELD(hueVsHue); RECEIPT_FIELD(hueVsSaturation);
    RECEIPT_FIELD(hueVsLuminance); RECEIPT_FIELD(lumaVsSaturation); RECEIPT_FIELD(isGradientEnabled);
    RECEIPT_FIELD(gradientExposure); RECEIPT_FIELD(gradientContrast); RECEIPT_FIELD(gradientStartX);
    RECEIPT_FIELD(gradientStartY); RECEIPT_FIELD(gradientLength); RECEIPT_FIELD(gradientAngle); RECEIPT_FIELD(sharpen);
    RECEIPT_FIELD(shMasking); RECEIPT_FIELD(chromaBlur); RECEIPT_FIELD(isHighlightReconstruction);
    RECEIPT_FIELD(isChromaSeparation); RECEIPT_FIELD(profile); RECEIPT_FIELD(gamut);
    RECEIPT_FIELD(allowCreativeAdjustments); RECEIPT_FIELD(gamma); RECEIPT_FIELD(tonemap); RECEIPT_FIELD(transferFunction);
    RECEIPT_FIELD(exrMode); RECEIPT_FIELD(agx); RECEIPT_FIELD(denoiserWindow); RECEIPT_FIELD(denoiserStrength);
    RECEIPT_FIELD(rbfDenoiserLuma); RECEIPT_FIELD(rbfDenoiserChroma); RECEIPT_FIELD(rbfDenoiserRange);
    RECEIPT_FIELD(grainStrength); RECEIPT_FIELD(grainLumaWeight); RECEIPT_FIELD(rawFixesEnabled);
    RECEIPT_FIELD(verticalStripes); RECEIPT_FIELD(focusPixels); RECEIPT_FIELD(fpiMethod); RECEIPT_FIELD(badPixels);
    RECEIPT_FIELD(bpsMethod); RECEIPT_FIELD(bpiMethod); RECEIPT_FIELD(chromaSmooth); RECEIPT_FIELD(patternNoise);
    RECEIPT_FIELD(deflickerTarget); RECEIPT_FIELD(dualIso); RECEIPT_FIELD(dualIsoInterpolation);
    RECEIPT_FIELD(dualIsoAliasMap); RECEIPT_FIELD(dualIsoFrBlending); RECEIPT_FIELD(dualIsoWhite);
    RECEIPT_FIELD(dualIsoBlack); RECEIPT_FIELD(darkFrameFileName); RECEIPT_FIELD(darkFrameEnabled);
    RECEIPT_FIELD(rawBlack); RECEIPT_FIELD(rawWhite); RECEIPT_FIELD(lookAssistEnabled); RECEIPT_FIELD(lookAssistFlavor);
    RECEIPT_FIELD(lookAssistBaselineValid); RECEIPT_FIELD(lookAssistBaselineExposure);
    RECEIPT_FIELD(lookAssistBaselineContrast); RECEIPT_FIELD(lookAssistBaselinePivot);
    RECEIPT_FIELD(lookAssistBaselineTemperature); RECEIPT_FIELD(lookAssistBaselineTint);
    RECEIPT_FIELD(lookAssistBaselineVibrance); RECEIPT_FIELD(lookAssistBaselineShadows);
    RECEIPT_FIELD(lookAssistBaselineHighlights); RECEIPT_FIELD(lookAssistBaselineRawBlack);
    RECEIPT_FIELD(lookAssistBaselineRawWhite); RECEIPT_FIELD(lookAssistBaselineStretchX);
    RECEIPT_FIELD(lookAssistBaselineStretchY); RECEIPT_FIELD(lookAssistBaselineGradationCurve); RECEIPT_FIELD(tone);
    RECEIPT_FIELD(toningStrength); RECEIPT_FIELD(lutEnabled); RECEIPT_FIELD(lutName); RECEIPT_FIELD(lutStrength);
    RECEIPT_FIELD(filterEnabled); RECEIPT_FIELD(filterIndex); RECEIPT_FIELD(filterStrength);
    RECEIPT_FIELD(vignetteStrength); RECEIPT_FIELD(vignetteRadius); RECEIPT_FIELD(vignetteShape); RECEIPT_FIELD(caRed);
    RECEIPT_FIELD(caBlue); RECEIPT_FIELD(caDesaturate); RECEIPT_FIELD(caRadius); RECEIPT_FIELD(stretchFactorX);
    RECEIPT_FIELD(stretchFactorY); RECEIPT_FIELD(upsideDown); RECEIPT_FIELD(vidStabEnabled);
    RECEIPT_FIELD(vidStabStepsize); RECEIPT_FIELD(vidStabShakiness); RECEIPT_FIELD(vidStabAccuracy);
    RECEIPT_FIELD(vidStabZoom); RECEIPT_FIELD(vidStabSmoothing); RECEIPT_FIELD(vidStabTripod); RECEIPT_FIELD(cutIn);
    RECEIPT_FIELD(cutOut); RECEIPT_FIELD(debayer);
    return s;
}
#undef RECEIPT_FIELD

// Re-serialise a document token for token, dropping whitespace-only text between elements: indent=false is the compact
// form, indent=true the indented one. r4 (sol r3 hardening): whitespace that is an element's whole text (such as
// <lutName> </lutName>) is a value and is kept in both forms.
static QByteArray reformatReceipt(const QByteArray & text, bool indent)
{
    QByteArray out;
    QXmlStreamReader reader(text);
    QXmlStreamWriter writer(&out);
    writer.setAutoFormatting(indent);
    bool afterStart = false;
    QString pendingWhitespace;
    while (!reader.atEnd())
    {
        reader.readNext();
        if (reader.hasError()) break;
        if (reader.isCharacters() && reader.isWhitespace())
        {
            if (afterStart) pendingWhitespace += reader.text().toString();
            continue;
        }
        if (reader.isEndElement() && afterStart && !pendingWhitespace.isEmpty()) writer.writeCharacters(pendingWhitespace);
        pendingWhitespace.clear();
        afterStart = reader.isStartElement();
        writer.writeCurrentToken(reader);
    }
    return out;
}

// The load's whole observable outcome: success, the error class with the path removed, and every field.
static QString receiptLoadOutcome(const QByteArray & text)
{
    QTemporaryDir tempDir;
    if (!tempDir.isValid()) return QStringLiteral("no temp dir");
    const QString receiptPath = tempDir.filePath(QStringLiteral("layout.marxml"));
    QFile file(receiptPath);
    if (!file.open(QIODevice::WriteOnly)) return QStringLiteral("no temp file");
    file.write(text);
    file.close();
    ReceiptSettings receipt;
    QString error_message;
    const bool loaded = ReceiptLoader::loadFromFile(receiptPath, &receipt, &error_message);
    error_message.replace(receiptPath, QStringLiteral("<path>"));
    return QStringLiteral("loaded=%1;error=%2;").arg(loaded).arg(error_message) + full_receipt_summary(receipt);
}

// True when the compact and indented forms of text load the same (the class oracle of this card).
static bool compactLoadsAsIndented(const QByteArray & text)
{
    const QString compact = receiptLoadOutcome(reformatReceipt(text, false));
    const QString indented = receiptLoadOutcome(reformatReceipt(text, true));
    // r4 (sol r3 hardening): a fixture that could not be written proves nothing, even when both arms agree.
    if (!compact.startsWith(QStringLiteral("loaded=")) || !indented.startsWith(QStringLiteral("loaded=")))
    {
        printf("    no load: compact %s / indented %s\n", qPrintable(compact.left(40)), qPrintable(indented.left(40)));
        return false;
    }
    if (compact != indented)
    {
        printf("    compact : %s\n    indented: %s\n", qPrintable(compact), qPrintable(indented));
        return false;
    }
    return true;
}

// r4 (sol r3 hardening): the oracle keeps a whitespace-only value, so both arms compare the value the file carries.
TEST(ReceiptLoader, TheLayoutOracleKeepsAWhitespaceValue)
{
    const QByteArray text = QByteArrayLiteral("<receipt><lutName> </lutName><cutIn>2</cutIn></receipt>");
    for (bool indent : { false, true })
        ASSERT_TRUE(reformatReceipt(text, indent).contains(QByteArrayLiteral("<lutName> </lutName>")));
    ASSERT_TRUE(compactLoadsAsIndented(text));
    ReceiptSettings receipt;
    ASSERT_TRUE(loadReceiptText(reformatReceipt(text, true), &receipt));
    ASSERT_EQ(std::string(" "), receipt.lutName().toStdString());
}

TEST(ReceiptLoader, ACompactReceiptReadsEveryAdjacentElement)
{
    ReceiptSettings scalar;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><exposure>34</exposure><contrast>12</contrast></receipt>"), &scalar));
    ASSERT_EQ(34, scalar.exposure());
    ASSERT_EQ(12, scalar.contrast());

    // The sol r22 literal: the LUT path after a preceding element was never set.
    ReceiptSettings lut;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt><exposure>0</exposure><lutName>look.cube</lutName></receipt>"), &lut));
    ASSERT_EQ(std::string("look.cube"), lut.lutName().toStdString());

    ReceiptSettings dark;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><exposure>0</exposure><darkFrameFileName>darkframe_fixture</darkFrameFileName></receipt>"),
        &dark));
    ASSERT_EQ(std::string("darkframe_fixture"), dark.darkFrameFileName().toStdString());

    // A14: RAW levels after a preceding element, v4 as written and v3 scaled.
    ReceiptSettings raw4;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><rawBlack>20470</rawBlack><rawWhite>2840</rawWhite></receipt>"), &raw4));
    ASSERT_EQ(20470, raw4.rawBlack());
    ASSERT_EQ(2840, raw4.rawWhite());
    ReceiptSettings raw3;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"3\"><rawWhite>2840</rawWhite><rawBlack>2047</rawBlack></receipt>"), &raw3));
    ASSERT_EQ(2840, raw3.rawWhite());
    ASSERT_EQ(20470, raw3.rawBlack());

    // Version-scaled colour: v1 saturation 60 reads as 60 * 2 - 100.
    ReceiptSettings colour;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"1\"><exposure>0</exposure><saturation>60</saturation></receipt>"), &colour));
    ASSERT_EQ(20, colour.saturation());

    // A handler with several effects (v2 profile sets the profile and the gamut).
    const QByteArray profileText = QByteArrayLiteral(
        "<receipt version=\"2\"><exposure>0</exposure><profile>0</profile></receipt>");
    ReceiptSettings profile;
    ASSERT_TRUE(loadReceiptText(profileText, &profile));
    ASSERT_EQ(1, (int)profile.profile());
    ASSERT_TRUE(compactLoadsAsIndented(profileText));

    ReceiptSettings stretch;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><exposure>0</exposure><stretchFactorY>0.5</stretchFactorY></receipt>"), &stretch));
    ASSERT_NEAR(0.5, stretch.stretchFactorY(), 0.0001);

    // The catch-all handler, then known elements.
    ReceiptSettings unknown;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><unknownFutureTag>7</unknownFutureTag><cutIn>3</cutIn><cutOut>9</cutOut></receipt>"),
        &unknown));
    ASSERT_EQ(3u, unknown.cutIn());
    ASSERT_EQ(9u, unknown.cutOut());

    // A self-closing neighbour: base's toInt("") is off, and the element after it is read.
    ReceiptSettings selfClosing;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><lookAssistEnabled/><cutIn>2</cutIn></receipt>"), &selfClosing));
    ASSERT_EQ(2u, selfClosing.cutIn());
    ASSERT_FALSE(selfClosing.lookAssistEnabled());

    // The Look Assist flag after a sibling reads with base's toInt rule, as indented.
    ReceiptSettings flag;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>1</cutIn><lookAssistEnabled>false</lookAssistEnabled></receipt>"), &flag));
    ASSERT_EQ(1u, flag.cutIn());
    ASSERT_FALSE(flag.lookAssistEnabled());
}

// FIX-ROUND-CLASS-SWEEP-1 item 4 (the class row): every receipt fixture in the repo, and a generated receipt naming
// every element the batch reader handles, loads compact exactly as indented (success, error class, every field).
TEST(ReceiptLoader, EveryReceiptLoadsCompactAsIndented)
{
    const QStringList dirs = {
        QStringLiteral("receipts"), QStringLiteral("tests/fixtures/receipts"), QStringLiteral("tools/gates/receipts"),
        QStringLiteral("tools/profiling/dual-venue/look-receipts"),
    };
    int fixtures = 0;
    for (const QString & dir : dirs)
    {
        const QDir folder(repo_file_path(dir));
        for (const QString & name : folder.entryList(QStringList() << QStringLiteral("*.marxml"), QDir::Files))
        {
            QFile file(folder.filePath(name));
            ASSERT_TRUE(file.open(QIODevice::ReadOnly));
            const QByteArray text = file.readAll();
            printf("    fixture %s/%s\n", qPrintable(dir), qPrintable(name));
            ASSERT_TRUE(compactLoadsAsIndented(text));
            ++fixtures;
        }
    }
    ASSERT_TRUE(fixtures >= 10);

    // Every element name the batch reader handles, read from its source, with a distinct small value each.
    QFile loader(repo_file_path(QStringLiteral("src/batch/ReceiptLoader.cpp")));
    ASSERT_TRUE(loader.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(loader.readAll());
    const QString marker = QStringLiteral("Rxml->name() == QString( \"");
    QStringList names;
    for (int at = source.indexOf(marker); at >= 0; at = source.indexOf(marker, at + 1))
    {
        const int begin = at + marker.size();
        names << source.mid(begin, source.indexOf(QLatin1Char('"'), begin) - begin);
    }
    ASSERT_TRUE(names.size() >= 100);
    for (const QByteArray & version : { QByteArrayLiteral("1"), QByteArrayLiteral("2"), QByteArrayLiteral("4") })
    {
        QByteArray generated = QByteArrayLiteral("<receipt version=\"") + version + QByteArrayLiteral("\">");
        for (int i = 0; i < names.size(); ++i)
        {
            const QByteArray name = names[i].toLatin1();
            // dualIsoForced and dualIso enforce their documented { -1..2 } / { 0..2 } domains.
            const int value = (name == "dualIsoForced" || name == "dualIso") ? (i % 3) : (i % 5 + 1);
            generated += "<" + name + ">" + QByteArray::number(value) + "</" + name + ">";
        }
        generated += QByteArrayLiteral("</receipt>");
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(generated, &receipt));
        ASSERT_TRUE(compactLoadsAsIndented(generated));
        // The last elements are read too (the compact walk used to stop at the second element's end).
        ASSERT_EQ((unsigned int)(names.indexOf(QStringLiteral("cutIn")) % 5 + 1), (unsigned int)receipt.cutIn());
        ASSERT_EQ((unsigned int)(names.indexOf(QStringLiteral("debayer")) % 5 + 1), (unsigned int)receipt.debayer());
    }
}

// RECEIPT-XML-ADJACENT-ELEMENTS-1: the GUI walks are not linked here, so every element walk in the batch reader and in
// MainWindow (readXmlElementsFromFile and the two openSession clip loops) is pinned to the one advance rule: a walk loop
// (`while( ... && !<reader>isEndElement() ... )`) opens with `<advance>.step( <reader> );` and closes with
// `<advance>.afterPass( <reader> );`, so no walk keeps a bare loop-top readNext().
static int countOf(const QString & text, const QString & needle);

static QString loopBodyAt(const QString & source, int whileAt)
{
    const int open = source.indexOf(QLatin1Char('{'), whileAt);
    int depth = 0;
    for (int i = open; i < source.size(); ++i)
    {
        if (source[i] == QLatin1Char('{')) ++depth;
        else if (source[i] == QLatin1Char('}') && --depth == 0) return source.mid(open, i - open + 1);
    }
    return QString();
}

// r4 (fable RECEIPT-WALK-STATIC-GUARD-SPELLINGS-1, sol r3 hardening): a walk is any uncommented `while` line, however
// spaced, whose condition tests `!<reader>isEndElement()` for any reader name. Its body opens with
// `<advance>.step( <reader> );`, closes with the same advance's uncommented `afterPass`, ends its handler chain with a
// catch-all `else if( <reader>isStartElement() )` (so every start element a pass stands on is consumed) and has no
// `continue;`.
// Returns the number of walks, or -1 at the first walk that breaks the rule.
static int checkWalksUseTheAdvanceRule(const QString & source)
{
    static const QRegularExpression walkLine(
        QStringLiteral("^\\s*while\\s*\\(.*!\\s*(\\w+)\\s*(->|\\.)\\s*isEndElement\\s*\\(\\s*\\)"));
    static const QRegularExpression stepLine(QStringLiteral("^(\\w+)\\.step\\( (\\S+) \\);$"));
    int walks = 0;
    int lineStart = 0;
    while (lineStart < source.size())
    {
        int lineEnd = source.indexOf(QLatin1Char('\n'), lineStart);
        if (lineEnd < 0) lineEnd = source.size();
        const QString line = source.mid(lineStart, lineEnd - lineStart);
        const QRegularExpressionMatch walk = walkLine.match(line);
        if (walk.hasMatch())
        {
            const QString arg = walk.captured(2) == QStringLiteral("->") ? walk.captured(1)
                                                                         : QStringLiteral("&") + walk.captured(1);
            const QString body = loopBodyAt(source, lineStart);
            QStringList lines;
            for (const QString & bodyLine : body.split(QLatin1Char('\n')))
                if (!bodyLine.trimmed().isEmpty()) lines << bodyLine.trimmed();
            if (lines.size() < 4) return -1;
            const QRegularExpressionMatch step = stepLine.match(lines[1]);
            if (!step.hasMatch() || step.captured(2) != arg)
            {
                printf("    walk at %d opens with: %s\n", lineStart, qPrintable(lines[1]));
                return -1;
            }
            const QString advance = step.captured(1);
            if (lines[lines.size() - 2] != advance + QStringLiteral(".afterPass( ") + arg + QStringLiteral(" );"))
            {
                printf("    walk at %d closes with: %s\n", lineStart, qPrintable(lines[lines.size() - 2]));
                return -1;
            }
            if (!body.contains(QStringLiteral("else if( ") + walk.captured(1) + walk.captured(2)
                               + QStringLiteral("isStartElement() )")))
            {
                printf("    walk at %d has no catch-all for a start element\n", lineStart);
                return -1;
            }
            if (body.contains(QStringLiteral("continue;")))
            {
                printf("    walk at %d has a continue\n", lineStart);
                return -1;
            }
            ++walks;
        }
        lineStart = lineEnd + 1;
    }
    return walks;
}

// r4 (fable SESSION-CLIP-LOOP-EXECUTED-SEAM-1): MainWindow::openSession's clip loop is ReceiptXmlWalk::walkSessionClips,
// executed here as the product runs it; the per-clip element walk is shaped like readXmlElementsFromFile (the shared
// Advance, a handler ending in readNext(), the skipUnknown catch-all) and leaves the reader on the clip's end, as the
// product's does; its catch-all is the GUI reader's (an element with a child element stops the walk with the typed XML
// error). A pass bound makes a walk that stands still fail instead of hanging.
struct SessionWalkResult
{
    QStringList clips;
    QList<int> exposures;
    bool bounded = true;
};

static SessionWalkResult walkSessionText(const QByteArray & text)
{
    SessionWalkResult out;
    QXmlStreamReader Rxml(text);
    int passes = 0;
    while (!Rxml.atEnd() && out.bounded)
    {
        Rxml.readNext();
        if (!(Rxml.isStartElement() && Rxml.name() == QStringLiteral("mlv_files"))) continue;
        ReceiptXmlWalk::walkSessionClips(&Rxml, [&]()
        {
            out.clips << Rxml.attributes().value(QStringLiteral("f")).toString();
            int exposure = -1;
            ReceiptXmlWalk::Advance advance;
            while (!Rxml.atEnd() && !Rxml.isEndElement())
            {
                if (++passes > 1000) { out.bounded = false; Rxml.raiseError(QStringLiteral("pass bound")); break; }
                advance.step(&Rxml);
                if (Rxml.isStartElement() && Rxml.name() == QStringLiteral("exposure"))
                {
                    exposure = Rxml.readElementText().toInt();
                    Rxml.readNext();
                }
                else if (Rxml.isStartElement())
                {
                    Rxml.readElementText();
                    Rxml.readNext();
                }
                advance.afterPass(&Rxml);
            }
            out.exposures << exposure;
        });
        if (++passes > 1000) out.bounded = false;
    }
    return out;
}

// r4 (sol r3 B3/B4): the one receipt document walk the batch loader, the GUI default receipt and GUI Import Receipt
// share, executed: an XML error anywhere in the document (inside the receipt, truncated, or after </receipt>) is
// reported, so a caller applies nothing; a clean document reports found and no error, and a document with no receipt
// reports not found.
static ReceiptXmlWalk::ReceiptDocument walkReceiptText(const QByteArray & text, int * parsed)
{
    QXmlStreamReader Rxml(text);
    *parsed = 0;
    return ReceiptXmlWalk::walkReceiptDocument(&Rxml, [&]()
    {
        ++*parsed;
        ReceiptXmlWalk::Advance advance;
        while (!Rxml.atEnd() && !Rxml.isEndElement())
        {
            advance.step(&Rxml);
            if (Rxml.isStartElement()) advance.skipUnknown(&Rxml);
            advance.afterPass(&Rxml);
        }
    });
}

TEST(ReceiptLoader, TheReceiptDocumentWalkReportsEveryParseError)
{
    const QByteArray broken[] = {
        QByteArrayLiteral("<receipt><exposure>34</exposure><contrast>12"),   // the sol r3 B3 literal
        QByteArrayLiteral("<receipt><cutIn>2</cutIn></receipt><extra/>"),     // the sol r3 B4 literals
        QByteArrayLiteral("<receipt><cutIn>2</cutIn></receipt><extra"),
        QByteArrayLiteral("<receipt><cutIn>2</cutOut></receipt>"),
    };
    for (const QByteArray & text : broken)
    {
        int parsed = 0;
        const ReceiptXmlWalk::ReceiptDocument document = walkReceiptText(text, &parsed);
        ASSERT_TRUE(document.error);
        ASSERT_TRUE(!document.errorString.isEmpty());
        ASSERT_EQ(1, parsed);
    }
    int parsed = 0;
    const ReceiptXmlWalk::ReceiptDocument clean = walkReceiptText(
        QByteArrayLiteral("<?xml version=\"1.0\"?><receipt version=\"4\"><cutIn>2</cutIn></receipt>\n<!-- c -->\n"), &parsed);
    ASSERT_TRUE(clean.found);
    ASSERT_FALSE(clean.error);
    ASSERT_EQ(1, parsed);
    const ReceiptXmlWalk::ReceiptDocument none = walkReceiptText(QByteArrayLiteral("<session/>"), &parsed);
    ASSERT_FALSE(none.found);
    ASSERT_FALSE(none.error);
    ASSERT_EQ(0, parsed);
}

TEST(ReceiptLoader, AdvanceDrivesASessionShapedWalk)
{
    const QByteArray sessions[] = {
        QByteArrayLiteral("<mlv_files><clip f=\"a\"><exposure>1</exposure></clip>"
                          "<clip f=\"b\"><exposure>2</exposure></clip></mlv_files>"),
        QByteArrayLiteral("<mlv_files><clip f=\"a\"><contrast>5</contrast><exposure>1</exposure></clip>"
                          "<clip f=\"b\"><exposure>2</exposure><contrast>5</contrast></clip></mlv_files>"),
        // A start element the clip loop has no handler for is skipped whole, never stood on (no hang).
        QByteArrayLiteral("<mlv_files><clip f=\"a\"><exposure>1</exposure></clip><foo/>"
                          "<clip f=\"b\"><exposure>2</exposure></clip></mlv_files>"),
        QByteArrayLiteral("<mlv_files><clip f=\"a\"><exposure>1</exposure></clip><foo>9</foo>"
                          "<clip f=\"b\"><exposure>2</exposure></clip></mlv_files>"),
    };
    for (const QByteArray & session : sessions)
    {
        for (bool indent : { false, true })
        {
            const SessionWalkResult result = walkSessionText(reformatReceipt(session, indent));
            ASSERT_TRUE(result.bounded);
            ASSERT_EQ(2, (int)result.clips.size());
            ASSERT_EQ(std::string("a"), result.clips[0].toStdString());
            ASSERT_EQ(std::string("b"), result.clips[1].toStdString());
            ASSERT_EQ(1, result.exposures[0]);
            ASSERT_EQ(2, result.exposures[1]);
        }
    }
}

// r4 (fable r3 B1 = sol r3 B1): an unknown element with child elements, directly under <mlv_files> or inside a clip, is
// skipped whole, so every clip after it loads in both layouts; a compact session never ends early and silently.
TEST(ReceiptLoader, ASessionSkipsAnUnknownSubtreeInEveryLayout)
{
    const QByteArray sessions[] = {
        // The fable r3 literal.
        QByteArrayLiteral("<mlv_files><clip f=\"a\"><exposure>1</exposure></clip><foo><bar/></foo>"
                          "<clip f=\"b\"><exposure>2</exposure></clip></mlv_files>"),
        QByteArrayLiteral("<mlv_files><clip f=\"a\"><exposure>1</exposure></clip><foo><bar>3</bar><baz><q/></baz></foo>"
                          "<clip f=\"b\"><exposure>2</exposure></clip></mlv_files>"),
        QByteArrayLiteral("<mlv_files><clip f=\"a\"><exposure>1</exposure></clip><foo k=\"v\">t<bar/>u</foo><foo/>"
                          "<clip f=\"b\"><exposure>2</exposure></clip></mlv_files>"),
    };
    // An unknown subtree inside a clip is the receipt reader's typed XML error, the same in both layouts.
    {
        const QByteArray inClip = QByteArrayLiteral("<mlv_files><clip f=\"a\"><foo><bar/></foo><exposure>1</exposure>"
                                                    "</clip><clip f=\"b\"><exposure>2</exposure></clip></mlv_files>");
        const SessionWalkResult compact = walkSessionText(reformatReceipt(inClip, false));
        const SessionWalkResult indented = walkSessionText(reformatReceipt(inClip, true));
        ASSERT_TRUE(compact.bounded);
        ASSERT_TRUE(indented.bounded);
        ASSERT_TRUE(compact.clips == indented.clips);
        ASSERT_TRUE(compact.exposures == indented.exposures);
    }
    for (const QByteArray & session : sessions)
    {
        for (bool indent : { false, true })
        {
            const SessionWalkResult result = walkSessionText(reformatReceipt(session, indent));
            ASSERT_TRUE(result.bounded);
            ASSERT_EQ(2, (int)result.clips.size());
            ASSERT_EQ(std::string("a"), result.clips[0].toStdString());
            ASSERT_EQ(std::string("b"), result.clips[1].toStdString());
            ASSERT_EQ(1, result.exposures[0]);
            ASSERT_EQ(2, result.exposures[1]);
        }
    }
    // The sol r3 literal: the unknown subtree comes first.
    for (bool indent : { false, true })
    {
        const SessionWalkResult result = walkSessionText(reformatReceipt(QByteArrayLiteral(
            "<mlv_files><foo><bar/></foo><clip f=\"b\"><exposure>2</exposure></clip></mlv_files>"), indent));
        ASSERT_TRUE(result.bounded);
        ASSERT_EQ(1, (int)result.clips.size());
        ASSERT_EQ(std::string("b"), result.clips[0].toStdString());
        ASSERT_EQ(2, result.exposures[0]);
    }
    // r5 (sol K6 B2): </mlv_files> reached after whitespace, a comment, or a sibling leaves the reader ON </mlv_files>,
    // never stepping past it onto a second <mlv_files> or an out-of-container <clip>.
    {
        const SessionWalkResult twoContainers = walkSessionText(QByteArrayLiteral(
            "<root><mlv_files> </mlv_files><mlv_files><clip f=\"b\"><exposure>2</exposure></clip></mlv_files></root>"));
        ASSERT_TRUE(twoContainers.bounded);
        ASSERT_EQ(1, (int)twoContainers.clips.size());
        ASSERT_EQ(std::string("b"), twoContainers.clips[0].toStdString());
        ASSERT_EQ(2, twoContainers.exposures[0]);

        const SessionWalkResult outsideEmpty = walkSessionText(QByteArrayLiteral(
            "<root><mlv_files> </mlv_files><clip f=\"outside\"><exposure>9</exposure></clip></root>"));
        ASSERT_TRUE(outsideEmpty.bounded);
        ASSERT_EQ(0, (int)outsideEmpty.clips.size());

        const SessionWalkResult outsideAfterComment = walkSessionText(QByteArrayLiteral(
            "<root><mlv_files><clip f=\"a\"><exposure>1</exposure></clip><!--c--></mlv_files>"
            "<clip f=\"outside\"><exposure>9</exposure></clip></root>"));
        ASSERT_TRUE(outsideAfterComment.bounded);
        ASSERT_EQ(1, (int)outsideAfterComment.clips.size());
        ASSERT_EQ(std::string("a"), outsideAfterComment.clips[0].toStdString());
        ASSERT_EQ(1, outsideAfterComment.exposures[0]);
    }
}

// r4 (sol r3 B1, receipt half): an unknown receipt element with a child element is a typed refusal, never a silent
// partial success: the load fails with the XML parse error in both layouts (base's contract, which the opt-out rows
// above rely on); an unknown element with text only is still read past.
TEST(ReceiptLoader, AnUnknownReceiptSubtreeIsATypedErrorInEveryLayout)
{
    const QByteArray nested = QByteArrayLiteral("<receipt><foo><bar/></foo><cutIn>2</cutIn></receipt>");
    const QByteArray deep = QByteArrayLiteral(
        "<receipt version=\"4\"><cutIn>2</cutIn><foo a=\"1\"><bar>x<baz/></bar>tail<cutOut>5</cutOut></foo>"
        "<cutOut>9</cutOut></receipt>");
    for (const QByteArray & text : { nested, deep })
    {
        for (bool indent : { false, true })
        {
            ReceiptSettings receipt;
            ASSERT_TRUE(loadReceiptTextStoppedByError(reformatReceipt(text, indent), &receipt));
        }
        ASSERT_TRUE(compactLoadsAsIndented(text));
    }
    ReceiptSettings leaf;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral("<receipt><foo a=\"1\">x</foo><foo/><cutIn>2</cutIn></receipt>"), &leaf));
    ASSERT_EQ(2u, leaf.cutIn());
}

// r4 (sol r3 B2): Qt gives the start elements an internal entity expands one character offset; the advance keys on token
// state, never on the offset, so each sibling is read once.
TEST(ReceiptLoader, EntityExpandedSiblingsAreEachReadOnce)
{
    ReceiptSettings pair;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<!DOCTYPE receipt [<!ENTITY pair \"<cutIn>2</cutIn><cutOut>9</cutOut>\">]><receipt>&pair;</receipt>"), &pair));
    ASSERT_EQ(2u, pair.cutIn());
    ASSERT_EQ(9u, pair.cutOut());

    // The same name twice in one expansion: the later value wins, as in the expanded text.
    ReceiptSettings twice;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
        "<!DOCTYPE receipt [<!ENTITY two \"<cutIn>2</cutIn><cutIn>3</cutIn>\">]><receipt>&two;<cutOut>9</cutOut></receipt>"),
        &twice));
    ASSERT_EQ(3u, twice.cutIn());
    ASSERT_EQ(9u, twice.cutOut());
}

// r5 (sol K6 B3): two clips expanded from one internal entity share a character offset; OptOutWatch never rescans the
// first clip's Look Assist flag onto the second clip when a namespaced extension appears.
TEST(ReceiptLoader, EntityExpandedClipsKeepTheirOwnLookAssistFlag)
{
    const QByteArray docs[] = {
        QByteArrayLiteral(
            "<!DOCTYPE mlv_files [<!ENTITY clips '"
            "<clip f=\"a\"><lookAssistEnabled>1</lookAssistEnabled></clip>"
            "<clip f=\"b\" xmlns:x=\"urn:x\"><x:lookAssistEnabled>0</x:lookAssistEnabled></clip>"
            "'>]><mlv_files>&clips;</mlv_files>"),
        QByteArrayLiteral(
            "<!DOCTYPE mlv_files [<!ENTITY clips '"
            "<clip f=\"a\"><lookAssistEnabled>1</lookAssistEnabled></clip>"
            "<clip f=\"b\" xmlns:x=\"urn:x\"><lookAssistEnabled>0</lookAssistEnabled><x:lookAssistEnabled>1</x:lookAssistEnabled></clip>"
            "'>]><mlv_files>&clips;</mlv_files>"),
    };
    for (const QByteArray & doc : docs)
    {
        QByteArray bytes = doc;
        QBuffer buffer(&bytes);
        ASSERT_TRUE(buffer.open(QIODevice::ReadOnly));
        QXmlStreamReader Rxml(&buffer);
        QList<bool> flags;
        while (!Rxml.atEnd())
        {
            Rxml.readNext();
            if (!(Rxml.isStartElement() && Rxml.name() == QStringLiteral("mlv_files"))) continue;
            ReceiptXmlWalk::walkSessionClips(&Rxml, [&]()
            {
                ReceiptSettings clipReceipt;
                ReceiptXmlWalk::OptOutWatch optOutWatch(&Rxml);
                ReceiptXmlWalk::Advance advance;
                while (!Rxml.atEnd() && !Rxml.isEndElement())
                {
                    advance.step(&Rxml);
                    if (Rxml.isStartElement() && Rxml.name() == QStringLiteral("lookAssistEnabled"))
                    {
                        optOutWatch.sawLookAssistEnabled(&Rxml);
                        const QString lookAssistText = Rxml.readElementText();
                        optOutWatch.baseRead(lookAssistText);
                        clipReceipt.setLookAssistEnabled(ReceiptXmlWalk::lookAssistEnabledBaseValue(lookAssistText));
                        Rxml.readNext();
                    }
                    else if (Rxml.isStartElement())
                    {
                        Rxml.readElementText();
                        Rxml.readNext();
                    }
                    advance.afterPass(&Rxml);
                }
                bool lookAssistDirect = true;
                if (optOutWatch.lastDirectValue(&Rxml, &lookAssistDirect))
                    clipReceipt.setLookAssistEnabled(lookAssistDirect);
                flags << clipReceipt.lookAssistEnabled();
            });
        }
        ASSERT_FALSE(Rxml.hasError());
        ASSERT_EQ(2, (int)flags.size());
        ASSERT_TRUE(flags[0]);
        ASSERT_FALSE(flags[1]);
    }
}

// r4 (sol r3 B4): the load reads the whole document, so an XML error after </receipt> fails it with the typed parse
// error; a clean trailer (whitespace, a comment, a processing instruction) still loads.
TEST(ReceiptLoader, AnXmlErrorAfterTheReceiptFailsTheLoad)
{
    ReceiptSettings extra;
    ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArrayLiteral("<receipt><cutIn>2</cutIn></receipt><extra/>"), &extra));
    ReceiptSettings truncated;
    ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArrayLiteral("<receipt><cutIn>2</cutIn></receipt><extra"), &truncated));
    ReceiptSettings trailer;
    ASSERT_TRUE(loadReceiptText(QByteArrayLiteral("<receipt><cutIn>2</cutIn></receipt>\n<!-- c --><?pi x?>\n"), &trailer));
    ASSERT_EQ(2u, trailer.cutIn());
}

// r5 (sol K6 B1): a failed ReceiptLoader::loadFromFile never mutates the caller's ReceiptSettings (BatchRunner auto-default
// route logs "using defaults" on false and goes on with the passed ReceiptSettings).
TEST(ReceiptLoader, AFailedReceiptLoadLeavesTheCallersSettingsUnchanged)
{
    const QByteArray invalidDocs[] = {
        QByteArrayLiteral("<receipt><exposure>34</exposure></receipt><extra/>"),
        QByteArrayLiteral("<receipt><exposure>34</exposure><contrast>12"),
        QByteArrayLiteral("<receipt><exposure>34</exposure><foo><bar/></foo></receipt>"),
        QByteArrayLiteral("<session/>"),
    };
    for (const QByteArray & doc : invalidDocs)
    {
        QTemporaryDir tempDir;
        ASSERT_TRUE(tempDir.isValid());
        const QString receiptPath = tempDir.filePath(QStringLiteral("bad.marxml"));
        QFile file(receiptPath);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write(doc);
        file.close();

        ReceiptSettings receipt;
        receipt.setExposure(7);
        receipt.setContrast(5);
        QString errorMsg;
        ASSERT_FALSE(ReceiptLoader::loadFromFile(receiptPath, &receipt, &errorMsg));
        ASSERT_FALSE(errorMsg.isEmpty());
        ASSERT_TRUE(receipt.wasNeverLoaded());
        ASSERT_EQ(7, receipt.exposure());
        ASSERT_EQ(5, receipt.contrast());
    }
}

// FIX-ROUND-CLASS-SWEEP-1 item 4 (r4): generated receipts against an exact oracle. Each document is a random run of
// known fields, unknown leaf elements (self-closing, empty, or with text and an attribute), comments and whitespace,
// with one stretch of it optionally moved into an internal entity; the oracle is the last value written for each field.
// (An unknown element with a child element is the typed error, pinned by AnUnknownReceiptSubtreeIsATypedErrorInEveryLayout.)
static unsigned int receiptPropertyNext(unsigned int & state)
{
    state = state * 1103515245u + 12345u;
    return (state >> 16) & 0x7fffu;
}

static QByteArray receiptPropertyUnknown(unsigned int & state, int)
{
    const QByteArray name = QByteArrayLiteral("u") + QByteArray::number(receiptPropertyNext(state) % 4);
    QByteArray out = "<" + name + (receiptPropertyNext(state) % 2 ? QByteArrayLiteral(" k='v'") : QByteArray());
    const unsigned int shape = receiptPropertyNext(state) % 3;
    if (shape == 0) return out + "/>";
    out += ">";
    if (shape == 1) out += "t" + QByteArray::number(receiptPropertyNext(state) % 9);
    return out + "</" + name + ">";
}

TEST(ReceiptLoader, GeneratedReceiptsMatchTheLastWrittenValueOracle)
{
    const char * fields[] = { "exposure", "contrast", "cutIn", "cutOut" };
    unsigned int state = 20261207u;
    int checked = 0;
    for (int doc = 0; doc < 300; ++doc)
    {
        int oracle[4] = { 0, 0, 1, -1 };
        bool written[4] = { false, false, false, false };
        QList<QByteArray> parts;
        const int count = 1 + (int)(receiptPropertyNext(state) % 12);
        for (int i = 0; i < count; ++i)
        {
            const unsigned int kind = receiptPropertyNext(state) % 6;
            if (kind < 3)
            {
                const int field = (int)(receiptPropertyNext(state) % 4);
                const int value = 1 + (int)(receiptPropertyNext(state) % 50);
                oracle[field] = value;
                written[field] = true;
                parts << QByteArray("<") + fields[field] + ">" + QByteArray::number(value) + "</" + fields[field] + ">";
            }
            else if (kind < 5) parts << receiptPropertyUnknown(state, 1);
            else parts << QByteArrayLiteral("<!--c-->");
        }
        const bool useEntity = receiptPropertyNext(state) % 2;
        const int entityFrom = useEntity ? (int)(receiptPropertyNext(state) % parts.size()) : 0;
        const int entityTo = useEntity ? entityFrom + 1 + (int)(receiptPropertyNext(state) % (parts.size() - entityFrom)) : 0;
        const unsigned int layout = receiptPropertyNext(state) % 3; // 0 compact, 1 newline, 2 indent-like spaces
        const QByteArray gap = layout == 0 ? QByteArray() : layout == 1 ? QByteArrayLiteral("\n") : QByteArrayLiteral("\n    ");
        QByteArray entityText;
        QByteArray body;
        for (int i = 0; i < parts.size(); ++i)
        {
            if (useEntity && i >= entityFrom && i < entityTo)
            {
                if (parts[i] != QByteArrayLiteral("<!--c-->")) entityText += parts[i]; // markup only in the entity
                if (i == entityTo - 1) body += gap + "&e;";
                continue;
            }
            body += gap + parts[i];
        }
        QByteArray text;
        if (useEntity) text += "<!DOCTYPE receipt [<!ENTITY e \"" + entityText + "\">]>";
        text += "<receipt version=\"4\">" + body + gap + "</receipt>";

        ReceiptSettings receipt;
        if (!loadReceiptText(text, &receipt))
        {
            printf("    doc %d failed to load: %s\n", doc, text.constData());
            ASSERT_TRUE(false);
        }
        const int got[4] = { receipt.exposure(), receipt.contrast(), (int)receipt.cutIn(), (int)receipt.cutOut() };
        for (int f = 0; f < 4; ++f)
        {
            if (!written[f]) continue;
            if (got[f] != oracle[f])
            {
                printf("    doc %d field %s expected %d got %d: %s\n", doc, fields[f], oracle[f], got[f], text.constData());
                ASSERT_EQ(oracle[f], got[f]);
            }
            ++checked;
        }
    }
    ASSERT_TRUE(checked >= 300);
}

// r4 (sol r3 B3/B4): Import Receipt and the default receipt walk the whole document through the one shared document walk
// and refuse a parse error before any setting is applied: import never reaches the copy mask or paste, and the default
// receipt leaves the clip's settings as they were. (MainWindow is not linked here; the walk itself is executed by
// TheReceiptDocumentWalkReportsEveryParseError.)
static QString functionBody(const QString & source, const QString & signature)
{
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}"), at);
    return end > at ? source.mid(at, end - at) : QString();
}

TEST(ReceiptLoader, TheGuiReceiptCallersRefuseAParseError)
{
    QFile gui(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(gui.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString window = QString::fromUtf8(gui.readAll());

    const QString import = functionBody(window, QStringLiteral("void MainWindow::on_actionImportReceipt_triggered()"));
    const int importWalk = import.indexOf(QStringLiteral("ReceiptXmlWalk::walkReceiptDocument( &Rxml,"));
    const int importRefuse = import.indexOf(QStringLiteral("if( document.error || !document.found )"));
    ASSERT_TRUE(importWalk >= 0);
    ASSERT_TRUE(importRefuse > importWalk);
    ASSERT_TRUE(import.indexOf(QStringLiteral("return;"), importRefuse) < import.indexOf(QStringLiteral("m_pCopyMask->exec();")));
    ASSERT_TRUE(import.indexOf(QStringLiteral("*m_pReceiptClipboard = imported;")) > importRefuse);
    ASSERT_EQ(-1, import.indexOf(QStringLiteral("readXmlElementsFromFile( &Rxml, m_pReceiptClipboard")));

    const QString reset = functionBody(window, QStringLiteral("void MainWindow::resetReceiptWithDefault("));
    const int resetWalk = reset.indexOf(QStringLiteral("ReceiptXmlWalk::walkReceiptDocument( &Rxml,"));
    const int resetRefuse = reset.indexOf(QStringLiteral("if( document.error || !document.found )"));
    ASSERT_TRUE(resetWalk >= 0);
    ASSERT_TRUE(resetRefuse > resetWalk);
    ASSERT_TRUE(reset.indexOf(QStringLiteral("return;"), resetRefuse) < reset.indexOf(QStringLiteral("*receipt = loaded;")));
    ASSERT_TRUE(reset.indexOf(QStringLiteral("*receipt = loaded;")) < reset.indexOf(QStringLiteral("rawlevels::clearClipLocalRawLevels( receipt );")));
    ASSERT_EQ(-1, reset.indexOf(QStringLiteral("readXmlElementsFromFile( &Rxml, receipt,")));
}

TEST(ReceiptLoader, EveryElementWalkUsesTheOneAdvanceRule)
{
    QFile loader(repo_file_path(QStringLiteral("src/batch/ReceiptLoader.cpp")));
    ASSERT_TRUE(loader.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString batch = QString::fromUtf8(loader.readAll());
    ASSERT_EQ(1, checkWalksUseTheAdvanceRule(batch));
    ASSERT_EQ(1, countOf(batch, QStringLiteral("ReceiptXmlWalk::Advance advance;")));

    QFile gui(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(gui.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString window = QString::fromUtf8(gui.readAll());
    // readXmlElementsFromFile is MainWindow's one walk (r4): openSession's clip loop is the shared walkSessionClips,
    // and a missing clip's settings are skipped whole with skipCurrentElement.
    ASSERT_EQ(1, checkWalksUseTheAdvanceRule(window));
    ASSERT_EQ(1, countOf(window, QStringLiteral("ReceiptXmlWalk::Advance advance;")));
    ASSERT_EQ(0, countOf(window, QStringLiteral("ReceiptXmlWalk::Advance clipAdvance;")));
    ASSERT_EQ(0, countOf(window, QStringLiteral("ReceiptXmlWalk::Advance skipAdvance;")));
    const QString session = functionBody(window, QStringLiteral("void MainWindow::openSession(QString fileNameSession)"));
    ASSERT_EQ(1, countOf(session, QStringLiteral("ReceiptXmlWalk::walkSessionClips( &Rxml, [&]()")));
    ASSERT_EQ(1, countOf(session, QStringLiteral("Rxml.skipCurrentElement();")));
    ASSERT_EQ(-1, session.indexOf(QStringLiteral("readElementText(")));

    QFile header(repo_file_path(QStringLiteral("src/batch/ReceiptXmlWalk.h")));
    ASSERT_TRUE(header.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString helper = QString::fromUtf8(header.readAll());
    ASSERT_EQ(1, checkWalksUseTheAdvanceRule(helper)); // walkSessionClips
    // The rule keys on token state only (sol r3 B2).
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("m_stepOffset")));

    // The guard itself, against in-memory mutations of a good walk (fable DC-01, sol r3 hardening).
    const QString good = QStringLiteral(
        "    while( !Rxml->atEnd() && !Rxml->isEndElement() )\n    {\n        advance.step( Rxml );\n"
        "        if( Rxml->isStartElement() && Rxml->name() == QString( \"a\" ) )\n        {\n"
        "            Rxml->readElementText();\n            Rxml->readNext();\n        }\n"
        "        else if( Rxml->isStartElement() ) advance.skipUnknown( Rxml );\n"
        "        advance.afterPass( Rxml );\n    }\n");
    ASSERT_EQ(1, checkWalksUseTheAdvanceRule(good));
    QString commented = good;
    commented.replace(QStringLiteral("        advance.afterPass( Rxml );"), QStringLiteral("        // advance.afterPass( Rxml );"));
    ASSERT_EQ(-1, checkWalksUseTheAdvanceRule(commented));
    QString spaced = good;
    spaced.replace(QStringLiteral("while( !Rxml->atEnd() && !Rxml->isEndElement() )"),
                   QStringLiteral("while ( !Rxml->atEnd() && ! Rxml->isEndElement() )"));
    spaced.replace(QStringLiteral("advance.step( Rxml );"), QStringLiteral("Rxml->readNext();"));
    ASSERT_EQ(-1, checkWalksUseTheAdvanceRule(spaced));
    QString otherReader = good;
    otherReader.replace(QStringLiteral("Rxml"), QStringLiteral("xml"));
    ASSERT_EQ(1, checkWalksUseTheAdvanceRule(otherReader));
    otherReader.replace(QStringLiteral("advance.step( xml );"), QStringLiteral("xml->readNext();"));
    ASSERT_EQ(-1, checkWalksUseTheAdvanceRule(otherReader));
    QString withContinue = good;
    withContinue.replace(QStringLiteral("            Rxml->readNext();\n"), QStringLiteral("            Rxml->readNext();\n            continue;\n"));
    ASSERT_EQ(-1, checkWalksUseTheAdvanceRule(withContinue));
    QString noCatchAll = good;
    noCatchAll.replace(QStringLiteral("        else if( Rxml->isStartElement() ) advance.skipUnknown( Rxml );\n"), QString());
    ASSERT_EQ(-1, checkWalksUseTheAdvanceRule(noCatchAll));

    // The two element readers share the walk skeleton (the handler chains may differ: the GUI has handlers the batch
    // reader lacks, such as lookAssistBaselineChromaSmooth).
    const QString skeleton = QStringLiteral(
        "    ReceiptXmlWalk::Advance advance;\n"
        "    while( !Rxml->atEnd() && !Rxml->isEndElement() )\n    {\n        advance.step( Rxml );\n\n"
        "        if( Rxml->isStartElement() && Rxml->name() == QString( \"exposure\" ) )");
    const QString tail = QStringLiteral(
        "            Rxml->readElementText();\n            Rxml->readNext();\n        }\n"
        "        advance.afterPass( Rxml );\n    }\n");
    ASSERT_EQ(1, countOf(batch, skeleton));
    ASSERT_EQ(1, countOf(window, skeleton));
    ASSERT_EQ(1, countOf(batch, tail));
    ASSERT_TRUE(countOf(window, tail) >= 1);
}

// The GUI's copy of the reader (MainWindow::readXmlElementsFromFile, not linked here) uses the same walk and applies
// the same opt-out scan after it (r2 B1/B2); the loop bottom is the advance rule (RECEIPT-XML-ADJACENT-ELEMENTS-1).
static const QString kOptOutScanCall = QStringLiteral(
    "        advance.afterPass( Rxml );\n    }\n\n");
static const QString kOptOutApply = QStringLiteral(
    "    bool lookAssistDirect = true;\n"
    "    if( optOutWatch.lastDirectValue( Rxml, &lookAssistDirect ) )\n"
    "        receipt->setLookAssistEnabled( lookAssistDirect );");
// r10 (fable r5 B1): both handlers read the value with base's rule through the one shared helper, (bool)toInt() of the
// text, so text with no integer in it is OFF in the batch (CDNG and rendered) and GUI readers alike. RECEIPT-XML-
// ADJACENT-ELEMENTS-1: the walk never steps into a direct child any more, so the r6 direct-child guard is gone and the
// handler sets the flag unconditionally, as base did.
static const QString kOptOutHandler = QStringLiteral(
    "            optOutWatch.sawLookAssistEnabled( Rxml );\n"
    "            const QString lookAssistText = Rxml->readElementText();\n"
    "            optOutWatch.baseRead( lookAssistText );\n"
    "            receipt->setLookAssistEnabled( ReceiptXmlWalk::lookAssistEnabledBaseValue( lookAssistText ) );");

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
    // r5 (sol K6 B3): OptOutWatch records the last plain direct child during the walk instead of re-scanning by
    // characterOffset(), so entity-expanded clips never collide on offset.
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("->characterOffset")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral(".characterOffset")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("m_elementOffset")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("readElementText(")));
    // r10 (fable r5 B1): base's rule is one helper, byte for byte base's expression, never toInt() bare.
    ASSERT_TRUE(helper.indexOf(QStringLiteral(
        "inline bool lookAssistEnabledBaseValue( const QString &text )\n{\n    return (bool)text.toInt();\n}")) >= 0);
    ASSERT_EQ(1, countOf(helper, QStringLiteral("toInt()")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("lookAssistEnabledValue(")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("endOfPass")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("atDirectChild")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("m_steppedPast")));
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("walkStopOffset")));
    ASSERT_TRUE(helper.indexOf(QStringLiteral(
        "if( !m_extensionSeen && reader->isEndElement() && !reader->hasError() )\n            return false;")) >= 0);
    ASSERT_EQ(-1, helper.indexOf(QStringLiteral("text.toInt() != 0")));
    // r14 (adversary A1 on 4f7e7de7, superseding r12's integer-after-error rule): after an XML error the flag is what
    // base's handler last set before the error (A1 on 92184b32).
    const int errorReturn = helper.indexOf(QStringLiteral(
        "        if( reader->hasError() )\n        {\n            if( !m_baseRead ) return false;\n"
        "            *value = m_baseValue;\n            return true;\n        }\n"));
    ASSERT_TRUE(errorReturn >= 0);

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
        "    while( !Rxml->atEnd() && !Rxml->isEndElement() )\n    {\n        advance.step( Rxml );\n\n"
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

TEST(ReceiptLoader, LoadsLookAssistBaselineChromaSmooth)
{
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString path = tmpDir.filePath(QStringLiteral("baseline_chroma_smooth.marxml"));

    for (int expectedCs : { 0, 1, 2, 3 })
    {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        const QByteArray xml = QStringLiteral(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<mlv_files>\n"
            "  <receipt>\n"
            "    <exposure>10</exposure>\n"
            "    <lookAssistEnabled>1</lookAssistEnabled>\n"
            "    <lookAssistBaselineValid>1</lookAssistBaselineValid>\n"
            "    <lookAssistBaselineRawBlack>2048</lookAssistBaselineRawBlack>\n"
            "    <lookAssistBaselineRawWhite>15000</lookAssistBaselineRawWhite>\n"
            "    <lookAssistBaselineChromaSmooth>%1</lookAssistBaselineChromaSmooth>\n"
            "  </receipt>\n"
            "</mlv_files>\n").arg(expectedCs).toUtf8();
        ASSERT_EQ(xml.size(), f.write(xml));
        f.close();

        ReceiptSettings receipt;
        receipt.setLookAssistBaselineChromaSmooth(99);
        QString error_message;
        ASSERT_TRUE(ReceiptLoader::loadFromFile(path, &receipt, &error_message));
        ASSERT_EQ(expectedCs, receipt.lookAssistBaselineChromaSmooth());
        ASSERT_EQ(2048, receipt.lookAssistBaselineRawBlack());
        ASSERT_EQ(15000, receipt.lookAssistBaselineRawWhite());
    }
}

TEST(ReceiptLoader, DualIsoBlackDeltaAndForcedRejectMalformedValuesAndPreserveSentinels)
{
    // Omitted black delta stays -1 (auto), omitted EV stays 1 (auto), omitted forced stays DISO_FORCED (1).
    {
        ReceiptSettings omitted;
        omitted.setDualIsoBlackDelta(55);
        ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso></receipt>"), &omitted));
        ASSERT_EQ(-1, omitted.dualIsoBlackDelta());
        ASSERT_EQ(1, omitted.dualIsoEvCorrection());
        ASSERT_EQ(1, omitted.dualIsoForced());
    }

    // Explicit valid black deltas survive unchanged, including 0 (distinct from omitted -1).
    const struct { const char *text; int expected; } validBlack[] = {
        { "0", 0 },
        { " 0 ", 0 },
        { "-1", -1 },
        { "100", 100 },
        { "-2", -2 },
        { "101", 101 },
        { "2147483647", 2147483647 },
    };
    for (const auto &c : validBlack)
    {
        ReceiptSettings receipt;
        receipt.setDualIsoBlackDelta(55);
        const QByteArray xml = QByteArrayLiteral(
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso>"
            "<dualIsoBlackDelta>") + c.text + QByteArrayLiteral("</dualIsoBlackDelta></receipt>");
        ASSERT_TRUE(loadReceiptText(xml, &receipt));
        ASSERT_EQ(c.expected, receipt.dualIsoBlackDelta());
    }

    // Malformed or overflowing black delta fails with XML parse error and leaves caller state untouched.
    const char *const badBlack[] = {
        "<dualIsoBlackDelta>2147483648</dualIsoBlackDelta>",
        "<dualIsoBlackDelta>-2147483649</dualIsoBlackDelta>",
        "<dualIsoBlackDelta>bad</dualIsoBlackDelta>",
        "<dualIsoBlackDelta></dualIsoBlackDelta>",
        "<dualIsoBlackDelta>   </dualIsoBlackDelta>",
        "<dualIsoBlackDelta/>",
        "<dualIsoBlackDelta>1.5</dualIsoBlackDelta>",
        "<dualIsoBlackDelta>0x1</dualIsoBlackDelta>",
        "<dualIsoBlackDelta>0<x/></dualIsoBlackDelta>",
    };
    for (const char *element : badBlack)
    {
        ReceiptSettings receipt;
        receipt.setDualIsoBlackDelta(55);
        const QByteArray xml = QByteArrayLiteral(
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso>")
            + element + QByteArrayLiteral("</receipt>");
        ASSERT_TRUE(loadReceiptTextStoppedByError(xml, &receipt));
        ASSERT_EQ(55, receipt.dualIsoBlackDelta());
    }

    // First-receipt semantics remain intact.
    {
        ReceiptSettings firstValid;
        ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
            "<root><receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso>"
            "<dualIsoBlackDelta>0</dualIsoBlackDelta></receipt>"
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso>"
            "<dualIsoBlackDelta>2147483648</dualIsoBlackDelta></receipt></root>"), &firstValid));
        ASSERT_EQ(0, firstValid.dualIsoBlackDelta());

        ReceiptSettings firstBad;
        firstBad.setDualIsoBlackDelta(55);
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArrayLiteral(
            "<root><receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso>"
            "<dualIsoBlackDelta>2147483648</dualIsoBlackDelta></receipt>"
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso>"
            "<dualIsoBlackDelta>0</dualIsoBlackDelta></receipt></root>"), &firstBad));
        ASSERT_EQ(55, firstBad.dualIsoBlackDelta());
    }

    // A1 / A3: malformed or out-of-domain dualIsoForced fails with XML parse error instead of silently bypassing forced HQ.
    const char *const badForced[] = {
        "<dualIsoForced>true</dualIsoForced>",
        "<dualIsoForced>false</dualIsoForced>",
        "<dualIsoForced>bad</dualIsoForced>",
        "<dualIsoForced></dualIsoForced>",
        "<dualIsoForced>   </dualIsoForced>",
        "<dualIsoForced/>",
        "<dualIsoForced>2147483648</dualIsoForced>",
        "<dualIsoForced>-2147483649</dualIsoForced>",
        "<dualIsoForced>3</dualIsoForced>",
        "<dualIsoForced>-2</dualIsoForced>",
        "<dualIsoForced>2147483647</dualIsoForced>",
        "<dualIsoForced>-2147483648</dualIsoForced>",
    };
    for (const char *element : badForced)
    {
        ReceiptSettings receipt;
        receipt.setDualIsoForced(2);
        const QByteArray xml = QByteArrayLiteral(
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso>")
            + element + QByteArrayLiteral("</receipt>");
        ASSERT_TRUE(loadReceiptTextStoppedByError(xml, &receipt));
        ASSERT_EQ(2, receipt.dualIsoForced());
    }
    for (int validForced : { -1, 0, 1, 2 })
    {
        ReceiptSettings receipt;
        const QByteArray xml = QStringLiteral(
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIso>1</dualIso>"
            "<dualIsoForced>%1</dualIsoForced></receipt>").arg(validForced).toUtf8();
        ASSERT_TRUE(loadReceiptText(xml, &receipt));
        ASSERT_EQ(validForced, receipt.dualIsoForced());
    }

    // A3: malformed, overflowing, or out-of-domain dualIso fails with XML parse error instead of silently disabling Dual ISO.
    const char *const badDualIso[] = {
        "<dualIso>2147483648</dualIso>",
        "<dualIso>-2147483649</dualIso>",
        "<dualIso>bad</dualIso>",
        "<dualIso></dualIso>",
        "<dualIso>   </dualIso>",
        "<dualIso/>",
        "<dualIso>1.5</dualIso>",
        "<dualIso>-1</dualIso>",
        "<dualIso>3</dualIso>",
        "<dualIso>2147483647</dualIso>",
        "<dualIso>-2147483648</dualIso>",
    };
    for (const char *element : badDualIso)
    {
        ReceiptSettings receipt;
        receipt.setDualIso(1);
        const QByteArray xml = QByteArrayLiteral(
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIsoForced>1</dualIsoForced>")
            + element + QByteArrayLiteral("</receipt>");
        ASSERT_TRUE(loadReceiptTextStoppedByError(xml, &receipt));
        ASSERT_EQ(1, receipt.dualIso());
    }
    for (int validMode : { 0, 1, 2 })
    {
        ReceiptSettings receipt;
        const QByteArray xml = QStringLiteral(
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled><dualIsoForced>1</dualIsoForced>"
            "<dualIso>%1</dualIso></receipt>").arg(validMode).toUtf8();
        ASSERT_TRUE(loadReceiptText(xml, &receipt));
        ASSERT_EQ(validMode, receipt.dualIso());
    }

    // A5: namespaced metadata extensions matching checked Dual ISO local names are skipped, not parsed or rejected.
    const char *const nsExtensions[] = {
        "<m:dualIsoForced>metadata</m:dualIsoForced>",
        "<m:dualIso>metadata</m:dualIso>",
        "<m:dualIsoBlackDelta>metadata</m:dualIsoBlackDelta>",
    };
    for (const char *ext : nsExtensions)
    {
        ReceiptSettings receipt;
        const QByteArray xml = QByteArrayLiteral(
            "<receipt version=\"4\" xmlns:m=\"urn:metadata\">")
            + ext
            + QByteArrayLiteral(
                "<dualIsoForced>1</dualIsoForced><dualIso>1</dualIso>"
                "<dualIsoEvCorrection>-200</dualIsoEvCorrection><dualIsoBlackDelta>0</dualIsoBlackDelta></receipt>");
        ASSERT_TRUE(loadReceiptText(xml, &receipt));
        ASSERT_EQ(1, receipt.dualIsoForced());
        ASSERT_EQ(1, receipt.dualIso());
        ASSERT_EQ(-200, receipt.dualIsoEvCorrection());
        ASSERT_EQ(0, receipt.dualIsoBlackDelta());
    }

    // r6 (sol r5 / luna r5 A1): a namespaced <receipt> root must fail atomically instead of silently dropping
    // namespace-guarded Dual ISO fields while keeping unguarded fields like dualIsoEvCorrection.
    const char *const nsRoots[] = {
        "<receipt xmlns=\"urn:receipt\" version=\"4\"><rawFixesEnabled>1</rawFixesEnabled>"
        "<dualIsoForced>1</dualIsoForced><dualIso>1</dualIso>"
        "<dualIsoEvCorrection>-200</dualIsoEvCorrection><dualIsoBlackDelta>0</dualIsoBlackDelta></receipt>",
        "<root xmlns=\"urn:receipt\"><receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled>"
        "<dualIsoForced>1</dualIsoForced><dualIso>1</dualIso>"
        "<dualIsoEvCorrection>-200</dualIsoEvCorrection><dualIsoBlackDelta>0</dualIsoBlackDelta></receipt></root>",
        "<r:receipt xmlns:r=\"urn:receipt\" version=\"4\"><rawFixesEnabled>1</rawFixesEnabled>"
        "<dualIsoForced>1</dualIsoForced><dualIso>1</dualIso>"
        "<dualIsoEvCorrection>-200</dualIsoEvCorrection><dualIsoBlackDelta>0</dualIsoBlackDelta></r:receipt>",
    };
    for (const char *xml : nsRoots)
    {
        ReceiptSettings receipt;
        receipt.setDualIso(2);
        receipt.setDualIsoEvCorrection(77);
        receipt.setDualIsoBlackDelta(55);
        ASSERT_TRUE(loadReceiptTextStoppedByError(QByteArray(xml), &receipt));
        ASSERT_EQ(2, receipt.dualIso());
        ASSERT_EQ(77, receipt.dualIsoEvCorrection());
        ASSERT_EQ(55, receipt.dualIsoBlackDelta());
    }

    // Plain root with explicit empty xmlns="" still loads; a child in a foreign default xmlns is skipped (#1008 R17bA4).
    {
        ReceiptSettings emptyNsRoot;
        ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
            "<receipt xmlns=\"\" version=\"4\"><rawFixesEnabled>1</rawFixesEnabled>"
            "<dualIsoForced>1</dualIsoForced><dualIso>1</dualIso>"
            "<dualIsoEvCorrection>-200</dualIsoEvCorrection><dualIsoBlackDelta>0</dualIsoBlackDelta></receipt>"),
            &emptyNsRoot));
        ASSERT_EQ(1, emptyNsRoot.dualIsoForced());
        ASSERT_EQ(1, emptyNsRoot.dualIso());
        ASSERT_EQ(-200, emptyNsRoot.dualIsoEvCorrection());
        ASSERT_EQ(0, emptyNsRoot.dualIsoBlackDelta());

        ReceiptSettings foreignChild;
        ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
            "<receipt version=\"4\"><rawFixesEnabled>1</rawFixesEnabled>"
            "<dualIsoForced>1</dualIsoForced><dualIso>1</dualIso>"
            "<dualIsoBlackDelta xmlns=\"urn:other\">0</dualIsoBlackDelta></receipt>"),
            &foreignChild));
        ASSERT_EQ(1, foreignChild.dualIsoForced());
        ASSERT_EQ(1, foreignChild.dualIso());
        ASSERT_EQ(-1, foreignChild.dualIsoBlackDelta());
    }

    // r7 (luna r6 A1): ALL remaining Dual ISO child handlers ignore prefixed/namespaced extensions so none can override
    // plain Dual ISO calibration or settings (even when placed after the plain element).
    {
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
            "<receipt version=\"4\" xmlns:m=\"urn:metadata\"><rawFixesEnabled>1</rawFixesEnabled>"
            "<dualIsoForced>1</dualIsoForced><dualIso>1</dualIso><dualIsoAutoCorrected>1</dualIsoAutoCorrected>"
            "<dualIsoPattern>0</dualIsoPattern><dualIsoEvCorrection>-200</dualIsoEvCorrection>"
            "<dualIsoBlackDelta>0</dualIsoBlackDelta><dualIsoInterpolation>0</dualIsoInterpolation>"
            "<dualIsoAliasMap>0</dualIsoAliasMap><dualIsoFrBlending>1</dualIsoFrBlending>"
            "<dualIsoWhite>0</dualIsoWhite><dualIsoBlack>0</dualIsoBlack>"
            "<m:dualIsoAutoCorrected>0</m:dualIsoAutoCorrected>"
            "<m:dualIsoPattern>3</m:dualIsoPattern>"
            "<m:dualIsoEvCorrection>-1200</m:dualIsoEvCorrection>"
            "<m:dualIsoInterpolation>1</m:dualIsoInterpolation>"
            "<m:dualIsoAliasMap>1</m:dualIsoAliasMap>"
            "<m:dualIsoFrBlending>0</m:dualIsoFrBlending>"
            "<m:dualIsoWhite>12345</m:dualIsoWhite>"
            "<m:dualIsoBlack>6789</m:dualIsoBlack></receipt>"), &receipt));
        ASSERT_EQ(1, receipt.dualIsoForced());
        ASSERT_EQ(1, receipt.dualIso());
        ASSERT_EQ(1, receipt.dualIsoAutoCorrected());
        ASSERT_EQ(0, receipt.dualIsoPattern());
        ASSERT_EQ(-200, receipt.dualIsoEvCorrection());
        ASSERT_EQ(0, receipt.dualIsoBlackDelta());
        ASSERT_EQ(0, receipt.dualIsoInterpolation());
        ASSERT_EQ(0, receipt.dualIsoAliasMap());
        ASSERT_EQ(1, receipt.dualIsoFrBlending());
        ASSERT_EQ(0u, receipt.dualIsoWhite());
        ASSERT_EQ(0u, receipt.dualIsoBlack());

        // Exact luna r6 A1 repro: omitted EV stays 1 (auto), not -1200 from <m:dualIsoEvCorrection>.
        ReceiptSettings evAuto;
        ASSERT_TRUE(loadReceiptText(QByteArrayLiteral(
            "<receipt version=\"4\" xmlns:m=\"urn:metadata\"><rawFixesEnabled>1</rawFixesEnabled>"
            "<dualIsoForced>1</dualIsoForced><dualIso>1</dualIso><dualIsoAutoCorrected>1</dualIsoAutoCorrected>"
            "<m:dualIsoEvCorrection>-1200</m:dualIsoEvCorrection><dualIsoBlackDelta>0</dualIsoBlackDelta></receipt>"),
            &evAuto));
        ASSERT_EQ(1, evAuto.dualIsoEvCorrection());
        ASSERT_EQ(0, evAuto.dualIsoBlackDelta());
    }
}

/* CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: an empty curve element is the default curve, in both XML spellings, and the
 * floor recovery of Look Assist treats that receipt like one without the elements. */
TEST(ReceiptLoader, EmptyCurveElementsLoadAsTheDefaultCurves)
{
    const char *elements[] = { "gradationCurve", "hueVsHue", "hueVsSaturation", "hueVsLuminance", "lumaVsSaturation" };
    // The loader gives a receipt without camMatrixUsed the matrix 0, which blocks the recovery on its own.
    const QByteArray head = QByteArrayLiteral("<receipt version=\"4\"><exposure>5</exposure><camMatrixUsed>1</camMatrixUsed>");
    ReceiptSettings absent;
    ASSERT_TRUE(loadReceiptText(head + "</receipt>", &absent));
    ASSERT_FALSE(ReceiptApplier::floorRecoveryBlocked(absent));
    ReceiptSettings defaults;
    std::string wrong;
    for( const bool selfClosing : { false, true } )
    {
        const std::string form = selfClosing ? " self-closing" : " open-close";
        QByteArray xml = head;
        for( const char *element : elements )
            xml += selfClosing ? QByteArray("<") + element + "/>"
                               : QByteArray("<") + element + "></" + element + ">";
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(xml + "</receipt>", &receipt));
        ASSERT_EQ(5, receipt.exposure());
        if( receipt.gradationCurve() != defaults.gradationCurve() ) wrong += form + " gradationCurve;";
        if( receipt.hueVsHue() != defaults.hueVsHue() ) wrong += form + " hueVsHue;";
        if( receipt.hueVsSaturation() != defaults.hueVsSaturation() ) wrong += form + " hueVsSaturation;";
        if( receipt.hueVsLuminance() != defaults.hueVsLuminance() ) wrong += form + " hueVsLuminance;";
        if( receipt.lumaVsSaturation() != defaults.lumaVsSaturation() ) wrong += form + " lumaVsSaturation;";
        if( ReceiptApplier::floorRecoveryBlocked(receipt) ) wrong += form + " floorRecoveryBlocked;";
    }
    ASSERT_EQ(std::string(), wrong);
}

/* Control: a broken text that is not empty stays in the receipt as it is, so the batch can still refuse it. */
TEST(ReceiptLoader, BrokenCurveTextsStayInTheReceipt)
{
    int broken = 0;
    for( const curve_text_cases::Case &c : curve_text_cases::gradation() )
    {
        if( !c.refused ) continue;
        ++broken;
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(QByteArray("<receipt version=\"4\"><gradationCurve>") + c.text
                                    + "</gradationCurve></receipt>", &receipt));
        ASSERT_EQ(std::string(c.text), receipt.gradationCurve().toStdString());
    }
    for( const curve_text_cases::Case &c : curve_text_cases::hue() )
    {
        if( !c.refused ) continue;
        ++broken;
        QByteArray xml = QByteArrayLiteral("<receipt version=\"4\">");
        for( const char *element : { "hueVsHue", "hueVsSaturation", "hueVsLuminance", "lumaVsSaturation" } )
            xml += QByteArray("<") + element + ">" + c.text + "</" + element + ">";
        ReceiptSettings receipt;
        ASSERT_TRUE(loadReceiptText(xml + "</receipt>", &receipt));
        ASSERT_EQ(std::string(c.text), receipt.hueVsHue().toStdString());
        ASSERT_EQ(std::string(c.text), receipt.hueVsSaturation().toStdString());
        ASSERT_EQ(std::string(c.text), receipt.hueVsLuminance().toStdString());
        ASSERT_EQ(std::string(c.text), receipt.lumaVsSaturation().toStdString());
    }
    ASSERT_EQ(10, broken);
}
