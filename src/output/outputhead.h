// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <QList>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QJSValue>
#include <QPointer>
#include <memory>
#include <functional>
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
class Backlight;
class QQuickItem;

// One physical connector. Owns the QML OutputItem/viewport, hardware state
// staging and the physical OutputConfig. Logical geometry, surface placement
// and group membership stay on the logical output.
class OutputHead : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QJSValue rotationOutputHandler READ rotationOutputHandler
                   WRITE setRotationOutputHandler NOTIFY rotationOutputHandlerChanged)
    Q_PROPERTY(QObject* logicalOutput READ logicalOutput CONSTANT FINAL)

public:
    enum class CommitColorResult
    {
        Success,
        Unsupported,
        Failed,
    };

    explicit OutputHead(WOutput *output, LogicalOutput *logicalOutput);
    ~OutputHead() override;

    void createSourceItem(QObject *treelandOutputObject);
    void createMirrorItem(OutputHead *proxy, QObject *treelandOutputObject);
    void recreateSourcePresentation(QObject *treelandOutputObject);
    void recreateMirrorPresentation(OutputHead *sourceHead, QObject *treelandOutputObject);
    void resetPresentation();
    bool hasPresentation() const;
    void setLogicalOutput(LogicalOutput *logicalOutput);
    void setSourceHead(OutputHead *sourceHead);

    static QString getOutputId(wlr_output *output);
    QString getOutputId() const;

    void setOutputItem(WOutputItem *item);
    void setItemPosition(const QPointF &position);
    WOutput *output() const;
    WOutputItem *outputItem() const;
    WOutputViewport *screenViewport() const;
    OutputConfig *config() const;
    QString uuid() const;
    // The head this mirror presents; null for a source head.
    OutputHead *sourceHead() const;
    QObject *logicalOutput() const;

    void invalidate();
    // Source heads that own mirror heads must render a complete primary frame
    // and include the cursor in it, so every mirror viewer can reuse that frame.
    void setSharedSource(bool shared);

    // Sync the QML item and viewport to the physical head's geometry.
    void applyGeometry(const QSize &modePixels, WOutput::Transform transform, qreal scale);
    Q_INVOKABLE void rotationOutput(WOutput::Transform transform);
    Q_INVOKABLE bool setTransform(WOutput::Transform transform);
    void applyPendingGeometry(bool rotateViewport = true);
    bool setExtraState(WOutputHelper::ExtraState state);
    WOutputHelper::ExtraState extraState() const;
    void enable();
    // In copy mode a mirror head selects its advertised mode with the closest
    // aspect ratio to the source head's displayed resolution. It never edits the
    // saved OutputConfig, so leaving copy mode can restore the user's mode.
    bool applyMirrorDisplayMode();
    // A client commit to a mirror head is an explicit user choice, so source
    // changes must not replace that mode/scale with automatic selection.
    void markMirrorDisplayExplicit();
    void updateOutputHardwareLayers();
    void setViewportRotation(WOutput::Transform transform);
    void applyOutputColorConfig();
    void setOutputColor(qreal brightness, uint32_t colorTemperature,
                        std::function<void(CommitColorResult)> resultCallback = nullptr);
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
    void presentationChanged();

private:
    std::pair<WOutputViewport *, QQuickItem *> outputItemProperties() const;

    QPointer<OutputHead> m_sourceHead;
    QPointer<LogicalOutput> m_logicalOutput;
    QPointer<WOutput> m_woutput;
    WOutputItem *m_item = nullptr;
    WOutputViewport *m_outputViewport = nullptr;
    OutputConfig *m_config = nullptr;
    QList<WOutputLayer *> m_hardwareLayersOfSourceOutput;
    QMetaObject::Connection m_sourceViewportConnection;
    QJSValue m_rotationOutputHandler;
    std::unique_ptr<Backlight> m_backlight;
    qreal m_appliedBrightness = -1;
    uint32_t m_appliedColorTemperature = 0;
    QSize m_lastAppliedModePixels;
    WOutput::Transform m_lastAppliedTransform = WOutput::Transform::Normal;
    qreal m_lastAppliedScale = 1.0;
    bool m_invalidated = false;
    bool m_sharingSource = false;
    bool m_mirrorDisplayExplicit = false;
};
