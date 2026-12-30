// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include <wbackend.h>
#include <woutput.h>
#include <woutputrenderwindow.h>
#include <woutputviewport.h>
#include <wquicktextureproxy.h>
#include <wrenderhelper.h>
#include <wserver.h>
#include <wlr_all.h>

extern "C" {
#include <wlr/interfaces/wlr_output.h>
}

#include <QGuiApplication>
#include <QQuickRenderControl>
#include <QSGImageNode>
#include <QSGTextureProvider>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTest>

WAYLIB_SERVER_USE_NAMESPACE

class OutputFrameTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void rebindProxyAfterTextureLoss()
    {
        class Provider : public QSGTextureProvider
        {
        public:
            QSGTexture *texture() const override
            {
                ++reads;
                return current;
            }
            QSGTexture *current = nullptr;
            mutable int reads = 0;
        };
        class Source : public QQuickItem
        {
        public:
            bool isTextureProvider() const override { return true; }
            QSGTextureProvider *textureProvider() const override { return &provider; }
            mutable Provider provider;
        };
        class Proxy : public WQuickTextureProxy
        {
        public:
            using WQuickTextureProxy::WQuickTextureProxy;
            using WQuickTextureProxy::updatePaintNode;
        };

        QQuickRenderControl control;
        QQuickWindow window(&control);
        QImage image(16, 16, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::red);
        QScopedPointer<QSGTexture> texture(window.createTextureFromImage(image));
        QVERIFY(texture);
        Source first, second;
        first.provider.current = second.provider.current = texture.data();
        Proxy proxy(window.contentItem());
        proxy.setSourceItem(&first);
        auto *node = proxy.updatePaintNode(nullptr, nullptr);
        QVERIFY(node && node->firstChild());

        // The composited source loses its texture before the next scene sync.
        first.provider.current = nullptr;
        Q_EMIT first.provider.textureChanged();
        QVERIFY(!node->firstChild());
        const int oldReads = first.provider.reads;
        proxy.setSourceItem(&second);
        node = proxy.updatePaintNode(node, nullptr);
        QScopedPointer<QSGNode> cleanup(node);
        QCOMPARE(first.provider.reads, oldReads);
        QVERIFY(node && node->firstChild());
        auto *child = static_cast<QSGImageNode *>(node->firstChild());
        QCOMPARE(child->texture(), texture.data());
        Q_EMIT first.provider.textureChanged();
        QCOMPARE(node->firstChild(), child);
        second.provider.current = nullptr;
        Q_EMIT second.provider.textureChanged();
        QVERIFY(!node->firstChild());
    }

    void nativeFramesOnlyCommitTheirOutput()
    {
        WServer server;
        auto *backend = server.attach<WBackend>();
        server.start();
        auto *renderer = WRenderHelper::createRenderer(backend->handle());
        QVERIFY(renderer);
        const auto rendererCleanup = qScopeGuard([&] { wlr_renderer_destroy(renderer); });
        auto *allocator = wlr_allocator_autocreate(backend->handle(), renderer);
        QVERIFY(allocator);
        const auto allocatorCleanup = qScopeGuard([&] { wlr_allocator_destroy(allocator); });
        QVERIFY(wlr_backend_start(backend->handle()));
        const auto outputs = backend->outputList();
        QCOMPARE(outputs.size(), 2);

        WOutputRenderWindow window;
        window.setWidth(128);
        window.setHeight(64);
        window.init(renderer, allocator);
        WOutputViewport a(window.contentItem());
        WOutputViewport b(window.contentItem());
        a.setOutput(outputs[0]);
        b.setOutput(outputs[1]);
        for (int i = 0; i < outputs.size(); ++i) {
            wlr_output_state state;
            wlr_output_state_init(&state);
            const auto stateCleanup = qScopeGuard([&] { wlr_output_state_finish(&state); });
            wlr_output_state_set_custom_mode(&state, 64, 64, i == 0 ? 60000 : 144000);
            wlr_output_state_set_enabled(&state, true);
            QVERIFY(wlr_output_commit_state(outputs[i]->handle(), &state));
        }

        QSignalSpy rendered(&window, &WOutputRenderWindow::renderEnd);
        auto prepare = [&] {
            // Both outputs are dirty and ready. Emit frames explicitly rather
            // than dispatching the headless backend's refresh timers.
            a.update();
            b.update();
            for (auto *output : outputs)
                output->handle()->frame_pending = false;
            rendered.clear();
        };

        prepare();
        wlr_output_send_frame(outputs[0]->handle());
        QCOMPARE(rendered.size(), 1);
        QCOMPARE(qvariant_cast<QList<QPointer<WOutput>>>(rendered.takeFirst().first()),
                 QList<QPointer<WOutput>>{outputs[0]});

        prepare();
        wlr_output_send_frame(outputs[1]->handle());
        QCOMPARE(rendered.size(), 1);
        QCOMPARE(qvariant_cast<QList<QPointer<WOutput>>>(rendered.takeFirst().first()),
                 QList<QPointer<WOutput>>{outputs[1]});
    }
};

int main(int argc, char **argv)
{
    qputenv("WLR_BACKENDS", "headless");
    qputenv("WLR_HEADLESS_OUTPUTS", "2");
    qputenv("QT_QUICK_BACKEND", "software");
    WServer::initializeQPA();
    QGuiApplication app(argc, argv);
    OutputFrameTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "main.moc"
