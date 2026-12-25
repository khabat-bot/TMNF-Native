import SwiftUI
import UIKit

/// Cursor mode layer. The touch screen works as a trackpad for the game's
/// mouse pointer:
///
/// * Drag a finger: the pointer moves (relative movement, scaled by
///   `sensitivity`).
/// * Tap: a left click at the current pointer position. There is no separate
///   Click button.
///
/// The pointer position is stored in `GameInputRouter` as a normalized point
/// (0...1) inside this view, so the game layer can map it to the game window.
final class CursorTouchView: UIView {
    private let router: GameInputRouter
    /// Pointer speed multiplier for finger movement.
    var sensitivity: CGFloat = 1.6
    /// Called when the view size changes (full screen points).
    var onSizeChange: ((CGSize) -> Void)?
    private var lastReportedSize: CGSize = .zero
    private let tapMoveLimit: CGFloat = 10
    private let tapTimeLimit: TimeInterval = 0.45

    private weak var activeTouch: UITouch?
    private var lastPoint: CGPoint = .zero
    private var movedDistance: CGFloat = 0
    private var startTime: TimeInterval = 0
    private let pointerDot = UIView()
    private let pointerSide: CGFloat = 26

    init(router: GameInputRouter) {
        self.router = router
        super.init(frame: .zero)
        backgroundColor = .clear
        isOpaque = false
        isMultipleTouchEnabled = true
        pointerDot.isUserInteractionEnabled = false
        pointerDot.backgroundColor = UIColor(white: 1, alpha: 0.85)
        pointerDot.layer.borderWidth = 1.5
        pointerDot.layer.borderColor = UIColor.black.withAlphaComponent(0.85).cgColor
        pointerDot.isHidden = true
        addSubview(pointerDot)
    }

    required init?(coder: NSCoder) {
        fatalError("CursorTouchView is created in code only")
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        if bounds.width > 0, bounds.height > 0, bounds.size != lastReportedSize {
            lastReportedSize = bounds.size
            onSizeChange?(bounds.size)
        }
        placePointerDot()
    }

    private func placePointerDot() {
        let p = router.pointerPosition
        pointerDot.bounds = CGRect(x: 0, y: 0, width: pointerSide, height: pointerSide)
        pointerDot.center = CGPoint(x: p.x * bounds.width, y: p.y * bounds.height)
        pointerDot.layer.cornerRadius = pointerSide / 2
    }

    // MARK: Touches

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard activeTouch == nil, let touch = touches.first else { return }
        activeTouch = touch
        lastPoint = touch.location(in: self)
        movedDistance = 0
        startTime = CACurrentMediaTime()
        pointerDot.isHidden = false
        placePointerDot()
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = activeTouch, touches.contains(where: { $0 === touch }) else { return }
        let point = touch.location(in: self)
        let dx = point.x - lastPoint.x
        let dy = point.y - lastPoint.y
        lastPoint = point
        movedDistance += hypot(dx, dy)
        let width = max(1, bounds.width)
        let height = max(1, bounds.height)
        router.movePointer(dx: dx / width * sensitivity, dy: dy / height * sensitivity)
        placePointerDot()
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = activeTouch, touches.contains(where: { $0 === touch }) else { return }
        let elapsed = CACurrentMediaTime() - startTime
        let wasTap = movedDistance < tapMoveLimit && elapsed < tapTimeLimit
        activeTouch = nil
        pointerDot.isHidden = true
        if wasTap {
            router.click(.left)
        }
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = activeTouch, touches.contains(where: { $0 === touch }) else { return }
        activeTouch = nil
        movedDistance = 0
        pointerDot.isHidden = true
    }
}

/// SwiftUI wrapper for cursor mode. Place it below the button layer so the
/// on-screen keys still work while cursor mode is on.
struct CursorTouchRepresentable: UIViewRepresentable {
    let router: GameInputRouter
    let onSizeChange: ((CGSize) -> Void)?

    init(router: GameInputRouter, onSizeChange: ((CGSize) -> Void)? = nil) {
        self.router = router
        self.onSizeChange = onSizeChange
    }

    func makeUIView(context: Context) -> CursorTouchView {
        let view = CursorTouchView(router: router)
        view.onSizeChange = onSizeChange
        return view
    }

    func updateUIView(_ view: CursorTouchView, context: Context) {
        view.onSizeChange = onSizeChange
    }
}
