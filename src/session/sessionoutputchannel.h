// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include "output/logicaloutput.h"
#include "sessioncomponent.h"

#include <wglobal.h>

class LogicalOutput;
class OutputManager;

struct wlr_output_configuration_v1;

WAYLIB_SERVER_BEGIN_NAMESPACE
class WOutputManagerV1;
class WOutput;
WAYLIB_SERVER_END_NAMESPACE

class SessionOutputChannel : public SessionComponent
{
    Q_OBJECT
public:
    SessionOutputChannel(Session *session, OutputManager *hardware);

    void setScale(WAYLIB_SERVER_NAMESPACE::WOutput *output, qreal scale);
    void setPrimary(OutputHead *output);
    void applyColor(OutputHead *output, qreal brightness, uint32_t temperature,
                    std::function<void(OutputHead::CommitColorResult)> completed);
    void configure(WAYLIB_SERVER_NAMESPACE::WOutputManagerV1 *protocol,
                   wlr_output_configuration_v1 *configuration, bool onlyTest);

Q_SIGNALS:
    void connected();

protected:
    void activate() override;
    void deactivate() override;

private:
    OutputManager *const m_hardware = nullptr;
};
