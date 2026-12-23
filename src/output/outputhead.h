// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <QList>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QJSValue>
#include <QPointer>
#include <utility>

#include <woutput.h>
#include <woutputhelper.h>

Q_MOC_INCLUDE(<woutputitem.h>)

struct wlr_output;

WAYLIB_SERVER_BEGIN_NAMESPACE
class WOutput;
class WOutputItem;
class WOutputViewport;
class WOutputLayer;
class WQuickTextureProxy;
WAYLIB_SERVER_END_NAMESPACE

WAYLIB_SERVER_USE_NAMESPACE

class LogicalOutput;
class OutputConfig;
class QQmlEngine;
class QQuickItem;

// One physical connector. Owns the QML OutputItem/viewport, hardware state
// staging and the physical OutputConfig. Logical geometry, surface placement
// and group membership stay on the logical output.
class OutputHead : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QJSValue rotationOutputHandler READ rotationOutputHandler
                   WRITE setRotationOutputHandler NOTIFY rotationOutputHandlerChanged)
    Q_PROPERTY(bool source READ isSource CONSTANT FINAL)
    Q_PROPERTY(QObject* logicalOutput READ logicalOutput CONSTANT FINAL)

public:
    explicit OutputHead(WOutput *output, LogicalOutput *logicalOutput);
    ~OutputHead() override;

    void createSourceItem(QQmlEngine *engine, QObject *treelandOutputObject);
    void createMirrorItem(OutputHead *proxy, QQmlEngine *engine,
                          QObject *treelandOutputObject);

    static QString getOutputId(wlr_output *output);
    QString getOutputId() const;

    void setOutputItem(WOutputItem *item);
    void setItemPosition(const QPointF &position);
    WOutput *output() const;
    WOutputItem *outputItem() const;
    WOutputViewport *screenViewport() const;
    OutputConfig *config() const;
    QString uuid() const;
    bool isSource() const;
    bool isMirror() const;
    // The head this mirror presents; null for a source head.
    OutputHead *sourceHead() const;
    QObject *logicalOutput() const;
    LogicalOutput *sourceOutput() const;

    void invalidate();

    // Sync the QML item and viewport to the physical head's geometry.
    void applyGeometry(const QSize &modePixels, WOutput::Transform transform, qreal scale);
    Q_INVOKABLE void rotationOutput(WOutput::Transform transform);
    Q_INVOKABLE bool setTransform(WOutput::Transform transform);
    void applyPendingGeometry(bool rotateViewport = true);
    bool setExtraState(WOutputHelper::ExtraState state);
    WOutputHelper::ExtraState extraState() const;
    void enable();
    void updateOutputHardwareLayers();
    void setViewportRotation(WOutput::Transform transform);
    qreal preferredScaleFactor(const QSize &pixelSize) const;

    qreal lastAppliedScale() const { return m_lastAppliedScale; }
    const QSize &lastAppliedModePixels() const { return m_lastAppliedModePixels; }
    WOutput::Transform lastAppliedTransform() const { return m_lastAppliedTransform; }

    QJSValue rotationOutputHandler() const;
    void setRotationOutputHandler(const QJSValue &handler);

    static double calcPreferredScale(double widthPx,
                                     double heightPx,
                                     double widthMm,
                                     double heightMm);

Q_SIGNALS:
    void rotationOutputHandlerChanged();
    void geometryApplied(const QSize &previousItemSize);

private:
    std::pair<WOutputViewport *, QQuickItem *> outputItemProperties() const;

    QPointer<OutputHead> m_sourceHead;
    QPointer<LogicalOutput> m_logicalOutput;
    QPointer<WOutput> m_woutput;
    WOutputItem *m_item = nullptr;
    WOutputViewport *m_outputViewport = nullptr;
    OutputConfig *m_config = nullptr;
    QList<WOutputLayer *> m_hardwareLayersOfSourceOutput;
    QJSValue m_rotationOutputHandler;
    QSize m_lastAppliedModePixels;
    WOutput::Transform m_lastAppliedTransform = WOutput::Transform::Normal;
    qreal m_lastAppliedScale = 1.0;
    bool m_invalidated = false;
};
