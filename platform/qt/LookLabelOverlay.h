/*!
 * \file LookLabelOverlay.h
 * \brief LOOK-FULLSCREEN-PARITY-1: rasterises the fullscreen "current look" label once per change.
 *        Both fullscreen present paths (GpuDisplayWindow's swapchain and GraphicsZoomView's CPU
 *        viewport) cache the image this returns and only composite it per frame.
 */

#ifndef LOOKLABELOVERLAY_H
#define LOOKLABELOVERLAY_H

#include <QFont>
#include <QImage>
#include <QString>

/*! \brief LOOK-LABEL-FONT-SETTINGS-1: the label's font at `fontPx` pixels, DemiBold. Segoe UI on Windows (the pixels
 *  every Windows user already sees); elsewhere the system UI font, which is always installed. */
QFont lookLabelFont( int fontPx );

/*! \brief White text on a translucent dark rounded backing, premultiplied ARGB32, in device pixels.
 *  The backing keeps it readable on bright frames and the soft edge on dark ones. `fontPx` is the
 *  text height (look_label::fontPixels). A null image for empty text.
 *  LOOK-LABEL-PLAYBACK-INFO-1: one line per '\n' (the look line, then the playback-info lines), each
 *  right-aligned; a single line renders exactly as before. */
QImage renderLookLabelOverlayImage( const QString &text, int fontPx );

#endif // LOOKLABELOVERLAY_H
