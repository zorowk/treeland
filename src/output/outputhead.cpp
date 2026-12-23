// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "outputhead.h"

#include <wscopedvalue.h>
#include <wlr_all.h>

#include "common/treelandlogging.h"
#include "output/logicaloutput.h"
#include "core/waylandserver.h"
#include "dconfig/dconfigmanager.h"
#include "outputconfig.hpp"
#include "treelandconfig.hpp"

#include <wlayersurface.h>
#include <woutput.h>
#include <woutputhelper.h>
#include <woutputitem.h>
#include <woutputlayout.h>
#include <woutputrenderwindow.h>
#include <woutputviewport.h>
#include <wquicktextureproxy.h>

#include <QQmlEngine>
#include <QQmlComponent>

#include <cmath>
#include <limits>
#include <utility>

namespace {
std::pair<WOutputViewport *, QQuickItem *> findOutputItemProperties(WOutputItem *item)
{
    Q_ASSERT(item);
    auto *viewport = item->findChild<WOutputViewport *>({}, Qt::FindDirectChildrenOnly);
    Q_ASSERT(viewport);
    auto *textureProxy = item->findChild<WQuickTextureProxy *>();
    Q_ASSERT(textureProxy);
    return std::make_pair(viewport, textureProxy);
}
} // namespace

OutputHead::OutputHead(WOutput *output, LogicalOutput *logicalOutput)
    : QObject(logicalOutput)
    , m_woutput(output)
    , m_logicalOutput(logicalOutput)
{
    m_config = DConfigManager::instance()->outputConfig(getOutputId(output->handle()));
    connect(output, &WOutput::beforeDestroy, this, &OutputHead::invalidate, Qt::DirectConnection);
}

OutputHead::~OutputHead()
{
    invalidate();
    if (m_item) {
        delete m_item;
        m_item = nullptr;
    }
}

QString OutputHead::getOutputId(wlr_output *output)
{
    const QString model = QString::fromUtf8(output->model);
    const QString serial = QString::fromUtf8(output->serial);
    if (!model.isEmpty() && !serial.isEmpty())
        return model + serial;
    return QString::fromUtf8(output->name);
}

QString OutputHead::getOutputId() const
{
    auto *native = output();
    return native ? getOutputId(native->handle()) : QString();
}

void OutputHead::createSourceItem(QQmlEngine *engine, QObject *treelandOutputObject)
{
    if (!engine || !output())
        return;
    auto *config = WaylandServer::instance()->globalConfig();
    QQmlComponent delegate(engine, "Treeland", "SourceOutput");
    QObject *obj = delegate.beginCreate(engine->rootContext());
    if (Q_UNLIKELY(!obj))
        qCFatal(lcTlOutput) << "Can't create SourceOutput:" << delegate.errorString();

    QQmlEngine::setObjectOwnership(obj, QQmlEngine::CppOwnership);
    delegate.setInitialProperties(obj, {
        { "forceSoftwareCursor", config->forceSoftwareCursor() },
        { "treelandOutput", QVariant::fromValue<QObject *>(treelandOutputObject) },
        { "outputHead", QVariant::fromValue<QObject *>(this) },
    });
    delegate.completeCreate();

    WOutputItem *outputItem = qobject_cast<WOutputItem *>(obj);
    Q_ASSERT(outputItem);
    auto *contentItem = WaylandServer::instance()->window()->contentItem();
    outputItem->setParentItem(contentItem);
    outputItem->setOutput(output());
    setOutputItem(outputItem);
    obj->setParent(this);

    connect(WaylandServer::instance()->globalConfig(),
            &TreelandConfig::forceSoftwareCursorChanged,
            obj,
            [obj, config]() {
                const auto forceSoftwareCursor = config->forceSoftwareCursor();
                qCInfo(lcTlOutput) << "forceSoftwareCursor changed to" << forceSoftwareCursor;
                obj->setProperty("forceSoftwareCursor", forceSoftwareCursor);
            });
}

void OutputHead::createMirrorItem(OutputHead *proxy, QQmlEngine *engine,
                                  QObject *treelandOutputObject)
{
    if (!proxy || !engine)
        return;
    m_sourceHead = proxy;
    QQmlComponent delegate(engine, "Treeland", "MirrorOutput");
    QObject *obj = delegate.createWithInitialProperties(
        {
            { "targetOutputItem", QVariant::fromValue(proxy->outputItem()) },
            { "treelandOutput", QVariant::fromValue<QObject *>(treelandOutputObject) },
            { "outputHead", QVariant::fromValue<QObject *>(this) },
        },
        engine->rootContext());
    if (Q_UNLIKELY(!obj))
        qCFatal(lcTlOutput) << "Can't create MirrorOutput:" << delegate.errorString();

    QQmlEngine::setObjectOwnership(obj, QQmlEngine::CppOwnership);
    auto *contentItem = WaylandServer::instance()->window()->contentItem();
    auto *outputItem = qobject_cast<WOutputItem *>(obj);
    Q_ASSERT(outputItem);
    outputItem->setParentItem(contentItem);
    outputItem->setOutput(output());
    setOutputItem(outputItem);
    obj->setParent(this);

    updateOutputHardwareLayers();
    connect(proxy->screenViewport(),
            &WOutputViewport::hardwareLayersChanged,
            this,
            &OutputHead::updateOutputHardwareLayers);
}

void OutputHead::setOutputItem(WOutputItem *item)
{
    Q_ASSERT(item);
    Q_ASSERT(!m_item);
    m_item = item;
    m_outputViewport = item->property("screenViewport").value<WOutputViewport *>();
}

void OutputHead::setItemPosition(const QPointF &position)
{
    if (m_item)
        m_item->setPosition(position);
}

WOutput *OutputHead::output() const
{
    if (m_invalidated)
        return nullptr;
    return m_woutput;
}

WOutputItem *OutputHead::outputItem() const
{
    return m_item;
}

WOutputViewport *OutputHead::screenViewport() const
{
    return m_outputViewport;
}

OutputConfig *OutputHead::config() const
{
    return m_config;
}

QString OutputHead::uuid() const
{
    return m_config ? m_config->uuid() : QString();
}

bool OutputHead::isSource() const
{
    return !m_sourceHead;
}

bool OutputHead::isMirror() const
{
    return m_sourceHead;
}

OutputHead *OutputHead::sourceHead() const
{
    return m_sourceHead;
}

QObject *OutputHead::logicalOutput() const
{
    return m_logicalOutput;
}

LogicalOutput *OutputHead::sourceOutput() const
{
    return m_sourceHead
        ? qobject_cast<LogicalOutput *>(m_sourceHead->logicalOutput())
        : nullptr;
}

std::pair<WOutputViewport *, QQuickItem *> OutputHead::outputItemProperties() const
{
    return findOutputItemProperties(m_item);
}

double OutputHead::calcPreferredScale(double widthPx, double heightPx, double widthMm, double heightMm)
{
    if (widthPx <= 0 || heightPx <= 0 || widthMm <= 0 || heightMm <= 0)
        return 1.0;

    const double lenPx = std::hypot(widthPx, heightPx);
    const double lenMm = std::hypot(widthMm, heightMm);
    const double lenPxStd = std::hypot(1920.0, 1080.0);
    const double lenMmStd = std::hypot(477.0, 268.0);
    const double a = 0.00158;
    const double fix = (lenMm - lenMmStd) * (lenPx / lenPxStd) * a;
    const double scaleFactor = (lenPx / lenMm) / (lenPxStd / lenMmStd) + fix;
    return std::round(scaleFactor * 4) / 4.0;
}

qreal OutputHead::preferredScaleFactor(const QSize &pixelSize) const
{
    auto *native = output();
    if (!native)
        return 1.0;
    auto *handle = native->handle();
    return calcPreferredScale(pixelSize.width(), pixelSize.height(),
                              handle->phys_width, handle->phys_height);
}

void OutputHead::applyGeometry(const QSize &modePixels, WOutput::Transform transform, qreal scale)
{
    if (!modePixels.isValid() || modePixels.isEmpty() || !std::isfinite(scale) || scale <= 0.0)
        return;

    QSize logical = modePixels;
    if (int(transform) % 2 != 0)
        logical.transpose();

    const QSizeF itemSize(logical.width() / scale, logical.height() / scale);
    const QSizeF previousItemSize = m_item ? m_item->size() : QSizeF();
    if (m_item) {
        m_item->setWidth(itemSize.width());
        m_item->setHeight(itemSize.height());
    }
    if (m_outputViewport) {
        m_outputViewport->setWidth(modePixels.width() / scale);
        m_outputViewport->setHeight(modePixels.height() / scale);
    }

    m_lastAppliedModePixels = modePixels;
    m_lastAppliedTransform = transform;
    m_lastAppliedScale = scale;

    if (!m_item || m_item->size() == previousItemSize)
        Q_EMIT geometryApplied(previousItemSize.toSize());
}

bool OutputHead::setTransform(WOutput::Transform transform)
{
    auto *handle = output() ? output()->handle() : nullptr;
    if (!handle || handle->width <= 0 || handle->height <= 0)
        return false;

    auto extra = extraState();
    if (!extra)
        extra = WOutputHelper::ExtraState();
    wlr_output_state_set_transform(extra.get(), static_cast<wl_output_transform>(transform));
    if (!setExtraState(extra))
        return false;

    applyPendingGeometry(false);
    return true;
}

void OutputHead::setViewportRotation(WOutput::Transform transform)
{
    if (!m_outputViewport)
        return;

    int angle = 0;
    switch (transform) {
    case WOutput::Transform::R90:
        angle = 90;
        break;
    case WOutput::Transform::R180:
        angle = 180;
        break;
    case WOutput::Transform::R270:
        angle = -90;
        break;
    default:
        break;
    }
    m_outputViewport->setRotation(angle);
}

QJSValue OutputHead::rotationOutputHandler() const
{
    return m_rotationOutputHandler;
}

void OutputHead::setRotationOutputHandler(const QJSValue &handler)
{
    if (m_rotationOutputHandler.equals(handler))
        return;
    m_rotationOutputHandler = handler;
    Q_EMIT rotationOutputHandlerChanged();
}

void OutputHead::rotationOutput(WOutput::Transform transform)
{
    if (m_rotationOutputHandler.isCallable()) {
        QJSValueList args;
        args << QJSValue(static_cast<int>(transform));
        m_rotationOutputHandler.call(args);
        return;
    }

    setViewportRotation(transform);
    setTransform(transform);
}

void OutputHead::applyPendingGeometry(bool rotateViewport)
{
    auto *native = output();
    if (!native)
        return;

    auto *handle = native->handle();
    QSize mode = handle->current_mode
        ? QSize(handle->current_mode->width, handle->current_mode->height)
        : QSize(handle->width, handle->height);
    auto transform = native->orientation();
    qreal scale = native->scale();

    if (auto extra = extraState()) {
        if (extra->committed & WLR_OUTPUT_STATE_MODE) {
            if (extra->mode_type == WLR_OUTPUT_STATE_MODE_FIXED && extra->mode) {
                mode = QSize(extra->mode->width, extra->mode->height);
            } else if (extra->mode_type == WLR_OUTPUT_STATE_MODE_CUSTOM) {
                mode = QSize(extra->custom_mode.width, extra->custom_mode.height);
            }
        }
        if (extra->committed & WLR_OUTPUT_STATE_TRANSFORM)
            transform = static_cast<WOutput::Transform>(extra->transform);
        if (extra->committed & WLR_OUTPUT_STATE_SCALE)
            scale = extra->scale;
    }

    applyGeometry(mode, transform, scale);
    if (rotateViewport)
        setViewportRotation(transform);
}

bool OutputHead::setExtraState(WOutputHelper::ExtraState state)
{
    auto *window = m_outputViewport ? m_outputViewport->outputRenderWindow() : nullptr;
    auto *helper = window ? window->getOutputHelper(m_outputViewport) : nullptr;
    if (!helper || !helper->setExtraState(state))
        return false;
    if (auto *woutput = output())
        woutput->scheduleFrame();
    return true;
}

WOutputHelper::ExtraState OutputHead::extraState() const
{
    auto *window = m_outputViewport ? m_outputViewport->outputRenderWindow() : nullptr;
    auto *helper = window ? window->getOutputHelper(m_outputViewport) : nullptr;
    if (!helper)
        return {};
    return helper->extraState();
}

void OutputHead::enable()
{
    auto *native = output();
    if (!native)
        return;

    auto *wlrOutput = native->handle();
    WOutputStateGuard newState;
    const bool cachedEnabled = native->property("_Enabled").toBool();
    const bool outputEnabled = wlrOutput->enabled;
    if (!cachedEnabled || !outputEnabled) {
        if (!wlrOutput->current_mode) {
            auto *mode = wlr_output_preferred_mode(wlrOutput);
            if (mode) {
                wlr_output_state_set_mode(newState.get(), mode);
                wlr_output_state_set_scale(newState.get(),
                                           preferredScaleFactor({ mode->width, mode->height }));
            }
        } else {
            wlr_output_state_set_scale(newState.get(), preferredScaleFactor(native->size()));
        }
        wlr_output_state_set_enabled(newState.get(), true);
        if (!wlr_output_commit_state(wlrOutput, newState.get())) {
            qCCritical(lcTlCore, "commit failed on output %s", wlrOutput->name);
            return;
        }
        applyPendingGeometry();
        native->setProperty("_Enabled", true);
        qCInfo(lcTlOutput) << "Enabled output" << wlrOutput->name
                           << "cached:" << cachedEnabled
                           << "was enabled:" << outputEnabled;
    }
}

void OutputHead::updateOutputHardwareLayers()
{
    if (m_invalidated || !m_outputViewport)
        return;

    OutputHead *sourceHead = m_sourceHead;
    if (!sourceHead || !sourceHead->screenViewport())
        return;

    auto *viewportPrimary = sourceHead->screenViewport();
    auto copyOutput = outputItemProperties();
    const auto layers = viewportPrimary->hardwareLayers();
    for (auto *layer : layers) {
        if (m_hardwareLayersOfSourceOutput.removeOne(layer))
            continue;
        WaylandServer::instance()->window()->attach(layer,
                                                    copyOutput.first,
                                                    viewportPrimary,
                                                    copyOutput.second);
    }
    for (auto *oldLayer : std::as_const(m_hardwareLayersOfSourceOutput))
        WaylandServer::instance()->window()->detach(oldLayer, copyOutput.first);
    m_hardwareLayersOfSourceOutput = layers;
}

void OutputHead::invalidate()
{
    if (m_invalidated)
        return;
    m_invalidated = true;

    if (isMirror() && m_outputViewport
        && !m_hardwareLayersOfSourceOutput.isEmpty()) {
        if (auto *window = m_outputViewport->outputRenderWindow()) {
            for (auto *layer : std::as_const(m_hardwareLayersOfSourceOutput))
                window->detach(layer, m_outputViewport);
        }
        m_hardwareLayersOfSourceOutput.clear();
    }

    if (m_outputViewport)
        m_outputViewport->invalidate();
}
