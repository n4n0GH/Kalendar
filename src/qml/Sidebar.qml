// SPDX-FileCopyrightText: 2026 Kalendar contributors
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

// A small month to jump to a day, and the calendars with a tick each to
// show or hide their events, and a lock on those that cannot be changed, in
// groups by account that can be folded away.
// Calendars on this system are added and renamed here; accounts are added
// in the settings, where calendars are also removed.
Kirigami.GlobalDrawer {
    id: drawer

    property date selectedDate: new Date()

    signal dateChosen(date date)
    // Asks for the menu that a right click on a day brings up.
    signal menuRequested(date date)
    // Asks for a new calendar on this system.
    signal newCalendarRequested()
    // Asks for the menu that a right click on a calendar on this system brings up.
    signal calendarMenuRequested(string calendarId, string name)

    // Put away by the user, to have all the room for the calendar.
    property bool collapsed: false
    // The accounts whose calendars are folded away: their ids, as JSON, which
    // is what the settings keep without trouble.
    property string foldedAccounts: "[]"
    readonly property var folded: {
        try {
            const ids = JSON.parse(foldedAccounts)
            return Array.isArray(ids) ? ids : []
        } catch (error) {
            return []
        }
    }

    function toggleFolded(accountId: string): void {
        const ids = folded.filter(id => id !== accountId)
        if (ids.length === folded.length) {
            ids.push(accountId)
        }
        foldedAccounts = JSON.stringify(ids)
    }

    // Beside the calendar while there is room and it is not put away, and
    // opened on demand otherwise.
    readonly property bool roomy: !Kirigami.Settings.isMobile && applicationWindow().width >= Kirigami.Units.gridUnit * 44
    modal: !roomy
    onModalChanged: drawerOpen = !modal && !collapsed
    onCollapsedChanged: drawerOpen = !modal && !collapsed
    // The toolbar's own button brings it back, which is to be remembered too.
    onDrawerOpenChanged: {
        if (!modal) {
            collapsed = !drawerOpen
        }
    }
    Component.onCompleted: drawerOpen = !modal && !collapsed
    width: Kirigami.Units.gridUnit * 15
    // The toolbar's button that brings the sidebar back.
    handleClosedIcon.name: "sidebar-expand-left"
    handleOpenIcon.name: "sidebar-collapse-left"
    handleClosedToolTip: i18nc("@info:tooltip", "Show Sidebar")
    handleOpenToolTip: i18nc("@info:tooltip", "Hide Sidebar")
    collapsible: false
    leftPadding: 0
    rightPadding: 0

    // Stays at the top: only the calendars below scroll when the window is
    // too low for all of them.
    header: ColumnLayout {
        spacing: 0

        MiniMonth {
            Layout.fillWidth: true
            Layout.margins: Kirigami.Units.largeSpacing
            selectedDate: drawer.selectedDate
            onDateChosen: date => drawer.dateChosen(date)
            onMenuRequested: date => drawer.menuRequested(date)
        }
        Kirigami.Separator {
            Layout.fillWidth: true
        }
    }

    // What is not needed below the calendars stays empty.
    topContent: [
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 0

            Repeater {
                model: Backend.calendars

                ColumnLayout {
                    id: row

                    required property string calendarId
                    required property string name
                    required property color calendarColor
                    required property bool shown
                    required property string accountName
                    required property string accountId
                    required property string accountKind
                    required property bool firstOfAccount
                    required property bool readOnly
                    readonly property bool isFolded: drawer.folded.includes(accountId)

                    Layout.fillWidth: true
                    spacing: 0

                    // The account: a click folds its calendars away or brings them back.
                    QQC2.ItemDelegate {
                        id: group

                        Layout.fillWidth: true
                        visible: row.firstOfAccount
                        text: row.accountName
                        onClicked: drawer.toggleFolded(row.accountId)

                        Accessible.name: row.isFolded
                            ? i18nc("@action:button %1 is the name of an account", "Show the Calendars of %1", row.accountName)
                            : i18nc("@action:button %1 is the name of an account", "Hide the Calendars of %1", row.accountName)

                        contentItem: RowLayout {
                            spacing: Kirigami.Units.smallSpacing

                            // What kind of account it is, in the colour of the text.
                            Item {
                                implicitWidth: Kirigami.Units.iconSizes.small
                                implicitHeight: Kirigami.Units.iconSizes.small
                                opacity: 0.75

                                Kirigami.Icon {
                                    anchors.fill: parent
                                    visible: row.accountKind !== "google"
                                    source: row.accountKind === "local" ? "view-calendar-symbolic"
                                        : row.accountKind === "system" ? "computer-symbolic" : "folder-cloud-symbolic"
                                    isMask: true
                                    color: Kirigami.Theme.textColor
                                }
                                // The icon themes have none for Google: its letter.
                                QQC2.Label {
                                    anchors.centerIn: parent
                                    visible: row.accountKind === "google"
                                    text: "G"
                                    font.bold: true
                                    font.pixelSize: parent.height
                                    Accessible.ignored: true
                                }
                            }
                            QQC2.Label {
                                Layout.fillWidth: true
                                text: group.text
                                font.weight: Font.DemiBold
                                opacity: 0.75
                                elide: Text.ElideRight
                                Accessible.ignored: true
                            }
                            QQC2.ToolButton {
                                visible: row.accountKind === "local"
                                // No higher than the names of the other accounts.
                                Layout.topMargin: -Kirigami.Units.smallSpacing
                                Layout.bottomMargin: -Kirigami.Units.smallSpacing
                                text: i18nc("@action:button", "New Calendar…")
                                icon.name: "list-add"
                                display: QQC2.AbstractButton.IconOnly
                                onClicked: drawer.newCalendarRequested()

                                QQC2.ToolTip.text: text
                                QQC2.ToolTip.visible: hovered
                                QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                            }
                            Kirigami.Icon {
                                implicitWidth: Kirigami.Units.iconSizes.small
                                implicitHeight: Kirigami.Units.iconSizes.small
                                source: row.isFolded ? "arrow-down" : "arrow-up"
                                opacity: 0.75
                            }
                        }
                    }
                    QQC2.CheckDelegate {
                        id: tick

                        Layout.fillWidth: true
                        visible: !row.isFolded
                        text: row.name
                        onToggled: Backend.setCalendarShown(row.calendarId, checked)

                        // Takes the click for itself, which a TapHandler does
                        // not: where the sidebar lies over the calendar, the
                        // day below would bring up its menu as well.
                        MouseArea {
                            anchors.fill: parent
                            acceptedButtons: Qt.RightButton
                            onClicked: {
                                // The other calendars are named where they come from.
                                if (row.accountKind === "local") {
                                    drawer.calendarMenuRequested(row.calendarId, row.name)
                                }
                            }
                        }

                        // Ticking sets "checked" itself; this keeps it following the calendar.
                        Binding {
                            target: tick
                            property: "checked"
                            value: row.shown
                        }

                        contentItem: RowLayout {
                            spacing: Kirigami.Units.smallSpacing

                            Rectangle {
                                implicitWidth: Kirigami.Units.largeSpacing + Kirigami.Units.smallSpacing
                                implicitHeight: implicitWidth
                                radius: height / 2
                                color: row.calendarColor
                            }
                            QQC2.Label {
                                Layout.fillWidth: true
                                text: tick.text
                                elide: Text.ElideRight
                                Accessible.ignored: true
                            }
                            // A calendar whose events can only be looked at.
                            Kirigami.Icon {
                                implicitWidth: Kirigami.Units.iconSizes.small
                                implicitHeight: Kirigami.Units.iconSizes.small
                                visible: row.readOnly
                                source: "object-locked-symbolic"
                                opacity: 0.75
                            }
                        }

                        Accessible.description: row.readOnly ? i18nc("@info:whatsthis said of a calendar", "Read-only") : ""
                        QQC2.ToolTip.text: i18nc("@info:tooltip said of a calendar", "Read-only: its events cannot be changed here")
                        QQC2.ToolTip.visible: row.readOnly && hovered
                        QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                    }
                }
            }
        }
    ]

    // Slides into view while events are fetched, so that it shows that
    // something is going on, and how far it has come.
    footer: Item {
        id: status

        readonly property bool wanted: Backend.syncing

        implicitHeight: wanted ? bar.implicitHeight : 0
        visible: implicitHeight > 0
        clip: true

        Behavior on implicitHeight {
            NumberAnimation {
                duration: Kirigami.Units.longDuration
                easing.type: Easing.InOutQuad
            }
        }

        QQC2.ToolBar {
            id: bar

            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            position: QQC2.ToolBar.Footer

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                QQC2.Label {
                    Layout.fillWidth: true
                    text: i18nc("@info:progress", "Fetching events…")
                    elide: Text.ElideRight
                }
                QQC2.ProgressBar {
                    Layout.fillWidth: true
                    indeterminate: Backend.syncProgress < 0
                    value: Math.max(0, Backend.syncProgress)
                }
            }
        }
    }
}
