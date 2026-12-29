import MetalKit
import QuartzCore
import SwiftUI
import UIKit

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

/// Weak target for the display link, so the run loop does not keep the
/// coordinator alive after its view is gone.
private final class GameDisplayLinkTarget: NSObject {
    weak var coordinator: GameMetalCoordinator?

    @objc func tick(_ link: CADisplayLink) {
        coordinator?.displayLinkTick(link)
    }
}

/// The display's maximum refresh rate in Hz. Low Power Mode reports 60.
enum GameDisplayRate {
    static func maximum(for view: UIView?) -> Int {
        if let screen = view?.window?.windowScene?.screen {
            return max(1, screen.maximumFramesPerSecond)
        }
        return max(1, UIScreen.main.maximumFramesPerSecond)
    }
}

/// Forwards the `MTKView` callbacks to the real renderer delegate, or clears
/// the view with a plain dark colour when no renderer is set yet.
///
/// The saved FPS cap (`tmnf.display.fpsCap`, default 60) drives the view, the
/// display link, the D3D9 Present pacing and the game frame pacer, so the
/// screen tick and the game frames respect the same cap. The coordinator
/// drives the view with its own `CADisplayLink`: its preferred frame rate
/// range asks for the cap (120 and Uncapped ask the display max), so 120
/// really ticks above 60 when `CADisableMinimumFrameDurationOnPhone` is set
/// in the app's Info properties. The view is updated at once when the user changes the cap,
/// and `framePacer` lets a game frame loop sleep to the same cap.
final class GameMetalCoordinator: NSObject, MTKViewDelegate {
    /// The game layer sets this later to the real Metal renderer.
    weak var renderer: MTKViewDelegate?
    let device: MTLDevice? = MTLCreateSystemDefaultDevice()
    /// Paces a game frame loop to the same FPS cap.
    let framePacer: GameFramePacer
    private var queue: MTLCommandQueue?
    private weak var metalView: MTKView?
    private let fpsStore: FpsCapStore
    private let displayMaxOverride: Int?
    private var displayLink: CADisplayLink?
    private let displayLinkTarget = GameDisplayLinkTarget()
    /// The range asked from the display link by the last `apply`.
    private(set) var appliedRange: FpsFrameRange?
    /// The display maximum seen by the last `apply`.
    private(set) var appliedDisplayMax: Int = 60
    /// The cap passed to the view and the D3D9 pacer by the last `apply`
    /// (0 = uncapped).
    private(set) var appliedCap: Int = 60
    /// Frame timing for the performance overlay.
    private(set) var perfMeter = PerfMeter()
    /// Last drawable size in pixels (the Metal view reports it).
    private(set) var drawablePixelSize = CGSize.zero
    /// Game frames presented from the latest D3D9/Metal scene (0.16.5).
    private(set) var presentedGameFrames = 0
    /// Serial of the scene last presented, and whether the idle placeholder
    /// has been drawn, so unchanged frames are not presented every tick.
    private var lastPresentedSceneSerial: UInt64 = 0
    private var hasDrawnPlaceholder = false
    private var pendingSceneSerial: UInt64 = 0
    private var needsRedraw = true

    init(store: FpsCapStore = FpsCapStore(), displayMaxFramesPerSecond: Int? = nil) {
        self.fpsStore = store
        self.displayMaxOverride = displayMaxFramesPerSecond
        self.framePacer = GameFramePacer(store: store)
        super.init()
        displayLinkTarget.coordinator = self
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(fpsCapDidChange(_:)),
            name: .fpsCapDidChange,
            object: nil
        )
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(appDidBecomeActive(_:)),
            name: UIApplication.didBecomeActiveNotification,
            object: nil
        )
    }

    deinit {
        NotificationCenter.default.removeObserver(self)
        displayLink?.invalidate()
    }

    /// The saved cap mapped to `MTKView.preferredFramesPerSecond` (0 = uncapped).
    var preferredFramesPerSecond: Int {
        fpsStore.load().mtkPreferredFramesPerSecond
    }

    /// The display's maximum refresh rate in Hz (Low Power Mode reports 60).
    func maximumDisplayFramesPerSecond() -> Int {
        if let override = displayMaxOverride {
            return max(1, override)
        }
        return GameDisplayRate.maximum(for: metalView)
    }

    /// Called from `makeUIView`: keeps the view and applies the saved cap.
    /// The view is paused and drawn by the coordinator's own display link,
    /// whose preferred frame rate range can ask for rates above 60 Hz.
    func attach(view: MTKView) {
        metalView = view
        if view.drawableSize.width > 0, view.drawableSize.height > 0 {
            drawablePixelSize = view.drawableSize
        }
        lastPresentedSceneSerial = 0
        hasDrawnPlaceholder = false
        pendingSceneSerial = 0
        needsRedraw = true
        view.isPaused = true
        view.enableSetNeedsDisplay = false
        if displayLink == nil {
            let link = CADisplayLink(
                target: displayLinkTarget,
                selector: #selector(GameDisplayLinkTarget.tick(_:))
            )
            link.add(to: .main, forMode: .common)
            displayLink = link
        }
        applySavedCap()
    }

    /// Re-reads the saved cap and applies it at once (no restart).
    func applySavedCap() {
        apply(fpsStore.load())
    }

    /// Sets the cap on the live view, the display link range and the D3D9
    /// Present pacing right away.
    func apply(_ cap: FpsCap) {
        let displayMax = maximumDisplayFramesPerSecond()
        appliedDisplayMax = displayMax
        let range = cap.frameRange(displayMax: displayMax)
        appliedRange = range
        if let link = displayLink {
            link.preferredFrameRateRange = CAFrameRateRange(
                minimum: range.minimum,
                maximum: range.maximum,
                preferred: range.preferred
            )
        }
        let fps = cap.mtkPreferredFramesPerSecond
        appliedCap = fps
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

    @objc private func appDidBecomeActive(_ note: Notification) {
        needsRedraw = true
    }

    /// One frame from the coordinator's display link: draws the view when it
    /// is on screen and there is something new to present (a new game scene,
    /// a custom renderer, a size change or the first idle placeholder).
    func displayLinkTick(_ link: CADisplayLink) {
        guard let view = metalView, view.window != nil else { return }
        perfMeter.record(at: link.timestamp, cap: appliedCap)
        if renderer != nil {
            view.draw()
            return
        }
        let serial = tmnf_metal_latest_serial()
        if serial != 0 {
            if needsRedraw || serial != lastPresentedSceneSerial {
                pendingSceneSerial = serial
                needsRedraw = false
                view.draw()
            }
        } else if needsRedraw || !hasDrawnPlaceholder || lastPresentedSceneSerial != 0 {
            pendingSceneSerial = 0
            needsRedraw = false
            view.draw()
        }
    }

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {
        if size.width > 0, size.height > 0 {
            drawablePixelSize = size
        }
        needsRedraw = true
        renderer?.mtkView(view, drawableSizeWillChange: size)
    }

    func draw(in view: MTKView) {
        if let renderer {
            renderer.draw(in: view)
            return
        }
        // 0.16.5: show the latest game scene once the frame loop has
        // presented it; before that (or with no game) clear the dark frame.
        if tmnf_metal_present_latest_to_view(
            Unmanaged.passUnretained(view).toOpaque(), nil, 0
        ) == 1 {
            presentedGameFrames += 1
            lastPresentedSceneSerial = pendingSceneSerial
            hasDrawnPlaceholder = false
            return
        }
        if drawPlaceholder(in: view) {
            lastPresentedSceneSerial = 0
            hasDrawnPlaceholder = true
        } else {
            needsRedraw = true
        }
    }

    /// Dark clear frame used while no game renderer is wired. Returns true
    /// when a frame was committed to the drawable.
    private func drawPlaceholder(in view: MTKView) -> Bool {
        guard let device = view.device else { return false }
        if queue == nil {
            queue = device.makeCommandQueue()
        }
        guard let queue,
              let pass = view.currentRenderPassDescriptor,
              let drawable = view.currentDrawable,
              let buffer = queue.makeCommandBuffer(),
              let encoder = buffer.makeRenderCommandEncoder(descriptor: pass) else { return false }
        encoder.endEncoding()
        buffer.present(drawable)
        buffer.commit()
        return true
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
        // The coordinator's display link draws the view at the chosen cap.
        view.isPaused = true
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
