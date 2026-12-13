/*!
 * \file JumpSlider.cpp
 * \author masc4ii
 * \copyright 2017
 * \brief A slider which directly jumps to a clicked position
 */

#include "JumpSlider.h"
#include <QStyleOptionSlider>

//Reimplement MousePressEvent -> Jump to clicked position
void JumpSlider::mousePressEvent(QMouseEvent *event)
{
    QStyleOptionSlider opt;
    initStyleOption(&opt);
    QRect sr = style()->subControlRect(QStyle::CC_Slider, &opt, QStyle::SC_SliderHandle, this);

    if( event->button() == Qt::LeftButton &&
        !sr.contains( event->pos() ) )
    {
        int newVal;
        if( orientation() == Qt::Vertical )
        {
           double halfHandleHeight = ( 0.5 * sr.height() ) + 0.5;
           int adaptedPosY = height() - event->y();
           if( adaptedPosY < halfHandleHeight )
                 adaptedPosY = halfHandleHeight;
           if( adaptedPosY > height() - halfHandleHeight )
                 adaptedPosY = height() - halfHandleHeight;
           double newHeight = ( height() - halfHandleHeight ) - halfHandleHeight;
           double normalizedPosition = ( adaptedPosY - halfHandleHeight )  / newHeight ;

           newVal = minimum() + ( maximum()-minimum() ) * normalizedPosition;
        }
        else
        {
            double halfHandleWidth = ( 0.5 * sr.width() ) + 0.5;
            int adaptedPosX = event->x();
            if ( adaptedPosX < halfHandleWidth )
                  adaptedPosX = halfHandleWidth;
            if ( adaptedPosX > width() - halfHandleWidth )
                  adaptedPosX = width() - halfHandleWidth;
            double newWidth = ( width() - halfHandleWidth ) - halfHandleWidth;
            double normalizedPosition = ( adaptedPosX - halfHandleWidth )  / newWidth ;

            newVal = minimum() + ( ( maximum()-minimum() ) * normalizedPosition );
        }

        if( invertedAppearance() )
            setValue( maximum() - newVal );
        else
            setValue( newVal );

        //A jump onto the current value sends no valueChanged: announce the user's seek
        emit actionTriggered( QAbstractSlider::SliderMove );

        event->accept();
    }
    QSlider::mousePressEvent(event);
}

//Reimplement MouseMoveEvent -> a held drag that leaves the position alone (clamped at an end, or inside one frame) is
//still a seek, and QSlider sends nothing for it (PLAYBACK-INFO-DF-DROPPED-COUNT-1 r3, adversary 0e9b8a6c A1)
void JumpSlider::mouseMoveEvent(QMouseEvent *event)
{
    const int positionBefore = sliderPosition();
    QSlider::mouseMoveEvent(event);
    if( isSliderDown() && sliderPosition() == positionBefore )
        emit actionTriggered( QAbstractSlider::SliderMove );
}

