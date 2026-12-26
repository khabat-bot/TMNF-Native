import SwiftUI
import UIKit

/// Transparent layer over the game view for tapping menus.
///
/// A tap moves the game pointer to where the finger landed and clicks the left
/// mouse button, so the menu item under the finger is pressed. The layer
/// covers the full screen (the same area the game frame is presented in) and
/// reports its size so the pointer maps through the aspect-fit game frame into
/// the 800x600 client.
final class GameTapView: UIView {
    private let router: GameInputRouter
    /// Called when the view size changes (full screen points).
    var onSizeChange: ((CGSize) -> Void)?
    private var lastReportedSize: CGSize = .zero
    private var touchStart: CGPoint = .zero
    private var startTime: TimeInterval = 0
    private let tapMoveLimit: CGFloat = 14
    private let tapTimeLimit: TimeInterval = 0.55

    init(router: GameInputRouter) {
        self.router = router
        super.init(frame: .zero)
        backgroundColor = .clear
        isOpaque = false
        isMultipleTouchEnabled = false
        isUserInteractionEnabled = true
    }

    required init?(coder: NSCoder) {
        fatalError("GameTapView is created in code only")
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        if bounds.width > 0, bounds.height > 0, bounds.size != lastReportedSize {
            lastReportedSize = bounds.size
            onSizeChange?(bounds.size)
        }
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = touches.first else { return }
        touchStart = touch.location(in: self)
        startTime = CACurrentMediaTime()
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = touches.first else { return }
        let end = touch.location(in: self)
        let moved = hypot(end.x - touchStart.x, end.y - touchStart.y)
        let elapsed = CACurrentMediaTime() - startTime
        guard moved <= tapMoveLimit, elapsed <= tapTimeLimit,
              bounds.width > 0, bounds.height > 0 else { return }
        let point = CGPoint(x: end.x / bounds.width, y: end.y / bounds.height)
        router.setPointer(point)
        router.click(.left)
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        touchStart = .zero
    }
}

/// SwiftUI wrapper that puts the tap/click layer over the game view.
struct GameTapRepresentable: UIViewRepresentable {
    let router: GameInputRouter
    let onSizeChange: (CGSize) -> Void

    func makeUIView(context: Context) -> GameTapView {
        let view = GameTapView(router: router)
        view.onSizeChange = onSizeChange
        return view
    }

    func updateUIView(_ view: GameTapView, context: Context) {
        view.onSizeChange = onSizeChange
    }
}
