// SPDX-FileCopyrightText: 2026 Kalendar contributors
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

// Makes a calendar that is kept on this system only. Its events reach the
// calendar of Plasma's clock with all the others of Kalendar, through
// Akonadi; where they are not handed over yet, this offers to do so.
Kirigami.Dialog {
    id: dialog

    property color chosenColor
    property alias name: nameField.text
    property string errorText
    // Kalendar's events are being handed over, as asked for here.
    property bool handingOver: false
    readonly property bool complete: name.trim().length > 0
    readonly property bool canHandOver: SystemExport.available && !SystemExport.shown

    function openNew(): void {
        name = ""
        chosenColor = Backend.unusedColor()
        errorText = ""
        handOver.checked = true
        // The calendar may have been removed in another program meanwhile.
        SystemExport.refresh()
        open()
        nameField.forceActiveFocus()
    }

    function create(): void {
        if (!complete) {
            return
        }
        const title = name.trim()
        errorText = Backend.addLocalCalendar(title, chosenColor)
        if (errorText.length > 0) {
            return
        }
        const wanted = canHandOver && handOver.checked
        close()
        applicationWindow().showPassiveNotification(i18nc("@info %1 is the name of a calendar", "“%1” created", title))
        if (wanted) {
            handingOver = true
            SystemExport.add()
        }
    }

    title: i18nc("@title:window", "New Calendar")
    preferredWidth: Kirigami.Units.gridUnit * 28
    padding: Kirigami.Units.largeSpacing
    standardButtons: Kirigami.Dialog.Cancel

    customFooterActions: Kirigami.Action {
        text: i18nc("@action:button", "Create")
        icon.name: "list-add"
        enabled: dialog.complete
        onTriggered: dialog.create()
    }

    // Handing over takes a moment, and the dialog is gone by then.
    Connections {
        target: SystemExport

        function onChanged(): void {
            if (!dialog.handingOver || SystemExport.busy) {
                return
            }
            dialog.handingOver = false
            if (SystemExport.problem.length > 0) {
                applicationWindow().showPassiveNotification(SystemExport.problem, "long")
            }
        }
    }

    ColumnLayout {
        spacing: Kirigami.Units.largeSpacing

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            visible: dialog.errorText.length > 0
            type: Kirigami.MessageType.Error
            text: dialog.errorText
        }

        Kirigami.FormLayout {
            Layout.fillWidth: true

            QQC2.TextField {
                id: nameField

                Kirigami.FormData.label: i18nc("@label:textbox the name of a calendar", "Name:")
                Layout.fillWidth: true
                onTextEdited: dialog.errorText = ""
                onAccepted: dialog.create()
            }

            RowLayout {
                Kirigami.FormData.label: i18nc("@label the color of a calendar", "Color:")
                Kirigami.FormData.buddyFor: swatches.itemAt(0)
                spacing: Kirigami.Units.smallSpacing

                QQC2.ButtonGroup {
                    id: colorGroup
                }
                Repeater {
                    id: swatches

                    model: Backend.calendarColors

                    QQC2.AbstractButton {
                        id: swatch

                        required property color modelData
                        required property int index

                        implicitWidth: Kirigami.Units.iconSizes.smallMedium
                        implicitHeight: implicitWidth
                        checkable: true
                        checked: Qt.colorEqual(modelData, dialog.chosenColor)
                        QQC2.ButtonGroup.group: colorGroup
                        onClicked: dialog.chosenColor = modelData

                        Accessible.role: Accessible.RadioButton
                        Accessible.name: i18nc("@option:radio one of the colors a calendar can have, by number", "Color %1", index + 1)

                        contentItem: Rectangle {
                            radius: height / 2
                            color: swatch.modelData

                            Kirigami.Icon {
                                anchors.centerIn: parent
                                width: Math.round(parent.width * 0.7)
                                height: width
                                visible: swatch.checked
                                source: "checkmark-symbolic"
                                isMask: true
                                color: "white"
                            }
                        }
                        // Where the keyboard is.
                        background: Rectangle {
                            anchors.fill: parent
                            anchors.margins: -Kirigami.Units.smallSpacing / 2
                            visible: swatch.visualFocus
                            radius: height / 2
                            color: "transparent"
                            border.width: 1
                            border.color: Kirigami.Theme.highlightColor
                        }
                    }
                }
            }

            QQC2.CheckBox {
                id: handOver

                Kirigami.FormData.label: i18nc("@label where else the events of a calendar are shown", "Clock in the panel:")
                visible: dialog.canHandOver
                text: i18nc("@option:check", "Show Kalendar’s events there")
            }
            QQC2.Label {
                Kirigami.FormData.label: dialog.canHandOver ? "" : i18nc("@label where else the events of a calendar are shown", "Clock in the panel:")
                Layout.fillWidth: true
                Layout.maximumWidth: Kirigami.Units.gridUnit * 18
                text: SystemExport.shown
                    ? i18nc("@info", "Its events are shown there too, and in KOrganizer and Merkuro, as part of the calendar “Kalendar”.")
                    : SystemExport.available
                    ? i18nc("@info", "Hands the events of all calendars that are shown here to the system, as one calendar named “Kalendar”. The clock shows it once “PIM Events Plugin” is switched on in its settings, under “Calendar”, and “Kalendar” is ticked there.")
                    : i18nc("@info Akonadi is the name of the service that keeps the calendars of KDE’s other programs",
                        "Its events are only shown in Kalendar: there is no Akonadi on this system to hand them to.")
                wrapMode: Text.WordWrap
                opacity: 0.75
            }
        }
    }
}
