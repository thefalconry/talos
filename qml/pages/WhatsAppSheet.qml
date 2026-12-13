// SPDX-License-Identifier: GPL-2.0-only
import QtQuick
import QtQuick.Layouts
import Talos.Native

// Links WhatsApp to Talon: shows the QR to scan from the phone.
Sheet {
    id: sheet

    title: qsTr("WhatsApp")
    maxWidth: 420

    property bool loading: false
    property var status: ({})
    property string error
    property string note
    // The attempt under way: {qrPng, code}.
    property var pairing: null
    property bool starting: false

    function refresh() {
        loading = true
        App.session.fetchWhatsApp(function (r) {
            sheet.loading = false
            sheet.error = r.error || ""
            sheet.status = r
        })
    }

    function pair() {
        note = ""
        starting = true
        App.session.startWhatsAppPairing(function (r) {
            sheet.starting = false
            if (!r.ok) {
                sheet.note = r.error || qsTr("Couldn't start pairing.")
                return
            }
            sheet.pairing = { qrPng: r.qrPng || "", code: r.code || "" }
            sheet.wait()
        })
    }

    // Talon answers when the phone scans, or "pending" every two minutes.
    function wait() {
        App.session.finishWhatsAppPairing(function (r) {
            if (!sheet.pairing)
                return
            if (r.reason === "pending" && sheet.opened) {
                sheet.wait()
                return
            }
            sheet.pairing = null
            sheet.note = r.ok ? qsTr("Linked as %1.").arg(r.identity)
                       : r.reason === "expired"
                         ? qsTr("That QR expired before it was scanned. If the phone said it couldn't connect, WhatsApp is still rate-limiting: wait an hour and try once more.")
                       : r.reason === "cancelled" || r.reason === "pending" ? ""
                       : qsTr("Pairing failed: %1").arg(r.error || r.reason || "")
            sheet.refresh()
        })
    }

    function stop() {
        if (pairing)
            App.session.cancelWhatsAppPairing()
        pairing = null
        note = ""
        refresh()
    }

    onAboutToShow: {
        pairing = null
        note = ""
        status = {}
        refresh()
    }
    onClosed: if (pairing) {
        App.session.cancelWhatsAppPairing()
        pairing = null
    }

    Spinner {
        visible: sheet.loading && sheet.status.available === undefined
        Layout.alignment: Qt.AlignHCenter
        Layout.topMargin: 20
        Layout.bottomMargin: 20
    }

    Text {
        visible: text !== ""
        text: sheet.note || sheet.error
        color: sheet.error && !sheet.note ? Theme.danger : Theme.textSecondary
        font.pixelSize: Theme.small + 1
        wrapMode: Text.Wrap
        Layout.fillWidth: true
    }

    RowLayout {
        visible: !sheet.pairing && sheet.status.available !== undefined
        Layout.fillWidth: true
        spacing: 10

        Rectangle {
            width: 8; height: 8; radius: 4
            color: sheet.status.linked ? Theme.success : Theme.danger
        }
        Text {
            text: !sheet.status.available ? qsTr("WhatsApp isn't enabled on this Talon.")
                  : sheet.status.linked ? qsTr("Linked and connected. To link a different phone, unlink this device on the phone first.")
                  : qsTr("Not linked. Pair it while you're holding the phone.")
            color: Theme.text
            font.pixelSize: Theme.body
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }
    }

    ColumnLayout {
        visible: !!sheet.pairing
        Layout.fillWidth: true
        spacing: 12

        Text {
            text: qsTr("On the phone, open WhatsApp → ⋮ → Linked devices → Link a device, and scan this within about two minutes.")
            color: Theme.textSecondary
            font.pixelSize: Theme.body
            wrapMode: Text.Wrap
            lineHeight: 1.25
            Layout.fillWidth: true
        }
        Rectangle {
            visible: !!(sheet.pairing && sheet.pairing.qrPng)
            color: "white"
            radius: 8
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: 248
            Layout.preferredHeight: 248

            Image {
                anchors.fill: parent
                anchors.margins: 8
                source: sheet.pairing && sheet.pairing.qrPng ? "data:image/png;base64," + sheet.pairing.qrPng : ""
                fillMode: Image.PreserveAspectFit
                smooth: false
            }
        }
        Text {
            visible: !!(sheet.pairing && sheet.pairing.code)
            text: qsTr("Or link with phone number instead, and enter:")
            color: Theme.textTertiary
            font.pixelSize: Theme.small + 1
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }
        Text {
            visible: !!(sheet.pairing && sheet.pairing.code)
            text: sheet.pairing ? sheet.pairing.code : ""
            color: Theme.text
            font.pixelSize: Theme.body + 6
            font.family: Theme.mono
            font.weight: Font.Medium
            textFormat: Text.PlainText
            Layout.alignment: Qt.AlignHCenter
        }
        RowLayout {
            Layout.alignment: Qt.AlignHCenter
            spacing: 8
            Spinner {}
            Text {
                text: qsTr("Waiting for the phone…")
                color: Theme.textTertiary
                font.pixelSize: Theme.small + 1
            }
        }
    }

    footer: [
        TButton {
            visible: !sheet.pairing && !!sheet.status.available && !sheet.status.linked
            kind: "primary"
            text: qsTr("Pair device")
            busy: sheet.starting
            enabled: !sheet.starting
            onClicked: sheet.pair()
        },
        TButton {
            visible: !!sheet.pairing
            kind: "ghost"
            text: qsTr("Cancel")
            onClicked: sheet.stop()
        },
        TButton {
            visible: !sheet.pairing
            kind: "ghost"
            text: qsTr("Close")
            onClicked: sheet.close()
        }
    ]
}
