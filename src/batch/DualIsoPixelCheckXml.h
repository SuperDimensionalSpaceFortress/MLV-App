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
    const int value = rawlevels::strictReceiptInt( xmlReader->readElementText(), kCheckWithoutTag );
    receipt->setDualIsoPixelCheck( value >= 0 && value <= 2 ? value : kCheckWithoutTag );
    return true;
}

}

#endif // DUALISOPIXELCHECKXML_H
