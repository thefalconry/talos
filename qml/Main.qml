// SPDX-License-Identifier: GPL-2.0-only
import QtQuick
import QtQuick.Controls.Basic as C
import QtQuick.Layouts
import Talos.Native

C.ApplicationWindow {
    id: root

    // Shown from C++ once everything is wired (or kept hidden for the tray).
    visible: false
    width: App.mobile ? 412 : App.prefs.windowWidth
    height: App.mobile ? 892 : App.prefs.windowHeight
    minimumWidth: 340
    minimumHeight: 460
    color: Theme.bg
    // The stock controls (scroll bars, tooltips, selections) are drawn from
    // the window's palette, so the window wears the theme too.
    palette {
        window: Theme.bg
        windowText: Theme.text
        base: Theme.surface
        alternateBase: Theme.sunken
        text: Theme.text
        button: Theme.surface
        buttonText: Theme.text
        brightText: Theme.accentInk
        placeholderText: Theme.textTertiary
        toolTipBase: Theme.raised
        toolTipText: Theme.text
        light: Theme.raised
        midlight: Theme.border
        mid: Theme.borderStrong
        dark: Theme.textTertiary
        highlight: Theme.accent
        highlightedText: Theme.accentInk
        link: Theme.accent
        linkVisited: Theme.accent
        accent: Theme.accent
    }
    // A locked app does not name the open conversation in the task switcher.
    title: App.session.chat.title && !App.lock.locked
           ? App.session.chat.title + " · " + App.session.botName : App.session.botName

    readonly property bool narrow: width < Theme.narrowBelow

    // A phone draws the app edge to edge: the status bar, the gesture bar
    // and the on-screen keyboard sit on top of the window, and the layout
    // keeps its controls out from under them.
    // SafeArea exists from Qt 6.9; on an older Qt this is nothing at all
    // rather than an error in every binding below.
    readonly property var safeArea: contentItem.SafeArea
    readonly property var safe: safeArea ? safeArea.margins : null
    /// How much of the window the keyboard covers, as the system reports it
    /// this instant. Where the system has already made the window shorter,
    /// the keyboard starts below it and this is nothing.
    /// Qt's Android backend reports keyboardRectangle in physical device
    /// pixels while Window/Item geometry is in logical device-independent
    /// pixels; scale by 1 / Screen.devicePixelRatio when physical coordinates
    /// are detected, and measure against contentItem's bottom edge so OS
    /// adjustResize and QML insetBottom never double-compensate.
    readonly property real keyboardNow: {
        if (!App.mobile || !Qt.inputMethod.visible)
            return 0
        const r = Qt.inputMethod.keyboardRectangle
        if (r.height <= 0)
            return 0
        const dpr = Screen.devicePixelRatio > 0 ? Screen.devicePixelRatio : 1
        const scale = (r.y > height || r.height > height || r.width > width) ? (1 / dpr) : 1
        const contentBottom = contentItem.y + contentItem.height
        const covered = contentBottom - r.y * scale
        return covered > 1 ? Math.min(contentItem.height, covered) : 0
    }
    /// The same, steadied. Moving between a text field and a password
    /// field, the keyboard reports itself gone for a moment and then back.
    /// Following that blink would grow the page, pull every scrolled view
    /// back to the top, and leave the field being typed into behind the
    /// keyboard once it returns. So room for the keyboard is made at once,
    /// updated immediately while the keyboard stays visible (so an OS
    /// adjustResize shrink is never double-counted), and given back only
    /// once the keyboard has stayed away.
    property real keyboardOverlap: 0
    onKeyboardNowChanged: {
        if (keyboardNow >= keyboardOverlap
                || (Qt.inputMethod.visible && Qt.inputMethod.keyboardRectangle.height > 0)) {
            keyboardSettle.stop()
            keyboardOverlap = keyboardNow
        } else {
            keyboardSettle.interval = typingItem ? 180 : 80
            keyboardSettle.restart()
        }
    }
    Timer {
        id: keyboardSettle
        onTriggered: root.keyboardOverlap = root.keyboardNow
    }
    /// The bars alone, without the keyboard.
    readonly property real barBottom: App.mobile && safe ? safe.bottom : 0
    readonly property real insetTop: App.mobile && safe ? safe.top : 0
    readonly property real insetBottom: App.mobile ? Math.max(barBottom, keyboardOverlap) : 0
    readonly property real insetLeft: App.mobile && safe ? safe.left : 0
    readonly property real insetRight: App.mobile && safe ? safe.right : 0

    /// The same four for what is laid out over the whole window: sheets,
    /// menus, the lock screen and the other popups. From Qt 6.9 the window
    /// keeps its own content clear of the bars, so the insets above say
    /// nothing of them (they are measured inside that content); a popup
    /// is not inside it, and has to add where the content was put.
    readonly property real overTop: App.mobile ? contentItem.y + insetTop : 0
    readonly property real overBottom: App.mobile
        ? height - contentItem.y - contentItem.height + insetBottom : 0
    readonly property real overLeft: App.mobile ? contentItem.x + insetLeft : 0
    readonly property real overRight: App.mobile
        ? width - contentItem.x - contentItem.width + insetRight : 0

    /// The text field being typed into, if any.
    readonly property Item typingItem: {
        const item = activeFocusItem
        return item && item.cursorRectangle !== undefined && item.readOnly !== true ? item : null
    }
    // Whenever the field, the keyboard or the window changes, scroll the
    // field back into sight: a phone keyboard covers half the screen, and
    // nothing else moves a form's fields out from under it.
    onTypingItemChanged: revealSoon()
    onInsetBottomChanged: revealSoon()
    onHeightChanged: revealSoon()
    Connections {
        target: Qt.inputMethod
        function onVisibleChanged() {
            if (Qt.inputMethod.visible)
                root.revealSoon()
        }
        function onKeyboardRectangleChanged() {
            if (Qt.inputMethod.visible)
                root.revealSoon()
        }
    }
    function revealSoon() {
        if (App.mobile && typingItem) {
            revealTimer.restart()
            revealLateTimer.restart()
        }
    }
    // A beat later, once the layouts have taken the new size, and once more
    // after the platform IME open animation (~250ms on Android) finishes.
    Timer {
        id: revealTimer
        interval: 60
        onTriggered: root.revealTyping()
    }
    Timer {
        id: revealLateTimer
        interval: 280
        onTriggered: root.revealTyping()
    }
    NumberAnimation {
        id: revealScroll
        property: "contentY"
        duration: 180
        easing.type: Easing.OutCubic
    }
    /// Scroll each view that holds the field being typed into, innermost
    /// first, just far enough that the field shows with its label above
    /// it. A field taller than half the view (a long message) shows the
    /// line with the cursor instead.
    function revealTyping() {
        const item = typingItem
        if (!item || !item.visible)
            return
        const views = []
        for (let view = item.parent; view; view = view.parent) {
            // A Flickable, ListView or the inside of a ScrollView, and not
            // one the person is dragging with a finger at this moment.
            if (view.contentY !== undefined && view.flickableDirection !== undefined
                    && view.height > 0 && view.interactive && !view.dragging) {
                if (view.moving)
                    view.cancelFlick()
                views.push(view)
            }
        }
        // One view glides there. Nested ones jump, each in turn, since
        // moving an inner one shifts where the field sits in the outer.
        if (views.length === 1) {
            const y = revealPosition(item, views[0])
            if (y !== null) {
                revealScroll.stop()
                revealScroll.target = views[0]
                revealScroll.to = y
                revealScroll.start()
            }
            return
        }
        for (const view of views) {
            const y = revealPosition(item, view)
            if (y !== null)
                view.contentY = y
        }
    }
    /// Where `view` has to scroll to show `item`, or null if it shows.
    function revealPosition(item, view) {
        const at = item.mapToItem(view.contentItem, 0, 0)
        let top = at.y - 30
        let bottom = at.y + item.height + 40
        if (item.height > view.height / 2) {
            const c = item.cursorRectangle
            top = at.y + c.y - 16
            bottom = at.y + c.y + c.height + 16
        }
        let y = view.contentY
        if (bottom > y + view.height)
            y = bottom - view.height
        if (top < y)
            y = top
        const lowest = view.originY - view.topMargin
        const highest = Math.max(lowest, view.originY + view.contentHeight
                                         + view.bottomMargin - view.height)
        y = Math.max(lowest, Math.min(y, highest))
        return Math.abs(y - view.contentY) >= 1 ? y : null
    }

    /// Put the keyboard away and take focus off whatever had it: used when
    /// a phone moves to another screen, where a hidden field would otherwise
    /// keep the keyboard up.
    function dropFocus() {
        if (!App.mobile)
            return
        Qt.inputMethod.commit()
        Qt.inputMethod.hide()
        contentItem.forceActiveFocus()
    }
    onSettingsOpenChanged: dropFocus()
    Connections {
        target: App.session
        function onSelectionChanged() { root.dropFocus() }
    }
    // The bar icons follow the theme: dark icons on the light theme. The
    // image viewer is dark whatever the theme, and takes light ones.
    Binding {
        target: App
        property: "lightSystemBars"
        value: !Theme.dark && !viewer.visible
    }
    // And the bars themselves wear the page's colour, as does whatever of
    // the window the interface does not reach.
    Binding {
        target: App
        property: "systemBarColor"
        value: Theme.bg
    }
    readonly property bool connected: App.session.conn === Session.Connected
    property bool settingsOpen: false
    property string settingsSection: "connection"
    property bool settingsDirect: false
    property bool sidebarOpen: App.prefs.sidebarOpen

    onNarrowChanged: App.session.narrow = narrow
    Component.onCompleted: {
        App.session.narrow = narrow
        App.setSystemColors(Theme.system)
    }
    Connections {
        target: Theme
        // Light or dark, or another accent: the parts the system draws
        // (scroll bars, tooltips, links, the title bar) follow.
        function onSystemChanged() { App.setSystemColors(Theme.system) }
    }

    onClosing: close => {
        // A phone's back gesture ends up here when nothing on screen took
        // it. It means one step back, and at the chat list it means leave
        // the app running in the background, not quit it.
        if (App.mobile && (goBack() || App.moveToBackground())) {
            close.accepted = false
            return
        }
        if (!App.mobile && visibility === Window.Windowed) {
            App.prefs.windowWidth = width
            App.prefs.windowHeight = height
        }
        if (App.prefs.closeToTray && App.desktop.trayAvailable && !App.quitting()) {
            close.accepted = false
            root.hide()
            App.session.persist()
        } else {
            App.quit()
        }
    }

    // ── What the rest of the UI calls ───────────────────────────────────────

    function toast(text) { toaster.show(text) }

    function openSettings(section) {
        if (section)
            settingsSection = section
        // Asked for a particular section: on a phone, go straight to it.
        settingsDirect = !!section
        settingsOpen = true
    }

    /// One step back: out of a settings section, out of settings, out of
    /// the open chat. False at the chat list, where there is nowhere left.
    function goBack() {
        if (App.lock.locked)
            return false
        // An open sheet or menu normally takes the back key itself. If one
        // didn't, close it when it can be closed; either way, back never
        // reaches past it to the page underneath.
        for (const popup of [viewer, voiceScreen, commandPalette]) {
            if (popup.visible) {
                popup.close()
                return true
            }
        }
        // The sheet or menu opened last, wherever in the app it belongs.
        for (let i = openPopups.length - 1; i >= 0; --i) {
            const popup = openPopups[i]
            if (popup.visible && popup.closePolicy !== C.Popup.NoAutoClose) {
                popup.close()
                return true
            }
        }
        if (C.Overlay.overlay.visible)
            return true
        if (settingsOpen) {
            if (!settingsLoader.item.back())
                settingsOpen = false
            return true
        }
        if (narrow && App.session.selectedChatId !== "") {
            App.session.clearSelection()
            return true
        }
        return false
    }

    /// The sheets and menus on screen, oldest first: each says when it
    /// opens and closes, so the back key can close the newest.
    property var openPopups: []
    function popupOpened(popup) {
        if (openPopups.indexOf(popup) < 0)
            openPopups = openPopups.concat([popup])
    }
    function popupClosed(popup) {
        openPopups = openPopups.filter(p => p !== popup)
    }

    function openPalette() { commandPalette.open() }
    /// Search the open chat; with none open, search everything.
    function searchChat() {
        const id = App.session.selectedChatId
        if (id === "" || settingsOpen)
            commandPalette.open()
        else
            commandPalette.openInChat(id, App.session.chat.title)
    }
    function openShortcuts() { shortcuts.open() }
    function openModelPicker() {
        settingsOpen = false
        chatPage.openModelPicker()
    }
    function openLogins() { loginSheet.open() }
    function openWhatsApp() { whatsAppSheet.open() }
    function openRoleModelPicker(role) {
        settingsOpen = false
        chatPage.openRoleModelPicker(role)
    }

    function toggleSidebar() {
        App.prefs.sidebarOpen = !App.prefs.sidebarOpen
    }

    function newChat() {
        settingsOpen = false
        App.session.newChat()
    }

    function runInNewChat(text) {
        settingsOpen = false
        App.session.askInNewChat(text)
    }

    function openChat(chatId) {
        settingsOpen = false
        App.session.selectChat(chatId)
    }

    /// Every link in the app comes through here. A link to the connected
    /// bridge is handled inside the app, over its own (possibly mutual-TLS)
    /// connection; a browser would have no client certificate to show.
    function openLink(link) {
        const info = App.links.inspect(link)
        if (info.kind === "pair")
            pairSheet.offer(info.link)
        else if (info.kind === "secret")
            secretSheet.offer(info.link)
        else if (info.kind === "bridge")
            downloads.start(info.link)
        else
            App.links.openExternally(info.link)
    }

    function showImage(path, name) { viewer.show(path, name) }
    function startVoice() { voiceScreen.open() }
    function renameChat(chatId, title) { renameSheet.ask(chatId, title) }
    function confirm(title, message, action, onYes) { confirmSheet.ask(title, message, action, onYes) }

    function exportChat(chatId) {
        App.copy(App.session.exportMarkdown(chatId))
        toast(qsTr("Conversation copied as Markdown"))
    }

    function saveChat(chatId) {
        saveDialog.chatId = chatId
        saveDialog.currentFile = App.suggestedFile(App.session.chat.title || "chat", "md")
        saveDialog.open()
    }

    /// A message of the user's own, back in the box to change and send.
    function editMessage(text) { chatPage.setDraft(text) }

    /// Send the last question once more. The earlier answer stays in the
    /// chat: Talon keeps one line of conversation.
    function askAgain() {
        const text = App.session.lastUserMessage()
        if (text !== "")
            App.session.send(text, [], function (ok) { })
    }

    property var pendingShare: null
    Connections {
        target: App.session
        function onModelPickerRequested() { root.openModelPicker() }
        function onRoleModelPickerRequested(role) { root.openRoleModelPicker(role) }
        function onLoginSheetRequested() { root.openLogins() }
        function onWhatsAppSheetRequested() { root.openWhatsApp() }
        function onSelectionChanged() {
            if (root.pendingShare && App.session.selectedChatId !== "") {
                const share = root.pendingShare
                root.pendingShare = null
                chatPage.acceptShare(share.text, share.files)
            }
        }
    }
    // The small one-question window; never on a phone.
    Loader {
        id: quickAsk
        active: !App.mobile
        sourceComponent: QuickAsk { main: root }
    }
    Connections {
        target: App
        function onToast(text) { root.toast(text) }
        function onPairLinkReceived(link) { pairSheet.offer(link) }
        function onOpenChatRequested(chatId) { root.openChat(chatId) }
        // The Mac's menu bar.
        function onMenuCommand(command) {
            if (command === "about")
                root.openSettings("about")
            else if (command === "settings")
                root.openSettings()
            else if (command === "palette")
                commandPalette.open()
            else if (command === "find")
                root.searchChat()
            else if (command === "sidebar")
                root.toggleSidebar()
            else if (command === "shortcuts")
                shortcuts.open()
        }
        function onSharedReceived(text, files) {
            // Into the chat that is open, or a new one.
            if (App.session.selectedChatId !== "") {
                chatPage.acceptShare(text, files)
                return
            }
            root.pendingShare = { text: text, files: files }
            root.newChat()
        }
        function onQuickAskRequested() {
            if (quickAsk.item)
                quickAsk.item.present()
            else
                App.showWindow()
        }
    }

    // ── Layout ──────────────────────────────────────────────────────────────

    Loader {
        anchors.fill: parent
        anchors.topMargin: root.insetTop
        anchors.bottomMargin: root.insetBottom
        anchors.leftMargin: root.insetLeft
        anchors.rightMargin: root.insetRight
        active: !App.store.hasProfile
        visible: active
        sourceComponent: ConnectPage { }
    }

    Item {
        id: shell
        anchors.fill: parent
        anchors.topMargin: root.insetTop
        anchors.bottomMargin: root.insetBottom
        anchors.leftMargin: root.insetLeft
        anchors.rightMargin: root.insetRight
        visible: App.store.hasProfile

        // Hidden while settings covers it. Covering it is not enough: a tap
        // on a settings row would also reach the chat row underneath, whose
        // handler doesn't care that something opaque is drawn on top.
        Item {
            anchors.fill: parent
            visible: !root.settingsOpen

            // Wide: the chat list sits beside the conversation.
            Sidebar {
                id: sidebar
                visible: !root.narrow
                width: root.sidebarOpen ? Math.min(App.prefs.sidebarWidth, root.width * 0.42) : 0
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                clip: true

                Behavior on width { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
            }

            ChatPage {
                id: chatPage
                anchors.left: root.narrow ? parent.left : sidebar.right
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                visible: !root.narrow || App.session.selectedChatId !== ""
            }

            // Narrow: the chat list is the screen until a chat is opened.
            Sidebar {
                anchors.fill: parent
                visible: root.narrow && App.session.selectedChatId === ""
                fullScreen: true
            }
        }

        Loader {
            id: settingsLoader
            anchors.fill: parent
            active: root.settingsOpen
            visible: active
            sourceComponent: SettingsPage { }
        }
    }

    // ── Overlays ────────────────────────────────────────────────────────────

    CommandPalette { id: commandPalette }
    ShortcutsSheet { id: shortcuts }
    LoginSheet { id: loginSheet }
    WhatsAppSheet { id: whatsAppSheet }
    ImageViewer { id: viewer }
    VoiceScreen { id: voiceScreen }
    LinkSheets {
        id: linkSheets
        // Aliased below so callers can say pairSheet.offer(…).
    }
    readonly property var pairSheet: linkSheets.pair
    readonly property var secretSheet: linkSheets.secret
    readonly property var downloads: linkSheets.downloads

    Sheet {
        id: renameSheet
        title: qsTr("Rename chat")
        maxWidth: 420
        property string chatId

        function ask(id, current) {
            chatId = id
            nameField.text = current
            open()
            nameField.forceActiveFocus()
            nameField.selectAll()
        }
        function commit() {
            if (nameField.text.trim() !== "")
                App.session.renameChat(chatId, nameField.text)
            close()
        }

        TField {
            id: nameField
            Layout.fillWidth: true
            placeholderText: qsTr("Chat name")
            onAccepted: renameSheet.commit()
        }
        footer: [
            TButton { text: qsTr("Rename"); kind: "primary"; onClicked: renameSheet.commit() },
            TButton { text: qsTr("Cancel"); kind: "ghost"; onClicked: renameSheet.close() }
        ]
    }

    Sheet {
        id: confirmSheet
        maxWidth: 420
        property string message
        property string action
        property var onYes: null

        function ask(t, m, a, yes) {
            title = t
            message = m
            action = a
            onYes = yes
            open()
        }

        Text {
            text: confirmSheet.message
            color: Theme.textSecondary
            font.pixelSize: Theme.body
            wrapMode: Text.Wrap
            lineHeight: 1.25
            Layout.fillWidth: true
        }
        footer: [
            TButton {
                text: confirmSheet.action
                kind: "danger"
                onClicked: {
                    const run = confirmSheet.onYes
                    confirmSheet.close()
                    if (run)
                        run()
                }
            },
            TButton { text: qsTr("Cancel"); kind: "ghost"; onClicked: confirmSheet.close() }
        ]
    }

    // A mesh command waiting for the person at this device to allow it.
    Sheet {
        id: approvalSheet
        title: qsTr("Allow this command?")
        dismissable: false
        maxWidth: 460
        readonly property var request: App.approvals.length > 0 ? App.approvals[0] : null
        visible: request !== null && !App.lock.locked

        Text {
            text: qsTr("Talon is asking to run “%1” on this device.")
                  .arg(approvalSheet.request ? approvalSheet.request.command : "")
            color: Theme.text
            font.pixelSize: Theme.body
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }
        Rectangle {
            visible: detail.text !== ""
            Layout.fillWidth: true
            implicitHeight: detail.implicitHeight + 20
            radius: Theme.radius
            color: Theme.sunken

            Text {
                id: detail
                anchors.fill: parent
                anchors.margins: 10
                text: approvalSheet.request ? approvalSheet.request.detail : ""
                color: Theme.text
                font.family: Theme.mono
                font.pixelSize: Theme.small + 1
                wrapMode: Text.WrapAnywhere
            }
        }
        footer: [
            TButton {
                text: qsTr("Allow")
                kind: "primary"
                onClicked: {
                    App.haptic(2)
                    App.resolveApproval(approvalSheet.request.id, true)
                }
            },
            TButton {
                text: qsTr("Deny")
                onClicked: {
                    App.haptic(3)
                    App.resolveApproval(approvalSheet.request.id, false)
                }
            }
        ]
    }

    FilePicker {
        id: saveDialog
        property string chatId
        title: qsTr("Save the conversation")
        fileMode: FilePicker.SaveFile
        nameFilters: [qsTr("Markdown (*.md)"), qsTr("Text (*.txt)")]
        defaultSuffix: "md"
        onAccepted: {
            root.toast(App.saveText(selectedFile, App.session.exportMarkdown(chatId))
                       ? qsTr("Conversation saved") : qsTr("Couldn't write that file"))
        }
    }

    Toaster { id: toaster }

    LockScreen { }

    // ── Keyboard ────────────────────────────────────────────────────────────

    Shortcut { sequences: ["Ctrl+K"]; enabled: !App.lock.locked; onActivated: commandPalette.open() }
    Shortcut { sequences: [StandardKey.Find]; enabled: !App.lock.locked; onActivated: root.searchChat() }
    Shortcut { sequences: ["Ctrl+N"]; enabled: !App.lock.locked; onActivated: root.newChat() }
    Shortcut { sequences: ["Ctrl+,"]; enabled: !App.lock.locked; onActivated: root.openSettings() }
    Shortcut { sequences: ["Ctrl+B"]; enabled: !App.lock.locked; onActivated: root.toggleSidebar() }
    Shortcut { sequences: ["Ctrl+/"]; enabled: !App.lock.locked; onActivated: shortcuts.open() }
    Shortcut { sequences: ["Ctrl+L"]; enabled: App.lock.enabled; onActivated: App.lock.lock() }
    Shortcut { sequences: ["Ctrl+Q"]; onActivated: App.quit() }
    Shortcut {
        sequences: ["Escape"]
        enabled: root.settingsOpen
        onActivated: root.settingsOpen = false
    }
    Shortcut {
        sequences: ["Ctrl+Shift+E"]
        enabled: App.session.selectedChatId !== ""
        onActivated: root.exportChat(App.session.selectedChatId)
    }
    Shortcut {
        sequences: ["Ctrl+."]
        enabled: App.session.turn.active
        onActivated: App.session.interrupt()
    }
}
