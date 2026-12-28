// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "sessionoutputchannel.h"
#include "output/outputmanager.h"
#include "output/logicaloutput.h"

#include <woutputmanagerv1.h>

SessionOutputChannel::SessionOutputChannel(Session *session, OutputManager *hardware)
    : SessionComponent(session), m_hardware(hardware)
{
}

void SessionOutputChannel::activate()
{
    m_hardware->selectSession(session());
    Q_EMIT connected();
}

void SessionOutputChannel::deactivate()
{
    m_hardware->selectSession(nullptr);
}

void SessionOutputChannel::setScale(WAYLIB_SERVER_NAMESPACE::WOutput *output, qreal scale)
{
    if (isActive())
        m_hardware->setScale(output, scale);
}

void SessionOutputChannel::setPrimary(OutputHead *output)
{
    if (isActive())
        m_hardware->setPrimaryHead(output);
}

void SessionOutputChannel::applyColor(OutputHead *output, qreal brightness, uint32_t temperature,
                                     std::function<void(OutputHead::CommitColorResult)> completed)
{
    if (!isActive()) {
        if (completed)
            completed(OutputHead::CommitColorResult::Failed);
        return;
    }

    output->setOutputColor(brightness, temperature, std::move(completed));
}

void SessionOutputChannel::configure(WAYLIB_SERVER_NAMESPACE::WOutputManagerV1 *protocol,
                                    wlr_output_configuration_v1 *configuration, bool onlyTest)
{
    if (!isActive()) {
        protocol->sendResult(configuration, false);
        return;
    }

    m_hardware->testOrApplyConfiguration(protocol, configuration, onlyTest);
}
