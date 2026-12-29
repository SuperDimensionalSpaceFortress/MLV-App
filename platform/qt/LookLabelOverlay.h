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

/*! \brief PLAYBACK-INFO-LABEL-CPU-WORDING-1 r2 (adversary A3 on d651eccb): the size renderLookLabelOverlayImage( text, fontPx )
 *  has, from the font metrics alone (no image is allocated or painted). An empty size for empty text or fontPx <= 0. */
QSize lookLabelOverlaySize( const QString &text, int fontPx );

/*! \brief PLAYBACK-INFO-LABEL-CPU-WORDING-1 r1b (adversary A1 on 93e5e38c): the same image at `fontPx`, or redrawn at a smaller
 *  text height (look_label::fittedFontPixels) when it is wider than `maxWidthPx` (look_label::fitWidthPixels of the surface), so
 *  every field stays on the surface instead of being clipped or squeezed. An image that fits is exactly
 *  renderLookLabelOverlayImage( text, fontPx ). r2: a null image, with nothing rasterised, when the label is still wider than
 *  `maxWidthPx` at the floor height (look_label::labelFitsWidth): it would not be drawn. */
QImage renderLookLabelOverlayImageFitted( const QString &text, int fontPx, int maxWidthPx );

#endif // LOOKLABELOVERLAY_H
