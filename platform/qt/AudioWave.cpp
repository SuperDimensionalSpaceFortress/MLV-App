/*!
 * \file AudioWave.cpp
 * \author masc4ii
 * \copyright 2017
 * \brief Paint audio track
 */

#include <QDebug>
#include <QLinearGradient>
#include <QPainter>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "AudioWave.h"

//Constructor
AudioWave::AudioWave()
{
    m_pAudioWave = new QImage( 1000, 32, QImage::Format_RGB888 );

    //Calc colors for Track
    for( int x = 0; x < 32; x++ )
    {
        //red lut
        m_red[x] = 32 * x - 480;
        if( m_red[x] > 255 ) m_red[x] = 255;
        if( m_red[x] < 0 ) m_red[x] = 0;

        //green lut
        m_green[x] = -32 * x + 992;
        if( m_green[x] > 255 ) m_green[x] = 255;
        if( m_green[x] < 0 ) m_green[x] = 0;
    }
}

//Destructor
AudioWave::~AudioWave()
{
    delete m_pAudioWave;
}

//Make a image of the audio track - as mono, mirror negative part to positive part
QImage AudioWave::getMonoWave(int16_t *pAudioTrack, uint64_t audioSize, uint16_t width, int pixelRatio)
{
    if( width == 0 ) return *m_pAudioWave;
    if( pixelRatio <= 0 ) pixelRatio = 1;
    delete m_pAudioWave;

    const uint64_t scaledWidth = static_cast<uint64_t>( width ) * static_cast<uint64_t>( pixelRatio );
    const int imgWidth = static_cast<int>( scaledWidth > 65535ULL ? 65535ULL : scaledWidth );
    const int imgHeight = 32 * pixelRatio;

    m_pAudioWave = new QImage( imgWidth, imgHeight, QImage::Format_RGB888 );

    //Background with gradient
    QRect rect( 0, 0, imgWidth, imgHeight );
    QPainter painter( m_pAudioWave );
    QLinearGradient gradient( rect.topLeft(), (rect.topLeft() + rect.bottomLeft() ) / 2 ); // diagonal gradient from top-left to bottom-right
    gradient.setColorAt( 0, QColor( 99, 120, 106, 255 ) );
    gradient.setColorAt( 1, QColor( 43, 74, 53, 255 ) );
    painter.fillRect(rect, gradient);

    //If no data or shorter than 1 int16 sample -> no wave -> return
    const uint64_t totalSamples = audioSize / sizeof( int16_t );
    if( pAudioTrack == NULL || totalSamples == 0 || imgWidth <= 0 ) return *m_pAudioWave;

    const uint64_t pointPackageSize = totalSamples / static_cast<uint64_t>( imgWidth );
    const int maxBarHeight = imgHeight - 1;

    //For each point in the graphic
    for( int x = 0; x < imgWidth; x++ )
    {
        int32_t maxPeak = 0;

        if( pointPackageSize > 0 )
        {
            const uint64_t base = pointPackageSize * static_cast<uint64_t>( x );
            for( uint64_t i = 0; i < pointPackageSize && ( base + i ) < totalSamples; i++ )
            {
                const int32_t sample = static_cast<int32_t>( pAudioTrack[base + i] );
                const int32_t mag = sample >= 0 ? sample : ( sample == -32768 ? 32767 : -sample - 1 );
                if( mag > maxPeak ) maxPeak = mag;
            }
        }
        else
        {
            // Tiny truncated clip (< imgWidth samples): map column x safely into [0, totalSamples - 1]
            const uint64_t sampleIdx = ( static_cast<uint64_t>( x ) * totalSamples ) / static_cast<uint64_t>( imgWidth );
            const int32_t sample = static_cast<int32_t>( pAudioTrack[sampleIdx] );
            maxPeak = sample >= 0 ? sample : ( sample == -32768 ? 32767 : -sample - 1 );
        }

        // Guard zero/silent energy BEFORE calling log() so log(0) -> -inf -> UB cast can never occur
        if( maxPeak <= 0 ) continue;

        //Some funny math to make it nice at max height of 32 pixel
        const double scaled = ( 100.0 * std::log( static_cast<double>( maxPeak ) ) + static_cast<double>( maxPeak ) / 10.0 )
                            / 116.0 * static_cast<double>( pixelRatio );
        if( !std::isfinite( scaled ) || scaled <= 0.0 ) continue;
        const double clamped = scaled > static_cast<double>( maxBarHeight ) ? static_cast<double>( maxBarHeight ) : scaled;
        const int barHeight = static_cast<int>( clamped );

        //Paint point
        for( int i = 0; i < barHeight; i++ )
        {
            const int lutIdx = std::max( 0, std::min( 31, i / pixelRatio ) );
            QColor color = QColor( m_red[lutIdx], m_green[lutIdx], 100, 255 );
            m_pAudioWave->setPixelColor( x, imgHeight - 1 - i, color );
        }
    }

    return *m_pAudioWave;
}

