// SPDX-License-Identifier: GPL-2.0-only
import QtQuick
import QtQuick.Layouts
import Talos.Native

// Signs Talon's backends (Claude, extra Claude accounts, Codex) in again.
Sheet {
    id: sheet

    title: flow ? qsTr("Sign in to %1").arg(flow.label) : qsTr("Backend logins")
    maxWidth: 480

    property bool loading: false
    property var logins: []
    property string error
    property string note
    // The sign-in under way: {provider, label, url, code, needsCode}.
    property var flow: null
    property bool starting: false
    property bool finishing: false

    function refresh() {
        loading = true
        App.session.fetchLogins(function (r) {
            sheet.loading = false
            sheet.error = r.error || ""
            sheet.logins = r.logins || []
        })
    }

    function begin(login) {
        note = ""
        starting = true
        App.session.startLogin(login.provider, function (r) {
            sheet.starting = false
            if (!r.ok) {
                sheet.note = qsTr("Couldn't start signing in to %1: %2").arg(login.label).arg(r.error || "")
                return
            }
            codeField.text = ""
            sheet.flow = { provider: login.provider, label: login.label, url: r.url,
                           code: r.code || "", needsCode: r.needsCode === true }
            sheet.win.openLink(r.url)
        })
    }

    function finish() {
        if (!flow || finishing || (flow.needsCode && codeField.text.trim() === ""))
            return
        finishing = true
        const label = flow.label
        App.session.finishLogin(flow.provider, flow.needsCode ? codeField.text : "", function (r) {
            sheet.finishing = false
            if (r.reason === "pending") {
                sheet.note = qsTr("Still waiting for %1 to finish signing in.").arg(label)
                return
            }
            sheet.flow = null
            sheet.note = r.ok ? qsTr("%1 is signed in.").arg(label)
                       : r.reason === "cancelled" ? qsTr("Signing in to %1 was cancelled.").arg(label)
                       : r.reason === "timeout" ? qsTr("The sign-in page for %1 expired. Try again.").arg(label)
                       : qsTr("Signing in to %1 failed: %2").arg(label).arg(r.error || r.reason || "")
            sheet.refresh()
        })
    }

    function stop() {
        if (flow)
            App.session.cancelLogin(flow.provider)
        flow = null
        note = ""
        refresh()
    }

    onAboutToShow: {
        flow = null
        note = ""
        logins = []
        refresh()
    }
    onClosed: if (flow && !finishing) App.session.cancelLogin(flow.provider)

    Spinner {
        visible: sheet.loading && sheet.logins.length === 0 && !sheet.flow
        Layout.alignment: Qt.AlignHCenter
        Layout.topMargin: 20
        Layout.bottomMargin: 20
    }

    Text {
        visible: text !== ""
        text: sheet.note || (sheet.flow ? "" : sheet.error)
        color: sheet.error && !sheet.note ? Theme.danger : Theme.textSecondary
        font.pixelSize: Theme.small + 1
        wrapMode: Text.Wrap
        Layout.fillWidth: true
    }

    // ── Which login ──────────────────────────────────────────────────────────

    ColumnLayout {
        visible: !sheet.flow
        Layout.fillWidth: true
        spacing: 2

        Repeater {
            model: sheet.logins

            RowLayout {
                id: loginRow
                required property var modelData
                readonly property bool good: modelData.loggedIn && !modelData.expired
                Layout.fillWidth: true
                Layout.topMargin: 4
                Layout.bottomMargin: 4
                spacing: 10

                Rectangle {
                    width: 8; height: 8; radius: 4
                    color: loginRow.good ? Theme.success : Theme.danger
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 0
                    Text {
                        text: loginRow.modelData.label
                        color: Theme.text
                        font.pixelSize: Theme.body
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: loginRow.modelData.summary
                        color: Theme.textTertiary
                        font.pixelSize: Theme.small
                        wrapMode: Text.Wrap
                        Layout.fillWidth: true
                    }
                }
                TButton {
                    compact: true
                    kind: loginRow.good ? "secondary" : "primary"
                    text: loginRow.good ? qsTr("Sign in again") : qsTr("Sign in")
                    enabled: !sheet.starting
                    busy: sheet.starting
                    onClicked: sheet.begin(loginRow.modelData)
                }
            }
        }
    }

    // ── Signing in ───────────────────────────────────────────────────────────

    ColumnLayout {
        visible: !!sheet.flow
        Layout.fillWidth: true
        spacing: 12

        Text {
            text: sheet.flow && sheet.flow.code
                  ? qsTr("Sign in on the page that opened, and enter this code there when it asks:")
                  : sheet.flow && sheet.flow.needsCode
                    ? qsTr("Sign in on the page that opened. It then shows a code: paste it here.")
                    : qsTr("Sign in on the page that opened.")
            color: Theme.textSecondary
            font.pixelSize: Theme.body
            wrapMode: Text.Wrap
            lineHeight: 1.25
            Layout.fillWidth: true
        }
        Text {
            visible: !!(sheet.flow && sheet.flow.code)
            text: sheet.flow ? sheet.flow.code : ""
            color: Theme.text
            font.pixelSize: Theme.body + 6
            font.family: Theme.mono
            font.weight: Font.Medium
            textFormat: Text.PlainText
            Layout.alignment: Qt.AlignHCenter
        }
        TField {
            id: codeField
            visible: !!(sheet.flow && sheet.flow.needsCode)
            Layout.fillWidth: true
            placeholderText: qsTr("Code from the sign-in page")
            enabled: !sheet.finishing
            onAccepted: sheet.finish()
        }
        Text {
            text: qsTr("The page didn't open? <a href=\"open\">Open it again</a> or <a href=\"copy\">copy its link</a>.")
            color: Theme.textTertiary
            linkColor: Theme.accent
            font.pixelSize: Theme.small + 1
            wrapMode: Text.Wrap
            Layout.fillWidth: true
            onLinkActivated: link => link === "copy" ? App.copy(sheet.flow.url)
                                                     : sheet.win.openLink(sheet.flow.url)
            MouseHover { cursorShape: parent.hoveredLink ? Qt.PointingHandCursor : Qt.ArrowCursor }
        }
    }

    footer: [
        TButton {
            visible: !!sheet.flow
            kind: "primary"
            text: sheet.flow && sheet.flow.needsCode ? qsTr("Sign in") : qsTr("I've signed in")
            busy: sheet.finishing
            enabled: !sheet.finishing && !!sheet.flow
                     && (!sheet.flow.needsCode || codeField.text.trim() !== "")
            onClicked: sheet.finish()
        },
        TButton {
            visible: !!sheet.flow
            kind: "ghost"
            text: qsTr("Cancel")
            onClicked: sheet.stop()
        },
        TButton {
            visible: !sheet.flow
            kind: "ghost"
            text: qsTr("Close")
            onClicked: sheet.close()
        }
    ]
}
