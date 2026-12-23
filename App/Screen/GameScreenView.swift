import SwiftUI

/// Game screen shell: the Metal view fills the screen and the input overlay
/// sits on top with a small top bar, the control pad, the on-screen keyboard,
/// cursor mode, the edit bar and the log panel.
struct GameScreenView: View {
    @StateObject private var model = GameScreenModel()
    @StateObject private var perfSettings = PerfOverlaySettingsModel()
    @Environment(\.scenePhase) private var scenePhase

    var body: some View {
        ZStack {
            GameMetalView(coordinator: model.metal)
                .ignoresSafeArea()
            GameOverlayView(
                model: model,
                inputModel: model.inputModel,
                showPerfOverlay: perfSettings.isEnabled
            )
        }
        .background(Color.black)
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
    }
}

/// Safe-area aware overlay. The top bar, the edit bar and the keyboard panel
/// are in one column, so the edit bar can never cover the top bar.
struct GameOverlayView: View {
    @ObservedObject var model: GameScreenModel
    @ObservedObject var inputModel: InputOverlayModel
    var showPerfOverlay = false

    var body: some View {
        GeometryReader { geo in
            ZStack(alignment: .topLeading) {
                VStack(spacing: 6) {
                GameTopBar(model: model, inputModel: inputModel)

                if inputModel.editing {
                    GameEditBar(model: inputModel, height: geo.size.height)
                }

                if inputModel.keyboardOpen {
                    OnScreenKeyboardPanel(
                        text: $inputModel.keyboardText,
                        router: model.router,
                        onDismiss: { inputModel.keyboardOpen = false }
                    )
                    .frame(maxWidth: 720)
                }

                ZStack(alignment: .topTrailing) {
                    ZStack {
                        if inputModel.keyboardOpen {
                            Color.black.opacity(0.001)
                                .contentShape(Rectangle())
                                .onTapGesture { inputModel.keyboardOpen = false }
                        }
                        if inputModel.cursorMode && !inputModel.editing && !inputModel.keyboardOpen {
                            CursorTouchRepresentable(router: model.router)
                        }
                        if inputModel.buttonsVisible && !inputModel.keyboardOpen {
                            ControlPadRepresentable(model: inputModel, router: model.router)
                        }
                    }
                    .frame(maxWidth: .infinity, maxHeight: .infinity)

                    if model.showLog {
                        InAppLogPanel(
                            lines: model.logLines,
                            onCopy: { model.copyLog() },
                            onExport: { model.exportLog() }
                        )
                        .frame(width: 360)
                        .frame(maxHeight: 230)
                        .padding(.top, 2)
                    }
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity)
                }
                .padding(.horizontal, 10)
                .padding(.top, 4)
                .padding(.bottom, 4)

                if showPerfOverlay {
                    PerfOverlayView(coordinator: model.metal)
                        .padding(.top, 36)
                        .padding(.leading, 14)
                }
            }
        }
    }
}

/// Small translucent performance box at the top left: measured FPS, the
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
