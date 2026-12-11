#ifndef IMAGE_LAYER_H
#define IMAGE_LAYER_H

#include <QImage>
#include <QRectF>
#include <QString>

struct ImageLayer
{
    QString id;
    QString name;
    QImage image;
    QImage correctedImage;
    QRectF worldRect;
    qreal opacity = 1.0;
    bool visible = true;
};

#endif // IMAGE_LAYER_H
