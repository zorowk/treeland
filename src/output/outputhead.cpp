// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "outputhead.h"
#include "mirrortransform.h"

#include <wscopedvalue.h>
#include <wlr_all.h>

#include "common/treelandlogging.h"
#include "output/logicaloutput.h"
#include "core/rootsurfacecontainer.h"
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
#include <algorithm>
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

OutputHead::OutputHead(WOutput *output, QObject *parent)
    : QObject(parent)
    , m_woutput(output)
    , m_active(output->isEnabled())
{
    connect(output, &WOutput::transformedSizeChanged, this, &OutputHead::contentGeometryChanged);
    m_config = DConfigManager::instance()->outputConfig(getOutputId(output->handle()));
    // A head created directly as a mirror bypasses restoreOutputConfig().
    if (configurationReady(m_config) && !m_config->transformIsDefaultValue()) {
        const auto transform = m_config->transform();
        if (transform >= WL_OUTPUT_TRANSFORM_NORMAL && transform <= WL_OUTPUT_TRANSFORM_270)
            m_initialMirrorTransform = static_cast<WOutput::Transform>(transform);
    }
    m_backlight.reset(Backlight::createForOutput(output));
    connect(output, &WOutput::modeChanged, this, [this] {
        if (m_item)
            applyPendingGeometry(false);
    });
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

void OutputHead::createSourceItem()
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
        { "treelandOutput", QVariant::fromValue<QObject *>(logicalOutput()) },
        { "outputHead", QVariant::fromValue<QObject *>(this) },
    });
    delegate.completeCreate();

    WOutputItem *outputItem = qobject_cast<WOutputItem *>(obj);
    Q_ASSERT(outputItem);
    auto *contentItem = WaylandServer::instance()->window()->contentItem();
    outputItem->setParentItem(contentItem);
    // A source swap recreates the wallpaper item without recreating the desktop.
    outputItem->stackBefore(WaylandServer::instance()->rootSurfaceContainer());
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

void OutputHead::createMirrorItem(OutputHead *proxy)
{
    QQmlEngine *engine = WaylandServer::instance()->qmlEngine();
    if (!proxy || !engine)
        return;
    m_presentationSource = proxy;
    m_sourceGeometryConnection = connect(proxy->output(), &WOutput::transformedSizeChanged,
                                         this, &OutputHead::contentGeometryChanged);
    QQmlComponent delegate(engine, "Treeland", "MirrorOutput");
    QObject *obj = delegate.createWithInitialProperties(
        {
            { "targetOutputItem", QVariant::fromValue(proxy->outputItem()) },
            { "treelandOutput", QVariant::fromValue<QObject *>(logicalOutput()) },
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
    disconnect(m_sourceGeometryConnection);
    if (m_sourceViewportConnection) {
        disconnect(m_sourceViewportConnection);
        m_sourceViewportConnection = {};
    }

    if (m_presentationSource && m_outputViewport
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
    m_presentationSource = nullptr;

    if (m_item) {
        delete m_item;
        m_item = nullptr;
    }
}

void OutputHead::recreateSourcePresentation()
{
    m_initialMirrorTransform.reset();
    resetPresentation();
    createSourceItem();
    Q_EMIT contentGeometryChanged();
    Q_EMIT presentationChanged();
}

void OutputHead::recreateMirrorPresentation(OutputHead *sourceHead)
{
    resetPresentation();
    if (sourceHead)
        createMirrorItem(sourceHead);
    Q_EMIT contentGeometryChanged();
    Q_EMIT presentationChanged();
}

void OutputHead::setLogicalOutput(LogicalOutput *logicalOutput)
{
    if (m_logicalOutput == logicalOutput)
        return;
    m_logicalOutput = logicalOutput;
    Q_EMIT logicalOutputChanged();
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
    return m_logicalOutput && m_logicalOutput->sourceHead() == this;
}

bool OutputHead::isMirror() const
{
    return mirrorSource() != nullptr;
}

OutputHead *OutputHead::mirrorSource() const
{
    auto *source = m_logicalOutput ? m_logicalOutput->sourceHead() : nullptr;
    return source == this ? nullptr : source;
}

LogicalOutput *OutputHead::logicalOutput() const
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

QSize OutputHead::frameSize() const
{
    const auto *source = mirrorSource();
    auto *frame = source ? source->output() : output();
    return frame ? frame->size() : QSize(0, 0);
}

QRectF OutputHead::contentRect() const
{
    auto *panel = output();
    const auto *source = mirrorSource();
    auto *frame = source ? source->output() : panel;
    if (!frame || !panel)
        return {};
    return mirrorContentRect(frame->transformedSize(), panel->transformedSize());
}

QSizeF OutputHead::logicalSize(QSize modePixels, WOutput::Transform transform, qreal scale)
{
    if (modePixels.isEmpty() || !std::isfinite(scale) || scale <= 0)
        return {};
    return QSizeF(displayedPixels(modePixels, int(transform))) / scale;
}

void OutputHead::applyGeometry(const QSize &modePixels, WOutput::Transform transform, qreal scale)
{
    // The renderer may need a pending mode before the backend accepts it.
    // Only a committed WOutput can supply the desktop geometry.
    const QSizeF size = logicalSize(modePixels, transform, scale);
    if (size.isEmpty())
        return;
    if (m_item)
        m_item->setSize(size);
    if (m_outputViewport)
        m_outputViewport->setSize(QSizeF(modePixels) / scale);
}

bool OutputHead::setTransform(WOutput::Transform transform)
{
    if (transform < WOutput::Normal || transform > WOutput::R270)
        return false;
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

bool OutputHead::setExtraState(WOutputHelper::ExtraState state, std::function<void()> onCommitted)
{
    auto *window = m_outputViewport ? m_outputViewport->outputRenderWindow() : nullptr;
    auto *helper = window ? window->getOutputHelper(m_outputViewport) : nullptr;
    if (!helper || !helper->setExtraState(state))
        return false;
    helper->scheduleCommitJob(
        [head = QPointer<OutputHead>(this), state, onCommitted = std::move(onCommitted)](
            bool success, WOutputHelper::ExtraState applied, const wlr_output_state *) {
            if (!head || applied != state)
                return;
            if (!success)
                head->applyPendingGeometry();
            else if (onCommitted)
                onCommitted();
        },
        WOutputHelper::AfterCommitStage);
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

bool OutputHead::disable()
{
    if (!output())
        return false;
    if (output()->isEnabled() && !setPower(false))
        return false;
    setActive(false);
    return true;
}

bool OutputHead::setPower(bool on)
{
    if (!active() || output()->isEnabled() == on)
        return false;

    WOutputStateGuard state;
    wlr_output_state_set_enabled(state.get(), on);
    auto *native = output()->handle();
    if (!wlr_output_commit_state(native, state.get())) {
        qCWarning(lcTlOutput) << "Failed to turn output" << native->name << (on ? "on" : "off");
        return false;
    }
    return true;
}

void OutputHead::setActive(bool active)
{
    if (active && output())
        output()->setProperty("_Enabled", true);
    if (m_active == active)
        return;
    m_active = active;
    Q_EMIT activeChanged();
}

bool OutputHead::commitConfiguration(wlr_output_state *state, bool active)
{
    auto *native = output();
    if (!native || !wlr_output_commit_state(native->handle(), state))
        return false;

    setActive(active);
    applyPendingGeometry();
    return true;
}

void OutputHead::enable()
{
    auto *native = output();
    if (!native || (m_active && !native->isEnabled()))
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
        if (!commitConfiguration(newState.get(), true)) {
            qCCritical(lcTlCore, "commit failed on output %s", wlrOutput->name);
            return;
        }
        qCInfo(lcTlOutput) << "Enabled output" << wlrOutput->name
                           << "cached:" << cachedEnabled
                           << "was enabled:" << outputEnabled;
    }
}

namespace {
QList<wlr_output_mode *> rankedMirrorModes(wlr_output *panel, QSize source, int refresh,
                                           WOutput::Transform transform)
{
    QList<wlr_output_mode *> modes;
    wlr_output_mode *mode = nullptr;
    wl_list_for_each(mode, &panel->modes, link) {
        if (mode->width > 0 && mode->height > 0)
            modes.append(mode);
    }
    const auto rank = [panel, source, refresh, transform](const wlr_output_mode *candidate) {
        const QSize size(candidate->width, candidate->height);
        return mirrorModeRank(source, displayedPixels(size, transform), refresh,
                              candidate->refresh, candidate == panel->current_mode,
                              candidate->preferred);
    };
    std::ranges::stable_sort(modes, std::greater<>(), rank);
    // A null candidate means the existing custom timing, never an arbitrary
    // resolution synthesized from the source.
    if (wl_list_empty(&panel->modes) && panel->width > 0 && panel->height > 0)
        modes.append(nullptr);
    return modes;
}
} // namespace

OutputHead::DisplayMode OutputHead::currentDisplayMode() const
{
    auto *panel = output()->handle();
    return { output()->size(), panel->refresh, panel->scale, panel->current_mode != nullptr };
}

OutputHead::ModeResult OutputHead::tryDisplayMode(wlr_output_mode *mode, DisplayMode target,
                                                  WOutput::Transform transform)
{
    auto *panel = output()->handle();
    if (target.size.isEmpty() || !std::isfinite(target.scale) || target.scale <= 0)
        return ModeResult::Failed;

    const bool current = panel->enabled && panel->current_mode == mode
        && output()->size() == target.size && panel->refresh == target.refresh
        && qFuzzyCompare(panel->scale, target.scale) && output()->orientation() == transform;
    if (current && mode)
        return ModeResult::Unchanged;

    WOutputStateGuard state;
    wlr_output_state_set_enabled(state.get(), true);
    if (mode)
        wlr_output_state_set_mode(state.get(), mode);
    else
        wlr_output_state_set_custom_mode(state.get(), target.size.width(), target.size.height(),
                                         target.refresh);
    wlr_output_state_set_scale(state.get(), target.scale);
    if (output()->orientation() != transform)
        wlr_output_state_set_transform(state.get(), static_cast<wl_output_transform>(transform));
    if (!wlr_output_test_state(panel, state.get()))
        return ModeResult::Failed;
    if (current)
        return ModeResult::Unchanged;
    return commitConfiguration(state.get(), true) ? ModeResult::Changed : ModeResult::Failed;
}

void OutputHead::saveIndependentMode()
{
    // A connector that starts in copy mode has never had its saved
    // independent state applied. It may not even have a current timing.
    auto *panel = output()->handle();
    auto independent = currentDisplayMode();
    if (independent.size.isEmpty()) {
        if (auto *preferred = wlr_output_preferred_mode(panel)) {
            independent.size = QSize(preferred->width, preferred->height);
            independent.refresh = preferred->refresh;
            independent.fixed = true;
            independent.scale = preferredScaleFactor(independent.size);
        }
    }
    if (configurationReady(m_config)) {
        if (!m_config->widthIsDefaultValue() && !m_config->heightIsDefaultValue()
            && m_config->width() > 0 && m_config->height() > 0) {
            independent.size = QSize(int(m_config->width()), int(m_config->height()));
            independent.refresh = int(m_config->refresh());
            independent.fixed = !wl_list_empty(&panel->modes);
        }
        if (!m_config->scaleIsDefaultValue() && m_config->scale() > 0)
            independent.scale = m_config->scale();
    }
    if (!independent.size.isEmpty())
        m_independentMode = independent;
}

OutputHead::ModeResult OutputHead::applyMirrorDisplayMode()
{
    auto *source = mirrorSource();
    if (!source || !source->output() || !output() || m_mirrorDisplayExplicit
        || (m_active && !output()->isEnabled()))
        return ModeResult::Skipped;

    auto *panel = output()->handle();
    const auto pixels = source->output()->transformedSize();
    const int refresh = source->output()->handle()->refresh;
    if (pixels.isEmpty())
        return ModeResult::Skipped;

    const auto previous = currentDisplayMode();
    const auto transform = m_initialMirrorTransform.value_or(output()->orientation());
    ModeInputs inputs { source, pixels, refresh, previous, int(transform), panel->enabled, {} };
    wlr_output_mode *candidate = nullptr;
    wl_list_for_each(candidate, &panel->modes, link) {
        inputs.timings.append(Timing { QSize(candidate->width, candidate->height),
                                       candidate->refresh, candidate->preferred });
    }
    if (m_lastSelection == inputs)
        return m_selectionFailed ? ModeResult::Failed : ModeResult::Unchanged;

    const auto modes = rankedMirrorModes(panel, pixels, refresh, transform);
    if (!m_independentMode && !modes.isEmpty())
        saveIndependentMode();
    ModeResult result = ModeResult::Failed;
    for (auto *mode : modes) {
        const auto size = mode ? QSize(mode->width, mode->height) : previous.size;
        const float scale = preferredScaleFactor(size);
        result = tryDisplayMode(mode, { size, mode ? mode->refresh : previous.refresh,
                                        scale, mode != nullptr }, transform);
        if (result != ModeResult::Failed)
            break;
    }
    inputs.panel = currentDisplayMode();
    inputs.enabled = panel->enabled;
    m_lastSelection = std::move(inputs);
    m_selectionFailed = result == ModeResult::Failed;
    if (m_selectionFailed)
        Q_EMIT displayModeFailed(this);
    else {
        m_initialMirrorTransform.reset();
        setActive(true);
    }
    return result;
}

void OutputHead::rememberMirrorPreference(bool modeChanged, bool scaleChanged)
{
    // A disabled mirror temporarily owns an independent desktop. Its saved
    // mode is still pending until it can be restored on an enabled head.
    if ((!isMirror() && !m_independentMode) || (!modeChanged && !scaleChanged))
        return;
    m_mirrorDisplayExplicit = true;
    if (!m_independentMode)
        return;
    const auto current = currentDisplayMode();
    if (modeChanged) {
        m_independentMode->size = current.size;
        m_independentMode->refresh = current.refresh;
        m_independentMode->fixed = current.fixed;
    }
    if (scaleChanged)
        m_independentMode->scale = current.scale;
}

OutputHead::ModeResult OutputHead::restoreIndependentMode()
{
    m_lastSelection.reset();
    m_mirrorDisplayExplicit = false;
    if (!m_independentMode || !output() || !output()->isEnabled())
        return ModeResult::Skipped;

    auto target = *m_independentMode;
    m_independentMode.reset();
    // Resolve against the live list. Mode pointers may have expired since
    // the connector joined the group.
    wlr_output_mode *mode = nullptr;
    if (target.fixed) {
        auto *panel = output()->handle();
        wlr_output_mode *candidate = nullptr;
        wl_list_for_each(candidate, &panel->modes, link) {
            if (QSize(candidate->width, candidate->height) != target.size)
                continue;
            if (!mode || qAbs(candidate->refresh - target.refresh)
                             < qAbs(mode->refresh - target.refresh))
                mode = candidate;
        }
        if (!mode) {
            Q_EMIT displayModeFailed(this);
            return ModeResult::Failed;
        }
        target.refresh = mode->refresh;
    }
    const auto result = tryDisplayMode(mode, target, output()->orientation());
    if (result == ModeResult::Failed)
        Q_EMIT displayModeFailed(this);
    return result;
}

void OutputHead::updateOutputHardwareLayers()
{
    if (m_invalidated || !m_outputViewport)
        return;

    OutputHead *sourceHead = m_presentationSource;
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
        backlightApplied = qAbs(backlightBrightness - brightness) <= m_backlight->stepSize();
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
        if (!backlightApplied)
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
                                                     WOutputHelper::ExtraState state, const wlr_output_state *) {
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
    renderWindow->scheduleFrame(viewport);
}

void OutputHead::invalidate()
{
    if (m_invalidated)
        return;
    m_invalidated = true;

    disconnect(m_sourceGeometryConnection);
    if (m_sourceViewportConnection) {
        disconnect(m_sourceViewportConnection);
        m_sourceViewportConnection = {};
    }

    if (m_presentationSource && m_outputViewport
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
