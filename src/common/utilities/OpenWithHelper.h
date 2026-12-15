#pragma once

#include <QImage>
#include <QString>
#include <QWidget>

namespace utilities
{

bool openImageWith(const QImage &image, QWidget *parent = nullptr);
void openFileWith(const QString &filePath, QWidget *parent = nullptr);

} // namespace utilities
