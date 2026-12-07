#ifndef RECEIPTXMLWALK_H
#define RECEIPTXMLWALK_H

/* Shared pieces of the receipt and session element walks (ReceiptLoader::parseXmlElements,
 * MainWindow::readXmlElementsFromFile and MainWindow::openSession's clip loop).
 *
 * Advance is the walks' one advance rule: a receipt or session written with no whitespace between
 * elements reads exactly as the same document indented (RECEIPT-XML-ADJACENT-ELEMENTS-1). walkSessionClips is
 * openSession's clip loop and walkReceiptDocument the receipt callers' document walk (r4).
 *
 * OptOutWatch settles the Look Assist flag after the walk. Each lookAssistEnabled the walk reads sets
 * the flag with base's value (toInt of its text). A namespaced extension such as <x:lookAssistEnabled>
 * matches the handlers' local-name test too, so when the walk met one, lastDirectValue() reads the
 * element's direct children again, with a second reader over the SAME bytes the walk parsed (the
 * walk's device is a QBuffer the caller filled with one read of the file), and the last plain
 * lookAssistEnabled child wins. A walk that ended on an XML error is a failed load: the flag is the
 * last value the walk's handler set, and nothing after the error counts. */

#include <QBuffer>
#include <QByteArray>
#include <QString>
#include <QXmlStreamReader>

namespace ReceiptXmlWalk
{

/* Base's value of a lookAssistEnabled element, for both handlers (batch: CDNG and rendered export; GUI) and for the
 * scan's re-read: QString::toInt answers 0 for text with no integer in it, so false, garbage, an empty, a
 * whitespace-only or a self-closing element reads OFF, as on base. */
inline bool lookAssistEnabledBaseValue( const QString &text )
{
    return (bool)text.toInt();
}

/* One advance rule for every receipt/session element walk (RECEIPT-XML-ADJACENT-ELEMENTS-1). Every walk's handler
 * chain ends with a catch-all for any start element, so every start element a pass stands on is consumed: a handler
 * reads it and calls readNext(); the clip loop skips an element it does not name whole, children included
 * (skipUnknown; r4, fable r3 B1 = sol r3 B1); a receipt walk's catch-all reads the element's text and stops on a child
 * element with the typed XML error, in every layout, as base did. After the pass the reader stands either where the
 * step left it (any token but a start element: no handler ran)
 * or on the token after the consumed element; when that token is a start element (compact XML), it is the next
 * sibling, unread, and the next step does not advance again. The rule keys on token state only, never on
 * characterOffset(): Qt gives every start element an internal entity expands the same offset (r4, sol r3 B2). */
class Advance
{
public:
    void step( QXmlStreamReader *reader )        // top of every pass, replacing the bare readNext()
    {
        if( !m_onUnreadStart ) reader->readNext();
        m_onUnreadStart = false;
    }
    void skipUnknown( QXmlStreamReader *reader ) // the last branch of every handler chain
    {
        reader->skipCurrentElement();
        reader->readNext();
    }
    void afterPass( QXmlStreamReader *reader )   // bottom of every pass, after the whole handler chain
    {
        m_onUnreadStart = reader->isStartElement();
    }
private:
    bool m_onUnreadStart = false;
};

/* openSession's clip loop, one copy, executed by the console tests (r4, fable SESSION-CLIP-LOOP-EXECUTED-SEAM-1).
 * Called with the reader on <mlv_files>. openClip() runs with the reader on a <clip> start element and leaves it on
 * that clip's end element; any other element is skipped whole, so every clip after it loads in both layouts. */
template <typename OpenClip>
void walkSessionClips( QXmlStreamReader *reader, OpenClip openClip )
{
    Advance clipAdvance;
    while( !reader->atEnd() && !reader->isEndElement() )
    {
        clipAdvance.step( reader );
        if( reader->isStartElement() && reader->name() == QString( "clip" ) )
        {
            openClip();
            reader->readNext();
        }
        else if( reader->isEndElement() )
        {
            reader->readNext();
        }
        else if( reader->isStartElement() ) clipAdvance.skipUnknown( reader );
        clipAdvance.afterPass( reader );
    }
}

/* The outcome of walkReceiptDocument. */
struct ReceiptDocument
{
    bool found = false;  // a <receipt> element was walked
    bool error = false;  // the reader met an XML error anywhere in the document, after </receipt> too
    QString errorString;
};

/* The receipt document walk of the batch loader, the GUI default receipt and GUI Import Receipt (r4, sol r3 B3/B4).
 * parseReceipt() runs once, with the reader on the first <receipt> start element; the walk then reads the rest of the
 * document, so an XML error after </receipt> (extra content, a truncated tag) is reported as well. A caller applies
 * nothing it parsed when error is set. */
template <typename ParseReceipt>
ReceiptDocument walkReceiptDocument( QXmlStreamReader *reader, ParseReceipt parseReceipt )
{
    ReceiptDocument document;
    while( !reader->atEnd() )
    {
        reader->readNext();
        if( !document.found && reader->isStartElement() && reader->name() == QString( "receipt" ) )
        {
            parseReceipt();
            document.found = true;
        }
    }
    document.error = reader->hasError();
    if( document.error ) document.errorString = reader->errorString();
    return document;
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

    // In the lookAssistEnabled handler, right after it reads the text: the value base's handler set there.
    void baseRead( const QString &text )
    {
        m_baseValue = lookAssistEnabledBaseValue( text );
        m_baseRead = true;
    }

    /* After the walk. With no extension met and the walk on the element's end, the walk read every plain
     * lookAssistEnabled itself, last one winning: nothing to correct. After an XML error, the last value the
     * handler set (or nothing, when it set none). Otherwise true, with the last plain direct child's value in
     * *value, when there is one. */
    bool lastDirectValue( QXmlStreamReader *reader, bool *value ) const
    {
        if( !m_extensionSeen && reader->isEndElement() && !reader->hasError() )
            return false;

        if( reader->hasError() )
        {
            if( !m_baseRead ) return false;
            *value = m_baseValue;
            return true;
        }

        QBuffer *buffer = qobject_cast<QBuffer *>( reader->device() );
        if( !buffer ) return false;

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
                    // Read token by token to the element's own end. Its value is base's: toInt of the text
                    // before any child element (where base's readElementText stops).
                    QString text;
                    QString textBeforeChild;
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
                    lastValue = lookAssistEnabledBaseValue( childElement ? textBeforeChild : text ) ? 1 : 0;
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
    bool m_extensionSeen = false;
    bool m_baseRead = false;   // base's handler set the flag at least once (baseRead)
    bool m_baseValue = true;   // the last value it set
};

} // namespace ReceiptXmlWalk

#endif // RECEIPTXMLWALK_H
