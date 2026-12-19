#include "media/VirtualDisplayPolicy.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

using namespace tv::vdd::policy;

static int g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

static uint32_t selectRefreshRate(std::initializer_list<uint32_t> candidates, uint32_t preferredHz) {
    uint32_t bestHz = 0;
    bool hasBest = false;
    for (uint32_t hz : candidates) {
        if (isBetterRefreshRate(hz, bestHz, hasBest, preferredHz)) {
            bestHz = hz;
            hasBest = true;
        }
    }
    return bestHz;
}

static void testPreferredRefreshRatePreservation() {
    CHECK(selectRefreshRate({60, 90, 120}, 120) == 120);
    CHECK(selectRefreshRate({120, 90, 60}, 120) == 120);
    CHECK(selectRefreshRate({60, 90, 120, 144}, 120) == 120);
    CHECK(selectRefreshRate({60, 90}, 120) == 90);
    CHECK(selectRefreshRate({60, 120}, 90) == 120);
    CHECK(selectRefreshRate({120, 60}, 90) == 120);
    CHECK(selectRefreshRate({60, 90, 120}, 60) == 60);
    CHECK(selectRefreshRate({0, 1, 60, 120}, 120) == 120);
    CHECK(selectRefreshRate({120, 0, 1}, 120) == 120);
}

static void testDefaultInitialCreationSelection() {
    CHECK(selectRefreshRate({60, 90, 120}, 0) == 60);
    CHECK(selectRefreshRate({120, 90, 60}, 0) == 60);
    CHECK(selectRefreshRate({60, 90, 120}, 1) == 60);
    CHECK(selectRefreshRate({50, 75}, 0) == 75);
    CHECK(selectRefreshRate({75, 50}, 0) == 75);
    CHECK(selectRefreshRate({0, 1, 75}, 0) == 75);
    CHECK(!isBetterRefreshRate(60, 60, true, 0));
    CHECK(!isBetterRefreshRate(120, 120, true, 120));
}

static void testCurrentModeSatisfactory() {
    CHECK(!isCurrentModeSatisfactory(1920, 1080, 60, 1920, 1080, 120));
    CHECK(isCurrentModeSatisfactory(1920, 1080, 120, 1920, 1080, 120));
    CHECK(isCurrentModeSatisfactory(1920, 1080, 60, 1920, 1080, 0));
    CHECK(isCurrentModeSatisfactory(1920, 1080, 60, 1920, 1080, 1));
    CHECK(!isCurrentModeSatisfactory(2560, 1440, 120, 1920, 1080, 120));
}

static void testSanitizeXmlRefreshRate() {
    CHECK(sanitizeXmlRefreshRate(0) == 60);
    CHECK(sanitizeXmlRefreshRate(1) == 60);
    CHECK(sanitizeXmlRefreshRate(10) == 60);
    CHECK(sanitizeXmlRefreshRate(23) == 60);
    CHECK(sanitizeXmlRefreshRate(24) == 24);
    CHECK(sanitizeXmlRefreshRate(60) == 60);
    CHECK(sanitizeXmlRefreshRate(90) == 90);
    CHECK(sanitizeXmlRefreshRate(120) == 120);
    CHECK(sanitizeXmlRefreshRate(144) == 144);
    CHECK(sanitizeXmlRefreshRate(240) == 240);
    CHECK(sanitizeXmlRefreshRate(480) == 480);
    CHECK(sanitizeXmlRefreshRate(481) == 60);
    CHECK(sanitizeXmlRefreshRate(999) == 60);
}

static void testDriverStatePolicy() {
    CHECK(isDevNodeDisabled(kDnHasProblem, kCmProbDisabled, true));
    CHECK(isDevNodeDisabled(kDnHasProblem | 0x00000001u, kCmProbDisabled, true));
    CHECK(!isDevNodeDisabled(kDnHasProblem, 0u, true));
    CHECK(!isDevNodeDisabled(kDnHasProblem, 10u, true));
    CHECK(!isDevNodeDisabled(0u, kCmProbDisabled, true));
    CHECK(!isDevNodeDisabled(kDnHasProblem, kCmProbDisabled, false));

    CHECK(mergeDriverNodeState(DriverState::NotInstalled, false) == DriverState::Installed);
    CHECK(mergeDriverNodeState(DriverState::NotInstalled, true) == DriverState::Disabled);
    CHECK(mergeDriverNodeState(DriverState::Disabled, true) == DriverState::Disabled);
    CHECK(mergeDriverNodeState(DriverState::Disabled, false) == DriverState::Installed);
    CHECK(mergeDriverNodeState(DriverState::Installed, true) == DriverState::Installed);
    CHECK(mergeDriverNodeState(DriverState::Installed, false) == DriverState::Installed);

    CHECK(std::strcmp(cliVddStatusLabel(false, false), "none") == 0);
    CHECK(std::strcmp(cliVddStatusLabel(true, false), "installed") == 0);
    CHECK(std::strcmp(cliVddStatusLabel(true, true), "disabled") == 0);
    CHECK(std::strcmp(cliVddStatusLabel(false, true), "disabled") == 0);
}

static void testAuthenticodeErrorFormatting() {
    auto untrusted = formatAuthenticodeFailureError(kCertEUntrustedRoot);
    CHECK(untrusted.find("0x800B0109") != std::string::npos);
    CHECK(untrusted.find("root certificates") != std::string::npos);

    auto chaining = formatAuthenticodeFailureError(kCertEChaining);
    CHECK(chaining.find("0x800B010A") != std::string::npos);
    CHECK(chaining.find("root certificates") != std::string::npos);

    auto genericSig = formatAuthenticodeFailureError(0x800B0100u);
    CHECK(genericSig.find("0x800B0100") != std::string::npos);
    CHECK(genericSig.find("root certificates") == std::string::npos);

    auto dllDetail = formatAuthenticodeFailureDetail("MttVDD.dll", kCertEUntrustedRoot);
    CHECK(dllDetail.find("MttVDD.dll") != std::string::npos);
    CHECK(dllDetail.find("0x800B0109") != std::string::npos);

    auto catDetail = formatAuthenticodeFailureDetail("MttVDD.cat", 0xE0000242u);
    CHECK(catDetail.find("MttVDD.cat") != std::string::npos);
    CHECK(catDetail.find("0xE0000242") != std::string::npos);
}

static void testPnputilExitClassification() {
    CHECK(isBenignPnputilExit(true, 0u));
    CHECK(isBenignPnputilExit(true, kErrNoMoreItems));
    CHECK(isBenignPnputilExit(true, kErrRebootRequired));
    CHECK(!isBenignPnputilExit(false, 0u));
    CHECK(!isBenignPnputilExit(true, 5u));
    CHECK(!isBenignPnputilExit(true, 0xE0000242u));
}

static void testInstallExitEncodingAndFormatting() {
    CHECK(kSetupApiTrustNotEstablished == 0xE0000242u);
    CHECK(kSetupApiPublisherNotTrusted == 0xE0000243u);
    CHECK(encodeVddInstallExit(InstallStage::DeviceBind, 0xE0000242u) == 0xE0000242u);
    CHECK(encodeVddInstallExit(InstallStage::DeviceBind, 0xE0000243u) == 0xE0000243u);
    CHECK(encodeVddInstallExit(InstallStage::DeviceBind, kCertEUntrustedRoot) == kCertEUntrustedRoot);

    const uint32_t packed = encodeVddInstallExit(InstallStage::DeviceBind, 5u);
    CHECK(packed != 5u);
    CHECK(isPackedVddExit(packed));
    CHECK(unpackVddExitStage(packed) == InstallStage::DeviceBind);
    CHECK(unpackVddExitWinErr(packed) == 5u);

    CHECK(encodeVddInstallExit(InstallStage::DeviceNotDetected, 0u) == 5u);

    auto trustErr = formatInstallExitError(0xE0000242u);
    CHECK(trustErr.find("0xE0000242") != std::string::npos);
    CHECK(trustErr.find("root certificates") != std::string::npos);

    auto pubErr = formatInstallExitError(0xE0000243u);
    CHECK(pubErr.find("0xE0000243") != std::string::npos);
    CHECK(pubErr.find("root certificates") != std::string::npos);

    auto packedErr = formatInstallExitError(packed);
    CHECK(packedErr.find("device-bind") != std::string::npos);
    CHECK(packedErr.find("5") != std::string::npos);

    auto modeErr = formatInstallExitError(6u);
    CHECK(modeErr.find("display mode") != std::string::npos);

    auto detail = formatInstallFailureDetail(InstallStage::DeviceBind, 0xE0000242u, true, kErrNoMoreItems);
    CHECK(detail.find("device-bind") != std::string::npos);
    CHECK(detail.find("0xE0000242") != std::string::npos);
    CHECK(detail.find("0x00000103") != std::string::npos);
}

int main() {
    testPreferredRefreshRatePreservation();
    testDefaultInitialCreationSelection();
    testCurrentModeSatisfactory();
    testSanitizeXmlRefreshRate();
    testDriverStatePolicy();
    testAuthenticodeErrorFormatting();
    testPnputilExitClassification();
    testInstallExitEncodingAndFormatting();
    std::printf("test_virtual_display_mode: %d checks passed\n", g_checks);
    return 0;
}
