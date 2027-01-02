/*!
 * \file Curves.cpp
 * \author masc4ii
 * \copyright 2018
 * \brief The gradation curves element
 */

#include "Curves.h"
#include "ReceiptSettings.h"
#include <QPainter>
#include <QDebug>
#include <QMouseEvent>
#include "../../src/processing/interpolation/spline_helper.h"


#define SIZEW                (m_width * 2)
#define SIZEH                (m_width * 2)
#define HALFSIZEW            (SIZEW/2)
#define HALFSIZEH            (SIZEH/2)
#define QUARTERSIZEW         (SIZEW/4)
#define QUARTERSIZEH         (SIZEH/4)
#define THREEQUARTERSIZEW    (SIZEW*3/4)
#define THREEQUARTERSIZEH    (SIZEH*3/4)
//The default curve: x and y of its two points
#define DEFAULT_FIRST        0.00001
#define DEFAULT_LAST         1.0

//Constructor
Curves::Curves(QWidget *parent)
    : QLabel(parent) {
    m_width = size().width();
    m_pImage = new QImage( SIZEW, SIZEH, QImage::Format_RGBA8888 );
    m_cursor = QPoint( 0, 0 );
    m_pointSelected = false;
    m_activeLine = LINENR_W;
    m_pProcessing = NULL;
    m_pFrameChanged = NULL;
    m_LoadAll = false;
    m_loadDefault = false;
    m_drawOnly = false;
    resetLines();
}

//Destructor
Curves::~Curves()
{
    delete m_pImage;
}

//Set the processing element that this class can control it
void Curves::setProcessingObject(processingObject_t *processing)
{
    m_pProcessing = processing;
}

//Draw the curves object on a label
void Curves::paintElement()
{
    //If diagram is invisible, width is set to 0 what leads to crashes. So set some width...
    if( m_width < 100 ) m_width = 100;

    //Resize
    delete m_pImage;
    m_pImage = new QImage( SIZEW, SIZEH, QImage::Format_RGBA8888 );

    m_pImage->fill( QColor( 0, 0, 0, 255 ) );
    QPainter painterTc( m_pImage );
    painterTc.setRenderHint(QPainter::Antialiasing);

    //Lines
    painterTc.setPen( QColor( 100, 100, 100, 255 ) );
    painterTc.drawLine( HALFSIZEW-1, 0, HALFSIZEW-1, SIZEH );
    painterTc.drawLine( HALFSIZEW  , 0, HALFSIZEW  , SIZEH );
    painterTc.drawLine( QUARTERSIZEW-1, 0, QUARTERSIZEW-1, SIZEH );
    painterTc.drawLine( QUARTERSIZEW  , 0, QUARTERSIZEW  , SIZEH );
    painterTc.drawLine( THREEQUARTERSIZEW-1, 0, THREEQUARTERSIZEW-1, SIZEH );
    painterTc.drawLine( THREEQUARTERSIZEW  , 0, THREEQUARTERSIZEW  , SIZEH );

    painterTc.drawLine( 0, HALFSIZEH-1, SIZEW, HALFSIZEH-1 );
    painterTc.drawLine( 0, HALFSIZEH  , SIZEW, HALFSIZEH   );
    painterTc.drawLine( 0, QUARTERSIZEH-1, SIZEW, QUARTERSIZEH-1 );
    painterTc.drawLine( 0, QUARTERSIZEH  , SIZEW, QUARTERSIZEH   );
    painterTc.drawLine( 0, THREEQUARTERSIZEH-1, SIZEW, THREEQUARTERSIZEH-1 );
    painterTc.drawLine( 0, THREEQUARTERSIZEH  , SIZEW, THREEQUARTERSIZEH   );

    //Paint line in right order
    if( m_activeLine == LINENR_W )
    {
        paintLine( m_blueLine, &painterTc, QColor( 48, 152, 255, 255 ), false, LINENR_B );
        paintLine( m_greenLine, &painterTc, QColor( 0, 255, 0, 255 ), false, LINENR_G );
        paintLine( m_redLine, &painterTc, QColor( 255, 0, 0, 255 ), false, LINENR_R );
        paintLine( m_whiteLine, &painterTc, QColor( 255, 255, 255, 255 ), true, LINENR_W );
    }
    else if( m_activeLine == LINENR_R )
    {
        paintLine( m_blueLine, &painterTc, QColor( 48, 152, 255, 255 ), false, LINENR_B );
        paintLine( m_greenLine, &painterTc, QColor( 0, 255, 0, 255 ), false, LINENR_G );
        paintLine( m_whiteLine, &painterTc, QColor( 255, 255, 255, 255 ), false, LINENR_W );
        paintLine( m_redLine, &painterTc, QColor( 255, 0, 0, 255 ), true, LINENR_R );
    }
    else if( m_activeLine == LINENR_G )
    {
        paintLine( m_blueLine, &painterTc, QColor( 48, 152, 255, 255 ), false, LINENR_B );
        paintLine( m_redLine, &painterTc, QColor( 255, 0, 0, 255 ), false, LINENR_R );
        paintLine( m_whiteLine, &painterTc, QColor( 255, 255, 255, 255 ), false, LINENR_W );
        paintLine( m_greenLine, &painterTc, QColor( 0, 255, 0, 255 ), true, LINENR_G );
    }
    else //LINENR_B
    {
        paintLine( m_greenLine, &painterTc, QColor( 0, 255, 0, 255 ), false, LINENR_G );
        paintLine( m_redLine, &painterTc, QColor( 255, 0, 0, 255 ), false, LINENR_R );
        paintLine( m_whiteLine, &painterTc, QColor( 255, 255, 255, 255 ), false, LINENR_W );
        paintLine( m_blueLine, &painterTc, QColor( 48, 152, 255, 255 ), true, LINENR_B );
    }

    //Paint to label
    QPixmap pic = QPixmap::fromImage( *m_pImage ).scaled( HALFSIZEW * devicePixelRatio(), (HALFSIZEH) * devicePixelRatio(), Qt::KeepAspectRatio, Qt::SmoothTransformation );
    pic.setDevicePixelRatio( devicePixelRatio() );
    setPixmap( pic );

    //setMinimumSize( 1, 180 ); //Otherwise window won't be smaller than picture
    setMinimumWidth( 1 );
}

//Set active line
void Curves::setActiveLine(uint8_t lineNr)
{
    m_activeLine = lineNr;
    paintElement();
}

//Set the flag for rendering the viewers picture
void Curves::setFrameChangedPointer(bool *pFrameChanged)
{
    m_pFrameChanged = pFrameChanged;
}

//Reset the lines
void Curves::resetLines()
{
    initLine( &m_whiteLine );
    initLine( &m_redLine );
    initLine( &m_greenLine );
    initLine( &m_blueLine );
    if( m_pProcessing != NULL )
    {
        processingSetGCurve( m_pProcessing, 0, NULL, NULL, 0 );
        processingSetGCurve( m_pProcessing, 0, NULL, NULL, 1 );
        processingSetGCurve( m_pProcessing, 0, NULL, NULL, 2 );
        processingSetGCurve( m_pProcessing, 0, NULL, NULL, 3 );
    }
}

//Reset the current line
void Curves::resetCurrentLine()
{
    QVector<QPointF> *line = getActiveLinePointer();
    initLine( line );
    if( m_pProcessing != NULL )
    {
        processingSetGCurve( m_pProcessing, 0, NULL, NULL, m_activeLine );
    }
}

//Load configuration string to settings
void Curves::setConfiguration(QString config)
{
    // A saved Look Assist baseline can be restored directly to the
    // widget without first passing through ReceiptSettings.
    // A text without a usable curve becomes the default curve here and loads
    // like any other: a return kept the curve of the clip before.
    ReceiptSettings::usableGradation( config );
    for( int i = 0; i < 4; i++ )
    {
        QVector<QPointF> *line;
        if( i == 0 ) line = &m_whiteLine;
        else if( i == 1 ) line = &m_redLine;
        else if( i == 2 ) line = &m_greenLine;
        else line = &m_blueLine;

        line->clear();
        //IN-APP-BATCH-PROCESSING-1 (fable key3 B4): a value without a following ';' takes the rest up to the next
        //'?' (or the end), so "0;0;1;1" parses instead of looping forever. Same rule as
        //ReceiptGradeApplier::parseCurveConfiguration.
        auto takeValue = [&config]() {
            const int sep = config.indexOf( ";" );
            const int mark = config.indexOf( "?" );
            if( sep < 0 || ( mark >= 0 && mark < sep ) )
            {
                const int end = mark < 0 ? config.size() : mark;
                const QString value = config.left( end );
                config.remove( 0, end );
                return value;
            }
            const QString value = config.left( sep );
            config.remove( 0, sep + 1 );
            return value;
        };
        while( config.size() > 0 && !config.startsWith( "?" ) )
        {
            float valueX = takeValue().toFloat();
            float valueY = takeValue().toFloat();
            line->append( QPointF( valueX, valueY ) );
        }
        config.remove( 0, 1 ); //remove "?"
    }
    m_LoadAll = true;
    m_loadDefault = linesAreDefault();   // see paintLine
    paintElement();
    m_LoadAll = false;
    m_loadDefault = false;
}

//Do all four lines hold the default curve? The points decide, not the text: configuration() writes 1e-05 where
//ReceiptSettings has 1e-5. They are compared in float, as the engine gets them.
bool Curves::linesAreDefault() const
{
    for( const QVector<QPointF> *line : { &m_whiteLine, &m_redLine, &m_greenLine, &m_blueLine } )
    {
        if( line->size() != 2 ) return false;
        const QPointF &first = line->at( 0 ), &last = line->at( 1 );
        if( float( first.x() ) != float( DEFAULT_FIRST ) || float( first.y() ) != float( DEFAULT_FIRST )
         || float( last.x() ) != float( DEFAULT_LAST ) || float( last.y() ) != float( DEFAULT_LAST ) ) return false;
    }
    return true;
}

//Get a configuration string to save settings
QString Curves::configuration()
{
    QString config;
    config.clear();

    for( int i = 0; i < m_whiteLine.size(); i++ )
    {
        config.append( QString( "%1;%2;" ).arg( m_whiteLine.at(i).x() ).arg( m_whiteLine.at(i).y() ) );
    }
    config.append( QString( "?" ) );
    for( int i = 0; i < m_redLine.size(); i++ )
    {
        config.append( QString( "%1;%2;" ).arg( m_redLine.at(i).x() ).arg( m_redLine.at(i).y() ) );
    }
    config.append( QString( "?" ) );
    for( int i = 0; i < m_greenLine.size(); i++ )
    {
        config.append( QString( "%1;%2;" ).arg( m_greenLine.at(i).x() ).arg( m_greenLine.at(i).y() ) );
    }
    config.append( QString( "?" ) );
    for( int i = 0; i < m_blueLine.size(); i++ )
    {
        config.append( QString( "%1;%2;" ).arg( m_blueLine.at(i).x() ).arg( m_blueLine.at(i).y() ) );
    }
    if( m_blueLine.isEmpty() ) config.append( QLatin1Char('?') );
    //qDebug() << "Save gradation curve:" << config;
    return config;
}

//Mouse pressed -> select a point
void Curves::mousePressEvent(QMouseEvent *mouse)
{
    QVector<QPointF> *line = getActiveLinePointer();
    if( line->size() < 2 ) initLine( line );

    if( ( mouse->localPos().x() ) < line->at(0).x() / 2 * (float)SIZEW+10
     && ( mouse->localPos().x() ) > line->at(0).x() / 2 * (float)SIZEW-10
     && ( HALFSIZEH-mouse->localPos().y() ) < (line->at(0).y() / 2 * (float)SIZEH+10)
     && ( HALFSIZEH-mouse->localPos().y() ) > (line->at(0).y() / 2 * (float)SIZEH-10) )
    {
        m_firstPoint = true;
    }
    else if( ( mouse->localPos().x() ) < line->at(line->count()-1).x() / 2 * (float)SIZEW+10
     && ( mouse->localPos().x() ) > line->at(line->count()-1).x() / 2 * (float)SIZEW-10
     && ( HALFSIZEH-mouse->localPos().y() ) < (line->at(line->count()-1).y() / 2 * (float)SIZEH+10)
     && ( HALFSIZEH-mouse->localPos().y() ) > (line->at(line->count()-1).y() / 2 * (float)SIZEH-10) )
    {
        m_lastPoint = true;
    }
    else
    {
        for( int i = 1; i < line->count()-1; i++ )
        {
            /*qDebug() << mouse->localPos().x() << mouse->localPos().y()
                     << m_whiteLine.at(i).x() / 2 * (float)SIZE
                     << m_whiteLine.at(i).y() / 2 * (float)SIZE;*/
            if( ( mouse->localPos().x() ) < line->at(i).x() / 2 * (float)SIZEW+10
             && ( mouse->localPos().x() ) > line->at(i).x() / 2 * (float)SIZEW-10
             && ( HALFSIZEH-mouse->localPos().y() ) < (line->at(i).y() / 2 * (float)SIZEH+10)
             && ( HALFSIZEH-mouse->localPos().y() ) > (line->at(i).y() / 2 * (float)SIZEH-10) )
            {
                line->removeAt( i );
                break;
            }
        }
        //New point
        m_pointSelected = true;
    }
}

//Mouse doubleclicked -> delete point
void Curves::mouseDoubleClickEvent(QMouseEvent *mouse)
{
    QVector<QPointF> *line = getActiveLinePointer();
    for( int i = 1; i < line->count()-1; i++ )
    {
        if( ( mouse->localPos().x() ) < line->at(i).x() / 2 * (float)SIZEW+10
         && ( mouse->localPos().x() ) > line->at(i).x() / 2 * (float)SIZEW-10
         && ( HALFSIZEH-mouse->localPos().y() ) < (line->at(i).y() / 2 * (float)SIZEH+10)
         && ( HALFSIZEH-mouse->localPos().y() ) > (line->at(i).y() / 2 * (float)SIZEH-10) )
        {
            line->removeAt( i );
            paintElement();
            break;
        }
    }
}

//Mouse released -> deselect point
void Curves::mouseReleaseEvent(QMouseEvent *mouse)
{
    movePoint( mouse->localPos().x(), mouse->localPos().y(), false );
    m_pointSelected = false;
    m_firstPoint = false;
    m_lastPoint = false;
}

//Mouse moved -> move marker
void Curves::mouseMoveEvent(QMouseEvent *mouse)
{
    movePoint( mouse->localPos().x(), mouse->localPos().y(), true );
}

//Resize element
void Curves::resizeEvent(QResizeEvent *event)
{
    m_width = size().width();
    // A resize only redraws. The curve is unchanged (its points are normalized), and a resize is not user input, so it
    // arrives inside a Look Assist pump turn while the worker reads the processing object (adversary A1, r4).
    m_drawOnly = true;
    paintElement();
    m_drawOnly = false;
    event->accept();
}

//Paint line
void Curves::paintLine(QVector<QPointF> line, QPainter *pPainter, QColor color, bool active, uint8_t channel)
{
    //Make color a bit more grey, if line is not active
    if( !active )
    {
        color = QColor( color.red()/2.0, color.green()/2.0, color.blue()/2, color.alpha() );
    }

    //Build input sets
    float *pXin = (float*)malloc( sizeof(float) * line.size() );
    float *pYin = (float*)malloc( sizeof(float) * line.size() );
    //Build output sets
    float *pXout = (float*)malloc( sizeof(float) * SIZEW );
    float *pYout = (float*)malloc( sizeof(float) * SIZEW );
    //Without memory for the points nothing is drawn or installed, without memory for the line only the line is missing.
    //A channel without points needs no memory for them (malloc may answer 0 bytes with NULL).
    const bool havePoints = line.isEmpty() || ( pXin != NULL && pYin != NULL );
    const bool haveLine = pXout != NULL && pYout != NULL;

    int numIn = line.size();
    int numOut = haveLine ? SIZEW : 0;

    //Data into input sets
    for( int i = 0; havePoints && i < line.size(); i++ )
    {
        pXin[i] = line.at(i).x();
        pYin[i] = line.at(i).y();
    }

    //Data into x of output sets
    for( int i = 0; i < numOut; i++ )
    {
        pXout[i] = i / (float)SIZEW;
    }

    //Get the interpolated line
    // The processing engine resets zero- and one-point channels to
    // identity. A spline needs at least two points, even for display.
    // It also moves a point whose x does not grow, so it runs without memory for the line too (numOut is 0 then): the
    // points below must be drawn where they always are.
    int ret = 0;
    if( numIn < 2 )
    {
        for( int i = 0; i < numOut; ++i ) pYout[i] = pXout[i];
    }
    else if( havePoints ) ret = spline1dc( pXin , pYin , &numIn, pXout, pYout, &numOut );
    else ret = 1;
    //qDebug() << ret;

    //Draw the line
    if( ret == 0 && haveLine )
    {
        pPainter->setPen( QPen( QBrush( color ), 2 ) );
        if( pYout[0] > 1.0 ) pYout[0] = 1.0;
        else if( pYout[0] < 0.0001 ) pYout[0] = 0.0001;
        for( int i = 1; i < numOut; i++ )
        {
            if( pYout[i] > 1.0 ) pYout[i] = 1.0;
            else if( pYout[i] < 0.0001 ) pYout[i] = 0.0001;
            pPainter->drawLine( pXout[i-1]*SIZEW, SIZEH-(pYout[i-1]*SIZEH), pXout[i]*SIZEW, SIZEH-(pYout[i]*SIZEH) );
        }
    }

    //Draw Points
    if( active && havePoints )
    {
        pPainter->setPen( QPen( QBrush( color ), 1 ) );
        pPainter->setBrush( color );
        for( int i = 0; i < line.size(); i++ )
        {
            pPainter->drawEllipse( pXin[i]*SIZEW-7, SIZEH-(pYin[i]*SIZEH)-7, 15, 15 );
        }
    }

    //Set Procesing Element if available
    if( !m_drawOnly && ( active || m_LoadAll ) )
    {
        // The engine keeps its table when an install fails. A default that fails must not leave the curve of the clip
        // before, so that channel then goes to the straight line, which needs no memory. Never before the install: a
        // render that runs at the same time would read it. Without memory for the points there is no install to try. A
        // line with fewer than two points is the straight line by itself and needs none.
        if( m_pProcessing != NULL )
        {
            const bool installed = havePoints && processingSetGCurve( m_pProcessing, numIn, pXin, pYin, channel ) == 0;
            if( !installed && ( m_loadDefault || numIn < 2 ) ) processingSetGCurve( m_pProcessing, 0, NULL, NULL, channel );
        }
        if( m_pFrameChanged != NULL ) *m_pFrameChanged = true;
    }

    //CleanUp
    free( pXin );
    free( pYin );
    free( pXout );
    free( pYout );
}

//Init / delete line
void Curves::initLine(QVector<QPointF> *line)
{
    line->clear();
    line->append( QPointF( DEFAULT_FIRST, DEFAULT_FIRST ) );
    line->append( QPointF( DEFAULT_LAST, DEFAULT_LAST ) );
}

//Move a point around
void Curves::movePoint(qreal x, qreal y, bool release)
{
    QVector<QPointF> *line = getActiveLinePointer();
    //move the marker
    if( m_pointSelected )
    {
        if ( 0.0001 > x * 2 / (float)SIZEW ) x = 0.001 / 2.0 * (float)SIZEW;
        if ( 1.0 < x * 2 / (float)SIZEW ) x = 0.99 / 2.0 * (float)SIZEW;
        if ( 0.0001 > 1.0 - ( y * 2 / (float)SIZEH ) ) y = -( 0.0001 - 1.0 ) / 2.0 * (float) SIZEH;
        if ( 1.0 < 1.0 - ( y * 2 / (float)SIZEH ) ) y = 0.0;

        int i;
        //Search the right position for the grabbed point
        for( i = 0; i < line->count()-1; i++ )
        {
            if( line->at(i).x() > x * 2 / (float)SIZEW )
            {
                break;
            }
        }
        //insert it for drawing
        line->insert( i, QPointF( x * 2 / (float)SIZEW,
                                  1.0 - ( y * 2 / (float)SIZEH ) ) );
        paintElement();
        //and grab it again
        if( release ) line->removeAt( i );
    }
    //Drag first point up & down
    else if( m_firstPoint )
    {
        float yNew = 1.0 - ( y * 2 / (float)SIZEH );
        QPointF point = line->takeFirst();
        if( yNew > 1.0 ) yNew = 1.0;
        else if( yNew < 0.0001 ) yNew = 0.0001;
        point.setY( yNew );
        line->prepend( point );
        paintElement();
    }
    //Drag last point up & down
    else if( m_lastPoint )
    {
        float yNew = 1.0 - ( y * 2 / (float)SIZEH );
        QPointF point = line->takeLast();
        if( yNew > 1.0 ) yNew = 1.0;
        else if( yNew < 0.0001 ) yNew = 0.0001;
        point.setY( yNew );
        line->append( point );
        paintElement();
    }
}

//Get a pointer to the active line
QVector<QPointF> *Curves::getActiveLinePointer()
{
    if( m_activeLine == LINENR_R ) return &m_redLine;
    else if( m_activeLine == LINENR_G ) return &m_greenLine;
    else if( m_activeLine == LINENR_B ) return &m_blueLine;
    else return &m_whiteLine;
}
