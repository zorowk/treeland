// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include "surface/surfacewrapper.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QRectF>
#include <QString>

class OutputManager;
class RootSurfaceContainer;

// Remember window positions for each arrangement of logical desktop rectangles.
class PlacementTracker : public QObject
{
    Q_OBJECT
public:
    struct WindowData
    {
        QRectF area;
        QPointF position;
        quint64 interactiveMoveResizeCount = 0;

        bool isValid() const { return !area.isEmpty(); }
    };

    explicit PlacementTracker(RootSurfaceContainer *rootContainer,
                              OutputManager *outputManager,
                              QObject *parent = nullptr);

    void init(const QString &key);
    void inhibit();
    void uninhibit();
    bool isInhibited() const { return m_inhibitCount > 0; }
    void restore(const QString &key);

    void add(SurfaceWrapper *surface);
    void remove(SurfaceWrapper *surface);

private Q_SLOTS:
    void savePosition();
    void onSurfaceRoleChanged();
    void onSurfaceTypeChanged();
    void onSurfaceInvalidated();
    void onSurfaceDestroyed(QObject *obj);

private:
    static bool isCandidateType(const SurfaceWrapper *surface);
    static bool isTrackable(const SurfaceWrapper *surface);
    WindowData dataForWindow(const SurfaceWrapper *surface) const;
    void eraseSurface(SurfaceWrapper *surface);
    bool canSave(const SurfaceWrapper *surface) const;

    RootSurfaceContainer *m_rootContainer = nullptr;
    OutputManager *m_outputManager = nullptr;
    QHash<QString, QHash<SurfaceWrapper *, WindowData>> m_data;
    QList<SurfaceWrapper *> m_savedWindows;
    QString m_currentKey;
    int m_inhibitCount = 0;
};
