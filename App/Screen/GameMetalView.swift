import MetalKit
import SwiftUI

/// Forwards the `MTKView` callbacks to the real renderer delegate, or clears
/// the view with a plain dark colour when no renderer is set yet.
final class GameMetalCoordinator: NSObject, MTKViewDelegate {
    /// The game layer sets this later to the real Metal renderer.
    weak var renderer: MTKViewDelegate?
    let device: MTLDevice? = MTLCreateSystemDefaultDevice()
    private var queue: MTLCommandQueue?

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
        view.preferredFramesPerSecond = 60
        view.isPaused = false
        view.enableSetNeedsDisplay = false
        view.framebufferOnly = true
        view.isUserInteractionEnabled = false
        view.delegate = coordinator
        return view
    }

    func updateUIView(_ view: MTKView, context: Context) {
        if view.delegate !== coordinator {
            view.delegate = coordinator
        }
    }
}
