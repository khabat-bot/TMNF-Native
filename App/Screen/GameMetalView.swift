import MetalKit
import SwiftUI

/// Paces a game frame loop to the saved FPS cap. Reads the cap on every frame
/// so a change applies at once; Uncapped never waits.
final class GameFramePacer {
    private let store: FpsCapStore
    private let sleep: (TimeInterval) -> Void
    private let clock: () -> TimeInterval
    private var nextDeadline: TimeInterval?
    private var lastCap: FpsCap?

    init(
        store: FpsCapStore = FpsCapStore(),
        sleep: @escaping (TimeInterval) -> Void = { Thread.sleep(forTimeInterval: $0) },
        clock: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }
    ) {
        self.store = store
        self.sleep = sleep
        self.clock = clock
    }

    /// Sleeps until the next frame slot for the saved cap. Returns the delay
    /// waited in seconds (0 when uncapped or on the first frame).
    @discardableResult
    func waitForNextFrame() -> TimeInterval {
        let cap = store.load()
        if cap != lastCap {
            lastCap = cap
            nextDeadline = nil
        }
        guard let fps = cap.framesPerSecond, fps > 0 else {
            nextDeadline = nil
            return 0
        }
        let interval = 1.0 / Double(fps)
        let now = clock()
        guard let deadline = nextDeadline else {
            nextDeadline = now + interval
            return 0
        }
        var waited: TimeInterval = 0
        if now < deadline {
            waited = deadline - now
            sleep(waited)
        }
        let after = clock()
        let next = deadline + interval
        nextDeadline = next > after + interval ? next : after + interval
        return waited
    }

    func reset() {
        nextDeadline = nil
        lastCap = nil
    }
}

/// Forwards the `MTKView` callbacks to the real renderer delegate, or clears
/// the view with a plain dark colour when no renderer is set yet.
///
/// The saved FPS cap (`tmnf.display.fpsCap`, default 60) drives
/// `MTKView.preferredFramesPerSecond` (0 = uncapped) and the D3D9 Present
/// pacing, so the screen tick and the game frames respect the same cap. The
/// view is updated at once when the user changes the cap, and `framePacer`
/// lets a game frame loop sleep to the same cap.
final class GameMetalCoordinator: NSObject, MTKViewDelegate {
    /// The game layer sets this later to the real Metal renderer.
    weak var renderer: MTKViewDelegate?
    let device: MTLDevice? = MTLCreateSystemDefaultDevice()
    /// Paces a game frame loop to the same FPS cap.
    let framePacer: GameFramePacer
    private var queue: MTLCommandQueue?
    private weak var metalView: MTKView?
    private let fpsStore: FpsCapStore

    init(store: FpsCapStore = FpsCapStore()) {
        self.fpsStore = store
        self.framePacer = GameFramePacer(store: store)
        super.init()
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(fpsCapDidChange(_:)),
            name: .fpsCapDidChange,
            object: nil
        )
    }

    deinit {
        NotificationCenter.default.removeObserver(self)
    }

    /// The saved cap mapped to `MTKView.preferredFramesPerSecond` (0 = uncapped).
    var preferredFramesPerSecond: Int {
        fpsStore.load().mtkPreferredFramesPerSecond
    }

    /// Called from `makeUIView`: keeps the view and applies the saved cap.
    func attach(view: MTKView) {
        metalView = view
        applySavedCap()
    }

    /// Re-reads the saved cap and applies it at once (no restart).
    func applySavedCap() {
        apply(fpsStore.load())
    }

    /// Sets the cap on the live view and the D3D9 Present pacing right away.
    func apply(_ cap: FpsCap) {
        let fps = cap.mtkPreferredFramesPerSecond
        metalView?.preferredFramesPerSecond = fps
        tmnf_d3d9_set_fps_cap(UInt32(fps))
        framePacer.reset()
    }

    @objc private func fpsCapDidChange(_ note: Notification) {
        if Thread.isMainThread {
            applySavedCap()
        } else {
            DispatchQueue.main.async { [weak self] in self?.applySavedCap() }
        }
    }

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {
        renderer?.mtkView(view, drawableSizeWillChange: size)
    }

    func draw(in view: MTKView) {
        if let renderer {
            renderer.draw(in: view)
            return
        }
        drawPlaceholder(in: view)
    }

    /// Dark clear frame used while no game renderer is wired.
    private func drawPlaceholder(in view: MTKView) {
        guard let device = view.device else { return }
        if queue == nil {
            queue = device.makeCommandQueue()
        }
        guard let queue,
              let pass = view.currentRenderPassDescriptor,
              let drawable = view.currentDrawable,
              let buffer = queue.makeCommandBuffer(),
              let encoder = buffer.makeRenderCommandEncoder(descriptor: pass) else { return }
        encoder.endEncoding()
        buffer.present(drawable)
        buffer.commit()
    }
}

/// The Metal view that fills the screen behind the overlay.
struct GameMetalView: UIViewRepresentable {
    let coordinator: GameMetalCoordinator

    func makeUIView(context: Context) -> MTKView {
        let view = MTKView(frame: .zero, device: coordinator.device)
        view.colorPixelFormat = .bgra8Unorm
        view.clearColor = MTLClearColor(red: 0.04, green: 0.05, blue: 0.08, alpha: 1.0)
        view.preferredFramesPerSecond = coordinator.preferredFramesPerSecond
        view.isPaused = false
        view.enableSetNeedsDisplay = false
        view.framebufferOnly = true
        view.isUserInteractionEnabled = false
        view.delegate = coordinator
        coordinator.attach(view: view)
        return view
    }

    func updateUIView(_ view: MTKView, context: Context) {
        if view.delegate !== coordinator {
            view.delegate = coordinator
        }
        let fps = coordinator.preferredFramesPerSecond
        if view.preferredFramesPerSecond != fps {
            view.preferredFramesPerSecond = fps
        }
    }
}
