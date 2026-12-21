// Copyright (C) 2024-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include "surface/surfacecontainer.h"

#include <wglobal.h>

WAYLIB_SERVER_USE_NAMESPACE

class LayerSurfaceContainer;

class OutputLayerSurfaceContainer : public SurfaceContainer
{
    Q_OBJECT
public:
    explicit OutputLayerSurfaceContainer(LogicalOutput *output, LayerSurfaceContainer *parent);

    LogicalOutput *output() const;

    void addSurface(SurfaceWrapper *surface) override;
    void removeSurface(SurfaceWrapper *surface) override;

private:
    LogicalOutput *m_output;
};

WAYLIB_SERVER_BEGIN_NAMESPACE
class WOutput;
WAYLIB_SERVER_END_NAMESPACE

class LayerSurfaceContainer : public SurfaceContainer
{
    Q_OBJECT
public:
    explicit LayerSurfaceContainer(SurfaceContainer *parent);

    void addOutput(LogicalOutput *output) override;
    void removeOutput(LogicalOutput *output) override;
    OutputLayerSurfaceContainer *getSurfaceContainer(const LogicalOutput *output) const;
    OutputLayerSurfaceContainer *getSurfaceContainer(const WOutput *output) const;

    void addSurface(SurfaceWrapper *surface) override;
    void removeSurface(SurfaceWrapper *surface) override;

private:
    void addSurfaceToContainer(SurfaceWrapper *surface);
    void updateSurfacesContainer();

    QList<OutputLayerSurfaceContainer *> m_surfaceContainers;
};
