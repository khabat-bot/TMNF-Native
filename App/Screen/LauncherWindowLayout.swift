import CoreGraphics
import UIKit

// 0.16.72: geometry for the real launcher window.
//
// The TMNF launcher is a classic Win32/MFC dialog (the Windows launcher the
// game ships with). The C Win32 layer exports its dialogs and controls as a
// snapshot in real 96-dpi dialog pixels; this file turns the active dialog
// into a laid-out window with a client area, title bar, tab pages and child
// pages, and answers hit tests for taps on the rendered window.

enum LauncherMetrics {
    static let border: CGFloat = 1
    static let titleBarHeight: CGFloat = 22
    static let closeWidth: CGFloat = 19
    static let closeHeight: CGFloat = 17
    static let tabRowHeight: CGFloat = 22
    static let tabMinWidth: CGFloat = 38
    static let tabPadding: CGFloat = 14
    static let tabGap: CGFloat = 1
    static let comboFieldHeight: CGFloat = 20
    static let comboArrowWidth: CGFloat = 19
    static let listRowHeight: CGFloat = 15
    static let sliderThumbWidth: CGFloat = 11
    static let checkBoxSize: CGFloat = 14

    static let font: UIFont = {
        if let tahoma = UIFont(name: "Tahoma", size: 11) { return tahoma }
        return UIFont.systemFont(ofSize: 11)
    }()
    static let boldFont: UIFont = {
        if let tahoma = UIFont(name: "Tahoma-Bold", size: 11) { return tahoma }
        return UIFont.boldSystemFont(ofSize: 11)
    }()
    static let titleFont: UIFont = {
        if let tahoma = UIFont(name: "Tahoma-Bold", size: 11) { return tahoma }
        return UIFont.boldSystemFont(ofSize: 11)
    }()

    static func textWidth(_ text: String, font: UIFont = LauncherMetrics.font) -> CGFloat {
        guard !text.isEmpty else { return 0 }
        return ceil((text as NSString).size(withAttributes: [.font: font]).width)
    }
}

struct LauncherPlacedControl: Identifiable {
    let control: LauncherControl
    /// Rect in the rendered window's coordinates, including the frame/title bar.
    let rect: CGRect
    var id: UInt32 { control.hwnd }
}

struct LauncherTabLayout {
    let control: LauncherControl
    let rect: CGRect
    let tabRects: [CGRect]
    let selectedIndex: Int
    let paneRect: CGRect

    func tabIndex(at windowPoint: CGPoint) -> Int? {
        for (index, rect) in tabRects.enumerated() where rect.contains(windowPoint) {
            return index
        }
        return nil
    }
}

struct LauncherPageLayout {
    let dialog: LauncherDialog
    let tabHWND: UInt32
    let clipRect: CGRect
    let controls: [LauncherPlacedControl]
}

struct LauncherWindowLayout {
    let dialog: LauncherDialog
    let clientSize: CGSize
    let windowSize: CGSize
    let clientOrigin: CGPoint
    let closeRect: CGRect
    let closeButton: LauncherControl?
    let controls: [LauncherPlacedControl]
    let tabs: [LauncherTabLayout]
    let pages: [LauncherPageLayout]
    let byHWND: [UInt32: LauncherPlacedControl]

    init(snapshot: LauncherSnapshot, dialog: LauncherDialog) {
        self.dialog = dialog
        let clientW = max(CGFloat(dialog.w), 1)
        let clientH = max(CGFloat(dialog.h), 1)
        clientSize = CGSize(width: clientW, height: clientH)
        let width = clientW + LauncherMetrics.border * 2
        let height = clientH + LauncherMetrics.titleBarHeight + LauncherMetrics.border * 2
        windowSize = CGSize(width: width, height: height)
        clientOrigin = CGPoint(x: LauncherMetrics.border,
                               y: LauncherMetrics.border + LauncherMetrics.titleBarHeight)

        let origin = clientOrigin
        var own: [LauncherPlacedControl] = []
        own.reserveCapacity(dialog.controls.count)
        for control in dialog.controls {
            let rect = CGRect(x: origin.x + CGFloat(control.x),
                              y: origin.y + CGFloat(control.y),
                              width: max(CGFloat(control.w), 0),
                              height: max(CGFloat(control.h), 0))
            own.append(LauncherPlacedControl(control: control, rect: rect))
        }
        controls = own

        var map: [UInt32: LauncherPlacedControl] = [:]
        for placed in own { map[placed.control.hwnd] = placed }
        byHWND = map

        var tabLayouts: [LauncherTabLayout] = []
        for placed in own where placed.control.kind == "tab" {
            tabLayouts.append(Self.makeTabLayout(placed.control, rect: placed.rect))
        }
        tabs = tabLayouts

        var pageLayouts: [LauncherPageLayout] = []
        for tab in tabLayouts {
            let pageOrigin = tab.paneRect.origin
            let children = snapshot.dialogs.filter { child in
                child.child != 0 && child.hwnd != dialog.hwnd && child.parent == tab.control.hwnd
            }
            for child in children {
                var pageControls: [LauncherPlacedControl] = []
                for control in child.controls {
                    let rect = CGRect(x: pageOrigin.x + CGFloat(control.x),
                                      y: pageOrigin.y + CGFloat(control.y),
                                      width: max(CGFloat(control.w), 0),
                                      height: max(CGFloat(control.h), 0))
                    pageControls.append(LauncherPlacedControl(control: control, rect: rect))
                }
                pageLayouts.append(LauncherPageLayout(dialog: child,
                                                      tabHWND: tab.control.hwnd,
                                                      clipRect: tab.paneRect,
                                                      controls: pageControls))
            }
        }
        pages = pageLayouts

        let closeRect = CGRect(x: width - LauncherMetrics.border - LauncherMetrics.closeWidth - 3,
                               y: LauncherMetrics.border + (LauncherMetrics.titleBarHeight - LauncherMetrics.closeHeight) / 2,
                               width: LauncherMetrics.closeWidth,
                               height: LauncherMetrics.closeHeight)
        self.closeRect = closeRect
        // The title bar close button acts like Cancel (ID 2), or the default
        // action (ID 1) on dialogs that only have an OK button.
        closeButton = dialog.controls.first { $0.kind == "button" && $0.id == 2 }
            ?? dialog.controls.first { $0.kind == "button" && $0.id == 1 }
    }

    private static func makeTabLayout(_ control: LauncherControl, rect: CGRect) -> LauncherTabLayout {
        let titles = control.items
        var rects: [CGRect] = []
        var x = rect.minX + 2
        let y = rect.minY + 2
        for title in titles {
            let text = title.isEmpty ? "Tab" : title
            let width = max(LauncherMetrics.tabMinWidth,
                            LauncherMetrics.textWidth(text) + LauncherMetrics.tabPadding)
            rects.append(CGRect(x: x, y: y, width: width, height: LauncherMetrics.tabRowHeight))
            x += width + LauncherMetrics.tabGap
        }
        if rects.isEmpty {
            rects.append(CGRect(x: rect.minX + 2, y: y, width: LauncherMetrics.tabMinWidth,
                                height: LauncherMetrics.tabRowHeight))
        }
        let selected: Int
        if control.sel >= 0 && control.sel < rects.count { selected = control.sel } else { selected = 0 }
        let headerBottom = y + LauncherMetrics.tabRowHeight
        let pane = CGRect(x: rect.minX + 2,
                          y: headerBottom,
                          width: max(rect.width - 4, 0),
                          height: max(rect.maxY - headerBottom - 2, 0))
        return LauncherTabLayout(control: control, rect: rect, tabRects: rects,
                                 selectedIndex: selected, paneRect: pane)
    }

    /// The dialog's collapsed combo-box field rect (the rest of the template
    /// rect is the dropped list height).
    func comboFieldRect(_ rect: CGRect) -> CGRect {
        let height = max(min(rect.height, LauncherMetrics.comboFieldHeight), 0)
        return CGRect(x: rect.minX, y: rect.minY, width: rect.width, height: height)
    }

    /// Topmost interactive control at a point in window coordinates.
    func interactiveControl(at windowPoint: CGPoint) -> LauncherPlacedControl? {
        if closeRect.contains(windowPoint) { return nil }
        for page in pages where page.clipRect.contains(windowPoint) {
            if let hit = Self.hitTest(page.controls, at: windowPoint) { return hit }
        }
        return Self.hitTest(controls, at: windowPoint)
    }

    func tabIndex(at windowPoint: CGPoint) -> (LauncherTabLayout, Int)? {
        for tab in tabs {
            if let index = tab.tabIndex(at: windowPoint) { return (tab, index) }
        }
        return nil
    }

    func placedControl(hwnd: UInt32) -> LauncherPlacedControl? {
        if let own = byHWND[hwnd] { return own }
        for page in pages {
            if let placed = page.controls.first(where: { $0.control.hwnd == hwnd }) {
                return placed
            }
        }
        return nil
    }

    private static func hitTest(_ placed: [LauncherPlacedControl], at point: CGPoint) -> LauncherPlacedControl? {
        var best: LauncherPlacedControl?
        var bestArea = CGFloat.greatestFiniteMagnitude
        for item in placed {
            let kind = item.control.kind
            guard kind == "button" || kind == "checkbox" || kind == "radio" ||
                  kind == "combo" || kind == "edit" || kind == "list" ||
                  kind == "trackbar" else { continue }
            let rect = kind == "combo" ? comboFieldRectStatic(item.rect) : item.rect
            guard rect.contains(point) else { continue }
            let area = rect.width * rect.height
            if area < bestArea {
                bestArea = area
                best = item
            }
        }
        return best
    }

    private static func comboFieldRectStatic(_ rect: CGRect) -> CGRect {
        let height = max(min(rect.height, LauncherMetrics.comboFieldHeight), 0)
        return CGRect(x: rect.minX, y: rect.minY, width: rect.width, height: height)
    }

    /// Label paired with a control (from the native form pairing rules), for
    /// the keyboard entry bar and accessibility.
    func label(for control: LauncherControl) -> String? {
        let form = LauncherForm.build(from: LauncherSnapshot(dialogs: [dialog] +
            pages.map(\.dialog)), dialog: dialog)
        for section in form.sections {
            for item in section.items {
                switch item {
                case .toggle(let toggle) where toggle.control.hwnd == control.hwnd:
                    return toggle.label
                case .field(let field) where field.control.hwnd == control.hwnd:
                    return field.label
                case .slider(let slider) where slider.control.hwnd == control.hwnd:
                    return slider.label
                default:
                    break
                }
            }
        }
        return nil
    }
}

struct LauncherCanvasTransform {
    let windowSize: CGSize
    let scale: CGFloat
    let origin: CGPoint

    init(available: CGSize, windowSize: CGSize, margin: CGFloat = 8) {
        self.windowSize = windowSize
        let w = max(available.width - margin * 2, 1)
        let h = max(available.height - margin * 2, 1)
        let s = min(w / max(windowSize.width, 1), h / max(windowSize.height, 1))
        scale = max(s, 0.01)
        let shown = CGSize(width: windowSize.width * scale, height: windowSize.height * scale)
        origin = CGPoint(x: (available.width - shown.width) / 2,
                         y: (available.height - shown.height) / 2)
    }

    func viewPoint(for logical: CGPoint) -> CGPoint {
        CGPoint(x: origin.x + logical.x * scale, y: origin.y + logical.y * scale)
    }

    func logicalPoint(for viewPoint: CGPoint) -> CGPoint {
        CGPoint(x: (viewPoint.x - origin.x) / scale, y: (viewPoint.y - origin.y) / scale)
    }

    func viewRect(for logical: CGRect) -> CGRect {
        CGRect(x: origin.x + logical.minX * scale,
               y: origin.y + logical.minY * scale,
               width: logical.width * scale,
               height: logical.height * scale)
    }
}
