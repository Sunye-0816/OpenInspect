// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include <iostream>

#include "camera_set.h"
#include "fake_cameras.h"
using namespace oi::cli;
#define CHECK(test)                                                     \
    do {                                                                \
        if (!(test)) {                                                  \
            std::cerr << "failed line " << __LINE__ << ": " #test "\n"; \
            return 1;                                                   \
        }                                                               \
    } while (false)

int main() {
    std::atomic<bool> stop{false};
    {
        fake::Bank one(1);
        one.cfg.reconnect_interval_ms = 50;
        CameraSet single(one.cfg, stop);
        std::vector<CameraEvent> events;
        auto notify = [&](const CameraEvent& event) {
            if (event.kind == CameraEventKind::kDisconnected) one.camera[0].offline = false;
        };
        CHECK(single.init(one.registry, events).ok() && single.connect(notify));
        for (int i = 0; i < 3; ++i) {
            one.camera[0].offline = true;
            CHECK(!single.discard().ok());
            single.close();
            notify({"box", CameraEventKind::kDisconnected, false, "offline"});
            const auto start = fake::Clock::now();
            CHECK(single.connect(notify));
            CHECK(fake::Clock::now() - start >=
                  std::chrono::milliseconds(one.cfg.reconnect_interval_ms));
        }
    }
    {
        fake::Bank command(2);
        for (auto& cam : command.cfg.cameras) cam.trigger = oi::CameraTrigger::kCommand;
        command.cfg.grab_timeout_ms = 15;
        CameraSet triggers(command.cfg, stop);
        std::vector<CameraEvent> events;
        auto notify = [](const CameraEvent&) {};
        CHECK(triggers.init(command.registry, events).ok() && triggers.connect(notify));
        Part part;
        CHECK(triggers.take(part, notify));
        command.camera[1].delay_ms = 1000;
        CHECK(triggers.take(part, notify) && !part.missing.empty());
        triggers.restartAll(notify);
        command.camera[1].delay_ms = 0;
        command.camera[0].shots = 100;
        CHECK(triggers.take(part, notify) && triggers.dropped() == 0);
    }
    fake::Bank bank(3);
    auto& cam = bank.camera;
    CameraSet set(bank.cfg, stop);
    std::vector<CameraEvent> events;
    auto notify = [&](const CameraEvent& e) { events.push_back(e); };
    CHECK(set.init(bank.registry, events).ok());
    CHECK(set.connect(notify));
    CHECK(events.size() == 3);
    Part part;
    auto complete = [&](int id) {
        if (!set.take(part, notify) || part.images.size() != 3) return false;
        int i = 0;
        for (auto& item : part.images)
            if (fake::number(item.frame.image, i++) != id) return false;
        return true;
    };
    constexpr std::int64_t ms = 1000000;
    auto t = fake::nowNs();
    // 最早的首包最后传完。相差恰好等于窗口。
    cam[0].send(1, t + 50 * ms);
    cam[1].send(1, t, 200);
    cam[2].send(1, t + ms);
    CHECK(complete(1));
    CHECK(part.earliest_ns == t && part.images.front().offset_ms == 50);
    CHECK(set.pairing()->max_offset_ms == 50 && !set.pairing()->min_interval_ms);

    // A、C 差得远，B 稍后才取到；不能先单独丢 A。
    t += 200 * ms;
    cam[0].send(2, t);
    cam[2].send(3, t + 300 * ms);
    cam[1].send(2, t + ms, 30);
    CHECK(set.take(part, notify) && part.missing == std::vector<std::string>{"cam2"});
    cam[0].send(3, t + 298 * ms);
    cam[1].send(3, t + 299 * ms);
    CHECK(complete(3));
    CHECK(set.pairing()->max_offset_ms == 50 && set.pairing()->min_interval_ms == 150);

    // 早过了截止时间，驱动队列里的同伴仍能凑齐；连缺两张和多出一张。
    t -= 5000 * ms;
    for (int i = 4; i <= 7; ++i) {
        cam[0].send(i, t + i * 200 * ms);
        if (i != 4 && i != 5) cam[1].send(i, t + i * 200 * ms);
        cam[2].send(i, t + i * 200 * ms);
        if (i == 6) cam[1].send(66, t + i * 200 * ms + 100 * ms);
    }
    for (int i = 0; i < 2; ++i)
        CHECK(set.take(part, notify) && part.missing == std::vector<std::string>{"cam1"});
    CHECK(complete(6));
    CHECK(set.take(part, notify) && part.missing == (std::vector<std::string>{"cam0", "cam2"}));
    CHECK(complete(7));
    CHECK(set.pairing()->min_interval_ms == 100);
    cam[0].send(8, t + 2000 * ms);
    CHECK(set.take(part, notify) && part.missing.size() == 2);
    for (auto& sensor : cam) sensor.send(9, 0);
    CHECK(complete(9) && part.earliest_ns > 0);
    return 0;
}
