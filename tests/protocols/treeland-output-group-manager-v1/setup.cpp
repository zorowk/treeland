// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
#include "core/rootsurfacecontainer.h"
#include "core/waylandserver.h"
#include "dconfig/outputconfigext.h"
#include "modules/output-group/outputgroupmanagerinterfacev1.h"
#include "output/logicaloutput.h"
#include "output/outputmanager.h"
#include "server-bridge.h"
#include "treeland-output-group-manager-v1.h"
#include "treelandconfig.hpp"

#include <QObject>

#include <cstdio>
#include <cstring>

#include <wbackend.h>
#include <woutput.h>
#include <woutputmanagerv1.h>
#include <woutputrenderwindow.h>
#include <wlr_all.h>

namespace {
void appendSpaceSeparated(char *target, size_t size, const QString &value)
{
    const QByteArray raw = value.toUtf8();
    const size_t used = strlen(target);
    if (used + raw.size() + 2 > size)
        return;
    if (used)
        target[used] = ' ';
    memcpy(target + used + (used ? 1 : 0), raw.constData(), raw.size());
    target[used + (used ? 1 : 0) + raw.size()] = '\0';
}

output_group_server_state readState(WaylandServer *server)
{
    output_group_server_state state {};
    state.pending = server->outputHardware()->configurationPending();
    if (auto *primary = server->rootSurfaceContainer()->primaryOutput())
        snprintf(state.primary, sizeof(state.primary), "%s", primary->uuid().toUtf8().constData());
    QList<OutputHead *> heads;
    for (auto *output : server->rootSurfaceContainer()->outputs()) {
        if (output)
            heads.append(output->heads());
    }
    state.output_count = heads.size();
    if (state.output_count > OUTPUT_GROUP_TEST_MAX_OUTPUTS)
        state.output_count = OUTPUT_GROUP_TEST_MAX_OUTPUTS;

    for (int i = 0; i < state.output_count; ++i) {
        OutputHead *head = heads.at(i);
        state.proxy_index[i] = -1;
        if (!head || !head->output())
            continue;
        auto *owner = qobject_cast<LogicalOutput *>(head->logicalOutput());
        snprintf(state.uuids[i], OUTPUT_GROUP_TEST_MAX_NAME, "%s", head->uuid().toUtf8().constData());
        state.is_enabled[i] = head->output()->isEnabled() ? 1 : 0;
        state.width[i] = head->output()->size().width();
        state.height[i] = head->output()->size().height();
        state.transform[i] = static_cast<int>(head->output()->orientation());
        state.scale[i] = head->output()->scale();
        state.active[i] = head->active();
        state.commits[i] = head->output()->handle()->commit_seq;
        state.fallback[i] = head->output()->frameOutput() != head->output();
        const auto saved = outputConfigPosition(head->config());
        state.saved_x[i] = saved.x();
        state.saved_y[i] = saved.y();
        state.has_position[i] = outputConfigHasPosition(head->config());
        state.is_source[i] = owner && owner->sourceHead() == head ? 1 : 0;
        state.is_copy[i] = state.is_source[i] ? 0 : 1;
        if (state.is_copy[i]) {
            OutputHead *sourceHead = owner ? owner->sourceHead() : nullptr;
            for (int j = 0; j < state.output_count; ++j) {
                if (heads.at(j) == sourceHead)
                    state.proxy_index[i] = j;
            }
        }
    }

    if (auto *manager = find_server_interface<OutputGroupManagerInterfaceV1>(server)) {
        const auto groups = manager->effectiveGroups();
        state.group_count = groups.size();
        for (const auto &group : groups) {
            appendSpaceSeparated(state.group_names, sizeof(state.group_names), group.name);
            appendSpaceSeparated(state.group_sources, sizeof(state.group_sources), group.sourceUuid);
        }
    }
    return state;
}

bool g_configNormalized = false;

void normalizeInitialOutputConfig(WaylandServer *server)
{
    // The protocol test asserts the bind-time group dump is empty, so drop any
    // group persisted by an earlier run. Group membership left behind on the
    // outputs' own configurations is cleared lazily by the compositor once it
    // recomputes the effective state.
    server->globalConfig()->setOutputGroups(QString());
    g_configNormalized = true;
}

// The harness starts the headless outputs disabled. The protocol only accepts
// connected *and enabled* outputs, so the fixture turns them on like a user
// session would.
void ensureOutputsEnabled(WaylandServer *server)
{
    for (auto *output : server->rootSurfaceContainer()->outputs()) {
        if (!output)
            continue;
        for (auto *head : output->heads()) {
            if (head && head->output() && !head->output()->isEnabled())
                head->enable();
        }
    }
}
} // namespace

void protocol_test_setup(WaylandServer *server)
{
    // Copy mode mirrors existing outputs, so the fixture needs four real
    // backend outputs: two groups with a source and a mirror each. The harness
    // already provides one output.
    for (int i = 0; i < OUTPUT_GROUP_TEST_MAX_OUTPUTS - 1; ++i)
        add_headless_output(server->backend(), false);

    auto *config = server->globalConfig();
    if (config->isInitializeSucceeded()) {
        normalizeInitialOutputConfig(server);
    } else {
        QObject::connect(config,
                         &TreelandConfig::configInitializeSucceed,
                         server,
                         [server](auto *) { normalizeInitialOutputConfig(server); });
    }
}

extern "C" bool protocol_test_ready(WaylandServer *server)
{
    ensureOutputsEnabled(server);
    return g_configNormalized
        && server->rootSurfaceContainer()->outputs().size() == OUTPUT_GROUP_TEST_MAX_OUTPUTS;
}

// The fixture can enable or disable an output by uuid, like an unplug or a
// user turning a screen off. Disabling is followed by an availability
// notification so the compositor re-evaluates the output groups.
extern "C" void output_group_set_output_enabled(void *data)
{
    auto *request = static_cast<output_group_output_state *>(data);
    auto *server = WaylandServer::instance();
    const QString uuid = QString::fromUtf8(request->uuid);

    for (auto *output : server->rootSurfaceContainer()->outputs()) {
        if (!output)
            continue;
        for (auto *head : output->heads()) {
            if (!head || !head->output() || head->uuid() != uuid)
                continue;

            if (request->enabled == head->active())
                break;

            if (request->enabled) {
                head->enable();
            } else if (!head->disable()) {
                return;
            }
            break;
        }
    }

    if (auto *manager = find_server_interface<OutputGroupManagerInterfaceV1>(server))
        manager->notifyOutputAvailabilityChanged();
}

extern "C" void output_group_render(void *data)
{
    Q_UNUSED(data);
    const auto &outputs = WaylandServer::instance()->rootSurfaceContainer()->outputs();

    // Force the production output frames that commit a queued output-management
    // transaction, so a wlr-output-management apply can complete in the test.
    // Every physical head is rendered: which one carries the commit job depends
    // on the order the outputs were registered in.
    for (auto *output : outputs) {
        if (!output)
            continue;
        for (auto *head : output->heads()) {
            if (head && head->screenViewport())
                WaylandServer::instance()->window()->render(head->screenViewport(), true);
        }
    }
}

extern "C" void output_group_read_state(void *data)
{
    *static_cast<output_group_server_state *>(data) = readState(WaylandServer::instance());
}

// Stop automatic frames after apply has staged the jobs. A synchronous
// enable of a sleeping connector still runs inside the request handler.
extern "C" void output_group_hold_next_apply(void *)
{
    auto *server = WaylandServer::instance();
    auto *manager = find_server_interface<WOutputManagerV1>(server);
    Q_ASSERT(manager);
    QObject::connect(manager, &WOutputManagerV1::requestTestOrApply, server, [server] {
        if (server->outputHardware()->configurationPending())
            server->window()->setRenderEnabled(false);
    }, Qt::SingleShotConnection);
}

extern "C" void output_group_schedule_frames(void *)
{
    auto *window = WaylandServer::instance()->window();
    window->setRenderEnabled(true);
}

// Drop a queued helper just as in the output-management partial failure test.
extern "C" void output_group_recreate_source(void *data)
{
    auto *server = WaylandServer::instance();
    const auto uuid = QString::fromUtf8(static_cast<const char *>(data));
    auto *head = server->outputHardware()->outputHeadByUuid(uuid);
    if (head) {
        head->recreateSourcePresentation();
        head->applyPendingGeometry();
    }
    output_group_schedule_frames(nullptr);
}
