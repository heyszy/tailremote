import Foundation
import ServiceManagement
import XCTest
@testable import TailRemote

@MainActor
final class ServiceSettingsTests: XCTestCase {
    private struct CapturedError: Equatable {
        let tag: String
        let title: String
        let summary: String
        let context: String
        let rawError: String
        let status: String
    }

    private func makeViewModel() -> HubViewModel {
        HubViewModel(
            host: HostController(),
            onSyncTailnet: { $0() },
            onOpenPeer: { _ in },
            onPeersUpdated: { _ in },
            readRecent: { [:] }
        )
    }

    private func drainMain(until condition: @escaping @MainActor () -> Bool, timeout: TimeInterval = 1.0) {
        let deadline = Date().addingTimeInterval(timeout)
        while !condition() && Date() < deadline {
            RunLoop.main.run(mode: .default, before: Date().addingTimeInterval(0.01))
        }
    }

    func testLaunchAtLoginRegistrationFailurePresentsErrorAndKeepsCheckboxOff() {
        let model = makeViewModel()
        var status: SMAppService.Status = .notRegistered
        var presented: [CapturedError] = []
        var openedSettings = 0

        model.serviceHooks = HubViewModel.ServiceHooks(
            launchAtLoginStatus: { status },
            setLaunchAtLogin: { _ in
                throw NSError(domain: "SMAppServiceErrorDomain", code: 1, userInfo: [NSLocalizedDescriptionKey: "Operation not permitted"])
            },
            lockScreenStatus: { .notRegistered },
            setLockScreen: { _ in },
            openLoginItemsSettings: { openedSettings += 1 },
            presentError: { tag, title, summary, context, rawError, status in
                presented.append(CapturedError(tag: tag, title: title, summary: summary, context: context, rawError: rawError, status: status))
            }
        )
        model.refreshLocal()
        XCTAssertFalse(model.launchAtLogin)

        model.setLaunchAtLogin(true)
        drainMain { !presented.isEmpty }

        XCTAssertEqual(presented.count, 1)
        XCTAssertEqual(presented[0].tag, "launch-at-login-error")
        XCTAssertEqual(presented[0].title, AppLanguage.t("alert.launchAtLoginFailed"))
        XCTAssertEqual(presented[0].summary, AppLanguage.t("alert.launchAtLoginSummary"))
        XCTAssertTrue(presented[0].rawError.contains("SMAppServiceErrorDomain (1)"))
        XCTAssertTrue(presented[0].rawError.contains("Operation not permitted"))
        XCTAssertTrue(presented[0].status.contains("action=enable"))
        XCTAssertTrue(presented[0].status.contains("status=notRegistered"))
        XCTAssertEqual(openedSettings, 0)
        XCTAssertFalse(model.launchAtLogin)
        status = .enabled
        model.refreshLocal()
        XCTAssertTrue(model.launchAtLogin)
    }

    func testRemoteUnlockRegistrationFailurePresentsErrorAndKeepsCheckboxOff() {
        let model = makeViewModel()
        var presented: [CapturedError] = []

        model.serviceHooks = HubViewModel.ServiceHooks(
            launchAtLoginStatus: { .notRegistered },
            setLaunchAtLogin: { _ in },
            lockScreenStatus: { .notFound },
            setLockScreen: { _ in
                throw NSError(domain: "SMAppServiceErrorDomain", code: 2, userInfo: [NSLocalizedDescriptionKey: "Plist not found"])
            },
            openLoginItemsSettings: {},
            presentError: { tag, title, summary, context, rawError, status in
                presented.append(CapturedError(tag: tag, title: title, summary: summary, context: context, rawError: rawError, status: status))
            }
        )
        model.refreshLocal()
        XCTAssertFalse(model.lockScreenAccess)

        model.setLockScreenAccess(true)
        drainMain { !presented.isEmpty }

        XCTAssertEqual(presented.count, 1)
        XCTAssertEqual(presented[0].tag, "remote-unlock-error")
        XCTAssertEqual(presented[0].title, AppLanguage.t("alert.remoteUnlockFailed"))
        XCTAssertEqual(presented[0].summary, AppLanguage.t("alert.remoteUnlockSummary"))
        XCTAssertTrue(presented[0].rawError.contains("SMAppServiceErrorDomain (2)"))
        XCTAssertTrue(presented[0].status.contains("action=enable"))
        XCTAssertTrue(presented[0].status.contains("status=notFound"))
        XCTAssertTrue(presented[0].status.contains("plist=\(PrivilegedDaemonService.plistName)"))
        XCTAssertFalse(model.lockScreenAccess)
    }

    func testUnregistrationFailurePresentsDisableErrorAndKeepsCheckboxOn() {
        let model = makeViewModel()
        var presented: [CapturedError] = []

        model.serviceHooks = HubViewModel.ServiceHooks(
            launchAtLoginStatus: { .enabled },
            setLaunchAtLogin: { _ in
                throw NSError(domain: "SMAppServiceErrorDomain", code: 3, userInfo: [NSLocalizedDescriptionKey: "Unregister failed"])
            },
            lockScreenStatus: { .enabled },
            setLockScreen: { _ in
                throw NSError(domain: "SMAppServiceErrorDomain", code: 4, userInfo: [NSLocalizedDescriptionKey: "Daemon unregister failed"])
            },
            openLoginItemsSettings: {},
            presentError: { tag, title, summary, context, rawError, status in
                presented.append(CapturedError(tag: tag, title: title, summary: summary, context: context, rawError: rawError, status: status))
            }
        )
        model.refreshLocal()
        XCTAssertTrue(model.launchAtLogin)
        XCTAssertTrue(model.lockScreenAccess)

        model.setLaunchAtLogin(false)
        model.setLockScreenAccess(false)
        drainMain { presented.count == 2 }

        XCTAssertEqual(presented.count, 2)
        XCTAssertTrue(presented.allSatisfy { $0.status.contains("action=disable") && $0.status.contains("status=enabled") })
        XCTAssertTrue(model.launchAtLogin)
        XCTAssertTrue(model.lockScreenAccess)
    }

    func testRequiresApprovalOpensSettingsAndPresentsGuidanceForBothThrowingAndNonThrowing() {
        let model = makeViewModel()
        var presented: [CapturedError] = []
        var openedSettings = 0

        model.serviceHooks = HubViewModel.ServiceHooks(
            launchAtLoginStatus: { .requiresApproval },
            setLaunchAtLogin: { _ in
                throw NSError(domain: "SMAppServiceErrorDomain", code: 1, userInfo: [NSLocalizedDescriptionKey: "Requires approval"])
            },
            lockScreenStatus: { .requiresApproval },
            setLockScreen: { _ in },
            openLoginItemsSettings: { openedSettings += 1 },
            presentError: { tag, title, summary, context, rawError, status in
                presented.append(CapturedError(tag: tag, title: title, summary: summary, context: context, rawError: rawError, status: status))
            }
        )
        model.refreshLocal()

        model.setLaunchAtLogin(true)
        model.setLockScreenAccess(true)
        drainMain { presented.count == 2 }

        XCTAssertEqual(openedSettings, 2)
        XCTAssertEqual(presented.count, 2)
        XCTAssertTrue(presented.allSatisfy { $0.summary == AppLanguage.t("alert.loginItemRequiresApproval") })
        XCTAssertTrue(presented.allSatisfy { $0.status.contains("status=requiresApproval") })
        XCTAssertFalse(model.launchAtLogin)
        XCTAssertFalse(model.lockScreenAccess)
    }

    func testSuccessfulRegistrationUpdatesCheckboxesWithoutAlert() {
        let model = makeViewModel()
        var launchStatus: SMAppService.Status = .notRegistered
        var daemonStatus: SMAppService.Status = .notRegistered
        var presentedCount = 0

        model.serviceHooks = HubViewModel.ServiceHooks(
            launchAtLoginStatus: { launchStatus },
            setLaunchAtLogin: { enabled in launchStatus = enabled ? .enabled : .notRegistered },
            lockScreenStatus: { daemonStatus },
            setLockScreen: { enabled in daemonStatus = enabled ? .enabled : .notRegistered },
            openLoginItemsSettings: {},
            presentError: { _, _, _, _, _, _ in presentedCount += 1 }
        )
        model.refreshLocal()
        XCTAssertFalse(model.launchAtLogin)
        XCTAssertFalse(model.lockScreenAccess)

        model.setLaunchAtLogin(true)
        model.setLockScreenAccess(true)
        drainMain { model.launchAtLogin && model.lockScreenAccess }

        XCTAssertTrue(model.launchAtLogin)
        XCTAssertTrue(model.lockScreenAccess)
        XCTAssertEqual(presentedCount, 0)
    }
}
