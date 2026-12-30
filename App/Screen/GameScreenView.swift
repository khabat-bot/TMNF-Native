import SwiftUI

/// Game screen shell: the Metal view fills the screen and the input overlay
/// sits on top. Play mode shows only the movable top bar (status, Start/Stop)
/// and the movable Menu button; everything else is behind the Menu or opened
/// on its own page (control layout editor, sheets).
struct GameScreenView: View {
    @StateObject private var model = GameScreenModel()
    @StateObject private var perfSettings = PerfOverlaySettingsModel()
    @StateObject private var chrome = GameChromeModel()
    @Environment(\.scenePhase) private var scenePhase

    var body: some View {
        ZStack {
            GameMetalView(coordinator: model.metal)
                .ignoresSafeArea()
            GameOverlayView(
                model: model,
                inputModel: model.inputModel,
                chrome: chrome,
                showPerfOverlay: perfSettings.isEnabled,
                perfPosition: perfSettings.position
            )
            if let launcher = model.launcher, launcher.activeDialog != nil {
                LauncherDialogView(
                    snapshot: launcher,
                    onButton: { model.launcherClick($0) },
                    onSelect: { model.launcherSelect($0, index: $1) },
                    onText: { model.launcherSetText($0, text: $1) },
                    onTrack: { model.launcherSetTrack($0, value: $1) },
                    onImage: { model.launcherImage($0) }
                )
                .ignoresSafeArea(.container, edges: .all)
                .transition(.opacity)
                .zIndex(10)
            }
        }
        .background(Color.black)
        .preferredColorScheme(.dark)
        .onAppear {
            model.prepareStartupLineIfNeeded()
        }
        .onDisappear {
            model.router.releaseAll()
        }
        .onChange(of: scenePhase) { phase in
            if phase != .active {
                model.router.releaseAll()
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: .perfOverlayDidChange)) { _ in
            perfSettings.reload()
        }
        .onReceive(NotificationCenter.default.publisher(for: .gameChromeDidChange)) { _ in
            chrome.reload()
        }
    }
}

/// Safe-area aware overlay. The control pad is its own layer; the top bar,
/// menu, keyboard, log and FPS readout are separate overlays sized to their
/// content, so they never block touches on the controls.
struct GameOverlayView: View {
    @ObservedObject var model: GameScreenModel
    @ObservedObject var inputModel: InputOverlayModel
    @ObservedObject var chrome: GameChromeModel
    var showPerfOverlay = false
    var perfPosition: PerfOverlayPosition = .topLeft

    var body: some View {
        GeometryReader { geo in
            ZStack {
                // 0.16.24: a tap on the game view moves the pointer to the
                // tapped spot and clicks the left button. The layer covers the
                // full screen (the game frame is aspect fit in it) and reports
                // its size so taps map to the 800x600 client.
                GameTapRepresentable(router: model.router) { size in
                    model.setInputViewSize(size)
                }
                .ignoresSafeArea()
                if inputModel.showsCursorLayer {
                    CursorTouchRepresentable(router: model.router) { size in
                        model.setInputViewSize(size)
                    }
                    .ignoresSafeArea()
                }
                if inputModel.showsControlPad {
                    ControlPadRepresentable(model: inputModel, router: model.router)
                }
                if inputModel.showsKeyboardPanel {
                    Color.black.opacity(0.001)
                        .contentShape(Rectangle())
                        .onTapGesture { inputModel.closeKeyboard() }
                }
            }
            .overlay {
                GameTopBar(model: model, inputModel: inputModel, chrome: chrome)
            }
            .overlay {
                if inputModel.showsKeyboardPanel {
                    keyboardPanel(in: geo.size)
                }
            }
            .overlay(alignment: .topTrailing) {
                if model.showLog {
                    GameLogOverlay(
                        log: model.log,
                        onCopy: { model.copyLog() },
                        onExport: { model.exportLog() }
                    )
                    .frame(width: min(360, geo.size.width - 24))
                    .frame(maxHeight: 230)
                    .padding(.top, 64)
                    .padding(.trailing, 12)
                }
            }
            .overlay {
                if showPerfOverlay {
                    PerfOverlayView(coordinator: model.metal)
                        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: perfPosition.alignment)
                        .padding(perfPosition.edgePadding)
                        .allowsHitTesting(false)
                }
            }
        }
    }

    /// The on-screen keyboard panel floats at its saved place between the game
    /// top bar and the bottom control bar (so it never covers either); its
    /// grip drags it to a new place and the position is saved. Close and Done
    /// stay on the panel.
    @ViewBuilder
    private func keyboardPanel(in size: CGSize) -> some View {
        let width = min(560, max(280, size.width - 16))
        let topBand: CGFloat = 56
        let bottomBand: CGFloat = 60
        let panelHeight: CGFloat = 110
        let xRange = max(1, size.width - width)
        let yRange = max(1, size.height - topBand - bottomBand - panelHeight)
        let center = inputModel.keyboardPanelCenter
        let x = width / 2 + center.x * xRange
        let y = topBand + panelHeight / 2 + center.y * yRange
        OnScreenKeyboardPanel(
            text: $inputModel.keyboardText,
            router: model.router,
            position: center,
            xRange: xRange,
            yRange: yRange,
            onMove: { inputModel.setKeyboardPanelCenter($0) },
            onMoveEnd: { inputModel.saveKeyboardPanelCenter() },
            onDismiss: { inputModel.closeKeyboard() }
        )
        .frame(width: width)
        .position(x: x, y: y)
    }
}

/// Log card overlay that observes the throttled log store, so log lines do
/// not invalidate the top bar or the menu when the panel is hidden.
private struct GameLogOverlay: View {
    @ObservedObject var log: GameLogStore
    let onCopy: () -> Void
    let onExport: () -> Void

    var body: some View {
        InAppLogPanel(lines: log.lines, onCopy: onCopy, onExport: onExport)
            .onAppear { log.publishNow() }
    }
}

/// Small translucent performance box in the chosen corner: measured FPS, the
/// active cap, late frames and the drawable size. It never takes touches.
private struct PerfOverlayView: View {
    let coordinator: GameMetalCoordinator

    var body: some View {
        TimelineView(.periodic(from: .now, by: 0.25)) { _ in
            let snapshot = coordinator.perfMeter.snapshot
            let size = coordinator.drawablePixelSize
            VStack(alignment: .leading, spacing: 1) {
                Text("FPS \(snapshot.fps) / cap \(snapshot.capText)")
                Text("late \(snapshot.lateFrames)")
                Text("\(Int(size.width.rounded()))x\(Int(size.height.rounded()))")
            }
            .font(.system(size: 12, design: .monospaced))
            .foregroundStyle(.white)
            .padding(.horizontal, 7)
            .padding(.vertical, 5)
            .background(
                RoundedRectangle(cornerRadius: 6, style: .continuous)
                    .fill(Color.black.opacity(0.55))
            )
        }
        .allowsHitTesting(false)
        .accessibilityIdentifier("perf.overlay")
    }
}
