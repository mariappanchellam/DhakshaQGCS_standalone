/****************************************************************************
 *
 * DhakshaGroundControl: Go Live button for the Fly View.
 *
 * Tap to start streaming the main camera to the Dhaksha video server, tap again
 * to stop. Shows LIVE with the time and rate while the server receives video, or
 * what the app is waiting for. The server, stream name and quality are set under
 * General settings > Live Stream.
 *
 ****************************************************************************/

import QtQuick          2.12

import QGroundControl.Controls      1.0
import QGroundControl.DhakshaLive   1.0
import QGroundControl.ScreenTools   1.0

Column {
    id:         root
    spacing:    ScreenTools.defaultFontPixelHeight / 4

    readonly property bool  available:  DhakshaLiveStream.available    ///< Built with GStreamer
    readonly property bool  _wanted:    DhakshaLiveStream.wanted
    readonly property bool  _live:      DhakshaLiveStream.live
    readonly property color _red:       "#E0C62828"
    readonly property real  _margin:    ScreenTools.defaultFontPixelHeight / 2

    Rectangle {
        anchors.right:  parent.right
        width:          buttonRow.width + _margin * 2.5
        height:         ScreenTools.defaultFontPixelHeight * 1.9
        radius:         height / 2
        color:          _live ? _red : (touch.down ? "#C0404040" : "#A0202020")
        border.color:   _wanted && !_live ? "#F26522" : "#60FFFFFF"
        border.width:   _wanted && !_live ? 2 : 1

        Row {
            id:                 buttonRow
            anchors.centerIn:   parent
            spacing:            _margin / 1.5

            Rectangle {
                id:                     dot
                anchors.verticalCenter: parent.verticalCenter
                width:                  ScreenTools.defaultFontPixelHeight * 0.6
                height:                 width
                radius:                 width / 2
                color:                  _live ? "white" : "#FF3B30"

                SequentialAnimation on opacity {
                    running:    _wanted
                    loops:      Animation.Infinite
                    NumberAnimation { to: 0.25; duration: 600 }
                    NumberAnimation { to: 1;    duration: 600 }
                    onRunningChanged: if (!running) dot.opacity = 1
                }
            }
            QGCLabel {
                anchors.verticalCenter: parent.verticalCenter
                color:                  "white"
                font.bold:              true
                text:                   _live ? qsTr("LIVE") : (_wanted ? qsTr("STOP") : qsTr("GO LIVE"))
            }
        }

        // Same touch handling as the camera buttons: a MouseArea lost Android touches
        MultiPointTouchArea {
            id:                 touch
            anchors.fill:       parent
            maximumTouchPoints: 1

            property bool down: false

            onPressed:  down = true
            onCanceled: down = false
            onReleased: {
                down = false
                var point = touchPoints[0]
                if (point && point.x >= 0 && point.y >= 0 && point.x <= width && point.y <= height) {
                    DhakshaLiveStream.toggle()
                }
            }
        }
    }

    Rectangle {
        anchors.right:  parent.right
        visible:        statusText.text !== ""
        width:          statusText.width + _margin * 2
        height:         statusText.height + _margin
        radius:         height / 2
        color:          "#C0202020"

        QGCLabel {
            id:                 statusText
            anchors.centerIn:   parent
            color:              "white"
            text:               DhakshaLiveStream.status
            width:              Math.min(implicitWidth, ScreenTools.defaultFontPixelWidth * 45)
            wrapMode:           Text.WordWrap
            horizontalAlignment: Text.AlignRight
        }
    }
}
