import UIKit

// 0.16.72: draws the TMNF launcher's active Win32 dialog as the classic
// Windows window the launcher ships with: title bar, dialog face, the
// launcher's own bitmap logo, static text, buttons, check boxes, combo boxes,
// edits, tabs and property pages. All geometry comes from the C dialog
// snapshot (real 96-dpi dialog pixels); the launcher's own MFC code still
// handles every action through the Win32 messages the view sends.

enum LauncherWindowRenderer {
    private static let face = UIColor(white: 0.941, alpha: 1)
    private static let field = UIColor.white
    private static let fieldDisabled = UIColor(white: 0.941, alpha: 1)
    private static let textColor = UIColor.black
    private static let disabledText = UIColor(white: 0.45, alpha: 1)
    private static let highlight = UIColor.white
    private static let shadow = UIColor(white: 0.36, alpha: 1)
    private static let midShadow = UIColor(white: 0.56, alpha: 1)
    private static let frame = UIColor(white: 0.23, alpha: 1)
    private static let titleTop = UIColor(red: 0.03, green: 0.19, blue: 0.52, alpha: 1)
    private static let titleBottom = UIColor(red: 0.20, green: 0.47, blue: 0.82, alpha: 1)
    private static let titleText = UIColor.white
    private static let closeRed = UIColor(red: 0.84, green: 0.20, blue: 0.16, alpha: 1)
    private static let closeRedDark = UIColor(red: 0.55, green: 0.08, blue: 0.06, alpha: 1)
    private static let accent = UIColor(red: 0.12, green: 0.38, blue: 0.78, alpha: 1)

    static func render(layout: LauncherWindowLayout,
                       onImage: (LauncherControl) -> UIImage?,
                       focusedEdit: (hwnd: UInt32, text: String)? = nil,
                       trackOverride: (hwnd: UInt32, value: Int)? = nil) -> UIImage {
        let format = UIGraphicsImageRendererFormat()
        format.scale = 2
        format.opaque = true
        let renderer = UIGraphicsImageRenderer(size: layout.windowSize, format: format)
        return renderer.image { context in
            let cg = context.cgContext
            drawWindowChrome(cg, layout: layout)
            let client = CGRect(origin: layout.clientOrigin, size: layout.clientSize)
            cg.saveGState()
            cg.clip(to: client)
            fill(cg, client, face)
            var imageCache: [UInt32: UIImage?] = [:]
            drawControls(cg, layout.controls,
                         layout: layout,
                         onImage: onImage,
                         imageCache: &imageCache,
                         focusedEdit: focusedEdit,
                         trackOverride: trackOverride)
            drawTabs(cg, layout: layout,
                     onImage: onImage,
                     imageCache: &imageCache,
                     focusedEdit: focusedEdit,
                     trackOverride: trackOverride)
            cg.restoreGState()
        }
    }

    // MARK: Window frame and title bar

    private static func drawWindowChrome(_ cg: CGContext, layout: LauncherWindowLayout) {
        let bounds = CGRect(origin: .zero, size: layout.windowSize)
        fill(cg, bounds, frame)
        let b = LauncherMetrics.border
        let titleRect = CGRect(x: b, y: b,
                               width: max(layout.windowSize.width - b * 2, 0),
                               height: LauncherMetrics.titleBarHeight)
        let colors = [titleTop.cgColor, titleBottom.cgColor] as CFArray
        let locations: [CGFloat] = [0, 1]
        if let gradient = CGGradient(colorsSpace: CGColorSpaceCreateDeviceRGB(),
                                     colors: colors, locations: locations) {
            cg.saveGState()
            cg.clip(to: titleRect)
            cg.drawLinearGradient(gradient,
                                  start: CGPoint(x: 0, y: titleRect.minY),
                                  end: CGPoint(x: 0, y: titleRect.maxY),
                                  options: [])
            cg.restoreGState()
        } else {
            fill(cg, titleRect, titleBottom)
        }
        let title = layout.dialog.title.trimmingCharacters(in: .whitespacesAndNewlines)
        let shownTitle = title.isEmpty ? "TrackMania Launcher" : title
        let closeReserve = layout.closeButton != nil
            ? LauncherMetrics.closeWidth + 8 : 6
        let textRect = CGRect(x: titleRect.minX + 6, y: titleRect.minY,
                              width: max(titleRect.width - closeReserve - 8, 10),
                              height: titleRect.height)
        drawText(cg, displayText(shownTitle), in: textRect,
                 font: LauncherMetrics.titleFont, color: titleText,
                 alignment: .left, clip: true)
        if layout.closeButton != nil {
            let r = layout.closeRect
            fill(cg, r, closeRedDark)
            fill(cg, r.insetBy(dx: 1, dy: 1), closeRed)
            let x1 = CGPoint(x: r.minX + 5, y: r.minY + 4)
            let x2 = CGPoint(x: r.maxX - 5, y: r.maxY - 4)
            let y1 = CGPoint(x: r.minX + 5, y: r.maxY - 4)
            let y2 = CGPoint(x: r.maxX - 5, y: r.minY + 4)
            strokeLine(cg, x1, x2, UIColor.white, width: 1.5)
            strokeLine(cg, y1, y2, UIColor.white, width: 1.5)
        }
    }

    // MARK: Controls

    private static func drawControls(_ cg: CGContext,
                                     _ controls: [LauncherPlacedControl],
                                     layout: LauncherWindowLayout,
                                     onImage: (LauncherControl) -> UIImage?,
                                     imageCache: inout [UInt32: UIImage?],
                                     focusedEdit: (hwnd: UInt32, text: String)?,
                                     trackOverride: (hwnd: UInt32, value: Int)?) {
        // Background image and group boxes first, then labels and interactive
        // controls, so the Win32 z-order looks right in every dialog.
        for item in controls where item.control.kind == "image" {
            drawImage(cg, item, onImage: onImage, imageCache: &imageCache)
        }
        for item in controls where item.control.kind == "group" {
            drawGroupBox(cg, item.control, in: item.rect)
        }
        for item in controls where item.control.kind == "separator" {
            drawSeparator(cg, item.control, in: item.rect)
        }
        for item in controls where item.control.kind == "label" {
            drawStatic(cg, item.control, in: item.rect)
        }
        for item in controls where item.control.kind == "button" {
            drawButton(cg, item.control, in: item.rect)
        }
        for item in controls {
            switch item.control.kind {
            case "checkbox", "radio":
                drawCheck(cg, item.control, in: item.rect)
            case "edit":
                drawEdit(cg, item.control, in: item.rect,
                         focusedText: focusedEdit?.hwnd == item.control.hwnd
                            ? focusedEdit?.text : nil,
                         focused: focusedEdit?.hwnd == item.control.hwnd)
            case "combo":
                drawCombo(cg, item.control, in: item.rect, layout: layout)
            case "trackbar":
                let value = trackOverride?.hwnd == item.control.hwnd
                    ? trackOverride?.value ?? item.control.track
                    : item.control.track
                drawTrackbar(cg, item.control, in: item.rect, value: value)
            case "progress":
                drawProgress(cg, item.control, in: item.rect)
            case "list":
                drawList(cg, item.control, in: item.rect)
            default:
                break
            }
        }
    }

    private static func drawImage(_ cg: CGContext,
                                  _ item: LauncherPlacedControl,
                                  onImage: (LauncherControl) -> UIImage?,
                                  imageCache: inout [UInt32: UIImage?]) {
        let hwnd = item.control.hwnd
        let image: UIImage?
        if let cached = imageCache[hwnd] {
            image = cached
        } else {
            image = onImage(item.control)
            imageCache[hwnd] = image
        }
        guard let image else {
            fill(cg, item.rect, face)
            return
        }
        cg.saveGState()
        cg.clip(to: item.rect)
        let style = item.control.styleValue
        var target = CGRect(origin: item.rect.origin, size: image.size)
        if (style & 0x200) != 0 { // SS_CENTERIMAGE
            target.origin.x = item.rect.midX - image.size.width / 2
            target.origin.y = item.rect.midY - image.size.height / 2
        }
        image.draw(in: target, blendMode: .normal, alpha: 1)
        cg.restoreGState()
    }

    private static func drawGroupBox(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect) {
        let caption = displayText(control.text.trimmingCharacters(in: .whitespacesAndNewlines))
        let top = rect.minY + 6
        let frameRect = CGRect(x: rect.minX, y: top, width: rect.width, height: max(rect.height - 6, 0))
        let color = control.isEnabled ? midShadow : UIColor(white: 0.72, alpha: 1)
        if caption.isEmpty {
            strokeFrame(cg, frameRect, color)
            return
        }
        let textW = min(LauncherMetrics.textWidth(caption) + 2, max(rect.width - 20, 0))
        // Etched top border broken by the caption.
        fill(cg, frameRect.minX, frameRect.minY, 7, 1, color)
        fill(cg, frameRect.minX + 7 + textW + 5, frameRect.minY,
             max(frameRect.width - (7 + textW + 5), 0), 1, color)
        fill(cg, frameRect.minX, frameRect.minY, 1, frameRect.height, color)
        fill(cg, frameRect.maxX - 1, frameRect.minY, 1, frameRect.height, color)
        fill(cg, frameRect.minX, frameRect.maxY - 1, frameRect.width, 1, color)
        let captionRect = CGRect(x: frameRect.minX + 7, y: rect.minY,
                                 width: textW, height: 13)
        drawText(cg, caption, in: captionRect, font: LauncherMetrics.font,
                 color: control.isEnabled ? textColor : disabledText,
                 alignment: .left, clip: true)
    }

    private static func drawSeparator(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect) {
        let horizontal = rect.width >= rect.height
        if horizontal {
            let y = rect.midY
            fill(cg, rect.minX, y, rect.width, 1, shadow)
            fill(cg, rect.minX, y + 1, rect.width, 1, highlight)
        } else {
            let x = rect.midX
            fill(cg, x, rect.minY, 1, rect.height, shadow)
            fill(cg, x + 1, rect.minY, 1, rect.height, highlight)
        }
        _ = control
    }

    private static func drawStatic(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect) {
        let value = displayText(control.text)
        guard !value.isEmpty else { return }
        let alignment: NSTextAlignment
        switch control.staticAlignment {
        case 1: alignment = .center
        case 2: alignment = .right
        default: alignment = .left
        }
        drawText(cg, value, in: rect, font: LauncherMetrics.font,
                 color: control.isEnabled ? textColor : disabledText,
                 alignment: alignment, clip: true)
    }

    private static func drawButton(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect) {
        let disabled = !control.isEnabled
        drawRaised(cg, rect, pressed: false, disabled: disabled, isDefault: control.isDefaultButton)
        let value = displayText(control.text)
        guard !value.isEmpty else { return }
        let inset = rect.insetBy(dx: 4, dy: 2)
        drawText(cg, value, in: inset, font: LauncherMetrics.font,
                 color: disabled ? disabledText : textColor,
                 alignment: .center, clip: true)
    }

    private static func drawCheck(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect) {
        let disabled = !control.isEnabled
        let size = min(LauncherMetrics.checkBoxSize, min(rect.width, rect.height))
        let box = CGRect(x: rect.minX, y: rect.midY - size / 2, width: size, height: size)
        if control.kind == "radio" {
            let oval = box.insetBy(dx: 1, dy: 1)
            fill(cg, box.insetBy(dx: 0.5, dy: 0.5), shadow)
            cg.setFillColor((disabled ? fieldDisabled : field).cgColor)
            cg.fillEllipse(in: oval.insetBy(dx: 1.2, dy: 1.2))
            cg.setStrokeColor((disabled ? midShadow : shadow).cgColor)
            cg.setLineWidth(1)
            cg.strokeEllipse(in: oval)
            if control.isChecked {
                let dot = oval.insetBy(dx: 4, dy: 4)
                cg.setFillColor((disabled ? disabledText : textColor).cgColor)
                cg.fillEllipse(in: dot)
            }
        } else {
            fill(cg, box, disabled ? midShadow : shadow)
            fill(cg, box.insetBy(dx: 1, dy: 1), disabled ? fieldDisabled : field)
            fill(cg, box.minX + 1, box.minY + 1, box.width - 2, 1, midShadow)
            fill(cg, box.minX + 1, box.minY + 1, 1, box.height - 2, midShadow)
            if control.isChecked {
                let color = disabled ? disabledText : textColor
                strokeLine(cg,
                           CGPoint(x: box.minX + 3, y: box.midY),
                           CGPoint(x: box.minX + 5.6, y: box.maxY - 3.5),
                           color, width: 1.9)
                strokeLine(cg,
                           CGPoint(x: box.minX + 5.6, y: box.maxY - 3.5),
                           CGPoint(x: box.maxX - 2.2, y: box.minY + 3.2),
                           color, width: 1.9)
            }
        }
        let value = displayText(control.text)
        if !value.isEmpty {
            let labelRect = CGRect(x: box.maxX + 5, y: rect.minY,
                                   width: max(rect.maxX - box.maxX - 5, 0),
                                   height: rect.height)
            drawText(cg, value, in: labelRect, font: LauncherMetrics.font,
                     color: disabled ? disabledText : textColor,
                     alignment: .left, clip: true)
        }
    }

    private static func drawEdit(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect,
                                 focusedText: String?, focused: Bool) {
        let disabled = !control.isEnabled
        drawSunken(cg, rect, fillColor: disabled ? fieldDisabled : field)
        if focused {
            strokeFrame(cg, rect.insetBy(dx: 1, dy: 1), accent)
        }
        let text = focusedText ?? control.text
        let shown: String
        if control.isPassword {
            shown = String(repeating: "•", count: text.count)
        } else {
            shown = text
        }
        let alignment: NSTextAlignment
        switch control.editAlignment {
        case 1: alignment = .center
        case 2: alignment = .right
        default: alignment = .left
        }
        let inset = rect.insetBy(dx: 4, dy: 1)
        drawText(cg, shown, in: inset, font: LauncherMetrics.font,
                 color: disabled ? disabledText : textColor,
                 alignment: alignment, clip: true)
        if focused {
            let width = min(LauncherMetrics.textWidth(shown) + 1,
                            max(inset.width - 1, 0))
            let caretX = inset.minX + width + 0.5
            fill(cg, caretX, inset.minY + 2, 1, max(inset.height - 4, 0), textColor)
        }
    }

    private static func drawCombo(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect,
                                  layout: LauncherWindowLayout) {
        let fieldRect = layout.comboFieldRect(rect)
        let disabled = !control.isEnabled
        drawSunken(cg, fieldRect, fillColor: disabled ? fieldDisabled : field)
        let arrow = CGRect(x: fieldRect.maxX - LauncherMetrics.comboArrowWidth, y: fieldRect.minY + 1,
                           width: LauncherMetrics.comboArrowWidth - 1, height: max(fieldRect.height - 2, 0))
        drawRaised(cg, arrow, pressed: false, disabled: disabled, isDefault: false)
        let cx = arrow.midX
        let cy = arrow.midY
        let triangle = CGMutablePath()
        triangle.move(to: CGPoint(x: cx - 4, y: cy - 2))
        triangle.addLine(to: CGPoint(x: cx + 4, y: cy - 2))
        triangle.addLine(to: CGPoint(x: cx, y: cy + 2.5))
        triangle.closeSubpath()
        cg.addPath(triangle)
        cg.setFillColor((disabled ? disabledText : textColor).cgColor)
        cg.fillPath()
        let items = control.items
        let selected: String
        if control.sel >= 0 && control.sel < items.count {
            selected = items[control.sel]
        } else {
            selected = control.text
        }
        let textRect = CGRect(x: fieldRect.minX + 4, y: fieldRect.minY,
                              width: max(fieldRect.width - LauncherMetrics.comboArrowWidth - 7, 0),
                              height: fieldRect.height)
        drawText(cg, displayText(selected), in: textRect, font: LauncherMetrics.font,
                 color: disabled ? disabledText : textColor,
                 alignment: .left, clip: true)
    }

    private static func drawTrackbar(_ cg: CGContext, _ control: LauncherControl,
                                     in rect: CGRect, value: Int) {
        let disabled = !control.isEnabled
        let span = max(control.max - control.min, 1)
        let clamped = min(max(value, min(control.min, control.max)), max(control.min, control.max))
        let fraction = control.max == control.min ? 0 : CGFloat(clamped - control.min) / CGFloat(span)
        let groove = CGRect(x: rect.minX + LauncherMetrics.sliderThumbWidth / 2,
                            y: rect.midY - 2,
                            width: max(rect.width - LauncherMetrics.sliderThumbWidth, 0),
                            height: 4)
        fill(cg, groove, disabled ? midShadow : shadow)
        fill(cg, groove.minX, groove.minY + 1, groove.width, max(groove.height - 2, 0), UIColor(white: 0.74, alpha: 1))
        let thumbW = LauncherMetrics.sliderThumbWidth
        let thumbH = min(max(rect.height, 12), 18)
        let thumbX = groove.minX + fraction * groove.width - thumbW / 2
        let thumbRect = CGRect(x: thumbX, y: rect.midY - thumbH / 2, width: thumbW, height: thumbH)
        drawRaised(cg, thumbRect, pressed: false, disabled: disabled, isDefault: false)
        fill(cg, thumbRect.midX - 1, thumbRect.midY - 3, 2, 6, disabled ? midShadow : shadow)
    }

    private static func drawProgress(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect) {
        drawSunken(cg, rect, fillColor: field)
        let span = control.max - control.min
        let fraction: CGFloat
        if span > 0 {
            fraction = min(max(CGFloat(control.track - control.min) / CGFloat(span), 0), 1)
        } else {
            fraction = 0
        }
        let inner = rect.insetBy(dx: 2, dy: 2)
        let barW = inner.width * fraction
        if barW > 0 {
            let bar = CGRect(x: inner.minX, y: inner.minY, width: barW, height: inner.height)
            fill(cg, bar, accent)
            fill(cg, bar.minX, bar.minY, bar.width, 1, accent.withAlphaComponent(0.8))
        }
    }

    private static func drawList(_ cg: CGContext, _ control: LauncherControl, in rect: CGRect) {
        drawSunken(cg, rect, fillColor: control.isEnabled ? field : fieldDisabled)
        let items = control.items
        if items.isEmpty { return }
        cg.saveGState()
        cg.clip(to: rect.insetBy(dx: 1, dy: 1))
        var y = rect.minY + 2
        for (index, item) in items.enumerated() {
            if y + LauncherMetrics.listRowHeight > rect.maxY - 2 { break }
            let row = CGRect(x: rect.minX + 2, y: y, width: rect.width - 4,
                             height: LauncherMetrics.listRowHeight)
            if index == control.sel {
                fill(cg, row, accent)
            }
            drawText(cg, displayText(item), in: row.insetBy(dx: 2, dy: 0),
                     font: LauncherMetrics.font,
                     color: index == control.sel ? .white : textColor,
                     alignment: .left, clip: true)
            y += LauncherMetrics.listRowHeight
        }
        cg.restoreGState()
    }

    // MARK: Tabs and property pages

    private static func drawTabs(_ cg: CGContext, layout: LauncherWindowLayout,
                                 onImage: (LauncherControl) -> UIImage?,
                                 imageCache: inout [UInt32: UIImage?],
                                 focusedEdit: (hwnd: UInt32, text: String)?,
                                 trackOverride: (hwnd: UInt32, value: Int)?) {
        for tab in layout.tabs {
            let pane = tab.paneRect
            fill(cg, pane, face)
            strokeFrame(cg, pane, midShadow)
            for page in layout.pages where page.tabHWND == tab.control.hwnd {
                cg.saveGState()
                cg.clip(to: page.clipRect)
                fill(cg, page.clipRect, face)
                drawControls(cg, page.controls, layout: layout, onImage: onImage,
                             imageCache: &imageCache, focusedEdit: focusedEdit,
                             trackOverride: trackOverride)
                cg.restoreGState()
            }
            // Unselected tabs first, then the selected tab so it joins the pane.
            for (index, rect) in tab.tabRects.enumerated() where index != tab.selectedIndex {
                let tabRect = CGRect(x: rect.minX, y: rect.minY + 2,
                                     width: rect.width, height: rect.height - 2)
                fill(cg, tabRect, UIColor(white: 0.88, alpha: 1))
                // Raised edges on top/left/right; bottom stays open.
                fill(cg, tabRect.minX, tabRect.minY, tabRect.width, 1, highlight)
                fill(cg, tabRect.minX, tabRect.minY, 1, tabRect.height, highlight)
                fill(cg, tabRect.maxX - 1, tabRect.minY, 1, tabRect.height, midShadow)
                if index < tab.control.items.count {
                    drawText(cg, displayText(tab.control.items[index]),
                             in: tabRect.insetBy(dx: 4, dy: 1),
                             font: LauncherMetrics.font,
                             color: tab.control.isEnabled ? textColor : disabledText,
                             alignment: .center, clip: true)
                }
            }
            if tab.tabRects.indices.contains(tab.selectedIndex) {
                let rect = tab.tabRects[tab.selectedIndex]
                let selectedRect = CGRect(x: rect.minX, y: rect.minY,
                                          width: rect.width,
                                          height: pane.minY - rect.minY + 1)
                fill(cg, selectedRect, face)
                fill(cg, selectedRect.minX, selectedRect.minY, selectedRect.width, 1, highlight)
                fill(cg, selectedRect.minX, selectedRect.minY, 1, selectedRect.height, highlight)
                fill(cg, selectedRect.maxX - 1, selectedRect.minY, 1, selectedRect.height, midShadow)
                if tab.selectedIndex < tab.control.items.count {
                    drawText(cg, displayText(tab.control.items[tab.selectedIndex]),
                             in: CGRect(x: selectedRect.minX + 4, y: selectedRect.minY,
                                        width: max(selectedRect.width - 8, 0),
                                        height: LauncherMetrics.tabRowHeight),
                             font: LauncherMetrics.font,
                             color: tab.control.isEnabled ? textColor : disabledText,
                             alignment: .center, clip: true)
                }
            }
        }
    }

    // MARK: Drawing primitives

    private static func fill(_ cg: CGContext, _ rect: CGRect, _ color: UIColor) {
        guard rect.width > 0, rect.height > 0 else { return }
        cg.setFillColor(color.cgColor)
        cg.fill(rect)
    }

    private static func fill(_ cg: CGContext, _ x: CGFloat, _ y: CGFloat,
                             _ w: CGFloat, _ h: CGFloat, _ color: UIColor) {
        fill(cg, CGRect(x: x, y: y, width: w, height: h), color)
    }

    private static func strokeFrame(_ cg: CGContext, _ rect: CGRect, _ color: UIColor) {
        guard rect.width > 0, rect.height > 0 else { return }
        fill(cg, rect.minX, rect.minY, rect.width, 1, color)
        fill(cg, rect.minX, rect.maxY - 1, rect.width, 1, color)
        fill(cg, rect.minX, rect.minY, 1, rect.height, color)
        fill(cg, rect.maxX - 1, rect.minY, 1, rect.height, color)
    }

    private static func drawRaised(_ cg: CGContext, _ rect: CGRect,
                                   pressed: Bool, disabled: Bool, isDefault: Bool) {
        guard rect.width >= 2, rect.height >= 2 else { return }
        fill(cg, rect, face)
        let outer: UIColor
        if disabled { outer = UIColor(white: 0.55, alpha: 1) }
        else if isDefault { outer = frame }
        else { outer = shadow }
        strokeFrame(cg, rect, outer)
        let hi = disabled ? UIColor(white: 0.97, alpha: 1) : (pressed ? shadow : highlight)
        let lo = disabled ? UIColor(white: 0.80, alpha: 1) : (pressed ? highlight : shadow)
        fill(cg, rect.minX + 1, rect.minY + 1, rect.width - 2, 1, hi)
        fill(cg, rect.minX + 1, rect.minY + 1, 1, rect.height - 2, hi)
        fill(cg, rect.minX + 1, rect.maxY - 2, rect.width - 2, 1, lo)
        fill(cg, rect.maxX - 2, rect.minY + 1, 1, rect.height - 2, lo)
        if isDefault && !disabled {
            strokeFrame(cg, rect.insetBy(dx: 1, dy: 1), UIColor(white: 0.15, alpha: 1))
        }
    }

    private static func drawSunken(_ cg: CGContext, _ rect: CGRect, fillColor: UIColor) {
        guard rect.width >= 2, rect.height >= 2 else { return }
        fill(cg, rect, fillColor)
        strokeFrame(cg, rect, UIColor(white: 0.46, alpha: 1))
        fill(cg, rect.minX + 1, rect.minY + 1, rect.width - 2, 1, midShadow)
        fill(cg, rect.minX + 1, rect.minY + 1, 1, rect.height - 2, midShadow)
        fill(cg, rect.minX + 1, rect.maxY - 2, rect.width - 2, 1, highlight)
        fill(cg, rect.maxX - 2, rect.minY + 1, 1, rect.height - 2, highlight)
    }

    private static func strokeLine(_ cg: CGContext, _ a: CGPoint, _ b: CGPoint,
                                   _ color: UIColor, width: CGFloat) {
        cg.setStrokeColor(color.cgColor)
        cg.setLineWidth(width)
        cg.setLineCap(.square)
        cg.move(to: a)
        cg.addLine(to: b)
        cg.strokePath()
    }

    private static func displayText(_ value: String) -> String {
        // Strip Win32 mnemonic markers: the launcher uses plain buttons and
        // labels, and an ampersand would otherwise show literally.
        value.replacingOccurrences(of: "&&", with: "\u{0}")
            .replacingOccurrences(of: "&", with: "")
            .replacingOccurrences(of: "\u{0}", with: "&")
    }

    private static func drawText(_ cg: CGContext, _ value: String, in rect: CGRect,
                                 font: UIFont, color: UIColor,
                                 alignment: NSTextAlignment, clip: Bool) {
        guard !value.isEmpty, rect.width > 0, rect.height > 0 else { return }
        let style = NSMutableParagraphStyle()
        style.alignment = alignment
        style.lineBreakMode = .byClipping
        let attrs: [NSAttributedString.Key: Any] = [
            .font: font,
            .foregroundColor: color,
            .paragraphStyle: style
        ]
        let ns = value as NSString
        let measured = ns.size(withAttributes: attrs)
        let drawRect = CGRect(x: rect.minX,
                              y: rect.minY + (rect.height - min(measured.height, rect.height)) / 2,
                              width: rect.width,
                              height: min(measured.height, rect.height))
        if clip {
            cg.saveGState()
            cg.clip(to: rect)
            ns.draw(in: drawRect, withAttributes: attrs)
            cg.restoreGState()
        } else {
            ns.draw(in: drawRect, withAttributes: attrs)
        }
    }
}
