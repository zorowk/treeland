// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <QList>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QSize>
#include <QJSValue>
#include <QPointer>
#include <memory>
#include <optional>
#include <functional>
#include <utility>

#include <woutput.h>
#include <woutputhelper.h>

Q_MOC_INCLUDE(<woutputitem.h>)
Q_MOC_INCLUDE("output/logicaloutput.h")

struct wlr_output;
struct wlr_output_state;
struct wlr_output_mode;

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
    Q_PROPERTY(QSize frameSize READ frameSize NOTIFY contentGeometryChanged FINAL)
    Q_PROPERTY(QRectF contentRect READ contentRect NOTIFY contentGeometryChanged FINAL)
    Q_PROPERTY(QJSValue rotationOutputHandler READ rotationOutputHandler
                   WRITE setRotationOutputHandler NOTIFY rotationOutputHandlerChanged)
    Q_PROPERTY(LogicalOutput *logicalOutput READ logicalOutput NOTIFY logicalOutputChanged FINAL)

public:
    enum class CommitColorResult
    {
        Success,
        Unsupported,
        Failed,
    };

    explicit OutputHead(WOutput *output, QObject *parent);
    ~OutputHead() override;

    void recreateSourcePresentation();
    void recreateMirrorPresentation(OutputHead *sourceHead);
    void resetPresentation();
    bool hasPresentation() const;
    void setLogicalOutput(LogicalOutput *logicalOutput);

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
    OutputHead *mirrorSource() const;
    LogicalOutput *logicalOutput() const;

    enum class ModeResult { Skipped, Unchanged, Changed, Failed };
    ModeResult applyMirrorDisplayMode();
    void rememberMirrorPreference(bool modeChanged, bool scaleChanged);
    ModeResult restoreIndependentMode();
    QSize frameSize() const;
    QRectF contentRect() const;
    void invalidate();
    static QSizeF logicalSize(QSize modePixels, WOutput::Transform transform, qreal scale);
    // Sync the QML item and viewport to the physical head's geometry.
    void applyGeometry(const QSize &modePixels, WOutput::Transform transform, qreal scale);
    Q_INVOKABLE void rotationOutput(WOutput::Transform transform);
    Q_INVOKABLE bool setTransform(WOutput::Transform transform);
    void applyPendingGeometry(bool rotateViewport = true);
    bool setExtraState(WOutputHelper::ExtraState state, std::function<void()> onCommitted = {});
    WOutputHelper::ExtraState extraState() const;
    bool commitConfiguration(wlr_output_state *state, bool active);
    void enable();
    bool disable();
    bool active() const { return output() && m_active; }
    void setActive(bool active);
    bool setPower(bool on);
    void updateOutputHardwareLayers();
    void setViewportRotation(WOutput::Transform transform);
    void applyOutputColorConfig();
    void setOutputColor(qreal brightness, uint32_t colorTemperature,
                        std::function<void(CommitColorResult)> resultCallback = nullptr);
    qreal preferredScaleFactor(const QSize &pixelSize) const;

    QJSValue rotationOutputHandler() const;
    void setRotationOutputHandler(const QJSValue &handler);

    static double calcPreferredScale(double widthPx,
                                     double heightPx,
                                     double widthMm,
                                     double heightMm);

Q_SIGNALS:
    void activeChanged();
    void rotationOutputHandlerChanged();
    void cancelPendingRotation();
    void displayModeFailed(OutputHead *head);
    void contentGeometryChanged();
    void presentationChanged();
    void logicalOutputChanged();

private:
    struct DisplayMode {
        QSize size;
        int refresh;
        float scale;
        bool fixed;
        bool operator==(const DisplayMode &) const = default;
    };
    struct Timing {
        QSize size;
        int refresh;
        bool preferred;
        bool operator==(const Timing &) const = default;
    };
    struct ModeInputs {
        QPointer<OutputHead> source;
        QSize sourcePixels;
        int refresh;
        DisplayMode panel;
        int transform;
        bool enabled;
        QList<Timing> timings;
        bool operator==(const ModeInputs &) const = default;
    };
    DisplayMode currentDisplayMode() const;
    void saveIndependentMode();
    ModeResult tryDisplayMode(wlr_output_mode *mode, DisplayMode target, WOutput::Transform transform);
    std::optional<WOutput::Transform> m_initialMirrorTransform;
    std::optional<DisplayMode> m_independentMode;
    std::optional<ModeInputs> m_lastSelection;
    bool m_selectionFailed = false;
    bool m_mirrorDisplayExplicit = false;

    void createSourceItem();
    void createMirrorItem(OutputHead *proxy);
    std::pair<WOutputViewport *, QQuickItem *> outputItemProperties() const;

    QPointer<LogicalOutput> m_logicalOutput;
    // The old viewport can still be attached while the logical source changes.
    QPointer<OutputHead> m_presentationSource;
    QPointer<WOutput> m_woutput;
    WOutputItem *m_item = nullptr;
    WOutputViewport *m_outputViewport = nullptr;
    OutputConfig *m_config = nullptr;
    QList<WOutputLayer *> m_hardwareLayersOfSourceOutput;
    QMetaObject::Connection m_sourceGeometryConnection;
    QMetaObject::Connection m_sourceViewportConnection;
    QJSValue m_rotationOutputHandler;
    std::unique_ptr<Backlight> m_backlight;
    qreal m_appliedBrightness = -1;
    uint32_t m_appliedColorTemperature = 0;
    // Power commits leave the configured connector active.
    bool m_active = false;
    bool m_invalidated = false;
};
