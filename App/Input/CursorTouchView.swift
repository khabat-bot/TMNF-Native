import SwiftUI
import UIKit

/// Cursor mode layer. The touch screen works as a trackpad for the game's
/// mouse pointer:
///
/// * Drag a finger: the pointer moves by the finger movement (relative,
///   same direction), scaled by `sensitivity`. The pointer never jumps to the
///   finger.
/// * Tap: a left click at the current pointer position. There is no separate
///   Click button.
/// * The pointer dot is always visible while cursor mode is on, at the
///   pointer position.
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

    private weak var activeTouch: UITouch?
    private var pad = CursorTouchpad()
    private let pointerDot = UIView()
    private let pointerSide: CGFloat = 26

    init(router: GameInputRouter) {
        self.router = router
        super.init(frame: .zero)
        backgroundColor = .clear
        isOpaque = false
        isMultipleTouchEnabled = true
        isUserInteractionEnabled = true
        pointerDot.isUserInteractionEnabled = false
        pointerDot.backgroundColor = UIColor(white: 1, alpha: 0.85)
        pointerDot.layer.borderWidth = 1.5
        pointerDot.layer.borderColor = UIColor.black.withAlphaComponent(0.85).cgColor
        pointerDot.isHidden = false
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

    /// Keeps the pointer dot at the router's pointer position. The dot is
    /// always visible in cursor mode, also between touches.
    func placePointerDot() {
        let p = router.pointerPosition
        pointerDot.isHidden = false
        pointerDot.bounds = CGRect(x: 0, y: 0, width: pointerSide, height: pointerSide)
        pointerDot.center = CGPoint(x: p.x * bounds.width, y: p.y * bounds.height)
        pointerDot.layer.cornerRadius = pointerSide / 2
    }

    // MARK: Touches

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard activeTouch == nil, let touch = touches.first else { return }
        activeTouch = touch
        pad.sensitivity = sensitivity
        pad.began(at: touch.location(in: self), time: CACurrentMediaTime())
        placePointerDot()
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = activeTouch, touches.contains(where: { $0 === touch }) else { return }
        guard let delta = pad.dragDelta(to: touch.location(in: self), in: bounds.size) else { return }
        router.movePointer(dx: delta.x, dy: delta.y)
        placePointerDot()
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = activeTouch, touches.contains(where: { $0 === touch }) else { return }
        let point = touch.location(in: self)
        let wasTap = pad.isTap(at: point, time: CACurrentMediaTime())
        pad.ended()
        activeTouch = nil
        if wasTap {
            router.click(.left)
        }
        placePointerDot()
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = activeTouch, touches.contains(where: { $0 === touch }) else { return }
        pad.ended()
        activeTouch = nil
        placePointerDot()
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
        view.placePointerDot()
    }
}
