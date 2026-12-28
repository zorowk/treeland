// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <QRectF>
#include <QTransform>
#include <tuple>

inline QSize displayedPixels(QSize frame, int quarterTurns)
{
    return quarterTurns % 2 ? frame.transposed() : frame;
}

// Both sizes are physical pixels in display orientation. The result is
// normalized to the panel, so applying the panel DPR is a separate step.
inline QRectF mirrorContentRect(QSize source, QSize panel)
{
    if (source.isEmpty() || panel.isEmpty())
        return {};
    const auto fitted = QSizeF(source).scaled(QSizeF(panel), Qt::KeepAspectRatio);
    const qreal w = fitted.width() / panel.width();
    const qreal h = fitted.height() / panel.height();
    return { (1 - w) / 2, (1 - h) / 2, w, h };
}

// wlroots delivers coordinates rotated for the mapped layout output.
// Convert to the physical panel's orientation before removing the bars.
inline QTransform mirrorInputTransform(const QRectF &content, int panelTurns, int sourceTurns)
{
    if (content.isEmpty() || panelTurns < 0 || panelTurns > 3 || sourceTurns < 0 || sourceTurns > 3)
        return {};

    QTransform transform;
    transform.scale(1 / content.width(), 1 / content.height());
    transform.translate(-content.x(), -content.y());
    if (panelTurns != sourceTurns) {
        transform.translate(0.5, 0.5);
        transform.rotate(90 * (panelTurns - sourceTurns));
        transform.translate(-0.5, -0.5);
    }
    return transform;
}

inline auto mirrorModeRank(QSize source, QSize panel, int sourceRefresh, int refresh,
                           bool current, bool preferred)
{
    const qint64 a = qint64(source.width()) * panel.height();
    const qint64 b = qint64(source.height()) * panel.width();
    const double coverage = a > 0 && b > 0 ? double(qMin(a, b)) / qMax(a, b) : 0;
    const auto distance = sourceRefresh > 0 ? qAbs(qint64(sourceRefresh) - refresh) : 0;
    // The smaller cross product is the fitted scale times the source area.
    // Prefer more image pixels before using coverage to break ties.
    return std::tuple(qMin(a, b), coverage, -distance,
                      current, preferred);
}
