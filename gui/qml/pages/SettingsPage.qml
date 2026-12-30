import QtQuick 2.0
import Sailfish.Silica 1.0
import Sailfish.Pickers 1.0
import "../components"

Page {
    id: page

    // The usual intervals, and the one set if it is another (from a backup or
    // harpoon-cli: 1 to 168 hours), so the box never shows a wrong value.
    readonly property var _intervals: {
        var list = [1, 3, 6, 12, 24, 48]
        var hours = harpoon.settings.checkIntervalHours
        if (list.indexOf(hours) < 0) {
            list.push(hours)
            list.sort(function(a, b) { return a - b })
        }
        return list
    }

    allowedOrientations: Orientation.All

    Banner { id: banner }

    Component {
        id: backupPicker

        FilePickerPage {
            title: qsTr("Choose a Harpoon backup")
            nameFilters: ["*.json"]
            onSelectedContentPropertiesChanged: {
                if (!selectedContentProperties || !selectedContentProperties.filePath) {
                    return
                }
                var result = harpoon.importBackup(selectedContentProperties.filePath, false)
                if (result.ok) {
                    banner.show(result.skipped.length > 0
                                ? qsTr("Imported %n app(s); %1 already tracked", "", result.added).arg(result.skipped.length)
                                : qsTr("Imported %n app(s)", "", result.added))
                } else {
                    banner.show(result.error)
                }
            }
        }
    }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        PullDownMenu {
            MenuItem {
                text: qsTr("About Harpoon")
                onClicked: pageStack.push(Qt.resolvedUrl("AboutPage.qml"))
            }
        }

        Column {
            id: column

            width: parent.width

            PageHeader { title: qsTr("Settings") }

            SectionHeader { text: qsTr("Updates") }

            IconTextSwitch {
                icon.source: "image://theme/icon-m-sync"
                text: qsTr("Check in the background")
                description: qsTr("Checks for new releases even when Harpoon is closed")
                checked: harpoon.settings.backgroundChecks
                automaticCheck: false
                onClicked: harpoon.settings.backgroundChecks = !checked
            }

            ComboBox {
                width: parent.width
                enabled: harpoon.settings.backgroundChecks
                label: qsTr("Check every")
                currentIndex: Math.max(0, page._intervals.indexOf(harpoon.settings.checkIntervalHours))
                menu: ContextMenu {
                    Repeater {
                        model: page._intervals
                        MenuItem {
                            text: qsTr("%n hour(s)", "", modelData)
                            onClicked: harpoon.settings.checkIntervalHours = modelData
                        }
                    }
                }
            }

            IconTextSwitch {
                enabled: harpoon.settings.backgroundChecks
                icon.source: "image://theme/icon-m-notifications"
                text: qsTr("Notify about updates")
                description: qsTr("A notification when new releases are found")
                checked: harpoon.settings.notifyUpdates
                automaticCheck: false
                onClicked: harpoon.settings.notifyUpdates = !checked
            }

            IconTextSwitch {
                enabled: harpoon.settings.backgroundChecks && harpoon.settings.installBackend === "packagekit"
                icon.source: "image://theme/icon-m-device-download"
                text: qsTr("Install updates automatically")
                description: harpoon.settings.installBackend === "packagekit"
                             ? qsTr("Updates apps that Harpoon installed during background checks. Apps can be excluded in their settings.")
                             : qsTr("Needs \"Install with: PackageKit\" below: the system installer asks before each installation.")
                checked: harpoon.settings.autoUpdate
                automaticCheck: false
                onClicked: harpoon.settings.autoUpdate = !checked
            }

            SectionHeader { text: qsTr("App list") }

            ComboBox {
                readonly property var _orders: ["name", "author", "date"]

                width: parent.width
                label: qsTr("Sort apps by")
                description: qsTr("Apps with updates are always first")
                currentIndex: Math.max(0, _orders.indexOf(harpoon.settings.appOrder))
                menu: ContextMenu {
                    MenuItem {
                        text: qsTr("Name")
                        onClicked: harpoon.settings.appOrder = "name"
                    }
                    MenuItem {
                        text: qsTr("Developer")
                        onClicked: harpoon.settings.appOrder = "author"
                    }
                    MenuItem {
                        text: qsTr("Newest release")
                        onClicked: harpoon.settings.appOrder = "date"
                    }
                }
            }

            SectionHeader { text: qsTr("Installing") }

            ComboBox {
                width: parent.width
                label: qsTr("Install with")
                description: currentIndex === 0
                             ? qsTr("Installs without asking. Harpoon must run with the privileged group, which the app launcher provides.")
                             : qsTr("The system asks you to confirm each installation. Allow untrusted software must be enabled in Settings.")
                currentIndex: harpoon.settings.installBackend === "handler" ? 1 : 0
                menu: ContextMenu {
                    MenuItem {
                        text: qsTr("PackageKit")
                        onClicked: harpoon.settings.installBackend = "packagekit"
                    }
                    MenuItem {
                        text: qsTr("System installer")
                        onClicked: harpoon.settings.installBackend = "handler"
                    }
                }
            }

            SectionHeader { text: qsTr("Access tokens") }

            HintLabel {
                text: qsTr("Optional. A token raises GitHub's limit of 60 checks per hour and allows private repositories. Self-hosted servers get their own field once you track an app on them. Tokens are stored unencrypted in Harpoon's private settings file.")
            }

            Item {
                width: 1
                height: Theme.paddingMedium
            }

            // A fine-grained token with no permissions is enough for public
            // repositories; it only raises the rate limit.
            HintLabel {
                textFormat: Text.StyledText
                linkColor: Theme.primaryColor
                text: "<a href=\"https://github.com/settings/personal-access-tokens/new\">"
                      + qsTr("Create a GitHub token") + "</a>"
                onLinkActivated: Qt.openUrlExternally(link)
            }

            Item {
                width: 1
                height: Theme.paddingLarge
            }

            Repeater {
                model: harpoon.tokenTargets

                PasswordField {
                    width: column.width
                    label: qsTr("%1 token").arg(modelData.name)
                    placeholderText: label
                    text: harpoon.settings.token(modelData.key)
                    EnterKey.iconSource: "image://theme/icon-m-enter-close"
                    EnterKey.onClicked: focus = false
                    onActiveFocusChanged: {
                        if (!activeFocus && text !== harpoon.settings.token(modelData.key)) {
                            harpoon.settings.setToken(modelData.key, text)
                        }
                    }
                }
            }

            // In view, not only in a menu: people look for it after a reinstall
            // or on a new phone.
            SectionHeader { text: qsTr("Backup") }

            HintLabel {
                text: qsTr("A backup lists your apps with their settings, so you can add them all again after a reinstall or on another phone. It is saved in Documents; access tokens are left out.")
            }

            Item {
                width: 1
                height: Theme.paddingLarge
            }

            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                preferredWidth: Theme.buttonWidthLarge
                visible: harpoon.apps.count > 0
                icon.source: "image://theme/icon-m-device-download"
                text: qsTr("Export backup")
                onClicked: {
                    var result = harpoon.exportBackup(false)
                    // The name, not the whole path: a banner shows one short line.
                    banner.show(result.ok ? qsTr("Saved %1 in Documents").arg(result.path.split("/").pop())
                                          : result.error)
                }
            }

            Item {
                width: 1
                height: Theme.paddingMedium
                visible: harpoon.apps.count > 0
            }

            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                preferredWidth: Theme.buttonWidthLarge
                icon.source: "image://theme/icon-m-add"
                text: qsTr("Import backup")
                onClicked: pageStack.push(backupPicker)
            }

            SectionHeader { text: qsTr("Device") }

            DetailItem {
                label: qsTr("Architecture")
                value: harpoon.deviceArch
            }
            DetailItem {
                label: qsTr("SailfishOS")
                value: harpoon.osVersion.length > 0 ? harpoon.osVersion : qsTr("Unknown")
            }
        }

        VerticalScrollDecorator { }
    }
}
