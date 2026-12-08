#ifndef RAWLEVELSRECEIPTXML_H
#define RAWLEVELSRECEIPTXML_H

/* RAW-LEVELS-AUTO-DETECT-1: the receipt XML of the RAW levels provenance, shared by the GUI writer / reader
 * (MainWindow::writeXmlElementsToFile / readXmlElementsFromFile) and the batch reader (ReceiptLoader). Header-only, so
 * the receipt loader (and its fuzz target) does not link the validator. */

#include <QString>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#include "../../platform/qt/ReceiptSettings.h"

namespace rawlevels
{

/* Copies the RAW levels pair AND its provenance (adversary A14: a receipt transfer -- the export clone, Reset Receipt, a
 * two-field paste -- never moves the numbers without the ownership, or the ownership without the numbers). */
inline void copyRawLevels( ReceiptSettings *to, ReceiptSettings *from )
{
    if( !to || !from ) return;
    to->setRawBlack( from->rawBlack() );
    to->setRawWhite( from->rawWhite() );
    to->setRawLevelsSource( from->rawLevelsSource() );
    to->setRawLevelsHeaderBlack( from->rawLevelsHeaderBlack() );
    to->setRawLevelsHeaderWhite( from->rawLevelsHeaderWhite() );
    to->setRawLevelsMeasuredBlack( from->rawLevelsMeasuredBlack() );
    to->setRawLevelsMeasuredWhite( from->rawLevelsMeasuredWhite() );
    to->setRawLevelsVerdict( from->rawLevelsVerdict() );
    to->setRawLevelsClipKey( from->rawLevelsClipKey() );
    to->setRawLevelsValidatorVersion( from->rawLevelsValidatorVersion() );
}

/* Written only when the source or the validator version is non-zero, so a receipt that never met the validator stays
 * byte-identical; an old receipt without them reads as source 0 (legacy). */
inline void writeReceiptXml( QXmlStreamWriter *xmlWriter, ReceiptSettings *receipt )
{
    if( !xmlWriter || !receipt ) return;
    if( receipt->rawLevelsSource() == 0 && receipt->rawLevelsValidatorVersion() == 0 ) return;
    xmlWriter->writeTextElement( "rawLevelsSource",           QString( "%1" ).arg( receipt->rawLevelsSource() ) );
    xmlWriter->writeTextElement( "rawLevelsHeaderBlack",      QString( "%1" ).arg( receipt->rawLevelsHeaderBlack() ) );
    xmlWriter->writeTextElement( "rawLevelsHeaderWhite",      QString( "%1" ).arg( receipt->rawLevelsHeaderWhite() ) );
    xmlWriter->writeTextElement( "rawLevelsMeasuredBlack",    QString( "%1" ).arg( receipt->rawLevelsMeasuredBlack() ) );
    xmlWriter->writeTextElement( "rawLevelsMeasuredWhite",    QString( "%1" ).arg( receipt->rawLevelsMeasuredWhite() ) );
    xmlWriter->writeTextElement( "rawLevelsVerdict",          receipt->rawLevelsVerdict() );
    xmlWriter->writeTextElement( "rawLevelsClipKey",          receipt->rawLevelsClipKey() );
    xmlWriter->writeTextElement( "rawLevelsValidatorVersion", QString( "%1" ).arg( receipt->rawLevelsValidatorVersion() ) );
}

/* r4 (pass 6 A2, 877fb79e): a provenance number is read strictly; empty or non-numeric text is NOT zero (zero is a real
 * measurement / a real level) but the field's "not on record" value, so a hand-edited stamp is re-measured. */
inline int strictReceiptInt( const QString &text, int notOnRecord )
{
    /* exactly what writeReceiptXml writes: an optional '-' and 1..9 ASCII digits, nothing else (no space, no '+') */
    const int sign = text.startsWith( QLatin1Char( '-' ) ) ? 1 : 0;
    const int digits = text.size() - sign;
    if( digits < 1 || digits > 9 ) return notOnRecord;
    int value = 0;
    for( int i = sign; i < text.size(); ++i )
    {
        const ushort c = text.at( i ).unicode();
        if( c < '0' || c > '9' ) return notOnRecord;
        value = value * 10 + ( c - '0' );
    }
    return sign ? -value : value;
}

/* True when the reader is on one of the provenance elements and consumed it (the caller then calls readNext()). */
inline bool readReceiptXmlElement( QXmlStreamReader *xmlReader, ReceiptSettings *receipt )
{
    if( !xmlReader || !receipt || !xmlReader->isStartElement() ) return false;
    /* r17 (adversary 25011b28 A10): a receipt writes its elements in no namespace (writeReceiptXml, MainWindow), so an
     * element in any namespace (<x:rawLevelsSource> under xmlns:x, or a default xmlns on the element) is an extension's,
     * never the receipt's: it overrode a header pin with source User when matched on the local name. */
    if( !xmlReader->namespaceUri().isEmpty() ) return false;
    const QString name = xmlReader->name().toString();
    if( name == QLatin1String( "rawLevelsSource" ) ) receipt->setRawLevelsSource( strictReceiptInt( xmlReader->readElementText(), 0 ) );
    else if( name == QLatin1String( "rawLevelsHeaderBlack" ) ) receipt->setRawLevelsHeaderBlack( strictReceiptInt( xmlReader->readElementText(), -1 ) );
    else if( name == QLatin1String( "rawLevelsHeaderWhite" ) ) receipt->setRawLevelsHeaderWhite( strictReceiptInt( xmlReader->readElementText(), -1 ) );
    else if( name == QLatin1String( "rawLevelsMeasuredBlack" ) ) receipt->setRawLevelsMeasuredBlack( strictReceiptInt( xmlReader->readElementText(), -1 ) );
    else if( name == QLatin1String( "rawLevelsMeasuredWhite" ) ) receipt->setRawLevelsMeasuredWhite( strictReceiptInt( xmlReader->readElementText(), -1 ) );
    else if( name == QLatin1String( "rawLevelsVerdict" ) ) receipt->setRawLevelsVerdict( xmlReader->readElementText() );
    else if( name == QLatin1String( "rawLevelsClipKey" ) ) receipt->setRawLevelsClipKey( xmlReader->readElementText() );
    else if( name == QLatin1String( "rawLevelsValidatorVersion" ) ) receipt->setRawLevelsValidatorVersion( strictReceiptInt( xmlReader->readElementText(), 0 ) );
    else return false;
    return true;
}

}

#endif // RAWLEVELSRECEIPTXML_H
