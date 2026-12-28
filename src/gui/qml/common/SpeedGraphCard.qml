// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The speed graph of one stick (#352) with what goes with it: the choice of
// port, the sentence that says in words what the graph shows, the legend and
// the latest figures ("-" where there are none).
ColumnLayout {
    id: root

    // StickPerformanceController.speedSeries
    property var series: ({})
    // The choice changed: scope "this", "port" or "all", and the port for "port".
    signal choiceMade(string scope, string port)

    spacing: Theme.rowSpacing

    readonly property var lines: root.series.lines || []
    readonly property var ports: root.series.ports || []

    // What the choice offers: this port, every other, all.
    readonly property var options: {
        const out = [{text: "This port", scope: "this", port: ""}];
        for (const p of root.ports) {
            if (p !== root.series.currentPort) {
                out.push({text: "Port " + p, scope: "port", port: p});
            }
        }
        out.push({text: "All ports", scope: "all", port: ""});
        return out;
    }
    function latest(write) {
        // By the instant, not by the text: stamps with and without milliseconds do not sort as strings.
        let at = -Infinity, mbps = -1;
        for (const line of root.lines) {
            if (line.write !== write) {
                continue;
            }
            for (const p of line.points) {
                const t = Date.parse(p.atUtc);
                if (t >= at) {
                    at = t;
                    mbps = p.mbps;
                }
            }
        }
        return mbps < 0 ? "-" : Math.round(mbps) + " MB/s";
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.rowSpacing
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            objectName: "speedLatest"
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            wrapMode: Text.WordWrap
            text: "Read " + root.latest(false) + "  ·  Write " + root.latest(true)
        }
        ComboBox {
            id: choice
            objectName: "speedPortChoice"
            visible: root.series.portChoiceAvailable === true
            model: root.options.map(o => o.text)
            // Follows the series, which says which scope it is of.
            currentIndex: {
                const scope = root.series.scope;
                for (let i = 0; i < root.options.length; ++i) {
                    const o = root.options[i];
                    if (o.scope === scope && (scope !== "port" || o.port === root.series.scopePort)) {
                        return i;
                    }
                }
                return 0;
            }
            onActivated: index => root.choiceMade(root.options[index].scope, root.options[index].port)
        }
    }

    Label {
        textFormat: Text.PlainText
        objectName: "speedSentence"
        Layout.fillWidth: true
        visible: (root.series.sentence || "").length > 0
        wrapMode: Text.WordWrap
        color: Theme.warnText
        text: root.series.sentence || ""
    }

    SpeedGraph {
        id: graph
        objectName: "speedGraph"
        Layout.fillWidth: true
        series: root.series
    }

    // What the colours and marks mean, and which dashes are which port.
    Flow {
        objectName: "speedLegend"
        Layout.fillWidth: true
        spacing: Theme.rowSpacing
        visible: root.lines.length > 0
        Label { textFormat: Text.PlainText; objectName: "speedLegendReads"; text: "\u25CF Reads"; color: graph.colourOfKind(false); font.pointSize: Theme.fontSmall }
        Label { textFormat: Text.PlainText; objectName: "speedLegendWrites"; text: "\u25A0 Writes"; color: graph.colourOfKind(true); font.pointSize: Theme.fontSmall }
        Repeater {
            model: root.ports.length > 1 && root.series.scope === "all" ? root.ports : []
            delegate: Label {
                textFormat: Text.PlainText
                required property string modelData
                required property int index
                text: ["\u2500\u2500\u2500", "\u2504\u2504\u2504", "\u00B7 \u00B7 \u00B7", "\u2500 \u00B7 \u2500"][index % 4] + " Port " + modelData
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
            }
        }
    }

    Label {
        textFormat: Text.PlainText
        objectName: "speedNotEnough"
        Layout.fillWidth: true
        visible: root.lines.length > 0 && root.series.enoughForTrend !== true
        color: Theme.textMuted
        font.pointSize: Theme.fontSmall
        text: "Not enough checks yet for a trend."
    }
}
