// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include <wscopedvalue.h>
#include "session/sessionmanager.h"
#include "outputmanager.h"

#include "common/treelandlogging.h"
#include "dconfig/dconfigmanager.h"
#include "dconfig/outputconfigext.h"
#include "core/rootsurfacecontainer.h"
#include "core/waylandserver.h"
#include "utils/graphicsplatform.h"
#include "modules/output-group/outputgroupmanagerinterfacev1.h"
#include "output/logicaloutput.h"
#include "output/mirrortransform.h"
#include "output/outputhead.h"
#include "outputconfig.hpp"
#include "placement/placement.h"
#include "placementtracker.h"
#include "session/session.h"
#include "session/sessionoutputmanager.h"
#include "surface/surfacewrapper.h"
#include "treelandconfig.hpp"
#include "wallpaper/wallpapermanager.h"
#include "workspace/workspace.h"
#include <QCursor>
#include <QPointer>
#include <QScopeGuard>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include <libinput.h>
#include <WBackend>
#include <wcursor.h>
#include <winputdevice.h>
#include <wseat.h>
#ifndef DISABLE_XWAYLAND
#include <WXWayland>
#endif
#include <wlr_all.h>
#include <woutputhelper.h>
#include <woutputlayout.h>
#include <woutputitem.h>
#include <woutputrenderwindow.h>
#include <woutputviewport.h>
#include <wxdgoutput.h>

#include <rhi/qrhi.h>

namespace {
bool hasSavedOutputState(OutputConfig *config)
{
    return config && (!config->widthIsDefaultValue()
                      || !config->heightIsDefaultValue()
                      || !config->refreshIsDefaultValue()
                      || !config->scaleIsDefaultValue()
                      || !config->transformIsDefaultValue()
                      || !config->adaptiveSyncEnabledIsDefaultValue());
}

QString inputOutputName(WAYLIB_SERVER_NAMESPACE::WInputDevice *device)
{
    auto *handle = device->handle();
    if (wlr_input_device_is_libinput(handle)) {
        if (auto *native = wlr_libinput_get_device_handle(handle)) {
            if (const char *name = libinput_device_get_output_name(native))
                return QString::fromUtf8(name);
        }
    }
    const char *name = handle->type == WLR_INPUT_DEVICE_TOUCH
        ? wlr_touch_from_input_device(handle)->output_name
        : wlr_pointer_from_input_device(handle)->output_name;
    return QString::fromUtf8(name);
}

bool outputMatchesId(LogicalOutput *output, const QString &outputId)
{
    return output && output->isActive() && output->getOutputId() == outputId;
}

bool currentPrimaryMatchesId(RootSurfaceContainer *rootContainer, const QString &outputId)
{
    return rootContainer && outputMatchesId(rootContainer->primaryOutput(), outputId);
}

wlr_output_mode *closestOutputMode(WAYLIB_SERVER_NAMESPACE::WOutput *output,
                                   int width,
                                   int height,
                                   int refresh)
{
    if (!output || !output->handle()) {
        return nullptr;
    }

    wlr_output_mode *mode = nullptr;
    wlr_output_mode *closestMode = nullptr;
    qint64 closestResolutionDistance = std::numeric_limits<qint64>::max();
    qint64 closestRefreshDistance = std::numeric_limits<qint64>::max();
    wl_list_for_each(mode, &output->handle()->modes, link) {
        const qint64 resolutionDistance = std::abs(static_cast<qint64>(mode->width) - width)
            + std::abs(static_cast<qint64>(mode->height) - height);
        const qint64 refreshDistance = std::abs(static_cast<qint64>(mode->refresh) - refresh);
        if (resolutionDistance < closestResolutionDistance
            || (resolutionDistance == closestResolutionDistance
                && refreshDistance < closestRefreshDistance)) {
            closestMode = mode;
            closestResolutionDistance = resolutionDistance;
            closestRefreshDistance = refreshDistance;
        }
        if (resolutionDistance == 0 && refreshDistance == 0) {
            break;
        }
    }
    return closestMode;
}

void populateOutputState(wlr_output_state *state, const WAYLIB_SERVER_NAMESPACE::WOutputState &request)
{
    wlr_output_state_set_enabled(state, request.enabled);
    if (!request.enabled)
        return;

    if (request.mode)
        wlr_output_state_set_mode(state, request.mode);
    else if (!request.customModeSize.isEmpty())
        wlr_output_state_set_custom_mode(state,
                                         request.customModeSize.width(),
                                         request.customModeSize.height(),
                                         request.customModeRefresh);
    wlr_output_state_set_transform(state, static_cast<wl_output_transform>(request.transform));
    wlr_output_state_set_scale(state, request.scale);
    wlr_output_state_set_adaptive_sync_enabled(state, request.adaptiveSyncEnabled);
}

WOutputState savedOutputState(wlr_output *native)
{
    // Keep the display parameters even when DPMS has powered down the head.
    // A disabled wlroots commit can only carry the power change.
    return {
        .output = WOutput::fromHandle(native),
        .enabled = native->enabled,
        .mode = native->current_mode,
        .x = 0,
        .y = 0,
        .customModeSize = QSize(native->width, native->height),
        .customModeRefresh = native->refresh,
        .transform = static_cast<WOutput::Transform>(native->transform),
        .scale = native->scale,
        .adaptiveSyncEnabled = native->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED,
    };
}

bool restoreOutputState(OutputHead *head, WOutputState previous, bool wasActive, bool appliedEnabled)
{
    // Restore timing and scale on an enabled connector. Respect DPMS both
    // before the apply and after this head committed while others were pending.
    const bool restorePowerOff = wasActive && appliedEnabled
        && (!previous.enabled || !head->output()->isEnabled());
    if (restorePowerOff)
        previous.enabled = true;
    WOutputStateGuard state;
    populateOutputState(state.get(), previous);
    if (!head->commitConfiguration(state.get(), wasActive))
        return false;
    return !restorePowerOff || head->setPower(false);
}

bool applySavedOutputState(LogicalOutput *output,
                           int width,
                           int height,
                           int refresh,
                           qlonglong transform,
                           double scale,
                           bool adaptiveSync,
                           bool commitImmediately,
                           std::function<void()> onCommitted = {})
{
    if (!output || !output->output() || width <= 0 || height <= 0 || refresh <= 0
        || scale <= 0.0)
        return false;

    auto *native = output->output();
    qCInfo(lcTlOutput) << (commitImmediately ? "Enabling output with saved config"
                                             : "Restoring output")
                       << native->name()
                       << "mode" << QSize(width, height) << "@" << refresh
                       << "scale" << scale << "transform" << transform;

    WOutputHelper::ExtraState extra;
    populateOutputState(extra.get(), WOutputState {
        .output = native,
        .enabled = true,
        .mode = closestOutputMode(native, width, height, refresh),
        .x = 0,
        .y = 0,
        .customModeSize = QSize(width, height),
        .customModeRefresh = refresh,
        .transform = static_cast<WOutput::Transform>(transform),
        .scale = static_cast<float>(scale),
        .adaptiveSyncEnabled = adaptiveSync,
    });
    if (commitImmediately) {
        if (!output->sourceHead()->commitConfiguration(extra.get(), true))
            return false;
        if (onCommitted)
            onCommitted();
        return true;
    }

    if (!output->sourceHead()->setExtraState(extra, std::move(onCommitted)))
        return false;

    output->applyPendingGeometry();
    return true;
}

} // namespace

OutputManager::OutputManager(RootSurfaceContainer *rootContainer,
                             TreelandConfig *config,
                             WOutputRenderWindow *renderWindow,
                             QObject *parent)
    : QObject(parent)
    , m_rootContainer(rootContainer)
    , m_config(config)
    , m_renderWindow(renderWindow)
{
    Q_ASSERT(m_rootContainer);
    Q_ASSERT(m_config);
    Q_ASSERT(m_renderWindow);
    connect(m_config, &TreelandConfig::configInitializeSucceed,
            this, &OutputManager::finishInitialOutputScanIfReady);
    connect(m_config, &TreelandConfig::configInitializeFailed,
            this, &OutputManager::finishInitialOutputScanIfReady);
    connect(m_rootContainer, &RootSurfaceContainer::outputLayoutChanged,
            this, &OutputManager::scheduleGeometryUpdate);
    connect(m_rootContainer, &RootSurfaceContainer::primaryOutputChanged,
            this, &OutputManager::configurationChanged);
    connect(this, &OutputManager::modeChanged, this, &OutputManager::configurationChanged);

    connect(this, &OutputManager::configurationChanged, this, &OutputManager::refreshInputMappings);
    connect(this, &OutputManager::outputsChanged, this, &OutputManager::refreshInputMappings);

    m_placementTracker = std::make_unique<PlacementTracker>(m_rootContainer, this, this);
}

OutputManager::PlacementInhibitor::PlacementInhibitor(OutputManager *owner)
{
    if (owner && owner->m_initialOutputScanFinished && owner->m_placementTracker) {
        m_owner = owner;
        m_owner->m_placementTracker->inhibit();
    }
}

OutputManager::PlacementInhibitor::PlacementInhibitor(PlacementInhibitor &&other) noexcept
    : m_owner(std::exchange(other.m_owner, nullptr))
{
}

OutputManager::PlacementInhibitor &OutputManager::PlacementInhibitor::operator=(
    PlacementInhibitor &&other) noexcept
{
    if (this != &other) {
        release();
        m_owner = std::exchange(other.m_owner, nullptr);
    }
    return *this;
}

OutputManager::PlacementInhibitor::~PlacementInhibitor()
{
    release();
}

void OutputManager::PlacementInhibitor::release()
{
    auto *owner = m_owner.data();
    m_owner.clear();
    if (!owner || !owner->m_placementTracker)
        return;

    owner->m_placementTracker->uninhibit();
    if (!owner->m_placementTracker->isInhibited()) {
        owner->m_placementTracker->restore(owner->outputLayoutId());
    }
}

OutputManager::~OutputManager()
{
    // Clear m_placementTracker before member destruction tears down
    // m_pendingOutputConfig so an in-flight PlacementInhibitor does not run
    // restore() during shutdown.
    m_placementTracker.reset();
    // Detach presentations while all physical heads are still alive.
    while (!m_outputs.isEmpty())
        delete m_outputs.takeLast();
}

void OutputManager::setPrimaryHead(OutputHead *head)
{
    if (!head || !head->active() || !head->logicalOutput())
        return;

    m_config->setPrimaryOutputId(head->getOutputId());
    setPrimaryOutput(head->logicalOutput());
    m_primaryHead = head;
}

void OutputManager::setPrimaryOutput(LogicalOutput *output, bool updateDconfig)
{
    if (updateDconfig && output)
        m_config->setPrimaryOutputId(output->getOutputId());

    if (output && !output->sourceHead())
        output = nullptr;

    if (!m_applyingOutputGroups)
        m_primaryHead = output ? output->sourceHead() : nullptr;
    m_rootContainer->setPrimaryOutput(output);
}

void OutputManager::bindInputDevice(WInputDevice *device, WOutput *suggestedOutput)
{
    if (!device || (device->type() != WInputDevice::Type::Pointer
                    && device->type() != WInputDevice::Type::Touch))
        return;

    if (!m_inputMappings.contains(device)) {
        connect(device, &QObject::destroyed, this, [this, device] {
            m_inputMappings.remove(device);
        });
    }
    m_inputMappings.insert(device, suggestedOutput);
    if (auto *seat = device->seat()) {
        connect(seat, &WSeat::cursorChanged, this, &OutputManager::refreshInputMappings,
                Qt::UniqueConnection);
    }
    applyInputMapping(device, suggestedOutput);
}

void OutputManager::refreshInputMappings()
{
    for (auto it = m_inputMappings.cbegin(); it != m_inputMappings.cend(); ++it)
        applyInputMapping(it.key(), it.value());
}

void OutputManager::applyInputMapping(WInputDevice *device, WOutput *suggestedOutput) const
{
    auto *seat = device->seat();
    auto *cursor = seat ? seat->cursor() : nullptr;
    if (!cursor) {
        device->setAbsoluteTransform({});
        return;
    }

    // A virtual pointer follows its suggested object only. Hardware names
    // can resolve again when the same connector is plugged back in.
    auto *head = outputHeadFor(suggestedOutput);
    if (!device->isVirtual()) {
        const auto name = inputOutputName(device);
        if (!name.isEmpty()) {
            for (auto *candidate : m_heads) {
                if (candidate->output() && candidate->output()->name() == name) {
                    head = candidate;
                    break;
                }
            }
        }
    }

    auto *desktop = head ? head->logicalOutput() : nullptr;
    auto *source = desktop ? desktop->output() : nullptr;
    QTransform transform;
    if (source && head->output() != source) {
        transform = mirrorInputTransform(head->contentRect(), int(head->output()->orientation()),
                                         int(source->orientation()));
    }
    device->setAbsoluteTransform(transform);
    wlr_cursor_map_input_to_region(cursor->handle(), device->handle(), nullptr);
    wlr_cursor_map_input_to_output(cursor->handle(), device->handle(),
                                   source ? source->handle() : nullptr);
}

void OutputManager::setBackend(WBackend *backend)
{
    Q_ASSERT(!m_backend);
    m_backend = backend;
    connect(m_backend, &WBackend::outputAdded, this, &OutputManager::outputAdded);
    connect(m_backend, &WBackend::outputRemoved, this, &OutputManager::outputRemoved);
}

void OutputManager::selectSession(Session *session)
{
    ++m_sessionGeneration;
    for (auto *head : outputHeads()) {
        if (!head)
            continue;
        auto *viewport = head->screenViewport();
        auto *window = viewport ? viewport->outputRenderWindow() : nullptr;
        if (auto *helper = window ? window->getOutputHelper(viewport) : nullptr)
            helper->setExtraState(nullptr);
        head->applyPendingGeometry();
    }
    m_session = session;
    if (m_pendingOutputConfig.config) {
        // A session switch cancels the request. Restore committed heads and
        // publish the actual state before the new session can start another.
        answerPendingConfiguration(false);
    }
    syncDesktopGeometries();
}

void OutputManager::setScale(WOutput *target, qreal scale)
{
    OutputHead *head = outputHeadFor(target);
    if (!head || m_pendingOutputConfig.config || !std::isfinite(scale) || scale <= 0
        || !configurationReady(head->config()))
        return;
    auto extra = head->extraState();
    if (!extra)
        extra = WOutputHelper::ExtraState();
    wlr_output_state_set_scale(extra.get(), scale);
    const auto saveScale = [self = QPointer<OutputManager>(this),
                            head = QPointer<OutputHead>(head),
                            config = QPointer<OutputConfig>(head->config()), scale] {
        if (!self || !head || !config)
            return;
        head->rememberMirrorPreference(false, true);
        config->setScale(scale);
        Q_EMIT self->configurationChanged();
    };
    if (!head->setExtraState(extra, saveScale))
        return;
    PlacementInhibitor placementInhibitor(this);
    head->applyPendingGeometry();
}

void OutputManager::setOutputGroupInterface(OutputGroupManagerInterfaceV1 *interface)
{
    Q_ASSERT(!m_outputGroupManager);
    m_outputGroupManager = interface;
    if (m_outputGroupManager) {
        m_outputGroupManager->setHost(this);
    }
}

void OutputManager::setGammaControlManager(wlr_gamma_control_manager_v1 *manager)
{
    m_gammaControlListenerOwner.teardown();
    m_gammaControlListenerOwner.listeners()->add(
        &manager->events.set_gamma, this, &OutputManager::setGamma);
    m_gammaControlListenerOwner.listeners()->add(
        &manager->events.destroy, this, [this](void *) {
            m_gammaControlListenerOwner.removeListeners(&m_gammaControlListenerOwner);
        });
}

void OutputManager::setOutputPowerManager(wlr_output_power_manager_v1 *manager)
{
    m_outputPowerListenerOwner.teardown();
    m_outputPowerListenerOwner.listeners()->add(
        &manager->events.set_mode, this, &OutputManager::setPowerMode);
    m_outputPowerListenerOwner.listeners()->add(
        &manager->events.destroy, this, [this](void *) {
            m_outputPowerListenerOwner.removeListeners(&m_outputPowerListenerOwner);
        });
}

void OutputManager::setXdgOutputManagers(WXdgOutputManager *manager,
                                         WXdgOutputManager *xwaylandManager,
                                         SessionManager *sessionManager)
{
    Q_ASSERT(!m_xwaylandOutputManager);

#ifndef DISABLE_XWAYLAND
    m_xwaylandOutputManager = xwaylandManager;
    m_xwaylandOutputManager->setScaleOverride(1.0);

    const auto isXWaylandClient = [sessionManager = QPointer(sessionManager)](WClient *client) {
        if (!sessionManager)
            return false;

        for (const auto &session : std::as_const(sessionManager->sessions())) {
            if (session && session->xwayland()
                && session->xwayland()->waylandClient() == client) {
                return true;
            }
        }
        return false;
    };
    manager->setFilter([isXWaylandClient](WClient *client) {
        return !isXWaylandClient(client);
    });
    m_xwaylandOutputManager->setFilter(isXWaylandClient);

    // XWayland perceives screen geometry in physical-pixel space scaled by
    // maxDPR so root-window and xrandr geometry match client coordinates.
    auto updateXWaylandOutputScale = [this] {
        m_xwaylandOutputManager->setScaleOverride(
            m_renderWindow->effectiveDevicePixelRatio());
    };
    connect(m_renderWindow,
            &WOutputRenderWindow::effectiveDevicePixelRatioChanged,
            this,
            updateXWaylandOutputScale);
    updateXWaylandOutputScale();
#else
    Q_UNUSED(manager);
    Q_UNUSED(xwaylandManager);
    Q_UNUSED(sessionManager);
#endif
}

WXdgOutputManager *OutputManager::xwaylandOutputManager() const
{
    return m_xwaylandOutputManager;
}

void OutputManager::connectOutputSignals(WAYLIB_SERVER_NAMESPACE::WOutput *output)
{
    if (!output) {
        return;
    }

    // Publish physical changes through each Session's independent protocol.
    connect(output, &WOutput::modeChanged, this, &OutputManager::configurationChanged, Qt::UniqueConnection);
    connect(output, &WOutput::scaleChanged, this, &OutputManager::configurationChanged, Qt::UniqueConnection);
    connect(output, &WOutput::orientationChanged, this, &OutputManager::configurationChanged, Qt::UniqueConnection);
    connect(output, &WOutput::positionChanged, this, &OutputManager::configurationChanged, Qt::UniqueConnection);
    connect(output, &WOutput::adaptiveSyncEnabledChanged, this, &OutputManager::configurationChanged, Qt::UniqueConnection);
}

OutputGroupMemberInfo OutputManager::memberInfoFor(OutputConfig *config) const
{
    if (!configurationReady(config)) {
        return {};
    }

    const QString uuid = config->uuid();
    if (uuid.isEmpty()) {
        return {};
    }

    if (auto it = m_groupMembership.constFind(uuid); it != m_groupMembership.cend()) {
        return it.value();
    }
    return { uuid, config->groupName(), config->joinTime(), config->lastSetSourceTime() };
}

void OutputManager::registerOutput(LogicalOutput *output, bool addToLayout)
{
    if (addToLayout && !m_rootContainer->primaryOutput())
        setPrimaryOutput(output);

    m_rootContainer->addOutput(output, addToLayout);
}

LogicalOutput *OutputManager::createAndRegisterNormalOutput(WAYLIB_SERVER_NAMESPACE::WOutput *output,
                                                     bool disabledForSingleOutput,
                                                     bool deferEnable)
{
    LogicalOutput *o = createNormalOutput(createHead(output));
    m_outputs.append(o);

    if (disabledForSingleOutput) {
        if (!o->sourceHead()->disable())
            qCCritical(lcTlOutput) << "Failed to disable non-selected output in single-output mode"
                                   << output->name();
        registerOutput(o, false);
        publishOutput(o);
        return o;
    }

    registerOutput(o, true);
    const bool outputRegistered = ensureInRootContainer(o);
    if (!outputRegistered) {
        qCWarning(lcTlOutput) << "Failed to register output in root container" << output->name();
    }
    if (!deferEnable && outputRegistered && !output->isEnabled()) {
        o->enable();
    }
    return o;
}

OutputHead *OutputManager::createAndRegisterMirrorOutput(WAYLIB_SERVER_NAMESPACE::WOutput *output,
                                                     LogicalOutput *source)
{
    if (!source || !source->sourceHead())
        return nullptr;

    removeHeadFromLayout(output);
    auto *head = createHead(output);
    source->attachHead(head);
    publishOutput(source);
    return head;
}

void OutputManager::updateModeFromGroups(const QList<OutputGroupRuntime> &groups)
{
    m_groupOutputs.clear();
    for (const auto &group : groups) {
        if (auto *logical = findOutputByUuid(group.sourceUuid))
            m_groupOutputs.insert(group.name, logical);
    }
    bool copyActive = false;
    for (const auto &group : groups) {
        if (group.sourceUuid.isEmpty() || group.mirrorUuids.isEmpty()) {
            continue;
        }
        for (const auto &mirrorUuid : group.mirrorUuids) {
            OutputHead *mirror = outputHeadByUuid(mirrorUuid);
            if (mirror && mirror->isMirror()) {
                copyActive = true;
                break;
            }
        }
        if (copyActive) {
            break;
        }
    }

    const Mode newMode = copyActive ? Mode::Copy : Mode::Extension;
    if (m_mode != newMode) {
        m_mode = newMode;
        Q_EMIT modeChanged();
    }
}

void OutputManager::processOutputAdded(WOutput *output)
{
    if (!output || outputFor(output)) {
        return;
    }

    PlacementInhibitor placementInhibitor(this);

    const QString outputId = LogicalOutput::getOutputId(output->handle());
    auto *outputConfig = DConfigManager::instance()->outputConfig(outputId);
    if (outputConfig && outputConfig->uuid().isEmpty()) {
        outputConfig->setUuid(QUuid::createUuid().toString(QUuid::WithoutBraces));
    }
    if (outputConfig && outputConfig->isInitializeFailed()) {
        qCWarning(lcTlConfig) << "OutputConfig initialization failed for output" << outputId
                              << "- using in-memory values";
    }

    qCInfo(lcTlOutput) << "Output added" << output->name()
                       << "id:" << outputId
                       << "scan complete:" << m_initialOutputScanFinished
                       << "mode:" << static_cast<int>(m_mode);

    const QString singleOutputId = m_config->singleOutputId();
    LogicalOutput *activeSingle = singleOutputId.isEmpty() ? nullptr : findOutputById(singleOutputId);
    const bool keepDisabledForSingleOutput = !singleOutputId.isEmpty()
        && outputId != singleOutputId
        && activeSingle && activeSingle->isActive();
    if (keepDisabledForSingleOutput) {
        createAndRegisterNormalOutput(output, true);
        qCInfo(lcTlOutput) << "Added non-selected output as disabled in single-output mode"
                           << output->name()
                           << "selected output id:" << singleOutputId;
        Q_EMIT outputsChanged();
        return;
    }

    const OutputGroupMemberInfo newMember = memberInfoFor(outputConfig);
    if (m_outputGroupManager && !m_pendingOutputConfig.config
        && !newMember.uuid.isEmpty() && !newMember.groupName.isEmpty()
        && (singleOutputId.isEmpty() || outputId != singleOutputId)) {
        auto availableMembers = outputGroupMembers();
        availableMembers.erase(std::remove_if(availableMembers.begin(),
                                              availableMembers.end(),
                                              [this](const OutputGroupMemberInfo &member) {
                                                  return !isOutputAvailable(member.uuid);
                                              }),
                               availableMembers.end());
        availableMembers.append(newMember);

        const auto resolvedGroups = m_outputGroupManager->resolveGroups(availableMembers);
        for (const auto &group : resolvedGroups) {
            if (group.sourceUuid.isEmpty() || !group.mirrorUuids.contains(newMember.uuid)) {
                continue;
            }
            LogicalOutput *source = findOutputByUuid(group.sourceUuid);
            if (source && source->sourceHead()) {
                createAndRegisterMirrorOutput(output, source);
                if (configurationReady(m_config)
                    && m_config->primaryOutputId() == outputId
                    && !currentPrimaryMatchesId(m_rootContainer, outputId)) {
                    setPrimaryOutput(source);
                }
                updateModeFromGroups(resolvedGroups);
                m_outputGroupManager->syncEffectiveState();
                Q_EMIT outputsChanged();
                return;
            }
        }
    }

    const bool configReady = configurationReady(outputConfig);
    LogicalOutput *o = createAndRegisterNormalOutput(output, false, configReady);
    if (configReady) {
        restoreOutputConfig(output, o);
    } else {
        publishOutput(o);
    }
    applyNormalizedLayout();
    onScreenAdded(o, workspaceSurfaces());

    if (m_outputGroupManager) {
        if (!m_pendingOutputConfig.config) {
            m_outputGroupManager->notifyOutputAvailabilityChanged();
        } else {
            notifyOutputGroupsChanged();
        }
    }

    Q_EMIT outputsChanged();
}

void OutputManager::outputAdded(WOutput *output)
{
    if (!output || outputFor(output) || m_pendingOutputs.contains(output)
        || m_initialOutputs.contains(output)) {
        return;
    }

    auto *configManager = DConfigManager::instance();
    auto *config = configManager->outputConfig(LogicalOutput::getOutputId(output->handle()));

    if (!m_initialOutputScanFinished) {
        m_initialOutputs.append(output);
        connect(output, &QObject::destroyed, this, [this, output] {
            bool removed = m_initialOutputs.removeOne(output);
            removed |= (m_pendingOutputs.remove(output) > 0);
            if (removed) {
                finishInitialOutputScanIfReady();
            }
        });

        if (!configurationReady(config)) {
            m_pendingOutputs.insert(output, config);
            connect(config,
                    &OutputConfig::configInitializeSucceed,
                    this,
                    &OutputManager::continueOutputAdded,
                    Qt::SingleShotConnection);
            connect(config,
                    &OutputConfig::configInitializeFailed,
                    this,
                    &OutputManager::continueOutputAdded,
                    Qt::SingleShotConnection);
        }

        finishInitialOutputScanIfReady();
        return;
    }

    if (configurationReady(config)) {
        processOutputAdded(output);
        return;
    }

    m_pendingOutputs.insert(output, config);
    connect(output, &QObject::destroyed, this, [this, output] {
        m_pendingOutputs.remove(output);
    });

    connect(config,
            &OutputConfig::configInitializeSucceed,
            this,
            &OutputManager::continueOutputAdded,
            Qt::SingleShotConnection);
    connect(config,
            &OutputConfig::configInitializeFailed,
            this,
            &OutputManager::continueOutputAdded,
            Qt::SingleShotConnection);
}

void OutputManager::continueOutputAdded()
{
    auto *config = qobject_cast<OutputConfig *>(sender());
    if (!config) {
        return;
    }

    const auto outputs = m_pendingOutputs.keys(config);
    for (auto *output : outputs) {
        if (m_pendingOutputs.remove(output) && m_initialOutputScanFinished) {
            processOutputAdded(output);
        }
    }
    finishInitialOutputScanIfReady();
}

void OutputManager::finishInitialOutputScanIfReady()
{
    if (m_initialOutputScanFinished || m_finishingInitialScan || !m_backendStartFinished
        || !m_pendingOutputs.isEmpty() || !configurationReady(m_config)) {
        return;
    }

    m_finishingInitialScan = true;
    const QScopeGuard resetFinishing([this] { m_finishingInitialScan = false; });

    const auto initialOutputs = std::exchange(m_initialOutputs, {});
    auto *configManager = DConfigManager::instance();

    QList<OutputConfig *> outputConfigs;
    outputConfigs.reserve(initialOutputs.size());
    for (auto *woutput : initialOutputs) {
        const QString outputId = LogicalOutput::getOutputId(woutput->handle());
        auto *outputConfig = configManager->outputConfig(outputId);
        if (outputConfig && outputConfig->uuid().isEmpty()) {
            outputConfig->setUuid(QUuid::createUuid().toString(QUuid::WithoutBraces));
        }
        if (outputConfig && outputConfig->isInitializeFailed()) {
            qCWarning(lcTlConfig) << "OutputConfig initialization failed for output" << outputId
                                  << "- using in-memory values";
        }
        outputConfigs.append(outputConfig);
    }

    QString singleOutputId = m_config->singleOutputId();
    const bool hasSingleOutput = !singleOutputId.isEmpty()
        && std::any_of(initialOutputs.cbegin(),
                       initialOutputs.cend(),
                       [&singleOutputId](WOutput *woutput) {
                           return LogicalOutput::getOutputId(woutput->handle()) == singleOutputId;
                       });
    if (!singleOutputId.isEmpty() && !hasSingleOutput) {
        clearSingleOutputConfig();
        singleOutputId.clear();
    }
    const bool singleOutputActive = !singleOutputId.isEmpty() && hasSingleOutput;

    QList<OutputGroupRuntime> resolvedGroups;
    QHash<QString, QString> desiredMirrors; // mirror uuid -> source uuid
    QStringList desiredSources;
    if (!singleOutputActive && m_outputGroupManager) {
        QList<OutputGroupMemberInfo> availableMembers;
        availableMembers.reserve(initialOutputs.size());
        for (auto *outputConfig : std::as_const(outputConfigs)) {
            const OutputGroupMemberInfo info = memberInfoFor(outputConfig);
            if (!info.uuid.isEmpty()) {
                availableMembers.append(info);
            }
        }
        resolvedGroups = m_outputGroupManager->resolveGroups(availableMembers);
        for (const auto &group : std::as_const(resolvedGroups)) {
            if (group.sourceUuid.isEmpty()) {
                continue;
            }
            desiredSources.append(group.sourceUuid);
            for (const auto &mirrorUuid : std::as_const(group.mirrorUuids)) {
                desiredMirrors.insert(mirrorUuid, group.sourceUuid);
            }
        }
    }

    // Pass 1: create all non-mirror outputs (group sources, extension outputs,
    // or disabled non-selected outputs in single-output mode).
    for (int i = 0; i < initialOutputs.size(); ++i) {
        WOutput *woutput = initialOutputs.at(i);
        OutputConfig *outputConfig = outputConfigs.at(i);
        const QString uuid = outputConfig ? outputConfig->uuid() : QString();
        if (!singleOutputActive && !uuid.isEmpty() && desiredMirrors.contains(uuid)) {
            continue;
        }

        const bool disabledForSingle =
            singleOutputActive && LogicalOutput::getOutputId(woutput->handle()) != singleOutputId;
        const bool configReady = !disabledForSingle && configurationReady(outputConfig);
        LogicalOutput *o = createAndRegisterNormalOutput(woutput, disabledForSingle, configReady);
        if (!disabledForSingle) {
            if (configReady) {
                restoreOutputConfig(woutput, o);
            } else {
                publishOutput(o);
            }
        }
    }

    // Pass 2: create copy outputs directly once every source output exists.
    if (!singleOutputActive) {
        for (int i = 0; i < initialOutputs.size(); ++i) {
            WOutput *woutput = initialOutputs.at(i);
            OutputConfig *outputConfig = outputConfigs.at(i);
            const QString uuid = outputConfig ? outputConfig->uuid() : QString();
            const auto mirrorIt = desiredMirrors.constFind(uuid);
            if (mirrorIt == desiredMirrors.cend()) {
                continue;
            }

            LogicalOutput *source = findOutputByUuid(mirrorIt.value());
            if (source && source->sourceHead()) {
                createAndRegisterMirrorOutput(woutput, source);
            } else {
                const bool configReady = configurationReady(outputConfig);
                LogicalOutput *o = createAndRegisterNormalOutput(woutput, false, configReady);
                if (configReady) {
                    restoreOutputConfig(woutput, o);
                } else {
                    publishOutput(o);
                }
            }
        }
    }

    applyNormalizedLayout();

    LogicalOutput *primaryOutput = nullptr;
    if (singleOutputActive) {
        primaryOutput = findOutputById(singleOutputId);
    } else {
        LogicalOutput *configured = findOutputById(m_config->primaryOutputId());
        if (configured && configured->isActive()) {
            primaryOutput = configured;
        }
        if (!primaryOutput) {
            for (const auto &sourceUuid : std::as_const(desiredSources)) {
                LogicalOutput *candidate = findOutputByUuid(sourceUuid);
                if (candidate && candidate->isActive()) {
                    primaryOutput = candidate;
                    break;
                }
            }
        }
        if (!primaryOutput) {
            primaryOutput = findFirstAvailableOutput(nullptr);
        }
        if (!primaryOutput) {
            for (auto *candidate : std::as_const(m_outputs)) {
                if (candidate && candidate->sourceHead()) {
                    primaryOutput = candidate;
                    break;
                }
            }
        }
    }

    if (primaryOutput) {
        setPrimaryOutput(primaryOutput, singleOutputActive);
        const auto surfaces = workspaceSurfaces();
        if (!surfaces.isEmpty()) {
            moveSurfaces(surfaces, primaryOutput, nullptr);
        }
    }

    updateModeFromGroups(resolvedGroups);
    if (m_outputGroupManager) {
        m_outputGroupManager->syncEffectiveState();
    }

    m_initialOutputScanFinished = true;
    // Re-trigger once initialOutputScanFinished is true so cursor placement
    // lands on the resolved primary output even if it was already active.
    if (primaryOutput) {
        setPrimaryOutput(primaryOutput);
    }
    if (m_placementTracker) {
        m_placementTracker->init(outputLayoutId());
    }
    if (!m_outputs.isEmpty()) {
        Q_EMIT outputsChanged();
    }
    Q_EMIT configurationChanged();
}

void OutputManager::backendStarted()
{
    m_backendStartFinished = true;
    finishInitialOutputScanIfReady();
}

void OutputManager::wakePoweredOffOutputs()
{
    for (auto *head : outputHeads())
        head->setPower(true);
}

void OutputManager::outputRemoved(WOutput *output)
{
    if (!m_initialOutputScanFinished) {
        m_pendingOutputs.remove(output);
        m_initialOutputs.removeOne(output);
        finishInitialOutputScanIfReady();
        return;
    }

    if (m_pendingOutputs.remove(output)) {
        return;
    }

    PlacementInhibitor placementInhibitor(this);
    output->removeListeners(&m_outputStateListenerOwner);

    OutputHead *head = outputHeadFor(output);
    Q_ASSERT(head);
    if (!head)
        return;
    m_heads.removeOne(head);
    auto *owner = head->logicalOutput();
    if (!owner) {
        delete head;
        return;
    }

    const bool wasSourceHead = head->isSource();
    const auto surfaces = workspaceSurfaces(owner);
    if (!wasSourceHead) {
        removeHeadFromLayout(output);
        owner->detachHead(head);
        delete head;
        m_rootContainer->refreshOutput(owner);
        if (m_outputs.contains(owner))
            publishOutput(owner);
        WaylandServer::instance()->wallpaperManager()->removeOutputWallpaper(output->handle());
        notifyOutputGroupsChanged();
        placementInhibitor.release();
        Q_EMIT outputsChanged();
        return;
    }

    // Resolve the surviving group without the unplugged head. The first
    // mirror in attachment order need not be the designated successor.
    OutputHead *replacement = nullptr;
    if (m_outputGroupManager && !owner->mirrorHeads().isEmpty()) {
        auto members = outputGroupMembers();
        members.removeIf([this](const auto &member) { return !isOutputAvailable(member.uuid); });
        for (const auto &group : m_outputGroupManager->resolveGroups(members)) {
            auto *candidate = outputHeadByUuid(group.sourceUuid);
            if (candidate && candidate->logicalOutput() == owner
                && m_groupOutputs.value(group.name) == owner) {
                replacement = candidate;
                break;
            }
        }
    }
    if (!replacement) {
        for (auto *candidate : owner->mirrorHeads()) {
            if (candidate->active() && (!replacement || candidate->uuid() < replacement->uuid()))
                replacement = candidate;
        }
    }

    const bool removedConfiguredSingleOutput = !replacement && onScreenRemoved(owner, surfaces);

    if (replacement) {
        removeHeadFromLayout(output);
        owner->detachHead(head);
        owner->setSourceHead(replacement);
        auto *layout = m_rootContainer->outputLayout();
        if (replacement->active() && layout)
            layout->autoAdd(replacement->output());
        applyNormalizedLayout();
        m_rootContainer->refreshOutput(owner);
        delete head;
    } else {
        removeFromRootContainer(owner);
        // A disable and an unplug may precede the queued group update.
        // Keep the disabled connectors registered without re-enabling them.
        for (auto *mirror : owner->mirrorHeads()) {
            owner->detachHead(mirror);
            if (mirror->output())
                createIndependentDesktop(mirror);
        }
        owner->detachHead(head);
        applyNormalizedLayout();
        delete head;
        destroyLogicalOutput(owner);
    }

    const bool backendSessionInactive =
        m_backend && m_backend->session() && !m_backend->isSessionActive();
    if (removedConfiguredSingleOutput && !backendSessionInactive) {
        restoreExtensionModeFromConfig();
    }

    notifyOutputGroupsChanged();

    WaylandServer::instance()->wallpaperManager()->removeOutputWallpaper(output->handle());

    placementInhibitor.release();
    Q_EMIT outputsChanged();
}

QList<LogicalOutput *> OutputManager::activeLayoutOutputs() const
{
    QList<LogicalOutput *> active;
    auto *layout = m_rootContainer ? m_rootContainer->outputLayout() : nullptr;
    for (LogicalOutput *output : m_outputs) {
        if (!output || !output->isActive())
            continue;
        auto *native = output->output();
        if (layout && !layout->outputs().contains(native))
            continue;
        if (output->geometry().isEmpty())
            continue;
        active.append(output);
    }
    return active;
}

QString OutputManager::outputLayoutId() const
{
    const auto active = activeLayoutOutputs();
    QList<QRectF> areas;
    areas.reserve(active.size());
    for (auto *output : active)
        areas.append(output->geometry());
    return Placement::outputLayoutId(areas);
}

OutputManager::Mode OutputManager::mode() const
{
    return m_mode;
}

const QList<LogicalOutput *> &OutputManager::outputs() const
{
    return m_outputs;
}

OutputHead *OutputManager::createHead(WOutput *output)
{
    allowNonDrmOutputAutoChangeMode(output);
    connectOutputSignals(output);
    auto *head = new OutputHead(output, this);
    m_heads.append(head);
    connect(head, &OutputHead::activeChanged, this, &OutputManager::configurationChanged);
    connect(head, &OutputHead::displayModeFailed, this, &OutputManager::displayModeFailed);
    const auto updateSourceGeometry = [this, head] {
        if (head->isSource())
            scheduleGeometryUpdate();
    };
    connect(output, &WOutput::effectiveSizeChanged, head, updateSourceGeometry);
    connect(output, &WOutput::enabledChanged, head, updateSourceGeometry);
    // A nested backend can resize a source without a protocol transaction.
    connect(output, &WOutput::transformedSizeChanged, head, [this, head] {
        if (head->isSource() && !head->logicalOutput()->mirrorHeads().isEmpty()
            && !m_pendingOutputConfig.config)
            notifyOutputGroupsChanged();
    });
    return head;
}

LogicalOutput *OutputManager::createNormalOutput(OutputHead *head)
{
    LogicalOutput *result = LogicalOutput::create(head, this);
    connect(result, &LogicalOutput::sourceHeadChanged, this, &OutputManager::scheduleGeometryUpdate);
    auto *platform = WaylandServer::instance()->graphicsPlatform();
    if (platform && platform->isNvidia()) {
        result->outputItem()->setProperty("forceSoftwareCursor", true);
    }
    removeFromRootContainer(head->output());
    return result;
}

bool OutputManager::ensureInRootContainer(LogicalOutput *output)
{
    if (!output || !output->output()) {
        return false;
    }

    auto *layout = m_rootContainer->outputLayout();
    if (!layout) {
        return false;
    }

    const bool inRoot = m_rootContainer->outputs().contains(output);
    const bool inLayout = layout->outputs().contains(output->output());
    if (inRoot && inLayout) {
        return true;
    }

    qCInfo(lcTlOutput) << "Re-registering output before applying output configuration"
                       << output->output()->name()
                       << "in root:" << inRoot
                       << "in layout:" << inLayout;

    if (!inRoot && inLayout) {
        removeFromRootContainer(output->output());
    }

    if (!inRoot) {
        registerOutput(output, true);
    } else if (!inLayout) {
        layout->autoAdd(output->output());
    }

    return m_rootContainer->outputs().contains(output)
        && layout->outputs().contains(output->output());
}

void OutputManager::movePrimaryOutputAwayFrom(const LogicalOutput *output)
{
    if (!output || m_rootContainer->primaryOutput() != output)
        return;

    // Entries of the layout can be in intermediate states (copy mode replacement,
    // pending outputs) where outputFor() cannot resolve them, so skip those instead
    // of giving up on the first one. Without a remaining output the primary becomes
    // null: layer surfaces created without an explicit output are then closed
    // instead of being re-homed to the output being removed.
    for (auto *o : m_rootContainer->outputLayout()->outputs()) {
        if (o == output->output()) {
            continue;
        }
        if (auto *candidate = outputFor(o);
            candidate && candidate->sourceHead()) {
            setPrimaryOutput(candidate);
            return;
        }
    }

    setPrimaryOutput(nullptr);
}

void OutputManager::removeHeadFromLayout(WAYLIB_SERVER_NAMESPACE::WOutput *output)
{
    if (!output)
        return;
    if (auto *layout = m_rootContainer ? m_rootContainer->outputLayout() : nullptr;
        layout && layout->outputs().contains(output)) {
        layout->remove(output);
    }
}

void OutputManager::destroyLogicalOutput(LogicalOutput *output, LogicalOutput *surfaceTarget)
{
    if (!output)
        return;
    const auto surfaces = workspaceSurfaces(output);
    if (m_rootContainer->outputs().contains(output)) {
        movePrimaryOutputAwayFrom(output);
        m_rootContainer->removeOutput(output);
    } else if (auto *native = output->output();
               native && m_rootContainer->outputLayout()->outputs().contains(native)) {
        m_rootContainer->outputLayout()->remove(native);
    }
    if (surfaceTarget && !surfaces.isEmpty())
        moveSurfaces(surfaces, surfaceTarget, output);
    m_outputs.removeOne(output);
    delete output;
}

void OutputManager::removeFromRootContainer(LogicalOutput *output)
{
    if (!output || !output->output()) {
        return;
    }

    auto *layout = m_rootContainer->outputLayout();
    const bool inRoot = m_rootContainer->outputs().contains(output);
    const bool inLayout = layout && layout->outputs().contains(output->output());
    if (!inRoot && !inLayout) {
        return;
    }

    const bool layoutExpected = output->sourceHead() && output->sourceHead()->active();
    if (!inRoot || inLayout != layoutExpected) {
        qCWarning(lcTlCore) << "Output root/layout registration is inconsistent before removal"
                            << output->output()->name()
                            << "in root:" << inRoot
                            << "in layout:" << inLayout
                            << "expected in layout:" << layoutExpected;
    }

    if (inRoot) {
        // Layer surfaces without an explicit output need the new primary during teardown.
        movePrimaryOutputAwayFrom(output);
        m_rootContainer->removeOutput(output);
    } else if (inLayout) {
        layout->remove(output->output());
    }
}

void OutputManager::removeFromRootContainer(WAYLIB_SERVER_NAMESPACE::WOutput *output)
{
    if (!output) {
        return;
    }

    for (auto *rootOutput : std::as_const(m_rootContainer->outputs())) {
        if (rootOutput && rootOutput->output() == output) {
            removeFromRootContainer(rootOutput);
            return;
        }
    }

    auto *layout = m_rootContainer->outputLayout();
    if (layout && layout->outputs().contains(output)) {
        qCWarning(lcTlCore) << "Removing stale output layout entry before re-registering"
                            << output->name();
        layout->remove(output);
    }
}

WAYLIB_SERVER_NAMESPACE::WOutputViewport *OutputManager::ownOutputViewport(
    WAYLIB_SERVER_NAMESPACE::WOutput *output) const
{
    OutputHead *head = outputHeadFor(output);
    if (!head || !head->outputItem()) {
        qCWarning(lcTlCore) << "Invalid output head for" << output->name();
        return nullptr;
    }

    auto *viewport = head->screenViewport();
    if (!viewport) {
        qCWarning(lcTlCore) << "No viewport found for output" << output->name()
                            << "- OutputItem may not have been fully initialized";
    }
    return viewport;
}

QList<SurfaceWrapper *> OutputManager::workspaceSurfaces(LogicalOutput *filterOutput) const
{
    QList<SurfaceWrapper *> surfaces;
    auto *workspace = WaylandServer::instance()->workspace();
    WAYLIB_SERVER_NAMESPACE::WOutputRenderWindow::paintOrderItemList(
        workspace,
        [&surfaces, filterOutput, workspace](QQuickItem *item) -> bool {
            auto *surfaceWrapper = qobject_cast<SurfaceWrapper *>(item);
            if (surfaceWrapper
                && surfaceWrapper->showOnWorkspace(workspace->current()->id())
                && (!filterOutput || surfaceWrapper->ownsOutput() == filterOutput)) {
                surfaces.append(surfaceWrapper);
                return true;
            }
            return false;
        });
    return surfaces;
}

void OutputManager::moveSurfaces(const QList<SurfaceWrapper *> &surfaces,
                                 LogicalOutput *targetOutput,
                                 LogicalOutput *sourceOutput)
{
    m_rootContainer->moveSurfacesToOutput(surfaces, targetOutput, sourceOutput);
}

void OutputManager::saveCurrentConfig(LogicalOutput *output)
{
    if (!output) {
        return;
    }

    OutputHead *head = output->sourceHead();
    auto *outputConfig = head ? head->config() : nullptr;
    if (!configurationReady(outputConfig)) {
        return;
    }
    if (!head->output() || !head->output()->handle()->current_mode) {
        return;
    }

    auto *native = head->output();
    auto *wlrOutput = native->handle();
    auto *currentMode = wlrOutput->current_mode;
    outputConfig->setWidth(currentMode->width);
    outputConfig->setHeight(currentMode->height);
    outputConfig->setRefresh(currentMode->refresh);
    outputConfig->setTransform(wlrOutput->transform);
    outputConfig->setScale(wlrOutput->scale);
    outputConfig->setAdaptiveSyncEnabled(
        wlrOutput->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED);

    saveIndependentPosition(output, outputConfig);
}

void OutputManager::saveIndependentPosition(LogicalOutput *output, OutputConfig *config) const
{
    // Even a group with one remaining head owns its position independently of the connector.
    const auto base = output->basePosition();
    if (base && output->mirrorHeads().isEmpty() && m_groupOutputs.key(output).isEmpty())
        setOutputConfigPosition(config, *base);
}

void OutputManager::publishOutput(LogicalOutput *outputObject)
{
    if (!outputObject) {
        return;
    }

    if (auto *wallpaper = WaylandServer::instance()->wallpaperManager())
        wallpaper->ensureWallpaperConfigForOutput(outputObject);
}

void OutputManager::restoreOutputConfig(WAYLIB_SERVER_NAMESPACE::WOutput *output,
                                        LogicalOutput *outputObject)
{
    QPointer<LogicalOutput> guardedOutput(outputObject);
    auto publish = qScopeGuard([this, guardedOutput] {
        publishOutput(guardedOutput);
    });
    if (!outputObject || !outputObject->sourceHead()) {
        return;
    }

    auto finalizeOutput = qScopeGuard([guardedOutput] {
        if (!guardedOutput || !guardedOutput->isActive()) {
            return;
        }
        guardedOutput->applyOutputColorConfig();
    });

    auto *config = outputObject->config();
    if (!hasSavedOutputState(config)) {
        outputObject->enable();
        return;
    }

    const int width = static_cast<int>(config->width());
    const int height = static_cast<int>(config->height());
    int refresh = static_cast<int>(config->refresh());
    // A scale-only protocol change may have persisted a custom mode without a
    // refresh; reuse the rate the output is actually running at.
    if (refresh <= 0) {
        auto *wlrOutput = output->handle();
        if (wlrOutput->current_mode) {
            refresh = wlrOutput->current_mode->refresh;
        } else if (auto *mode = closestOutputMode(output, width, height, 0)) {
            refresh = mode->refresh;
        } else if (wlrOutput->refresh > 0) {
            refresh = wlrOutput->refresh;
        }
    }
    const double scale = config->scale();
    const qlonglong transform = config->transform();
    if (width <= 0 || height <= 0 || refresh <= 0 || scale <= 0.0) {
        qCWarning(lcTlCore) << "Ignoring invalid output dconfig for" << output->name()
                            << "width:" << width
                            << "height:" << height
                            << "refresh:" << refresh
                            << "scale:" << scale;
        outputObject->enable();
        return;
    }
    if (transform < WL_OUTPUT_TRANSFORM_NORMAL || transform > WL_OUTPUT_TRANSFORM_270) {
        qCWarning(lcTlCore) << "Ignoring invalid output dconfig for" << output->name()
                            << "transform:" << transform;
        outputObject->enable();
        return;
    }

    // Commit synchronously instead of staging for the next frame when the output is
    // dark (no frame loop is running yet) or when treeland has never driven this
    // WOutput (the mode has to land before anything renders). Not isActive(): the
    // never-driven case can have the hardware already lit, and that one still has to
    // commit here rather than a frame later.
    const bool needsInitialEnable = !output->isEnabled() || !output->property("_Enabled").toBool();
    if (outputConfigHasPosition(config))
        outputObject->setBasePosition(outputConfigPosition(config));
    // Promotion may already have restored the independent timing. Avoid
    // queuing a second modeset when creating the standalone desktop.
    if (!needsInitialEnable && output->size() == QSize(width, height)
        && output->handle()->refresh == refresh && qFuzzyCompare(output->scale(), float(scale))
        && int(output->orientation()) == transform
        && (output->handle()->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED)
            == config->adaptiveSyncEnabled())
        return;

    const auto saveConfig = [config = QPointer<OutputConfig>(config), width, height,
                             refresh, transform, scale] {
        if (!config)
            return;
        config->setWidth(width);
        config->setHeight(height);
        config->setRefresh(refresh);
        config->setTransform(static_cast<int>(transform));
        config->setScale(scale);
    };
    if (!applySavedOutputState(outputObject,
                               width,
                               height,
                               refresh,
                               transform,
                               scale,
                               config->adaptiveSyncEnabled(),
                               needsInitialEnable,
                               saveConfig)) {
        if (needsInitialEnable) {
            qCWarning(lcTlOutput)
                << "Failed to enable output with saved config, falling back to default mode"
                << output->name();
            outputObject->enable();
        } else {
            qCCritical(lcTlCore) << "Failed to stage saved configuration for" << output->name();
        }
    }
}

OutputHead *OutputManager::outputHeadFor(WAYLIB_SERVER_NAMESPACE::WOutput *output) const
{
    if (!output)
        return nullptr;
    for (auto *head : m_heads) {
        if (head->output() == output)
            return head;
    }
    return nullptr;
}

OutputHead *OutputManager::outputHeadByUuid(const QString &uuid) const
{
    if (uuid.isEmpty())
        return nullptr;
    for (auto *head : m_heads) {
        if (head->output() && head->uuid() == uuid)
            return head;
    }
    return nullptr;
}

OutputHead *OutputManager::outputHeadById(const QString &id) const
{
    if (id.isEmpty())
        return nullptr;
    for (auto *head : m_heads) {
        if (head->output() && head->getOutputId() == id)
            return head;
    }
    return nullptr;
}

QList<OutputHead *> OutputManager::outputHeads() const
{
    return m_heads;
}

LogicalOutput *OutputManager::outputFor(WAYLIB_SERVER_NAMESPACE::WOutput *output) const
{
    if (auto *head = outputHeadFor(output))
        return head->logicalOutput();
    return nullptr;
}

LogicalOutput *OutputManager::findOutputById(const QString &id) const
{
    if (auto *head = outputHeadById(id))
        return head->logicalOutput();
    return nullptr;
}

void OutputManager::requestAdditionalOutputs()
{
    if (wlr_backend_is_multi(m_backend->handle())) {
        wlr_multi_for_each_backend(
            m_backend->handle(),
            [](wlr_backend *backend, void *) {
                if (wlr_backend_is_x11(backend)) {
                    wlr_x11_output_create(backend);
                } else if (wlr_backend_is_wl(backend)) {
                    wlr_wl_output_create(backend);
                }
            },
            nullptr);
    }
}

void OutputManager::applyMode(Mode mode)
{
    if (!m_outputGroupManager) {
        return;
    }

    // The menu bar toggle keeps working, but copy mode is driven by the output
    // group protocol: it creates one group with the primary output as source
    // and every other output as a mirror. Only the group this entry point
    // created is dissolved again, so groups configured by other clients (the
    // display settings panel) are left alone.
    // Read the uuid before dissolving: dissolving may replace output objects.
    const QString primaryUuid = m_rootContainer->primaryOutput()
        ? m_rootContainer->primaryOutput()->uuid()
        : QString();

    if (!m_menuBarGroupName.isEmpty()) {
        m_outputGroupManager->dissolveGroup(m_menuBarGroupName);
        m_menuBarGroupName.clear();
    }

    if (mode != Mode::Copy || primaryUuid.isEmpty()) {
        return;
    }

    QStringList mirrorUuids;
    for (auto *output : std::as_const(m_outputs)) {
        if (output && output->uuid() != primaryUuid && !output->uuid().isEmpty()) {
            mirrorUuids.append(output->uuid());
        }
    }
    m_menuBarGroupName = m_outputGroupManager->createGroup(primaryUuid, mirrorUuids);
}

void OutputManager::allowNonDrmOutputAutoChangeMode(
    WAYLIB_SERVER_NAMESPACE::WOutput *output)
{
    output->listeners(&m_outputStateListenerOwner)->add(
        &output->handle()->events.request_state,
        this,
        [output](wlr_output_event_request_state *newState) {
            if (newState->state->committed & WLR_OUTPUT_STATE_MODE) {
                if (!wlr_output_commit_state(output->handle(), newState->state)) {
                    qCCritical(lcTlCore, "commit failed on output %s", output->handle()->name);
                }
            }
        });
}

LogicalOutput *OutputManager::outputAtCursor() const
{
    const QPoint cursorPosition = QCursor::pos();
    for (auto *output : std::as_const(m_outputs)) {
        if (m_rootContainer->isActiveLayoutOutput(output)
            && output->geometry().contains(cursorPosition))
            return output;
    }
    return m_rootContainer->primaryOutput();
}

bool OutputManager::isOutputAvailable(const QString &uuid) const
{
    OutputHead *head = outputHeadByUuid(uuid);
    return head && head->active();
}

QList<OutputGroupMemberInfo> OutputManager::outputGroupMembers() const
{
    QList<OutputGroupMemberInfo> members;
    for (auto *head : outputHeads()) {
        if (!head || !head->output())
            continue;
        const auto member = memberInfoFor(head->config());
        if (!member.uuid.isEmpty())
            members.append(member);
    }
    return members;
}

void OutputManager::writeOutputGroupMembership(const QString &uuid,
                                               const QString &groupName,
                                               qlonglong joinTime,
                                               qlonglong lastSetSourceTime)
{
    OutputHead *head = outputHeadByUuid(uuid);
    if (!head || !head->output()) {
        qCWarning(lcTlOutput) << "Cannot persist output group membership of unknown output" << uuid
                              << "group:" << groupName;
        return;
    }
    auto *config = head->config();
    if (!configurationReady(config)) {
        qCWarning(lcTlOutput) << "Cannot persist output group membership before the output"
                              << "configuration initialization finishes, uuid:" << uuid
                              << "group:" << groupName;
        return;
    }
    config->setGroupName(groupName);
    config->setJoinTime(joinTime);
    config->setLastSetSourceTime(lastSetSourceTime);
    m_groupMembership.insert(uuid, { uuid, groupName, joinTime, lastSetSourceTime });
}

LogicalOutput *OutputManager::findOutputByUuid(const QString &uuid) const
{
    if (uuid.isEmpty())
        return nullptr;

    if (auto *head = outputHeadByUuid(uuid))
        return head->logicalOutput();
    return nullptr;
}

void OutputManager::notifyOutputGroupsChanged()
{
    if (!m_outputGroupManager) {
        return;
    }

    // Availability changes are reported by the protocol owner, which then asks
    // us to apply the resulting effective group state.
    QMetaObject::invokeMethod(
        this,
        [this] {
            if (m_outputGroupManager) {
                m_outputGroupManager->notifyOutputAvailabilityChanged();
            }
        },
        Qt::QueuedConnection);
}

// Reconciles every physical head with the effective state of the output groups.
// A group source stays the representative head of its logical output, effective
// mirrors are extra physical heads of that logical output, and outputs no group
// claims are extension outputs. The reconcile changes head ownership only: it
// does not recreate a LogicalOutput unless the old one has no head left.
void OutputManager::applyOutputGroups()
{
    if (!m_outputGroupManager || !m_initialOutputScanFinished) {
        return;
    }
    if (m_applyingOutputGroups) {
        m_groupsDirty = true;
        return;
    }
    if (m_pendingOutputConfig.config) {
        m_groupsDirty = true;
        return;
    }
    m_applyingOutputGroups = true;
    PlacementInhibitor placementInhibitor(this);
    const QScopeGuard resetGuard([this] {
        m_applyingOutputGroups = false;
    });

    reconcileOutputGroups();

    if (m_groupsDirty) {
        m_groupsDirty = false;
        notifyOutputGroupsChanged();
    }
}

void OutputManager::reconcileOutputGroups()
{
    const auto groups = m_outputGroupManager->effectiveGroups();
    const auto plan = planDesktops(groups);
    // Wake only a former mirror returning to an independent desktop.
    for (const auto &target : plan.changes) {
        if (target.source->isMirror() && target.members.size() == 1
            && !plan.groupSources.contains(target.source->uuid()))
            target.source->setPower(true);
    }
    prepareDesktops(plan);
    const auto changed = applyDesktops(plan);
    retireDesktops(plan);

    syncOutputLayout(plan.groupSources, changed);
    restorePrimaryOutput(plan.groupSources);
    const Mode previousMode = m_mode;
    updateModeFromGroups(groups);
    // modeChanged already publishes transitions between copy and extension.
    // A second group or a source swap can change mappings within copy mode.
    if (!changed.isEmpty() && previousMode == m_mode)
        Q_EMIT configurationChanged();
}

OutputManager::DesktopPlan OutputManager::planDesktops(const QList<OutputGroupRuntime> &groups) const
{
    DesktopPlan plan;
    QList<DesktopTarget> targets;
    QSet<OutputHead *> grouped;
    QSet<LogicalOutput *> reserved;

    // Reserve surviving groups before any head changes owner. The old source
    // may be leaving even though another member keeps the desktop alive.
    for (const auto &group : groups) {
        auto *source = outputHeadByUuid(group.sourceUuid);
        if (!source)
            continue;
        plan.groupSources.append(group.sourceUuid);
        DesktopTarget target { source, { source } };
        for (const auto &uuid : group.mirrorUuids) {
            if (auto *mirror = outputHeadByUuid(uuid))
                target.members.append(mirror);
        }
        auto *previous = m_groupOutputs.value(group.name).data();
        for (auto *member : std::as_const(target.members)) {
            grouped.insert(member);
            if (previous && member->logicalOutput() == previous && !reserved.contains(previous)) {
                target.desktop = previous;
                reserved.insert(previous);
            }
        }
        targets.append(target);
    }

    // Keep disabled heads independent too, ready for a subsequent enable.
    auto heads = outputHeads();
    std::sort(heads.begin(), heads.end(), [](OutputHead *a, OutputHead *b) {
        return a->uuid() < b->uuid();
    });
    for (auto *head : std::as_const(heads)) {
        if (head->output() && !grouped.contains(head))
            targets.append(DesktopTarget { head, { head } });
    }

    // On a split, the old source keeps its desktop unless a surviving group
    // already claimed it. A new group can then reuse its source's old owner.
    for (auto &target : targets) {
        auto *owner = target.source->logicalOutput();
        if (!target.desktop && target.source->isSource() && !reserved.contains(owner)) {
            target.desktop = owner;
            reserved.insert(owner);
        }
    }
    for (auto &target : targets) {
        auto *owner = target.source->logicalOutput();
        if (!target.desktop && owner && !reserved.contains(owner)) {
            target.desktop = owner;
            reserved.insert(owner);
        }
        if (!target.desktop || !target.desktop->matchesHeads(target.source, target.members))
            plan.changes.append(target);
    }

    for (auto *desktop : m_outputs) {
        if (!reserved.contains(desktop))
            plan.retiring.append(RetiringDesktop { desktop, desktop->sourceHead() });
    }
    return plan;
}

LogicalOutput *OutputManager::createIndependentDesktop(OutputHead *head)
{
    auto *desktop = createNormalOutput(head);
    m_outputs.append(desktop);
    registerOutput(desktop, head->active());
    if (head->active() && head->output()->isEnabled())
        restoreOutputConfig(head->output(), desktop);
    else
        publishOutput(desktop);
    return desktop;
}

void OutputManager::prepareDesktops(const DesktopPlan &plan)
{
    for (const auto &target : plan.changes) {
        if (!target.desktop)
            continue;
        if (target.desktop->sourceHead() != target.source)
            removeHeadFromLayout(target.desktop->output());
        target.desktop->prepareHeads(target.source, target.members);
    }
    for (const auto &entry : plan.retiring) {
        removeHeadFromLayout(entry.desktop->output());
        entry.desktop->prepareHeads(nullptr, {});
    }
}

OutputManager::ChangedOutputs OutputManager::applyDesktops(const DesktopPlan &plan)
{
    ChangedOutputs changed;
    for (const auto &target : plan.changes) {
        auto *desktop = target.desktop ? target.desktop : createIndependentDesktop(target.source);
        desktop->applyHeads(target.source, target.members);
        changed.append(desktop);
    }
    return changed;
}

void OutputManager::retireDesktops(const DesktopPlan &plan)
{
    // The old source now belongs to the desktop receiving these windows.
    for (const auto &entry : plan.retiring) {
        auto *desktop = entry.desktop;
        auto *destination = entry.previousSource ? entry.previousSource->logicalOutput() : nullptr;
        Q_ASSERT(desktop->heads().isEmpty());
        if (m_rootContainer->primaryOutput() == desktop)
            setPrimaryOutput(destination);
        destroyLogicalOutput(desktop, destination);
    }
}

void OutputManager::syncOutputLayout(const QStringList &desiredSources,
                                     const ChangedOutputs &changed)
{
    // A promotion caused by unplug can occur while configuration jobs are
    // pending. Finish restoring the source before ranking its mirrors.
    // WOutput signals publish actual changes. Rejections are forwarded
    // separately through displayModeFailed without retrying enable().
    for (auto *desktop : std::as_const(m_outputs)) {
        if (auto *source = desktop->sourceHead())
            source->restoreIndependentMode();
        for (auto *mirror : desktop->mirrorHeads()) {
            if (mirror->active())
                mirror->applyMirrorDisplayMode();
        }
    }

    // Leaving a group restores the representative's independent position.
    for (auto it = m_groupOutputs.cbegin(); it != m_groupOutputs.cend(); ++it) {
        auto *desktop = it.value().data();
        if (!desktop || !desktop->mirrorHeads().isEmpty()
            || desiredSources.contains(desktop->uuid()))
            continue;
        auto *config = desktop->config();
        if (configurationReady(config) && outputConfigHasPosition(config))
            desktop->setBasePosition(outputConfigPosition(config));
    }

    auto *layout = m_rootContainer->outputLayout();
    for (auto *head : outputHeads()) {
        auto *woutput = head->output();
        if (!woutput)
            continue;
        if (head->isSource() && head->active()) {
            if (layout && !layout->outputs().contains(woutput))
                layout->autoAdd(woutput);
        } else {
            removeHeadFromLayout(woutput);
        }
    }

    applyNormalizedLayout();

    for (const auto &guard : changed) {
        if (!guard)
            continue;
        m_rootContainer->refreshOutput(guard);
    }
}

void OutputManager::restorePrimaryOutput(const QStringList &desiredSources)
{
    // Follow the mirror source without changing the persisted primary ID.
    QPointer<LogicalOutput> primary = m_rootContainer->primaryOutput();
    if (!primary || !m_outputs.contains(primary)
        || (!primary->sourceHead() && primary->heads().isEmpty())) {
        const auto surfaces = primary ? workspaceSurfaces(primary) : QList<SurfaceWrapper *>();
        LogicalOutput *fallback = findOutputByUuid(desiredSources.value(0));
        if (!fallback) {
            for (auto *candidate : std::as_const(m_outputs)) {
                if (candidate && candidate->sourceHead()) {
                    fallback = candidate;
                    break;
                }
            }
        }
        if (fallback) {
            setPrimaryOutput(fallback);
            if (!surfaces.isEmpty())
                moveSurfaces(surfaces, fallback, primary);
        }
    }

    const QString configuredPrimaryId =
        configurationReady(m_config) ? m_config->primaryOutputId() : QString();
    // A fresh session can have a primary without a persisted connector ID.
    auto *preferred = configuredPrimaryId.isEmpty()
        ? m_primaryHead.data() : outputHeadById(configuredPrimaryId);
    if (!preferred || !preferred->active())
        return;

    // A connector moving between two live groups does not take primary
    // status away from the surviving desktop. On split, follow it again.
    auto *destination = preferred->logicalOutput();
    if (primary && destination && primary != destination
        && desiredSources.contains(primary->uuid())
        && desiredSources.contains(destination->uuid())
        && !m_groupOutputs.key(primary).isEmpty())
        return;
    if (destination != m_rootContainer->primaryOutput())
        setPrimaryOutput(destination);
}

void OutputManager::restoreExtensionModeFromConfig()
{
    if (m_outputs.isEmpty()) {
        return;
    }

    // Restore the available outputs without changing the saved single-output selection.
    // The connected outputs may only represent a temporary topology.
    m_mode = Mode::Extension;
    Q_EMIT modeChanged();

    for (auto *outputObject : std::as_const(m_outputs)) {
        if (!outputObject || !outputObject->output()) {
            continue;
        }

        outputObject->enable();
        if (auto *layout = m_rootContainer->outputLayout();
            outputObject->sourceHead()
            && outputObject->sourceHead()->active()
            && layout
            && !layout->outputs().contains(outputObject->output())) {
            layout->autoAdd(outputObject->output());
        }

        if (outputObject->output()->isEnabled() && configurationReady(outputObject->config())) {
            restoreExtensionOutput(outputObject);
        }
    }

    applyNormalizedLayout();

    LogicalOutput *primaryOutput = findOutputById(m_config->primaryOutputId());
    if (!primaryOutput) {
        primaryOutput = m_outputs.constFirst();
    }
    setPrimaryOutput(primaryOutput);
    const auto surfaces = workspaceSurfaces();
    if (!surfaces.isEmpty()) {
        moveSurfaces(surfaces, primaryOutput, nullptr);
    }
}

void OutputManager::restoreExtensionOutput(LogicalOutput *outputObject)
{
    if (!outputObject || !outputObject->output()
        || !outputObject->sourceHead()
        || !m_outputs.contains(outputObject)) {
        return;
    }

    auto *output = outputObject->output();
    auto *config = outputObject->config();
    const bool saved = hasSavedOutputState(config);
    const auto *preferred = wlr_output_preferred_mode(output->handle());
    const int width = saved ? static_cast<int>(config->width())
                            : (preferred ? preferred->width : output->handle()->width);
    const int height = saved ? static_cast<int>(config->height())
                             : (preferred ? preferred->height : output->handle()->height);
    const int refresh = saved ? static_cast<int>(config->refresh())
                              : (preferred ? preferred->refresh : output->handle()->refresh);
    const double scale = config->scale();
    const qlonglong transform = config->transform();
    if (width <= 0 || height <= 0 || refresh <= 0 || scale <= 0.0
        || transform < WL_OUTPUT_TRANSFORM_NORMAL
        || transform > WL_OUTPUT_TRANSFORM_270) {
        qCWarning(lcTlOutput) << "Ignoring invalid saved extension state for"
                              << output->name();
        return;
    }

    if (outputConfigHasPosition(config))
        outputObject->setBasePosition(outputConfigPosition(config));
    else if (m_session) {
        const auto pos = m_session->outputManager()->defaultPosition(outputObject).toPoint();
        outputObject->setBasePosition(pos + m_layoutOrigin);
    }

    if (!applySavedOutputState(outputObject,
                               width,
                               height,
                               refresh,
                               transform,
                               scale,
                               config->adaptiveSyncEnabled(),
                               false)) {
        qCCritical(lcTlOutput) << "Failed to restore extension state for"
                               << output->name();
        return;
    }
    // applySavedOutputState() stages the state and resizes the item/viewport,
    // including the viewport rotation, before the commit frame is rendered.
}

void OutputManager::applyNormalizedLayout(const QHash<WOutput *, QPoint> &basePositions)
{
    auto *layout = m_rootContainer ? m_rootContainer->outputLayout() : nullptr;
    if (!layout)
        return;

    QList<LogicalOutput *> desktops;
    for (auto *desktop : std::as_const(m_outputs)) {
        if (m_rootContainer->isActiveLayoutOutput(desktop))
            desktops.append(desktop);
    }

    std::optional<QPoint> origin;
    for (auto *desktop : std::as_const(desktops)) {
        auto *source = desktop->output();
        // A single desktop has no relative offset. Preserve its saved base.
        const auto requested = basePositions.constFind(source);
        if (desktops.size() > 1 && requested != basePositions.cend())
            desktop->setBasePosition(*requested);
        if (!desktop->basePosition()) {
            auto *saved = desktop->config();
            desktop->setBasePosition(configurationReady(saved) && outputConfigHasPosition(saved)
                                         ? outputConfigPosition(saved)
                                         : source->position() + m_layoutOrigin);
        }
        const QPoint base = *desktop->basePosition();
        origin = origin ? QPoint(qMin(origin->x(), base.x()), qMin(origin->y(), base.y())) : base;
    }

    m_layoutOrigin = origin.value_or(QPoint());
    for (auto *desktop : std::as_const(desktops)) {
        auto *source = desktop->output();
        if (!source || source->layout() != layout)
            continue;
        const QPoint target = *desktop->basePosition() - m_layoutOrigin;
        if (source->position() != target)
            layout->move(source, target);
    }
    if (!m_pendingOutputConfig.config)
        syncDesktopGeometries();
}

void OutputManager::scheduleGeometryUpdate()
{
    // Coalesce native layout and mode events. Let the render window process
    // scaleChanged and update its DPR before resizing XWayland windows.
    if (m_geometryUpdatePending)
        return;
    m_geometryUpdatePending = true;
    QMetaObject::invokeMethod(this, &OutputManager::flushGeometryUpdate, Qt::QueuedConnection);
}

void OutputManager::flushGeometryUpdate()
{
    if (!m_geometryUpdatePending)
        return;
    m_geometryUpdatePending = false;
    if (!m_pendingOutputConfig.config)
        syncDesktopGeometries();
}

void OutputManager::syncDesktopGeometries()
{
    m_geometryUpdatePending = false;
    auto *layout = m_rootContainer ? m_rootContainer->outputLayout() : nullptr;
    if (!layout)
        return;

    // Re-read current representatives, never a head captured before a swap.
    // Placement can consult peer desktops, so finish the projection first.
    ChangedOutputs changed;
    QList<std::pair<QPointer<OutputHead>, QPoint>> positions;
    for (auto *desktop : std::as_const(m_outputs)) {
        auto *native = desktop->output();
        if (!native || native->layout() != layout)
            continue;
        const auto position = layout->position(native);
        if (!position)
            continue;
        if (desktop->updateGeometry(*position))
            changed.append(desktop);
        // A replacement item needs its position even for an equal-size swap.
        if (auto *item = desktop->outputItem(); item && item->position() != *position)
            positions.emplaceBack(desktop->sourceHead(), *position);
    }
    for (const auto &[head, position] : std::as_const(positions)) {
        if (head && head->isSource())
            head->setItemPosition(position);
    }
    for (const auto &desktop : std::as_const(changed)) {
        if (desktop)
            desktop->publishGeometry();
    }
}

void OutputManager::setGamma(wlr_gamma_control_manager_v1_set_gamma_event *event)
{
    auto *output = event->output;
    size_t rampSize = 0;
    uint16_t *red = nullptr;
    uint16_t *green = nullptr;
    uint16_t *blue = nullptr;
    wlr_gamma_control_v1 *gammaControl = event->control;
    if (gammaControl) {
        rampSize = gammaControl->ramp_size;
        red = gammaControl->table;
        green = gammaControl->table + gammaControl->ramp_size;
        blue = gammaControl->table + 2 * gammaControl->ramp_size;
    }

    WOutputStateGuard state;
    wlr_color_transform *colorTransform = nullptr;
    if (gammaControl) {
        colorTransform = wlr_color_transform_init_lut_3x1d(
            rampSize, red, green, blue);
        if (!colorTransform) {
            qCWarning(lcTlCore) << "Failed to create color transform for gamma LUT!";
            wlr_gamma_control_v1_send_failed_and_destroy(gammaControl);
            return;
        }
    }
    wlr_output_state_set_color_transform(state.get(), colorTransform);
    wlr_color_transform_unref(colorTransform);
    if (!wlr_output_commit_state(output, state.get())) {
        qCCritical(lcTlCore, "commit failed on output  %s", output->name);
        qCWarning(lcTlCore) << "Failed to set gamma lut!";
        wlr_gamma_control_v1_send_failed_and_destroy(gammaControl);
    }
}

void OutputManager::setPowerMode(wlr_output_power_v1_set_mode_event *event)
{
    QPointer<OutputHead> head = outputHeadFor(WOutput::fromHandle(event->output));
    const bool on = event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON;
    if (head && !on && configurationPending()) {
        // Once this connector sleeps, even a live mirror only renders its
        // texture. Finish its queued state-only commit before losing frames.
        // The callback can finish the batch and clear m_pendingOutputConfig.
        const auto commits = m_pendingOutputConfig.commits;
        for (const auto &commit : commits) {
            if (commit.head == head && commit.helper
                && commit.helper->extraState() == commit.requested) {
                commit.helper->commit();
                break;
            }
        }
    }
    if (head)
        head->setPower(on);
}

bool OutputManager::prepareOutputCommits(const QList<WOutputState> &states,
                                         QList<HeadCommit> &commits) const
{
    // Test the exact state that the render helper will commit. A per-head
    // test cannot rule out shared CRTC or bandwidth conflicts at commit time.
    for (const auto &state : states) {
        auto *head = outputHeadFor(state.output);
        if (!head || !state.output->handle())
            return false;
        // Both viewport paths implement rotations only. Reject reflections
        // before testing or staging any part of the configuration.
        if (state.enabled && (state.transform < WOutput::Normal || state.transform > WOutput::R270))
            return false;
        auto *viewport = ownOutputViewport(state.output);
        auto *window = viewport ? viewport->outputRenderWindow() : nullptr;
        auto *helper = window ? window->getOutputHelper(viewport) : nullptr;
        if (!helper)
            return false;
        if (state.enabled && head->isSource()
            && (!m_rootContainer->outputLayout()
                || !m_rootContainer->outputs().contains(head->logicalOutput())))
            return false;

        HeadCommit commit;
        commit.head = head;
        commit.helper = helper;
        commit.wasActive = head->active();
        // Compare before staging. A full request echoes the automatic timing
        // even when the user only changed another connector.
        if (state.enabled && head->isMirror()) {
            auto *native = state.output->handle();
            commit.mirrorModeChanged = state.mode ? state.mode != native->current_mode
                : !state.customModeSize.isEmpty()
                    && (state.customModeSize != state.output->size()
                        || (state.customModeRefresh > 0 && state.customModeRefresh != native->refresh));
            commit.mirrorScaleChanged = !qFuzzyCompare(state.scale, native->scale);
        }
        commit.previous = savedOutputState(state.output->handle());
        populateOutputState(commit.requested.get(), state);
        if (!wlr_output_test_state(state.output->handle(), commit.requested.get())) {
            qCWarning(lcTlOutput) << "Output configuration rejected for" << state.output->name();
            return false;
        }
        commits.append(commit);
    }
    return true;
}

bool OutputManager::stageOutputCommits(const QList<HeadCommit> &commits)
{
    // setExtraState only replaces the helper's pending state. Restore that
    // exact pointer on staging failure, before registering any commit jobs.
    QList<WOutputHelper::ExtraState> replaced;
    for (const auto &commit : commits) {
        auto *helper = commit.helper.data();
        const auto previous = helper ? helper->extraState() : WOutputHelper::ExtraState(nullptr);
        if (!helper || !helper->setExtraState(commit.requested)) {
            for (qsizetype i = 0; i < replaced.size(); ++i) {
                if (auto *old = commits.at(i).helper.data())
                    old->setExtraState(replaced.at(i));
            }
            return false;
        }
        replaced.append(previous);
    }
    return true;
}

void OutputManager::testOrApplyConfiguration(WOutputManagerV1 *protocol,
                                             wlr_output_configuration_v1 *config,
                                             bool onlyTest)
{
    // Every position in this request is relative to the same published layout.
    const QPoint requestOrigin = m_layoutOrigin;
    QList<WOutputState> states = protocol->stateListPending(config);

    const auto enabledOutputCount = std::count_if(
        states.cbegin(), states.cend(), [](const WOutputState &state) { return state.enabled; });
    const bool allEnabledOutputsOverlap = enabledOutputCount > 1
        && std::all_of(states.cbegin(), states.cend(), [](const WOutputState &state) {
               return !state.enabled || (state.x == 0 && state.y == 0);
           });
    auto *layout = m_rootContainer ? m_rootContainer->outputLayout() : nullptr;
    const auto currentlyEnabledOutputCount = layout ? layout->outputs().size() : 0;
    const bool expandingFromSingleOutput =
        currentlyEnabledOutputCount == 1 && enabledOutputCount > 1;

    QHash<WOutput *, QPoint> savedBasePositions;
    if (m_mode == Mode::Extension
        && (allEnabledOutputsOverlap || expandingFromSingleOutput)) {
        QList<WOutputState> restoredStates = states;
        bool configsValid = true;
        bool hasNonZeroPosition = false;

        for (auto &state : restoredStates) {
            if (!state.enabled) {
                continue;
            }

            OutputHead *head = outputHeadFor(state.output);
            OutputConfig *outputConfig = head ? head->config() : nullptr;
            if (!configurationReady(outputConfig)
                || !hasSavedOutputState(outputConfig) || !outputConfigHasPosition(outputConfig)) {
                configsValid = false;
                break;
            }

            const int width = static_cast<int>(outputConfig->width());
            const int height = static_cast<int>(outputConfig->height());
            const int refresh = static_cast<int>(outputConfig->refresh());
            if (width <= 0 || height <= 0 || refresh <= 0) {
                configsValid = false;
                break;
            }

            const QPoint base = outputConfigPosition(outputConfig);
            savedBasePositions.insert(state.output, base);
            hasNonZeroPosition |= !base.isNull();
            state.mode = closestOutputMode(state.output, width, height, refresh);
            if (!state.mode) {
                configsValid = false;
                break;
            }
        }

        if (configsValid && hasNonZeroPosition)
            states = std::move(restoredStates);
        else
            savedBasePositions.clear();
    }

    if (!onlyTest && m_pendingOutputConfig.config) {
        protocol->sendResult(config, false);
        return;
    }

    std::stable_partition(states.begin(), states.end(),
                          [](const WOutputState &state) { return state.enabled; });
    QList<HeadCommit> commits;
    const bool valid = prepareOutputCommits(states, commits);
    if (onlyTest) {
        protocol->sendTestResult(config, valid);
        return;
    }
    if (!valid || !stageOutputCommits(commits)) {
        protocol->sendResult(config, false);
        return;
    }

    m_pendingOutputConfig.commits = commits;
    m_pendingOutputConfig.config = config;
    m_pendingOutputConfig.protocol = protocol;
    m_pendingOutputConfig.owner = m_session;

    m_pendingOutputConfig.states = states;
    m_pendingOutputConfig.pendingCommits = commits.size();
    m_pendingOutputConfig.allSuccess = true;

    // render(viewport, true) commits the scheduled job right away, so all jobs
    // are registered first (see the render pass at the end of this function):
    // a synchronous finish of the first output would otherwise answer the
    // client while later heads still have no job, swallowing their failures.
    QList<QPointer<WOutputViewport>> viewportsToRender;

    // Unspecified heads retain their current state during a partial apply.
    PlacementInhibitor next(this);
    m_pendingOutputConfig.placementInhibitor = std::move(next);

    for (qsizetype i = 0; i < commits.size(); ++i)
        scheduleOutputCommit(i);

    for (qsizetype i = 0; i < states.size(); ++i) {
        const auto &state = states.at(i);
        const auto &commit = commits.at(i);
        // A powered-down head cannot supply a frame for disable. All jobs
        // are registered, so its state-only commit can finish synchronously.
        // Keep the normal completion path for heads still active under DPMS.
        if (!state.enabled && !commit.previous.enabled) {
            if (commit.helper && m_pendingOutputConfig.config == config)
                commit.helper->commit();
            continue;
        }
        auto *head = commit.head.data();
        auto *viewport = head ? head->screenViewport() : nullptr;
        auto *renderWindow = viewport ? viewport->outputRenderWindow() : nullptr;
        if (!renderWindow)
            continue;
        const bool sourceHead = head->isSource();
        if (state.enabled && sourceHead) {
            const QPoint base = savedBasePositions.isEmpty()
                ? QPoint(state.x, state.y) + requestOrigin
                : savedBasePositions.value(state.output);
            m_pendingOutputConfig.basePositions.insert(state.output, base);
        }

        if (state.enabled) {
            head->applyPendingGeometry(false);
            // The source head drives the logical output rotation animation;
            // a mirror only applies its own transform to the presentation.
            if (sourceHead)
                head->rotationOutput(state.transform);
            else
                head->setViewportRotation(state.transform);
        } else {
            head->applyPendingGeometry();
        }

        renderWindow->update(viewport);

        if (state.enabled && !state.output->isEnabled()) {
            viewportsToRender.append(viewport);
        }
    }

    for (const auto &viewport : std::as_const(viewportsToRender)) {
        if (viewport && viewport->outputRenderWindow())
            viewport->outputRenderWindow()->render(viewport, true);
    }

    if (m_pendingOutputConfig.config == config && m_pendingOutputConfig.pendingCommits == 0) {
        // An empty configuration has no commit callback.
        answerPendingConfiguration(true);
    }
}

void OutputManager::scheduleOutputCommit(qsizetype index)
{
    auto *helper = m_pendingOutputConfig.commits.at(index).helper.data();
    auto *config = m_pendingOutputConfig.config;
    const auto generation = m_sessionGeneration;

    // Unplugging a head may destroy its helper without running the queued job.
    const auto removed = connect(helper, &QObject::destroyed, this,
                                 [this, config, generation, index] {
        handleOutputCommit(config, generation, index, false, nullptr);
    }, Qt::QueuedConnection);
    helper->scheduleCommitJob(
        [self = QPointer<OutputManager>(this), config, generation, index, removed](
            bool success, WOutputHelper::ExtraState state, const wlr_output_state *) {
            QObject::disconnect(removed);
            if (self)
                self->handleOutputCommit(config, generation, index, success, state);
        },
        WOutputHelper::AfterCommitStage);
}

void OutputManager::handleOutputCommit(wlr_output_configuration_v1 *config,
                                       quint64 generation,
                                       qsizetype index,
                                       bool success,
                                       WOutputHelper::ExtraState state)
{
    auto &pending = m_pendingOutputConfig;
    const bool current = pending.config && pending.config == config
        && generation == m_sessionGeneration && pending.owner == m_session;
    if (current && index >= 0 && index < pending.commits.size()) {
        auto &commit = pending.commits[index];
        auto *head = commit.head.data();
        commit.committed = success && state == commit.requested && head && head->output();
        commit.applied = success && state && head && head->output();
        pending.allSuccess &= commit.committed;
        if (commit.committed && state->enabled
            && !(state->committed & WLR_OUTPUT_STATE_BUFFER)) {
            if (auto *viewport = head->screenViewport();
                viewport && viewport->outputRenderWindow())
                viewport->outputRenderWindow()->update(viewport);
        }
        if (--pending.pendingCommits == 0) {
            answerPendingConfiguration(pending.allSuccess);
            return;
        }
    }

    if (!m_pendingOutputConfig.config && m_groupsDirty) {
        m_groupsDirty = false;
        notifyOutputGroupsChanged();
    }
}

void OutputManager::restoreCommittedHeads()
{
    // Re-enable previous outputs before switching off newly enabled ones.
    // Keep replacements running if the backend cannot restore an old output.
    bool canDisable = true;
    bool lostEnabledHead = false;
    for (bool enabled : { true, false }) {
        if (!enabled && lostEnabledHead) {
            // A disconnected head cannot be restored. Only switch off the
            // replacements if an old desktop can still display a frame.
            canDisable &= std::any_of(m_heads.cbegin(), m_heads.cend(), [](const auto &head) {
                return head && head->active() && head->output() && head->output()->isEnabled();
            });
        }
        for (const auto &commit : std::as_const(m_pendingOutputConfig.commits)) {
            auto *head = commit.head.data();
            if (commit.previous.enabled != enabled)
                continue;
            if (!head || !head->output()) {
                lostEnabledHead |= enabled;
                continue;
            }

            Q_EMIT head->cancelPendingRotation();
            if (commit.applied && (enabled || canDisable)) {
                if (restoreOutputState(head, commit.previous, commit.wasActive,
                                       commit.requested->enabled))
                    continue;
                qCWarning(lcTlOutput) << "Failed to restore output configuration for"
                                      << head->output()->name();
                canDisable = false;
            }
            if (commit.applied)
                head->setActive(head->output()->isEnabled());
            head->applyPendingGeometry();
        }
    }
}

void OutputManager::answerPendingConfiguration(bool ok)
{
    if (!m_pendingOutputConfig.config)
        return;

    const auto commits = m_pendingOutputConfig.commits;
    for (const auto &commit : commits) {
        if (!commit.head || !commit.head->output())
            ok = false;
    }
    if (!ok) {
        m_pendingOutputConfig.basePositions.clear();
        restoreCommittedHeads();
    }

    // Publish only the final state, after all commits or recovery attempts.
    auto *layout = m_rootContainer ? m_rootContainer->outputLayout() : nullptr;
    for (const auto &commit : commits) {
        auto *head = commit.head.data();
        if (!head || !head->output())
            continue;
        auto *output = head->output();
        if (ok) {
            head->setActive(commit.requested->enabled);
            // Re-enabling a former mirror can precede its return to the group.
            // Update any deferred restore from the successful request, even
            // when a value matches the last automatic setting on the panel.
            if (head->isSource() && commit.requested->enabled && !commit.previous.enabled) {
                head->rememberMirrorPreference(commit.requested->committed & WLR_OUTPUT_STATE_MODE,
                                               commit.requested->committed & WLR_OUTPUT_STATE_SCALE);
            } else {
                head->rememberMirrorPreference(commit.mirrorModeChanged, commit.mirrorScaleChanged);
            }
        }
        if (head->isSource() && head->active()) {
            if (layout && !layout->outputs().contains(output))
                layout->autoAdd(output);
        } else {
            removeHeadFromLayout(output);
        }
        if (!ok && output->isEnabled())
            output->scheduleFrame();
    }
    const int layoutOutputCount = layout ? layout->outputs().size() : 0;
    applyNormalizedLayout(m_pendingOutputConfig.basePositions);
    if (!ok && m_rootContainer) {
        const auto active = activeLayoutOutputs();
        if (!active.isEmpty() && !active.contains(m_rootContainer->primaryOutput()))
            setPrimaryOutput(active.first());
    }
    syncDesktopGeometries();

    // Only evacuate a desktop after its last enabled head has gone.
    // Even a failed batch may have disabled some heads successfully.
    for (const auto &state : std::as_const(m_pendingOutputConfig.states)) {
        auto *logical = outputFor(state.output);
        if (state.enabled || !logical || logical->output() != state.output
            || logical->sourceHead()->active())
            continue;
        const auto mirrors = logical->mirrorHeads();
        if (std::none_of(mirrors.cbegin(), mirrors.cend(), [](OutputHead *mirror) {
                return mirror->active();
            }))
            onScreenDisabled(logical, workspaceSurfaces(logical));
    }

    if (ok && !m_pendingOutputConfig.states.isEmpty()) {
        storeSingleOutputConfig();

        for (qsizetype i = 0; i < commits.size(); ++i) {
            const auto &state = m_pendingOutputConfig.states.at(i);
            const auto &commit = commits.at(i);
            auto *output = outputFor(state.output);
            if (!output || !output->output()) {
                continue;
            }
            OutputHead *head = outputHeadFor(state.output);
            const bool sourceHead = head && head->isSource();
            if (state.enabled && sourceHead) {
                onScreenEnabled(output);
            }
            auto *outputConfig = head ? head->config() : output->config();
            if (!state.enabled || !outputConfig) {
                continue;
            }
            if (sourceHead && layoutOutputCount > 1)
                saveIndependentPosition(output, outputConfig);
            // A pending state may omit the mode (meaning "leave it alone");
            // never persist a zero size in that case.
            if ((sourceHead || commit.mirrorModeChanged)
                && (state.mode || !state.customModeSize.isEmpty())) {
                outputConfig->setWidth(
                    state.mode ? state.mode->width : state.customModeSize.width());
                outputConfig->setHeight(
                    state.mode ? state.mode->height : state.customModeSize.height());
                const int refresh = state.mode
                    ? state.mode->refresh
                    : (state.customModeRefresh > 0
                           ? state.customModeRefresh
                           : state.output->handle()->refresh);
                outputConfig->setRefresh(refresh);
            }
            if (sourceHead || state.transform != commit.previous.transform)
                outputConfig->setTransform(static_cast<int>(state.transform));
            if (sourceHead || commit.mirrorScaleChanged)
                outputConfig->setScale(state.scale);
            if (sourceHead || state.adaptiveSyncEnabled != commit.previous.adaptiveSyncEnabled)
                outputConfig->setAdaptiveSyncEnabled(state.adaptiveSyncEnabled);
        }
    }

    if (m_pendingOutputConfig.protocol) {
        m_pendingOutputConfig.protocol->sendResult(m_pendingOutputConfig.config,
                                                   ok,
                                                   SessionOutputManager::configuration(m_outputs));
    }
    auto placementInhibitor = std::move(m_pendingOutputConfig.placementInhibitor);
    m_pendingOutputConfig = {};
    placementInhibitor.reset();
    Q_EMIT configurationChanged();

    // The notification below re-applies the groups: it covers changes requested
    // while this apply was in flight as well as outputs disabled by a failed batch.
    m_groupsDirty = false;
    notifyOutputGroupsChanged();
}

bool OutputManager::restoreConfiguredSingleOutput(const QList<SurfaceWrapper *> &surfaces, bool updatePrimaryOutputConfig)
{
    if (!m_rootContainer || m_config->singleOutputId().isEmpty()) {
        return false;
    }

    LogicalOutput *singleOutput = findOutputById(m_config->singleOutputId());
    if (!singleOutput) {
        qCWarning(lcTlOutput) << "Cannot restore single-output display: output is not available"
                              << m_config->singleOutputId();
        return false;
    }

    auto *layout = m_rootContainer->outputLayout();
    for (auto *head : outputHeads()) {
        auto *native = head ? head->output() : nullptr;
        if (!native)
            continue;
        const bool selected = head->getOutputId() == m_config->singleOutputId();
        if (selected) {
            if (!head->active())
                head->enable();
            if (head->active() && layout && !layout->outputs().contains(native))
                layout->autoAdd(native);
            continue;
        }
        if (!head->disable()) {
            qCWarning(lcTlOutput) << "Failed to disable non-selected output while restoring single-output display"
                                  << native->name();
            continue;
        }
        if (layout && layout->outputs().contains(native))
            layout->remove(native);
    }

    applyNormalizedLayout();
    setPrimaryOutput(singleOutput, updatePrimaryOutputConfig);
    m_rootContainer->moveSurfacesToOutput(surfaces, singleOutput, nullptr);
    return true;
}

void OutputManager::clearSingleOutputConfig()
{
    m_config->setSingleOutputId(QString());
}

void OutputManager::storeSingleOutputConfig()
{
    QString singleOutputId;
    int enabledHeadCount = 0;
    for (auto *head : outputHeads()) {
        if (!head->active())
            continue;

        enabledHeadCount++;
        if (enabledHeadCount == 1) {
            singleOutputId = head->getOutputId();
        } else {
            singleOutputId.clear();
            break;
        }
    }

    m_config->setSingleOutputId(singleOutputId);
}

LogicalOutput *OutputManager::findFirstAvailableOutput(LogicalOutput *excludeOutput) const
{
    if (!m_rootContainer) {
        return nullptr;
    }

    const auto &outputs = m_rootContainer->outputs();
    for (auto *output : std::as_const(outputs)) {
        if (output != excludeOutput && output && output->isActive()) {
            return output;
        }
    }

    return nullptr;
}

void OutputManager::switchPrimaryOutput(LogicalOutput *from,
                                        LogicalOutput *to,
                                        const QList<SurfaceWrapper *> &surfaces)
{
    if (!m_rootContainer || !to) {
        return;
    }

    setPrimaryOutput(to);
    m_rootContainer->moveSurfacesToOutput(surfaces, to, from);
}

void OutputManager::onScreenAdded(LogicalOutput *output, const QList<SurfaceWrapper *> &surfaces)
{
    if (output->getOutputId() == m_config->singleOutputId()) {
        restoreConfiguredSingleOutput(surfaces);
        return;
    }

    if (!output->isActive())
        return;

    auto *primary = m_rootContainer->primaryOutput();
    if (output->getOutputId() == m_config->primaryOutputId()
        || (primary && primary->sourceHead() && !primary->sourceHead()->active())) {
        setPrimaryOutput(output);
    }
}

bool OutputManager::onScreenRemoved(LogicalOutput *output,
                                    const QList<SurfaceWrapper *> &surfaces)
{
    if (!output || !m_rootContainer) {
        return false;
    }

    if (output->getOutputId() == m_config->singleOutputId()) {
        return true;
    }

    // Windows of the removed screen move to the primary that is left. This must not
    // depend on whether the removed screen was the primary: with other outputs still
    // around, the primary has already moved to one of them and the windows have to
    // follow it, or they end up outside every visible screen.
    if (auto *primaryOutput = m_rootContainer->primaryOutput()) {
        m_rootContainer->moveSurfacesToOutput(surfaces, primaryOutput, output);
    }
    return false;
}

void OutputManager::onScreenDisabled(LogicalOutput *output,
                                     const QList<SurfaceWrapper *> &surfaces)
{
    if (!output || !m_rootContainer) {
        return;
    }

    const bool isCurrentPrimary = (m_rootContainer->primaryOutput() == output);

    if (isCurrentPrimary && !m_rootContainer->outputs().isEmpty()) {
        if (auto *nextPrimary = findFirstAvailableOutput(output)) {
            switchPrimaryOutput(output, nextPrimary, surfaces);
        }
    } else if (!isCurrentPrimary) {
        if (auto *primaryOutput = m_rootContainer->primaryOutput()) {
            m_rootContainer->moveSurfacesToOutput(surfaces, primaryOutput, output);
        }
    }

    notifyOutputGroupsChanged();
}

void OutputManager::onScreenEnabled(LogicalOutput *output)
{
    if (m_mode == Mode::Extension && outputMatchesId(output, m_config->primaryOutputId())
        && m_rootContainer->primaryOutput() != output) {
        setPrimaryOutput(output);
    }
}
