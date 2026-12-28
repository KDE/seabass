// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Window
import SeabassGui
import "GameLevels.js" as Levels
import "GameLogic.js" as Logic
import "GameSprites.js" as Sprites
import "GameScenery.js" as Scenery
import "GameEnding.js" as Ending

// The game: a small fish swims through three levels against the current,
// pops enemies with bubbles, and collects pearls. Self-contained, so any
// page can show it. It draws a 320 x 180 picture, scaled up by a whole
// number with no smoothing, runs at about 30 steps a second, and stands
// still while it is not on screen. Progress is written only when a level
// ends, when the game is paused and when it is closed (saveNow()).
// Nothing here uses the network.

FocusScope {
    id: root

    // Where the files go; empty means the application data folder.
    property string dataDirectory: ""
    // Only the tests use these.
    readonly property alias gameStore: store
    readonly property alias gameAudio: audio
    readonly property alias gameMode: root.mode

    // title | scores | settings | playing | paused | levelend | over | entry | won | ending
    property string mode: "title"
    // The screen the help came from, and goes back to.
    property string previousMode: "title"
    property var game: null
    // The ending after the last level: the dash, the ride, Atlantis, Nemo and
    // the credits (GameEnding.js). The treasure caves found on this run are
    // kept here (not saved) and open Atlantis's gate.
    property var ending: null
    property var cavesFound: []
    // A long operation of the application that the player waits for, or null
    // (--justplay). Anything with progress (0..1, or -1 when unknown), state
    // (0 running, 1 done, 2 failed) and message works: see WaitingJob.
    property var job: null
    // The job failed: the pause screen shows why, and leaving returns to the application.
    property bool jobFailed: false
    property string jobMessage: ""
    // The player asked to go back to the application; the window closes.
    signal exitRequested()
    property var unlocked: []
    property int selected: 0
    property int finalScore: 0
    property string endReason: ""

    property int hudPearls: 0
    property int hudAir: 0
    property int hudScore: 0
    property var hudTimers: []

    readonly property bool shown: visible && (!Window.window
                                              || (Window.window.visible && Window.window.visibility !== Window.Minimized))
    // The picture fills the window as far as the shape allows, so a maximised
    // window has no black frame. The scale need not be a whole number.
    // The title fish swims above the menu column at any window size (picture pixels).
    readonly property real titleFishY: Math.max(2, Math.floor((titleColumn.y - viewport.y) / pixelScale) - 28)
    // Canvas pixels per world unit (hi-bit: two).
    readonly property int detail: 2
    readonly property real pixelScale: Math.max(1, Math.min(width / Levels.width, height / Levels.height))

    property var held: ({})
    property real pointerX: 0
    property real pointerY: 0
    property bool pointerDown: false
    property int ticks: 0
    // The secret word: typed in order within cheatWindow ticks (5 s) it opens
    // the cheat screen, where one or more options are ticked for the run.
    readonly property string cheatWord: "sebas"
    readonly property int cheatWindow: 150
    // True once any option was ticked: the run is marked on the score board.
    property bool cheat: false
    // Sticky: a game where any cheat was on at any point is off the board.
    readonly property string endMessage: cheated
        ? qsTr("%1. Score %2. Cheats were on: no high score this time").arg(endReason).arg(finalScore)
        : qsTr("%1. Score %2").arg(endReason).arg(finalScore)
    property bool cheated: false
    readonly property var cheatItems: [
        { id: "lives", label: qsTr("Unlimited lives") },
        { id: "speed", label: qsTr("Endless speedup") },
        { id: "harpoons", label: qsTr("Endless harpoons") },
        { id: "shield", label: qsTr("Endless shield") },
        { id: "magnet", label: qsTr("Endless magnet") }
    ]
    property var cheatOptions: ({ lives: false, speed: false, harpoons: false, shield: false, magnet: false })
    property int cheatIndex: 0
    property int cheatStart: 0
    property var ambient: []

    focus: true
    clip: true

    GameStore {
        id: store
        directory: root.dataDirectory
    }

    GameAudio {
        id: audio
        muted: store.muted
    }

    readonly property var menuItems: {
        const items = []
        if (store.hasSuspended) {
            items.push({ id: "resume", label: qsTr("Continue where you left off") })
        }
        if (store.hasSave) {
            items.push({ id: "continue", label: qsTr("Continue") })
        }
        items.push({ id: "new", label: qsTr("New game") })
        items.push({ id: "scores", label: qsTr("High scores") })
        items.push({ id: "settings", label: qsTr("Settings") })
        return items
    }

    // The three modes of the settings screen, in the order shown.
    readonly property var difficultyItems: [
        { id: "easy", label: qsTr("Easy") },
        { id: "normal", label: qsTr("Normal") },
        { id: "hard", label: qsTr("Hard") }
    ]

    function difficultyLabel(id) {
        for (const item of difficultyItems) {
            if (item.id === id) {
                return item.label
            }
        }
        return ""
    }

    function openSettings() {
        mode = "settings"
        selected = Math.max(0, difficultyItems.findIndex(item => item.id === store.difficulty))
    }

    function chooseDifficulty(id) {
        store.difficulty = id
        audio.playEffect("select")
    }

    function leaveSettings() {
        mode = "title"
        selected = menuItems.findIndex(item => item.id === "settings")
    }

    function levelTitle(i) {
        const titles = [qsTr("The Coral Reef"), qsTr("The Kelp Forest"), qsTr("The Deep"), qsTr("The U-boat")]
        return i < titles.length ? titles[i] : Levels.levels[i].title
    }

    function startLevel(index, pearls, air) {
        store.discardSuspended()
        game = Logic.newState(index, pearls, air, store.difficulty)
        applyCheats()
        syncJob(false)
        if (unlocked.indexOf(Levels.levels[index].id) < 0) {
            unlocked = unlocked.concat([Levels.levels[index].id])
        }
        mode = "playing"
        audio.playTune(index)
        syncHud()
        root.requestPaint()
    }

    // The ticked options go into the running game; one tick marks the run.
    function applyCheats() {
        const o = cheatOptions
        cheat = o.lives || o.speed || o.harpoons || o.shield || o.magnet
        if (cheat) {
            cheated = true
        }
        if (game) {
            game.cheated = cheated
            game.cheat = o.lives
            game.cheats = { speed: o.speed, harpoons: o.harpoons, shield: o.shield, magnet: o.magnet }
        }
    }

    function toggleCheat(index) {
        const id = cheatItems[index].id
        const o = Object.assign({}, cheatOptions)
        o[id] = !o[id]
        cheatOptions = o
        applyCheats()
        audio.playEffect("powerup")
        saveNow()
    }

    // The secret word pauses the game and opens the options over it.
    function openCheats() {
        if (mode === "playing") {
            pause()
        }
        if (mode === "paused" && !jobFailed) {
            selected = 0
            mode = "cheats"
        }
    }

    function closeCheats() {
        if (mode === "cheats") {
            mode = "paused"
            resume()
        }
    }

    // Feed one typed letter to the secret word; true when it just completed.
    function typeCheat(text) {
        const c = text.toLowerCase()
        if (c.length !== 1) {
            return false
        }
        if (cheatIndex > 0 && ticks - cheatStart > cheatWindow) {
            cheatIndex = 0
        }
        if (c !== cheatWord[cheatIndex]) {
            cheatIndex = 0
        }
        if (c !== cheatWord[cheatIndex]) {
            return false
        }
        if (cheatIndex === 0) {
            cheatStart = ticks
        }
        cheatIndex += 1
        if (cheatIndex < cheatWord.length) {
            return false
        }
        cheatIndex = 0
        return true
    }

    // F toggles fullscreen on the window the game sits in; leaving it goes
    // back to what the window was before (maximized or windowed).
    property int visibilityBefore: Window.Windowed

    function toggleFullScreen() {
        const w = root.Window.window
        if (!w) {
            return
        }
        if (w.visibility === Window.FullScreen) {
            w.visibility = visibilityBefore
        } else {
            visibilityBefore = w.visibility === Window.Minimized || w.visibility === Window.Hidden ? Window.Windowed : w.visibility
            w.visibility = Window.FullScreen
        }
    }

    function chooseMenu(id) {
        cheatOptions = { lives: false, speed: false, harpoons: false, shield: false, magnet: false }
        cheat = false
        cheated = false
        if (id === "resume") {
            resumeSuspended()
        } else if (id === "continue") {
            unlocked = store.unlocked
            const index = Math.min(store.level, Levels.levels.length - 1)
            startLevel(index, store.pearls, store.air)
        } else if (id === "new") {
            store.newGame()
            unlocked = []
            cavesFound = []
            startLevel(0, 0, Logic.startAirFor(store.difficulty))
        } else if (id === "scores") {
            mode = "scores"
        } else if (id === "settings") {
            openSettings()
        }
        audio.playEffect("select")
    }

    // Brings back the game that was suspended, paused. The file is single use:
    // it is gone once read, whether or not it could be restored.
    function resumeSuspended() {
        let saved = null
        try {
            saved = JSON.parse(store.takeSuspended())
        } catch (e) {
            saved = null
        }
        const where = Logic.savedLevel(saved)
        if (!where) {
            return
        }
        const state = Logic.newState(where.levelIndex, 0, 0, where.difficulty)
        if (!Logic.restore(state, saved)) {
            return
        }
        unlocked = store.unlocked
        const c = state.cheats
        cheatOptions = { lives: state.cheat === true, speed: c.speed, harpoons: c.harpoons, shield: c.shield, magnet: c.magnet }
        cheated = state.cheated === true
        game = state
        applyCheats()
        syncJob(false)
        mode = "paused"
        audio.playTune(where.levelIndex)
        audio.suspend()
        syncHud()
        root.requestPaint()
    }

    // Hands the job's progress and state to the running level. A level that
    // starts after the job is done gets its ring without the popup or the jingle.
    function syncJob(announce) {
        if (!job) {
            return
        }
        const failed = job.state === 2
        jobMessage = job.message
        if (game) {
            const events = Logic.setJob(game, job.progress, failed ? "failed" : (job.state === 1 ? "done" : "running"),
                                        job.message, announce)
            for (const e of events) {
                audio.playEffect(e)
            }
        }
        if (failed && !jobFailed) {
            jobFailed = true
            if (mode !== "entry") {
                audio.suspend()
                mode = "paused"
                saveNow()
            }
        }
    }

    readonly property bool jobDone: job !== null && job.state === 1

    // Back to the application, keeping the level checkpoint.
    function leave() {
        saveNow()
        exitRequested()
    }

    Connections {
        target: root.job
        ignoreUnknownSignals: true
        function onProgressChanged() { root.syncJob(true) }
        function onStateChanged() { root.syncJob(true) }
        function onMessageChanged() { root.syncJob(true) }
    }

    onJobChanged: syncJob(true)

    // Writes where the player stands: the start of the level, so a retry
    // can never count pearls twice.
    function saveNow() {
        if (game && (mode === "playing" || mode === "paused" || mode === "cheats")) {
            store.saveProgress(game.levelIndex, game.carryPearls, game.carryAir, unlocked)
            // Only a living fish mid-level is worth suspending; a dying one is
            // not, and must not leave an older suspend behind.
            if (game.status === "playing") {
                store.suspendGame(JSON.stringify(Logic.serialize(game)))
            } else {
                store.discardSuspended()
            }
        }
    }

    function pause() {
        // No pause while the fish dies: it would save a game with no air left.
        if (mode === "playing" && !(game && game.status === "over")) {
            mode = "paused"
            audio.suspend()
            saveNow()
        }
    }

    function resume() {
        if (mode === "paused") {
            mode = "playing"
            audio.resume()
        }
    }

    // Page 0 of help lists the controls, page 1 tells the story.
    property int helpPage: 0

    // Help opens over the title or a paused game; a running game pauses first.
    function showHelp() {
        if (mode === "playing") {
            pause()
        }
        if (mode === "title" || mode === "paused") {
            previousMode = mode
            helpPage = 0
            mode = "help"
        }
    }

    function closeHelp() {
        if (mode === "help") {
            mode = previousMode
        }
    }

    function toTitle() {
        audio.stopTune()
        ending = null
        mode = "title"
        selected = 0
        audio.playTune(-1)
    }

    function finishLevel() {
        audio.stopTune()
        audio.playEffect("levelend")
        const next = game.levelIndex + 1
        if (next < Levels.levels.length) {
            const id = Levels.levels[next].id
            const list = unlocked.indexOf(id) < 0 ? unlocked.concat([id]) : unlocked
            unlocked = list
            store.saveProgress(next, game.pearls, game.air, list)
            mode = "levelend"
        } else {
            finalScore = game.score
            endReason = qsTr("You escaped the U-boat")
            // The checkpoint stays until the pearls are counted, so leaving
            // during the dash or the ride resumes the last level.
            held = ({})
            ending = Ending.newEnding(game.pearls, game.score, cavesFound.length)
            mode = "ending"
        }
    }

    // The dash is won, the ride and the counting are over.
    function endingCounted() {
        store.newGame()
        mode = !cheated && store.qualifies(finalScore) ? "entry" : "won"
    }

    // After the name or the "won" page: Nemo, then the credits, then the board.
    function afterWin() {
        if (ending && ending.stage === "city") {
            Ending.setStage(ending, "nemo")
            held = ({})
            mode = "ending"
        } else {
            toTitle()
        }
    }

    function stepEnding() {
        const events = Ending.step(ending, input())
        for (const e of events) {
            if (e === "failed") {
                if (cheatOptions.lives) {
                    // Unlimited lives: a failed try costs nothing.
                    Ending.restartDash(ending)
                    audio.playEffect("hit")
                } else if (game.air > 1) {
                    game.air -= 1
                    syncHud()
                    Ending.restartDash(ending)
                    audio.playEffect("hit")
                } else {
                    finishGame()
                }
                return
            } else if (e === "saved") {
                audio.playEffect("powerup")
            } else if (e === "pearl") {
                audio.playEffect("pearl")
            } else if (e === "counted") {
                endingCounted()
                return
            } else if (e === "creditsdone") {
                ending = null
                mode = "scores"
                return
            }
        }
    }

    // Fire, Enter or Escape skip a cutscene after the first second.
    function skipEnding() {
        if (ending && ending.stage !== "dash") {
            Ending.skip(ending)
            if (ending.stage === "done") {
                ending = null
                mode = "scores"
            }
        }
    }

    function finishGame() {
        audio.stopTune()
        finalScore = game.score
        endReason = qsTr("Out of air")
        ending = null
        mode = !cheated && store.qualifies(finalScore) ? "entry" : "over"
    }

    function submitName(name) {
        store.submitScore(name, finalScore)
        if (ending && ending.stage === "city") {
            afterWin()
        } else {
            mode = "scores"
        }
    }

    function nextLevel() {
        const index = Math.min(store.level, Levels.levels.length - 1)
        startLevel(index, store.pearls, store.air)
    }

    function syncHud() {
        if (!game) {
            return
        }
        hudPearls = game.pearls
        hudAir = game.air
        hudScore = game.score
        const list = Logic.activeTimers(game)
        const key = JSON.stringify(list.map(t => [t.type, Math.ceil(t.ticks / 30)]))
        if (key !== JSON.stringify(hudTimers.map(t => [t.type, Math.ceil(t.ticks / 30)]))) {
            hudTimers = list
        }
    }

    function input() {
        let ax = (held.left ? -1 : 0) + (held.right ? 1 : 0)
        let ay = (held.up ? -1 : 0) + (held.down ? 1 : 0)
        let fire = !!held.fire
        if (pointerDown && game) {
            // Steer toward the finger or mouse, relative to the fish.
            const fx = (game.fish.x - game.cam + 15) * pixelScale + viewport.x
            const fy = (game.fish.y + 8) * pixelScale + viewport.y
            ax = Math.max(-1, Math.min(1, (pointerX - fx) / (20 * pixelScale)))
            ay = Math.max(-1, Math.min(1, (pointerY - fy) / (20 * pixelScale)))
            fire = true
        }
        return { ax: ax, ay: ay, fire: fire, harpoon: !!held.harpoon }
    }

    // Both canvases: the world and the screen-fixed overlay.
    function requestPaint() {
        canvas.requestPaint()
        overlay.requestPaint()
    }

    function tick() {
        ticks += 1
        if (mode === "playing" && game) {
            const events = Logic.step(game, input())
            for (const e of events) {
                if (e === "levelend") {
                    continue
                }
                if (e === "jobexit") {
                    leave()
                    return
                }
                audio.playEffect(e)
            }
            syncHud()
            if (game.status !== "playing") {
                store.discardSuspended()
            }
            if (game.cave && game.cave.done && game.level && cavesFound.indexOf(game.level.id) < 0) {
                cavesFound = cavesFound.concat([game.level.id])
            }
            if (game.status === "levelend") {
                finishLevel()
            } else if (Logic.deathDone(game)) {
                finishGame()
            }
        }
        if (ending && (mode === "ending" || mode === "entry" || mode === "won")) {
            if (mode === "ending") {
                stepEnding()
            } else {
                Ending.step(ending, null)
            }
        }
        if (mode === "ending" || inEnding || mode === "playing" || mode === "title" || mode === "scores" || mode === "settings" || mode === "levelend") {
            root.requestPaint()
        }
    }

    onShownChanged: {
        tickDebt = 0
        if (!shown) {
            pause()
        } else if (mode === "title") {
            audio.playTune(-1)
        }
    }

    Component.onCompleted: {
        for (let i = 0; i < 40; i++) {
            ambient.push({ x: Math.random() * Levels.width, y: Math.random() * Levels.height, r: Math.random() })
        }
        if (shown) {
            audio.playTune(-1)
        }
    }

    Component.onDestruction: saveNow()

    // The game runs 30 logic ticks a second, but the picture follows the
    // display: one frame per refresh, and a tick whenever 1/30 s has gone by.
    // A long gap (a suspend, a stall) drops the backlog instead of racing.
    readonly property real tickSeconds: 1 / 30
    readonly property int maxTicksPerFrame: 4
    property real tickDebt: 0

    function advance(seconds) {
        tickDebt += seconds
        let n = 0
        while (tickDebt >= tickSeconds && n < maxTicksPerFrame) {
            tickDebt -= tickSeconds
            n += 1
            tick()
        }
        if (tickDebt >= tickSeconds) {
            tickDebt = 0
        }
    }

    FrameAnimation {
        running: root.shown
        onTriggered: root.advance(frameTime)
    }

    // The world is drawn at whole logical pixels from floor(cam) and the
    // canvas is then slid left by the fraction of a logical pixel, in whole
    // screen pixels, so a slow camera moves by screen pixels, not by a block
    // of pixelScale of them. The canvas is one logical pixel wider for that.
    readonly property bool inEnding: ending !== null && (mode === "ending" || mode === "entry" || mode === "won")
    readonly property bool inWorld: game !== null && !inEnding && (mode === "playing" || mode === "paused" || mode === "cheats" || mode === "levelend" || mode === "over" || mode === "entry" || mode === "won"
                                                      || (mode === "help" && previousMode === "paused"))
    // What the last picture used, for the screen position of the world.
    property int paintedCamI: 0
    property int paintedShift: 0
    property int paintCount: 0
    // Tests switch this on to read every painted frame.
    property bool recordPaints: false
    property var paintLog: []
    readonly property real worldScreenX: -(paintedCamI * pixelScale + paintedShift)

    Rectangle {
        anchors.fill: parent
        color: "#04121e"
    }

    // What the picture does not reach is filled in the level's own colours:
    // the water bands run out sideways and upwards, the floor downwards.
    readonly property var paintTheme: inEnding ? Ending.atlantisTheme : inWorld && game.level ? game.level.theme : Levels.defaultTheme
    Item {
        id: surround
        anchors.fill: parent
        Repeater {
            model: root.paintTheme.bands
            delegate: Rectangle {
                required property int index
                required property string modelData
                x: 0
                width: root.width
                y: index === 0 ? 0 : viewport.y + index * 30 * root.pixelScale
                height: (index === root.paintTheme.bands.length - 1 ? root.height : viewport.y + (index + 1) * 30 * root.pixelScale) - y
                color: modelData
            }
        }
        Rectangle {
            x: 0
            width: root.width
            y: viewport.y + Levels.floorTop * root.pixelScale
            height: root.height - y
            color: root.paintTheme.floor
        }
    }

    Item {
        id: viewport
        width: Math.round(Levels.width * root.pixelScale)
        height: Math.round(Levels.height * root.pixelScale)
        x: Math.round((root.width - width) / 2)
        y: Math.round((root.height - height) / 2)
        clip: true

        Canvas {
            id: canvas
            // The world stays 320x180 units; the canvas holds DETAIL pixels per
            // unit and onPaint scales the context, so the logic is untouched.
            readonly property int worldW: Levels.width + 1
            width: worldW * root.detail
            height: Levels.height * root.detail
            scale: root.pixelScale / root.detail
            transformOrigin: Item.TopLeft
            x: -root.paintedShift
            renderTarget: Canvas.Image
            smooth: false
            antialiasing: false

            // A fish dies: a white jolt, then it blanches and rolls belly up
            // while its air escapes and the water around it goes dark.
            function paintDeath(ctx, g, cam, t) {
                const fx = g.fish.x - cam
                const fy = g.fish.y
                ctx.fillStyle = "rgba(2,8,14," + Logic.deathDarkness(g) + ")"
                ctx.fillRect(0, 0, worldW, Levels.height)
                if (Logic.deathFlash(g)) {
                    const jolt = (t & 1) ? 2 : -2
                    canvas.rects(ctx, (t >> 1) & 1 ? Sprites.fishFlash : Sprites.fish[0], fx + jolt, fy, 0)
                } else {
                    const roll = Logic.deathRoll(g)
                    const pale = Logic.deathPale(g)
                    const sx = Math.max(0.08, Math.abs(Math.cos(Math.PI * roll)))
                    const flip = roll > 0.5 ? -1 : 1
                    ctx.save()
                    ctx.translate(Math.round(fx), Math.round(fy) + 8)
                    ctx.scale(1, sx * flip)
                    ctx.translate(0, -8)
                    const body = g.shades ? Sprites.fishDead : Sprites.fish[0]
                    ctx.globalAlpha = 1 - pale
                    canvas.rects(ctx, body, 0, 0, 0)
                    ctx.globalAlpha = pale
                    canvas.rects(ctx, Sprites.fishPale, 0, 0, 0)
                    ctx.restore()
                    ctx.globalAlpha = 1
                }
                if (g.shades) {
                    canvas.rects(ctx, Sprites.shades, g.shades.x - cam, g.shades.y, 0)
                }
                ctx.strokeStyle = "#bfe9f7"
                ctx.lineWidth = 1
                for (const b of g.deathBubbles) {
                    ctx.globalAlpha = Math.min(1, b.life / 20)
                    ctx.beginPath()
                    ctx.arc(Math.round(b.x - cam) + 0.5, Math.round(b.y) + 0.5, b.r, 0, Math.PI * 2)
                    ctx.stroke()
                }
                ctx.globalAlpha = 1
            }

            // A soft round halo behind a pearl, in half-unit steps of falling alpha.
    function pearlGlow(ctx, x, y, alpha) {
        const g = ctx.createRadialGradient(x, y, 1, x, y, 8)
        g.addColorStop(0, "rgba(255,216,74," + (alpha * 2.2) + ")")
        g.addColorStop(1, "rgba(255,216,74,0)")
        ctx.fillStyle = g
        ctx.fillRect(x - 8, y - 8, 16, 16)
    }

    // The bubble the fish spits: a clear ring with a bright glint.
    // The player's own shots must stand out on every water: a dark outline,
    // a bright core, and a short trail behind.
    function bubbleShot(ctx, x, y) {
        const cx = Math.round(x * 2) / 2
        const cy = Math.round(y * 2) / 2
        // Trail: three fading dots behind (shots travel to the right).
        for (let i = 1; i <= 3; ++i) {
            const tx = cx - 3 - i * 3
            ctx.fillStyle = "#04121e"
            ctx.fillRect(tx - 1.5, cy - 1.5, 3, 3)
            ctx.fillStyle = i === 1 ? "#ffffff" : (i === 2 ? "#bff3ff" : "#7fd8f0")
            ctx.fillRect(tx - 1, cy - 1, 2, 2)
        }
        // Dark outline, cyan ring, white core.
        ctx.fillStyle = "#04121e"
        ctx.fillRect(cx - 3.5, cy - 2.5, 7, 5)
        ctx.fillRect(cx - 2.5, cy - 3.5, 5, 7)
        ctx.fillStyle = "#35c4ee"
        ctx.fillRect(cx - 3, cy - 2, 6, 4)
        ctx.fillRect(cx - 2, cy - 3, 4, 6)
        ctx.fillStyle = "#ffffff"
        ctx.fillRect(cx - 2, cy - 2, 4, 4)
        ctx.fillStyle = "#bff3ff"
        ctx.fillRect(cx - 1, cy - 1, 2, 2)
        ctx.fillStyle = "#ffffff"
        ctx.fillRect(cx - 2, cy - 2, 1, 1)
    }

    // A sprite with a dark outline all round it.
    function outlined(ctx, list, ox, oy) {
        const dark = list.map(r => [r[0], r[1], r[2], r[3], "#04121e"])
        for (const d of [[-1, 0], [1, 0], [0, -1], [0, 1], [-1, -1], [1, 1], [-1, 1], [1, -1]]) {
            rects(ctx, dark, ox + d[0] * 0.5, oy + d[1] * 0.5, 0)
        }
        rects(ctx, list, ox, oy, 0)
    }

    function rects(ctx, list, ox, oy, flipWidth) {
                for (const r of list) {
                    ctx.fillStyle = r[4]
                    const x = flipWidth > 0 ? flipWidth - r[0] - r[2] : r[0]
                    ctx.fillRect(Math.round((ox + x) * root.detail) / root.detail, Math.round((oy + r[1]) * root.detail) / root.detail, r[2], r[3])
                }
            }

            // The trawler: a hull at the top, a cable and the net on the floor. Where it
            // has passed the sea is left barren: kelp and rocks flattened, dull colours.
            function paintTrawler(ctx, g, cam, t) {
                const tr = g.trawler
                if (tr.phase === "none" || tr.phase === "idle") {
                    return
                }
                const hullX = tr.x + 70
                if (tr.phase === "sweep" || tr.phase === "done") {
                    const from = Math.round(tr.from - cam)
                    const to = Math.round(Math.min(tr.x, g.level.length) - cam)
                    if (to > from) {
                        ctx.fillStyle = "rgba(60,56,50,0.9)"
                        ctx.fillRect(from, Levels.floorTop - 36, to - from, 36)
                        ctx.fillStyle = "#3a3630"
                        ctx.fillRect(from, Levels.floorTop, to - from, 3)
                        for (let x = from; x < to; x += 6) {
                            ctx.fillStyle = "#4a443c"
                            ctx.fillRect(x, Levels.floorTop - 2 - (x * 7) % 4, 3, 2)
                        }
                    }
                }
                if (tr.phase !== "warn" && tr.phase !== "sweep") {
                    return
                }
                canvas.rects(ctx, Sprites.trawlerHull, Math.round(hullX - cam), 1 + Math.round(Math.sin(t / 7)), 0)
                if (tr.phase === "sweep") {
                    const nx = tr.x - 12 - cam
                    ctx.fillStyle = "#8a7a55"
                    for (let y = 6; y < tr.top; y += 4) {
                        ctx.fillRect(Math.round(nx + 6 + (tr.top - y) / 8), y, 1, 2)
                    }
                    canvas.rects(ctx, Sprites.trawlerNet, nx, tr.top, 0)
                }
            }

            // The boss of the level: the orca, the ghost ship or the kraken, with
            // the warning of its attack. Flashes white when hit, blinks while dying.
            function paintBoss(ctx, g, cam, t) {
                const b = g.boss
                if (!b) {
                    return
                }
                const bx = b.x - cam
                const by = b.y
                const blink = (0.35 + 0.35 * ((t >> 1) & 1))
                if (b.type === "orca") {
                    if (b.phase === "warn" && b.dying === 0) {
                        ctx.fillStyle = "rgba(255,80,80," + blink + ")"
                        ctx.fillRect(0, Math.round(b.warnY + b.h / 2), canvas.worldW, 1)
                    }
                    if (b.dying > 0 && ((t >> 1) & 1)) {
                        return
                    }
                    canvas.rects(ctx, b.flash > 0 ? Sprites.orcaFlash : Sprites.orca, bx, by, 0)
                    return
                }
                if (b.type === "ship") {
                    if (b.dying > 0 && ((t >> 1) & 1)) {
                        return
                    }
                    canvas.rects(ctx, b.flash > 0 ? Sprites.shipFlash : Sprites.ship, bx, by, 0)
                    return
                }
                if (b.type === "uboat") {
                    if (b.warn > 0 && b.dying === 0) {
                        ctx.fillStyle = "rgba(255,80,80," + blink + ")"
                        ctx.fillRect(0, Math.round(b.warnY), Math.round(bx), 1)
                    }
                    if (b.dying > 0) {
                        // Cracks and a stream of bubbles while it sinks.
                        ctx.fillStyle = "#04121e"
                        for (let i = 0; i < 4; i++) {
                            ctx.fillRect(Math.round(bx + 12 + i * 15), Math.round(by + 12 + (i % 2) * 8), 1, 9)
                        }
                        ctx.fillStyle = "#bfe9f7"
                        for (let i = 0; i < 6; i++) {
                            const age = (t * 2 + i * 13) % 40
                            ctx.fillRect(Math.round(bx + 10 + i * 10 + Math.sin(t / 4 + i) * 2), Math.round(by - age), 2, 2)
                        }
                        if ((t >> 1) & 1) {
                            return
                        }
                    }
                    canvas.rects(ctx, b.flash > 0 ? Sprites.uboatFlash : Sprites.uboat, bx, by, 0)
                    return
                }
                if (b.sweep.warn > 0 && b.dying === 0) {
                    ctx.fillStyle = "rgba(255,80,80," + blink + ")"
                    ctx.fillRect(Math.round(bx - 200), Math.round(b.sweep.y), 200, 1)
                }
                if (b.sweep.active > 0) {
                    ctx.fillStyle = "#6a2a8a"
                    ctx.fillRect(Math.round(bx - 200), Math.round(b.sweep.y) - 4, 200, 8)
                    ctx.fillStyle = "#b070d0"
                    ctx.fillRect(Math.round(bx - 200), Math.round(b.sweep.y) - 2, 200, 3)
                }
                if (b.dying > 0 && ((t >> 1) & 1)) {
                    return
                }
                // Eight tentacles that wave along the bottom of the body.
                ctx.fillStyle = b.flash > 0 ? "#ffffff" : "#8e45b0"
                for (let i = 0; i < 8; i++) {
                    const tx = bx + 4 + i * 6.5
                    for (let k = 0; k < 14; k++) {
                        const wx = Math.sin(t / 5 + i * 0.9 + k * 0.5) * (2 + k * 0.5)
                        ctx.fillRect(Math.round(tx + wx), Math.round(by + 36 + k * 1.2), 4, 2)
                    }
                }
                canvas.rects(ctx, b.flash > 0 ? Sprites.krakenFlash : Sprites.kraken, bx, by, 0)
            }

            // The U-boat level: the sonar ring and its warnings, mines on their
            // chains, depth charges and the blasts.
            function paintHazards(ctx, g, cam, t) {
                const sn = g.sonar
                if (sn) {
                    if (sn.ring) {
                        ctx.strokeStyle = "rgba(140,230,200," + Math.max(0.15, 0.7 - sn.ring.r / 500) + ")"
                        ctx.beginPath()
                        ctx.arc(Math.round(sn.ring.x - cam), Math.round(sn.ring.y), sn.ring.r, 0, Math.PI * 2)
                        ctx.stroke()
                    }
                    for (const w of sn.warns) {
                        // A blip on the fish, and a line back to where the torpedo comes from.
                        if ((t >> 1) & 1) {
                            ctx.strokeStyle = "rgba(255,80,80,0.9)"
                            ctx.strokeRect(Math.round(w.x - cam) - 6.5, Math.round(w.y) - 6.5, 13, 13)
                        }
                        ctx.fillStyle = "rgba(255,80,80,0.5)"
                        ctx.fillRect(Math.round(w.ox - cam) - 2, Math.round(w.oy) - 2, 4, 4)
                    }
                }
                for (const m of g.mines) {
                    const mx = Math.round(m.x - cam)
                    const my = Math.round(m.y)
                    if (mx < -20 || mx > Levels.width + 20) {
                        continue
                    }
                    if (!m.loose) {
                        ctx.fillStyle = "#2a3036"
                        for (let y = my + 6; y < Levels.floorTop; y += 4) {
                            ctx.fillRect(mx, y, 1, 2)
                        }
                    }
                    ctx.fillStyle = "#1c2230"
                    ctx.fillRect(mx - 4, my - 6, 8, 12)
                    ctx.fillRect(mx - 6, my - 4, 12, 8)
                    ctx.fillStyle = "#4a566a"
                    ctx.fillRect(mx - 3, my - 5, 3, 3)
                    ctx.fillStyle = "#262e3e"
                    for (const d of [[-1, -8], [-1, 6], [-8, -1], [6, -1]]) {
                        ctx.fillRect(mx + d[0], my + d[1], 2, 2)
                    }
                    if (((t >> 3) & 1) && m.loose) {
                        ctx.fillStyle = "#d04050"
                        ctx.fillRect(mx - 1, my - 1, 2, 2)
                    }
                }
                for (const c of g.charges) {
                    const cx = Math.round(c.x - cam)
                    const cy = Math.round(c.y)
                    ctx.fillStyle = "#3a4458"
                    ctx.fillRect(cx - 3, cy - 4, 6, 8)
                    ctx.fillStyle = "#e0b030"
                    ctx.fillRect(cx - 3, cy - 1, 6, 1)
                    ctx.fillStyle = "#6a7488"
                    ctx.fillRect(cx - 1, cy - 6, 2, 2)
                }
                for (const b of g.blasts) {
                    const rr = Math.round(b.r * (b.age + 1) / 10)
                    ctx.fillStyle = b.age < 5 ? "rgba(255,230,160,0.8)" : "rgba(255,150,60,0.5)"
                    ctx.beginPath()
                    ctx.arc(Math.round(b.x - cam), Math.round(b.y), rr, 0, Math.PI * 2)
                    ctx.fill()
                }
            }

            // What gives a cave away from half a screen off: a gold glint that
            // pulses, and every few seconds a small pearl bubble that rises out
            // of the hole.
            function paintCaveGlint(ctx, hx, y, t) {
                const pulse = 0.5 + 0.5 * Math.sin(t / 7)
                ctx.fillStyle = "rgba(255,216,74," + (0.12 + 0.18 * pulse) + ")"
                ctx.fillRect(hx - 7, y - 3, 14, 7)
                ctx.fillStyle = "rgba(255,216,74," + (0.4 + 0.6 * pulse) + ")"
                ctx.fillRect(hx - 3 + ((t >> 4) % 3), y - 1, 4, 4)
                ctx.fillStyle = "rgba(255,248,200," + (0.3 + 0.7 * pulse) + ")"
                ctx.fillRect(hx - 5, y + 1, 2, 2)
                ctx.fillRect(hx + 4, y - 2, 2, 2)
                // The bubble: one in ninety ticks, rising about forty pixels.
                const phase = t % 90
                if (phase < 54) {
                    const by = y - 4 - Math.round(phase * 0.75)
                    const bx = hx + Math.round(Math.sin(phase / 6) * 2)
                    ctx.fillStyle = "rgba(255,255,255,0.85)"
                    ctx.fillRect(bx - 1, by - 1, 3, 3)
                    ctx.fillStyle = "#c9f0ff"
                    ctx.fillRect(bx, by, 1, 1)
                }
            }

            // The treasure room: one dark screen, the way out is the light on the left.
            // A wreck lying on the floor, tilted, half in the kelp, a broken hull
            // with a dark hole and a faint glint.
            function paintWreckMouth(ctx, hx, t) {
                const top = Levels.floorTop
                ctx.fillStyle = "#2a1c10"
                for (let s = 0; s < 22; s++) {
                    ctx.fillRect(hx - 30 + Math.round(s * 0.5), top - s, 60 - Math.round(s * 1.4), 1)
                }
                ctx.fillStyle = "#3a2714"
                for (let s = 3; s < 22; s += 5) {
                    ctx.fillRect(hx - 28 + Math.round(s * 0.5), top - s, 56 - Math.round(s * 1.4), 1)
                }
                ctx.fillStyle = "#4a3418"
                ctx.fillRect(hx + 14, top - 36, 3, 18)
                ctx.fillRect(hx + 14, top - 36, 10, 2)
                ctx.fillStyle = "#02080d"
                ctx.fillRect(hx - 8, top - 12, 14, 12)
                ctx.fillStyle = "#2a1c10"
                ctx.fillRect(hx - 8, top - 13, 3, 3)
                ctx.fillRect(hx + 3, top - 13, 3, 2)
                paintCaveGlint(ctx, hx, top - 5, t)
                // Kelp hiding the front of it.
                for (const k of [-24, -14, 10, 20]) {
                    for (let s = 0; s < 6; s++) {
                        ctx.fillStyle = s % 2 ? "#3f9a5c" : "#2f7a4a"
                        ctx.fillRect(hx + k + Math.round(Math.sin(t / 40 + k + s / 2) * s / 2), top - s * 3, 3, 3)
                    }
                }
            }

            // Small things lying on the floor, placed from the world x so they stand still.
            function paintFloorDecor(ctx, th, cam) {
                const top = Levels.floorTop
                const kind = th.floorDecor
                if (kind === "sand") {
                    // Ripples in the sand, a few shells and pebbles.
                    ctx.fillStyle = th.floorSpeckles[1]
                    for (let x = -8; x < canvas.worldW + 8; x += 4) {
                        const wx = Math.floor((x + cam) / 4)
                        if (wx % 5 === 0) {
                            ctx.fillRect(x, top + 5 + (wx * 3) % 4, 9, 1)
                            ctx.fillRect(x + 3, top + 6 + (wx * 3) % 4, 5, 1)
                        }
                    }
                    for (let x = -8; x < canvas.worldW + 8; x += 4) {
                        const wx = Math.floor((x + cam) / 4)
                        const y = top + 9 + (wx * 5) % 6
                        if (wx % 11 === 3) {
                            // A scallop shell.
                            ctx.fillStyle = "#f6c9c0"
                            ctx.fillRect(x, y, 5, 2)
                            ctx.fillRect(x + 1, y - 1, 3, 1)
                            ctx.fillStyle = "#d98f86"
                            ctx.fillRect(x + 2, y - 1, 1, 3)
                        } else if (wx % 7 === 5) {
                            ctx.fillStyle = "#a89868"
                            ctx.fillRect(x, y, 3, 2)
                            ctx.fillStyle = "#fff3cc"
                            ctx.fillRect(x, y, 2, 1)
                        }
                    }
                } else if (kind === "moss") {
                    ctx.fillStyle = th.floorSpeckles[0]
                    for (let x = -8; x < canvas.worldW + 8; x += 3) {
                        const wx = Math.floor((x + cam) / 3)
                        if (wx % 4 === 1) {
                            ctx.fillRect(x, top - 1, 1, 2)
                            ctx.fillRect(x + 2, top - 2, 1, 3)
                            ctx.fillRect(x + 4, top - 1, 1, 2)
                        }
                    }
                } else if (kind === "silt") {
                    // Purple glints in the mud.
                    ctx.fillStyle = th.floorSpeckles[0]
                    for (let x = -8; x < canvas.worldW + 8; x += 5) {
                        const wx = Math.floor((x + cam) / 5)
                        if (wx % 9 === 2) {
                            ctx.fillRect(x, top + 4 + (wx * 7) % 10, 2, 2)
                        }
                    }
                } else if (kind === "steel") {
                    // Wreck debris: plates, a pipe, a bit of rust.
                    for (let x = -16; x < canvas.worldW + 16; x += 4) {
                        const wx = Math.floor((x + cam) / 4)
                        const y = top + 3 + (wx * 5) % 9
                        if (wx % 13 === 2) {
                            ctx.fillStyle = "#8e989f"
                            ctx.fillRect(x, y, 10, 3)
                            ctx.fillStyle = "#b6c0c6"
                            ctx.fillRect(x, y, 10, 1)
                        } else if (wx % 17 === 6) {
                            ctx.fillStyle = "#6c757b"
                            ctx.fillRect(x, y, 14, 2)
                            ctx.fillStyle = "#c9a24a"
                            ctx.fillRect(x + 3, y, 2, 2)
                        } else if (wx % 19 === 9) {
                            ctx.fillStyle = "#c9a24a"
                            ctx.fillRect(x, y, 3, 2)
                        }
                    }
                }
            }

            // The room behind a rock: bare dark stone, in the colour of the level's rocks.
            function paintCaveWalls(ctx, t, th) {
                ctx.fillStyle = "#04080c"
                ctx.fillRect(0, 0, Levels.width, Levels.height)
                ctx.fillStyle = th.rock
                ctx.fillRect(0, 0, Levels.width, 8)
                ctx.fillRect(0, Levels.floorTop, Levels.width, Levels.height - Levels.floorTop)
                ctx.fillRect(Levels.width - 6, 0, 6, Levels.height)
                ctx.fillRect(0, 0, 4, Levels.floorTop - 40)
            }

            // The hold of a sunken ship, steampunk style (see GameScenery.js).
            function paintWreckWalls(ctx, t) {
                Scenery.steamWreck(ctx, t, Levels.floorTop)
            }

            function paintCave(ctx, g, t) {
                const c = g.cave
                if (g.level.cave.style === "wreck") {
                    canvas.paintWreckWalls(ctx, t)
                } else {
                    canvas.paintCaveWalls(ctx, t, g.level.theme)
                }
                // The way out.
                ctx.fillStyle = "rgba(111,211,255," + (0.35 + 0.15 * Math.sin(t / 7)) + ")"
                ctx.fillRect(0, Levels.floorTop - 40, 6, 40)
                for (const p of c.items) {
                    if (p.got) {
                        continue
                    }
                    canvas.pearlGlow(ctx, p.x, p.y, 0.14 + 0.12 * Math.sin(t / 6 + p.x))
                    canvas.rects(ctx, Sprites.pearl, p.x - 2.5, p.y - 2.5, 0)
                }
                // The chest.
                const ch = c.chest
                ctx.fillStyle = "#6b4420"
                ctx.fillRect(Math.round(ch.x), Math.round(ch.y) + (ch.open ? 6 : 0), 18, ch.open ? 8 : 14)
                ctx.fillStyle = "#ffd84a"
                ctx.fillRect(Math.round(ch.x), Math.round(ch.y) + (ch.open ? 6 : 5), 18, 2)
                if (!ch.open) {
                    ctx.fillRect(Math.round(ch.x) + 8, Math.round(ch.y) + 5, 2, 4)
                }
                if (g.status === "over") {
                    canvas.paintDeath(ctx, g, 0, t)
                } else if (!(g.hurt > 0 && ((t >> 2) & 1))) {
                    canvas.rects(ctx, Sprites.fish[(t >> 3) & 3], g.fish.x, g.fish.y, 0)
                }
                ctx.font = "bold 8px monospace"
                ctx.textAlign = "center"
                for (const q of g.popups) {
                    const py = Math.round(q.y - 8 - Logic.popupRise * q.age / q.life)
                    ctx.globalAlpha = 1 - q.age / q.life
                    ctx.fillStyle = "#04121e"
                    ctx.fillText(q.text, Math.round(q.x) + 1, py + 1)
                    ctx.fillStyle = "#ffd84a"
                    ctx.fillText(q.text, Math.round(q.x), py)
                }
                ctx.globalAlpha = 1
                ctx.textAlign = "left"
            }

            onPaint: {
                const ctx = getContext("2d")
                ctx.setTransform(root.detail, 0, 0, root.detail, 0, 0)
                ctx.imageSmoothingEnabled = false
                if (root.inEnding) {
                    Scenery.setWidth(Levels.width)
                    root.paintedCamI = 0
                    root.paintedShift = 0
                    root.paintCount += 1
                    Ending.paint(ctx, root.ending)
                    return
                }
                const t = root.ticks
                const g = root.game
                const playing = root.inWorld
                // The world is drawn from whole logical pixels and the canvas
                // slides by the rest. Screen-space scenes (title, cave) do not slide.
                const camF = playing ? g.cam : t * 0.4
                const sliding = playing && !(g.cave && g.cave.active)
                const cam = sliding ? Math.floor(camF) : camF
                const shift = sliding ? Math.round((camF - cam) * root.pixelScale) : 0
                Scenery.setWidth(sliding ? canvas.worldW : Levels.width)
                root.paintedCamI = sliding ? cam : 0
                root.paintedShift = shift
                root.paintCount += 1
                if (root.recordPaints) {
                    root.paintLog.push({ cam: camF, camI: root.paintedCamI, shift: shift, x: root.worldScreenX })
                }
                const th = playing && g.level ? g.level.theme : Levels.defaultTheme
                const bands = th.bands
                for (let i = 0; i < bands.length; i++) {
                    ctx.fillStyle = bands[i]
                    ctx.fillRect(0, i * 30, canvas.worldW, 30)
                }
                Scenery.ditherBands(ctx, bands, 30, canvas.worldW)
                // Light rays from the surface.
                ctx.fillStyle = th.ray
                for (let i = 0; i < 5; i++) {
                    const rx = ((i * 90 - cam * 0.2) % 450 + 450) % 450 - 60
                    ctx.beginPath()
                    ctx.moveTo(rx, 0)
                    ctx.lineTo(rx + 24, 0)
                    ctx.lineTo(rx + 64, Levels.floorTop)
                    ctx.lineTo(rx + 28, Levels.floorTop)
                    ctx.closePath()
                    ctx.fill()
                }
                // Surface shimmer.
                ctx.fillStyle = th.shimmer
                for (let x = 0; x < canvas.worldW; x += 4) {
                    ctx.fillRect(x, 3 + Math.round(Math.sin((x + cam * 0.5 + t) / 12) * 1.5), 2, 1)
                }
                // Far rocks, or the jagged cliffs and the old wreck of the deep.
                ctx.fillStyle = th.farRock
                if (th.scenery === "rocky") {
                    Scenery.deepWreck(ctx, cam, Levels.floorTop)
                    Scenery.deepRocks(ctx, cam, Levels.floorTop)
                } else if (th.scenery === "reef") {
                    Scenery.reefFar(ctx, cam, Levels.floorTop)
                } else if (th.scenery === "naval") {
                    Scenery.navalFar(ctx, cam, t, Levels.floorTop)
                }
                for (let i = 0; i < (th.scenery === "rocky" || th.scenery === "reef" || th.scenery === "naval" ? 0 : 6); i++) {
                    const rx = ((i * 130 - cam * 0.35) % 780 + 780) % 780 - 100
                    const rh = 30 + (i * 37) % 28
                    Scenery.ridge(ctx, rx + 40, Levels.floorTop, rh, th.farRock)
                }
                // Plankton.
                ctx.fillStyle = th.plankton
                for (const a of root.ambient) {
                    const px = ((a.x - cam * (0.3 + a.r * 0.3)) % 320 + 320) % 320
                    ctx.fillRect(Math.round(px), Math.round((a.y + Math.sin((t + a.x) / 40) * 3 + 180) % 164), 1, 1)
                }
                // Kelp.
                if (th.scenery === "kelp") {
                    Scenery.kelpBack(ctx, cam, t, Levels.floorTop, th)
                }
                if (th.scenery === "naval") {
                    Scenery.navalNet(ctx, cam, t, Levels.floorTop)
                }
                for (let i = 0; i < (th.scenery === "steel" ? th.kelpCount : 0); i++) {
                    const kx = ((i * 71 - cam * 0.8) % 852 + 852) % 852 - 40
                    const kh = 5 + (i * 3) % (th.kelpCount > 12 ? 9 : 6)
                    for (let s = 0; s < kh; s++) {
                        const sway = Math.sin(t / 40 + i + s / 2) * (s / 2)
                        ctx.fillStyle = s % 2 ? th.kelp[0] : th.kelp[1]
                        ctx.fillRect(Math.round(kx + sway), Levels.floorTop - s * 3, 3, 3)
                    }
                }
                // Floor, with speckles.
                ctx.fillStyle = th.floor
                ctx.fillRect(0, Levels.floorTop, canvas.worldW, Levels.height - Levels.floorTop)
                Scenery.floorDetail(ctx, cam, Levels.floorTop, th.floorSpeckles, th.rock)
                canvas.paintFloorDecor(ctx, th, cam)
                if (th.scenery === "reef") {
                    Scenery.reefFront(ctx, cam, t, Levels.floorTop)
                } else if (th.scenery === "rocky") {
                    Scenery.deepFloor(ctx, cam, Levels.floorTop)
                } else if (th.scenery === "naval") {
                    Scenery.navalFloor(ctx, cam, Levels.floorTop)
                }

                if (!playing) {
                    ctx.fillStyle = th.rock
                    canvas.rects(ctx, Sprites.fish[Math.floor(t / 6) % 4], 150, root.titleFishY + Math.round(Math.sin(t / 15) * 3), 0)
                    return
                }

                const level = g.level
                if (g.cave && g.cave.active) {
                    canvas.paintCave(ctx, g, t)
                    return
                }
                if (th.scenery === "reef") {
                    Scenery.npcFish(ctx, cam, t)
                }
                // Rocks of this level, and the gate at the end.
                ctx.fillStyle = th.rock
                for (const r of level.rocks) {
                    const rx = r[0] - cam
                    if (rx > -r[1] && rx < canvas.worldW) {
                        for (let s = 0; s < r[2]; s += 2) {
                            const inset = Math.round(s * r[1] / (r[2] * 2.6))
                            ctx.fillRect(Math.round(rx + inset), Levels.floorTop - s - 2, r[1] - inset * 2, 2)
                        }
                    }
                }
                if (g.trawler) {
                    canvas.paintTrawler(ctx, g, cam, t)
                }
                if (g.job) {
                    const style = Logic.progressStyleOf(g)
                    if (style === "lantern") {
                        Scenery.lanternProgress(ctx, t, Logic.progressPos(g, style))
                    } else if (style === "minisub") {
                        Scenery.minisubProgress(ctx, t, Logic.progressPos(g, style))
                    } else {
                        const boat = Logic.boatPos(g)
                        canvas.rects(ctx, Sprites.boat, boat.x, 1 + boat.y, 0)
                    }
                    if (g.job.ring) {
                        canvas.rects(ctx, Sprites.ring[(t >> 3) & 1], Math.round(g.job.ring.x - cam), g.job.ring.y, 0)
                    }
                }
                if (!(g.cave && g.cave.done)) {
                    const hx = Math.round(level.cave.x - cam)
                    if (hx > -40 && hx < Levels.width + 40) {
                        if (level.cave.style === "wreck") {
                            canvas.paintWreckMouth(ctx, hx, t)
                        } else {
                            // The cave mouth: a dark hole in the floor, a faint glint inside.
                            ctx.fillStyle = "#02080d"
                            ctx.fillRect(hx - 12, Levels.floorTop - 2, 24, 8)
                            canvas.paintCaveGlint(ctx, hx, Levels.floorTop + 1, t)
                        }
                    }
                }
                const gx = level.length - 30 - cam
                if (gx > -10 && gx < canvas.worldW) {
                    ctx.fillStyle = "rgba(255,216,74," + (0.55 + 0.25 * Math.sin(t / 8)) + ")"
                    ctx.fillRect(Math.round(gx), 0, 3, Levels.floorTop)
                    ctx.fillRect(Math.round(gx + 20), 0, 3, Levels.floorTop)
                    ctx.fillRect(Math.round(gx), 0, 23, 3)
                }
                for (const p of g.items) {
                    if (p.got) {
                        continue
                    }
                    const sx = p.x - cam
                    if (sx < -10 || sx > Levels.width + 10) {
                        continue
                    }
                    canvas.pearlGlow(ctx, sx, p.y, 0.14 + 0.12 * Math.sin(t / 6 + p.x))
                    canvas.rects(ctx, Sprites.pearl, sx - 2.5, p.y - 2.5, 0)
                }
                for (const p of g.powerups) {
                    if (!p.got) {
                        canvas.rects(ctx, Sprites.powerups[p.type], p.x - cam - 5, p.y - 5 + Math.round(Math.sin(t / 10 + p.x) * 2), 0)
                    }
                }
                for (const h of g.harpoonItems) {
                    if (!h.got) {
                        canvas.rects(ctx, Sprites.harpoonItem, h.x - cam - 5, h.y - 5 + Math.round(Math.sin(t / 10 + h.x) * 2), 0)
                    }
                }
                for (const e of g.enemies) {
                    const sx = e.x - cam
                    if (sx < -30 || sx > Levels.width + 30) {
                        continue
                    }
                    if (e.type === "jelly") {
                        canvas.rects(ctx, Sprites.jelly[(t >> 4) & 1], sx, e.y, 0)
                    } else if (e.type === "crab") {
                        canvas.rects(ctx, Sprites.crab[(t >> 3) & 1], sx, e.y, 0)
                    } else if (e.type === "eel") {
                        if (e.state === "hidden") {
                            ctx.fillStyle = "#ffffff"
                            ctx.fillRect(Math.round(sx), Math.round(e.y), 2, 1)
                        } else {
                            canvas.rects(ctx, Sprites.eel[(t >> 2) & 1], sx, e.y, 0)
                        }
                    } else if (e.type === "puffer") {
                        if (e.swollen) {
                            canvas.rects(ctx, Sprites.pufferBig, sx - 3, e.y - 3, 0)
                        } else {
                            canvas.rects(ctx, Sprites.pufferSmall, sx, e.y, 0)
                        }
                    } else if (e.type === "shark") {
                        canvas.rects(ctx, Sprites.shark[(t >> 3) & 1], sx, e.y, 0)
                    } else if (e.type === "angler") {
                        canvas.rects(ctx, Sprites.angler[(t >> 4) & 1], sx, e.y, 0)
                    } else if (e.type === "squid") {
                        canvas.rects(ctx, Sprites.squid[(t >> 3) & 1], sx, e.y, 0)
                    } else if (e.type === "nautilus") {
                        if (e.state === "shell") {
                            canvas.rects(ctx, Sprites.nautilusShell, sx, e.y, 0)
                        } else {
                            canvas.rects(ctx, Sprites.nautilus[(t >> 3) & 1], sx, e.y, 0)
                        }
                    }
                }
                canvas.paintHazards(ctx, g, cam, t)
                canvas.paintBoss(ctx, g, cam, t)
                ctx.fillStyle = "#2a1a3a"
                for (const k of g.inks) {
                    if (k.kind === "torpedo") {
                        const tx = Math.round(k.x - cam)
                        const ty = Math.round(k.y)
                        ctx.fillStyle = "#66758a"
                        ctx.fillRect(tx - 5, ty - 2, 10, 4)
                        ctx.fillStyle = "#e0b030"
                        ctx.fillRect(tx - 6, ty - 1, 2, 2)
                        ctx.fillStyle = "#bfe9f7"
                        ctx.fillRect(tx + (k.vx > 0 ? -8 : 6), ty, 2, 1)
                        ctx.fillStyle = "#2a1a3a"
                        continue
                    }
                    ctx.fillRect(Math.round(k.x - cam) - 2, Math.round(k.y) - 2, 5, 5)
                    ctx.fillStyle = "#8e45b0"
                    ctx.fillRect(Math.round(k.x - cam) - 1, Math.round(k.y) - 1, 2, 2)
                    ctx.fillStyle = "#2a1a3a"
                }
                ctx.fillStyle = "#bfe9f7"
                for (const s of g.shots) {
                    if (s.harpoon) {
                        for (let i = 1; i <= 3; ++i) {
                            ctx.fillStyle = "#04121e"
                            ctx.fillRect(Math.round(s.x - cam) - 8 - i * 4, Math.round(s.y) - 0.5, 3, 2)
                            ctx.fillStyle = i === 1 ? "#ffffff" : "#8fdcf2"
                            ctx.fillRect(Math.round(s.x - cam) - 7.5 - i * 4, Math.round(s.y), 2, 1)
                        }
                        canvas.outlined(ctx, Sprites.harpoonShot, s.x - cam - 6, s.y - 1.5)
                        continue
                    }
                    canvas.bubbleShot(ctx, s.x - cam, s.y)
                    ctx.fillStyle = "#bfe9f7"
                }
                // The fish, blinking while hurt.
                if (g.status === "over") {
                    canvas.paintDeath(ctx, g, cam, t)
                } else if (!(g.hurt > 0 && ((t >> 2) & 1))) {
                    canvas.rects(ctx, Sprites.fish[(t >> 3) & 3], g.fish.x - cam, g.fish.y, 0)
                }
                if (g.timers.shield > 0) {
                    ctx.strokeStyle = "rgba(111,211,255," + (g.timers.shield < 60 && (t >> 2) & 1 ? 0.2 : 0.8) + ")"
                    ctx.strokeRect(Math.round(g.fish.x - cam) - 1.5, Math.round(g.fish.y) - 1.5, 33, 19)
                }
                // What a pickup did, drifting up and fading out.
                ctx.font = "bold 8px monospace"
                ctx.textAlign = "center"
                for (const q of g.popups) {
                    const px = Math.round(q.x - cam)
                    const py = Math.round(q.y - 8 - Logic.popupRise * q.age / q.life)
                    ctx.globalAlpha = 1 - q.age / q.life
                    ctx.fillStyle = "#04121e"
                    for (const d of [[-1, 0], [1, 0], [0, -1], [0, 1]]) {
                        ctx.fillText(q.text, px + d[0], py + d[1])
                    }
                    ctx.fillStyle = "#ffd84a"
                    ctx.fillText(q.text, px, py)
                }
                ctx.globalAlpha = 1
                ctx.textAlign = "left"
                if (th.scenery === "kelp") {
                    Scenery.kelpFront(ctx, cam, t, Levels.floorTop, level.cave && !(g.cave && g.cave.done) ? level.cave.x : -1000)
                }
                // Bubbles from the fish.
                if (t % 14 === 0 && g.status === "playing") {
                    root.ambient[t % root.ambient.length].y = g.fish.y + 4
                }
            }
        }
    }

    // The harpoon count and the bars stay put on the screen whatever the
    // world does, so they have their own canvas that never slides.
    Canvas {
        id: overlay
        width: Levels.width * root.detail
        height: Levels.height * root.detail
        scale: root.pixelScale / root.detail
        transformOrigin: Item.TopLeft
        x: viewport.x
        y: viewport.y
        renderTarget: Canvas.Image
        smooth: false
        antialiasing: false

        // Harpoon count at the bottom right, the boss's health on top.
        function paintHud(ctx, g) {
            ctx.font = "bold 8px monospace"
            ctx.textAlign = "right"
            ctx.fillStyle = "#04121e"
            ctx.fillText("x" + g.harpoons, Levels.width - 3, Levels.height - 3)
            ctx.fillStyle = "#eef4f7"
            ctx.fillText("x" + g.harpoons, Levels.width - 4, Levels.height - 4)
            canvas.rects(ctx, Sprites.harpoonItem, Levels.width - 30, Levels.height - 15, 0)
            ctx.textAlign = "left"
            const c = g.cave
            if (c && c.active) {
                // The air in the treasure room runs out: a bar that shrinks and blinks when low.
                const w = 160
                const x = Math.round((Levels.width - w) / 2)
                const frac = Math.max(0, c.ticks) / c.total
                ctx.fillStyle = "#04121e"
                ctx.fillRect(x - 2, 4, w + 4, 8)
                ctx.fillStyle = "#3a2a10"
                ctx.fillRect(x, 6, w, 4)
                ctx.fillStyle = frac < 0.3 && ((root.ticks >> 2) & 1) ? "#ffffff" : (frac < 0.3 ? "#d04050" : "#ffd84a")
                ctx.fillRect(x, 6, Math.round(w * frac), 4)
            }
            const b = g.boss
            if (b) {
                const w = 160
                const x = Math.round((Levels.width - w) / 2)
                ctx.fillStyle = "#04121e"
                ctx.fillRect(x - 2, 12, w + 4, 8)
                ctx.fillStyle = "#52206e"
                ctx.fillRect(x, 14, w, 4)
                ctx.fillStyle = b.flash > 0 ? "#ffffff" : "#d04050"
                ctx.fillRect(x, 14, Math.round(w * Math.max(0, b.hp) / b.maxHp), 4)
                if (b.intro > 0) {
                    ctx.textAlign = "center"
                    ctx.fillStyle = "#04121e"
                    ctx.fillText(b.name, Levels.width / 2 + 1, 33)
                    ctx.fillStyle = "#eef4f7"
                    ctx.fillText(b.name, Levels.width / 2, 32)
                    ctx.textAlign = "left"
                }
            }
        }

        onPaint: {
            const ctx = getContext("2d")
            ctx.setTransform(root.detail, 0, 0, root.detail, 0, 0)
            ctx.clearRect(0, 0, Levels.width, Levels.height)
            if (root.inWorld) {
                overlay.paintHud(ctx, root.game)
            }
        }
    }

    // Text on top of the picture.
    Text {
        id: hud
        visible: root.game !== null && (root.mode === "playing" || root.mode === "paused")
        x: Theme.tightSpacing
        y: Theme.tightSpacing
        color: "#eef4f7"
        font.pointSize: Theme.fontLarge
        font.bold: true
        font.family: "monospace"
        textFormat: Text.StyledText
        // Pearls in pale pearl, air as a row of bar cells, score in gold.
        text: qsTr("Pearls <font color='#f4e9ff'>%1</font>    Air <font color='#5cd6e8'>%2</font><font color='#1c4a63'>%3</font>    Score <font color='#ffd84a'>%4</font>")
              .arg(root.hudPearls)
              .arg("\u25a0".repeat(Math.max(0, root.hudAir)))
              .arg("\u25a1".repeat(Math.max(0, 9 - root.hudAir)))
              .arg(root.hudScore)
        style: Text.Outline
        styleColor: "#04121e"
    }

    Row {
        visible: hud.visible
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        anchors.margins: Theme.tightSpacing
        spacing: Theme.rowSpacing
        Repeater {
            model: root.hudTimers
            delegate: Text {
                textFormat: Text.PlainText
                required property var modelData
                color: "#ffd84a"
                font.pointSize: Theme.fontSmall
                font.bold: true
                style: Text.Outline
                styleColor: "#04121e"
                readonly property bool endless: root.game !== null && ({ shield: root.game.cheats.shield, fin: root.game.cheats.speed, magnet: root.game.cheats.magnet })[modelData.type] === true
                text: ({ shield: qsTr("Shield"), fin: qsTr("Fin"), magnet: qsTr("Magnet"), rapid: qsTr("Rapid") })[modelData.type]
                      + (endless ? "" : " " + Math.ceil(modelData.ticks / 30))
            }
        }
    }

    Rectangle {
        id: muteButton
        objectName: "muteButton"
        visible: hud.visible
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: Theme.tightSpacing
        width: muteLabel.implicitWidth + Theme.rowSpacing * 2
        height: muteLabel.implicitHeight + Theme.tightSpacing * 2
        color: "#99051827"
        border.color: "#7f97ab"
        Text {
            textFormat: Text.PlainText
            id: muteLabel
            anchors.centerIn: parent
            color: "#eef4f7"
            font.pointSize: Theme.fontSmall
            text: store.muted ? qsTr("Sound off (M)") : qsTr("Sound on (M)")
        }
        MouseArea {
            anchors.fill: parent
            onClicked: store.muted = !store.muted
        }
    }

    // Title, scores, pause and end screens share one dim panel.
    Rectangle {
        anchors.fill: parent
        visible: root.mode !== "playing" && root.mode !== "ending"
        color: root.mode === "title" ? "transparent" : "#aa04121e"

        Column {
            id: titleColumn
            anchors.centerIn: parent
            spacing: Theme.rowSpacing
            width: Math.min(parent.width - Theme.sectionSpacing * 2, root.mode === "help" ? 720 : 420)
            // A small window shrinks the help pages to fit instead of clipping them.
            scale: root.mode === "help" ? Math.min(1, (parent.height - Theme.rowSpacing) / Math.max(1, implicitHeight)) : 1

            Text {
                textFormat: Text.PlainText
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                color: "#eef4f7"
                font.pointSize: Theme.fontHuge
                font.bold: true
                style: Text.Outline
                styleColor: "#04121e"
                wrapMode: Text.WordWrap
                text: ({
                    title: qsTr("Pixel Seabass"),
                    scores: qsTr("High scores"),
                    settings: qsTr("Settings"),
                    paused: root.jobFailed ? qsTr("Stopped") : qsTr("Paused"),
                    cheats: qsTr("Cheats"),
                    help: qsTr("How to play"),
                    levelend: qsTr("Level complete"),
                    over: qsTr("Game over"),
                    entry: qsTr("New high score"),
                    won: qsTr("You won")
                })[root.mode] || ""
            }
            Text {
                textFormat: Text.PlainText
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                color: "#c3d3de"
                font.pointSize: Theme.fontNormal
                wrapMode: Text.WordWrap
                visible: text !== ""
                text: {
                    if (root.mode === "levelend") {
                        return qsTr("Next: %1. Press Enter.").arg(root.levelTitle(store.level))
                    }
                    if (root.mode === "over" || root.mode === "entry" || root.mode === "won") {
                        return root.endMessage
                    }
                    if (root.mode === "paused" && root.jobFailed) {
                        return qsTr("%1. Escape goes back to Seabass").arg(root.jobMessage)
                    }
                    if (root.mode === "paused") {
                        return qsTr("Press P to go on, Escape for the title, ? for help")
                    }
                    if (root.mode === "cheats") {
                        return qsTr("Enter ticks an option, Escape goes on. Cheated games make no high score")
                    }
                    if (root.mode === "settings") {
                        return qsTr("Difficulty. Enter picks, Escape goes back")
                    }
                    if (root.mode === "title") {
                        return qsTr("Arrows or WASD swim, Space blows bubbles, C throws a harpoon, P pauses, M mutes, ? helps")
                    }
                    return ""
                }
            }

            Repeater {
                model: root.mode === "title" ? root.menuItems : []
                delegate: Rectangle {
                    required property var modelData
                    required property int index
                    width: parent.width
                    height: Theme.fontLarge * 2.4
                    color: root.selected === index ? "#cc3c5367" : "#8804121e"
                    border.color: root.selected === index ? "#ffcf4a" : "#5d7790"
                    Text {
                        textFormat: Text.PlainText
                        anchors.centerIn: parent
                        color: "#eef4f7"
                        font.pointSize: Theme.fontLarge
                        text: modelData.label
                    }
                    MouseArea {
                        anchors.fill: parent
                        onClicked: root.chooseMenu(modelData.id)
                    }
                }
            }

            Repeater {
                model: root.mode === "cheats" ? root.cheatItems : []
                delegate: Rectangle {
                    required property var modelData
                    required property int index
                    objectName: "cheat_" + modelData.id
                    width: parent.width
                    height: Theme.fontLarge * 2.4
                    color: root.selected === index ? "#cc3c5367" : "#8804121e"
                    border.color: root.selected === index ? "#ffcf4a" : "#5d7790"
                    // The square is filled while the option is on.
                    Rectangle {
                        anchors.verticalCenter: parent.verticalCenter
                        x: Theme.rowSpacing
                        width: Theme.fontNormal
                        height: width
                        color: root.cheatOptions[modelData.id] ? "#ffcf4a" : "transparent"
                        border.color: "#ffcf4a"
                    }
                    Text {
                        textFormat: Text.PlainText
                        anchors.centerIn: parent
                        color: "#eef4f7"
                        font.pointSize: Theme.fontLarge
                        text: modelData.label
                    }
                    MouseArea {
                        anchors.fill: parent
                        onClicked: {
                            root.selected = index
                            root.toggleCheat(index)
                        }
                    }
                }
            }

            Repeater {
                model: root.mode === "settings" ? root.difficultyItems : []
                delegate: Rectangle {
                    required property var modelData
                    required property int index
                    objectName: "difficulty_" + modelData.id
                    width: parent.width
                    height: Theme.fontLarge * 2.4
                    color: root.selected === index ? "#cc3c5367" : "#8804121e"
                    border.color: root.selected === index ? "#ffcf4a" : "#5d7790"
                    // The square marks the mode in use.
                    Rectangle {
                        visible: store.difficulty === modelData.id
                        anchors.verticalCenter: parent.verticalCenter
                        x: Theme.rowSpacing
                        width: Theme.fontNormal
                        height: width
                        color: "#ffcf4a"
                    }
                    Text {
                        textFormat: Text.PlainText
                        anchors.centerIn: parent
                        color: "#eef4f7"
                        font.pointSize: Theme.fontLarge
                        text: modelData.label
                    }
                    MouseArea {
                        anchors.fill: parent
                        onClicked: {
                            root.selected = index
                            root.chooseDifficulty(modelData.id)
                        }
                    }
                }
            }

            // The help screen: page 0 shows the controls, page 1 the story.
            Item {
                id: helpControls
                objectName: "helpControls"
                visible: root.mode === "help" && root.helpPage === 0
                width: parent.width
                height: visible ? helpColumns.implicitHeight : 0

                Row {
                    id: helpColumns
                    width: parent.width
                    spacing: Theme.sectionSpacing
                    Repeater {
                        model: root.mode === "help" ? [
                            { head: qsTr("Keyboard"), note: "", rows: [
                                { keys: ["←↑→↓", "WASD"], what: qsTr("Swim") },
                                { keys: ["Space", "Z", "X"], what: qsTr("Bubbles") },
                                { keys: ["C", "V"], what: qsTr("Harpoon") },
                                { keys: ["P", "Esc"], what: qsTr("Pause") },
                                { keys: ["M"], what: qsTr("Sound") },
                                { keys: ["F"], what: qsTr("Fullscreen") },
                                { keys: ["?"], what: qsTr("Help") }
                            ] },
                            { head: qsTr("Joystick"),
                              note: qsTr("Gamepad: A bubbles, B or X harpoon.\nOne button: hold fire for a harpoon, fire and down pauses, fire and up shows help."),
                              rows: [
                                { keys: ["Stick"], what: qsTr("Swim") },
                                { keys: ["Left fire"], what: qsTr("Bubbles") },
                                { keys: ["Right fire"], what: qsTr("Harpoon") },
                                { keys: ["Start"], what: qsTr("Pause") },
                                { keys: ["Back"], what: qsTr("Help") }
                            ] }
                        ] : []
                        delegate: Column {
                            id: helpColumn
                            required property var modelData
                            width: (helpColumns.width - helpColumns.spacing) / 2
                            spacing: Theme.tightSpacing
                            // Keycaps right-aligned in a fixed column, the action beside them.
                            readonly property real capsWidth: width * 0.5
                            Text {
                                textFormat: Text.PlainText
                                width: parent.width
                                color: "#ffcf4a"
                                font.pointSize: Theme.fontLarge
                                font.bold: true
                                text: helpColumn.modelData.head
                            }
                            Repeater {
                                model: helpColumn.modelData.rows
                                delegate: Row {
                                    id: helpRow
                                    required property var modelData
                                    spacing: Theme.rowSpacing
                                    Item {
                                        width: helpColumn.capsWidth
                                        height: caps.height
                                        Row {
                                            id: caps
                                            anchors.right: parent.right
                                            spacing: 4
                                            Repeater {
                                                model: helpRow.modelData.keys
                                                delegate: Rectangle {
                                                    required property string modelData
                                                    width: Math.max(height, capLabel.implicitWidth + Theme.rowSpacing)
                                                    height: Theme.fontLarge * 1.8
                                                    radius: 3
                                                    color: "#24394a"
                                                    border.width: 2
                                                    border.color: "#eef4f7"
                                                    Text {
                                                        textFormat: Text.PlainText
                                                        id: capLabel
                                                        anchors.centerIn: parent
                                                        color: "#eef4f7"
                                                        font.pointSize: Theme.fontLarge
                                                        font.bold: true
                                                        text: parent.modelData
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    Text {
                                        textFormat: Text.PlainText
                                        anchors.verticalCenter: parent.verticalCenter
                                        width: helpColumn.width - helpColumn.capsWidth - Theme.rowSpacing
                                        color: "#ffffff"
                                        font.pointSize: Theme.fontLarge
                                        font.bold: true
                                        style: Text.Outline
                                        styleColor: "#04121e"
                                        elide: Text.ElideRight
                                        text: helpRow.modelData.what
                                    }
                                }
                            }
                            Text {
                                textFormat: Text.PlainText
                                visible: text !== ""
                                width: parent.width
                                topPadding: Theme.tightSpacing
                                color: "#cfe0ea"
                                font.pointSize: Theme.fontSmall
                                wrapMode: Text.WordWrap
                                text: helpColumn.modelData.note
                            }
                        }
                    }
                }
            }

            Column {
                objectName: "helpStory"
                visible: root.mode === "help" && root.helpPage === 1
                width: parent.width
                spacing: Theme.tightSpacing
                Repeater {
                    model: root.mode === "help" ? [
                        { head: qsTr("The goal"),
                          body: qsTr("A little seabass swims through four seas. Collect pearls, keep your air up and avoid the enemies. Bubbles and harpoons are your weapons.") },
                        { head: qsTr("1 The Coral Reef"),
                          body: qsTr("A sunlit coral reef full of small fish, with crabs and the first sharks. Boss: the orca.") },
                        { head: qsTr("2 Kelp Forest"),
                          body: qsTr("A tall kelp forest with sunbeams, anglers and squid, and a steam-powered wreck to explore. Boss: the haunted pirate ship.") },
                        { head: qsTr("3 The Deep"),
                          body: qsTr("Dark rocky water with an old wreck in the distance, and the nautilus. Boss: the kraken.") },
                        { head: qsTr("4 The U-boat"),
                          body: qsTr("Sonar, torpedoes, mines and depth charges. Boss: the U-boat. Hit it on top, at its hatch.") },
                        { head: qsTr("Hidden treasure"),
                          body: qsTr("Each level hides a cave or a wreck behind a rock. Dive in for pearls and a chest, but swim out before the time bar runs out.") },
                        { head: qsTr("Pickups and harpoons"),
                          body: qsTr("Shield takes one hit, Fin is faster, Magnet pulls pearls in, Air refills your breath, Rapid fires faster. A harpoon hurts as much as five bubbles.") },
                        { head: qsTr("The trawler"),
                          body: qsTr("Now and then a trawler drags its net along the sea floor. Stay above the net.") }
                    ] : []
                    delegate: Column {
                        required property var modelData
                        width: parent.width
                        spacing: 1
                        Text {
                            textFormat: Text.PlainText
                            width: parent.width
                            color: "#ffcf4a"
                            font.pointSize: Theme.fontNormal
                            font.bold: true
                            text: modelData.head
                        }
                        Text {
                            textFormat: Text.PlainText
                            width: parent.width
                            color: "#eef4f7"
                            font.pointSize: Theme.fontSmall
                            wrapMode: Text.WordWrap
                            text: modelData.body
                        }
                    }
                }
            }
            Text {
                textFormat: Text.PlainText
                visible: root.mode === "help"
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                color: "#ffcf4a"
                font.pointSize: Theme.fontSmall
                text: root.helpPage === 0 ? qsTr("Right or Enter: the story   Esc: back")
                                          : qsTr("Left: controls   Esc or Enter: back")
            }

            // The name of a new high score.
            Rectangle {
                visible: root.mode === "entry"
                width: parent.width
                height: Theme.fontLarge * 2.4
                color: "#cc04121e"
                border.color: "#ffcf4a"
                TextInput {
                    id: nameInput
                    objectName: "nameInput"
                    anchors.fill: parent
                    anchors.margins: Theme.tightSpacing
                    verticalAlignment: TextInput.AlignVCenter
                    horizontalAlignment: TextInput.AlignHCenter
                    color: "#eef4f7"
                    font.pointSize: Theme.fontLarge
                    maximumLength: 12
                    focus: root.mode === "entry"
                    onVisibleChanged: if (visible) { text = ""; forceActiveFocus() }
                    onAccepted: root.submitName(text)
                }
            }
            Text {
                textFormat: Text.PlainText
                visible: root.mode === "entry"
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                color: "#c3d3de"
                font.pointSize: Theme.fontSmall
                text: qsTr("Type your name and press Enter")
            }

            Repeater {
                model: root.mode === "scores" ? store.highScores : []
                delegate: Text {
                    textFormat: Text.PlainText
                    required property var modelData
                    required property int index
                    width: parent.width
                    color: "#eef4f7"
                    font.pointSize: Theme.fontNormal
                    text: (index + 1) + ".  " + modelData.name + "   " + modelData.score + "   " + root.difficultyLabel(modelData.difficulty)
                }
            }
            Text {
                textFormat: Text.PlainText
                visible: root.mode === "scores" && store.highScores.length === 0
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                color: "#c3d3de"
                font.pointSize: Theme.fontNormal
                text: qsTr("No scores yet")
            }
            Text {
                textFormat: Text.PlainText
                visible: root.mode === "scores" || root.mode === "over" || root.mode === "won"
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                color: "#ffcf4a"
                font.pointSize: Theme.fontSmall
                text: qsTr("Press Enter to go back")
            }
        }
    }

    MouseArea {
        anchors.fill: parent
        z: -1
        enabled: root.mode === "playing"
        onPressed: mouse => { root.pointerDown = true; root.pointerX = mouse.x; root.pointerY = mouse.y }
        onPositionChanged: mouse => { root.pointerX = mouse.x; root.pointerY = mouse.y }
        onReleased: root.pointerDown = false
        onCanceled: root.pointerDown = false
    }

    // Joystick and gamepad: the same actions as the keys. Without SDL3 the
    // controller never reports anything and the game is keyboard only.
    GameController {
        id: pad
        active: root.shown
        menu: root.mode !== "playing" && !(root.mode === "ending" && root.ending && root.ending.stage === "dash")
        onHeld: (name, down) => {
            const h = root.held
            h[name] = down
        }
        onPressed: name => root.padPressed(name)
        onDeviceRemoved: {
            if (root.mode === "playing") {
                root.pause()
            }
        }
    }

    readonly property string entryLetters: "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 "

    // Arcade name entry: up and down change the letter under the cursor, left
    // and right move the cursor, fire confirms.
    function padEntry(name) {
        const input = nameInput
        const letters = entryLetters
        let text = input.text
        let at = Math.min(input.cursorPosition, text.length)
        if (name === "choose") {
            submitName(text.trim())
        } else if (name === "left") {
            input.cursorPosition = Math.max(0, at - 1)
        } else if (name === "right") {
            input.cursorPosition = Math.min(input.maximumLength - 1, Math.min(at + 1, text.length))
        } else if (name === "up" || name === "down") {
            const step = name === "up" ? 1 : letters.length - 1
            if (at >= text.length) {
                text += "A"
                at = text.length - 1
            } else {
                const i = letters.indexOf(text.charAt(at).toUpperCase())
                text = text.slice(0, at) + letters.charAt((Math.max(i, 0) + step) % letters.length) + text.slice(at + 1)
            }
            input.text = text
            input.cursorPosition = at
        }
    }

    function padPressed(name) {
        if (mode === "playing") {
            if (name === "back" && jobDone) { leave() }
            else if (name === "pause") { pause() }
            else if (name === "help") { showHelp() }
        } else if (mode === "paused") {
            if (name === "pause") { resume() }
            else if (name === "help") { showHelp() }
            else if (name === "back") { jobFailed || jobDone ? leave() : toTitle() }
        } else if (mode === "cheats") {
            const n = cheatItems.length
            if (name === "up") { selected = (selected + n - 1) % n }
            else if (name === "down") { selected = (selected + 1) % n }
            else if (name === "choose") { toggleCheat(selected) }
            else if (name === "back" || name === "pause") { closeCheats() }
        } else if (mode === "help") {
            if (name === "back") { closeHelp() }
            else if (name === "left") { helpPage = 0 }
            else if (name === "right") { helpPage = 1 }
            else if (name === "choose" || name === "help" || name === "pause") {
                if (helpPage === 0) { helpPage = 1 } else { closeHelp() }
            }
        } else if (mode === "title") {
            if (name === "up") { selected = (selected + menuItems.length - 1) % menuItems.length }
            else if (name === "down") { selected = (selected + 1) % menuItems.length }
            else if (name === "choose") { chooseMenu(menuItems[selected].id) }
            else if (name === "help") { showHelp() }
        } else if (mode === "settings") {
            const n = difficultyItems.length
            if (name === "up") { selected = (selected + n - 1) % n }
            else if (name === "down") { selected = (selected + 1) % n }
            else if (name === "choose") { chooseDifficulty(difficultyItems[selected].id) }
            else if (name === "back") { leaveSettings() }
        } else if (mode === "levelend") {
            if (name === "choose") { nextLevel() }
        } else if (mode === "ending") {
            if (name === "choose" || name === "back") { skipEnding() }
        } else if (mode === "won" && ending) {
            if (name === "choose" || name === "back") { afterWin() }
        } else if (mode === "scores" || mode === "over" || mode === "won") {
            if (name === "choose" || name === "back") { toTitle() }
        } else if (mode === "entry") {
            padEntry(name)
        }
    }

    Keys.onPressed: event => {
        if (event.isAutoRepeat) {
            return
        }
        const k = event.key
        const h = held
        if (k === Qt.Key_M) {
            store.muted = !store.muted
            event.accepted = true
            return
        }
        const window = root.Window.window
        if (k === Qt.Key_Escape && window && window.visibility === Window.FullScreen) {
            toggleFullScreen()
            event.accepted = true
            return
        }
        if (k === Qt.Key_F && mode !== "entry") {
            toggleFullScreen()
            event.accepted = true
            return
        }
        // "?" is Shift and / on most keyboards, so the text decides too.
        if ((mode === "playing" && game && game.status === "playing" || mode === "paused") && typeCheat(event.text)) {
            openCheats()
            event.accepted = true
            return
        }
        if (mode === "cheats") {
            const n = cheatItems.length
            if (k === Qt.Key_Up || k === Qt.Key_W) { selected = (selected + n - 1) % n }
            else if (k === Qt.Key_Down || k === Qt.Key_S) { selected = (selected + 1) % n }
            else if (k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Space) { toggleCheat(selected) }
            else if (k === Qt.Key_Escape || k === Qt.Key_P) { closeCheats() }
            event.accepted = true
            return
        }
        const question = k === Qt.Key_Question || k === Qt.Key_F1 || event.text === "?"
        if (mode === "help") {
            if (k === Qt.Key_Escape) { closeHelp() }
            else if (k === Qt.Key_Left) { helpPage = 0 }
            else if (k === Qt.Key_Right) { helpPage = 1 }
            else if (question || k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Space) {
                if (helpPage === 0) { helpPage = 1 } else { closeHelp() }
            }
            event.accepted = true
            return
        }
        if (question && (mode === "playing" || mode === "paused" || mode === "title")) {
            showHelp()
            event.accepted = true
            return
        }
        if (mode === "playing") {
            if (k === Qt.Key_Left || k === Qt.Key_A) { h.left = true }
            else if (k === Qt.Key_Right || k === Qt.Key_D) { h.right = true }
            else if (k === Qt.Key_Up || k === Qt.Key_W) { h.up = true }
            else if (k === Qt.Key_Down || k === Qt.Key_S) { h.down = true }
            else if (k === Qt.Key_Space || k === Qt.Key_Z || k === Qt.Key_X) { h.fire = true }
            else if (k === Qt.Key_C || k === Qt.Key_V) { h.harpoon = true }
            else if (k === Qt.Key_Escape && jobDone) { leave() }
            else if (k === Qt.Key_P || k === Qt.Key_Escape) { pause() }
            else { return }
        } else if (mode === "paused") {
            if (k === Qt.Key_P) { resume() }
            else if (k === Qt.Key_Escape) { jobFailed || jobDone ? leave() : toTitle() }
            else { return }
        } else if (mode === "title") {
            if (k === Qt.Key_Up || k === Qt.Key_W) { selected = (selected + menuItems.length - 1) % menuItems.length }
            else if (k === Qt.Key_Down || k === Qt.Key_S) { selected = (selected + 1) % menuItems.length }
            else if (k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Space) { chooseMenu(menuItems[selected].id) }
            else { return }
        } else if (mode === "settings") {
            const n = difficultyItems.length
            if (k === Qt.Key_Up || k === Qt.Key_W) { selected = (selected + n - 1) % n }
            else if (k === Qt.Key_Down || k === Qt.Key_S) { selected = (selected + 1) % n }
            else if (k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Space) { chooseDifficulty(difficultyItems[selected].id) }
            else if (k === Qt.Key_Escape) { leaveSettings() }
            else { return }
        } else if (mode === "levelend") {
            if (k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Space) { nextLevel() }
            else { return }
        } else if (mode === "ending") {
            if (ending && ending.stage === "dash") {
                if (k === Qt.Key_Left || k === Qt.Key_A) { h.left = true }
                else if (k === Qt.Key_Right || k === Qt.Key_D) { h.right = true }
                else if (k === Qt.Key_Up || k === Qt.Key_W) { h.up = true }
                else if (k === Qt.Key_Down || k === Qt.Key_S) { h.down = true }
                else { return }
            } else if (k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Escape || k === Qt.Key_Space
                       || k === Qt.Key_Z || k === Qt.Key_X) {
                skipEnding()
            } else { return }
        } else if (mode === "won" && ending) {
            if (k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Escape || k === Qt.Key_Space) { afterWin() }
            else { return }
        } else if (mode === "scores" || mode === "over" || mode === "won") {
            if (k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Escape || k === Qt.Key_Space) { toTitle() }
            else { return }
        } else {
            return
        }
        event.accepted = true
    }

    Keys.onReleased: event => {
        if (event.isAutoRepeat) {
            return
        }
        const k = event.key
        const h = held
        if (k === Qt.Key_Left || k === Qt.Key_A) { h.left = false }
        else if (k === Qt.Key_Right || k === Qt.Key_D) { h.right = false }
        else if (k === Qt.Key_Up || k === Qt.Key_W) { h.up = false }
        else if (k === Qt.Key_Down || k === Qt.Key_S) { h.down = false }
        else if (k === Qt.Key_Space || k === Qt.Key_Z || k === Qt.Key_X) { h.fire = false }
        else if (k === Qt.Key_C || k === Qt.Key_V) { h.harpoon = false }
    }
}
