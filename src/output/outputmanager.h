// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <QObject>
#include <QPointer>
#include <QPoint>
#include <QList>
#include <QHash>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>

#include "modules/output-group/outputgroupmanagerinterfacev1.h"

#include <woutputmanagerv1.h>
#include <woutputhelper.h>
#include <wglobal.h>

#include <memory>
#include <optional>

Q_MOC_INCLUDE("output/outputhead.h")

class LogicalOutput;
class OutputHead;
class OutputConfig;
class OutputGroupManagerInterfaceV1;
class PlacementTracker;
class RootSurfaceContainer;
class SessionManager;
class SurfaceWrapper;
class TreelandConfig;
class Session;
class WallpaperManager;
class Workspace;
struct wlr_output;
struct wlr_gamma_control_manager_v1;
struct wlr_gamma_control_manager_v1_set_gamma_event;
struct wlr_output_power_manager_v1;
struct wlr_output_power_v1_set_mode_event;

WAYLIB_SERVER_BEGIN_NAMESPACE
class WOutput;
class WBackend;
class WInputDevice;
class WListenerOwner;
class WOutputRenderWindow;
class WOutputViewport;
class WXdgOutputManager;
WAYLIB_SERVER_END_NAMESPACE

class OutputManager
    : public QObject
    , public OutputGroupHost
{
    Q_OBJECT
public:
    enum class Mode
    {
        Extension,
        Copy
    };

    explicit OutputManager(RootSurfaceContainer *rootContainer,
                           TreelandConfig *config,
                           WAYLIB_SERVER_NAMESPACE::WOutputRenderWindow *renderWindow,
                           QObject *parent = nullptr);
    ~OutputManager() override;

    QList<LogicalOutput *> activeLayoutOutputs() const;
    QString outputLayoutId() const;
    bool configurationPending() const { return m_pendingOutputConfig.config != nullptr; }

    Mode mode() const;
    // The cursor placement belongs to the startup: before the initial output scan
    // finishes the primary output is only the first one reported, not the
    // configured one.
    bool initialOutputScanFinished() const { return m_initialOutputScanFinished; }
    void bindInputDevice(WAYLIB_SERVER_NAMESPACE::WInputDevice *device,
                         WAYLIB_SERVER_NAMESPACE::WOutput *suggestedOutput = nullptr);
    void setBackend(WAYLIB_SERVER_NAMESPACE::WBackend *backend);
    void setOutputGroupInterface(OutputGroupManagerInterfaceV1 *interface);
    void setGammaControlManager(wlr_gamma_control_manager_v1 *manager);
    void setOutputPowerManager(wlr_output_power_manager_v1 *manager);
    void setXdgOutputManagers(WAYLIB_SERVER_NAMESPACE::WXdgOutputManager *manager,
                              WAYLIB_SERVER_NAMESPACE::WXdgOutputManager *xwaylandManager,
                              SessionManager *sessionManager);
    WAYLIB_SERVER_NAMESPACE::WXdgOutputManager *xwaylandOutputManager() const;

    QList<SurfaceWrapper *> workspaceSurfaces(LogicalOutput *filterOutput = nullptr) const;
    LogicalOutput *outputFor(WAYLIB_SERVER_NAMESPACE::WOutput *output) const;
    LogicalOutput *outputAtCursor() const;
    void setPrimaryOutput(LogicalOutput *output, bool updateDconfig = false);
    const QList<LogicalOutput *> &outputs() const;
    void requestAdditionalOutputs();
    void applyMode(Mode mode);
    void wakePoweredOffOutputs();

    void backendStarted();

    // OutputGroupHost
    bool isOutputAvailable(const QString &uuid) const override;
    QList<OutputGroupMemberInfo> outputGroupMembers() const override;
    void writeOutputGroupMembership(const QString &uuid,
                                    const QString &groupName,
                                    qlonglong joinTime,
                                    qlonglong lastSetSourceTime) override;
    void applyOutputGroups() override;

    OutputHead *outputHeadByUuid(const QString &uuid) const;
    void setPrimaryHead(OutputHead *head);
    LogicalOutput *findOutputByUuid(const QString &uuid) const;
Q_SIGNALS:
    void modeChanged();
    void outputsChanged();
    void configurationChanged();
    void displayModeFailed(OutputHead *head);

private Q_SLOTS:
    void continueOutputAdded();

private:
    friend class SessionOutputChannel;
    void selectSession(Session *session);
    void setScale(WAYLIB_SERVER_NAMESPACE::WOutput *output, qreal scale);
    void testOrApplyConfiguration(WAYLIB_SERVER_NAMESPACE::WOutputManagerV1 *protocol,
                                  wlr_output_configuration_v1 *config, bool onlyTest);

    void setGamma(wlr_gamma_control_manager_v1_set_gamma_event *event);
    void setPowerMode(wlr_output_power_v1_set_mode_event *event);
    void outputAdded(WAYLIB_SERVER_NAMESPACE::WOutput *output);
    void outputRemoved(WAYLIB_SERVER_NAMESPACE::WOutput *output);
    void processOutputAdded(WAYLIB_SERVER_NAMESPACE::WOutput *output);
    void onScreenAdded(LogicalOutput *output, const QList<SurfaceWrapper *> &surfaces);
    bool onScreenRemoved(LogicalOutput *output, const QList<SurfaceWrapper *> &surfaces);
    void onScreenDisabled(LogicalOutput *output, const QList<SurfaceWrapper *> &surfaces);
    void onScreenEnabled(LogicalOutput *output);

    bool restoreConfiguredSingleOutput(const QList<SurfaceWrapper *> &surfaces, bool updatePrimaryOutputConfig = false);
    void storeSingleOutputConfig();
    void clearSingleOutputConfig();

    using ChangedOutputs = QList<QPointer<LogicalOutput>>;
    void reconcileOutputGroups();
    struct DesktopTarget
    {
        OutputHead *source;
        QList<OutputHead *> members;
        LogicalOutput *desktop = nullptr;
    };
    struct RetiringDesktop
    {
        LogicalOutput *desktop;
        OutputHead *previousSource;
    };
    struct DesktopPlan
    {
        QStringList groupSources;
        QList<DesktopTarget> changes;
        QList<RetiringDesktop> retiring;
    };
    DesktopPlan planDesktops(const QList<OutputGroupRuntime> &groups) const;
    void prepareDesktops(const DesktopPlan &plan);
    ChangedOutputs applyDesktops(const DesktopPlan &plan);
    void retireDesktops(const DesktopPlan &plan);
    LogicalOutput *createIndependentDesktop(OutputHead *head);
    void syncOutputLayout(const QStringList &desiredSources,
                          const ChangedOutputs &changed);
    void restorePrimaryOutput(const QStringList &desiredSources);
    void notifyOutputGroupsChanged();
    void refreshInputMappings();
    void applyInputMapping(WAYLIB_SERVER_NAMESPACE::WInputDevice *device,
                           WAYLIB_SERVER_NAMESPACE::WOutput *suggestedOutput) const;

    OutputHead *createHead(WAYLIB_SERVER_NAMESPACE::WOutput *output);
    LogicalOutput *createNormalOutput(OutputHead *head);
    OutputHead *outputHeadFor(WAYLIB_SERVER_NAMESPACE::WOutput *output) const;
    OutputHead *outputHeadById(const QString &id) const;
    QList<OutputHead *> outputHeads() const;
    void registerOutput(LogicalOutput *output, bool addToLayout);
    LogicalOutput *createAndRegisterNormalOutput(WAYLIB_SERVER_NAMESPACE::WOutput *output,
                                          bool disabledForSingleOutput,
                                          bool deferEnable = false);
    OutputHead *createAndRegisterMirrorOutput(WAYLIB_SERVER_NAMESPACE::WOutput *output,
                                              LogicalOutput *source);
    void connectOutputSignals(WAYLIB_SERVER_NAMESPACE::WOutput *output);
    OutputGroupMemberInfo memberInfoFor(OutputConfig *config) const;
    void updateModeFromGroups(const QList<OutputGroupRuntime> &groups);
    bool ensureInRootContainer(LogicalOutput *output);
    // Moves the primary output off `output` when it is the current primary.
    // Must run before the per-output surface containers of `output` are torn down.
    void movePrimaryOutputAwayFrom(const LogicalOutput *output);
    void removeFromRootContainer(LogicalOutput *output);
    void removeFromRootContainer(WAYLIB_SERVER_NAMESPACE::WOutput *output);
    void removeHeadFromLayout(WAYLIB_SERVER_NAMESPACE::WOutput *output);
    void destroyLogicalOutput(LogicalOutput *output, LogicalOutput *surfaceTarget = nullptr);
    WAYLIB_SERVER_NAMESPACE::WOutputViewport *ownOutputViewport(
        WAYLIB_SERVER_NAMESPACE::WOutput *output) const;
    void moveSurfaces(const QList<SurfaceWrapper *> &surfaces,
                      LogicalOutput *targetOutput,
                      LogicalOutput *sourceOutput);
    void saveCurrentConfig(LogicalOutput *output);
    void saveIndependentPosition(LogicalOutput *output, OutputConfig *config) const;
    void publishOutput(LogicalOutput *outputObject);
    void restoreOutputConfig(WAYLIB_SERVER_NAMESPACE::WOutput *output,
                             LogicalOutput *outputObject);
    void restoreExtensionOutput(LogicalOutput *outputObject);
    void scheduleGeometryUpdate();
    void flushGeometryUpdate();
    void syncDesktopGeometries();
    void applyNormalizedLayout(
        const QHash<WAYLIB_SERVER_NAMESPACE::WOutput *, QPoint> &basePositions = {});
    void scheduleOutputCommit(qsizetype index);
    void handleOutputCommit(wlr_output_configuration_v1 *config,
                            quint64 generation,
                            qsizetype index,
                            bool success,
                            WAYLIB_SERVER_NAMESPACE::WOutputHelper::ExtraState state);
    LogicalOutput *findOutputById(const QString &id) const;
    void allowNonDrmOutputAutoChangeMode(WAYLIB_SERVER_NAMESPACE::WOutput *output);
    void restoreExtensionModeFromConfig();
    void finishInitialOutputScanIfReady();
    LogicalOutput *findFirstAvailableOutput(LogicalOutput *excludeOutput) const;
    void switchPrimaryOutput(LogicalOutput *from, LogicalOutput *to, const QList<SurfaceWrapper *> &surfaces);
    RootSurfaceContainer *m_rootContainer = nullptr;
    TreelandConfig *const m_config;
    QPointer<Session> m_session;
    quint64 m_sessionGeneration = 0;
    WAYLIB_SERVER_NAMESPACE::WOutputRenderWindow *m_renderWindow = nullptr;
    WAYLIB_SERVER_NAMESPACE::WBackend *m_backend = nullptr;
    WAYLIB_SERVER_NAMESPACE::WXdgOutputManager *m_xwaylandOutputManager = nullptr;
    OutputGroupManagerInterfaceV1 *m_outputGroupManager = nullptr;
    WAYLIB_SERVER_NAMESPACE::WListenerOwner m_gammaControlListenerOwner;
    WAYLIB_SERVER_NAMESPACE::WListenerOwner m_outputPowerListenerOwner;
    WAYLIB_SERVER_NAMESPACE::WListenerOwner m_outputStateListenerOwner;
    Mode m_mode = Mode::Extension;
    // Name of the group created by the menu bar copy-mode toggle, so the
    // toggle only dissolves its own group.
    QString m_menuBarGroupName;
    bool m_applyingOutputGroups = false;
    // A group re-apply was requested while an output-management apply was in
    // flight; it runs once the last commit job finished.
    bool m_groupsDirty = false;
    // Synchronous view of the output group membership. The generated DConfig
    // wrappers update their cached value immediately on a setter, but the
    // worker thread echoes the stored value back with a queued call that can
    // land out of order and rewind the cache to an older value. Every write
    // goes through here too, so reads observe the last write without waiting
    // for that echo.
    QHash<QString, OutputGroupMemberInfo> m_groupMembership;
    QHash<WAYLIB_SERVER_NAMESPACE::WInputDevice *,
          QPointer<WAYLIB_SERVER_NAMESPACE::WOutput>> m_inputMappings;
    QList<OutputHead *> m_heads;
    QList<LogicalOutput *> m_outputs;
    QPoint m_layoutOrigin;
    bool m_geometryUpdatePending = false;
    QPointer<OutputHead> m_primaryHead;
    QHash<QString, QPointer<LogicalOutput>> m_groupOutputs;
    QList<WAYLIB_SERVER_NAMESPACE::WOutput *> m_initialOutputs;
    QMap<WAYLIB_SERVER_NAMESPACE::WOutput *, OutputConfig *> m_pendingOutputs;
    bool m_backendStartFinished = false;
    bool m_initialOutputScanFinished = false;
    bool m_finishingInitialScan = false;

    class PlacementInhibitor
    {
    public:
        explicit PlacementInhibitor(OutputManager *owner);
        PlacementInhibitor(const PlacementInhibitor &) = delete;
        PlacementInhibitor &operator=(const PlacementInhibitor &) = delete;
        PlacementInhibitor(PlacementInhibitor &&other) noexcept;
        PlacementInhibitor &operator=(PlacementInhibitor &&other) noexcept;
        ~PlacementInhibitor();

        void release();

    private:
        QPointer<OutputManager> m_owner;
    };

    std::unique_ptr<PlacementTracker> m_placementTracker;

    struct HeadCommit
    {
        QPointer<OutputHead> head;
        QPointer<WAYLIB_SERVER_NAMESPACE::WOutputHelper> helper;
        WAYLIB_SERVER_NAMESPACE::WOutputHelper::ExtraState requested;
        WAYLIB_SERVER_NAMESPACE::WOutputState previous {};
        bool mirrorModeChanged = false;
        bool mirrorScaleChanged = false;
        bool wasActive = false;
        bool committed = false;
        bool applied = false;
    };
    bool prepareOutputCommits(const QList<WAYLIB_SERVER_NAMESPACE::WOutputState> &states,
                              QList<HeadCommit> &commits) const;
    static bool stageOutputCommits(const QList<HeadCommit> &commits);
    void restoreCommittedHeads();

    struct PendingOutputConfig
    {
        wlr_output_configuration_v1 *config = nullptr;
        QPointer<WAYLIB_SERVER_NAMESPACE::WOutputManagerV1> protocol;
        QPointer<Session> owner;
        QList<WAYLIB_SERVER_NAMESPACE::WOutputState> states;
        QList<HeadCommit> commits;
        QHash<WAYLIB_SERVER_NAMESPACE::WOutput *, QPoint> basePositions;
        qsizetype pendingCommits = 0;
        bool allSuccess = true;
        std::optional<PlacementInhibitor> placementInhibitor;
    };
    PendingOutputConfig m_pendingOutputConfig;

    // The single exit of an apply: answers the client and stores the applied
    // state. Every path that ends a pending configuration goes through here.
    void answerPendingConfiguration(bool ok);
};
