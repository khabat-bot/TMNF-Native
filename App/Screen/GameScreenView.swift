import SwiftUI

/// Game screen shell: the Metal view fills the screen and the input overlay
/// sits on top with a small top bar, the control pad, the on-screen keyboard,
/// cursor mode, the edit bar and the log panel.
struct GameScreenView: View {
    @StateObject private var model = GameScreenModel()
    @Environment(\.scenePhase) private var scenePhase

    var body: some View {
        ZStack {
            GameMetalView(coordinator: model.metal)
                .ignoresSafeArea()
            GameOverlayView(model: model, inputModel: model.inputModel)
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
    }
}

/// Safe-area aware overlay. The top bar, the edit bar and the keyboard panel
/// are in one column, so the edit bar can never cover the top bar.
struct GameOverlayView: View {
    @ObservedObject var model: GameScreenModel
    @ObservedObject var inputModel: InputOverlayModel

    var body: some View {
        GeometryReader { geo in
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
        }
    }
}
