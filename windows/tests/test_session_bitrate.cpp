#include "rtc/Session.h"
#include <winsock2.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

namespace tv {

struct SessionBitrateTestAccess {
    static void startVideo(Session& s) {
        s.rateConfigured_ = true;
        s.startVideoLocked(VideoCodec::H264, H264Profile::Baseline, CaptureFitPolicy{});
    }
    static void onTargetBitrate(Session& s, uint32_t bps) {
        Session::onTargetBitrateCb(&s, bps);
    }
    static int videoTarget(Session& s) {
        std::lock_guard lock(s.videoMutex_);
        CHECK(s.video_ != nullptr);
        return s.video_->targetBitrate();
    }
    static int startBitrate(const Session& s) { return s.startBitrate_; }
    static int lastTarget(Session& s) {
        std::lock_guard lock(s.videoMutex_);
        return s.lastTargetBitrate_;
    }
    static int maxLimit(Session& s) {
        std::lock_guard lock(s.videoMutex_);
        return s.maxBitrateLimit_;
    }
    static bool hasTransportTarget(Session& s) {
        std::lock_guard lock(s.videoMutex_);
        return s.hasTransportTarget_;
    }
    static void onDataChannelMessage(Session& s, const uint8_t* data, size_t len) {
        Session::onDataChannelMessageCb(&s, data, len);
    }
    static void onDisconnected(Session& s) {
        Session::onDisconnectedCb(&s);
    }
};

} // namespace tv

namespace {

tv::Display makeTestDisplay() {
    tv::Display d{};
    d.id = "test-display";
    d.name = L"Test Display";
    d.bounds = RECT{0, 0, 1920, 1080};
    return d;
}

} // namespace

int main() {
    WSADATA wsa{};
    const int wsaRc = WSAStartup(MAKEWORD(2, 2), &wsa);
    CHECK(wsaRc == 0);

    tv::Rtc rtc;

    // 1. Pre-BWE startup and reconfiguration keep startup bitrate within cap.
    {
        tv::Session s(rtc, makeTestDisplay(), 60, 25000000);
        CHECK(s.valid());
        tv::SessionBitrateTestAccess::startVideo(s);
        const int startBps = tv::SessionBitrateTestAccess::startBitrate(s);
        CHECK(startBps > 4000000);
        CHECK(!tv::SessionBitrateTestAccess::hasTransportTarget(s));
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == startBps);

        bool ok = s.updateStream(120, std::nullopt);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == startBps);

        ok = s.updateStream(std::nullopt, 2000000);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 2000000);
        CHECK(tv::SessionBitrateTestAccess::lastTarget(s) == 2000000);
    }

    // 2. Early BWE callback before startVideoLocked is preserved when video starts.
    {
        tv::Session s(rtc, makeTestDisplay(), 60, 25000000);
        CHECK(s.valid());
        tv::SessionBitrateTestAccess::onTargetBitrate(s, 12000000u);
        CHECK(tv::SessionBitrateTestAccess::hasTransportTarget(s));
        tv::SessionBitrateTestAccess::startVideo(s);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 12000000);
    }

    // 3. Adapted-up transport target survives FPS and cap changes.
    {
        tv::Session s(rtc, makeTestDisplay(), 60, 25000000);
        CHECK(s.valid());
        tv::SessionBitrateTestAccess::startVideo(s);
        tv::SessionBitrateTestAccess::onTargetBitrate(s, 22000000u);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 22000000);

        bool ok = s.updateStream(120, std::nullopt);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 22000000);

        ok = s.updateStream(30, 50000000);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 22000000);
    }

    // 4. Reduced transport target is not overwritten by startBitrate on reconfiguration.
    {
        tv::Session s(rtc, makeTestDisplay(), 60, 25000000);
        CHECK(s.valid());
        tv::SessionBitrateTestAccess::startVideo(s);
        tv::SessionBitrateTestAccess::onTargetBitrate(s, 1800000u);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 1800000);

        bool ok = s.updateStream(120, std::nullopt);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 1800000);

        ok = s.updateStream(std::nullopt, 50000000);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 1800000);

        ok = s.updateStream(std::nullopt, 10000000);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 1800000);

        ok = s.updateStream(std::nullopt, 1000000);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 1000000);
        CHECK(tv::SessionBitrateTestAccess::lastTarget(s) == 1000000);
    }

    // 5. Boundary and uint32_t overflow clamping.
    {
        tv::Session s(rtc, makeTestDisplay(), 60, 25000000);
        CHECK(s.valid());
        tv::SessionBitrateTestAccess::startVideo(s);

        tv::SessionBitrateTestAccess::onTargetBitrate(s, 0u);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 300000);

        tv::SessionBitrateTestAccess::onTargetBitrate(s, 100000u);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 300000);

        tv::SessionBitrateTestAccess::onTargetBitrate(s, 0xFFFFFFFFu);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 25000000);

        bool ok = s.updateStream(std::nullopt, 100000);
        CHECK(ok);
        CHECK(tv::SessionBitrateTestAccess::maxLimit(s) == 300000);
        CHECK(tv::SessionBitrateTestAccess::videoTarget(s) == 300000);
    }

    // 6. Concurrent BWE callbacks and stream reconfigurations stay consistent.
    {
        tv::Session s(rtc, makeTestDisplay(), 60, 25000000);
        CHECK(s.valid());
        tv::SessionBitrateTestAccess::startVideo(s);

        std::atomic<bool> start{false};
        std::thread bweThread([&] {
            while (!start.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 4000; ++i) {
                const uint32_t bps = 500000u + static_cast<uint32_t>((i * 7919) % 39500000);
                tv::SessionBitrateTestAccess::onTargetBitrate(s, bps);
            }
        });
        std::thread cfgThread([&] {
            while (!start.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 4000; ++i) {
                const int fps = (i % 3 == 0) ? 30 : ((i % 3 == 1) ? 60 : 120);
                const int cap = 1000000 + ((i * 104729) % 49000000);
                const bool ok = s.updateStream(fps, cap);
                CHECK(ok);
            }
        });
        start.store(true, std::memory_order_release);
        bweThread.join();
        cfgThread.join();

        const int target = tv::SessionBitrateTestAccess::videoTarget(s);
        const int last = tv::SessionBitrateTestAccess::lastTarget(s);
        const int limit = tv::SessionBitrateTestAccess::maxLimit(s);
        CHECK(target == last);
        CHECK(target >= 300000 && target <= limit);
    }

    // 7. Disconnect releases held keys and mouse buttons immediately and ignores subsequent input.
    {
        struct Sink {
            std::mutex m;
            std::vector<INPUT> events;
            static void cb(void* ctx, UINT count, const INPUT* ev) {
                auto* self = static_cast<Sink*>(ctx);
                std::lock_guard lock(self->m);
                for (UINT i = 0; i < count; ++i) self->events.push_back(ev[i]);
            }
        } sink;
        {
            tv::Session s(rtc, makeTestDisplay(), 60, 25000000, false, &Sink::cb, &sink);
            CHECK(s.valid());
            const char keyDown[] = R"({"type":"key","action":"down","code":"KeyA"})";
            const char btnDown[] = R"({"type":"pointer","action":"down","button":0,"x":0.5,"y":0.5})";
            tv::SessionBitrateTestAccess::onDataChannelMessage(
                s, reinterpret_cast<const uint8_t*>(keyDown), sizeof(keyDown) - 1);
            tv::SessionBitrateTestAccess::onDataChannelMessage(
                s, reinterpret_cast<const uint8_t*>(btnDown), sizeof(btnDown) - 1);
            {
                std::lock_guard lock(sink.m);
                sink.events.clear();
            }
            tv::SessionBitrateTestAccess::onDisconnected(s);
            bool sawKeyUp = false, sawBtnUp = false;
            {
                std::lock_guard lock(sink.m);
                for (const auto& ev : sink.events) {
                    if (ev.type == INPUT_KEYBOARD && (ev.ki.dwFlags & KEYEVENTF_KEYUP)) sawKeyUp = true;
                    if (ev.type == INPUT_MOUSE && (ev.mi.dwFlags & MOUSEEVENTF_LEFTUP)) sawBtnUp = true;
                }
                sink.events.clear();
            }
            CHECK(sawKeyUp && sawBtnUp);
            tv::SessionBitrateTestAccess::onDataChannelMessage(
                s, reinterpret_cast<const uint8_t*>(keyDown), sizeof(keyDown) - 1);
            {
                std::lock_guard lock(sink.m);
                CHECK(sink.events.empty());
            }
        }
        // Destruction emits no duplicate releases.
        std::lock_guard lock(sink.m);
        CHECK(sink.events.empty());
    }

    WSACleanup();
    std::printf("test_session_bitrate: all tests passed\n");
    return 0;
}
