// SPDX-FileCopyrightText: 2026 Kalendar contributors
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

// Gives a calendar that is kept on this system only another name. Others
// are named where they come from.
Kirigami.Dialog {
    id: dialog

    property string calendarId
    property alias name: nameField.text
    property string errorText
    readonly property bool complete: name.trim().length > 0

    function openFor(calendarId: string, current: string): void {
        dialog.calendarId = calendarId
        name = current
        errorText = ""
        open()
        nameField.forceActiveFocus()
        nameField.selectAll()
    }

    function rename(): void {
        if (!complete) {
            return
        }
        errorText = Backend.renameLocalCalendar(calendarId, name)
        if (errorText.length === 0) {
            close()
        }
    }

    title: i18nc("@title:window", "Rename Calendar")
    preferredWidth: Kirigami.Units.gridUnit * 20
    padding: Kirigami.Units.largeSpacing
    standardButtons: Kirigami.Dialog.Cancel

    customFooterActions: Kirigami.Action {
        text: i18nc("@action:button", "Rename")
        icon.name: "edit-rename"
        enabled: dialog.complete
        onTriggered: dialog.rename()
    }

    ColumnLayout {
        spacing: Kirigami.Units.largeSpacing

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            visible: dialog.errorText.length > 0
            type: Kirigami.MessageType.Error
            text: dialog.errorText
        }
        QQC2.TextField {
            id: nameField

            Layout.fillWidth: true
            Accessible.name: i18nc("@label:textbox the name of a calendar", "Name")
            onTextEdited: dialog.errorText = ""
            onAccepted: dialog.rename()
        }
    }
}
