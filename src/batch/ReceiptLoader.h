#ifndef RECEIPTLOADER_H
#define RECEIPTLOADER_H

#include <QByteArray>
#include <QString>

class QXmlStreamReader;
class ReceiptSettings;

/* Standalone .marxml receipt parser for batch mode.
 * Extracts XML parsing logic from MainWindow::readXmlElementsFromFile()
 * without requiring a MainWindow instance.
 *
 * Phase 6A: parse and print only.
 * Phase 6B (future): apply parsed settings to mlvObject_t. */
class ReceiptLoader
{
public:
    /* Parse a .marxml receipt file into a ReceiptSettings object.
     * Returns true on success.  On failure, returns false and sets
     * errorMsg to a human-readable description. */
    static bool loadFromFile(const QString &receiptPath,
                             ReceiptSettings *receipt,
                             QString *errorMsg);
    static bool loadFromFile(const QString &receiptPath, ReceiptSettings *receipt,
                             QString *errorMsg, QString *parsedSha256);

    /* Parse an owned in-memory receipt using the file reader's version and
     * opt-out rules. On failure the caller's settings remain unchanged. */
    static bool loadFromBytes(QByteArray receiptBytes,
                              ReceiptSettings *receipt,
                              QString *errorMsg);

    /* Print CDNG-relevant settings from the receipt via BatchLogger.
     * Only prints fields that affect raw/CDNG export — skips color
     * grading, LUT, filter, vignette, sharpening, CA, vidstab, etc. */
    static void printCdngSettings(const ReceiptSettings *receipt);

    /* Read one plain RAW levels element (rawBlack / rawWhite with int64_t pre-v4 clamp,
     * or rawLevels* metadata) if positioned at one. Shared by batch ReceiptLoader and GUI MainWindow. */
    static bool readXmlRawLevelsElement(QXmlStreamReader *Rxml,
                                        ReceiptSettings *receipt,
                                        int version);

private:
    ReceiptLoader() = delete; /* Pure static */

    static bool parseReceipt(QByteArray &receiptBytes,
                             const QString &receiptPath,
                             ReceiptSettings *receipt,
                             QString *errorMsg, QString *parsedSha256 = nullptr);

    /* Internal XML element parser — copied from
     * MainWindow::readXmlElementsFromFile() to avoid MainWindow
     * dependency.  Parses ALL tags (not just CDNG-relevant ones)
     * so that the ReceiptSettings object is fully populated. */
    static void parseXmlElements(QXmlStreamReader *Rxml,
                                 ReceiptSettings *receipt,
                                 int version);
};

#endif // RECEIPTLOADER_H
