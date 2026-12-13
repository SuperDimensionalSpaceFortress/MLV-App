#ifndef RAWLEVELSAUTOBUTTON_H
#define RAWLEVELSAUTOBUTTON_H

/* RAW-LEVELS-AUTO-DETECT-1 r2 (adversary a054d98f A8): the "Auto" button beside the RAW white slider.
 * MainWindow.ui puts each RAW slider in a NESTED grid (gridLayout_31 / gridLayout_32) inside frameRawCorrection's top-level
 * grid, and QLayout::indexOf only sees a layout's DIRECT items, so a lookup on parentWidget()->layout() finds nothing and
 * no button is created. gridHolding searches every nested layout for the grid that holds the widget directly. */

#include <QGridLayout>
#include <QLayout>
#include <QLayoutItem>
#include <QString>
#include <QToolButton>
#include <QWidget>

namespace rawlevels_ui
{

/* The grid layout under root (root itself or any nested layout) that holds widget as a direct item; *index = its item
 * index there. nullptr when no grid holds it. */
inline QGridLayout *gridHolding( QLayout *root, QWidget *widget, int *index = nullptr )
{
    if( !root || !widget ) return nullptr;
    if( QGridLayout *grid = qobject_cast<QGridLayout *>( root ) )
    {
        const int at = grid->indexOf( widget );
        if( at >= 0 )
        {
            if( index ) *index = at;
            return grid;
        }
    }
    for( int i = 0; i < root->count(); ++i )
    {
        QLayoutItem *item = root->itemAt( i );
        if( !item || !item->layout() ) continue;
        if( QGridLayout *found = gridHolding( item->layout(), widget, index ) ) return found;
    }
    return nullptr;
}

/* Adds a QToolButton (objectName, text, toolTip) in a new column of the slider's row, in the grid that directly holds the
 * slider. nullptr (and nothing created) when no grid under the slider's parent widget holds it. */
inline QToolButton *addButtonBesideSlider( QWidget *slider, const QString &objectName, const QString &text,
                                           const QString &toolTip )
{
    if( !slider || !slider->parentWidget() ) return nullptr;
    int at = -1;
    QGridLayout *grid = gridHolding( slider->parentWidget()->layout(), slider, &at );
    if( !grid || at < 0 ) return nullptr;
    int row = -1, column = -1, rowSpan = 0, columnSpan = 0;
    grid->getItemPosition( at, &row, &column, &rowSpan, &columnSpan );
    QToolButton *button = new QToolButton( slider->parentWidget() );
    button->setObjectName( objectName );
    button->setText( text );
    button->setToolTip( toolTip );
    grid->addWidget( button, row, grid->columnCount() );
    return button;
}

}

#endif // RAWLEVELSAUTOBUTTON_H
