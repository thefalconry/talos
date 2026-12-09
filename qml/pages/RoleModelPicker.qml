// SPDX-License-Identifier: GPL-2.0-only
import QtQuick
import QtQuick.Layouts
import Talos.Native

// The model a background role (the heartbeat) runs on, from that role's backend.
Sheet {
    id: sheet

    title: qsTr("Heartbeat model")
    maxWidth: 460

    property string role: "heartbeat"
    property bool loading: false
    property var options: ({})
    property string query
    property bool saving: false
    property string pending

    readonly property var shown: (options.models || []).filter(
        m => query === "" || m.displayName.toLowerCase().includes(query.toLowerCase())
             || m.id.toLowerCase().includes(query.toLowerCase()))

    function pick(model) {
        saving = true
        pending = model
        App.session.updateConfig({ [role + "Model"]: model }, function (ok) {
            sheet.saving = false
            if (!ok)
                return
            const next = Object.assign({}, sheet.options)
            next.model = model
            sheet.options = next
        })
    }

    onAboutToShow: {
        query = ""
        saving = false
        options = ({})
        loading = true
        App.session.fetchRoleModels(role, function (result) {
            sheet.options = result
            sheet.loading = false
        })
    }

    Spinner {
        visible: sheet.loading
        Layout.alignment: Qt.AlignHCenter
        Layout.topMargin: 20
        Layout.bottomMargin: 20
    }

    Text {
        visible: !sheet.loading
        text: sheet.options.supported === false
              ? qsTr("This Talon can't change the heartbeat's model from here. Update Talon, or set heartbeatModel in talon.json.")
              : sheet.options.error
                ? qsTr("Couldn't list the models: %1").arg(sheet.options.error)
                : qsTr("What the heartbeat runs on, from %1. Chats keep their own models.")
                  .arg(sheet.options.backend || qsTr("its backend"))
        color: sheet.options.error && sheet.options.supported !== false ? Theme.danger
                                                                         : Theme.textSecondary
        font.pixelSize: Theme.small + 1
        wrapMode: Text.Wrap
        Layout.fillWidth: true
    }

    TField {
        visible: !sheet.loading && (sheet.options.models || []).length > 7
        Layout.fillWidth: true
        placeholderText: qsTr("Find a model")
        onTextChanged: sheet.query = text
    }

    ColumnLayout {
        visible: !sheet.loading && sheet.options.supported === true
        Layout.fillWidth: true
        spacing: 2

        Repeater {
            model: [{ id: "", displayName: qsTr("Same as chats"),
                      provider: qsTr("Follows Talon's main model") }].concat(sheet.shown)

            Rectangle {
                id: modelRow
                required property var modelData
                readonly property bool on: modelData.id === (sheet.options.model || "")

                Layout.fillWidth: true
                implicitHeight: 44
                radius: 9
                color: on ? Theme.selected : rowHover.hovered ? Theme.hover : "transparent"

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 12
                    anchors.rightMargin: 12
                    spacing: 10

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 0

                        Text {
                            text: modelRow.modelData.displayName
                            color: Theme.text
                            font.pixelSize: Theme.body
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }
                        Text {
                            text: (modelRow.modelData.provider || "")
                                  + (modelRow.modelData.reasoning ? " · " + qsTr("reasoning") : "")
                            color: Theme.textTertiary
                            font.pixelSize: Theme.small
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }
                    }
                    Spinner {
                        visible: sheet.saving && sheet.pending === modelRow.modelData.id
                        size: 14
                    }
                    Icon {
                        visible: modelRow.on && !sheet.saving
                        name: "check"
                        size: 16
                        color: Theme.accent
                    }
                }
                MouseHover { id: rowHover; cursorShape: Qt.PointingHandCursor }
                TapHandler {
                    enabled: !sheet.saving && !modelRow.on
                    onTapped: sheet.pick(modelRow.modelData.id)
                }
            }
        }
    }
}
