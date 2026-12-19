import Darwin
import Foundation
import XCTest
@testable import TailRemote

final class PrivilegedInputDaemonTests: XCTestCase {
    func testIsAuthorizedPeerUID() {
        XCTAssertTrue(PrivilegedInputDaemon.isAuthorizedPeerUID(501, consoleUID: 501, hasConsoleUser: true))
        XCTAssertFalse(PrivilegedInputDaemon.isAuthorizedPeerUID(502, consoleUID: 501, hasConsoleUser: true))
        XCTAssertTrue(PrivilegedInputDaemon.isAuthorizedPeerUID(0, consoleUID: 501, hasConsoleUser: true))
        XCTAssertTrue(PrivilegedInputDaemon.isAuthorizedPeerUID(0, consoleUID: 0, hasConsoleUser: false))
        XCTAssertFalse(PrivilegedInputDaemon.isAuthorizedPeerUID(501, consoleUID: 0, hasConsoleUser: false))
        XCTAssertFalse(PrivilegedInputDaemon.isAuthorizedPeerUID(501, consoleUID: 501, hasConsoleUser: false))
    }

    func testBuildForwardLineRoundTripsValidJSONPayload() throws {
        var state = PrivilegedInputClient.LegacySessionState()
        let payload = Data(#"{"type":"key","action":"down","code":"KeyA","modifiers":2}"#.utf8)
        let line = try XCTUnwrap(PrivilegedInputClient.buildForwardLine(
            sessionID: "session-1",
            display: 42,
            data: payload,
            state: &state
        ))

        XCTAssertTrue(line.hasSuffix("\n"))
        let body = String(line.dropLast())
        XCTAssertFalse(body.contains("\n"))
        XCTAssertFalse(body.contains("\r"))

        let outer = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(body.utf8)) as? [String: Any])
        XCTAssertEqual(outer["session"] as? String, "session-1")
        XCTAssertEqual((outer["display"] as? NSNumber)?.uint32Value, 42)
        let inner = try XCTUnwrap(outer["payload"] as? [String: Any])
        XCTAssertEqual(inner["type"] as? String, "key")
        XCTAssertEqual(inner["action"] as? String, "down")
        XCTAssertEqual(inner["code"] as? String, "KeyA")
        XCTAssertEqual((inner["modifiers"] as? NSNumber)?.intValue, 2)
    }

    func testBuildForwardLineRejectsInjectedNDJSONFrameAndMalformedJSON() {
        var state = PrivilegedInputClient.LegacySessionState()

        let injectedLF = Data("{\"type\":\"key\"}\n{\"session\":\"victim\",\"action\":\"release\"}".utf8)
        XCTAssertNil(PrivilegedInputClient.buildForwardLine(
            sessionID: "s1",
            display: 1,
            data: injectedLF,
            state: &state
        ))

        let injectedCRLF = Data("{\"type\":\"key\"}\r\n{\"session\":\"victim\",\"action\":\"release\"}".utf8)
        XCTAssertNil(PrivilegedInputClient.buildForwardLine(
            sessionID: "s1",
            display: 1,
            data: injectedCRLF,
            state: &state
        ))

        let truncated = Data("{\"type\":\"key\"".utf8)
        XCTAssertNil(PrivilegedInputClient.buildForwardLine(
            sessionID: "s1",
            display: 1,
            data: truncated,
            state: &state
        ))

        let unescapedControl = Data("{\"type\":\"key\n\"}".utf8)
        XCTAssertNil(PrivilegedInputClient.buildForwardLine(
            sessionID: "s1",
            display: 1,
            data: unescapedControl,
            state: &state
        ))
    }

    func testBuildForwardLineEscapesNewlinesInsideStringsAndSessionID() throws {
        var state = PrivilegedInputClient.LegacySessionState()
        let payload = Data(#"{"type":"text","value":"line1\nline2\rline3"}"#.utf8)
        let line = try XCTUnwrap(PrivilegedInputClient.buildForwardLine(
            sessionID: "s1\"\n{\"action\":\"release\"}",
            display: 7,
            data: payload,
            state: &state
        ))

        XCTAssertTrue(line.hasSuffix("\n"))
        let body = String(line.dropLast())
        XCTAssertFalse(body.contains("\n"))
        XCTAssertFalse(body.contains("\r"))

        let outer = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(body.utf8)) as? [String: Any])
        XCTAssertEqual(outer["session"] as? String, "s1\"\n{\"action\":\"release\"}")
        let inner = try XCTUnwrap(outer["payload"] as? [String: Any])
        XCTAssertEqual(inner["value"] as? String, "line1\nline2\rline3")
    }

    func testProcessClientStreamRejectsDispatchReleasesHeldAndClosesAfterConsoleUserSwitch() throws {
        var fds: [Int32] = [-1, -1]
        XCTAssertEqual(socketpair(AF_UNIX, SOCK_STREAM, 0, &fds), 0)
        let serverFD = fds[0]
        let clientFD = fds[1]
        defer { Darwin.close(clientFD) }

        let stateLock = NSLock()
        var activeConsoleUID: uid_t = 501
        var dispatchedPayloads: [Data] = []
        var releaseAllCount = 0

        let firstDispatched = expectation(description: "first frame dispatched")
        let streamClosed = expectation(description: "client stream closed after user switch")

        DispatchQueue.global(qos: .userInitiated).async {
            PrivilegedInputDaemon.processClientStream(
                fd: serverFD,
                peerUID: 501,
                isAuthorized: { peerUID in
                    let currentConsoleUID = stateLock.withLock { activeConsoleUID }
                    return PrivilegedInputDaemon.isAuthorizedPeerUID(
                        peerUID,
                        consoleUID: currentConsoleUID,
                        hasConsoleUser: true
                    )
                },
                onRelease: { _ in },
                onDispatch: { _, _, payload in
                    stateLock.withLock {
                        dispatchedPayloads.append(payload)
                    }
                    firstDispatched.fulfill()
                },
                onReleaseAll: {
                    stateLock.withLock {
                        releaseAllCount += 1
                    }
                }
            )
            streamClosed.fulfill()
        }

        var legacyState = PrivilegedInputClient.LegacySessionState()
        let firstLine = try XCTUnwrap(PrivilegedInputClient.buildForwardLine(
            sessionID: "s1",
            display: 1,
            data: Data(#"{"type":"key","action":"down","code":"KeyA"}"#.utf8),
            state: &legacyState
        ))
        let firstBytes = Array(firstLine.utf8)
        XCTAssertEqual(Darwin.write(clientFD, firstBytes, firstBytes.count), firstBytes.count)
        wait(for: [firstDispatched], timeout: 2.0)

        stateLock.withLock {
            activeConsoleUID = 502
        }

        let secondLine = try XCTUnwrap(PrivilegedInputClient.buildForwardLine(
            sessionID: "s1",
            display: 1,
            data: Data(#"{"type":"key","action":"down","code":"KeyB"}"#.utf8),
            state: &legacyState
        ))
        let secondBytes = Array(secondLine.utf8)
        XCTAssertEqual(Darwin.write(clientFD, secondBytes, secondBytes.count), secondBytes.count)
        wait(for: [streamClosed], timeout: 2.0)

        let (dispatchedCount, releases) = stateLock.withLock { (dispatchedPayloads.count, releaseAllCount) }
        XCTAssertEqual(dispatchedCount, 1)
        XCTAssertEqual(releases, 1)

        var eofByte: UInt8 = 0
        XCTAssertEqual(Darwin.read(clientFD, &eofByte, 1), 0)
    }

    func testIdleClientRevokedReleasesHeldAndDisconnectsWithoutNewBytes() throws {
        var fds: [Int32] = [-1, -1]
        XCTAssertEqual(socketpair(AF_UNIX, SOCK_STREAM, 0, &fds), 0)
        let serverFD = fds[0]
        let clientFD = fds[1]
        defer { Darwin.close(clientFD) }

        let registry = PrivilegedInputDaemon.ActiveClientRegistry()
        let stateLock = NSLock()
        var activeConsoleUID: uid_t = 501
        var dispatchedCount = 0
        var releaseAllCount = 0

        let firstDispatched = expectation(description: "initial key-down dispatched")
        let streamClosed = expectation(description: "idle client disconnected on revocation")

        DispatchQueue.global(qos: .userInitiated).async {
            PrivilegedInputDaemon.processClientStream(
                fd: serverFD,
                peerUID: 501,
                registry: registry,
                isAuthorized: { peerUID in
                    let currentConsoleUID = stateLock.withLock { activeConsoleUID }
                    return PrivilegedInputDaemon.isAuthorizedPeerUID(
                        peerUID,
                        consoleUID: currentConsoleUID,
                        hasConsoleUser: true
                    )
                },
                onRelease: { _ in },
                onDispatch: { _, _, _ in
                    stateLock.withLock {
                        dispatchedCount += 1
                    }
                    firstDispatched.fulfill()
                },
                onReleaseAll: {
                    stateLock.withLock {
                        releaseAllCount += 1
                    }
                }
            )
            streamClosed.fulfill()
        }

        var legacyState = PrivilegedInputClient.LegacySessionState()
        let keyDownLine = try XCTUnwrap(PrivilegedInputClient.buildForwardLine(
            sessionID: "s1",
            display: 1,
            data: Data(#"{"type":"key","action":"down","code":"ShiftLeft"}"#.utf8),
            state: &legacyState
        ))
        let bytes = Array(keyDownLine.utf8)
        XCTAssertEqual(Darwin.write(clientFD, bytes, bytes.count), bytes.count)
        wait(for: [firstDispatched], timeout: 2.0)

        stateLock.withLock {
            activeConsoleUID = 502
        }
        let revoked = registry.revokeUnauthorized { peerUID in
            PrivilegedInputDaemon.isAuthorizedPeerUID(peerUID, consoleUID: 502, hasConsoleUser: true)
        }
        XCTAssertEqual(revoked, [serverFD])

        wait(for: [streamClosed], timeout: 2.0)

        let (dispatched, releases) = stateLock.withLock { (dispatchedCount, releaseAllCount) }
        XCTAssertEqual(dispatched, 1)
        XCTAssertEqual(releases, 1)

        var eofByte: UInt8 = 0
        XCTAssertEqual(Darwin.read(clientFD, &eofByte, 1), 0)
    }
}
