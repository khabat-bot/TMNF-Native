import XCTest
@testable import TMNFNative

// 0.16.71: launcher panel decoding, form pairing and GameSession forwarding.

final class LauncherPanelTests: XCTestCase {
    private func decode(_ json: String) throws -> LauncherSnapshot {
        try JSONDecoder().decode(LauncherSnapshot.self, from: Data(json.utf8))
    }

    private func controlJSON(hwnd: UInt32, id: Int, kind: String, text: String = "",
                             x: Int, y: Int, w: Int, h: Int,
                             enabled: Int = 1, checked: Int = 0, password: Int = 0,
                             sel: Int = -1, items: [String] = [],
                             track: Int = 0, min: Int = 0, max: Int = 0) -> String {
        let itemList = items.map { "\"\($0)\"" }.joined(separator: ",")
        return """
        {"hwnd":\(hwnd),"id":\(id),"kind":"\(kind)","cls":"\(kind)","text":"\(text)",\
        "x":\(x),"y":\(y),"w":\(w),"h":\(h),"enabled":\(enabled),"checked":\(checked),\
        "password":\(password),"sel":\(sel),"track":\(track),"min":\(min),"max":\(max),\
        "items":[\(itemList)]}
        """
    }

    private func dialogJSON(hwnd: UInt32, parent: UInt32 = 0, title: String,
                            child: Int = 0, controls: [String]) -> String {
        """
        {"hwnd":\(hwnd),"parent":\(parent),"title":"\(title)","child":\(child),\
        "x":0,"y":0,"w":496,"h":368,"controls":[\(controls.joined(separator: ","))]}
        """
    }

    func testActiveDialogIsTopmostNonChildDialog() throws {
        let main = dialogJSON(hwnd: 1114112, title: "TmForever", controls: [])
        let config = dialogJSON(hwnd: 1114144, title: "Configuration", controls: [])
        let page = dialogJSON(hwnd: 1114300, parent: 1114250, title: "Graphics",
                              child: 1, controls: [])
        let snapshot = try decode("{\"dialogs\":[\(main),\(config),\(page)]}")
        XCTAssertEqual(snapshot.activeDialog?.hwnd, 1114144)
        XCTAssertEqual(snapshot.activeDialog?.title, "Configuration")
    }

    func testFormPairsLabelsWithControlsAndKeepsButtonsSeparate() throws {
        let controls = [
            controlJSON(hwnd: 1, id: 1033, kind: "label", text: "Language",
                        x: 0, y: 14, w: 180, h: 22),
            controlJSON(hwnd: 2, id: 1006, kind: "combo", x: 192, y: 14, w: 192, h: 100,
                        sel: 0, items: ["English", "Deutsch"]),
            controlJSON(hwnd: 3, id: 1034, kind: "label", text: "Fullscreen",
                        x: 0, y: 48, w: 180, h: 24),
            controlJSON(hwnd: 4, id: 1002, kind: "checkbox", x: 192, y: 48, w: 24, h: 24),
            controlJSON(hwnd: 5, id: 1086, kind: "label", text: "Network Upload",
                        x: 0, y: 156, w: 180, h: 24),
            controlJSON(hwnd: 6, id: 1114, kind: "edit", text: "64",
                        x: 192, y: 156, w: 88, h: 24),
            controlJSON(hwnd: 7, id: 1038, kind: "label", text: "Kbps",
                        x: 288, y: 156, w: 106, h: 22),
            controlJSON(hwnd: 8, id: 4, kind: "button", text: "Save",
                        x: 12, y: 318, w: 132, h: 36),
            controlJSON(hwnd: 9, id: 2, kind: "button", text: "Cancel",
                        x: 156, y: 318, w: 132, h: 36),
            controlJSON(hwnd: 10, id: 1028, kind: "button", text: "Advanced",
                        x: 348, y: 318, w: 138, h: 36),
        ]
        let dialog = dialogJSON(hwnd: 1114144, title: "Configuration", controls: controls)
        let snapshot = try decode("{\"dialogs\":[\(dialog)]}")
        let active = try XCTUnwrap(snapshot.activeDialog)
        let form = LauncherForm.build(from: snapshot, dialog: active)

        XCTAssertEqual(form.title, "Configuration")
        XCTAssertEqual(form.buttons.map(\.text), ["Save", "Cancel", "Advanced"])
        XCTAssertEqual(form.sections.count, 1)
        let items = form.sections[0].items
        XCTAssertEqual(items.count, 3)

        guard case .field(let language) = items[0] else {
            return XCTFail("expected language combo first")
        }
        XCTAssertEqual(language.control.hwnd, 2)
        XCTAssertEqual(language.label, "Language")

        guard case .toggle(let fullscreen) = items[1] else {
            return XCTFail("expected fullscreen checkbox")
        }
        XCTAssertEqual(fullscreen.control.hwnd, 4)
        XCTAssertEqual(fullscreen.label, "Fullscreen")

        guard case .field(let upload) = items[2] else {
            return XCTFail("expected network upload edit")
        }
        XCTAssertEqual(upload.control.hwnd, 6)
        XCTAssertEqual(upload.label, "Network Upload")
        XCTAssertEqual(upload.suffix, "Kbps")
    }

    func testTabsIncludeVisibleChildPageControls() throws {
        let tab = controlJSON(hwnd: 20, id: 1011, kind: "tab", x: 12, y: 12, w: 400, h: 260,
                              sel: 1, items: ["Graphics", "Interface"])
        let ok = controlJSON(hwnd: 21, id: 1, kind: "button", text: "Ok",
                             x: 220, y: 318, w: 132, h: 36)
        let advanced = dialogJSON(hwnd: 1114200, title: "Advanced settings",
                                  controls: [tab, ok])
        let pageLabel = controlJSON(hwnd: 30, id: 2001, kind: "label", text: "Antialiasing",
                                    x: 20, y: 40, w: 180, h: 22)
        let pageCombo = controlJSON(hwnd: 31, id: 2002, kind: "combo", x: 220, y: 40,
                                    w: 160, h: 80, sel: 0, items: ["Off", "On"])
        let pageButton = controlJSON(hwnd: 32, id: 2010, kind: "button", text: "Restore Defaults",
                                     x: 220, y: 340, w: 180, h: 36)
        let page = dialogJSON(hwnd: 1114300, parent: 20, title: "",
                              child: 1, controls: [pageLabel, pageCombo, pageButton])
        let snapshot = try decode("{\"dialogs\":[\(advanced),\(page)]}")
        let active = try XCTUnwrap(snapshot.activeDialog)
        XCTAssertEqual(active.hwnd, 1114200)
        let form = LauncherForm.build(from: snapshot, dialog: active)

        XCTAssertEqual(form.tabs.count, 1)
        XCTAssertEqual(form.tabs[0].titles, ["Graphics", "Interface"])
        XCTAssertEqual(form.tabs[0].selectedIndex, 1)
        XCTAssertEqual(form.sections.count, 1)
        XCTAssertEqual(form.sections[0].title, "Interface")
        XCTAssertEqual(form.buttons.map(\.text), ["Ok", "Restore Defaults"])
        guard case .field(let field) = form.sections[0].items.first else {
            return XCTFail("expected page combo")
        }
        XCTAssertEqual(field.label, "Antialiasing")
        XCTAssertEqual(field.control.hwnd, 31)
    }

    private final class LauncherStub: @unchecked Sendable {
        private let lock = NSLock()
        private var storedAvailable = true
        private var storedGeneration: UInt32 = 1
        private var storedActions: [GameLauncherAction] = []
        private var storedSteps = 0

        func step() {
            lock.lock()
            storedSteps += 1
            let active = storedAvailable
            lock.unlock()
            if active { Thread.sleep(forTimeInterval: 0.003) }
        }

        func action(_ action: GameLauncherAction) {
            lock.lock()
            storedActions.append(action)
            storedGeneration += 1
            lock.unlock()
        }

        var available: Bool {
            lock.lock()
            defer { lock.unlock() }
            return storedAvailable
        }

        var generation: UInt32 {
            lock.lock()
            defer { lock.unlock() }
            return storedGeneration
        }

        func snapshot() -> String? {
            lock.lock()
            defer { lock.unlock() }
            guard storedAvailable else { return nil }
            return "{\"dialogs\":[{\"hwnd\":\(1114112 + storedGeneration),\"title\":\"Launcher\"}]}"
        }

        var actions: [GameLauncherAction] {
            lock.lock()
            defer { lock.unlock() }
            return storedActions
        }

        func setAvailable(_ value: Bool) {
            lock.lock()
            storedAvailable = value
            storedGeneration += 1
            lock.unlock()
        }
    }

    private final class SnapshotRecorder: @unchecked Sendable {
        private let lock = NSLock()
        private var values: [String?] = []

        func add(_ value: String?) {
            lock.lock()
            values.append(value)
            lock.unlock()
        }

        var all: [String?] {
            lock.lock()
            defer { lock.unlock() }
            return values
        }

        var nonNilCount: Int {
            lock.lock()
            defer { lock.unlock() }
            return values.compactMap { $0 }.count
        }

        var hasNil: Bool {
            lock.lock()
            defer { lock.unlock() }
            return values.contains { $0 == nil }
        }
    }

    private func waitUntil(timeout: TimeInterval = 5, _ condition: () -> Bool) {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if condition() { return }
            Thread.sleep(forTimeInterval: 0.01)
        }
    }

    func testSessionPublishesLauncherSnapshotAndForwardsActions() {
        let stub = LauncherStub()
        let recorder = SnapshotRecorder()
        let driver = GameFrameDriver(
            isReady: { true },
            start: { true },
            step: { _ in
                stub.step()
                return .presented
            },
            requestStop: {},
            info: {
                GameFrameInfoSnapshot(frames: 0, stopReason: 0, stopEIP: 0,
                                      faulted: false, running: true)
            },
            logLength: { 0 },
            drainLog: { offset, _ in offset },
            launcherAvailable: { stub.available },
            launcherGeneration: { stub.generation },
            launcherSnapshot: { stub.snapshot() },
            launcherAction: { stub.action($0) }
        )
        let session = GameSession(
            queue: DispatchQueue(label: "com.khabat.tmnf.tests.launcher"),
            runner: { _ in GameRunResult(passed: true, frameReady: true) },
            frameDriver: driver
        )
        session.onLauncherSnapshot = { recorder.add($0) }
        session.start()
        waitUntil { recorder.nonNilCount >= 1 }
        XCTAssertGreaterThanOrEqual(recorder.nonNilCount, 1)
        XCTAssertEqual(session.state, .running)

        session.performLauncherAction(.click(42))
        waitUntil { stub.actions.contains(.click(42)) && recorder.nonNilCount >= 2 }
        XCTAssertTrue(stub.actions.contains(.click(42)))
        XCTAssertGreaterThanOrEqual(recorder.nonNilCount, 2)
        XCTAssertFalse(recorder.hasNil)

        session.performLauncherAction(.select(7, 2))
        waitUntil { stub.actions.contains(.select(7, 2)) }
        XCTAssertTrue(stub.actions.contains(.select(7, 2)))

        stub.setAvailable(false)
        waitUntil { recorder.hasNil }
        XCTAssertTrue(recorder.hasNil)

        session.stop()
        waitUntil { session.state == .stopped(reason: "user") }
        XCTAssertEqual(session.state, .stopped(reason: "user"))
    }
}
