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
#include "backlight.h"
#include "dconfig/outputconfigext.h"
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

double transformedAspectRatio(const QSize &baseSize, WOutput::Transform transform)
{
    if (baseSize.width() <= 0 || baseSize.height() <= 0)
        return 0.0;
    const bool rotated = int(transform) % 2 != 0;
    const int width = rotated ? baseSize.height() : baseSize.width();
    const int height = rotated ? baseSize.width() : baseSize.height();
    return double(width) / double(height);
}

wlr_output_mode *bestMirrorMode(wlr_output *mirror,
                                double targetAspectRatio,
                                WOutput::Transform mirrorTransform)
{
    if (!mirror || targetAspectRatio <= 0.0)
        return nullptr;

    wlr_output_mode *best = nullptr;
    double bestDifference = std::numeric_limits<double>::max();
    bool bestExact = false;
    bool bestPreferred = false;
    qint64 bestArea = 0;
    wlr_output_mode *mode = nullptr;
    wl_list_for_each(mode, &mirror->modes, link) {
        const double ratio = transformedAspectRatio({ mode->width, mode->height },
                                                    mirrorTransform);
        if (ratio <= 0.0)
            continue;
        const double difference = std::abs(ratio - targetAspectRatio) / targetAspectRatio;
        const bool exact = difference <= 0.015;
        const bool preferred = mode->preferred;
        const qint64 area = qint64(mode->width) * mode->height;
        const bool better = !best
            || (exact && !bestExact)
            || (exact == bestExact
                && (difference + 1e-6 < bestDifference
                    || (std::abs(difference - bestDifference) <= 1e-6
                        && ((preferred && !bestPreferred)
                            || (preferred == bestPreferred
                                && mirror->current_mode == mode
                                && mirror->current_mode != best)
                            || (preferred == bestPreferred
                                && (mirror->current_mode == mode) == (mirror->current_mode == best)
                                && area > bestArea)))));
        if (better) {
            best = mode;
            bestDifference = difference;
            bestExact = exact;
            bestPreferred = preferred;
            bestArea = area;
        }
    }
    return best;
}
} // namespace

OutputHead::OutputHead(WOutput *output, LogicalOutput *logicalOutput)
    : QObject(logicalOutput)
    , m_woutput(output)
    , m_logicalOutput(logicalOutput)
{
    m_config = DConfigManager::instance()->outputConfig(getOutputId(output->handle()));
    m_backlight.reset(Backlight::createForOutput(output));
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

void OutputHead::createSourceItem(QObject *treelandOutputObject)
{
    QQmlEngine *engine = WaylandServer::instance()->qmlEngine();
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

void OutputHead::createMirrorItem(OutputHead *proxy, QObject *treelandOutputObject)
{
    QQmlEngine *engine = WaylandServer::instance()->qmlEngine();
    if (!proxy || !engine)
        return;
    setSourceHead(proxy);
    m_mirrorDisplayExplicit = false;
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
    if (proxy->screenViewport()) {
        m_sourceViewportConnection = connect(proxy->screenViewport(),
                                             &WOutputViewport::hardwareLayersChanged,
                                             this,
                                             &OutputHead::updateOutputHardwareLayers);
    }
}

bool OutputHead::hasPresentation() const
{
    return m_item != nullptr;
}

void OutputHead::resetPresentation()
{
    setSharedSource(false);
    m_mirrorDisplayExplicit = false;
    if (m_sourceViewportConnection) {
        disconnect(m_sourceViewportConnection);
        m_sourceViewportConnection = {};
    }

    if (m_sourceHead && m_outputViewport
        && !m_hardwareLayersOfSourceOutput.isEmpty()) {
        if (auto *window = m_outputViewport->outputRenderWindow()) {
            for (auto *layer : std::as_const(m_hardwareLayersOfSourceOutput))
                window->detach(layer, m_outputViewport);
        }
    }
    m_hardwareLayersOfSourceOutput.clear();

    if (m_outputViewport)
        m_outputViewport->invalidate();

    m_outputViewport = nullptr;
    m_sourceHead = nullptr;

    if (m_item) {
        delete m_item;
        m_item = nullptr;
    }
}

void OutputHead::recreateSourcePresentation(QObject *treelandOutputObject)
{
    resetPresentation();
    createSourceItem(treelandOutputObject);
    Q_EMIT presentationChanged();
}

void OutputHead::recreateMirrorPresentation(OutputHead *sourceHead, QObject *treelandOutputObject)
{
    resetPresentation();
    if (sourceHead)
        createMirrorItem(sourceHead, treelandOutputObject);
    Q_EMIT presentationChanged();
}

void OutputHead::setLogicalOutput(LogicalOutput *logicalOutput)
{
    if (m_logicalOutput == logicalOutput)
        return;
    m_logicalOutput = logicalOutput;
    if (logicalOutput)
        setParent(logicalOutput);
}

void OutputHead::setSourceHead(OutputHead *sourceHead)
{
    m_sourceHead = sourceHead;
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

OutputHead *OutputHead::sourceHead() const
{
    return m_sourceHead;
}

QObject *OutputHead::logicalOutput() const
{
    return m_logicalOutput;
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

bool OutputHead::applyMirrorDisplayMode()
{
    if (!m_sourceHead || m_mirrorDisplayExplicit)
        return false;
    auto *native = output();
    auto *sourceNative = m_sourceHead->output();
    if (!native || !sourceNative)
        return false;

    auto *handle = native->handle();
    auto *sourceHandle = sourceNative->handle();
    if (!handle || !sourceHandle)
        return false;
    if (wl_list_empty(&handle->modes))
        return false;

    int sourceWidth = 0;
    int sourceHeight = 0;
    wlr_output_transformed_resolution(sourceHandle, &sourceWidth, &sourceHeight);
    const double sourceAspect = sourceHeight > 0
        ? double(sourceWidth) / double(sourceHeight)
        : 0.0;
    wlr_output_mode *mode = bestMirrorMode(handle,
                                           sourceAspect,
                                           static_cast<WOutput::Transform>(handle->transform));
    if (!mode)
        return false;

    const qreal scale = preferredScaleFactor({ mode->width, mode->height });
    if (handle->enabled && handle->current_mode == mode
        && qFuzzyCompare(double(handle->scale), double(scale))) {
        native->setProperty("_Enabled", true);
        return true;
    }

    WOutputStateGuard state;
    wlr_output_state_set_enabled(state.get(), true);
    wlr_output_state_set_mode(state.get(), mode);
    wlr_output_state_set_scale(state.get(), scale);
    wlr_output_state_set_transform(state.get(), handle->transform);
    wlr_output_state_set_adaptive_sync_enabled(
        state.get(),
        handle->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED);
    if (!wlr_output_commit_state(handle, state.get())) {
        qCCritical(lcTlCore, "commit failed on mirror output %s", handle->name);
        return false;
    }

    applyPendingGeometry();
    native->setProperty("_Enabled", true);
    qCInfo(lcTlOutput) << "Selected mirror mode" << QSize(mode->width, mode->height)
                       << "scale" << scale << "for" << handle->name
                       << "to match source ratio" << sourceAspect;
    return true;
}

void OutputHead::markMirrorDisplayExplicit()
{
    m_mirrorDisplayExplicit = true;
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

void OutputHead::applyOutputColorConfig()
{
    auto *outputConfig = config();
    if (!outputConfig)
        return;
    auto applyConfig = [this, outputConfig] {
        if (config() != outputConfig)
            return;
        auto *native = output();
        if (!native)
            return;
        const bool colorTemperatureSupported =
            wlr_output_get_gamma_size(native->handle()) > 0;
        setOutputColor(outputConfig->brightness(),
                       colorTemperatureSupported
                           ? static_cast<uint32_t>(outputConfig->colorTemperature())
                           : 0);
    };

    if (configurationReady(outputConfig)) {
        applyConfig();
        return;
    }

    connect(outputConfig,
            &OutputConfig::configInitializeSucceed,
            this,
            applyConfig,
            Qt::SingleShotConnection);
    connect(outputConfig,
            &OutputConfig::configInitializeFailed,
            this,
            applyConfig,
            Qt::SingleShotConnection);
}

namespace {
inline void kelvinToRGBLocal(double kelvin, double &r, double &g, double &b)
{
    kelvin = std::clamp(kelvin, 1000.0, 20000.0) / 100.0;
    if (kelvin <= 66.0)
        r = 1.0;
    else
        r = std::clamp(329.698727446 * std::pow(kelvin - 60.0, -0.1332047592) / 255.0, 0.0, 1.0);
    if (kelvin <= 66.0)
        g = std::clamp((99.4708025861 * std::log(kelvin) - 161.1195681661) / 255.0, 0.0, 1.0);
    else
        g = std::clamp(288.1221695283 * std::pow(kelvin - 60.0, -0.0755148492) / 255.0, 0.0, 1.0);
    if (kelvin >= 66.0)
        b = 1.0;
    else if (kelvin <= 19.0)
        b = 0.0;
    else
        b = std::clamp((138.5177312231 * std::log(kelvin - 10.0) - 305.0447927307) / 255.0, 0.0, 1.0);
}

inline void generateGammaLUTLocal(uint32_t colorTemperature,
                                  qreal brightness,
                                  size_t gammaSize,
                                  QVector<uint16_t> &r,
                                  QVector<uint16_t> &g,
                                  QVector<uint16_t> &b)
{
    if (gammaSize == 0)
        return;
    double cr, cg, cb;
    kelvinToRGBLocal(static_cast<double>(colorTemperature), cr, cg, cb);
    for (size_t i = 0; i < gammaSize; ++i) {
        const double normalized = static_cast<double>(i) / static_cast<double>(gammaSize - 1);
        r[i] = static_cast<uint16_t>(std::round(std::clamp(normalized * cr * brightness, 0.0, 1.0) * 65535.0));
        g[i] = static_cast<uint16_t>(std::round(std::clamp(normalized * cg * brightness, 0.0, 1.0) * 65535.0));
        b[i] = static_cast<uint16_t>(std::round(std::clamp(normalized * cb * brightness, 0.0, 1.0) * 65535.0));
    }
}
} // namespace

void OutputHead::setOutputColor(qreal brightness,
                                uint32_t colorTemperature,
                                std::function<void(CommitColorResult)> resultCallback)
{
    auto *targetConfig = config();
    auto *native = output();
    if (!native) {
        if (resultCallback)
            resultCallback(CommitColorResult::Failed);
        return;
    }
    const auto outputName = native->name();
    const bool brightnessRequested = brightness >= 0;
    const bool colorTemperatureRequested = colorTemperature != 0;

    if (!brightnessRequested)
        brightness = targetConfig ? targetConfig->brightness() : 1.0;
    if (!colorTemperatureRequested)
        colorTemperature = targetConfig ? targetConfig->colorTemperature() : 0;

    brightness = qBound(0.0, brightness, 1.0);
    colorTemperature = std::clamp(colorTemperature, 1000u, 20000u);

    const size_t gammaSize = wlr_output_get_gamma_size(native->handle());
    if (gammaSize == 0 && colorTemperatureRequested) {
        if (resultCallback)
            resultCallback(CommitColorResult::Unsupported);
        qCWarning(lcTlOutput) << " OutputHead " << outputName
                              << " does not support gamma LUT! Brightness and color temperature adjustments through gamma will have no effect.";
        return;
    }

    const bool brightnessUnchanged =
        !brightnessRequested
        || (m_appliedBrightness >= 0 && qFuzzyCompare(brightness, m_appliedBrightness));
    const bool colorTemperatureUnchanged =
        !colorTemperatureRequested
        || (m_appliedColorTemperature != 0
            && colorTemperature == m_appliedColorTemperature);
    if (brightnessUnchanged && colorTemperatureUnchanged) {
        if (resultCallback)
            resultCallback(CommitColorResult::Success);
        return;
    }

    qreal brightnessCorrection = 1.0;
    bool backlightApplied = false;
    if (m_backlight) {
        const qreal backlightBrightness = m_backlight->setBrightness(brightness);
        backlightApplied = qFuzzyCompare(backlightBrightness, brightness);
        if (backlightBrightness != 0)
            brightnessCorrection = qBound(0.0, brightness / backlightBrightness, 1.0);
    } else {
        brightnessCorrection = brightness;
    }

    if (gammaSize == 0) {
        if (backlightApplied) {
            if (targetConfig)
                targetConfig->setBrightness(brightness);
            m_appliedBrightness = brightness;
        }
        if (resultCallback)
            resultCallback(backlightApplied ? CommitColorResult::Success
                                            : CommitColorResult::Failed);
        qCWarning(lcTlOutput) << " OutputHead " << outputName
                              << " does not support gamma LUT! Brightness and color temperature adjustments through gamma will have no effect.";
        return;
    }

    QVector<uint16_t> r(gammaSize);
    QVector<uint16_t> g(gammaSize);
    QVector<uint16_t> b(gammaSize);
    generateGammaLUTLocal(colorTemperature, brightnessCorrection, gammaSize, r, g, b);

    WOutputHelper::ExtraState newState = extraState();
    if (!newState)
        newState = WOutputHelper::ExtraState();
    auto *viewport = screenViewport();
    if (!viewport) {
        if (resultCallback)
            resultCallback(CommitColorResult::Failed);
        return;
    }
    auto *renderWindow = viewport->outputRenderWindow();
    auto *tr = wlr_color_transform_init_lut_3x1d(gammaSize, r.constData(), g.constData(), b.constData());
    if (!tr) {
        qCWarning(lcTlOutput) << "Failed to create color transform for lut_3x1d on output" << outputName;
        if (resultCallback)
            resultCallback(CommitColorResult::Failed);
        return;
    }
    wlr_output_state_set_color_transform(newState.get(), tr);
    wlr_color_transform_unref(tr);

    auto *outputHelper = renderWindow ? renderWindow->getOutputHelper(viewport) : nullptr;
    if (!outputHelper) {
        if (resultCallback)
            resultCallback(CommitColorResult::Failed);
        return;
    }
    outputHelper->setExtraState(newState);

    outputHelper->scheduleCommitJob([this,
                                     targetConfig,
                                     outputName,
                                     brightness,
                                     colorTemperature,
                                     newState,
                                     resultCallback](bool success,
                                                     WOutputHelper::ExtraState state) {
        if (state == newState) {
            if (config() != targetConfig) {
                if (resultCallback)
                    resultCallback(CommitColorResult::Failed);
                applyOutputColorConfig();
                return;
            }
            if (resultCallback)
                resultCallback(success ? CommitColorResult::Success : CommitColorResult::Failed);
            if (!success) {
                qCWarning(lcTlOutput) << "Failed to apply brightness and color temperature settings to output"
                                      << outputName;
            } else {
                if (targetConfig) {
                    targetConfig->setBrightness(brightness);
                    targetConfig->setColorTemperature(colorTemperature);
                }
                m_appliedBrightness = brightness;
                m_appliedColorTemperature = colorTemperature;
            }
        } else {
            if (resultCallback)
                resultCallback(CommitColorResult::Failed);
            qCWarning(lcTlOutput) << "Commit callback received unexpected state pointer!"
                                  << "Expected:" << newState.get()
                                  << "Got:" << state.get();
        }
    }, WOutputHelper::AfterCommitStage);
    renderWindow->update(viewport);
}

void OutputHead::setSharedSource(bool shared)
{
    if (m_sharingSource == shared)
        return;
    WOutput *native = m_woutput;
    auto *handle = native ? native->handle() : nullptr;
    if (!handle)
        return;

    wlr_output_lock_attach_render(handle, shared);
    wlr_output_lock_software_cursors(handle, shared);
    m_sharingSource = shared;
}

void OutputHead::invalidate()
{
    if (m_invalidated)
        return;
    setSharedSource(false);
    m_invalidated = true;

    if (m_sourceViewportConnection) {
        disconnect(m_sourceViewportConnection);
        m_sourceViewportConnection = {};
    }

    if (m_sourceHead && m_outputViewport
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
