// Copyright (C) 2024-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

import QtQuick
import Treeland
import Waylib.Server

OutputItem {
    id: outputItem

    required property QtObject sourceHead
    readonly property SourceOutput targetOutputItem: sourceHead?.outputItem instanceof SourceOutput
                                                      ? sourceHead.outputItem : null
    // Treeland::LogicalOutput wrapper, assigned by the owning logical output.
    property QtObject treelandOutput
    property QtObject outputHead
    property OutputViewport screenViewport: viewport

    property OutputViewport sourceScreenViewport: targetOutputItem?.screenViewport ?? null

    readonly property size sourcePixelSize: outputHead?.frameSize ?? Qt.size(0, 0)
    readonly property rect bounds: outputHead?.contentRect ?? Qt.rect(0, 0, 0, 0)

    devicePixelRatio: output?.scale ?? 1

    Rectangle {
        id: content
        anchors.fill: parent
        color: "black"

        TextureProxy {
            id: proxy
            sourceItem: sourceScreenViewport?.compositedSource ?? sourceScreenViewport
            // The viewport texture is unrotated. Rotate it once around the
            // center of the fitted area in the target item's logical units.
            rotation: sourceScreenViewport?.rotation ?? 0
            readonly property int orientation: sourceScreenViewport?.output?.orientation ?? WaylandOutput.Normal
            readonly property bool transposed: orientation === WaylandOutput.R90
                                               || orientation === WaylandOutput.R270
            readonly property real fittedWidth: content.width * outputItem.bounds.width
            readonly property real fittedHeight: content.height * outputItem.bounds.height
            width: transposed ? fittedHeight : fittedWidth
            height: transposed ? fittedWidth : fittedHeight
            x: content.width * outputItem.bounds.x + (fittedWidth - width) / 2
            y: content.height * outputItem.bounds.y + (fittedHeight - height) / 2
            sourceRect: Qt.rect(0, 0, sourcePixelSize.width, sourcePixelSize.height)
            smooth: true
            transformOrigin: Item.Center
        }
    }

    OutputViewport {
        id: viewport

        anchors.centerIn: parent
        depends: sourceScreenViewport ? [sourceScreenViewport] : []
        devicePixelRatio: outputItem.devicePixelRatio
        input: content
        output: outputItem.output
    }

    function invalidate() {
        viewport.invalidate()
    }
}
