import Foundation
import SwiftUI

/// The control editor has exactly one floating panel.
enum EditorPanelMetrics {
    static let viewCount = 1
    static let panelSize = CGSize(width: 320, height: 240)
    static let maxPanelWidth: CGFloat = 330
}

/// Drag math for movable chrome and the editor panel.
enum EditorDrag {
    /// New normalized center from a drag translation: start center plus the
    /// finger delta. Zero translation returns the start center exactly, so a
    /// drag never jumps or teleports to the finger.
    static func center(start: NormalizedPoint, translation: CGSize, in area: CGSize) -> NormalizedPoint {
        guard area.width > 0, area.height > 0 else { return start.clamped() }
        return NormalizedPoint(
            x: start.x + translation.width / area.width,
            y: start.y + translation.height / area.height
        ).clamped()
    }

    /// Keeps a moved view fully inside the area.
    static func clamped(_ center: NormalizedPoint, size: CGSize, in area: CGSize) -> NormalizedPoint {
        guard area.width > 0, area.height > 0, size.width > 0, size.height > 0 else {
            return center.clamped()
        }
        let halfW = size.width / 2 / area.width
        let halfH = size.height / 2 / area.height
        return NormalizedPoint(
            x: min(1 - halfW, max(halfW, center.x)),
            y: min(1 - halfH, max(halfH, center.y))
        )
    }
}

/// Actions that must ask for confirmation before they run.
enum EditorAction: Equatable {
    case reset
    case exit
    case save

    var title: String {
        switch self {
        case .reset: return "Reset the control layout?"
        case .exit: return "Discard your changes?"
        case .save: return "Save the control layout?"
        }
    }

    var message: String {
        switch self {
        case .reset: return "Every button and key goes back to its default place and size."
        case .exit: return "Your changes in this editor will be lost."
        case .save: return "The new layout will be used in the game."
        }
    }

    var confirmTitle: String {
        switch self {
        case .reset: return "Reset"
        case .exit: return "Discard"
        case .save: return "Save"
        }
    }
}

/// Small gate so Reset, Exit and Save never act until the user confirms.
/// A request only records the pending action; nothing happens until
/// `confirm()` returns it, and `cancel()` leaves the editor as it was.
@MainActor
final class EditorActionGate: ObservableObject {
    @Published private(set) var pending: EditorAction?

    var isPresenting: Bool { pending != nil }

    func request(_ action: EditorAction) {
        pending = action
    }

    @discardableResult
    func confirm() -> EditorAction? {
        let action = pending
        pending = nil
        return action
    }

    func cancel() {
        pending = nil
    }
}
