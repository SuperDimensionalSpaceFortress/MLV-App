#ifndef RECEIPTXMLWALK_H
#define RECEIPTXMLWALK_H

/* Shared pieces of the receipt and session element walks (ReceiptLoader::parseXmlElements,
 * MainWindow::readXmlElementsFromFile and the two MainWindow::openSession clip loops).
 *
 * Advance is the walks' one advance rule: a receipt or session written with no whitespace between
 * elements reads exactly as the same document indented (RECEIPT-XML-ADJACENT-ELEMENTS-1).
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

/* One advance rule for every receipt/session element walk (RECEIPT-XML-ADJACENT-ELEMENTS-1). Each handler reads
 * the element's text, then calls readNext(); in compact XML that lands on the next sibling's start element, so the
 * top of the next pass must not advance again. A start element is unread only when the pass moved the reader onto
 * it: a start element no handler took (a walk without a catch-all, such as openSession's clip loop) is advanced
 * past exactly as before, so the walk never stands still. */
class Advance
{
public:
    void step( QXmlStreamReader *reader )      // top of every pass, replacing the bare readNext()
    {
        if( !m_onUnreadStart ) reader->readNext();
        m_onUnreadStart = false;
        m_stepOffset = reader->characterOffset();
    }
    void afterPass( QXmlStreamReader *reader ) // bottom of every pass, after the whole handler chain
    {
        m_onUnreadStart = reader->isStartElement() && reader->characterOffset() != m_stepOffset;
    }
private:
    bool m_onUnreadStart = false;
    qint64 m_stepOffset = -1;
};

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
