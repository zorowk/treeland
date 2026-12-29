// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "../headlessclientdriver.h"
#include "core/rootsurfacecontainer.h"
#include "core/treeland.h"
#include "core/waylandserver.h"
#include "dconfig/dconfigmanager.h"
#include "dconfig/outputconfigext.h"
#include "modules/output-group/outputgroupmanagerinterfacev1.h"
#include "output/logicaloutput.h"
#include "output/outputmanager.h"
#include "outputconfig.hpp"
#include "server-bridge.h"
#include "session/session.h"
#include "session/sessionoutputchannel.h"
#include "session/sessionmanager.h"
#include "session/sessionoutputmanager.h"
#include "test-dconfig-service.h"
#include "test-environment.h"
#include "treelandconfig.hpp"

#include <wsocket.h>
#include <wbackend.h>
#include <wcursor.h>
#include <winputdevice.h>
#include <wseat.h>
#include <woutput.h>
#include <woutputitem.h>
#include <woutputlayer.h>
#include <woutputlayout.h>
#include <woutputrenderwindow.h>
#include <wquicktextureproxy.h>
#include <wscopedvalue.h>
#include <wscoplistener.h>
#include <wsurface.h>
#include <wlr_all.h>

#include <QAbstractItemModel>
#include <QCoreApplication>
#include <QDateTime>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QEventLoop>
#include <QList>
#include <QMetaObject>
#include <QPainter>
#include <QPointer>
#include <QQuickPaintedItem>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QThread>
#include <QTimer>
#include <QtTest>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>

using namespace std::chrono_literals;

namespace {

constexpr const char *kStartupGroupName = "output-group-startup-1";
constexpr const char *kUuid1 = "11111111-1111-1111-1111-111111111111";
constexpr const char *kUuid2 = "22222222-2222-2222-2222-222222222222";
constexpr const char *kUuid3 = "33333333-3333-3333-3333-333333333333";
constexpr const char *kUuid5 = "55555555-5555-5555-5555-555555555555";

struct NextOutputIdentity
{
    QByteArray model;
    QByteArray serial;
    wl_listener listener {};
    bool installed = false;
};

NextOutputIdentity g_nextIdentity;

void onHeadlessNewOutput(wl_listener *listener, void *data)
{
    Q_UNUSED(listener);
    auto *wlrOut = static_cast<wlr_output *>(data);
    if (!wlrOut)
        return;

    if (!g_nextIdentity.model.isEmpty()) {
        std::free(wlrOut->model);
        wlrOut->model = strdup(g_nextIdentity.model.constData());
    }
    if (!g_nextIdentity.serial.isEmpty()) {
        std::free(wlrOut->serial);
        wlrOut->serial = strdup(g_nextIdentity.serial.constData());
    }
}

void installHeadlessIdentityHook(WBackend *backend)
{
    if (g_nextIdentity.installed || !backend)
        return;

    wlr_backend *headless = nullptr;
    wlr_multi_for_each_backend(
        backend->handle(),
        [](wlr_backend *sub, void *data) {
            if (wlr_backend_is_headless(sub))
                *static_cast<wlr_backend **>(data) = sub;
        },
        &headless);
    if (!headless)
        return;

    g_nextIdentity.listener.notify = onHeadlessNewOutput;
    // Insert at the head of listener_list so model/serial are set before
    // wlr_multi_backend forwards new_output to WBackend::outputAdded().
    wl_list_insert(&headless->events.new_output.listener_list, &g_nextIdentity.listener.link);
    g_nextIdentity.installed = true;
}

// Writes a value to the DConfig service directly, so a config wrapper later
// created for the same output loads it as an already stored value.
bool storeOutputServiceValue(const QString &outputId, const QString &key, const QVariant &value)
{
    QDBusMessage request = QDBusMessage::createMethodCall(
        QStringLiteral("org.desktopspec.ConfigManager"),
        QStringLiteral("/"),
        QStringLiteral("org.desktopspec.ConfigManager"),
        QStringLiteral("acquireManager"));
    request.setArguments({ QStringLiteral("org.deepin.dde.treeland"),
                           QStringLiteral("org.deepin.dde.treeland.output"),
                           QStringLiteral("/") + outputId });
    const QDBusMessage reply = QDBusConnection::systemBus().call(request);
    const QString path = reply.arguments().value(0).value<QDBusObjectPath>().path();
    if (path.isEmpty())
        return false;

    QDBusInterface manager(QStringLiteral("org.desktopspec.ConfigManager"),
                           path,
                           QStringLiteral("org.desktopspec.ConfigManager.Manager"),
                           QDBusConnection::systemBus());
    if (!manager.isValid())
        return false;
    const QDBusMessage stored = manager.call(QStringLiteral("setValue"),
                                             key,
                                             QVariant::fromValue(QDBusVariant(value)));
    return stored.type() != QDBusMessage::ErrorMessage;
}

template<typename ConfigType>
bool waitForConfigReady(ConfigType *config)
{
    if (!config)
        return false;
    if (config->isInitializeSucceeded())
        return true;
    if (config->isInitializeFailed())
        return false;

    QEventLoop loop;
    bool ok = false;
    QObject::connect(config,
                     &ConfigType::configInitializeSucceed,
                     &loop,
                     [&ok, &loop](auto *) {
                         ok = true;
                         loop.quit();
                     },
                     Qt::SingleShotConnection);
    QObject::connect(config,
                     &ConfigType::configInitializeFailed,
                     &loop,
                     [&ok, &loop]() {
                         ok = false;
                         loop.quit();
                     },
                     Qt::SingleShotConnection);
    QTimer::singleShot(10000, &loop, &QEventLoop::quit);
    loop.exec();
    return ok;
}

template<typename ConfigType>
void flushConfig(ConfigType *config)
{
    if (!config || !config->config())
        return;
    if (config->config()->thread() != QThread::currentThread()) {
        auto *raw = config->config();
        // Wait for queued setValue() RPCs and perform a follow-up synchronous
        // D-Bus roundtrip so any valueChanged echoes are queued on
        // DConfig::globalThread() before the second barrier drains them.
        QMetaObject::invokeMethod(raw, [raw] { (void)raw->keyList(); }, Qt::BlockingQueuedConnection);
        QMetaObject::invokeMethod(raw, [] {}, Qt::BlockingQueuedConnection);
    }
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

// Single-output mode can only be exercised race-free as a startup input: a
// live DConfig setValue() has no ack, so the daemon's asynchronous echo of
// the previous value can briefly overwrite the local cache right after the
// write, and an assertion made immediately afterwards can read that stale
// value. See main() below, which seeds globalConfig's singleOutputId before
// the compositor starts when this is set.
bool singleOutputStartupSeeded()
{
    return qgetenv("TREELAND_TEST_SINGLE_OUTPUT_STARTUP") == "1";
}

} // namespace

class OutputStartupTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        auto *server = WaylandServer::instance();
        QVERIFY(server);
        auto *outputManager = server->outputHardware();
        QVERIFY(outputManager);
        installHeadlessIdentityHook(server->backend());
        if (singleOutputStartupSeeded()) {
            QTRY_VERIFY_WITH_TIMEOUT(outputManager->initialOutputScanFinished()
                                         && outputManager->outputs().size() == 2, 20s);
            return;
        }
        QTRY_VERIFY_WITH_TIMEOUT(outputManager->initialOutputScanFinished()
                                     && outputManager->outputs().size() == 1
                                     && outputManager->outputs().first()->heads().size() == 2,
                                 20s);

        // The persisted mirror starts rotated even without a saved timing.
        auto *mirror = outputManager->outputHeadByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(mirror && mirror->isMirror() && mirror->outputItem() && mirror->screenViewport());
        auto *panel = mirror->output();
        QCOMPARE(panel->orientation(), WOutput::R90);
        QCOMPARE(panel->transformedSize(), panel->size().transposed());
        QCOMPARE(mirror->screenViewport()->rotation(), 90.0);
        QCOMPARE(mirror->outputItem()->size(), QSizeF(panel->size().transposed()) / panel->scale());
        QVERIFY(mirror->contentRect().y() > 0);

        // Later tests use landscape panels. A live rotation must supersede
        // the startup transform even before the persisted setting changes.
        WOutputStateGuard normal;
        wlr_output_state_set_transform(normal.get(), WL_OUTPUT_TRANSFORM_NORMAL);
        QVERIFY(mirror->commitConfiguration(normal.get(), true));
        QCOMPARE(mirror->applyMirrorDisplayMode(), OutputHead::ModeResult::Unchanged);
        QCOMPARE(panel->orientation(), WOutput::Normal);
        QCOMPARE(mirror->screenViewport()->rotation(), 0.0);
        mirror->config()->setTransform(WL_OUTPUT_TRANSFORM_NORMAL);
        flushConfig(mirror->config());
    }

    void init()
    {
        auto *server = WaylandServer::instance();
        QVERIFY(server && server->outputHardware());
        // Only the first case starts mirrored. Cleanup dissolves all groups.
        QVERIFY(server->outputHardware()->findOutputByUuid(QString::fromLatin1(kUuid1)));
        QVERIFY(server->outputHardware()->findOutputByUuid(QString::fromLatin1(kUuid2)));
    }

    void cleanup()
    {
        auto *server = WaylandServer::instance();
        if (!server)
            return;
        // The seeded run executes exactly one case per process and the
        // process exits right after, so there is nothing shared left to
        // reset.
        if (singleOutputStartupSeeded())
            return;
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);

        for (const auto &wout : std::as_const(m_extraWOutputs)) {
            if (wout && wout->handle())
                wlr_output_destroy(wout->handle());
        }
        m_extraWOutputs.clear();

        server->globalConfig()->setSingleOutputId(QString());
        server->globalConfig()->setPrimaryOutputId(QString());

        if (groupManager && outputManager) {
            const auto groups = groupManager->effectiveGroups();
            for (const auto &group : groups)
                groupManager->dissolveGroup(group.name);
            QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        }

        if (outputManager && layout) {
            QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), 2, 10s);
            for (LogicalOutput *output : std::as_const(outputManager->outputs())) {
                if (!output || !output->output())
                    continue;
                if (!output->isActive())
                    output->enable();
                else if (!output->output()->isEnabled())
                    output->sourceHead()->setPower(true);
                if (!layout->outputs().contains(output->output()))
                    layout->autoAdd(output->output());
            }
        }

        flushConfig(server->globalConfig());
    }

    void startupPersistedCopyModeCreatesMirrorDirectly()
    {
        auto *server = WaylandServer::instance();
        QVERIFY(server);
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        QVERIFY(layout);

        QCOMPARE(outputManager->outputs().size(), 1);
        LogicalOutput *out1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        LogicalOutput *out2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(out1 && out1->output());
        QVERIFY(out2 == out1);
        QCOMPARE(out1->heads().size(), 2);
        QCOMPARE(out1->mirrorHeads().size(), 1);
        OutputHead *sourceHead = out1->sourceHead();
        OutputHead *mirrorHead = out1->mirrorHeads().first();
        QVERIFY(sourceHead && mirrorHead);
        QCOMPARE(sourceHead->getOutputId(), QStringLiteral("HEADLESS-1"));
        QCOMPARE(mirrorHead->getOutputId(), QStringLiteral("HEADLESS-2"));
        QCOMPARE(mirrorHead->mirrorSource(), sourceHead);
        QVERIFY(layout->outputs().contains(sourceHead->output()));
        QVERIFY(!layout->outputs().contains(mirrorHead->output()));
        QCOMPARE(root->primaryOutput(), out1);
        QCOMPARE(outputManager->mode(), OutputManager::Mode::Copy);

        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groupManager);
        const auto groups = groupManager->effectiveGroups();
        QCOMPARE(groups.size(), 1);
        QCOMPARE(groups.first().name, QString::fromLatin1(kStartupGroupName));
        QCOMPARE(groups.first().sourceUuid, QString::fromLatin1(kUuid1));
        QCOMPARE(groups.first().mirrorUuids, QStringList { QString::fromLatin1(kUuid2) });

        const QRectF desktop = out1->geometry();
        QVERIFY(!desktop.isEmpty());
        QCOMPARE(out1->rect(), QRectF(QPointF(), desktop.size()));
        QSignalSpy geometry(out1, &LogicalOutput::geometryChanged);
        QSignalSpy arranged(out1, &LogicalOutput::surfacesArranged);

        // A presentation can resize before its backend commit or be discarded.
        sourceHead->applyGeometry({ 1500, 1000 }, WOutput::R90, 1.25);
        QCOMPARE(sourceHead->outputItem()->size(), QSizeF(800, 1200));
        QCOMPARE(out1->geometry(), desktop);
        sourceHead->applyPendingGeometry();

        auto *panel = mirrorHead->output();
        WOutputStateGuard previous;
        wlr_output_state_set_custom_mode(previous.get(), panel->size().width(),
                                         panel->size().height(), panel->handle()->refresh);
        wlr_output_state_set_transform(previous.get(), panel->handle()->transform);
        wlr_output_state_set_scale(previous.get(), panel->scale());
        WOutputStateGuard mirror;
        wlr_output_state_set_custom_mode(mirror.get(), 1280, 1024, 0);
        wlr_output_state_set_transform(mirror.get(), WL_OUTPUT_TRANSFORM_90);
        wlr_output_state_set_scale(mirror.get(), 1.25f);
        QVERIFY(mirrorHead->commitConfiguration(mirror.get(), true));
        QCoreApplication::sendPostedEvents(outputManager, QEvent::MetaCall);
        QCOMPARE(mirrorHead->outputItem()->size(), QSizeF(819.2, 1024));
        QCOMPARE(mirrorHead->frameSize(), sourceHead->output()->size());
        QCOMPARE(mirrorHead->outputItem()->property("sourcePixelSize").toSize(),
                 mirrorHead->frameSize());
        QCOMPARE(mirrorHead->outputItem()->property("bounds").toRectF(), mirrorHead->contentRect());
        QCOMPARE(sourceHead->contentRect(), QRectF(0, 0, 1, 1));
        QVERIFY(mirrorHead->commitConfiguration(previous.get(), true));
        QCoreApplication::sendPostedEvents(outputManager, QEvent::MetaCall);
        QCOMPARE(out1->geometry(), desktop);
        QVERIFY(geometry.isEmpty());
        QVERIFY(arranged.isEmpty());
    }

#ifndef DISABLE_DDM
    void greeterUsesOutputItem()
    {
        auto *server = WaylandServer::instance();
        QTRY_VERIFY_WITH_TIMEOUT(server->isLockScreenAvailable(), 5s);

        auto *root = server->rootSurfaceContainer();
        auto *output = root->primaryOutput();
        QVERIFY(output);
        auto *outputItem = output->outputItem();
        QVERIFY(outputItem);

        QCOMPARE(root->property("primaryOutput").value<QObject *>(), output);
        QCOMPARE(root->property("outputLayout").value<QObject *>(), root->outputLayout());
        QCOMPARE(output->property("outputItem").value<QObject *>(), outputItem);

        auto *container = root->findChild<QQuickItem *>(QStringLiteral("LockScreenContainer"));
        QVERIFY(container);
        const auto items = container->childItems();
        const auto greeter = std::ranges::find_if(items, [output](QQuickItem *item) {
            return item->property("output").value<QObject *>() == output->output();
        });
        QVERIFY(greeter != items.end());
        QCOMPARE((*greeter)->property("outputItem").value<QObject *>(), outputItem);
        QVERIFY(!(*greeter)->size().isEmpty());
        QCOMPARE((*greeter)->size(), outputItem->size());
    }
#endif

    void storedUuidIsKeptWhenTheConfigIsNotReadyYet()
    {
        const QString outputId = QStringLiteral("StartupStoredSN-ST");
        const QString storedUuid = QStringLiteral("88888888-8888-8888-8888-888888888888");
        // Store the identity before the output appears, so the config wrapper is
        // created by outputAdded() and starts uninitialized.
        QVERIFY(storeOutputServiceValue(outputId, QStringLiteral("uuid"), storedUuid));

        auto *server = WaylandServer::instance();
        QVERIFY(server);
        auto *outputManager = server->outputHardware();
        auto *configManager = DConfigManager::instance();
        QVERIFY(outputManager && configManager);

        WOutput *wout = addHeadlessOutputWithIdentity("StartupStored", "SN-ST");
        QVERIFY(wout);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), 3, 10s);

        auto *cfg = configManager->outputConfig(outputId);
        QVERIFY(waitForConfigReady(cfg));
        QCOMPARE(cfg->uuid(), storedUuid);
        QVERIFY(outputManager->findOutputByUuid(storedUuid));
    }

    void mirrorKeepsRenderingDuringSourceDpms()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *groups = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groups);
        const auto first = QString::fromLatin1(kUuid1);
        const auto second = QString::fromLatin1(kUuid2);
        auto *source = hardware->outputHeadByUuid(first);
        auto *viewer = hardware->outputHeadByUuid(second);
        QVERIFY(source && viewer);
        if (!viewer->isMirror())
            QVERIFY(!groups->createGroup(first, { second }).isEmpty());
        QCOMPARE(viewer->mirrorSource(), source);
        auto *desktop = source->logicalOutput();
        const auto geometry = desktop->geometry();
        const auto restorePower = qScopeGuard([source, viewer] {
            source->setPower(true);
            viewer->setPower(true);
        });

        // Read the actual headless scanout. A viewer committing the same stale
        // texture on every frame must not satisfy this test.
        struct Sample {
            int green = -1;
            void read(wlr_output_event_commit *event)
            {
                auto *buffer = event->state->buffer;
                void *data = nullptr;
                uint32_t format = 0;
                size_t stride = 0;
                if (!buffer || !wlr_buffer_begin_data_ptr_access(
                        buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride))
                    return;
                const auto *row = static_cast<const uchar *>(data) + stride * (buffer->height / 4);
                green = qGreen(reinterpret_cast<const QRgb *>(row)[buffer->width / 4]);
                wlr_buffer_end_data_ptr_access(buffer);
            }
        } sample;
        WScopedListener listener;
        listener.init(&viewer->output()->handle()->events.commit, &sample, &Sample::read);
        class Marker final : public QQuickPaintedItem
        {
        public:
            using QQuickPaintedItem::QQuickPaintedItem;
            void paint(QPainter *painter) override { painter->fillRect(boundingRect(), color); }
            QColor color = Qt::green;
        } marker(server->rootSurfaceContainer());
        marker.setPosition(geometry.topLeft());
        marker.setSize(geometry.size() / 2);
        // Drain any state-only commit left by group creation before sampling.
        source->screenViewport()->render(true);
        viewer->screenViewport()->render(true);
        server->window()->update(viewer->screenViewport());
        QTRY_COMPARE_WITH_TIMEOUT(sample.green, 255, 3s);
        QVERIFY(source->setPower(false));
        groups->notifyOutputAvailabilityChanged();
        const auto sequence = source->output()->handle()->commit_seq;
        for (auto color : { Qt::red, Qt::green }) {
            marker.color = color;
            marker.update();
            QTRY_COMPARE_WITH_TIMEOUT(sample.green, marker.color.green(), 3s);
        }
        // A newly mapped surface must also receive callbacks from the lit head.
        const auto session = server->sessionManager()->globalSession();
        HeadlessClientDriver client(session->socket()->fullServerName().toUtf8());
        QVERIFY(client.start());
        auto *window = createMappedWindow(client, 80, 60);
        QVERIFY(window && window->surface());
        QTRY_COMPARE_WITH_TIMEOUT(window->surface()->framePacingOutput(), viewer->output(), 3s);
        QSignalSpy frames(viewer->output(), &WOutput::bufferCommitted);
        source->output()->scheduleFrame();
        QTRY_VERIFY_WITH_TIMEOUT(!frames.isEmpty(), 3s);
        QCOMPARE(source->output()->handle()->commit_seq, sequence);
        QVERIFY(!source->output()->isEnabled());
        QCOMPARE(desktop->sourceHead(), source);
        QCOMPARE(desktop->geometry(), geometry);
        QVERIFY(viewer->setPower(false));
        marker.color = Qt::red;
        marker.update();
        QVERIFY(viewer->setPower(true));
        QTRY_COMPARE_WITH_TIMEOUT(sample.green, 0, 3s);
        QVERIFY(source->setPower(true));
        QCOMPARE(window->surface()->framePacingOutput(), source->output());
        marker.color = Qt::green;
        marker.update();
        QTRY_COMPARE_WITH_TIMEOUT(sample.green, 255, 3s);
    }

    void absoluteInputFollowsPhysicalPanel()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *seat = server->seat();
        auto *groups = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groups && seat && seat->cursor());
        QVERIFY(!groups->createGroup(QString::fromLatin1(kUuid1),
                                     { QString::fromLatin1(kUuid2) }).isEmpty());

        auto *frame = addHeadlessOutputWithIdentity("Input", "SN-F");
        auto *panel = addHeadlessOutputWithIdentity("Input", "SN-P", 1280, 1024);
        QVERIFY(frame && panel);
        QTRY_VERIFY_WITH_TIMEOUT(hardware->outputFor(frame) && hardware->outputFor(panel), 5s);
        const auto frameId = hardware->outputFor(frame)->uuid();
        const auto panelId = hardware->outputFor(panel)->uuid();
        auto *head = hardware->outputHeadByUuid(panelId);
        QVERIFY(head && head->output() == panel);

        wlr_pointer physical;
        wlr_pointer remote;
        wlr_pointer_init(&physical, nullptr, "panel-pointer");
        wlr_pointer_init(&remote, nullptr, "remote-pointer");
        const auto finish = qScopeGuard([&] {
            wlr_pointer_finish(&remote);
            wlr_pointer_finish(&physical);
        });
        physical.output_name = strdup(panel->handle()->name);
        WInputDevice device(&physical.base);
        WInputDevice pointer(&remote.base, true);
        seat->attachInputDevice(&device);
        seat->attachInputDevice(&pointer);
        hardware->bindInputDevice(&device);
        const QPointF bar(0.5, 100.0 / 1024);
        QCOMPARE(device.mapAbsolute(bar), bar);
        const auto name = groups->createGroup(frameId, { panelId });
        QVERIFY(!name.isEmpty());
        QCOMPARE(hardware->mode(), OutputManager::Mode::Copy);
        QCOMPARE(device.mapAbsolute(bar).y(), -52.0 / 720);
        QCOMPARE(pointer.mapAbsolute(bar), bar);

        // Geometry remains outside while wlroots clamps the actual cursor.
        wlr_pointer_motion_absolute_event motion { &physical, 1, bar.x(), bar.y() };
        wl_signal_emit_mutable(&physical.events.motion_absolute, &motion);
        const auto desktop = hardware->outputFor(frame)->geometry();
        QCOMPARE(seat->cursor()->position(), QPointF(desktop.center().x(), desktop.top()));

        hardware->bindInputDevice(&pointer, frame);
        WOutputStateGuard state;
        wlr_output_state_set_transform(state.get(), WL_OUTPUT_TRANSFORM_90);
        wlr_output_state_set_scale(state.get(), 1.25f);
        QVERIFY(head->commitConfiguration(state.get(), true));
        const QPointF point(0.25, 0.5);
        const QPointF expected(0.5, (0.25 - head->contentRect().y()) / head->contentRect().height());
        QCOMPARE(device.mapAbsolute(point), expected);
        QCOMPARE(pointer.mapAbsolute(point), point);
        auto *cursor = seat->cursor();
        seat->setCursor(nullptr);
        seat->setCursor(cursor);
        QCOMPARE(device.mapAbsolute(point), expected);

        hardware->writeOutputGroupMembership(panelId, name, 1,
                                              QDateTime::currentMSecsSinceEpoch() + 10000);
        groups->notifyOutputAvailabilityChanged();
        QVERIFY(head->isSource());
        QCOMPARE(device.mapAbsolute(point), point);
        QVERIFY(pointer.mapAbsolute(point) != point);
        // wlroots rotates for the promoted panel. The remote device still
        // targets the unrotated frame, whose content fills its full height.
        QCOMPARE(panel->orientation(), WOutput::R90);
        wlr_pointer_motion_absolute_event rotated { &remote, 2, 0.5, 0.25 };
        wl_signal_emit_mutable(&remote.events.motion_absolute, &rotated);
        wlr_box box {};
        wlr_output_layout_get_box(cursor->layout()->handle(), panel->handle(), &box);
        QVERIFY(box.width > 0 && box.height > 0);
        QCOMPARE(cursor->position(), QPointF(box.x + box.width * 0.5, box.y + box.height * 0.25));
        hardware->bindInputDevice(&pointer, panel);
        QCOMPARE(pointer.mapAbsolute(point), point);
        hardware->bindInputDevice(&pointer, frame);
        QVERIFY(pointer.mapAbsolute(point) != point);
        hardware->bindInputDevice(&pointer, nullptr);
        QCOMPARE(pointer.mapAbsolute(point), point);
        hardware->bindInputDevice(&pointer, frame);
        QVERIFY(groups->dissolveGroup(name));
        QCOMPARE(pointer.mapAbsolute(point), point);

        QVERIFY(!groups->createGroup(frameId, { panelId }).isEmpty());
        hardware->bindInputDevice(&pointer, panel);
        QVERIFY(pointer.mapAbsolute(point) != point);
        wlr_output_destroy(panel->handle());
        QCOMPARE(device.mapAbsolute(point), point);
        QCOMPARE(pointer.mapAbsolute(point), point);
    }

    void sharedFrameFollowsSource()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *groups = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groups);
        const QString first = QString::fromLatin1(kUuid1);
        const QString second = QString::fromLatin1(kUuid2);
        const QString third = QStringLiteral("77777777-7777-7777-7777-777777777777");
        auto *cfg = DConfigManager::instance()->outputConfig(QStringLiteral("SharedFrameSN-C"));
        QVERIFY(waitForConfigReady(cfg));
        cfg->setUuid(third);
        flushConfig(cfg);
        auto *panel = addHeadlessOutputWithIdentity("SharedFrame", "SN-C");
        QVERIFY(panel);
        QTRY_VERIFY_WITH_TIMEOUT(hardware->outputHeadByUuid(third), 5s);
        auto *a = hardware->outputHeadByUuid(first);
        auto *b = hardware->outputHeadByUuid(second);
        auto *c = hardware->outputHeadByUuid(third);
        QVERIFY(a && b && c);
        const auto locks = [](OutputHead *head) {
            auto *output = head->output()->handle();
            return QPoint(output->attach_render_locks, output->software_cursor_locks);
        };
        const QPoint pair(1, 1);
        const QPoint initialA = locks(a);
        const QPoint initialB = locks(b);
        const QPoint initialC = locks(c);
        const QString name = groups->createGroup(first, { second });
        QVERIFY(!name.isEmpty());
        QCOMPARE(locks(a), initialA + pair);
        QCOMPARE(locks(b), initialB);
        verifySharedFrame(a, b);
        QPointer<WOutputViewport> previous = a->screenViewport();
        a->recreateSourcePresentation();
        a->applyPendingGeometry();
        QVERIFY(!previous);
        QCOMPARE(locks(a), initialA + pair);
        verifySharedFrame(a, b);

        hardware->writeOutputGroupMembership(third, name, 1, 0);
        groups->notifyOutputAvailabilityChanged();
        groups->notifyOutputAvailabilityChanged();
        QCOMPARE(locks(a), initialA + pair);
        QCOMPARE(locks(c), initialC);
        verifySharedFrame(a, c);

        hardware->writeOutputGroupMembership(second, QString(), 0, 0);
        groups->notifyOutputAvailabilityChanged();
        QVERIFY(b->isSource());
        QCOMPARE(locks(a), initialA + pair);
        QCOMPARE(locks(b), initialB);

        hardware->writeOutputGroupMembership(third, name, 1,
                                              QDateTime::currentMSecsSinceEpoch() + 10000);
        groups->notifyOutputAvailabilityChanged();
        QCOMPARE(locks(a), initialA);
        QCOMPARE(locks(c), initialC + pair);
        verifySharedFrame(c, a);
        QVERIFY(groups->dissolveGroup(name));
        QCOMPARE(locks(a), initialA);
        QCOMPARE(locks(c), initialC);
        QVERIFY(a->screenViewport()->depends().isEmpty());
        QVERIFY(c->screenViewport()->depends().isEmpty());

        // Unplug the last viewer while the source presentation stays alive.
        QVERIFY(!groups->createGroup(first, { third }).isEmpty());
        QCOMPARE(locks(a), initialA + pair);
        wlr_output_destroy(panel->handle());
        QCOMPARE(locks(a), initialA);
    }

    void retainedMirrorFollowsSource()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *groups = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groups);
        const QString first = QString::fromLatin1(kUuid1);
        const QString viewer = QString::fromLatin1(kUuid2);
        const QString alternate = QStringLiteral("88888888-8888-8888-8888-888888888888");
        auto *cfg = DConfigManager::instance()->outputConfig(QStringLiteral("RebindSN-B"));
        QVERIFY(waitForConfigReady(cfg));
        cfg->setUuid(alternate);
        flushConfig(cfg);
        auto *panel = addHeadlessOutputWithIdentity("Rebind", "SN-B");
        QVERIFY(panel);
        QTRY_VERIFY_WITH_TIMEOUT(hardware->outputHeadByUuid(alternate), 5s);
        const QString name = groups->createGroup(first, { alternate, viewer });
        QVERIFY(!name.isEmpty());
        auto *a = hardware->outputHeadByUuid(first);
        auto *b = hardware->outputHeadByUuid(alternate);
        auto *c = hardware->outputHeadByUuid(viewer);
        QVERIFY(a && b && c && a->isSource());
        // An invalidated viewport must be replaced before it can sample B.
        auto stamp = QDateTime::currentMSecsSinceEpoch() + 10000;
        QPointer<WOutputItem> stale = c->outputItem();
        QVERIFY(stale && c->screenViewport());
        QSignalSpy rebuilt(c, &OutputHead::presentationChanged);
        c->screenViewport()->invalidate();
        hardware->writeOutputGroupMembership(alternate, name, 1, ++stamp);
        groups->notifyOutputAvailabilityChanged();
        QVERIFY(!stale);
        QCOMPARE(rebuilt.size(), 1);
        verifySharedFrame(b, c);

        QPointer<WOutputItem> item = c->outputItem();
        QPointer<WOutputViewport> viewport = c->screenViewport();
        QVERIFY(item && viewport);
        const QPointer<QQuickItem> input = viewport->input();
        QSignalSpy presentations(c, &OutputHead::presentationChanged);
        QSignalSpy ownership(c, &OutputHead::logicalOutputChanged);
        QSignalSpy geometry(c, &OutputHead::contentGeometryChanged);
        for (auto *next : { a, b }) {
            geometry.clear();
            hardware->writeOutputGroupMembership(next->uuid(), name, 1, ++stamp);
            groups->notifyOutputAvailabilityChanged();
            QVERIFY(item && viewport && input);
            QCOMPARE(c->outputItem(), item.data());
            QCOMPARE(c->screenViewport(), viewport.data());
            QCOMPARE(viewport->output(), c->output());
            QCOMPARE(viewport->input(), input.data());
            QVERIFY(!geometry.isEmpty());
            verifySharedFrame(next, c);
        }

        geometry.clear();
        wlr_output_destroy(panel->handle());
        QTRY_VERIFY_WITH_TIMEOUT(a->isSource(), 5s);
        QVERIFY(!geometry.isEmpty());
        QVERIFY(item && viewport);
        QCOMPARE(c->outputItem(), item.data());
        QCOMPARE(c->screenViewport(), viewport.data());
        QVERIFY(presentations.isEmpty());
        QVERIFY(ownership.isEmpty());
        verifySharedFrame(a, c);
        QVERIFY(groups->dissolveGroup(name));
        QTRY_VERIFY_WITH_TIMEOUT(c->isSource(), 5s);
        QVERIFY(!item && !viewport);
        QVERIFY(c->screenViewport()->depends().isEmpty());
    }

    void mirrorModeFailureKeepsCurrentPicture()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *groups = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groups);
        const QString source = QString::fromLatin1(kUuid1);
        const QString member = QString::fromLatin1(kUuid2);
        QVERIFY(!groups->createGroup(source, { member }).isEmpty());
        auto *mirror = hardware->outputHeadByUuid(member);
        QVERIFY(mirror && mirror->isMirror());
        auto *native = mirror->output()->handle();
        QVERIFY(native->enabled && wl_list_empty(&native->modes));
        const auto sequence = native->commit_seq;
        QSignalSpy failed(hardware, &OutputManager::displayModeFailed);
        {
            // An advertised list with no usable timing must not be treated
            // as a custom-mode backend or followed by an unconditional enable.
            wlr_output_mode invalid {};
            wl_list_insert(&native->modes, &invalid.link);
            const auto unlinkMode = qScopeGuard([&invalid] { wl_list_remove(&invalid.link); });
            QCOMPARE(mirror->applyMirrorDisplayMode(), OutputHead::ModeResult::Failed);
            QCOMPARE(mirror->applyMirrorDisplayMode(), OutputHead::ModeResult::Failed);
            QCOMPARE(failed.size(), 1);
            QVERIFY(mirror->active() && native->enabled);
            QCOMPARE(native->commit_seq, sequence);
        }
        QCOMPARE(mirror->applyMirrorDisplayMode(), OutputHead::ModeResult::Unchanged);
        QCOMPARE(native->commit_seq, sequence);
        QVERIFY(mirror->setPower(false));
        QCOMPARE(mirror->applyMirrorDisplayMode(), OutputHead::ModeResult::Skipped);
        QVERIFY(mirror->active() && !native->enabled);
        QVERIFY(mirror->setPower(true));
    }

    void mirrorScaleSurvivesSourceChange()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *groups = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groups);
        const QString first = QString::fromLatin1(kUuid1);
        const QString second = QString::fromLatin1(kUuid2);
        const QString member = QStringLiteral("66666666-6666-6666-6666-666666666666");
        auto *cfg = DConfigManager::instance()->outputConfig(QStringLiteral("MirrorScaleSN-S"));
        QVERIFY(waitForConfigReady(cfg));
        cfg->setUuid(member);
        cfg->setWidth(1280);
        cfg->setHeight(1024);
        cfg->setRefresh(60000);
        cfg->setScale(1.5);
        flushConfig(cfg);
        auto *panel = addHeadlessOutputWithIdentity("MirrorScale", "SN-S", 1280, 1024);
        QVERIFY(panel);
        QTRY_COMPARE_WITH_TIMEOUT(panel->scale(), 1.5f, 5s);
        const QString name = groups->createGroup(first, { second, member });
        QVERIFY(!name.isEmpty());
        auto *mirror = hardware->outputHeadByUuid(member);
        QVERIFY(mirror && mirror->isMirror());
        QCOMPARE(panel->scale(), float(mirror->preferredScaleFactor(panel->size())));
        QCOMPARE(cfg->scale(), 1.5);
        const auto seq = panel->handle()->commit_seq;
        QCOMPARE(mirror->applyMirrorDisplayMode(), OutputHead::ModeResult::Unchanged);
        QCOMPARE(panel->handle()->commit_seq, seq);

        // Auto selection must be reversible even before an explicit change.
        hardware->writeOutputGroupMembership(member, name, 1,
                                              QDateTime::currentMSecsSinceEpoch() + 10000);
        groups->notifyOutputAvailabilityChanged();
        QVERIFY(mirror->isSource());
        QCOMPARE(panel->scale(), 1.5f);
        hardware->writeOutputGroupMembership(first, name, 1,
                                              QDateTime::currentMSecsSinceEpoch() + 20000);
        groups->notifyOutputAvailabilityChanged();
        QVERIFY(mirror->isMirror());
        QCOMPARE(panel->scale(), float(mirror->preferredScaleFactor(panel->size())));

        server->setOutputScale(panel, 1.25);
        server->window()->render(mirror->screenViewport(), true);
        QCOMPARE(panel->scale(), 1.25f);
        QCOMPARE(cfg->scale(), 1.25);
        hardware->writeOutputGroupMembership(second, name, 1,
                                              QDateTime::currentMSecsSinceEpoch() + 100000);
        groups->notifyOutputAvailabilityChanged();
        QCOMPARE(mirror->mirrorSource(), hardware->outputHeadByUuid(second));
        QCOMPARE(mirror->applyMirrorDisplayMode(), OutputHead::ModeResult::Skipped);
        QCOMPARE(panel->scale(), 1.25f);
        QVERIFY(groups->dissolveGroup(name));
        QTRY_VERIFY_WITH_TIMEOUT(mirror->isSource(), 5s);
        QCOMPARE(mirror->contentRect(), QRectF(0, 0, 1, 1));
        QCOMPARE(panel->scale(), 1.25f);
        QCOMPARE(panel->size(), QSize(1280, 1024));
    }

    void hotplugMirrorMemberCreatesMirrorDirectly()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *configManager = DConfigManager::instance();
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && configManager && groupManager);

        QString groupName;
        if (const auto groups = groupManager->effectiveGroups(); !groups.isEmpty()) {
            groupName = groups.first().name;
        } else {
            groupName = groupManager->createGroup(QString::fromLatin1(kUuid1),
                                                  { QString::fromLatin1(kUuid2) });
            QVERIFY(!groupName.isEmpty());
            QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);
        }

        const QString id = QStringLiteral("StartupMirrorSN-M1");
        auto *cfg = configManager->outputConfig(id);
        QVERIFY(waitForConfigReady(cfg));
        cfg->setUuid(QString::fromLatin1(kUuid3));
        cfg->setGroupName(groupName);
        cfg->setJoinTime(2000);
        cfg->setLastSetSourceTime(0);
        cfg->setTransform(WL_OUTPUT_TRANSFORM_270);
        flushConfig(cfg);

        LogicalOutput *out1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QVERIFY(out1);

        QSignalSpy rowsInsertedSpy(root->outputModel(), &QAbstractItemModel::rowsInserted);
        QSignalSpy rowsRemovedSpy(root->outputModel(), &QAbstractItemModel::rowsRemoved);

        const int beforeOutputs = outputManager->outputs().size();
        WOutput *wout = addHeadlessOutputWithIdentity("StartupMirror", "SN-M1");
        QVERIFY(wout);

        QTRY_COMPARE_WITH_TIMEOUT(out1->heads().size(), 3, 10s);
        LogicalOutput *added = outputManager->findOutputByUuid(QString::fromLatin1(kUuid3));
        QCOMPARE(added, out1);
        OutputHead *mirrorHead = nullptr;
        for (auto *head : out1->heads()) {
            if (head && head->uuid() == QString::fromLatin1(kUuid3))
                mirrorHead = head;
        }
        QVERIFY(mirrorHead);
        QVERIFY(mirrorHead->mirrorSource() == out1->sourceHead());
        QCOMPARE(wout->orientation(), WOutput::R270);
        QVERIFY(mirrorHead->screenViewport());
        QCOMPARE(mirrorHead->screenViewport()->rotation(), -90.0);
        QVERIFY(root->outputLayout());
        QVERIFY(!root->outputLayout()->outputs().contains(wout));
        QCOMPARE(outputManager->outputs().size(), beforeOutputs);
        QCOMPARE(rowsInsertedSpy.count(), 0);
        QCOMPARE(rowsRemovedSpy.count(), 0);
        QCOMPARE(outputManager->mode(), OutputManager::Mode::Copy);
    }

    // Single-output mode is seeded as a startup input in the dedicated
    // test_output_startup_single_output run (see main() and
    // singleOutputStartupSeeded()) instead of being written to DConfig here:
    // DConfig's setValue() has no ack, and the daemon's asynchronous echo of
    // the previous value can briefly overwrite the local cache right after a
    // runtime write, racing an assertion made immediately afterwards.
    void hotplugNonSelectedSingleOutputStaysDisabled()
    {
        if (!singleOutputStartupSeeded())
            QSKIP("requires the TREELAND_TEST_SINGLE_OUTPUT_STARTUP seed; see "
                  "test_output_startup_single_output");

        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        QVERIFY(server && outputManager && root && layout);

        // The initial output scan already converged on the seeded
        // single-output selection before this test runs, so these read no
        // runtime write-then-read-back race.
        LogicalOutput *out1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        LogicalOutput *out2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(out1 && out1->output());
        QVERIFY(out2 && out2->output());
        QCOMPARE(server->globalConfig()->singleOutputId(), out1->getOutputId());

        QVERIFY(out1->output()->isEnabled());
        QVERIFY(!out2->output()->isEnabled());
        QVERIFY(layout->outputs().contains(out1->output()));
        QVERIFY(!layout->outputs().contains(out2->output()));
        QCOMPARE(root->primaryOutput(), out1);

        QSignalSpy rowsInsertedSpy(root->outputModel(), &QAbstractItemModel::rowsInserted);
        QSignalSpy rowsRemovedSpy(root->outputModel(), &QAbstractItemModel::rowsRemoved);

        const int beforeOutputs = outputManager->outputs().size();
        WOutput *wout = addHeadlessOutputWithIdentity("StartupSingle", "SN-S1");
        QVERIFY(wout);

        QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), beforeOutputs + 1, 10s);
        LogicalOutput *added = outputManager->outputFor(wout);
        QVERIFY(added);
        QVERIFY(root->outputs().contains(added));
        QVERIFY(!wout->isEnabled());
        QVERIFY(!layout->outputs().contains(wout));
        QCOMPARE(rowsInsertedSpy.count(), 1);
        QCOMPARE(rowsRemovedSpy.count(), 0);
    }

    // OutputManager only ever reads/writes singleOutputId through its own
    // apply path (an output-management protocol commit that it processes
    // itself); it does not watch DConfig for external edits. A raw DConfig
    // write with no corresponding apply is therefore intentionally not
    // reconciled live (see TASK-390751 design discussion: output state is
    // self write / self read only).
    void singleOutputSelectionIsStoredAndClearedThroughOwnApply()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && layout && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            QVERIFY(groupManager->dissolveGroup(group.name));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);

        LogicalOutput *out1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        LogicalOutput *out2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(out1 && out1->output() && out2 && out2->output());
        out2->enable();
        if (!layout->outputs().contains(out2->output()))
            layout->autoAdd(out2->output());
        QTRY_VERIFY_WITH_TIMEOUT(out2->output()->isEnabled(), 5s);

        const auto session = server->sessionManager()->globalSession();
        QVERIFY(session && session->outputManager());
        auto *channel = session->findChild<SessionOutputChannel *>();
        auto *protocol = session->outputManager()->protocol();
        QVERIFY(channel && channel->isActive() && protocol);

        // Select out1 as the single output the way a real client does:
        // disable the other output and finish an apply through the
        // output-management path, so OutputManager itself (self write)
        // persists the resulting single-output id.
        auto *selectConfig = wlr_output_configuration_v1_create();
        QVERIFY(selectConfig);
        auto *disabled = wlr_output_configuration_head_v1_create(selectConfig, out2->output()->handle());
        QVERIFY(disabled);
        disabled->state.enabled = false;
        wl_signal_emit_mutable(&protocol->handle()->events.apply, selectConfig);
        QTRY_VERIFY_WITH_TIMEOUT(server->globalConfig()->singleOutputId() == out1->getOutputId(), 5s);
        QVERIFY(!out2->output()->isEnabled());

        // Simulate output-management leaving single-output mode: enable the
        // other output, then finish an apply through the output-management
        // path so OutputManager itself stores the new single-output state.
        auto *clearConfig = wlr_output_configuration_v1_create();
        QVERIFY(clearConfig);
        auto *enabled = wlr_output_configuration_head_v1_create(clearConfig, out2->output()->handle());
        QVERIFY(enabled);
        enabled->state.enabled = true;
        enabled->state.x = out1->geometry().width();
        wl_signal_emit_mutable(&protocol->handle()->events.apply, clearConfig);
        QTRY_VERIFY_WITH_TIMEOUT(out2->output()->isEnabled(), 5s);
        QTRY_VERIFY_WITH_TIMEOUT(server->globalConfig()->singleOutputId().isEmpty(), 5s);

        // By design, a raw external DConfig write (no corresponding apply)
        // must NOT be reconciled live. A signal spy (rather than only checking
        // the final state after a fixed wait) also catches a transient
        // disable-then-re-enable within the window, not just the end state.
        QSignalSpy out2EnabledSpy(out2->output(), &WOutput::enabledChanged);
        server->globalConfig()->setSingleOutputId(out1->getOutputId());
        QTest::qWait(200);
        QCOMPARE(out2EnabledSpy.count(), 0);
        QVERIFY(out2->output()->isEnabled());
    }

    void selectingMirrorAsSingleOutputDoesNotAddOtherMirrorsToLayout()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server ? server->outputHardware() : nullptr;
        auto *root = server ? server->rootSurfaceContainer() : nullptr;
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *configManager = DConfigManager::instance();
        auto *groupManager = server
            ? find_server_interface<OutputGroupManagerInterfaceV1>(server)
            : nullptr;
        QVERIFY(server && outputManager && root && layout && configManager && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            QVERIFY(groupManager->dissolveGroup(group.name));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        server->globalConfig()->setSingleOutputId(QString());
        flushConfig(server->globalConfig());
        QTRY_VERIFY_WITH_TIMEOUT(layout->outputs().size() == 2, 5s);

        const QString out3Id = QStringLiteral("StartupMirrorSingleSN-MS3");
        auto *cfg3 = configManager->outputConfig(out3Id);
        QVERIFY(waitForConfigReady(cfg3));
        const QString out3Uuid = QStringLiteral("00000000-0000-0000-0000-000000000105");
        cfg3->setUuid(out3Uuid);
        WOutput *wout3 = addHeadlessOutputWithIdentity("StartupMirrorSingle", "SN-MS3");
        QVERIFY(wout3);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), 3, 10s);

        LogicalOutput *out1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        LogicalOutput *out2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
        LogicalOutput *out3 = outputManager->findOutputByUuid(out3Uuid);
        QVERIFY(out1 && out2 && out3);
        QVERIFY(out1->output() && out2->output() && out3->output());
        QTRY_VERIFY_WITH_TIMEOUT(out1->output()->isEnabled()
                                     && out2->output()->isEnabled()
                                     && out3->output()->isEnabled(),
                                 5s);

        const QString groupName = groupManager->createGroup(
            out3Uuid,
            { QString::fromLatin1(kUuid1), QString::fromLatin1(kUuid2) });
        QVERIFY(!groupName.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);

        auto *source = outputManager->outputHeadByUuid(out3Uuid);
        auto *selectedMirror = outputManager->outputHeadByUuid(QString::fromLatin1(kUuid1));
        auto *otherMirror = outputManager->outputHeadByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(source && source->isSource() && source->output());
        QVERIFY(selectedMirror && !selectedMirror->isSource() && selectedMirror->output());
        QVERIFY(otherMirror && !otherMirror->isSource() && otherMirror->output());

        WOutput *selectedWOutput = selectedMirror->output();
        WOutput *otherWOutput = otherMirror->output();
        QVERIFY(selectedWOutput->isEnabled());
        QVERIFY(otherWOutput->isEnabled());
        QVERIFY(layout->outputs().contains(source->output()));
        QVERIFY(!layout->outputs().contains(otherWOutput));

        const auto session = server->sessionManager()->globalSession();
        QVERIFY(session && session->outputManager());
        auto *channel = session->findChild<SessionOutputChannel *>();
        auto *protocol = session->outputManager()->protocol();
        QVERIFY(channel && channel->isActive() && protocol);

        QList<WOutput *> addedToLayout;
        const auto layoutAdded = QObject::connect(
            layout,
            &WOutputLayout::outputAdded,
            this,
            [&addedToLayout](WOutput *output) { addedToLayout.append(output); });
        const auto disconnectLayoutAdded =
            qScopeGuard([layoutAdded] { QObject::disconnect(layoutAdded); });

        // Keep the selected mirror active while disabling both other heads
        // in one request. The protocol takes ownership of the configuration.
        auto *selectConfig = wlr_output_configuration_v1_create();
        QVERIFY(selectConfig);
        for (auto *head : { source, otherMirror }) {
            auto *disabled = wlr_output_configuration_head_v1_create(selectConfig, head->output()->handle());
            QVERIFY(disabled);
            disabled->state.enabled = false;
        }
        wl_signal_emit_mutable(&protocol->handle()->events.apply, selectConfig);

        QTRY_VERIFY_WITH_TIMEOUT(layout->outputs().contains(selectedWOutput), 5s);
        QTRY_VERIFY_WITH_TIMEOUT(!otherWOutput->isEnabled(), 5s);
        QVERIFY(!layout->outputs().contains(otherWOutput));
        QVERIFY(!source->output()->isEnabled());
        QVERIFY(!layout->outputs().contains(source->output()));
        QVERIFY2(!addedToLayout.contains(otherWOutput),
                 "non-selected mirror was transiently added to the output layout");
    }

    void hotplugPromotedSourceDemotesPreviousSource()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *configManager = DConfigManager::instance();
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && layout && configManager && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            groupManager->dissolveGroup(group.name);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        server->globalConfig()->setSingleOutputId(QString());
        server->globalConfig()->setPrimaryOutputId(QString());
        flushConfig(server->globalConfig());

        LogicalOutput *out2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(out2 && out2->output());
        out2->enable();
        if (!layout->outputs().contains(out2->output())) {
            layout->autoAdd(out2->output());
        }
        QTRY_VERIFY_WITH_TIMEOUT(out2->output()->isEnabled() && !out2->geometry().isEmpty(), 5s);

        const QString groupName = groupManager->createGroup(QString::fromLatin1(kUuid2), {});
        QVERIFY(!groupName.isEmpty());

        const QString id = QStringLiteral("StartupPromotedSN-P1");
        auto *cfg = configManager->outputConfig(id);
        QVERIFY(waitForConfigReady(cfg));
        const qlonglong futureSourceTime = QDateTime::currentMSecsSinceEpoch() + 100000;
        cfg->setUuid(QString::fromLatin1(kUuid5));
        cfg->setGroupName(groupName);
        cfg->setJoinTime(1000);
        cfg->setLastSetSourceTime(futureSourceTime);

        WOutput *wout = addHeadlessOutputWithIdentity("StartupPromoted", "SN-P1");
        QVERIFY(wout);

        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                LogicalOutput *promoted = outputManager->findOutputByUuid(QString::fromLatin1(kUuid5));
                LogicalOutput *currentOut2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
                return promoted && promoted->sourceHead() && currentOut2 == promoted
                    && promoted->mirrorHeads().size() == 1
                    && promoted->mirrorHeads().first()->uuid() == QString::fromLatin1(kUuid2)
                    && layout->outputs().contains(promoted->sourceHead()->output())
                    && !layout->outputs().contains(promoted->mirrorHeads().first()->output());
            }(),
            10s);
        QCOMPARE(outputManager->mode(), OutputManager::Mode::Copy);
    }

    void hotplugSavedConfigCommitsDirectly()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        auto *configManager = DConfigManager::instance();
        QVERIFY(server && outputManager && groupManager && configManager);

        // Leave copy mode so the newly plugged output enters as a normal extension output.
        for (const auto &group : groupManager->effectiveGroups()) {
            groupManager->dissolveGroup(group.name);
        }
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);

        const QString id = QStringLiteral("StartupDirectSN-D1");
        auto *cfg = configManager->outputConfig(id);
        QVERIFY(waitForConfigReady(cfg));
        cfg->setWidth(1920);
        cfg->setHeight(1080);
        cfg->setRefresh(60000);
        cfg->setScale(1.5);
        cfg->setTransform(WL_OUTPUT_TRANSFORM_90);
        // Saved coordinates are relative to the persistent desktop space.
        // Earlier hotplug cases can leave the active layout at a nonzero origin.
        const auto peers = outputManager->activeLayoutOutputs();
        QVERIFY(!peers.isEmpty());
        QVERIFY(peers.first()->basePosition());
        QPoint origin = *peers.first()->basePosition();
        for (auto *peer : peers) {
            const auto position = peer->basePosition();
            QVERIFY(position);
            origin.setX(qMin(origin.x(), position->x()));
            origin.setY(qMin(origin.y(), position->y()));
        }
        const QPoint saved = origin + QPoint(2000, 0);
        setOutputConfigPosition(cfg, saved);
        flushConfig(cfg);

        WOutput *wout = addHeadlessOutputWithIdentity("StartupDirect", "SN-D1", 1920, 1080);
        QVERIFY(wout);

        LogicalOutput *added = outputManager->outputFor(wout);
        QVERIFY(added);
        QVERIFY(added->sourceHead());
        QVERIFY(wout->isEnabled());
        // Only a direct initial commit (not staged next-frame extraState) updates
        // physical scale and orientation synchronously during outputAdded.
        QCOMPARE(wout->handle()->width, 1920);
        QCOMPARE(wout->handle()->height, 1080);
        QCOMPARE(wout->scale(), 1.5);
        QCOMPARE(wout->orientation(), WOutput::Transform::R90);
        QVERIFY(added->basePosition());
        QCOMPARE(*added->basePosition(), saved);
        QCOMPARE(added->geometry(), QRectF(2000, 0, 720, 1280));
        QVERIFY2(added->isActive(), "saved-config restore must mark the output active");
        QSignalSpy geometry(added, &LogicalOutput::geometryChanged);
        QSignalSpy arranged(added, &LogicalOutput::surfacesArranged);
        // A same-size rotation must not make the next scale-only resize migrate.
        WOutputStateGuard rotation;
        wlr_output_state_set_transform(rotation.get(), WL_OUTPUT_TRANSFORM_270);
        QVERIFY(added->sourceHead()->commitConfiguration(rotation.get(), true));
        QCoreApplication::sendPostedEvents(outputManager, QEvent::MetaCall);
        QVERIFY(geometry.isEmpty());
        QVERIFY(arranged.isEmpty());

        WOutputStateGuard scale;
        wlr_output_state_set_scale(scale.get(), 1.25f);
        QVERIFY(added->sourceHead()->commitConfiguration(scale.get(), true));
        QCoreApplication::sendPostedEvents(outputManager, QEvent::MetaCall);
        QCOMPARE(added->geometry(), QRectF(2000, 0, 864, 1536));
        QCOMPARE(geometry.size(), 1);
        QCOMPARE(arranged.size(), 1);
        QVERIFY(!arranged.first().first().toBool());
    }

    void layoutMovesPublishTogether()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *layout = server->rootSurfaceContainer()->outputLayout();
        auto *first = hardware->findOutputByUuid(QString::fromLatin1(kUuid1));
        auto *second = hardware->findOutputByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(first && second && first != second);
        const QPoint firstPos = first->output()->position();
        const QPoint secondPos = second->output()->position();
        const auto reset = qScopeGuard([&] {
            layout->move(first->output(), firstPos);
            layout->move(second->output(), secondPos);
            QCoreApplication::sendPostedEvents(hardware, QEvent::MetaCall);
        });
        const QPoint delta(37, 53);
        QPointF peerAtPublish;
        QObject observer;
        connect(first, &LogicalOutput::geometryChanged, &observer, [&] {
            peerAtPublish = second->geometry().topLeft();
        });
        QSignalSpy arranged(first, &LogicalOutput::surfacesArranged);
        layout->move(first->output(), firstPos + delta);
        layout->move(second->output(), secondPos + delta);
        QCoreApplication::sendPostedEvents(hardware, QEvent::MetaCall);
        QCOMPARE(first->geometry().topLeft(), QPointF(firstPos + delta));
        QCOMPARE(peerAtPublish, QPointF(secondPos + delta));
        QCOMPARE(arranged.size(), 1);
        QVERIFY(arranged.first().first().toBool());
    }

    // DPMS is a power operation, not a topology one: switching the panel off must
    // leave the output in the layout, in the output model, as the primary output
    // and in the published configuration, and switching it back on must not move
    // any of them either.
    void dpmsOffKeepsOutputInDesktop()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && layout && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            QVERIFY(groupManager->dissolveGroup(group.name));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);

        LogicalOutput *output = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QVERIFY(output && output->output());
        QVERIFY(output->isActive() && output->output()->isEnabled());
        root->setPrimaryOutput(output);
        QCOMPARE(root->primaryOutput(), output);

        QSignalSpy activeSpy(output, &LogicalOutput::activeChanged);
        QSignalSpy configurationSpy(outputManager, &OutputManager::configurationChanged);

        // The primitive zwlr_output_power_v1 set_mode uses for MODE_OFF.
        QVERIFY(output->sourceHead()->setPower(false));

        QVERIFY2(output->isActive(), "DPMS must not take the output out of the desktop");
        QVERIFY2(!output->output()->isEnabled(), "DPMS must switch the panel off");
        QVERIFY(layout->outputs().contains(output->output()));
        QVERIFY(root->outputs().contains(output));
        QCOMPARE(root->primaryOutput(), output);
        QCOMPARE(activeSpy.count(), 0);
        QCOMPARE(configurationSpy.count(), 0);

        // A wake request must not change desktop membership or configuration.
        outputManager->wakePoweredOffOutputs();

        QVERIFY(output->isActive());
        QVERIFY(layout->outputs().contains(output->output()));
        QCOMPARE(root->primaryOutput(), output);
        QCOMPARE(activeSpy.count(), 0);
        QCOMPARE(configurationSpy.count(), 0);
    }

    // A sleeping output has no business being woken by an unrelated hotplug, which
    // is what the desktop-state readers used to cause: they took "panel off" for
    // "output gone" and re-enabled whatever they found inactive.
    void dpmsOffThenHotplugDoesNotWake()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            QVERIFY(groupManager->dissolveGroup(group.name));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);

        LogicalOutput *asleep = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QVERIFY(asleep && asleep->output());
        QVERIFY(asleep->sourceHead()->setPower(false));
        QVERIFY(asleep->isActive() && !asleep->output()->isEnabled());

        const int beforeOutputs = outputManager->outputs().size();
        WOutput *wout = addHeadlessOutputWithIdentity("StartupAsleep", "SN-A1");
        QVERIFY(wout);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), beforeOutputs + 1, 10s);

        LogicalOutput *added = outputManager->outputFor(wout);
        QVERIFY(added && added->isActive());
        QVERIFY2(!asleep->output()->isEnabled(), "hotplug must not wake a sleeping output");
        QVERIFY2(asleep->isActive(), "hotplug must not take a sleeping output out of the desktop");
    }

    // An asleep mirror wakes when it becomes an independent desktop.
    void copyModeExitWakesAsleepOutput()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && layout && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            QVERIFY(groupManager->dissolveGroup(group.name));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);

        const QString groupName = groupManager->createGroup(QString::fromLatin1(kUuid1),
                                                            { QString::fromLatin1(kUuid2) });
        QVERIFY(!groupName.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);

        auto *mirror = outputManager->outputHeadByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(mirror && !mirror->isSource());
        QVERIFY(mirror->setPower(false));
        QVERIFY(mirror->active() && !mirror->output()->isEnabled());

        QVERIFY(groupManager->dissolveGroup(groupName));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);

        auto *restored = outputManager->outputHeadByUuid(QString::fromLatin1(kUuid2));
        QVERIFY(restored && restored->isSource() && restored->output());
        QVERIFY2(restored->active(), "leaving copy mode must keep the output in the desktop");
        QVERIFY2(restored->output()->isEnabled(), "leaving copy mode brings the output back up awake");
        QVERIFY(layout->outputs().contains(restored->output()));

    }

    void extensionToCopyModeRemovesMirrorFromLayoutAndClampsCursor()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && layout && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            groupManager->dissolveGroup(group.name);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        server->globalConfig()->setSingleOutputId(QString());
        server->globalConfig()->setPrimaryOutputId(QString());
        flushConfig(server->globalConfig());
        QTRY_VERIFY_WITH_TIMEOUT(layout->outputs().size() == 2, 5s);

        LogicalOutput *out1 = root->primaryOutput();
        LogicalOutput *out2 = nullptr;
        for (LogicalOutput *candidate : std::as_const(outputManager->outputs())) {
            if (candidate && candidate != out1) {
                out2 = candidate;
                break;
            }
        }
        QVERIFY(out1 && out1->output() && out2 && out2->output());
        QTRY_VERIFY_WITH_TIMEOUT(!out1->geometry().isEmpty() && !out2->geometry().isEmpty(), 5s);

        const QRectF oldMirrorGeo = out2->geometry();
        QVERIFY(!out1->geometry().contains(oldMirrorGeo.center()));
        QCOMPARE(root->outputAt(oldMirrorGeo.center()), out2);

        const QString out1Uuid = out1->uuid();
        const QString out2Uuid = out2->uuid();
        const QString groupName = groupManager->createGroup(out1Uuid, { out2Uuid });
        QVERIFY(!groupName.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);

        LogicalOutput *source = outputManager->findOutputByUuid(out1Uuid);
        LogicalOutput *mirror = outputManager->findOutputByUuid(out2Uuid);
        QCOMPARE(mirror, source);
        QVERIFY(source && source->sourceHead() && source->output());
        QCOMPARE(source->mirrorHeads().size(), 1);
        OutputHead *mirrorHead = source->mirrorHeads().first();
        QVERIFY(mirrorHead && mirrorHead->output());

        QVERIFY(layout->outputs().contains(source->output()));
        QVERIFY(!layout->outputs().contains(mirrorHead->output()));
        QCOMPARE(root->outputAt(oldMirrorGeo.center()), nullptr);
        QVERIFY(!wlr_output_layout_output_at(layout->handle(),
                                             oldMirrorGeo.center().x(),
                                             oldMirrorGeo.center().y()));

        // Moving cursor past the source boundary must stay clamped inside source.
        QVERIFY(root->cursor() && root->cursor()->handle());
        const QPointF sourceCenter = source->geometry().center();
        wlr_cursor_warp(root->cursor()->handle(), nullptr, sourceCenter.x(), sourceCenter.y());
        wlr_cursor_move(root->cursor()->handle(),
                        nullptr,
                        source->geometry().width() + oldMirrorGeo.width() + 200.0,
                        0.0);
        QVERIFY(source->geometry().contains(root->cursor()->position()));

        // Dissolving copy mode restores both outputs into m_outputLayout.
        QVERIFY(groupManager->dissolveGroup(groupName));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        LogicalOutput *restoredOut2 = outputManager->findOutputByUuid(out2Uuid);
        QVERIFY(restoredOut2 && restoredOut2->sourceHead() && restoredOut2->output());
        QTRY_VERIFY_WITH_TIMEOUT(layout->outputs().contains(restoredOut2->output()), 5s);
    }

    void mirrorPrimaryDelegatesToGroupSourceAndRestoresOnLeave()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *configManager = DConfigManager::instance();
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && layout && configManager && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            groupManager->dissolveGroup(group.name);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        server->globalConfig()->setSingleOutputId(QString());
        flushConfig(server->globalConfig());
        QTRY_VERIFY_WITH_TIMEOUT(layout->outputs().size() == 2, 5s);

        const QString out3Id = QStringLiteral("StartupPrimarySN-P3");
        auto *cfg3 = configManager->outputConfig(out3Id);
        QVERIFY(waitForConfigReady(cfg3));
        const QString out3Uuid = QStringLiteral("00000000-0000-0000-0000-000000000099");
        cfg3->setUuid(out3Uuid);
        WOutput *wout3 = addHeadlessOutputWithIdentity("StartupPrimary", "SN-P3");
        QVERIFY(wout3);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), 3, 10s);

        LogicalOutput *out1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        LogicalOutput *out2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
        LogicalOutput *out3 = outputManager->findOutputByUuid(out3Uuid);
        QVERIFY(out1 && out2 && out3);
        QVERIFY(out1->output() && out2->output() && out3->output());
        QTRY_VERIFY_WITH_TIMEOUT(out1->output()->isEnabled()
                                     && out2->output()->isEnabled()
                                     && out3->output()->isEnabled(),
                                 5s);

        const QString out1Id = out1->getOutputId();
        const QString out3IdActual = out3->getOutputId();
        QCOMPARE(out3IdActual, out3Id);

        // 0. When primaryOutputId is empty (fresh session default primary),
        // temporary delegation and restoration still work without writing config.
        server->globalConfig()->setPrimaryOutputId(QString());
        flushConfig(server->globalConfig());
        QTRY_VERIFY_WITH_TIMEOUT(server->globalConfig()->primaryOutputId().isEmpty(), 5s);
        outputManager->setPrimaryOutput(out1, false);
        QCOMPARE(root->primaryOutput(), out1);

        const QString group0 = groupManager->createGroup(out3Uuid, { QString::fromLatin1(kUuid1) });
        QVERIFY(!group0.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);
        LogicalOutput *source3 = outputManager->findOutputByUuid(out3Uuid);
        LogicalOutput *mirror1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QCOMPARE(mirror1, source3);
        QVERIFY(source3 && source3->sourceHead());
        QCOMPARE(source3->mirrorHeads().size(), 1);
        QCOMPARE(root->primaryOutput(), source3);
        QVERIFY(server->globalConfig()->primaryOutputId().isEmpty());

        QVERIFY(groupManager->dissolveGroup(group0));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        LogicalOutput *restored1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QVERIFY(restored1 && restored1->sourceHead());
        QCOMPARE(root->primaryOutput(), restored1);
        QVERIFY(server->globalConfig()->primaryOutputId().isEmpty());

        // 1. Out1 is persisted primary; out2 sits as an unrelated extension display
        // ahead of out3. Making out1 a mirror of out3 must temporarily delegate
        // primary to out3 (the group's source), never out2, without mutating config.
        outputManager->setPrimaryOutput(restored1, true);
        QTRY_COMPARE_WITH_TIMEOUT(server->globalConfig()->primaryOutputId(), out1Id, 5s);
        QCOMPARE(root->primaryOutput(), restored1);

        const QString groupA = groupManager->createGroup(out3Uuid, { QString::fromLatin1(kUuid1) });
        QVERIFY(!groupA.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);

        source3 = outputManager->findOutputByUuid(out3Uuid);
        mirror1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QCOMPARE(mirror1, source3);
        QVERIFY(source3 && source3->sourceHead());
        QCOMPARE(source3->mirrorHeads().size(), 1);
        QCOMPARE(root->primaryOutput(), source3);
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        // Explicitly selecting the mirror must keep its connector preference.
        auto *mirrorHead = outputManager->outputHeadByUuid(QString::fromLatin1(kUuid1));
        QVERIFY(mirrorHead && mirrorHead != source3->sourceHead());
        outputManager->setPrimaryHead(source3->sourceHead());
        QTRY_COMPARE_WITH_TIMEOUT(server->globalConfig()->primaryOutputId(), out3Id, 5s);
        outputManager->setPrimaryHead(mirrorHead);
        QTRY_COMPARE_WITH_TIMEOUT(server->globalConfig()->primaryOutputId(), out1Id, 5s);
        QCOMPARE(root->primaryOutput(), source3);

        // Dissolving group restores out1 as primary.
        QVERIFY(groupManager->dissolveGroup(groupA));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        restored1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QVERIFY(restored1 && restored1->sourceHead());
        QCOMPARE(root->primaryOutput(), restored1);
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        // 2. Removing only out1 from an active 3-screen copy group {source: out3,
        // mirrors: [out1, out2]} restores out1 as primary while out2 stays mirrored.
        const QString groupB = groupManager->createGroup(
            out3Uuid,
            { QString::fromLatin1(kUuid1), QString::fromLatin1(kUuid2) });
        QVERIFY(!groupB.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);
        source3 = outputManager->findOutputByUuid(out3Uuid);
        QCOMPARE(root->primaryOutput(), source3);
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        outputManager->writeOutputGroupMembership(QString::fromLatin1(kUuid1), QString(), 0, 0);
        groupManager->notifyOutputAvailabilityChanged();
        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                LogicalOutput *curr1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
                LogicalOutput *curr2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
                return curr1 && curr1->sourceHead() && curr1->mirrorHeads().isEmpty()
                    && curr2 == source3 && curr2 != curr1 && curr2->mirrorHeads().size() == 1;
            }(),
            5s);
        QCOMPARE(outputManager->mode(), OutputManager::Mode::Copy);
        restored1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QCOMPARE(root->primaryOutput(), restored1);
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        QVERIFY(groupManager->dissolveGroup(groupB));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);

        // 3. Explicit primary change to source3 during copy mode persists and
        // stays on out3 after dissolving.
        const QString groupC = groupManager->createGroup(out3Uuid, { QString::fromLatin1(kUuid1) });
        QVERIFY(!groupC.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);
        source3 = outputManager->findOutputByUuid(out3Uuid);
        QCOMPARE(root->primaryOutput(), source3);

        outputManager->setPrimaryOutput(source3, true);
        QTRY_COMPARE_WITH_TIMEOUT(server->globalConfig()->primaryOutputId(), out3Id, 5s);

        QVERIFY(groupManager->dissolveGroup(groupC));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        QCOMPARE(root->primaryOutput(), source3);
        QCOMPARE(server->globalConfig()->primaryOutputId(), out3Id);
    }

    void mirrorPrimaryFollowsSourceChanges()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *configManager = DConfigManager::instance();
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && layout && configManager && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            groupManager->dissolveGroup(group.name);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        server->globalConfig()->setSingleOutputId(QString());
        flushConfig(server->globalConfig());
        QTRY_VERIFY_WITH_TIMEOUT(layout->outputs().size() == 2, 5s);

        const QString out3Id = QStringLiteral("StartupFollowSN-P3");
        const QString out4Id = QStringLiteral("StartupFollowSN-P4");
        auto *cfg3 = configManager->outputConfig(out3Id);
        auto *cfg4 = configManager->outputConfig(out4Id);
        QVERIFY(waitForConfigReady(cfg3) && waitForConfigReady(cfg4));
        const QString out3Uuid = QStringLiteral("00000000-0000-0000-0000-000000000103");
        const QString out4Uuid = QStringLiteral("00000000-0000-0000-0000-000000000104");
        cfg3->setUuid(out3Uuid);
        cfg4->setUuid(out4Uuid);

        WOutput *wout3 = addHeadlessOutputWithIdentity("StartupFollow", "SN-P3");
        WOutput *wout4 = addHeadlessOutputWithIdentity("StartupFollow", "SN-P4");
        QVERIFY(wout3 && wout4);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), 4, 10s);

        LogicalOutput *out1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        LogicalOutput *out2 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid2));
        LogicalOutput *out3 = outputManager->findOutputByUuid(out3Uuid);
        LogicalOutput *out4 = outputManager->findOutputByUuid(out4Uuid);
        QVERIFY(out1 && out2 && out3 && out4);
        QTRY_VERIFY_WITH_TIMEOUT(out1->output() && out1->output()->isEnabled()
                                     && out2->output() && out2->output()->isEnabled()
                                     && out3->output() && out3->output()->isEnabled()
                                     && out4->output() && out4->output()->isEnabled(),
                                 5s);
        const QString out1Id = out1->getOutputId();

        // Persist out1 as primary; keep out2 outside the copy group so any
        // wrong fallback to an unrelated extension display is caught.
        outputManager->setPrimaryOutput(out1, true);
        QTRY_COMPARE_WITH_TIMEOUT(server->globalConfig()->primaryOutputId(), out1Id, 5s);
        QCOMPARE(root->primaryOutput(), out1);

        const QString groupName = groupManager->createGroup(
            out3Uuid,
            { QString::fromLatin1(kUuid1), out4Uuid });
        QVERIFY(!groupName.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);
        QCOMPARE(root->primaryOutput(), outputManager->findOutputByUuid(out3Uuid));
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        const QPointer<LogicalOutput> desktop = outputManager->findOutputByUuid(out3Uuid);
        QVERIFY(desktop && desktop->basePosition());
        const auto base = *desktop->basePosition();
        const QRectF initial = desktop->geometry();
        QVERIFY(!initial.isEmpty());
        const QString layoutId = outputManager->outputLayoutId();
        QVERIFY(!layoutId.isEmpty());
        const QPointer<OutputHead> oldSource = desktop->sourceHead();
        QSignalSpy geometry(desktop.data(), &LogicalOutput::geometryChanged);
        QSignalSpy arranged(desktop.data(), &LogicalOutput::surfacesArranged);
        QSignalSpy peerGeometry(out2, &LogicalOutput::geometryChanged);
        QRectF atSwitch;
        QObject observer;
        connect(desktop.data(), &LogicalOutput::sourceHeadChanged, &observer, [&] {
            atSwitch = desktop->geometry();
        });

        // A. set_source from out3 to out4: runtime primary follows out4.
        const qlonglong newerSourceTime = QDateTime::currentMSecsSinceEpoch() + 10000;
        outputManager->writeOutputGroupMembership(
            out4Uuid, groupName, newerSourceTime, newerSourceTime);
        groupManager->notifyOutputAvailabilityChanged();
        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                LogicalOutput *c1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
                LogicalOutput *c3 = outputManager->findOutputByUuid(out3Uuid);
                LogicalOutput *c4 = outputManager->findOutputByUuid(out4Uuid);
                return c4 && c4->sourceHead()
                    && c1 == c4 && c3 == c4 && c4->mirrorHeads().size() == 2;
            }(),
            5s);
        QCOMPARE(root->primaryOutput(), outputManager->findOutputByUuid(out4Uuid));
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        QCoreApplication::sendPostedEvents(outputManager, QEvent::MetaCall);
        QVERIFY(desktop && desktop->output() == wout4);
        // The new source hosts the wallpaper and must stay behind the windows.
        auto *sourceItem = desktop->outputItem();
        QVERIFY(sourceItem);
        QCOMPARE(sourceItem->parentItem(), root->parentItem());
        const auto siblings = root->parentItem()->childItems();
        QVERIFY(siblings.indexOf(sourceItem) < siblings.indexOf(root));
        QCOMPARE(outputManager->outputLayoutId(), layoutId);
        QCOMPARE(atSwitch, initial);
        QCOMPARE(desktop->geometry(), initial);
        QVERIFY(desktop->basePosition());
        QCOMPARE(*desktop->basePosition(), base);
        QVERIFY(geometry.isEmpty());
        QVERIFY(arranged.isEmpty());

        // The previous source now presents a different mode as a mirror.
        WOutputStateGuard mode;
        wlr_output_state_set_custom_mode(mode.get(), 1440, 900, 0);
        QVERIFY(oldSource && oldSource->isMirror());
        QVERIFY(oldSource->commitConfiguration(mode.get(), true));
        // This direct commit bypasses the configuration transaction that
        // records an explicit mirror timing for the next promotion.
        oldSource->rememberMirrorPreference(true, false);
        QCOMPARE(wout3->size(), QSize(1440, 900));
        QCoreApplication::sendPostedEvents(outputManager, QEvent::MetaCall);
        QVERIFY(geometry.isEmpty());
        QVERIFY(arranged.isEmpty());
        QVERIFY(peerGeometry.isEmpty());

        // B. Disable current source (out4): runtime primary moves to promoted
        // source out3 (never unrelated out2), keeping config on out1Id.
        out4 = outputManager->findOutputByUuid(out4Uuid);
        QVERIFY(out4 && out4->output());
        QVERIFY(out4->sourceHead()->setPower(false));
        QCoreApplication::sendPostedEvents(outputManager, QEvent::MetaCall);
        QCOMPARE(desktop->geometry(), initial);
        QVERIFY(geometry.isEmpty());
        QVERIFY(arranged.isEmpty());
        QVERIFY(root->isActiveLayoutOutput(desktop.data()));
        QCOMPARE(outputManager->outputLayoutId(), layoutId);
        QVERIFY(out4->sourceHead()->disable());
        QVERIFY(!root->isActiveLayoutOutput(desktop.data()));
        groupManager->notifyOutputAvailabilityChanged();
        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                LogicalOutput *c1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
                LogicalOutput *c3 = outputManager->findOutputByUuid(out3Uuid);
                return c3 && c3->sourceHead()
                    && c1 == c3 && c3->mirrorHeads().size() == 1;
            }(),
            5s);
        QCOMPARE(root->primaryOutput(), outputManager->findOutputByUuid(out3Uuid));
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        QCoreApplication::sendPostedEvents(outputManager, QEvent::MetaCall);
        QVERIFY(desktop && desktop->output() == wout3);
        QVERIFY(outputManager->outputLayoutId() != layoutId);
        QCOMPARE(atSwitch, initial);
        QCOMPARE(desktop->geometry().size(), QSizeF(1440, 900) / wout3->scale());
        QCOMPARE(geometry.size(), 1);
        QCOMPARE(arranged.size(), 1);
        QVERIFY(arranged.first().first().toBool());

        // C. Re-enable out4: out4 reclaims source (newer lastSetSourceTime) and
        // runtime primary follows back to out4.
        out4 = outputManager->findOutputByUuid(out4Uuid);
        QVERIFY(out4 && out4->output());
        out4->enable();
        QTRY_VERIFY_WITH_TIMEOUT(out4->output()->isEnabled(), 5s);
        groupManager->notifyOutputAvailabilityChanged();
        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                LogicalOutput *c1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
                LogicalOutput *c3 = outputManager->findOutputByUuid(out3Uuid);
                LogicalOutput *c4 = outputManager->findOutputByUuid(out4Uuid);
                return c4 && c4->sourceHead()
                    && c1 == c4 && c3 == c4 && c4->mirrorHeads().size() == 2;
            }(),
            5s);
        QCOMPARE(root->primaryOutput(), outputManager->findOutputByUuid(out4Uuid));
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        // D. Unplug out4: runtime primary moves to remaining group source out3
        // instead of falling back to unrelated extension output out2.
        m_extraWOutputs.removeOne(wout4);
        wlr_output_destroy(wout4->handle());
        wout4 = nullptr;
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), 2, 10s);
        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                LogicalOutput *c1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
                LogicalOutput *c3 = outputManager->findOutputByUuid(out3Uuid);
                return c3 && c3->sourceHead()
                    && c1 == c3 && c3->mirrorHeads().size() == 1;
            }(),
            5s);
        QCOMPARE(root->primaryOutput(), outputManager->findOutputByUuid(out3Uuid));
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);

        // E. Unplug out3 (only out1 left in group): out1 becomes normal source
        // and immediately reclaims primary instead of leaving it on out2.
        m_extraWOutputs.removeOne(wout3);
        wlr_output_destroy(wout3->handle());
        wout3 = nullptr;
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->outputs().size(), 2, 10s);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        LogicalOutput *restored1 = outputManager->findOutputByUuid(QString::fromLatin1(kUuid1));
        QVERIFY(restored1 && restored1->sourceHead());
        QCOMPARE(root->primaryOutput(), restored1);
        QCOMPARE(server->globalConfig()->primaryOutputId(), out1Id);
    }

    void unplugSourceBeforeDisabledMirrorReconciles()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *groups = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groups);
        auto *extra = addHeadlessOutputWithIdentity("Unplug", "SN-SOURCE");
        QVERIFY(extra);
        QTRY_VERIFY_WITH_TIMEOUT(hardware->outputFor(extra), 5s);
        const auto mirrorId = QString::fromLatin1(kUuid2);
        const auto name = groups->createGroup(hardware->outputFor(extra)->uuid(), { mirrorId });
        QVERIFY(!name.isEmpty());
        const QPointer<OutputHead> mirror = hardware->outputHeadByUuid(mirrorId);
        QVERIFY(mirror && mirror->isMirror());
        QVERIFY(mirror->disable());
        m_extraWOutputs.removeOne(extra);
        wlr_output_destroy(extra->handle());
        QVERIFY(mirror && mirror->isSource());
        QVERIFY(!mirror->active());
        QVERIFY(!server->rootSurfaceContainer()->isActiveLayoutOutput(mirror->logicalOutput()));
        QVERIFY(groups->dissolveGroup(name));
    }

    void crossGroupSourcePromotion()
    {
        auto *server = WaylandServer::instance();
        auto *hardware = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *groups = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(groups);
        for (const auto &group : groups->effectiveGroups())
            QVERIFY(groups->dissolveGroup(group.name));

        // Allocate two stable group names once. The two fixture outputs then
        // stay independent while A-D are physically registered in every order.
        const auto first = groups->createGroup(QString::fromLatin1(kUuid1), {});
        const auto second = groups->createGroup(QString::fromLatin1(kUuid2), {});
        QVERIFY(!first.isEmpty() && !second.isEmpty());
        hardware->writeOutputGroupMembership(QString::fromLatin1(kUuid1), {}, 0, 0);
        hardware->writeOutputGroupMembership(QString::fromLatin1(kUuid2), {}, 0, 0);
        groups->notifyOutputAvailabilityChanged();

        QStringList ids;
        for (int i = 0; i < 4; ++i) {
            auto *config = DConfigManager::instance()->outputConfig(
                QStringLiteral("CrossSN-%1").arg(i));
            QVERIFY(waitForConfigReady(config));
            ids.append(QStringLiteral("00000000-0000-0000-0000-00000000030%1").arg(i));
            config->setUuid(ids.last());
            setOutputConfigPosition(config, QPoint(7680 + i * 1920, 0));
            flushConfig(config);
        }

        const auto session = server->sessionManager()->globalSession();
        HeadlessClientDriver client(session->socket()->fullServerName().toUtf8());
        QVERIFY(client.start());
        auto *leftWindow = createMappedWindow(client, 260, 180);
        auto *rightWindow = createMappedWindow(client, 260, 180);
        QVERIFY(leftWindow && rightWindow);
        leftWindow->setPositionAutomatic(false);
        rightWindow->setPositionAutomatic(false);

        std::array<int, 4> order { 0, 1, 2, 3 };
        int permutations = 0;
        do {
            std::array<WOutput *, 4> outputs {};
            for (int i : order) {
                outputs[i] = addHeadlessOutputWithIdentity("Cross", "SN-" + QByteArray::number(i));
                QVERIFY(outputs[i]);
                QTRY_VERIFY_WITH_TIMEOUT(hardware->isOutputAvailable(ids[i]), 5s);
            }
            // L1[A*, B], L2[C*, D].
            hardware->writeOutputGroupMembership(ids[0], first, 1, 1);
            hardware->writeOutputGroupMembership(ids[1], first, 2, 0);
            hardware->writeOutputGroupMembership(ids[2], second, 1, 1);
            hardware->writeOutputGroupMembership(ids[3], second, 2, 0);
            groups->notifyOutputAvailabilityChanged();
            QTRY_COMPARE_WITH_TIMEOUT(hardware->outputs().size(), 4, 5s);
            const QPointer<LogicalOutput> left = hardware->outputFor(outputs[0]);
            const QPointer<LogicalOutput> right = hardware->outputFor(outputs[2]);
            QVERIFY(left && right && left != right);
            QCOMPARE(left->output(), outputs[0]);
            QCOMPARE(right->output(), outputs[2]);
            QCOMPARE(hardware->outputFor(outputs[1]), left.data());
            QCOMPARE(hardware->outputFor(outputs[3]), right.data());
            hardware->setPrimaryOutput(left, true);
            const auto preferred = left->getOutputId();
            QTRY_COMPARE_WITH_TIMEOUT(server->globalConfig()->primaryOutputId(), preferred, 5s);
            const auto leftBase = left->basePosition();
            const auto rightBase = right->basePosition();
            QVERIFY(leftBase && rightBase);
            QCOMPARE(*leftBase, QPoint(7680, 0));
            QCOMPARE(*rightBase, QPoint(11520, 0));
            leftWindow->setOwnsOutput(left);
            leftWindow->setPosition(left->geometry().topLeft() + QPointF(80, 80));
            rightWindow->setOwnsOutput(right);
            rightWindow->setPosition(right->geometry().topLeft() + QPointF(80, 80));
            QCOMPARE(leftWindow->ownsOutput(), left.data());
            QCOMPARE(rightWindow->ownsOutput(), right.data());
            QSignalSpy leftMoves(leftWindow, &SurfaceWrapper::ownsOutputChanged);
            QSignalSpy rightMoves(rightWindow, &SurfaceWrapper::ownsOutputChanged);
            QSignalSpy published(hardware, &OutputManager::configurationChanged);

            QSignalSpy outgoing(left->sourceHead(), &OutputHead::presentationChanged);
            // One reconciliation to L1[B*, D], L2[C*, A].
            hardware->writeOutputGroupMembership(ids[1], first, 2, 3);
            hardware->writeOutputGroupMembership(ids[3], first, 3, 0);
            hardware->writeOutputGroupMembership(ids[0], second, 3, 0);
            groups->notifyOutputAvailabilityChanged();
            QVERIFY(left && right);
            // A should only rebuild as a mirror of C, never as a mirror of B.
            QCOMPARE(outgoing.size(), 1);
            QCOMPARE(left->output(), outputs[1]);
            QCOMPARE(right->output(), outputs[2]);
            QCOMPARE(hardware->outputFor(outputs[3]), left.data());
            QCOMPARE(hardware->outputFor(outputs[0]), right.data());
            QCOMPARE(left->heads().size(), 2);
            QCOMPARE(right->heads().size(), 2);
            QVERIFY(left->basePosition() && right->basePosition());
            QCOMPARE(*left->basePosition(), *leftBase);
            QCOMPARE(*right->basePosition(), *rightBase);
            QCOMPARE(root->primaryOutput(), left.data());
            QCOMPARE(server->globalConfig()->primaryOutputId(), preferred);
            QVERIFY(!published.isEmpty());
            const auto states = SessionOutputManager::configuration({ left.data(), right.data() });
            QCOMPARE(states.size(), 4);
            for (const auto &state : states) {
                auto *desktop = hardware->outputFor(state.output);
                QVERIFY(desktop && state.enabled);
                QCOMPARE(QPoint(state.x, state.y), desktop->geometry().topLeft().toPoint());
                QCOMPARE(root->outputLayout()->outputs().contains(state.output),
                         desktop->output() == state.output);
            }

            published.clear();
            QSignalSpy leftArrange(left.data(), &LogicalOutput::surfacesArranged);
            QSignalSpy rightArrange(right.data(), &LogicalOutput::surfacesArranged);
            int presentations = 0;
            QObject observer;
            std::array<uint32_t, 4> commits {};
            for (int i : order) {
                auto *head = hardware->outputHeadByUuid(ids[i]);
                QVERIFY(head);
                connect(head, &OutputHead::presentationChanged, &observer,
                        [&presentations] { ++presentations; });
                commits[i] = outputs[i]->handle()->commit_seq;
            }
            for (int repeat = 0; repeat < 3; ++repeat)
                groups->notifyOutputAvailabilityChanged();
            QVERIFY(leftArrange.isEmpty() && rightArrange.isEmpty());
            QVERIFY(leftMoves.isEmpty() && rightMoves.isEmpty());
            QVERIFY(published.isEmpty());
            QCOMPARE(presentations, 0);
            QCOMPARE(root->primaryOutput(), left.data());
            QCOMPARE(leftWindow->ownsOutput(), left.data());
            QCOMPARE(rightWindow->ownsOutput(), right.data());
            for (int i : order)
                QCOMPARE(outputs[i]->handle()->commit_seq, commits[i]);

            // Exchange both sources. D and A keep their respective desktops
            // while C and B must both detach before either can be attached.
            hardware->writeOutputGroupMembership(ids[2], first, 4, 4);
            hardware->writeOutputGroupMembership(ids[1], second, 4, 4);
            groups->notifyOutputAvailabilityChanged();
            QVERIFY(left && right);
            QCOMPARE(left->output(), outputs[2]);
            QCOMPARE(right->output(), outputs[1]);
            QCOMPARE(hardware->outputFor(outputs[3]), left.data());
            QCOMPARE(hardware->outputFor(outputs[0]), right.data());
            QCOMPARE(root->primaryOutput(), left.data());
            QVERIFY(leftMoves.isEmpty() && rightMoves.isEmpty());

            for (int i : order)
                hardware->writeOutputGroupMembership(ids[i], {}, 0, 0);
            for (auto *output : outputs) {
                m_extraWOutputs.removeOne(output);
                wlr_output_destroy(output->handle());
            }
            groups->notifyOutputAvailabilityChanged();
            QTRY_COMPARE_WITH_TIMEOUT(hardware->outputs().size(), 2, 5s);
            ++permutations;
        } while (std::next_permutation(order.begin(), order.end()));
        QCOMPARE(permutations, 24);
        client.stop();
        QVERIFY(groups->dissolveGroup(first));
        QVERIFY(groups->dissolveGroup(second));
    }

    void singleOutputTopologyNormalizedAndRestored()
    {
        auto *server = WaylandServer::instance();
        auto *outputManager = server->outputHardware();
        auto *root = server->rootSurfaceContainer();
        auto *layout = root ? root->outputLayout() : nullptr;
        auto *configManager = DConfigManager::instance();
        auto *groupManager = find_server_interface<OutputGroupManagerInterfaceV1>(server);
        QVERIFY(server && outputManager && root && layout && configManager && groupManager);

        for (const auto &group : groupManager->effectiveGroups())
            groupManager->dissolveGroup(group.name);
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        server->globalConfig()->setSingleOutputId(QString());
        server->globalConfig()->setPrimaryOutputId(QString());
        flushConfig(server->globalConfig());

        // Disable and remove the baseline outputs so the layout contains only
        // the two saved outputs under test.
        for (LogicalOutput *base : std::as_const(outputManager->outputs())) {
            if (!base || !base->output())
                continue;
            QVERIFY(base->sourceHead()->disable());
            if (layout->outputs().contains(base->output()))
                layout->remove(base->output());
        }
        QCOMPARE(layout->outputs().size(), 0);

        auto *unsaved = configManager->outputConfig(QStringLiteral("StartupNormSN-TMP"));
        QVERIFY(waitForConfigReady(unsaved));
        QVERIFY(!outputConfigHasPosition(unsaved));

        const QString topId = QStringLiteral("StartupNormSN-TOP");
        const QString botId = QStringLiteral("StartupNormSN-BOT");
        const QString topUuid = QStringLiteral("00000000-0000-0000-0000-000000000201");
        const QString botUuid = QStringLiteral("00000000-0000-0000-0000-000000000202");

        auto *cfgTop = configManager->outputConfig(topId);
        auto *cfgBot = configManager->outputConfig(botId);
        QVERIFY(waitForConfigReady(cfgTop) && waitForConfigReady(cfgBot));

        cfgTop->setUuid(topUuid);
        cfgTop->setWidth(1920);
        cfgTop->setHeight(1080);
        cfgTop->setRefresh(60000);
        cfgTop->setScale(1.0);
        cfgTop->setTransform(WL_OUTPUT_TRANSFORM_NORMAL);
        cfgTop->setX(0);
        cfgTop->setY(0);

        cfgBot->setUuid(botUuid);
        cfgBot->setWidth(1920);
        cfgBot->setHeight(1080);
        cfgBot->setRefresh(60000);
        cfgBot->setScale(1.0);
        cfgBot->setTransform(WL_OUTPUT_TRANSFORM_NORMAL);
        cfgBot->setX(0);
        cfgBot->setY(1080);
        flushConfig(cfgTop);
        flushConfig(cfgBot);

        WOutput *wtop = addHeadlessOutputWithIdentity("StartupNorm", "SN-TOP", 1920, 1080);
        WOutput *wbot = addHeadlessOutputWithIdentity("StartupNorm", "SN-BOT", 1920, 1080);
        QVERIFY(wtop && wbot);

        LogicalOutput *top = outputManager->outputFor(wtop);
        LogicalOutput *bot = outputManager->outputFor(wbot);
        QVERIFY(top && bot);
        QCOMPARE(layout->outputs().size(), 2);
        QCOMPARE(top->geometry().topLeft(), QPointF(0, 0));
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 1080));

        // 1. Unplug top: sole remaining bot must sit at (0, 0) while keeping its
        // persisted multi-screen (0, 1080) coordinate intact.
        m_extraWOutputs.removeOne(wtop);
        wlr_output_destroy(wtop->handle());
        wtop = nullptr;
        QTRY_COMPARE_WITH_TIMEOUT(layout->outputs().size(), 1, 5s);
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 0));
        QCOMPARE(cfgBot->x(), 0LL);
        QCOMPARE(cfgBot->y(), 1080LL);

        // 2. Plugging and unplugging an unsaved temporary output must not drift
        // bot away from (0, 0) or overwrite its saved position.
        WOutput *wtmp = addHeadlessOutputWithIdentity("StartupNorm", "SN-TMP", 1920, 1080);
        QVERIFY(wtmp);
        QTRY_COMPARE_WITH_TIMEOUT(layout->outputs().size(), 2, 5s);
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 0));
        m_extraWOutputs.removeOne(wtmp);
        wlr_output_destroy(wtmp->handle());
        wtmp = nullptr;
        QTRY_COMPARE_WITH_TIMEOUT(layout->outputs().size(), 1, 5s);
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 0));
        QCOMPARE(cfgBot->x(), 0LL);
        QCOMPARE(cfgBot->y(), 1080LL);

        // 3. Re-plug top: multi-screen (0, 0) / (0, 1080) layout is restored.
        wtop = addHeadlessOutputWithIdentity("StartupNorm", "SN-TOP", 1920, 1080);
        QVERIFY(wtop);
        top = outputManager->outputFor(wtop);
        QVERIFY(top);
        QCOMPARE(layout->outputs().size(), 2);
        QCOMPARE(top->geometry().topLeft(), QPointF(0, 0));
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 1080));

        // 4. Copy mode with bot as source and top as mirror normalizes bot to
        // (0, 0); dissolving restores (0, 0) and (0, 1080).
        const QString groupName = groupManager->createGroup(botUuid, { topUuid });
        QVERIFY(!groupName.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Copy, 5s);
        bot = outputManager->findOutputByUuid(botUuid);
        QVERIFY(bot && bot->sourceHead());
        QCOMPARE(layout->outputs().size(), 1);
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 0));
        QCOMPARE(cfgBot->y(), 1080LL);

        QVERIFY(groupManager->dissolveGroup(groupName));
        QTRY_COMPARE_WITH_TIMEOUT(outputManager->mode(), OutputManager::Mode::Extension, 5s);
        QTRY_COMPARE_WITH_TIMEOUT(layout->outputs().size(), 2, 5s);
        top = outputManager->findOutputByUuid(topUuid);
        bot = outputManager->findOutputByUuid(botUuid);
        QVERIFY(top && top->sourceHead() && bot && bot->sourceHead());
        QCOMPARE(top->geometry().topLeft(), QPointF(0, 0));
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 1080));

        // Each axis has its own minimum. An explicitly saved origin on bot
        // must survive both removal and reattachment of the left display.
        for (auto *output : { wtop, wbot }) {
            m_extraWOutputs.removeOne(output);
            wlr_output_destroy(output->handle());
        }
        setOutputConfigPosition(cfgTop, QPoint(-1920, 120));
        setOutputConfigPosition(cfgBot, QPoint(0, 0));
        flushConfig(cfgTop);
        flushConfig(cfgBot);
        QVERIFY(outputConfigHasPosition(cfgBot));
        wtop = addHeadlessOutputWithIdentity("StartupNorm", "SN-TOP");
        wbot = addHeadlessOutputWithIdentity("StartupNorm", "SN-BOT");
        QVERIFY(wtop && wbot);
        top = outputManager->outputFor(wtop);
        bot = outputManager->outputFor(wbot);
        QVERIFY(top && bot);
        QCOMPARE(top->geometry().topLeft(), QPointF(0, 120));
        QCOMPARE(bot->geometry().topLeft(), QPointF(1920, 0));
        m_extraWOutputs.removeOne(wtop);
        wlr_output_destroy(wtop->handle());
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 0));
        wtop = addHeadlessOutputWithIdentity("StartupNorm", "SN-TOP");
        QVERIFY(wtop);
        top = outputManager->outputFor(wtop);
        QVERIFY(top);
        QCOMPARE(top->geometry().topLeft(), QPointF(0, 120));
        QCOMPARE(bot->geometry().topLeft(), QPointF(1920, 0));
        QCOMPARE(outputConfigPosition(cfgTop), QPoint(-1920, 120));
        QCOMPARE(outputConfigPosition(cfgBot), QPoint(0, 0));
        setOutputConfigPosition(cfgBot, QPoint(0, 1080));
        flushConfig(cfgBot);

        // 5. Configured single-output mode targeting bot: unplugging and
        // re-plugging bot disables top and normalizes bot to (0, 0) while
        // preserving cfgBot->y() == 1080.
        server->globalConfig()->setSingleOutputId(botId);
        flushConfig(server->globalConfig());
        m_extraWOutputs.removeOne(wbot);
        wlr_output_destroy(wbot->handle());
        wbot = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(!outputManager->findOutputByUuid(botUuid), 5s);

        wbot = addHeadlessOutputWithIdentity("StartupNorm", "SN-BOT", 1920, 1080);
        QVERIFY(wbot);
        bot = outputManager->outputFor(wbot);
        top = outputManager->findOutputByUuid(topUuid);
        QVERIFY(bot && bot->output() && top && top->output());
        QTRY_COMPARE_WITH_TIMEOUT(layout->outputs().size(), 1, 5s);
        QVERIFY(bot->output()->isEnabled());
        QVERIFY(!top->output()->isEnabled());
        QVERIFY(!layout->outputs().contains(top->output()));
        QCOMPARE(bot->geometry().topLeft(), QPointF(0, 0));
        QCOMPARE(cfgBot->x(), 0LL);
        QCOMPARE(cfgBot->y(), 1080LL);

        server->globalConfig()->setSingleOutputId(QString());
        flushConfig(server->globalConfig());
    }

private:
    static void verifySharedFrame(OutputHead *source, OutputHead *viewer)
    {
        auto *viewport = source->screenViewport();
        auto *target = viewer->screenViewport();
        QVERIFY(viewport && target);
        QCOMPARE(viewer->mirrorSource(), source);
        QCOMPARE(target->depends(), QList<WOutputViewport *> { viewport });
        auto *proxy = viewer->outputItem()->findChild<WQuickTextureProxy *>();
        QVERIFY(proxy);
        QCOMPARE(proxy->sourceItem(), viewport->compositedSource());

        // A forced layer requires a shadow pass. The viewer must follow that
        // final texture without attaching the layer a second time.
        class Marker final : public QQuickPaintedItem
        {
        public:
            using QQuickPaintedItem::QQuickPaintedItem;
            void paint(QPainter *painter) override { painter->fillRect(boundingRect(), Qt::red); }
        };
        Marker overlay(source->outputItem());
        overlay.setSize(QSizeF(32, 32));
        WOutputLayer layer(&overlay);
        layer.setForce(true);
        layer.setOutputs({ viewport });
        layer.setEnabled(true);
        const auto disable = qScopeGuard([&layer] { layer.setEnabled(false); });
        viewport->render(true);
        QVERIFY(viewport->layers().contains(&layer));
        QVERIFY(viewport->hardwareLayers().isEmpty());
        QVERIFY(target->layers().isEmpty());
        QCOMPARE(proxy->sourceItem(), viewport->compositedSource());
        QVERIFY(proxy->sourceItem() != viewport);
        layer.setFlags(WOutputLayer::Cursor);
        viewport->render(true);
        QVERIFY(layer.inOutputsByHardware().isEmpty());
        QVERIFY(target->layers().isEmpty());
        QCOMPARE(proxy->sourceItem(), viewport->compositedSource());
        layer.setEnabled(false);
        viewport->render(true);
        QVERIFY(!viewport->layers().contains(&layer));
        QCOMPARE(proxy->sourceItem(), viewport->compositedSource());
    }

    WOutput *addHeadlessOutputWithIdentity(const QByteArray &model,
                                           const QByteArray &serial,
                                           int width = 1920,
                                           int height = 1080)
    {
        auto *server = WaylandServer::instance();
        g_nextIdentity.model = model;
        g_nextIdentity.serial = serial;
        WOutput *wout = add_headless_output(server->backend(), false, width, height);
        g_nextIdentity.model.clear();
        g_nextIdentity.serial.clear();
        if (wout)
            m_extraWOutputs.append(wout);
        return wout;
    }

    QList<QPointer<WOutput>> m_extraWOutputs;
};

int main(int argc, char *argv[])
{
    qputenv("QML_DISABLE_DISK_CACHE", "1");
    qputenv("TREELAND_DISABLE_WALLPAPER", "1");
    TestEnvironment::quietLogging();

    TestDConfigService dconfigService;
    const auto stopDConfig = qScopeGuard([&dconfigService] { dconfigService.stop(); });
    auto *application = TestEnvironment::startServices(argc, argv, dconfigService);
    if (!application)
        return 1;
    if (!TestEnvironment::registerServices())
        return 1;

    DConfigManager dConfigManager(application);

    auto *globalConfig = dConfigManager.globalConfig();
    auto *cfg1 = dConfigManager.outputConfig(QStringLiteral("HEADLESS-1"));
    auto *cfg2 = dConfigManager.outputConfig(QStringLiteral("HEADLESS-2"));
    if (!waitForConfigReady(globalConfig) || !waitForConfigReady(cfg1)
        || !waitForConfigReady(cfg2)) {
        TestEnvironment::reportSetupFailure("the output DConfig objects did not become ready");
        return 1;
    }

    cfg1->setUuid(QString::fromLatin1(kUuid1));
    cfg2->setUuid(QString::fromLatin1(kUuid2));

    if (singleOutputStartupSeeded()) {
        // Single-output mode as a startup input: no group, HEADLESS-1
        // selected, HEADLESS-2 disabled by the initial output scan (see
        // singleOutputStartupSeeded() and
        // hotplugNonSelectedSingleOutputStaysDisabled()).
        globalConfig->setSingleOutputId(QStringLiteral("HEADLESS-1"));
    } else {
        globalConfig->setOutputGroups(QString::fromLatin1(kStartupGroupName));
        cfg1->setGroupName(QString::fromLatin1(kStartupGroupName));
        cfg1->setJoinTime(1000);
        cfg1->setLastSetSourceTime(2000);

        cfg2->setGroupName(QString::fromLatin1(kStartupGroupName));
        cfg2->setJoinTime(1500);
        cfg2->setLastSetSourceTime(0);
        cfg2->setTransform(WL_OUTPUT_TRANSFORM_90);
    }
    flushConfig(cfg2);

    Treeland::Treeland treeland;

    if (!TestEnvironment::waitForWaylandServer())
        return 1;

    OutputStartupTest test;
    const int result = QTest::qExec(&test, argc, argv);
    dconfigService.stop();
    TestEnvironment::exitProcess(result);
}

#include "main.moc"
