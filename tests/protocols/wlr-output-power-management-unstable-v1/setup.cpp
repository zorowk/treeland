// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "core/rootsurfacecontainer.h"
#include "output/logicaloutput.h"
#include "output/outputhead.h"
#include "core/waylandserver.h"
#include "wlr-output-power-management-unstable-v1.h"

#include <woutput.h>
#include <woutputlayout.h>
#include <wlr_all.h>

void protocol_test_setup(WaylandServer *)
{
}

extern "C" void output_power_read_server_state(void *data)
{
    output_power_server_state state {};
    auto *root = WaylandServer::instance()->rootSurfaceContainer();
    const auto outputs = root->outputs();
    state.output_count = outputs.size();
    if (!outputs.isEmpty()) {
        auto *head = outputs.constFirst()->sourceHead();
        if (head && head->output()) {
            state.enabled = head->output()->isEnabled();
            state.active = head->active();
            state.layout_member = root->outputLayout()->outputs().contains(head->output());
        }
    }
    *static_cast<output_power_server_state *>(data) = state;
}

extern "C" void output_power_unplug(void *)
{
    const auto outputs = WaylandServer::instance()->rootSurfaceContainer()->outputs();
    if (outputs.size() == 1 && outputs.first()->output())
        wlr_output_destroy(outputs.first()->output()->handle());
}
