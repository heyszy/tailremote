import XCTest
@testable import TailRemote

final class PlatformDisplaysTests: XCTestCase {
    @MainActor
    func testNormalizedVirtualLogicalSizeScalesPhoneRequestsToDesktopFloor() {
        let portraitAndroid = PlatformDisplays.normalizedVirtualLogicalSize(width: 420, height: 933, hiDPI: true)
        XCTAssertEqual(portraitAndroid?.width, 640)
        XCTAssertEqual(portraitAndroid?.height, 1422)

        let landscapeAndroid = PlatformDisplays.normalizedVirtualLogicalSize(width: 933, height: 420, hiDPI: true)
        XCTAssertEqual(landscapeAndroid?.width, 1332)
        XCTAssertEqual(landscapeAndroid?.height, 600)

        let portraitIPhone = PlatformDisplays.normalizedVirtualLogicalSize(width: 390, height: 844, hiDPI: true)
        XCTAssertEqual(portraitIPhone?.width, 640)
        XCTAssertEqual(portraitIPhone?.height, 1386)
    }

    @MainActor
    func testNormalizedVirtualLogicalSizePreservesDesktopAndRejectsOutOfRange() {
        let ipad = PlatformDisplays.normalizedVirtualLogicalSize(width: 1024, height: 1366, hiDPI: true)
        XCTAssertEqual(ipad?.width, 1024)
        XCTAssertEqual(ipad?.height, 1366)

        let mac = PlatformDisplays.normalizedVirtualLogicalSize(width: 1728, height: 1117, hiDPI: true)
        XCTAssertEqual(mac?.width, 1728)
        XCTAssertEqual(mac?.height, 1117)

        XCTAssertNil(PlatformDisplays.normalizedVirtualLogicalSize(width: 0, height: 800, hiDPI: true))
        XCTAssertNil(PlatformDisplays.normalizedVirtualLogicalSize(width: 5000, height: 1000, hiDPI: true))
        XCTAssertNotNil(PlatformDisplays.normalizedVirtualLogicalSize(width: 5000, height: 1000, hiDPI: false))

        // Extreme narrow/wide requests whose proportional scaled size exceeds limit are rejected.
        XCTAssertNil(PlatformDisplays.normalizedVirtualLogicalSize(width: 100, height: 1000, hiDPI: true))
        XCTAssertNil(PlatformDisplays.normalizedVirtualLogicalSize(width: 1000, height: 100, hiDPI: true))
        XCTAssertEqual(PlatformDisplays.normalizedVirtualLogicalSize(width: 100, height: 1000, hiDPI: false)?.height, 6400)
        XCTAssertEqual(PlatformDisplays.normalizedVirtualLogicalSize(width: 1000, height: 100, hiDPI: false)?.width, 6000)
        XCTAssertNil(PlatformDisplays.normalizedVirtualLogicalSize(width: 100, height: 1500, hiDPI: false))
        XCTAssertNil(PlatformDisplays.normalizedVirtualLogicalSize(width: 1500, height: 100, hiDPI: false))
    }

    @MainActor
    private final class FakeVirtualDisplay {
        let id: CGDirectDisplayID = 0x7A11_0001
        var active = false
        var currentMode: PlatformDisplayMode?
        var appliedSpecs: [(width: Int, height: Int, hiDPI: Bool)] = []

        func attach(to displays: PlatformDisplays) {
            displays.virtualDisplayIDProvider = {
                self.active ? self.id : nil
            }
            displays.displayModeProvider = { displayID in
                (self.active && displayID == self.id) ? self.currentMode : nil
            }
            displays.applyVirtualHook = { width, height, hiDPI in
                let scale = hiDPI ? 2 : 1
                self.active = true
                self.currentMode = PlatformDisplayMode(
                    id: Int32(self.appliedSpecs.count + 1),
                    width: width,
                    height: height,
                    pixelWidth: width * scale,
                    pixelHeight: height * scale,
                    refreshRate: 60
                )
                self.appliedSpecs.append((width, height, hiDPI))
            }
            displays.removeVirtualHook = {
                self.active = false
                self.currentMode = nil
            }
        }
    }

    @MainActor
    private func makeTempDisplays() throws -> (PlatformDisplays, FakeVirtualDisplay, URL, URL) {
        let dir = FileManager.default.temporaryDirectory.appending(path: "tailremote-displays-test-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let settingsURL = dir.appending(path: "settings.json")
        let displays = PlatformDisplays(settingsURL: settingsURL)
        let fake = FakeVirtualDisplay()
        fake.attach(to: displays)
        return (displays, fake, settingsURL, dir)
    }

    @MainActor
    func testRestoreMatchedModesRestoresVirtualDisplayAndPreservesBaseline() async throws {
        let (displays, fake, settingsURL, dir) = try makeTempDisplays()
        defer { try? FileManager.default.removeItem(at: dir) }
        _ = fake

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false)
        let id = try XCTUnwrap(displays.resolve("virtual"))

        try await displays.match(id, width: 1180, height: 820, hiDPI: true)
        let matchedRow = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(matchedRow["width"] as? Int, 1180)
        XCTAssertEqual(matchedRow["height"] as? Int, 820)
        XCTAssertEqual(matchedRow["canRestore"] as? Bool, true)

        // Baseline virtualDisplay in settings.json must remain 1920x1080 while matched.
        let savedAfterMatch = SettingsStore.readDictionary(from: settingsURL)
        let savedVirtual = try XCTUnwrap(savedAfterMatch["virtualDisplay"] as? [String: Any])
        XCTAssertEqual(JSONObject.int(savedVirtual, "width"), 1920)
        XCTAssertEqual(JSONObject.int(savedVirtual, "height"), 1080)
        XCTAssertEqual(JSONObject.bool(savedVirtual, "hiDPI"), false)
        XCTAssertNotNil((savedAfterMatch["originalModes"] as? [String: Any])?["virtual"])
        XCTAssertNotNil((savedAfterMatch["appliedModes"] as? [String: Any])?["virtual"])

        // A second match in the same session keeps the initial 1920x1080 original and updates applied.
        try await displays.match(id, width: 1024, height: 768, hiDPI: true)
        await displays.restoreMatchedModes()

        let restoredRow = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(restoredRow["width"] as? Int, 1920)
        XCTAssertEqual(restoredRow["height"] as? Int, 1080)
        XCTAssertEqual(restoredRow["pixelWidth"] as? Int, 1920)
        XCTAssertEqual(restoredRow["canRestore"] as? Bool, false)

        let savedAfterRestore = SettingsStore.readDictionary(from: settingsURL)
        XCTAssertNil((savedAfterRestore["originalModes"] as? [String: Any])?["virtual"])
        XCTAssertNil((savedAfterRestore["appliedModes"] as? [String: Any])?["virtual"])
    }

    @MainActor
    func testRestoreMatchedModesPreservesSubsequentLocalChange() async throws {
        let (displays, fake, settingsURL, dir) = try makeTempDisplays()
        defer { try? FileManager.default.removeItem(at: dir) }

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false)
        let id = try XCTUnwrap(displays.resolve("virtual"))
        try await displays.match(id, width: 1180, height: 820, hiDPI: true)

        // Simulate a local user changing the virtual display in System Settings.
        fake.currentMode = PlatformDisplayMode(id: 99, width: 1600, height: 900, pixelWidth: 1600, pixelHeight: 900, refreshRate: 60)

        await displays.restoreMatchedModes()

        let row = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(row["width"] as? Int, 1600)
        XCTAssertEqual(row["height"] as? Int, 900)
        let saved = SettingsStore.readDictionary(from: settingsURL)
        XCTAssertNil((saved["originalModes"] as? [String: Any])?["virtual"])
        XCTAssertNil((saved["appliedModes"] as? [String: Any])?["virtual"])
    }

    @MainActor
    func testRestoreMatchedModesKeepsRemovedVirtualDisplayRemoved() async throws {
        let (displays, fake, _, dir) = try makeTempDisplays()
        defer { try? FileManager.default.removeItem(at: dir) }

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false)
        let id = try XCTUnwrap(displays.resolve("virtual"))
        try await displays.match(id, width: 1180, height: 820, hiDPI: true)
        try displays.removeVirtual()
        let appliesBefore = fake.appliedSpecs.count

        await displays.restoreMatchedModes()
        XCTAssertNil(displays.resolve("virtual"))
        XCTAssertEqual(fake.appliedSpecs.count, appliesBefore)
    }

    @MainActor
    func testHostControllerScheduleDisplayRestoreAndCancellation() async throws {
        let (displays, fake, _, dir) = try makeTempDisplays()
        defer { try? FileManager.default.removeItem(at: dir) }
        _ = fake

        let host = HostController(displays: displays)
        host.displayRestoreDelay = .milliseconds(100)

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false)
        let id = try XCTUnwrap(displays.resolve("virtual"))
        try await displays.match(id, width: 1180, height: 820, hiDPI: true)

        // Schedule restore, then send a new /mode request before the grace period elapses.
        host.scheduleDisplayRestore()
        let modeBody = try JSONSerialization.data(withJSONObject: ["width": 1024, "height": 768, "hiDPI": true])
        let modeReq = HostRequest(
            method: "POST",
            path: "/api/displays/virtual/mode",
            body: modeBody,
            local: true,
            direct: false,
            directToken: nil,
            clientIP: nil,
            hostHeader: "127.0.0.1:17581"
        )
        let resp = await host.handle(modeReq)
        XCTAssertEqual(resp.status, 200)

        try await Task.sleep(for: .milliseconds(200))
        let rowAfterCancel = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(rowAfterCancel["width"] as? Int, 1024)
        XCTAssertEqual(rowAfterCancel["height"] as? Int, 768)

        // Now allow the restore timer to fire with 0 sessions and assert restoration to 1920x1080.
        host.scheduleDisplayRestore()
        try await Task.sleep(for: .milliseconds(250))
        let rowAfterRestore = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(rowAfterRestore["width"] as? Int, 1920)
        XCTAssertEqual(rowAfterRestore["height"] as? Int, 1080)
    }

    @MainActor
    func testRejectedDisplayRequestPreservesPendingRestore() async throws {
        let (displays, _, _, dir) = try makeTempDisplays()
        defer { try? FileManager.default.removeItem(at: dir) }

        let host = HostController(displays: displays)
        host.displayRestoreDelay = .milliseconds(120)

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false)
        let id = try XCTUnwrap(displays.resolve("virtual"))
        try await displays.match(id, width: 1180, height: 820, hiDPI: true)

        host.scheduleDisplayRestore()
        // Send an invalid /mode request (missing fields) and an out-of-range request while restore is pending.
        let badBody = try JSONSerialization.data(withJSONObject: ["width": 1024])
        let badReq = HostRequest(
            method: "POST",
            path: "/api/displays/virtual/mode",
            body: badBody,
            local: true,
            direct: false,
            directToken: nil,
            clientIP: nil,
            hostHeader: "127.0.0.1:17581"
        )
        let badResp = await host.handle(badReq)
        XCTAssertEqual(badResp.status, 400)

        let oobBody = try JSONSerialization.data(withJSONObject: ["width": 9999, "height": 9999, "hiDPI": true])
        let oobReq = HostRequest(
            method: "POST",
            path: "/api/displays",
            body: oobBody,
            local: true,
            direct: false,
            directToken: nil,
            clientIP: nil,
            hostHeader: "127.0.0.1:17581"
        )
        let oobResp = await host.handle(oobReq)
        XCTAssertEqual(oobResp.status, 400)

        // Pending restore must still fire and return to 1920x1080.
        try await Task.sleep(for: .milliseconds(250))
        let restored = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(restored["width"] as? Int, 1920)
        XCTAssertEqual(restored["height"] as? Int, 1080)
    }

    @MainActor
    func testConcurrentModeRequestWaitsForInFlightRestoreInsteadOf409() async throws {
        let (displays, fake, _, dir) = try makeTempDisplays()
        defer { try? FileManager.default.removeItem(at: dir) }

        let host = HostController(displays: displays)
        host.displayRestoreDelay = .milliseconds(20)

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false)
        let id = try XCTUnwrap(displays.resolve("virtual"))
        try await displays.match(id, width: 1180, height: 820, hiDPI: true)

        var restoreEntered: CheckedContinuation<Void, Never>?
        var restoreRelease: CheckedContinuation<Void, Never>?
        let baseHook = try XCTUnwrap(displays.applyVirtualHook)
        displays.applyVirtualHook = { width, height, hiDPI in
            if width == 1920 && height == 1080 {
                restoreEntered?.resume()
                restoreEntered = nil
                await withCheckedContinuation { (cont: CheckedContinuation<Void, Never>) in
                    restoreRelease = cont
                }
            }
            try await baseHook(width, height, hiDPI)
        }

        let entered = Task { @MainActor in
            await withCheckedContinuation { (cont: CheckedContinuation<Void, Never>) in
                restoreEntered = cont
            }
        }
        host.scheduleDisplayRestore()
        await entered.value

        // Restore is now suspended inside applyVirtual with configuringVirtual == true.
        let modeBody = try JSONSerialization.data(withJSONObject: ["width": 1024, "height": 768, "hiDPI": true])
        let modeReq = HostRequest(
            method: "POST",
            path: "/api/displays/virtual/mode",
            body: modeBody,
            local: true,
            direct: false,
            directToken: nil,
            clientIP: nil,
            hostHeader: "127.0.0.1:17581"
        )
        let modeTask = Task { @MainActor in
            await host.handle(modeReq)
        }
        await Task.yield()
        restoreRelease?.resume()
        restoreRelease = nil

        let resp = await modeTask.value
        XCTAssertEqual(resp.status, 200)
        let row = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(row["width"] as? Int, 1024)
        XCTAssertEqual(row["height"] as? Int, 768)
        _ = fake
    }

    @MainActor
    func testMatchNormalizesVirtualDisplayDimensions() async throws {
        let (displays, fake, _, dir) = try makeTempDisplays()
        defer { try? FileManager.default.removeItem(at: dir) }

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false)
        let id = try XCTUnwrap(displays.resolve("virtual"))

        try await displays.match(id, width: 393, height: 852, hiDPI: true)
        let portrait = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(portrait["width"] as? Int, 640)
        XCTAssertEqual(portrait["height"] as? Int, 1388)
        XCTAssertEqual(portrait["pixelWidth"] as? Int, 1280)
        XCTAssertEqual(portrait["pixelHeight"] as? Int, 2776)

        // Repeating the same small request short-circuits once already at the normalized size.
        let appliesBeforeNoop = fake.appliedSpecs.count
        try await displays.match(id, width: 393, height: 852, hiDPI: true)
        XCTAssertEqual(fake.appliedSpecs.count, appliesBeforeNoop)

        // Landscape phone request also scales up to the 640x600 floor.
        try await displays.match(id, width: 852, height: 393, hiDPI: true)
        let landscape = try XCTUnwrap(displays.row(id))
        XCTAssertEqual(landscape["width"] as? Int, 1300)
        XCTAssertEqual(landscape["height"] as? Int, 600)

        // Out-of-range dimensions are rejected with HTTP 400.
        do {
            try await displays.match(id, width: 5000, height: 1000, hiDPI: true)
            XCTFail("Expected out-of-range match to throw")
        } catch let error as PlatformError {
            XCTAssertEqual(error.status, 400)
        }
    }
}
