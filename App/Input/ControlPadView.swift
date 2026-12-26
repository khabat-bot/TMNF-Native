import SwiftUI
import UIKit

/// One round key cap drawn inside `ControlPadView`. It does not handle touches
/// itself: the pad reads every finger and decides which cap is held.
final class KeyCapView: UIView {
    private let labelView = UILabel()

    override init(frame: CGRect) {
        super.init(frame: frame)
        isUserInteractionEnabled = false
        clipsToBounds = true
        labelView.textAlignment = .center
        labelView.textColor = .white
        labelView.adjustsFontSizeToFitWidth = true
        labelView.minimumScaleFactor = 0.4
        labelView.numberOfLines = 1
        labelView.isUserInteractionEnabled = false
        addSubview(labelView)
    }

    required init?(coder: NSCoder) {
        fatalError("KeyCapView is created in code only")
    }

    func configure(label: String, opacity: CGFloat, editing: Bool, selected: Bool, pressed: Bool) {
        labelView.text = label
        alpha = max(TouchControlLimits.minOpacity, min(TouchControlLimits.maxOpacity, opacity))
        if editing {
            backgroundColor = UIColor(white: 0.06, alpha: 0.72)
            layer.borderColor = selected
                ? UIColor(red: 1.0, green: 0.85, blue: 0.2, alpha: 1).cgColor
                : UIColor(white: 1, alpha: 0.85).cgColor
            layer.borderWidth = selected ? 2.5 : 2
        } else {
            backgroundColor = pressed
                ? UIColor(red: 0.48, green: 0.93, blue: 0.18, alpha: 0.62)
                : UIColor(white: 0.04, alpha: 0.42)
            layer.borderColor = UIColor(white: 1, alpha: 0.30).cgColor
            layer.borderWidth = 1.5
        }
    }

    func updateLayout() {
        layer.cornerRadius = bounds.width / 2
        layer.cornerCurve = .continuous
        labelView.frame = bounds
        let side = bounds.width
        let count = labelView.text?.count ?? 1
        let ratio: CGFloat
        if count <= 1 {
            ratio = 0.40
        } else if count <= 2 {
            ratio = 0.30
        } else if count <= 4 {
            ratio = 0.22
        } else {
            ratio = 0.17
        }
        labelView.font = .systemFont(ofSize: max(9, side * ratio), weight: .heavy)
    }
}

/// The on-screen button layer.
///
/// * Every finger is tracked by its `UITouch` identity, so several buttons can
///   be held at the same time (steer + gas + brake).
/// * A finger that slides from one button to another keeps holding: the old
///   key goes up and the new key goes down without lifting the finger.
/// * A finger that slides off all buttons keeps its last key until it lifts.
/// * In edit mode one finger drags a button to a new place; size and opacity
///   are changed from the edit bar.
final class ControlPadView: UIView {
    private let router: GameInputRouter
    weak var model: InputOverlayModel?

    private(set) var specs: [TouchButtonSpec] = []
    private(set) var isEditing = false
    private var selectedID: String?

    private var caps: [String: KeyCapView] = [:]
    private struct TouchHold {
        let specID: String
        let key: TmnfKey
    }
    private var touchHolds: [UITouch: TouchHold] = [:]
    private var pressedCounts: [String: Int] = [:]

    // Edit-mode drag state.
    private weak var dragTouch: UITouch?
    private var dragSpecID: String?
    private var dragLastPoint: CGPoint = .zero

    init(router: GameInputRouter) {
        self.router = router
        super.init(frame: .zero)
        backgroundColor = .clear
        isOpaque = false
        isMultipleTouchEnabled = true
        isUserInteractionEnabled = true
    }

    required init?(coder: NSCoder) {
        fatalError("ControlPadView is created in code only")
    }

    // MARK: Sync from the SwiftUI model

    func apply(specs newSpecs: [TouchButtonSpec], editing: Bool, selectedID: String?) {
        let specsChanged = newSpecs != specs
        let editChanged = editing != isEditing
        if editChanged {
            endAllTouches()
            dragTouch = nil
            dragSpecID = nil
        }
        specs = newSpecs
        isEditing = editing
        self.selectedID = selectedID
        if specsChanged || editChanged || caps.count != specs.count {
            syncCaps()
        } else {
            for spec in specs {
                caps[spec.id]?.configure(
                    label: spec.label,
                    opacity: spec.opacity,
                    editing: isEditing,
                    selected: spec.id == selectedID,
                    pressed: (pressedCounts[spec.id] ?? 0) > 0
                )
            }
        }
        setNeedsLayout()
    }

    private func syncCaps() {
        let ids = Set(specs.map { $0.id })
        let stale = caps.keys.filter { !ids.contains($0) }
        for id in stale {
            caps[id]?.removeFromSuperview()
            caps.removeValue(forKey: id)
            pressedCounts.removeValue(forKey: id)
        }
        for spec in specs where caps[spec.id] == nil {
            let cap = KeyCapView()
            addSubview(cap)
            caps[spec.id] = cap
        }
        for spec in specs {
            caps[spec.id]?.configure(
                label: spec.label,
                opacity: spec.opacity,
                editing: isEditing,
                selected: spec.id == selectedID,
                pressed: (pressedCounts[spec.id] ?? 0) > 0
            )
        }
        layoutCaps()
    }

    // MARK: Layout

    override func layoutSubviews() {
        super.layoutSubviews()
        layoutCaps()
    }

    private func layoutCaps() {
        let width = bounds.width
        let height = bounds.height
        guard width > 0, height > 0 else { return }
        for spec in specs {
            guard let cap = caps[spec.id] else { continue }
            let side = max(TouchControlLimits.minSide, min(TouchControlLimits.maxSide, spec.size * height))
            cap.bounds = CGRect(x: 0, y: 0, width: side, height: side)
            cap.center = CGPoint(
                x: min(width, max(0, spec.cx * width)),
                y: min(height, max(0, spec.cy * height))
            )
            cap.updateLayout()
        }
    }

    // MARK: Hit testing

    /// Play mode: only a point on or near a button belongs to this view, so
    /// empty areas pass touches to the cursor layer below. Edit mode: the whole
    /// layer takes touches for dragging.
    override func hitTest(_ point: CGPoint, with event: UIEvent?) -> UIView? {
        guard isUserInteractionEnabled, !isHidden, alpha > 0.01, !specs.isEmpty else { return nil }
        if isEditing { return self }
        guard let parent = superview else { return nil }
        let local = convert(point, from: parent)
        guard bounds.contains(local) else { return nil }
        return spec(at: local, margin: TouchControlLimits.touchSlop) != nil ? self : nil
    }

    private func spec(at point: CGPoint, margin: CGFloat) -> TouchButtonSpec? {
        var best: TouchButtonSpec?
        var bestArea: CGFloat = .greatestFiniteMagnitude
        let width = bounds.width
        let height = bounds.height
        for spec in specs {
            let side = max(TouchControlLimits.minSide, min(TouchControlLimits.maxSide, spec.size * height))
            let center = CGPoint(x: spec.cx * width, y: spec.cy * height)
            let radius = side / 2 + margin
            let dx = point.x - center.x
            let dy = point.y - center.y
            if dx * dx + dy * dy <= radius * radius {
                let area = side * side
                if area < bestArea {
                    bestArea = area
                    best = spec
                }
            }
        }
        return best
    }

    // MARK: Touch handling

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        if isEditing {
            handleEditBegan(touches)
            return
        }
        for touch in touches {
            guard touchHolds[touch] == nil else { continue }
            let point = touch.location(in: self)
            guard let hit = spec(at: point, margin: TouchControlLimits.touchSlop),
                  let key = hit.key else { continue }
            if hit.tapOnly || !router.isHoldable(key) {
                router.tap(key)
                continue
            }
            touchHolds[touch] = TouchHold(specID: hit.id, key: key)
            router.keyDown(key)
            setPressed(hit.id, delta: 1)
        }
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        if isEditing {
            handleEditMoved(touches)
            return
        }
        for touch in touches {
            guard let hold = touchHolds[touch] else { continue }
            let point = touch.location(in: self)
            // No button under the finger: keep the current key (hold through
            // sliding over a gap).
            guard let target = spec(at: point, margin: TouchControlLimits.touchSlop) else { continue }
            if target.tapOnly || target.id == hold.specID { continue }
            guard let newKey = target.key else { continue }
            // Slide from one button to another without lifting the finger.
            router.keyUp(hold.key)
            setPressed(hold.specID, delta: -1)
            touchHolds[touch] = TouchHold(specID: target.id, key: newKey)
            router.keyDown(newKey)
            setPressed(target.id, delta: 1)
        }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        if isEditing {
            handleEditEnded(touches)
            return
        }
        for touch in touches {
            releaseTouch(touch)
        }
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        if isEditing {
            handleEditEnded(touches)
            return
        }
        for touch in touches {
            releaseTouch(touch)
        }
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        if window == nil {
            endAllTouches()
        }
    }

    private func releaseTouch(_ touch: UITouch) {
        guard let hold = touchHolds.removeValue(forKey: touch) else { return }
        router.keyUp(hold.key)
        setPressed(hold.specID, delta: -1)
    }

    private func endAllTouches() {
        let holds = Array(touchHolds.values)
        touchHolds.removeAll()
        pressedCounts.removeAll()
        for hold in holds {
            router.keyUp(hold.key)
        }
        if !holds.isEmpty {
            refreshPressedLooks()
        }
    }

    private func setPressed(_ specID: String, delta: Int) {
        let next = max(0, (pressedCounts[specID] ?? 0) + delta)
        if next == 0 {
            pressedCounts.removeValue(forKey: specID)
        } else {
            pressedCounts[specID] = next
        }
        if let spec = specs.first(where: { $0.id == specID }) {
            caps[specID]?.configure(
                label: spec.label,
                opacity: spec.opacity,
                editing: isEditing,
                selected: specID == selectedID,
                pressed: next > 0
            )
        }
    }

    private func refreshPressedLooks() {
        for spec in specs {
            caps[spec.id]?.configure(
                label: spec.label,
                opacity: spec.opacity,
                editing: isEditing,
                selected: spec.id == selectedID,
                pressed: (pressedCounts[spec.id] ?? 0) > 0
            )
        }
    }

    // MARK: Edit mode

    private func handleEditBegan(_ touches: Set<UITouch>) {
        guard dragTouch == nil, let touch = touches.first else { return }
        let point = touch.location(in: self)
        if let hit = spec(at: point, margin: 0) {
            dragTouch = touch
            dragSpecID = hit.id
            dragLastPoint = point
            model?.selectedID = hit.id
            selectedID = hit.id
            refreshEditLooks()
        } else {
            model?.selectedID = nil
            selectedID = nil
            refreshEditLooks()
        }
    }

    private func handleEditMoved(_ touches: Set<UITouch>) {
        guard let touch = dragTouch, touches.contains(where: { $0 === touch }),
              let id = dragSpecID,
              let index = specs.firstIndex(where: { $0.id == id }) else { return }
        let point = touch.location(in: self)
        let width = max(1, bounds.width)
        let height = max(1, bounds.height)
        let dx = point.x - dragLastPoint.x
        let dy = point.y - dragLastPoint.y
        dragLastPoint = point
        specs[index].cx = min(1, max(0, specs[index].cx + dx / width))
        specs[index].cy = min(1, max(0, specs[index].cy + dy / height))
        model?.replaceSpecsFromPad(specs)
        layoutCaps()
    }

    private func handleEditEnded(_ touches: Set<UITouch>) {
        guard let touch = dragTouch, touches.contains(where: { $0 === touch }) else { return }
        dragTouch = nil
        dragSpecID = nil
        model?.replaceSpecsFromPad(specs)
        model?.save()
    }

    private func refreshEditLooks() {
        for spec in specs {
            caps[spec.id]?.configure(
                label: spec.label,
                opacity: spec.opacity,
                editing: true,
                selected: spec.id == selectedID,
                pressed: false
            )
        }
    }
}

/// SwiftUI wrapper that puts `ControlPadView` over the game view.
struct ControlPadRepresentable: UIViewRepresentable {
    @ObservedObject var model: InputOverlayModel
    let router: GameInputRouter

    func makeUIView(context: Context) -> ControlPadView {
        let view = ControlPadView(router: router)
        view.model = model
        return view
    }

    func updateUIView(_ view: ControlPadView, context: Context) {
        view.model = model
        view.apply(specs: model.specs, editing: model.editing, selectedID: model.selectedID)
    }
}
