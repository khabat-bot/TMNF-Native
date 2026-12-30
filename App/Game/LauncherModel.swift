import Foundation

// 0.16.71: launcher panel model.
//
// The TMNF launcher is an MFC dialog application. The C Win32 layer keeps its
// dialogs, controls and item lists alive and exports a JSON snapshot; this file
// decodes that snapshot and turns a dialog's Win32 controls into a native form
// the game screen can display and send taps/values back to the launcher.

struct LauncherSnapshot: Decodable, Equatable {
    let dialogs: [LauncherDialog]

    /// The topmost visible top-level dialog (child dialogs are tab pages).
    var activeDialog: LauncherDialog? {
        dialogs
            .filter { $0.child == 0 }
            .max { $0.hwnd < $1.hwnd }
    }
}

struct LauncherDialog: Decodable, Equatable {
    let hwnd: UInt32
    let parent: UInt32
    let title: String
    let child: Int
    let style: UInt32?
    let x: Int
    let y: Int
    let w: Int
    let h: Int
    let controls: [LauncherControl]

    var styleValue: UInt32 { style ?? 0 }
}

struct LauncherControl: Decodable, Equatable {
    let hwnd: UInt32
    let id: Int
    let kind: String
    let cls: String
    let style: UInt32?
    let text: String
    let x: Int
    let y: Int
    let w: Int
    let h: Int
    let enabled: Int
    let checked: Int
    let password: Int
    let sel: Int
    let track: Int
    let min: Int
    let max: Int
    let items: [String]

    var isEnabled: Bool { enabled != 0 }
    var isChecked: Bool { checked != 0 }
    var isPassword: Bool { password != 0 }
    var styleValue: UInt32 { style ?? 0 }
    /// BS_DEFPUSHBUTTON marks the dialog's default action button.
    var isDefaultButton: Bool { kind == "button" && (styleValue & 0x0F) == 1 }
    /// Static text alignment (SS_LEFT = 0, SS_CENTER = 1, SS_RIGHT = 2).
    var staticAlignment: Int { Int(styleValue & 0x03) }
    /// Edit text alignment (ES_LEFT = 0, ES_CENTER = 1, ES_RIGHT = 2).
    var editAlignment: Int { Int(styleValue & 0x03) }
}

struct LauncherForm: Equatable {
    struct Field: Identifiable, Equatable {
        let control: LauncherControl
        let label: String
        let suffix: String?
        var id: UInt32 { control.hwnd }
    }

    struct Toggle: Identifiable, Equatable {
        let control: LauncherControl
        let label: String
        var id: UInt32 { control.hwnd }
    }

    struct Slider: Identifiable, Equatable {
        let control: LauncherControl
        let label: String
        var id: UInt32 { control.hwnd }
    }

    struct Note: Identifiable, Equatable {
        let id: String
        let text: String
    }

    enum Item: Equatable, Identifiable {
        case toggle(Toggle)
        case field(Field)
        case slider(Slider)
        case note(Note)
        case progress(Field)

        var id: String {
            switch self {
            case .toggle(let item): return "toggle-\(item.control.hwnd)"
            case .field(let item): return "field-\(item.control.hwnd)"
            case .slider(let item): return "slider-\(item.control.hwnd)"
            case .note(let item): return item.id
            case .progress(let item): return "progress-\(item.control.hwnd)"
            }
        }
    }

    struct Section: Identifiable, Equatable {
        let id: String
        let title: String?
        let items: [Item]
    }

    struct Tab: Identifiable, Equatable {
        let control: LauncherControl
        let titles: [String]
        let selectedIndex: Int
        var id: UInt32 { control.hwnd }
    }

    let dialogHWND: UInt32
    let title: String
    let tabs: [Tab]
    let sections: [Section]
    let buttons: [LauncherControl]

    /// Builds the form for the snapshot's active dialog. Child dialogs shown by
    /// the launcher are tab pages (or nested pages) and are merged into the
    /// active dialog's sections.
    static func build(from snapshot: LauncherSnapshot, dialog: LauncherDialog) -> LauncherForm {
        let tabControls = dialog.controls.filter { $0.kind == "tab" }
        let tabHWNDs = Set(tabControls.map(\.hwnd))
        let tabs = tabControls.map { control in
            Tab(control: control,
                titles: control.items,
                selectedIndex: control.sel >= 0 && control.sel < control.items.count ? control.sel : 0)
        }

        var sections: [Section] = []
        let own = dialog.controls.filter { $0.kind != "tab" }
        if let section = buildSection(id: "dialog-\(dialog.hwnd)", title: nil, controls: own) {
            sections.append(section)
        }

        let childDialogs = snapshot.dialogs.filter { child in
            guard child.child != 0, child.hwnd != dialog.hwnd else { return false }
            return isChild(child, of: dialog, snapshot: snapshot, tabHWNDs: tabHWNDs)
        }
        for (index, child) in childDialogs.enumerated() {
            let selectedTitle = tabs.first.flatMap { tab -> String? in
                guard tab.selectedIndex >= 0, tab.selectedIndex < tab.titles.count else { return nil }
                let title = tab.titles[tab.selectedIndex].trimmingCharacters(in: .whitespacesAndNewlines)
                return title.isEmpty ? nil : title
            }
            let title = selectedTitle ?? (child.title.isEmpty ? nil : child.title)
            if let section = buildSection(id: "page-\(child.hwnd)-\(index)", title: title, controls: child.controls) {
                sections.append(section)
            }
        }

        let ownButtons = dialog.controls.filter { $0.kind == "button" }
        let pageButtons = childDialogs.flatMap(\.controls).filter { $0.kind == "button" }
        let buttons = (ownButtons + pageButtons)
            .sorted { ($0.y, $0.x) < ($1.y, $1.x) }

        let title = dialog.title.trimmingCharacters(in: .whitespacesAndNewlines)
        return LauncherForm(dialogHWND: dialog.hwnd,
                            title: title.isEmpty ? "TrackMania Launcher" : title,
                            tabs: tabs,
                            sections: sections,
                            buttons: buttons)
    }

    private static func isChild(_ child: LauncherDialog, of dialog: LauncherDialog,
                                snapshot: LauncherSnapshot, tabHWNDs: Set<UInt32>) -> Bool {
        if tabHWNDs.contains(child.parent) || child.parent == dialog.hwnd { return true }
        // Nested child pages (a page inside a page) chain up through parents.
        var parent = child.parent
        for _ in 0..<8 {
            if parent == 0 { return false }
            if parent == dialog.hwnd || tabHWNDs.contains(parent) { return true }
            guard let next = snapshot.dialogs.first(where: { $0.hwnd == parent }) else { return false }
            parent = next.parent
        }
        return false
    }

    private static func sameRow(_ a: LauncherControl, _ b: LauncherControl) -> Bool {
        let aTop = a.y
        let bTop = b.y
        if abs(aTop - bTop) <= 18 { return true }
        let aBottom = a.y + min(max(a.h, 20), 44)
        let bBottom = b.y + min(max(b.h, 20), 44)
        return min(aBottom, bBottom) - max(aTop, bTop) >= 6
    }

    private static func buildSection(id: String, title: String?, controls: [LauncherControl]) -> Section? {
        let labels = controls.filter {
            $0.kind == "label" && !$0.text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        }
        var used: Set<UInt32> = []
        var entries: [(sortY: Int, sortX: Int, item: Item)] = []

        let interactive = controls.filter {
            ["checkbox", "radio", "combo", "edit", "list", "trackbar", "progress"].contains($0.kind)
        }.sorted { ($0.y, $0.x) < ($1.y, $1.x) }

        for control in interactive {
            switch control.kind {
            case "checkbox", "radio":
                var best: LauncherControl?
                var bestScore = Int.max
                for label in labels where !used.contains(label.hwnd) && sameRow(label, control) {
                    let score = horizontalDistance(label, control)
                    if score < bestScore {
                        bestScore = score
                        best = label
                    }
                }
                let fallback = control.text.trimmingCharacters(in: .whitespacesAndNewlines)
                let labelText: String
                if let best {
                    used.insert(best.hwnd)
                    labelText = best.text
                } else {
                    labelText = fallback
                }
                entries.append((control.y, control.x,
                                .toggle(Toggle(control: control, label: labelText))))
            case "combo", "edit", "list":
                var leftLabel: LauncherControl?
                var leftGap = Int.max
                for label in labels where !used.contains(label.hwnd) && sameRow(label, control) {
                    let labelRight = label.x + label.w
                    if label.x < control.x || labelRight <= control.x + 16 {
                        let gap = max(0, control.x - labelRight)
                        if gap < leftGap {
                            leftGap = gap
                            leftLabel = label
                        }
                    }
                }
                var rightSuffix: LauncherControl?
                if let leftLabel {
                    used.insert(leftLabel.hwnd)
                    var suffixGap = Int.max
                    var candidate: LauncherControl?
                    for label in labels where !used.contains(label.hwnd) && sameRow(label, control) {
                        let controlRight = control.x + control.w
                        if label.x >= controlRight - 16 {
                            let gap = max(0, label.x - controlRight)
                            if gap < suffixGap {
                                suffixGap = gap
                                candidate = label
                            }
                        }
                    }
                    if let candidate {
                        used.insert(candidate.hwnd)
                        rightSuffix = candidate
                    }
                    let labelText = leftLabel.text
                    let suffixText = rightSuffix?.text.trimmingCharacters(in: .whitespacesAndNewlines)
                    entries.append((control.y, control.x,
                                    .field(Field(control: control, label: labelText,
                                                 suffix: suffixText?.isEmpty == false ? suffixText : nil))))
                } else {
                    var rightLabel: LauncherControl?
                    var rightGap = Int.max
                    for label in labels where !used.contains(label.hwnd) && sameRow(label, control) {
                        if label.x >= control.x + control.w - 16 {
                            let gap = max(0, label.x - (control.x + control.w))
                            if gap < rightGap {
                                rightGap = gap
                                rightLabel = label
                            }
                        }
                    }
                    if let rightLabel { used.insert(rightLabel.hwnd) }
                    let labelText = rightLabel?.text ?? control.text.trimmingCharacters(in: .whitespacesAndNewlines)
                    entries.append((control.y, control.x,
                                    .field(Field(control: control, label: labelText, suffix: nil))))
                }
            case "trackbar":
                let label = pairedLeftLabel(control, labels: labels, used: &used)
                entries.append((control.y, control.x,
                                .slider(Slider(control: control, label: label))))
            case "progress":
                let label = pairedLeftLabel(control, labels: labels, used: &used)
                entries.append((control.y, control.x,
                                .progress(Field(control: control, label: label, suffix: nil))))
            default:
                break
            }
        }

        for label in labels where !used.contains(label.hwnd) {
            let text = label.text.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !text.isEmpty else { continue }
            entries.append((label.y, label.x, .note(Note(id: "note-\(label.hwnd)", text: text))))
        }

        guard !entries.isEmpty else { return nil }
        entries.sort { ($0.sortY, $0.sortX) < ($1.sortY, $1.sortX) }
        return Section(id: id, title: title, items: entries.map(\.item))
    }

    private static func horizontalDistance(_ label: LauncherControl, _ control: LauncherControl) -> Int {
        let labelRight = label.x + label.w
        let controlRight = control.x + control.w
        if labelRight <= control.x { return control.x - labelRight }
        if controlRight <= label.x { return label.x - controlRight }
        return 0
    }

    private static func pairedLeftLabel(_ control: LauncherControl, labels: [LauncherControl],
                                        used: inout Set<UInt32>) -> String {
        var best: LauncherControl?
        var bestGap = Int.max
        for label in labels where !used.contains(label.hwnd) && sameRow(label, control) {
            let gap = horizontalDistance(label, control)
            if gap < bestGap {
                bestGap = gap
                best = label
            }
        }
        if let best {
            used.insert(best.hwnd)
            return best.text
        }
        return control.text.trimmingCharacters(in: .whitespacesAndNewlines)
    }
}
