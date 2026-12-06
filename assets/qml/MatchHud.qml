// Copyright 2026+ the openage authors. See copying.md for legal info.

pragma ComponentBehavior: Bound

import QtQuick

Item {
	id: match
	required property QtObject hud
	required property int bottomInset
	required property real liveTop
	readonly property color panel: "#142029"
	readonly property color border: "#435868"
	readonly property color textColor: "#edf3f5"
	readonly property color muted: "#aebfc9"
	readonly property color highlight: "#8bdcca"
	property bool seatsOpen: false
	property bool statsOpen: false
	property bool showAi: false
	property var inspectedAi
	readonly property bool playingReplay: hud.replayPlaying
	readonly property var selectedSeat: hud.replaySeats.find(row => row.id === hud.replayViewer)

	function elapsed(seconds) {
		const whole = Math.floor(seconds)
		return Math.floor(whole / 60) + ":" + String(whole % 60).padStart(2, "0")
	}

	function milliseconds(us) {
		return (us / 1000).toFixed(2) + " ms"
	}

	function rate(numerator, denominator) {
		return denominator ? (numerator * 100 / denominator).toFixed(1) + "%" : "—"
	}

	function overall(players) {
		const totals = { cpu_total_us: 0, cpu_max_us: 0, cpu_samples: 0, total_us: 0, max_us: 0,
			invoke_calls: 0, visibility_hits: 0, visibility_misses: 0, economy_hits: 0, economy_misses: 0,
			dispatches_accepted: 0, dispatches_rejected: 0 }
		for (const row of players) {
			for (const key in totals) {
				totals[key] = key === "max_us" || key === "cpu_max_us"
					? Math.max(totals[key], row[key] || 0) : totals[key] + (row[key] || 0)
			}
		}
		return totals
	}

	onPlayingReplayChanged: {
		if (!playingReplay) {
			seatsOpen = false
			inspectedAi = undefined
		}
	}

	component ReplayText: Text {
		color: match.textColor
		font.pixelSize: 13
		elide: Text.ElideRight
		verticalAlignment: Text.AlignVCenter
	}

	component ReplayButton: Rectangle {
		id: control
		required property string label
		signal pressed()
		property bool active: false
		implicitWidth: buttonText.implicitWidth + 22
		height: 32
		radius: 4
		color: active || pointer.containsMouse ? "#264854" : "#1e2f3a"
		border.color: active ? match.highlight : match.border
		opacity: enabled ? 1 : 0.45

		ReplayText {
			id: buttonText
			anchors.centerIn: parent
			text: control.label
		}
		MouseArea {
			id: pointer
			anchors.fill: parent
			hoverEnabled: true
			acceptedButtons: Qt.AllButtons
			onClicked: mouse => {
				if (mouse.button === Qt.LeftButton)
					control.pressed()
			}
		}
	}

	component GridRow: Item {
		id: gridRow
		required property var cells
		required property var widths
		property bool header: false
		property bool selected: false
		property bool selectable: false
		signal pressed()
		width: columns.width
		height: 30

		Row {
			id: columns
			Repeater {
				model: gridRow.cells
				delegate: Rectangle {
					id: cell
					required property var modelData
					required property int index
					width: gridRow.widths[index]
					height: gridRow.height
					color: gridRow.header ? "#273a47" : gridRow.selected ? "#253f47" : "#182632"
					ReplayText {
						anchors.fill: parent
						anchors.leftMargin: 8
						anchors.rightMargin: 6
						text: cell.modelData
						color: gridRow.header ? match.muted : match.textColor
						font.bold: gridRow.header || gridRow.selected
					}
				}
			}
		}
		MouseArea {
			anchors.fill: parent
			enabled: gridRow.selectable
			onClicked: gridRow.pressed()
		}
	}

	ReplayButton {
		id: liveMatchButton
		objectName: "liveMatchData"
		visible: !match.playingReplay
		x: Math.max(12, match.width - width - 12)
		y: match.liveTop
		label: qsTr("Match data")
		active: match.statsOpen
		onPressed: {
			if (!match.statsOpen && match.hud.diplomacyOpen)
				match.hud.toggleDiplomacy()
			match.statsOpen = !match.statsOpen
		}
	}

	Rectangle {
		id: controls
		objectName: "replayControls"
		visible: match.playingReplay
		x: match.width - width - 12
		y: 12
		width: Math.max(0, Math.min(336, match.width - 24))
		height: controlLayout.implicitHeight + 20
		color: match.panel
		border.color: match.border
		radius: 6

		MouseArea {
			anchors.fill: parent
			acceptedButtons: Qt.AllButtons
			onWheel: wheel => wheel.accepted = true
		}
		Column {
			id: controlLayout
			width: parent.width - 20
			x: 10
			y: 10
			spacing: 7

			ReplayText {
				width: parent.width
				color: match.highlight
				text: qsTr("Replay  %1 / %2").arg(match.elapsed(match.hud.replayTime))
					.arg(match.elapsed(match.hud.replayDuration))
				font.bold: true
			}

			Flow {
				width: parent.width
				spacing: 6
				ReplayButton {
					objectName: "replayPause"
					label: match.hud.replayPaused ? qsTr("Resume") : qsTr("Pause")
					onPressed: match.hud.toggleReplayPause()
				}
				ReplayButton {
					objectName: "replayMatchData"
					label: qsTr("Match data")
					active: match.statsOpen
					onPressed: match.statsOpen = !match.statsOpen
				}
				ReplayButton {
					label: qsTr("Menu")
					onPressed: match.hud.toggleMenu()
				}
			}

			ReplayButton {
				width: parent.width
				label: match.selectedSeat ? qsTr("Seat · %1").arg(match.selectedSeat.name) : qsTr("Choose seat")
				active: match.seatsOpen
				onPressed: match.seatsOpen = !match.seatsOpen
			}

			ListView {
				width: parent.width
				height: match.seatsOpen ? Math.min(count * 34, Math.max(36, Math.min(136, match.height / 5))) : 0
				visible: match.seatsOpen
				clip: true
				model: match.hud.replaySeats
				spacing: 2
				delegate: ReplayButton {
					required property var modelData
					objectName: "replaySeat" + modelData.id
					width: ListView.view.width
					label: modelData.eliminated ? qsTr("%1 · eliminated").arg(modelData.name) : modelData.name
					active: modelData.id === match.hud.replayViewer
					onPressed: {
						match.hud.viewReplayPlayer(modelData.id)
						match.seatsOpen = false
					}
				}
			}

			Row {
				width: parent.width
				spacing: 6
				ReplayButton {
					objectName: "replayTakeover"
					label: qsTr("Take over seat")
					enabled: match.selectedSeat !== undefined && !match.selectedSeat.eliminated
					onPressed: match.hud.takeOverReplay()
				}
				ReplayButton {
					objectName: "replaySaveSnapshot"
					label: qsTr("Save snapshot")
					active: saveName.visible
					onPressed: {
						saveName.visible = !saveName.visible
						if (saveName.visible) {
							slot.text = match.hud.defaultSaveName()
							slot.forceActiveFocus()
						}
					}
				}
			}

			Row {
				id: saveName
				width: parent.width
				spacing: 6
				visible: false
				Rectangle {
					width: parent.width - saveButton.width - 6
					height: saveButton.height
					color: "#101921"
					border.color: slot.activeFocus ? match.highlight : match.border
					radius: 4
					TextInput {
						id: slot
						anchors.fill: parent
						anchors.margins: 6
						verticalAlignment: TextInput.AlignVCenter
						color: match.textColor
						selectByMouse: true
						clip: true
						onAccepted: match.hud.saveReplay(text)
					}
				}
				ReplayButton {
					id: saveButton
					objectName: "replayConfirmSave"
					label: qsTr("Save")
					onPressed: match.hud.saveReplay(slot.text)
				}
			}

			ReplayText {
				width: parent.width
				visible: match.hud.menuStatus.length > 0
				text: match.hud.menuStatus
				color: match.muted
				elide: Text.ElideNone
				wrapMode: Text.Wrap
			}
		}
	}

	Rectangle {
		id: statistics
		objectName: "matchStatistics"
		visible: match.statsOpen
		x: 12
		y: match.playingReplay ? controls.y + controls.height + 8 : liveMatchButton.y + liveMatchButton.height + 8
		width: Math.max(0, Math.min(1100, match.width - 24))
		height: Math.max(0, Math.min(366, match.height - match.bottomInset - y - 12))
		color: match.panel
		border.color: match.border
		radius: 6

		MouseArea {
			anchors.fill: parent
			acceptedButtons: Qt.AllButtons
			onWheel: wheel => wheel.accepted = true
		}
		Row {
			id: tabs
			x: 10
			y: 8
			spacing: 6
			ReplayButton {
				label: qsTr("Match overview")
				active: !match.showAi
				onPressed: match.showAi = false
			}
			ReplayButton {
				objectName: "replayAiTab"
				label: qsTr("AI performance")
				active: match.showAi
				onPressed: match.showAi = true
			}
		}

		Flickable {
			anchors.left: parent.left
			anchors.right: parent.right
			anchors.top: tabs.bottom
			anchors.bottom: parent.bottom
			anchors.margins: 9
			contentWidth: match.showAi ? aiTable.width : matchTable.width
			contentHeight: match.showAi ? aiTable.height : matchTable.height
			boundsBehavior: Flickable.StopAtBounds
			clip: true

			Column {
				id: matchTable
				visible: !match.showAi
				readonly property var sizes: [144, 240, 72, 73, 77, 72, 92, 68, 88, 75]
				GridRow {
					header: true
					widths: matchTable.sizes
					cells: [qsTr("Player"), qsTr("Food / Wood / Gold / Stone"), qsTr("Military"),
						qsTr("Techs"), qsTr("Pop"), qsTr("HP"), qsTr("Bldg value"),
						qsTr("K / D"), qsTr("Killed HP"), qsTr("Score")]
				}
				Repeater {
					model: match.hud.matchPlayers
					delegate: GridRow {
						required property var modelData
						widths: matchTable.sizes
						selectable: match.playingReplay
						selected: match.playingReplay && modelData.id === match.hud.replayViewer
						cells: [modelData.name, [modelData.food, modelData.wood, modelData.gold, modelData.stone].join(" / "),
							modelData.army, modelData.techs, modelData.pop + " / " + modelData.popCap,
							modelData.hp, modelData.buildingValue, modelData.kills + " / " + modelData.deaths,
							modelData.killedHp, modelData.score]
						onPressed: match.hud.viewReplayPlayer(modelData.id)
					}
				}
			}

			Column {
				id: aiTable
				visible: match.showAi
				readonly property var sizes: [156, 72, 106, 97, 106, 92, 90, 100, 78]
				readonly property var players: match.hud.matchAi
				readonly property var performance: match.hud.matchPerformance
				readonly property var selected: match.playingReplay
					? players.find(row => row.player === match.hud.replayViewer)
					: players.find(row => row.player === match.inspectedAi) || players[0]
				readonly property var phases: selected ? Object.keys(selected.phases) : []

				function summary(name, row) {
					return [name, row.invoke_calls, row.cpu_samples ? match.milliseconds(row.cpu_total_us) : "—",
						row.cpu_samples ? match.milliseconds(row.cpu_max_us) : "—",
						match.milliseconds(row.total_us), match.milliseconds(row.max_us),
						match.rate(row.visibility_hits, row.visibility_hits + row.visibility_misses),
						match.rate(row.economy_hits, row.economy_hits + row.economy_misses),
						match.rate(row.dispatches_rejected, row.dispatches_rejected + row.dispatches_accepted)]
				}

				ReplayText {
					height: 32
					text: aiTable.performance && aiTable.performance.batches !== undefined
						? qsTr("Simulation · %1 batches · CPU %2 (peak %3) · elapsed %4 (peak %5)")
							.arg(aiTable.performance.batches)
							.arg(aiTable.performance.cpu_samples ? match.milliseconds(aiTable.performance.cpu_total_us) : "—")
							.arg(aiTable.performance.cpu_samples ? match.milliseconds(aiTable.performance.cpu_max_us) : "—")
							.arg(match.milliseconds(aiTable.performance.total_us))
							.arg(match.milliseconds(aiTable.performance.max_us)) : ""
				}
				ReplayText {
					height: visible ? 34 : 0
					visible: aiTable.players.length === 0
					text: qsTr("No AI telemetry for this match.")
				}
				GridRow {
					visible: aiTable.players.length > 0
					header: true
					widths: aiTable.sizes
					cells: [qsTr("AI"), qsTr("Calls"), qsTr("CPU total"), qsTr("CPU peak"), qsTr("Elapsed"), qsTr("Peak"),
						qsTr("Vision hit"), qsTr("Economy hit"), qsTr("Rejected")]
				}
				GridRow {
					visible: aiTable.players.length > 0
					widths: aiTable.sizes
					cells: aiTable.summary(qsTr("All AI"), match.overall(aiTable.players))
				}
				Repeater {
					model: aiTable.players
					delegate: GridRow {
						required property var modelData
						widths: aiTable.sizes
						selectable: true
						selected: !!aiTable.selected && modelData.player === aiTable.selected.player
						cells: aiTable.summary(qsTr("Seat %1 · %2").arg(modelData.player).arg(modelData.strategy), modelData)
						onPressed: {
							if (match.playingReplay)
								match.hud.viewReplayPlayer(modelData.player)
							else
								match.inspectedAi = modelData.player
						}
					}
				}
				GridRow {
					visible: aiTable.phases.length > 0
					header: true
					widths: [156, 72, 106, 97, 106, 97, 106]
					cells: [qsTr("Selected AI phase"), qsTr("Calls"), qsTr("CPU total"), qsTr("CPU peak"), qsTr("Elapsed"), qsTr("Peak"), qsTr("P95 ≤")]
				}
				Repeater {
					model: aiTable.phases
					delegate: GridRow {
						required property string modelData
						readonly property var phase: aiTable.selected?.phases[modelData] || {}
						widths: [156, 72, 106, 97, 106, 97, 106]
						cells: [modelData.replace(/_/g, " "), phase.calls, phase.cpu_samples ? match.milliseconds(phase.cpu_total_us) : "—",
							phase.cpu_samples ? match.milliseconds(phase.cpu_max_us) : "—", match.milliseconds(phase.total_us || 0),
							match.milliseconds(phase.max_us || 0), match.milliseconds(phase.p95_us || 0)]
					}
				}
			}
		}
	}
}
