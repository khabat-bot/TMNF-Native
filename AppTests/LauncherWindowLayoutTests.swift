import XCTest
import UIKit
@testable import TMNFNative

// 0.16.72: geometry, hit testing and rendering of the real launcher window.
final class LauncherWindowLayoutTests: XCTestCase {
    private func decode(_ json: String) throws -> LauncherSnapshot {
        try JSONDecoder().decode(LauncherSnapshot.self, from: Data(json.utf8))
    }

    private func controlJSON(hwnd: UInt32, id: Int, kind: String, text: String = "",
                             x: Int, y: Int, w: Int, h: Int, style: UInt32 = 0,
                             enabled: Int = 1, checked: Int = 0, password: Int = 0,
                             sel: Int = -1, items: [String] = [],
                             track: Int = 0, min: Int = 0, max: Int = 0) -> String {
        let itemList = items.map { "\"\($0)\"" }.joined(separator: ",")
        return """
        {"hwnd":\(hwnd),"id":\(id),"kind":"\(kind)","cls":"\(kind)","style":\(style),\
        "text":"\(text)",\
        "x":\(x),"y":\(y),"w":\(w),"h":\(h),"enabled":\(enabled),"checked":\(checked),\
        "password":\(password),"sel":\(sel),"track":\(track),"min":\(min),"max":\(max),\
        "items":[\(itemList)]}
        """
    }

    private func dialogJSON(hwnd: UInt32, parent: UInt32 = 0, title: String,
                            child: Int = 0, w: Int = 491, h: Int = 241,
                            style: UInt32 = 0, controls: [String]) -> String {
        """
        {"hwnd":\(hwnd),"parent":\(parent),"title":"\(title)","child":\(child),\
        "style":\(style),"x":0,"y":0,"w":\(w),"h":\(h),\
        "controls":[\(controls.joined(separator: ","))]}
        """
    }

    private func solidImage(_ w: CGFloat = 4, _ h: CGFloat = 4) -> UIImage {
        UIGraphicsImageRenderer(size: CGSize(width: w, height: h)).image { context in
            UIColor(red: 0.1, green: 0.5, blue: 0.8, alpha: 1).setFill()
            context.fill(CGRect(x: 0, y: 0, width: w, height: h))
        }
    }

    func testMainWindowLayoutUsesRealDialogSizeAndHitTests() throws {
        let controls = [
            controlJSON(hwnd: 10, id: 1024, kind: "image", x: 0, y: 0, w: 492, h: 203,
                        style: 0x5000000E),
            controlJSON(hwnd: 11, id: 1027, kind: "button", text: "Configure",
                        x: 12, y: 210, w: 120, h: 28, style: 0x50010001),
            controlJSON(hwnd: 12, id: 1, kind: "button", text: "Play",
                        x: 350, y: 210, w: 120, h: 28, style: 0x50010001),
            controlJSON(hwnd: 13, id: 2, kind: "button", text: "Exit",
                        x: 12, y: 170, w: 100, h: 28, style: 0x50010000),
        ]
        let dialog = dialogJSON(hwnd: 1114112, title: "TmForever", controls: controls)
        let snapshot = try decode("{\"dialogs\":[\(dialog)]}")
        let active = try XCTUnwrap(snapshot.activeDialog)
        let layout = LauncherWindowLayout(snapshot: snapshot, dialog: active)

        XCTAssertEqual(layout.clientSize, CGSize(width: 491, height: 241))
        XCTAssertEqual(layout.windowSize,
                       CGSize(width: 493, height: 241 + 22 + 2))
        XCTAssertEqual(layout.clientOrigin, CGPoint(x: 1, y: 23))
        XCTAssertGreaterThanOrEqual(layout.closeRect.minY, LauncherMetrics.border)
        XCTAssertLessThanOrEqual(layout.closeRect.maxY,
                                 LauncherMetrics.border + LauncherMetrics.titleBarHeight)
        XCTAssertEqual(layout.closeButton?.id, 2)

        let image = try XCTUnwrap(layout.placedControl(hwnd: 10))
        XCTAssertEqual(image.rect, CGRect(x: 1, y: 23, width: 492, height: 203))
        XCTAssertNil(layout.interactiveControl(at: CGPoint(x: 50, y: 50)))

        let play = try XCTUnwrap(layout.placedControl(hwnd: 12))
        XCTAssertEqual(layout.interactiveControl(at: CGPoint(x: play.rect.midX,
                                                              y: play.rect.midY))?.control.hwnd,
                       12)
        let configure = try XCTUnwrap(layout.placedControl(hwnd: 11))
        XCTAssertEqual(play.control.styleValue, 0x50010001)
        XCTAssertTrue(play.control.isDefaultButton)
        XCTAssertFalse(configure.control.isDefaultButton)
        XCTAssertEqual(layout.interactiveControl(at: CGPoint(x: configure.rect.midX,
                                                              y: configure.rect.midY))?.control.hwnd,
                       11)
        XCTAssertNil(layout.interactiveControl(at: layout.closeRect.origin))
    }

    func testCloseButtonFallsBackToDefaultOnDialogWithoutCancel() throws {
        let controls = [
            controlJSON(hwnd: 20, id: 1, kind: "button", text: "Ok",
                        x: 10, y: 10, w: 80, h: 24),
        ]
        let dialog = dialogJSON(hwnd: 1114200, title: "Advanced settings",
                                w: 372, h: 299, controls: controls)
        let snapshot = try decode("{\"dialogs\":[\(dialog)]}")
        let active = try XCTUnwrap(snapshot.activeDialog)
        let layout = LauncherWindowLayout(snapshot: snapshot, dialog: active)
        XCTAssertEqual(layout.closeButton?.id, 1)
    }

    func testTabChildPageIsLaidOutInsidePaneAndClipped() throws {
        let tab = controlJSON(hwnd: 30, id: 1011, kind: "tab", x: 9, y: 20, w: 621, h: 400,
                              style: 0x50010000, sel: 1,
                              items: ["Display", "Audio", "Network"])
        let ok = controlJSON(hwnd: 31, id: 1, kind: "button", text: "Ok",
                             x: 10, y: 430, w: 80, h: 24)
        let advanced = dialogJSON(hwnd: 1114252, title: "Advanced Settings",
                                  w: 636, h: 470, controls: [tab, ok])
        let inner = controlJSON(hwnd: 40, id: 2001, kind: "checkbox", text: "Force Bloom",
                                x: 585, y: 177, w: 18, h: 20, checked: 1)
        let clipped = controlJSON(hwnd: 41, id: 2002, kind: "button", text: "Hidden",
                                  x: 200, y: 380, w: 80, h: 24)
        let page = dialogJSON(hwnd: 1114272, parent: 30, title: "", child: 1,
                              w: 799, h: 574, controls: [inner, clipped])
        let snapshot = try decode("{\"dialogs\":[\(advanced),\(page)]}")
        let active = try XCTUnwrap(snapshot.activeDialog)
        let layout = LauncherWindowLayout(snapshot: snapshot, dialog: active)

        XCTAssertEqual(layout.tabs.count, 1)
        let tabLayout = try XCTUnwrap(layout.tabs.first)
        XCTAssertEqual(tabLayout.selectedIndex, 1)
        XCTAssertEqual(tabLayout.tabRects.count, 3)
        XCTAssertEqual(layout.tabIndex(at: CGPoint(x: tabLayout.tabRects[1].midX,
                                                   y: tabLayout.tabRects[1].midY))?.1, 1)
        XCTAssertEqual(tabLayout.paneRect.minY,
                       tabLayout.rect.minY + 2 + LauncherMetrics.tabRowHeight)

        XCTAssertEqual(layout.pages.count, 1)
        let placedInner = try XCTUnwrap(layout.placedControl(hwnd: 40))
        XCTAssertEqual(placedInner.rect.origin.x, tabLayout.paneRect.minX + 585)
        XCTAssertEqual(placedInner.rect.origin.y, tabLayout.paneRect.minY + 177)
        let hitPoint = CGPoint(x: placedInner.rect.midX, y: placedInner.rect.midY)
        XCTAssertEqual(layout.interactiveControl(at: hitPoint)?.control.hwnd, 40)

        let placedClipped = try XCTUnwrap(layout.placedControl(hwnd: 41))
        XCTAssertGreaterThan(placedClipped.rect.minY, tabLayout.paneRect.maxY)
        XCTAssertNil(layout.interactiveControl(at: CGPoint(x: placedClipped.rect.midX,
                                                           y: placedClipped.rect.midY)))
    }

    func testLabelLookupFindsPairedControlLabel() throws {
        let controls = [
            controlJSON(hwnd: 50, id: 1086, kind: "label", text: "Network Upload",
                        x: 0, y: 127, w: 135, h: 20),
            controlJSON(hwnd: 51, id: 1114, kind: "edit", text: "256",
                        x: 144, y: 127, w: 66, h: 20, style: 0x50812002),
            controlJSON(hwnd: 52, id: 1038, kind: "label", text: "Kbps",
                        x: 216, y: 127, w: 80, h: 18, style: 0x50020200),
        ]
        let dialog = dialogJSON(hwnd: 1114144, parent: 1114112, title: "Configuration",
                                w: 372, h: 299, controls: controls)
        let snapshot = try decode("{\"dialogs\":[\(dialog)]}")
        let active = try XCTUnwrap(snapshot.activeDialog)
        let layout = LauncherWindowLayout(snapshot: snapshot, dialog: active)
        let edit = try XCTUnwrap(layout.placedControl(hwnd: 51)?.control)
        XCTAssertEqual(layout.label(for: edit), "Network Upload")
        XCTAssertEqual(layout.label(for: edit)?.trimmingCharacters(in: .whitespaces),
                       "Network Upload")
        XCTAssertGreaterThanOrEqual(layout.windowSize.width, 372)
    }

    func testCanvasTransformFitsAndRoundTripsPoints() {
        let window = CGSize(width: 637, height: 494)
        let transform = LauncherCanvasTransform(available: CGSize(width: 375, height: 667),
                                                windowSize: window)
        XCTAssertLessThan(transform.scale, 1)
        let shown = CGSize(width: window.width * transform.scale,
                           height: window.height * transform.scale)
        XCTAssertLessThanOrEqual(shown.width, 375)
        XCTAssertLessThanOrEqual(shown.height, 667)
        let point = CGPoint(x: 123, y: 234)
        let back = transform.logicalPoint(for: transform.viewPoint(for: point))
        XCTAssertEqual(back.x, point.x, accuracy: 0.001)
        XCTAssertEqual(back.y, point.y, accuracy: 0.001)
    }

    func testRendererDrawsMainAndAdvancedWindows() throws {
        let mainControls = [
            controlJSON(hwnd: 60, id: 1024, kind: "image", x: 0, y: 0, w: 492, h: 203,
                        style: 0x5000000E),
            controlJSON(hwnd: 61, id: 1, kind: "button", text: "Play",
                        x: 350, y: 210, w: 120, h: 28, style: 0x50010001),
            controlJSON(hwnd: 62, id: 1027, kind: "button", text: "Configure",
                        x: 12, y: 210, w: 120, h: 28, style: 0x50010000),
        ]
        let mainDialog = dialogJSON(hwnd: 1114112, title: "TmForever", controls: mainControls)
        let mainSnapshot = try decode("{\"dialogs\":[\(mainDialog)]}")
        let mainActive = try XCTUnwrap(mainSnapshot.activeDialog)
        let mainLayout = LauncherWindowLayout(snapshot: mainSnapshot, dialog: mainActive)
        let logo = solidImage()
        let rendered = LauncherWindowRenderer.render(
            layout: mainLayout,
            onImage: { control in control.id == 1024 ? logo : nil }
        )
        XCTAssertEqual(rendered.size.width, mainLayout.windowSize.width, accuracy: 0.01)
        XCTAssertEqual(rendered.size.height, mainLayout.windowSize.height, accuracy: 0.01)
        let cg = try XCTUnwrap(rendered.cgImage)
        XCTAssertEqual(cg.width, Int(mainLayout.windowSize.width * 2))
        XCTAssertEqual(cg.height, Int(mainLayout.windowSize.height * 2))

        let advancedControls = [
            controlJSON(hwnd: 70, id: 1011, kind: "tab", x: 9, y: 20, w: 621, h: 400,
                        sel: 0, items: ["Display", "Audio"]),
            controlJSON(hwnd: 71, id: 1, kind: "button", text: "Ok",
                        x: 10, y: 430, w: 80, h: 24, style: 0x50010001),
        ]
        let advanced = dialogJSON(hwnd: 1114252, title: "Advanced Settings",
                                  w: 636, h: 470, controls: advancedControls)
        let pageControls = [
            controlJSON(hwnd: 80, id: 2001, kind: "checkbox", text: "Force Bloom",
                        x: 585, y: 177, w: 18, h: 20, checked: 1),
            controlJSON(hwnd: 81, id: 2002, kind: "combo", text: "", x: 189, y: 39,
                        w: 120, h: 88, sel: 0, items: ["None", "2 samples"]),
            controlJSON(hwnd: 82, id: 2003, kind: "edit", text: "64",
                        x: 189, y: 127, w: 66, h: 20),
            controlJSON(hwnd: 83, id: 2004, kind: "trackbar", x: 100, y: 300,
                        w: 140, h: 18, track: 2, min: 1, max: 5),
            controlJSON(hwnd: 84, id: 2005, kind: "label", text: "Shadows",
                        x: 27, y: 88, w: 80, h: 20, style: 0x50020200),
            controlJSON(hwnd: 85, id: 2006, kind: "group", text: "Settings",
                        x: 9, y: 68, w: 300, h: 80),
        ]
        let page = dialogJSON(hwnd: 1114272, parent: 70, title: "", child: 1,
                              w: 799, h: 574, controls: pageControls)
        let advancedSnapshot = try decode("{\"dialogs\":[\(advanced),\(page)]}")
        let advancedActive = try XCTUnwrap(advancedSnapshot.activeDialog)
        let advancedLayout = LauncherWindowLayout(snapshot: advancedSnapshot,
                                                  dialog: advancedActive)
        let advancedImage = LauncherWindowRenderer.render(
            layout: advancedLayout,
            onImage: { _ in nil },
            focusedEdit: (hwnd: 82, text: "64"),
            trackOverride: (hwnd: 83, value: 4)
        )
        XCTAssertEqual(advancedImage.size.width, advancedLayout.windowSize.width, accuracy: 0.01)
        XCTAssertEqual(advancedImage.size.height, advancedLayout.windowSize.height, accuracy: 0.01)
    }
}
