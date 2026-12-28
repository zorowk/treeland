// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include "core/shellhandler.h"
#include "core/waylandserver.h"
#include "surface/surfacewrapper.h"
#include "xdg-toplevel-client.h"

#include <QEventLoop>
#include <QPointer>
#include <QTimer>

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class HeadlessClientDriver : public QObject
{
    Q_OBJECT
public:
    explicit HeadlessClientDriver(const QByteArray &socketName, QObject *parent = nullptr)
        : QObject(parent)
        , m_socketName(socketName)
        , m_shared(std::make_shared<Shared>())
    {
    }

    ~HeadlessClientDriver() override { stop(); }

    bool start()
    {
        m_thread = std::thread(&HeadlessClientDriver::run, m_socketName, m_shared, QPointer<HeadlessClientDriver>(this));
        waitUntil([this] { return m_shared->started; }, 10000);
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        return m_shared->started && m_shared->connected;
    }

    void stop()
    {
        if (!m_thread.joinable())
            return;
        {
            std::lock_guard<std::mutex> lock(m_shared->mutex);
            m_shared->quit = true;
        }
        m_shared->cv.notify_all();
        waitUntil([this] { return m_shared->exited.load(); }, 5000);
        if (m_shared->exited.load()) {
            m_thread.join();
        } else {
            std::fprintf(stderr, "HeadlessClientDriver: thread did not exit in time\n");
            m_thread.detach();
        }
    }

    bool createWindow(int width, int height)
    {
        quint64 id = 0;
        {
            std::lock_guard<std::mutex> lock(m_shared->mutex);
            id = ++m_shared->nextCmdId;
            m_shared->queue.push_back({ id, width, height });
        }
        m_shared->cv.notify_all();
        const bool done = waitUntil([this, id] {
            return m_shared->completedId >= id || !m_shared->connected;
        }, 10000);
        if (!done)
            return false;
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        return m_shared->lastOk;
    }

    bool roundtrip()
    {
        return createWindow(0, 0);
    }

Q_SIGNALS:
    void stateUpdated();

private:
    struct Command
    {
        quint64 id = 0;
        int width = 0;
        int height = 0;
    };

    struct Shared
    {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<Command> queue;
        std::atomic<bool> exited { false };
        bool started = false;
        bool connected = false;
        bool quit = false;
        bool lastOk = false;
        quint64 nextCmdId = 0;
        quint64 completedId = 0;
    };

    template<typename Pred>
    bool waitUntil(Pred &&pred, int timeoutMs)
    {
        {
            std::lock_guard<std::mutex> lock(m_shared->mutex);
            if (pred())
                return true;
        }
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        connect(this, &HeadlessClientDriver::stateUpdated, &loop, [&] {
            std::lock_guard<std::mutex> lock(m_shared->mutex);
            if (pred())
                loop.quit();
        });
        timeout.start(timeoutMs);
        loop.exec();
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        return pred();
    }

    static void notify(const QPointer<HeadlessClientDriver> &self)
    {
        if (self) {
            QMetaObject::invokeMethod(self, [self] {
                if (self)
                    Q_EMIT self->stateUpdated();
            }, Qt::QueuedConnection);
        }
    }

    static void run(QByteArray socketName,
                    std::shared_ptr<Shared> shared,
                    QPointer<HeadlessClientDriver> self)
    {
        client_connection conn {};
        std::vector<std::unique_ptr<xdg_toplevel_client>> windows;
        const bool ok = client_connect(&conn, socketName.constData()) != 0;
        if (!ok) {
            std::fprintf(stderr,
                         "HeadlessClientDriver: client_connect('%s') failed (display=%p, errno=%d: %s)\n",
                         socketName.constData(),
                         static_cast<void *>(conn.display),
                         errno,
                         std::strerror(errno));
            if (conn.display)
                client_disconnect(&conn);
        }
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            shared->connected = ok;
            shared->started = true;
        }
        shared->cv.notify_all();
        notify(self);
        if (!ok) {
            shared->exited = true;
            notify(self);
            return;
        }

        while (true) {
            Command cmd {};
            {
                std::unique_lock<std::mutex> lock(shared->mutex);
                shared->cv.wait(lock, [&shared] { return shared->quit || !shared->queue.empty(); });
                if (shared->quit && shared->queue.empty())
                    break;
                cmd = shared->queue.front();
                shared->queue.pop_front();
            }

            bool cmdOk = false;
            if (cmd.width > 0 && cmd.height > 0) {
                auto win = std::make_unique<xdg_toplevel_client>();
                cmdOk = xdg_toplevel_client_create_with_solid_buffer(
                            &conn, win.get(), cmd.width, cmd.height, 0xff4488ccu)
                    != 0;
                if (cmdOk) {
                    wl_display_roundtrip(conn.display);
                    windows.push_back(std::move(win));
                }
            } else {
                cmdOk = wl_display_roundtrip(conn.display) >= 0;
            }

            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                shared->lastOk = cmdOk;
                shared->completedId = cmd.id;
            }
            shared->cv.notify_all();
            notify(self);
        }

        for (auto &win : windows) {
            xdg_toplevel_client_destroy(win.get());
        }
        wl_display_flush(conn.display);
        client_disconnect(&conn);
        shared->exited = true;
        notify(self);
    }

    QByteArray m_socketName;
    std::shared_ptr<Shared> m_shared;
    std::thread m_thread;
};

inline SurfaceWrapper *createMappedWindow(HeadlessClientDriver &client, int width, int height)
{
    auto *server = WaylandServer::instance();
    QObject observer;
    SurfaceWrapper *created = nullptr;
    QObject::connect(server->shellHandler(),
                     &ShellHandler::surfaceWrapperAdded,
                     &observer,
                     [&created](SurfaceWrapper *wrapper) {
                         if (wrapper->type() == SurfaceWrapper::Type::XdgToplevel)
                             created = wrapper;
                     },
                     Qt::SingleShotConnection);

    if (!client.createWindow(width, height))
        return nullptr;

    QEventLoop waitLoop;
    QTimer pollTimer;
    QTimer timeoutTimer;
    timeoutTimer.setSingleShot(true);
    const auto isMapped = [&created] {
        return created && created->hasInitializeContainer()
            && !created->geometry().isEmpty();
    };
    QObject::connect(&pollTimer, &QTimer::timeout, &waitLoop, [&waitLoop, &isMapped] {
        if (isMapped())
            waitLoop.quit();
    });
    QObject::connect(&timeoutTimer, &QTimer::timeout, &waitLoop, &QEventLoop::quit);
    if (!isMapped()) {
        pollTimer.start(20);
        timeoutTimer.start(10000);
        waitLoop.exec();
    }
    return isMapped() ? created : nullptr;
}
