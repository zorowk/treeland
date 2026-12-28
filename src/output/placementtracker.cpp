// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "placementtracker.h"

#include "common/treelandlogging.h"
#include "core/rootsurfacecontainer.h"
#include "output/logicaloutput.h"
#include "outputmanager.h"
#include "placement/placement.h"

PlacementTracker::PlacementTracker(RootSurfaceContainer *rootContainer,
                                   OutputManager *outputManager,
                                   QObject *parent)
    : QObject(parent)
    , m_rootContainer(rootContainer)
    , m_outputManager(outputManager)
{
    Q_ASSERT(m_rootContainer);
    Q_ASSERT(m_outputManager);

    connect(m_rootContainer, &SurfaceContainer::surfaceAdded, this, &PlacementTracker::add);
    connect(m_rootContainer, &SurfaceContainer::surfaceRemoved, this, &PlacementTracker::remove);

    const auto existing = m_rootContainer->surfaces();
    for (SurfaceWrapper *surface : existing) {
        add(surface);
    }
}

bool PlacementTracker::isCandidateType(const SurfaceWrapper *surface)
{
    return surface
        && (surface->type() == SurfaceWrapper::Type::XdgToplevel
            || surface->type() == SurfaceWrapper::Type::XWayland);
}

bool PlacementTracker::isTrackable(const SurfaceWrapper *surface)
{
    return isCandidateType(surface)
        && !surface->isAboutToRemove()
        && !surface->isIMCandidatePanel()
        && !surface->isSnapMask()
        && surface->surfaceRole() != SurfaceWrapper::SurfaceRole::Overlay
        && surface->surfaceRole() != SurfaceWrapper::SurfaceRole::PrivilegedOverlay;
}

PlacementTracker::WindowData PlacementTracker::dataForWindow(const SurfaceWrapper *surface) const
{
    auto *owns = surface->ownsOutput();
    if (!owns || surface->geometry().isEmpty())
        return {};
    return { owns->geometry(), surface->placementPosition(), surface->interactiveMoveResizeCount() };
}

void PlacementTracker::eraseSurface(SurfaceWrapper *surface)
{
    if (!surface)
        return;

    m_savedWindows.removeOne(surface);
    for (auto it = m_data.begin(); it != m_data.end();) {
        it->remove(surface);
        if (it->isEmpty() && it.key() != m_currentKey)
            it = m_data.erase(it);
        else
            ++it;
    }
}

bool PlacementTracker::canSave(const SurfaceWrapper *surface) const
{
    return m_inhibitCount == 0 && !m_currentKey.isEmpty() && isTrackable(surface);
}

void PlacementTracker::init(const QString &key)
{
    m_currentKey = key;

    if (m_currentKey.isEmpty())
        return;

    auto &dataMap = m_data[m_currentKey];
    for (SurfaceWrapper *surface : std::as_const(m_savedWindows)) {
        if (!isTrackable(surface))
            continue;
        const WindowData data = dataForWindow(surface);
        if (data.isValid())
            dataMap[surface] = data;
    }
}

void PlacementTracker::inhibit()
{
    ++m_inhibitCount;
}

void PlacementTracker::uninhibit()
{
    Q_ASSERT(m_inhibitCount > 0);
    if (m_inhibitCount > 0)
        --m_inhibitCount;
}

void PlacementTracker::add(SurfaceWrapper *surface)
{
    if (!surface || m_savedWindows.contains(surface))
        return;

    connect(surface,
            &SurfaceWrapper::aboutToBeInvalidated,
            this,
            &PlacementTracker::onSurfaceInvalidated,
            Qt::UniqueConnection);
    connect(surface,
            &QObject::destroyed,
            this,
            &PlacementTracker::onSurfaceDestroyed,
            Qt::UniqueConnection);

    // Prelaunched apps enter the workspace as SplashScreen wrappers and convert
    // in-place to XdgToplevel/XWayland without re-emitting surfaceAdded().
    if (surface->type() == SurfaceWrapper::Type::SplashScreen) {
        connect(surface,
                &SurfaceWrapper::typeChanged,
                this,
                &PlacementTracker::onSurfaceTypeChanged,
                Qt::UniqueConnection);
        return;
    }

    if (!isCandidateType(surface))
        return;

    connect(surface, &SurfaceWrapper::geometryChanged,
            this, &PlacementTracker::savePosition, Qt::UniqueConnection);
    connect(surface, &SurfaceWrapper::normalGeometryChanged,
            this, &PlacementTracker::savePosition, Qt::UniqueConnection);
    connect(surface, &SurfaceWrapper::ownsOutputChanged,
            this, &PlacementTracker::savePosition, Qt::UniqueConnection);
    connect(surface, &SurfaceWrapper::interactiveMoveResizeCountChanged,
            this, &PlacementTracker::savePosition, Qt::UniqueConnection);
    connect(surface, &SurfaceWrapper::surfaceRoleChanged,
            this, &PlacementTracker::onSurfaceRoleChanged, Qt::UniqueConnection);

    m_savedWindows.append(surface);

    if (canSave(surface)) {
        const WindowData data = dataForWindow(surface);
        if (data.isValid())
            m_data[m_currentKey][surface] = data;
    }
}

void PlacementTracker::remove(SurfaceWrapper *surface)
{
    if (!surface)
        return;

    // Only stop live tracking when a surface leaves RootSurfaceContainer (e.g.
    // temporary reparenting in ShellHandler): preserve saved layout snapshots
    // and keep lifecycle cleanup wired until aboutToBeInvalidated / destroyed.
    disconnect(surface, &SurfaceWrapper::typeChanged, this, &PlacementTracker::onSurfaceTypeChanged);
    disconnect(surface, &SurfaceWrapper::geometryChanged, this, &PlacementTracker::savePosition);
    disconnect(surface, &SurfaceWrapper::normalGeometryChanged, this, &PlacementTracker::savePosition);
    disconnect(surface, &SurfaceWrapper::ownsOutputChanged, this, &PlacementTracker::savePosition);
    disconnect(surface, &SurfaceWrapper::interactiveMoveResizeCountChanged, this, &PlacementTracker::savePosition);
    disconnect(surface, &SurfaceWrapper::surfaceRoleChanged, this, &PlacementTracker::onSurfaceRoleChanged);
    m_savedWindows.removeOne(surface);
}

void PlacementTracker::restore(const QString &key)
{
    if (key == m_currentKey)
        return;

    if (key.isEmpty()) {
        m_currentKey.clear();
        return;
    }

    QHash<QString, LogicalOutput *> targets;
    const auto activeOutputs = m_outputManager->activeLayoutOutputs();
    for (auto *output : activeOutputs) {
        const auto area = Placement::areaKey(output->geometry());
        // Coincident desktops have no unique spatial target. Keep the live placement.
        targets.insert(area, targets.contains(area) ? nullptr : output);
    }

    auto &dataMap = m_data[key];

    qCDebug(lcTlOutput) << "PlacementTracker::restore layout" << m_currentKey << "->" << key
                        << "trackedWindows" << m_savedWindows.size()
                        << "savedInTarget" << dataMap.size();

    inhibit();
    const auto windows = m_savedWindows;
    for (SurfaceWrapper *surface : windows) {
        if (!isTrackable(surface)) {
            qCDebug(lcTlOutput) << "Skip restore for" << (surface ? surface->appId() : QString())
                                << "reason=untrackable"
                                << "role" << (surface ? static_cast<int>(surface->surfaceRole()) : -1);
            continue;
        }
        if (m_rootContainer->isSurfaceInMoveResize(surface)) {
            qCDebug(lcTlOutput) << "Skip restore for" << surface->appId()
                                << "reason=in-move-resize"
                                << "targetLayout" << key;
            continue;
        }

        const auto saved = dataMap.value(surface);
        if (saved.isValid()
            && saved.interactiveMoveResizeCount == surface->interactiveMoveResizeCount()) {
            if (auto *output = targets.value(Placement::areaKey(saved.area))) {
                qCDebug(lcTlOutput) << "Restoring position for" << surface->appId()
                                    << saved.position << "on" << saved.area;
                surface->restorePosition(output, saved.position);
            }
        }

        // A user move supersedes the old position for this layout.
        if (const WindowData updated = dataForWindow(surface); updated.isValid())
            dataMap[surface] = updated;
        else
            dataMap.remove(surface);
    }
    uninhibit();
    m_currentKey = key;
}

void PlacementTracker::savePosition()
{
    auto *surface = qobject_cast<SurfaceWrapper *>(sender());
    if (!canSave(surface))
        return;

    const auto data = dataForWindow(surface);
    if (data.isValid())
        m_data[m_currentKey][surface] = data;
    else
        m_data[m_currentKey].remove(surface);
}

void PlacementTracker::onSurfaceRoleChanged()
{
    auto *surface = qobject_cast<SurfaceWrapper *>(sender());
    if (!surface)
        return;

    if (!isTrackable(surface)) {
        for (auto &dataMap : m_data) {
            dataMap.remove(surface);
        }
        return;
    }

    if (canSave(surface)) {
        const WindowData data = dataForWindow(surface);
        if (data.isValid())
            m_data[m_currentKey][surface] = data;
    }
}

void PlacementTracker::onSurfaceTypeChanged()
{
    auto *surface = qobject_cast<SurfaceWrapper *>(sender());
    if (!surface || !isCandidateType(surface))
        return;

    disconnect(surface,
               &SurfaceWrapper::typeChanged,
               this,
               &PlacementTracker::onSurfaceTypeChanged);
    add(surface);
}

void PlacementTracker::onSurfaceInvalidated()
{
    if (auto *surface = qobject_cast<SurfaceWrapper *>(sender())) {
        disconnect(surface, nullptr, this, nullptr);
        eraseSurface(surface);
    }
}

void PlacementTracker::onSurfaceDestroyed(QObject *obj)
{
    eraseSurface(static_cast<SurfaceWrapper *>(obj));
}
