#ifndef DUALISOPIXELCHECKXML_H
#define DUALISOPIXELCHECKXML_H

/* AUTO-DISO-PIXEL-RESCUE-1: the receipt XML of dualIsoPixelCheck, shared by the GUI writer / reader and the batch reader
 * (ReceiptLoader). Header-only, as RawLevelsReceiptXml.h is, so the receipt loader (and its fuzz target) does not link the
 * check itself. */

#include "RawLevelsReceiptXml.h"

namespace dualisopixels
{

/* A receipt or session file without the tag, or with a value nobody writes, reads as this (Check::Decided): the clip is
 * left as the file has it and is never asked. */
constexpr int kCheckWithoutTag = 1;

/* Always written: leaving out 0 would turn "not asked" into "decided" on the next load. */
inline void writeReceiptXml( QXmlStreamWriter *xmlWriter, ReceiptSettings *receipt )
{
    if( !xmlWriter || !receipt ) return;
    xmlWriter->writeTextElement( "dualIsoPixelCheck", QString( "%1" ).arg( receipt->dualIsoPixelCheck() ) );
}

/* True when the reader is on the element and consumed it (the caller then calls readNext()). */
inline bool readReceiptXmlElement( QXmlStreamReader *xmlReader, ReceiptSettings *receipt )
{
    if( !xmlReader || !receipt || !xmlReader->isStartElement() ) return false;
    if( !xmlReader->namespaceUri().isEmpty() || xmlReader->name() != QLatin1String( "dualIsoPixelCheck" ) ) return false;
    /* exactly what writeReceiptXml writes: "-0" or "00" is not a 0, which would let the clip be asked */
    const QString text = xmlReader->readElementText();
    const bool written = text == QLatin1String( "0" ) || text == QLatin1String( "1" ) || text == QLatin1String( "2" );
    receipt->setDualIsoPixelCheck( written ? text.toInt() : kCheckWithoutTag );
    return true;
}

}

#endif // DUALISOPIXELCHECKXML_H
