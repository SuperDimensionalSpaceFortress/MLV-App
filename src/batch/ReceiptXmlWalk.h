#ifndef RECEIPTXMLWALK_H
#define RECEIPTXMLWALK_H

/* The Look Assist opt-out of the receipt element readers (ReceiptLoader::parseXmlElements and
 * MainWindow::readXmlElementsFromFile).
 *
 * Their token walk is base's, unchanged: every element handler reads the element's text, then
 * readNext(), so in a compact receipt (no whitespace between elements) it reads the first element,
 * steps past the next one and stops at that one's end element. Reading the rest of a compact receipt
 * changed fields such as cutIn/cutOut with Look Assist off, so the off path was no longer base's
 * output (EXPORT-PRORES-LOOK-ASSIST-1 r2 B1, sol r1 on ed129ee1). What the walk misses that matters
 * to this card is an opt-out: <cutIn>1</cutIn><lookAssistEnabled>0</lookAssistEnabled> left Look Assist
 * on (adversary A1 on 76653777).
 *
 * OptOutWatch only observes the walk (it never moves the reader). When the walk may have missed or
 * mis-read the flag, lastDirectValue() reads the element again with a second reader over the SAME bytes the
 * walk parsed (the walk's device is a QBuffer the caller filled with one read of the file; a file
 * is never opened twice, so a file saved between the two reads cannot mix two versions: r2 adversary
 * A3). It looks only at the element's direct children in no namespace named lookAssistEnabled, so an
 * extension such as <x:lookAssistEnabled> neither hides a later plain opt-out nor overwrites an
 * earlier one (r2 B2), and answers the value of the last such child that has a value: a child the walk
 * read has base's value, toInt of its text (lookAssistEnabledBaseValue: r10, fable r5 B1); a child only the
 * scan reaches holding no integer is skipped (lookAssistEnabledValue: r4, sol r3 B1). A child is read by the walk only
 * when it starts before the element the walk stepped past. A walk that ended on an XML error read nothing after it
 * (r12, fable r11 / opus key3 r11) and is a failed load: the scan answers nothing there, so the walk's own value
 * stands, as on base (r14, adversary A1 on 4f7e7de7). The caller sets Look Assist to
 * that answer, on or off: the last plain direct element wins in every layout, as it does when the walk
 * reads an indented receipt (r6 adversary A1 on 624f97d7: a direct 0, a nested 1 the walk stopped in,
 * then a direct 1, stayed off). With no such element the walk's value stands (an extension-only
 * opt-out base honoured stays honoured), and nothing else the walk read is touched. */

#include <QBuffer>
#include <QByteArray>
#include <QString>
#include <QXmlStreamReader>

namespace ReceiptXmlWalk
{

/* Base's value of a lookAssistEnabled element the walk reads itself, for both handlers (batch: CDNG and rendered
 * export; GUI) and for the scan's re-read of such an element: base's expression, byte for byte. QString::toInt answers
 * 0 for text with no integer in it, so false, garbage, an empty, a whitespace-only or a self-closing element reads OFF,
 * as on base (EXPORT-PRORES-LOOK-ASSIST-1 r10, fable r5 B1, RECEIPT-LOOKASSIST-ENABLED-NONINTEGER-BASE-PARITY-1). */
inline bool lookAssistEnabledBaseValue( const QString &text )
{
    return (bool)text.toInt();
}

/* The value of a lookAssistEnabled element only the scan reaches (one the base walk stepped past or never got to; after
 * an XML error that stopped the walk the scan does not run: r14):
 * true, with the integer's truth in *on, when the text (surrounding whitespace aside) is an integer. An empty element, a
 * child element or garbage text is no value: the caller keeps what it had (the documented default is on), because base
 * never read that element, so a malformed one never switches Look Assist off (r4, sol r3 B1 on 875d5e40). */
inline bool lookAssistEnabledValue( const QString &text, bool *on )
{
    bool ok = false;
    const int value = text.trimmed().toInt( &ok );
    if( !ok ) return false;
    *on = ( value != 0 );
    return true;
}

class OptOutWatch
{
public:
    // Constructed while the reader stands on the receipt (or session clip) start element.
    explicit OptOutWatch( QXmlStreamReader *reader )
        : m_elementOffset( reader->characterOffset() )
    {}

    // In the lookAssistEnabled handler, before it reads the text: base's handler matches local names.
    void sawLookAssistEnabled( QXmlStreamReader *reader )
    {
        if( !reader->namespaceUri().isEmpty() ) m_extensionSeen = true;
    }

    // At the bottom of every pass of the walk. Only a handler's trailing readNext() can leave the reader
    // on a start element there (the catch-all handler reads every start element the loop lands on), and
    // the loop's next readNext() then steps past that element: the walk stops early (r2 adversary A1,
    // which a name comparison missed for a nested <receipt/>).
    void endOfPass( QXmlStreamReader *reader )
    {
        if( reader->isStartElement() && !m_steppedPast )
        {
            m_steppedPast = true;
            // The walk read every direct child that starts before this one, and none from it on (r10).
            m_steppedPastOffset = reader->characterOffset();
        }
    }

    /* In the lookAssistEnabled handler: true while the walk is on the element's direct children. Once a pass ends on a
     * start element (endOfPass), the loop's next readNext() enters that element, and the walk stops at the first end
     * element it meets, so every element it reads from then on is nested inside a direct child. A lookAssistEnabled read
     * there is no value: the handler keeps what it had, as the scan does (it reads direct children only), so a nested
     * <lookAssistEnabled><lookAssistEnabled>0</lookAssistEnabled></lookAssistEnabled> never switches Look Assist off
     * and a later direct element still counts (EXPORT-PRORES-LOOK-ASSIST-1 r6, sol r5 B1 on feabee0a). */
    bool atDirectChild() const { return !m_steppedPast; }
    bool steppedPast() const { return m_steppedPast; }
    qint64 elementOffset() const { return m_elementOffset; }

    /* In the lookAssistEnabled handler, right after it reads the text, at any depth: what base's handler set there (base
     * matches the local name at every depth the walk reaches and sets the flag from the text readElementText returned,
     * up to a child element when it met one). Only a walk that ends on an XML error answers this (lastDirectValue):
     * that load failed and its receipt keeps base's flag exactly (EXPORT-PRORES-LOOK-ASSIST-1 r14, adversary A1 on
     * 92184b32: a nested 0<child/> after the compact walk stepped past its parent left the flag on where base set it off). */
    void baseRead( const QString &text )
    {
        m_baseValue = lookAssistEnabledBaseValue( text );
        m_baseRead = true;
    }

    /* After the walk. With no element stepped past, no extension met and the walk on an end element,
     * the walk handled every direct child, so it read every plain lookAssistEnabled, last one winning,
     * exactly as the scan would: nothing to correct, nothing read again. Every receipt and session MLV
     * App writes is indented, so a session of many clips is read once, as on base. Otherwise true, with the
     * last plain direct element's value in *value, when there is one. */
    bool lastDirectValue( QXmlStreamReader *reader, bool *value ) const
    {
        if( !m_steppedPast && !m_extensionSeen && reader->isEndElement() && !reader->hasError() )
            return false;

        /* A walk that ended on an XML error (readElementText met a child element: ErrorOnUnexpectedElement) is a failed
         * load, and base read nothing after the error. The caller still goes on with this receipt object (the batch
         * auto-default route "using defaults", the GUI default receipt and Import Receipt), so the scan never runs and
         * the flag is base's exactly: the last value base's handler set at any depth (baseRead), or, with none, the
         * value the receipt already had. No element after the error switches Look Assist either way
         * (EXPORT-PRORES-LOOK-ASSIST-1 r14, adversary A1 on 4f7e7de7 and on 92184b32; it supersedes r12's
         * integer-after-error rule). The element the walk stopped in counts with the text before its child (r12). */
        if( reader->hasError() )
        {
            if( !m_baseRead ) return false;
            *value = m_baseValue;
            return true;
        }

        QBuffer *buffer = qobject_cast<QBuffer *>( reader->device() );
        if( !buffer ) return false;

        /* Where the walk stopped reading direct children: an element whose start tag ends before this offset was read
         * by the walk's handler; one at or after it only the scan reaches. With no XML error (above), the walk stops
         * early only by stepping past a start element (endOfPass). -1: the walk read every direct child. */
        qint64 walkStopOffset = -1;
        if( m_steppedPast ) walkStopOffset = m_steppedPastOffset;

        QXmlStreamReader scan( buffer->data() );
        bool found = false;
        while( !scan.atEnd() && !scan.hasError() )
        {
            scan.readNext();
            if( scan.isStartElement() && scan.characterOffset() == m_elementOffset )
            {
                found = true;
                break;
            }
        }
        if( !found ) return false;

        int depth = 0;      // 0: a direct child of the element
        int lastValue = -1; // -1: no plain lookAssistEnabled child read
        while( !scan.atEnd() && !scan.hasError() )
        {
            scan.readNext();
            if( scan.hasError() ) break;
            if( scan.isStartElement() )
            {
                if( depth == 0 && scan.namespaceUri().isEmpty()
                 && scan.name() == QString( "lookAssistEnabled" ) )
                {
                    // Read token by token to the element's own end. A child element in it (mixed content
                    // such as 0<value/>, which the handlers' text read refuses) makes it no value; the scan
                    // goes on, so a malformed earlier one cannot hide a later scalar opt-out (r2 adversary
                    // A2; r4 adversary A1 on 07462a6a). An element the walk's handler read (it starts before
                    // the point the walk stopped, walkStopOffset) keeps base's value, as the handler set it (r10,
                    // fable r5 B1); one only the scan reaches needs an integer, else it is no value and changes
                    // nothing (r4, sol r3 B1). After an XML error the scan never runs (r14, above).
                    const bool walkedElement = walkStopOffset < 0 || scan.characterOffset() < walkStopOffset;
                    QString text;
                    QString textBeforeChild; // what base's readElementText returned when it met the child
                    bool childElement = false;
                    int inner = 0;
                    while( !scan.atEnd() )
                    {
                        scan.readNext();
                        if( scan.hasError() ) break;
                        if( scan.isStartElement() )
                        {
                            if( !childElement ) textBeforeChild = text;
                            childElement = true;
                            ++inner;
                        }
                        else if( scan.isEndElement() )
                        {
                            if( inner == 0 ) break; // the lookAssistEnabled element's own end
                            --inner;
                        }
                        else if( inner == 0 && scan.isCharacters() )
                            text += scan.text();
                    }
                    if( scan.hasError() ) break;
                    if( walkedElement && childElement )
                    {
                        // A walked element holding a child: base's handler read the text before the child (the
                        // error ends readElementText there) and set the flag from it, so that is base's value (r12).
                        // Since r14 a walk that met such an element ended on an XML error and the scan returned above,
                        // so this branch is a guard only: it can never give a walked element a value base did not.
                        lastValue = lookAssistEnabledBaseValue( textBeforeChild ) ? 1 : 0;
                    }
                    else if( !childElement )
                    {
                        bool on = true;
                        if( walkedElement ) lastValue = lookAssistEnabledBaseValue( text ) ? 1 : 0;
                        else if( lookAssistEnabledValue( text, &on ) ) lastValue = on ? 1 : 0;
                    }
                    continue;
                }
                ++depth;
            }
            else if( scan.isEndElement() )
            {
                if( depth == 0 ) break; // the element's own end
                --depth;
            }
        }
        if( lastValue < 0 ) return false;
        *value = ( lastValue == 1 );
        return true;
    }

private:
    qint64 m_elementOffset = -1;
    qint64 m_steppedPastOffset = -1;
    bool m_steppedPast = false;
    bool m_extensionSeen = false;
    bool m_baseRead = false;   // base's handler set the flag at least once (baseRead)
    bool m_baseValue = true;   // the last value it set
};

} // namespace ReceiptXmlWalk

#endif // RECEIPTXMLWALK_H
