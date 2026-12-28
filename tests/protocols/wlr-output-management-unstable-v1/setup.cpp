// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "core/rootsurfacecontainer.h"
#include "output/logicaloutput.h"
#include "output/outputhead.h"
#include "output/outputmanager.h"
#include "server-bridge.h"
#include "session/session.h"
#include "session/sessionmanager.h"
#include "core/waylandserver.h"
#include "treelandconfig.hpp"
#include "treelanduserconfig.hpp"
#include "wlr-output-management-unstable-v1.h"

#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QtGlobal>

#include <wbackend.h>
#include <wlr_all.h>
#include <woutput.h>
#include <woutputhelper.h>
#include <woutputitem.h>
#include <woutputlayout.h>
#include <woutputrenderwindow.h>
#include <woutputviewport.h>
#include <woutputmanagerv1.h>
#include <wsocket.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <pwd.h>
#include <unistd.h>

namespace {
int g_requestCount = 0;
int g_lastRequestTest = -1;
int g_lastRequestTransform = -1;
int g_lastRequestScaleMilli = -1;
std::shared_ptr<Session> g_primarySession;
std::shared_ptr<Session> g_secondarySession;

OutputHead *findHeadByName(const char *name)
{
    if (!name || !*name)
        return nullptr;

    auto *om = WaylandServer::instance() ? WaylandServer::instance()->outputHardware() : nullptr;
    if (!om)
        return nullptr;
    for (auto *output : om->outputs()) {
        if (!output)
            continue;
        for (auto *head : output->heads()) {
            if (head && head->output() && head->output()->name() == QLatin1String(name))
                return head;
        }
    }
    return nullptr;
}

void drainPostedEvents()
{
    // Deliver helper deleteLater() and the queued destroyed callbacks used by
    // output configuration commits without running timers or Wayland sockets.
    for (int i = 0; i < 4; ++i) {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    }
}
}

void protocol_test_setup(WaylandServer *server)
{
    auto *manager = find_server_interface<WOutputManagerV1>(server);
    Q_ASSERT(manager);
    QObject::connect(manager, &WOutputManagerV1::requestTestOrApply, server,
                     [manager](wlr_output_configuration_v1 *config, bool onlyTest) {
                         const auto states = manager->stateListPending(config);
                         ++g_requestCount;
                         g_lastRequestTest = onlyTest;
                         if (states.isEmpty())
                             return;
                         g_lastRequestTransform = static_cast<int>(states.constFirst().transform);
                         g_lastRequestScaleMilli =
                             static_cast<int>(states.constFirst().scale * 1000.0f);
                     });

    // A second account allows the transaction test to interrupt an in-flight
    // configuration through the real account-switch path.
    g_primarySession = server->sessionManager()->globalSession();
    const auto *account = getpwuid(getuid());
    if (account && g_primarySession
        && g_primarySession->username() == QString::fromLocal8Bit(account->pw_name)) {
        account = getpwnam("nobody");
    }
    if (account && g_primarySession) {
        g_secondarySession = server->sessionManager()->ensureSession(
            QStringLiteral("protocol-output-management-transaction"),
            QString::fromLocal8Bit(account->pw_name));
        if (g_secondarySession)
            g_secondarySession->socket()->setEnabled(true);
    }
}

extern "C" void output_management_render(void *)
{
    const auto outputs = WaylandServer::instance()->rootSurfaceContainer()->outputs();
    if (outputs.isEmpty())
        return;

    auto *viewport = outputs.constFirst()->screenViewport();
    // Force the production output frame that commits the queued transaction.
    WaylandServer::instance()->window()->render(viewport, true);
}

extern "C" void output_management_add_transaction_outputs(void *data)
{
    auto *result = static_cast<int *>(data);
    if (result)
        *result = 0;
    // Transaction cases do not exercise the rotation animation timer; applying
    // the requested transform immediately keeps every commit synchronous with
    // the explicit fixture render pass.
    if (g_primarySession && g_primarySession->config())
        g_primarySession->config()->setAnimationOutputRotation(false);
    if (g_secondarySession && g_secondarySession->config())
        g_secondarySession->config()->setAnimationOutputRotation(false);
    auto *server = WaylandServer::instance();
    auto *om = server ? server->outputHardware() : nullptr;
    auto *root = server ? server->rootSurfaceContainer() : nullptr;
    auto *layout = root ? root->outputLayout() : nullptr;
    if (!om || !root || !layout)
        return;

    // The single-head apply persisted its selection. Start the multi-head cases in extension mode.
    server->globalConfig()->setSingleOutputId(QString());
    for (auto *output : om->outputs())
        Q_EMIT output->sourceHead()->cancelPendingRotation();
    // Hold automatic frames after the request has staged its jobs. Synchronous
    // enables still run inside the production request handler.
    auto *manager = find_server_interface<WOutputManagerV1>(server);
    QObject::connect(manager, &WOutputManagerV1::requestTestOrApply, server, [om, server] {
        if (om->configurationPending())
            server->window()->setRenderEnabled(false);
    });
    QObject::connect(om, &OutputManager::configurationChanged, server, [server] {
        server->window()->setRenderEnabled(true);
    });
    const auto ready = [root, layout] {
        return root->outputs().size() >= 3 && layout->outputs().size() >= 3;
    };
    if (ready()) {
        if (result)
            *result = 1;
        return;
    }

    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    timeout.setInterval(10000);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(om, &OutputManager::outputsChanged, &loop, [&loop, ready] {
        if (ready())
            loop.quit();
    });
    const qsizetype missing = qMax<qsizetype>(0, 3 - root->outputs().size());
    for (qsizetype i = 0; i < missing; ++i) {
        if (!add_headless_output(server->backend(), false, 1920, 1080))
            return;
    }
    if (!ready()) {
        timeout.start();
        loop.exec();
    }
    if (result)
        *result = ready() ? 1 : 0;
}

extern "C" void output_management_render_named(void *data)
{
    auto *request = static_cast<output_management_named_request *>(data);
    request->result = 0;
    auto *head = findHeadByName(request->name);
    if (!head)
        return;
    auto *viewport = head->screenViewport();
    auto *window = viewport ? viewport->outputRenderWindow() : nullptr;
    if (!window)
        return;
    window->setRenderEnabled(true);
    window->render(viewport, true);
    window->setRenderEnabled(!WaylandServer::instance()->outputHardware()->configurationPending());
    request->result = 1;
}

extern "C" void output_management_render_all(void *data)
{
    auto *result = static_cast<int *>(data);
    if (result)
        *result = 0;
    auto *server = WaylandServer::instance();
    auto *om = server ? server->outputHardware() : nullptr;
    if (!om)
        return;
    server->window()->setRenderEnabled(true);
    int rendered = 0;
    for (auto *output : om->outputs()) {
        if (!output)
            continue;
        for (auto *head : output->heads()) {
            if (!head)
                continue;
            auto *viewport = head->screenViewport();
            auto *window = viewport ? viewport->outputRenderWindow() : nullptr;
            if (!window)
                continue;
            window->render(viewport, true);
            ++rendered;
        }
    }
    server->window()->setRenderEnabled(!om->configurationPending());
    if (result)
        *result = rendered;
}

extern "C" void output_management_unplug_named(void *data)
{
    auto *request = static_cast<output_management_named_request *>(data);
    request->result = 0;
    auto *head = findHeadByName(request->name);
    auto *native = head && head->output() ? head->output()->handle() : nullptr;
    if (!native)
        return;
    wlr_output_destroy(native);
    drainPostedEvents();
    request->result = 1;
}

extern "C" void output_management_recreate_named(void *data)
{
    auto *request = static_cast<output_management_named_request *>(data);
    request->result = 0;
    auto *head = findHeadByName(request->name);
    if (!head)
        return;
    // Rebuild the presentation while a transaction job is queued. The old
    // helper disappears; its commit job must fail without touching the head.
    head->recreateSourcePresentation();
    head->applyPendingGeometry();
    drainPostedEvents();
    request->result = 1;
}

extern "C" void output_management_disable_named(void *data)
{
    auto *request = static_cast<output_management_named_request *>(data);
    request->result = 0;
    auto *head = findHeadByName(request->name);
    if (!head || !head->output())
        return;
    if (!head->disable())
        return;
    auto *layout = WaylandServer::instance()->rootSurfaceContainer()->outputLayout();
    if (layout && layout->outputs().contains(head->output()))
        layout->remove(head->output());
    request->result = 1;
}

extern "C" void output_management_switch_session(void *data)
{
    auto *result = static_cast<int *>(data);
    if (result)
        *result = 0;
    if (!g_primarySession || !g_secondarySession)
        return;
    auto *manager = WaylandServer::instance()->sessionManager();
    if (!g_secondarySession->isActive()) {
        g_secondarySession->socket()->setEnabled(true);
        manager->updateActiveUserSession(g_secondarySession->username(),
                                         g_secondarySession->id());
    }
    if (result)
        *result = g_secondarySession->isActive() ? 1 : 0;
}

extern "C" void output_management_restore_session(void *data)
{
    auto *result = static_cast<int *>(data);
    if (result)
        *result = 0;
    if (!g_primarySession)
        return;
    auto *manager = WaylandServer::instance()->sessionManager();
    if (!g_primarySession->isActive()) {
        manager->updateActiveUserSession(g_primarySession->username(),
                                         g_primarySession->id());
    }
    if (result)
        *result = g_primarySession->isActive() ? 1 : 0;
}

extern "C" void output_management_read_transaction_state(void *data)
{
    auto *state = static_cast<output_management_transaction_state *>(data);
    *state = {};

    auto *server = WaylandServer::instance();
    auto *om = server ? server->outputHardware() : nullptr;
    auto *root = server ? server->rootSurfaceContainer() : nullptr;
    auto *layout = root ? root->outputLayout() : nullptr;
    if (!om || !root || !layout)
        return;

    state->output_count = root->outputs().size();
    state->layout_count = layout->outputs().size();
    state->active_layout_count = om->activeLayoutOutputs().size();
    if (auto *primary = root->primaryOutput()) {
        state->primary_exists = 1;
        state->primary_enabled = primary->output() && primary->output()->isEnabled() ? 1 : 0;
        if (auto *source = primary->sourceHead(); source && source->output()) {
            snprintf(state->primary_name, sizeof(state->primary_name), "%s",
                     source->output()->name().toUtf8().constData());
        }
    }

    QList<OutputHead *> heads;
    for (auto *output : om->outputs()) {
        if (!output)
            continue;
        for (auto *head : output->heads()) {
            if (head && head->output() && head->output()->handle())
                heads.append(head);
        }
    }
    std::sort(heads.begin(), heads.end(), [](OutputHead *left, OutputHead *right) {
        return left->output()->name() < right->output()->name();
    });
    for (auto *head : heads) {
        if (state->head_count >= OUTPUT_MANAGEMENT_TRANSACTION_MAX_HEADS)
            break;
        auto &entry = state->heads[state->head_count++];
        auto *physical = head->output();
        snprintf(entry.name, sizeof(entry.name), "%s",
                 physical->name().toUtf8().constData());
        entry.enabled = physical->isEnabled() ? 1 : 0;
        entry.active = head->active() ? 1 : 0;
        entry.layout_member = layout->outputs().contains(physical) ? 1 : 0;
        entry.transform = static_cast<int>(physical->orientation());
        entry.scale_milli = static_cast<int>(physical->scale() * 1000.0f);
        if (auto *logical = head->logicalOutput()) {
            const auto geometry = logical->geometry();
            entry.desktop_x = static_cast<int>(geometry.x());
            entry.desktop_y = static_cast<int>(geometry.y());
            entry.desktop_width = static_cast<int>(geometry.width());
            entry.desktop_height = static_cast<int>(geometry.height());
        }
        auto *viewport = head->screenViewport();
        auto *window = viewport ? viewport->outputRenderWindow() : nullptr;
        auto *helper = window ? window->getOutputHelper(viewport) : nullptr;
        if (helper) {
            const auto pending = helper->extraState();
            entry.pending_state = pending ? 1 : 0;
            if (pending)
                entry.pending_scale_milli = static_cast<int>(pending->scale * 1000.0f);
        }
    }
}

extern "C" void output_management_read_server_state(void *data)
{
    output_management_server_state state {};
    const auto outputs = WaylandServer::instance()->rootSurfaceContainer()->outputs();
    state.output_count = outputs.size();

    if (!outputs.isEmpty()) {
        auto *output = outputs.constFirst()->output();
        const auto *item = WOutputItem::getOutputItem(output);
        state.enabled = output->isEnabled();
        state.transform = static_cast<int>(output->orientation());
        state.scale_milli = static_cast<int>(output->scale() * 1000.0f);
        if (item) {
            state.x = static_cast<int>(item->x());
            state.y = static_cast<int>(item->y());
        }
        if (auto *outputHelper = WaylandServer::instance()->window()->getOutputHelper(outputs.constFirst()->screenViewport())) {
            const auto pending = outputHelper->extraState();
            state.pending_state = pending ? 1 : 0;
            if (pending) {
                state.pending_transform = static_cast<int>(pending->transform);
                state.pending_scale_milli = static_cast<int>(pending->scale * 1000.0f);
            }
        }
    }
    state.request_count = g_requestCount;
    state.last_request_test = g_lastRequestTest;
    state.last_request_transform = g_lastRequestTransform;
    state.last_request_scale_milli = g_lastRequestScaleMilli;

    *static_cast<output_management_server_state *>(data) = state;
}
