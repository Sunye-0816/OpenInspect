// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli live 异步存图器与文件名规则（apps/oi_cli/live_saver.h）的单元测试（不依赖 OpenCV /
// Aravis）。 退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include "live_saver.h"
#include "oi/station.h"

namespace {

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            g_failures.fetch_add(1, std::memory_order_relaxed);                        \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& prefix) {
        std::random_device rd;
        const std::uint64_t nonce =
            (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        path = std::filesystem::temp_directory_path() / (prefix + "_" + std::to_string(nonce));
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

oi::cli::CycleResult makeResult(const std::string& station_id, std::uint64_t seq,
                                oi::cli::CycleOutcome outcome, int width = 8, int height = 8) {
    oi::cli::CycleResult r;
    r.station_id = station_id;
    r.seq = seq;
    r.frame_id = seq;
    r.outcome = outcome;
    r.image = oi::Image::allocate(width, height, 1, oi::PixelDepth::kU8);
    return r;
}

oi::Status dummyWriteFile(const std::string& utf8_path, const oi::Image& /*image*/) {
    std::ofstream ofs(std::filesystem::u8path(utf8_path), std::ios::binary);
    if (!ofs) return {oi::StatusCode::kUnavailable, "cannot open " + utf8_path};
    ofs << "PNG";
    return oi::Status::Ok();
}

void testFileNameFormatAndMatch() {
    const auto now = std::chrono::system_clock::now();
    const std::string n1 =
        oi::cli::formatLiveImageFileName(now, "top", 1, oi::cli::CycleOutcome::kPass);
    const std::string n2 =
        oi::cli::formatLiveImageFileName(now, "line_1_side", 42, oi::cli::CycleOutcome::kFail);
    const std::string n3 =
        oi::cli::formatLiveImageFileName(now, "camA", 999, oi::cli::CycleOutcome::kNone);
    const std::string n4 =
        oi::cli::formatLiveImageFileName(now, "cam_b", 7, oi::cli::CycleOutcome::kError);

    CHECK(oi::cli::isLiveSavedImageName(n1));
    CHECK(oi::cli::isLiveSavedImageName(n2));
    CHECK(oi::cli::isLiveSavedImageName(n3));
    CHECK(oi::cli::isLiveSavedImageName(n4));

    // 手动样例（含解析工位 ID，覆盖工位 ID 带下划线）与非法样例
    std::string parsed_id;
    CHECK(oi::cli::parseLiveSavedImageName("20261210_023512_045_top_12_FAIL.png", &parsed_id) &&
          parsed_id == "top");
    CHECK(oi::cli::parseLiveSavedImageName("20261210_023512_045_cam_top_1_999_ERROR.png",
                                           &parsed_id) &&
          parsed_id == "cam_top_1");
    CHECK(!oi::cli::parseLiveSavedImageName("other.png", &parsed_id) && parsed_id.empty());
    CHECK(!oi::cli::isLiveSavedImageName("keep.txt"));
    CHECK(!oi::cli::isLiveSavedImageName("20261210_023512_04_top_1_PASS.png"));
    CHECK(!oi::cli::isLiveSavedImageName("20261210_023512_045_1bad_1_PASS.png"));
    CHECK(!oi::cli::isLiveSavedImageName("20261210_023512_045_top_1_OK.png"));
    CHECK(!oi::cli::isLiveSavedImageName("20261210_023512_045_top__PASS.png"));
    CHECK(!oi::cli::isLiveSavedImageName("20261210_023512_045__1_PASS.png"));
    CHECK(!oi::cli::isLiveSavedImageName("20261210_023512_045_top_1_PASS.jpg"));
}

void testShouldSavePolicy() {
    using oi::SaveImagesWhen;
    using oi::cli::CycleOutcome;
    using oi::cli::shouldSaveImage;

    CHECK(!shouldSaveImage(SaveImagesWhen::kNever, CycleOutcome::kPass));
    CHECK(!shouldSaveImage(SaveImagesWhen::kNever, CycleOutcome::kFail));
    CHECK(!shouldSaveImage(SaveImagesWhen::kNever, CycleOutcome::kNone));
    CHECK(!shouldSaveImage(SaveImagesWhen::kNever, CycleOutcome::kError));

    CHECK(!shouldSaveImage(SaveImagesWhen::kNg, CycleOutcome::kPass));
    CHECK(shouldSaveImage(SaveImagesWhen::kNg, CycleOutcome::kFail));
    CHECK(!shouldSaveImage(SaveImagesWhen::kNg, CycleOutcome::kNone));
    CHECK(shouldSaveImage(SaveImagesWhen::kNg, CycleOutcome::kError));

    CHECK(shouldSaveImage(SaveImagesWhen::kAll, CycleOutcome::kPass));
    CHECK(shouldSaveImage(SaveImagesWhen::kAll, CycleOutcome::kFail));
    CHECK(shouldSaveImage(SaveImagesWhen::kAll, CycleOutcome::kNone));
    CHECK(shouldSaveImage(SaveImagesWhen::kAll, CycleOutcome::kError));
}

void testMaxFilesRotationPreservesOtherFiles() {
    TempDir tmp("oi_live_saver_rot");
    namespace fs = std::filesystem;

    // 预置 2 张旧的符合命名规则的图，以及 2 个无关文件（不得被删除）。
    const fs::path old1 = tmp.path / "20250101_000000_000_top_1_PASS.png";
    const fs::path old2 = tmp.path / "20250101_000001_000_top_2_PASS.png";
    const fs::path keep_txt = tmp.path / "keep.txt";
    const fs::path other_png = tmp.path / "reference.png";
    for (const auto& p : {old1, old2, keep_txt, other_png}) {
        std::ofstream ofs(p);
        ofs << "seed";
    }

    oi::StationFile sf;
    oi::StationConfig cfg;
    cfg.id = "top";
    cfg.save_when = oi::SaveImagesWhen::kAll;
    cfg.save_dir = tmp.path.u8string();
    cfg.save_max_files = 2;
    sf.stations.push_back(cfg);

    oi::cli::LiveImageSaver saver;
    CHECK(saver.init(sf, &dummyWriteFile).ok());

    const auto base_tp = std::chrono::system_clock::now();
    saver.enqueue(0, makeResult("top", 1, oi::cli::CycleOutcome::kPass), base_tp);
    saver.enqueue(0, makeResult("top", 2, oi::cli::CycleOutcome::kFail),
                  base_tp + std::chrono::milliseconds(10));
    saver.enqueue(0, makeResult("top", 3, oi::cli::CycleOutcome::kError),
                  base_tp + std::chrono::milliseconds(20));
    saver.stop();

    const auto counts = saver.totalCounts();
    CHECK(counts.size() == 1);
    if (counts.size() == 1) {
        CHECK(counts[0].saved == 3);
        CHECK(counts[0].dropped == 0);
    }

    // 2 张旧匹配图已被删掉，目录里只保留最新的 2 张匹配图，2 个无关文件完好无损。
    CHECK(!fs::exists(old1));
    CHECK(!fs::exists(old2));
    CHECK(fs::exists(keep_txt));
    CHECK(fs::exists(other_png));

    int matching_pngs = 0;
    for (const auto& entry : fs::directory_iterator(tmp.path)) {
        const std::string name = entry.path().filename().u8string();
        if (oi::cli::isLiveSavedImageName(name)) {
            ++matching_pngs;
        }
    }
    CHECK(matching_pngs == 2);

    // 轮转时遇到无法删除的路径，仍要继续清理后面的旧图。
    CHECK(saver.init(sf, &dummyWriteFile).ok());
    auto blocked =
        tmp.path / oi::cli::formatLiveImageFileName(base_tp + std::chrono::milliseconds(10), "top",
                                                    2, oi::cli::CycleOutcome::kFail);
    fs::remove(blocked);
    fs::create_directory(blocked);
    std::ofstream(blocked / "busy") << "busy";
    saver.enqueue(0, makeResult("top", 4, oi::cli::CycleOutcome::kPass));
    saver.enqueue(0, makeResult("top", 5, oi::cli::CycleOutcome::kPass));
    saver.stop();
    CHECK(!fs::exists(tmp.path /
                      oi::cli::formatLiveImageFileName(base_tp + std::chrono::milliseconds(20),
                                                       "top", 3, oi::cli::CycleOutcome::kError)));
}

void testSharedDirRotationScopedPerStation() {
    TempDir tmp("oi_live_saver_shared");
    namespace fs = std::filesystem;

    // 预置两个工位（top、side）上次运行各自留下的 2 张旧图，以及 1 个无关文件。
    const fs::path top_old1 = tmp.path / "20250101_000000_000_top_1_PASS.png";
    const fs::path side_old1 = tmp.path / "20250101_000001_000_side_1_PASS.png";
    const fs::path top_old2 = tmp.path / "20250101_000002_000_top_2_PASS.png";
    const fs::path side_old2 = tmp.path / "20250101_000003_000_side_2_PASS.png";
    const fs::path keep_txt = tmp.path / "keep.txt";
    for (const auto& p : {top_old1, side_old1, top_old2, side_old2, keep_txt}) {
        std::ofstream ofs(p);
        ofs << "seed";
    }

    auto makeSharedStations = [&](int top_max, int side_max) {
        oi::StationFile sf;
        oi::StationConfig top_cfg;
        top_cfg.id = "top";
        top_cfg.save_when = oi::SaveImagesWhen::kAll;
        top_cfg.save_dir = tmp.path.u8string();
        top_cfg.save_max_files = top_max;
        sf.stations.push_back(top_cfg);

        oi::StationConfig side_cfg;
        side_cfg.id = "side";
        side_cfg.save_when = oi::SaveImagesWhen::kAll;
        side_cfg.save_dir = tmp.path.u8string();
        side_cfg.save_max_files = side_max;
        sf.stations.push_back(side_cfg);
        return sf;
    };

    // 阶段 1（重启后仅 top 存 1 张）：top 应只删 top_old1、保留 top_old2 和新图（共 2 张）；
    // side 的 2 张旧图和 keep.txt 一张都不能少。
    {
        oi::cli::LiveImageSaver saver;
        CHECK(saver.init(makeSharedStations(2, 2), &dummyWriteFile).ok());
        const auto tp = std::chrono::system_clock::now();
        saver.enqueue(0, makeResult("top", 1, oi::cli::CycleOutcome::kFail), tp);
        saver.stop();
    }
    CHECK(!fs::exists(top_old1));
    CHECK(fs::exists(top_old2));
    CHECK(fs::exists(side_old1));
    CHECK(fs::exists(side_old2));
    CHECK(fs::exists(keep_txt));

    // 阶段 2（再次重启，top 的 max_files=2 存 3 张，side 的 max_files=3 存 2 张）：
    // 每个工位最终保留张数各自等于自己的 max_files，互不误删。
    {
        oi::cli::LiveImageSaver saver;
        CHECK(saver.init(makeSharedStations(2, 3), &dummyWriteFile).ok());
        const auto base_tp = std::chrono::system_clock::now() + std::chrono::seconds(1);
        for (std::uint64_t seq = 1; seq <= 3; ++seq) {
            saver.enqueue(0, makeResult("top", seq, oi::cli::CycleOutcome::kPass),
                          base_tp + std::chrono::milliseconds(static_cast<int>(seq * 10)));
        }
        for (std::uint64_t seq = 1; seq <= 2; ++seq) {
            saver.enqueue(1, makeResult("side", seq, oi::cli::CycleOutcome::kFail),
                          base_tp + std::chrono::milliseconds(static_cast<int>(seq * 10 + 5)));
        }
        saver.stop();
    }

    CHECK(!fs::exists(top_old2));
    CHECK(!fs::exists(side_old1));
    CHECK(fs::exists(side_old2));
    CHECK(fs::exists(keep_txt));

    int top_count = 0;
    int side_count = 0;
    for (const auto& entry : fs::directory_iterator(tmp.path)) {
        const std::string name = entry.path().filename().u8string();
        std::string sid;
        if (oi::cli::parseLiveSavedImageName(name, &sid)) {
            if (sid == "top") ++top_count;
            if (sid == "side") ++side_count;
        }
    }
    CHECK(top_count == 2);
    CHECK(side_count == 3);
}

void testQueueFullDropsWithoutBlockingAndNgFilter() {
    TempDir tmp("oi_live_saver_q");

    oi::StationFile sf;
    oi::StationConfig cfg;
    cfg.id = "ng_st";
    cfg.save_when = oi::SaveImagesWhen::kNg;
    cfg.save_dir = tmp.path.u8string();
    cfg.save_max_files = 0;
    sf.stations.push_back(cfg);

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool first_entered = false;
    bool allow_finish = false;

    oi::cli::LiveImageSaver saver;
    CHECK(saver
              .init(
                  sf,
                  [&](const std::string& path, const oi::Image& img) -> oi::Status {
                      {
                          std::unique_lock<std::mutex> lock(gate_mu);
                          if (!first_entered) {
                              first_entered = true;
                              gate_cv.notify_all();
                              gate_cv.wait(lock, [&]() { return allow_finish; });
                          }
                      }
                      return dummyWriteFile(path, img);
                  },
                  {}, /*max_queue_size=*/2)
              .ok());

    const auto tp = std::chrono::system_clock::now();
    // PASS / NONE 在 kNg 下应被直接过滤，既不入队也不计丢弃。
    saver.enqueue(0, makeResult("ng_st", 1, oi::cli::CycleOutcome::kPass), tp);
    saver.enqueue(0, makeResult("ng_st", 2, oi::cli::CycleOutcome::kNone), tp);

    // 第 1 张 FAIL 被后台线程取出后卡在 gate 里。
    saver.enqueue(0, makeResult("ng_st", 3, oi::cli::CycleOutcome::kFail), tp);
    {
        std::unique_lock<std::mutex> lock(gate_mu);
        CHECK(gate_cv.wait_for(lock, std::chrono::seconds(3), [&]() { return first_entered; }));
    }

    // 队列上限为 2：再入队 5 张（4、5 占满队列，6、7、8 立即被丢弃且不阻塞）。
    for (std::uint64_t seq = 4; seq <= 8; ++seq) {
        saver.enqueue(0, makeResult("ng_st", seq, oi::cli::CycleOutcome::kFail),
                      tp + std::chrono::milliseconds(static_cast<int>(seq)));
    }

    {
        std::lock_guard<std::mutex> lock(gate_mu);
        allow_finish = true;
    }
    gate_cv.notify_all();

    // stop() 必须把队列里剩下的 2 张也写完再返回。
    saver.stop();

    const auto total = saver.totalCounts();
    CHECK(total.size() == 1);
    if (total.size() == 1) {
        CHECK(total[0].saved == 3);
        CHECK(total[0].dropped == 3);
    }
    const auto iv1 = saver.takeIntervalCounts();
    CHECK(iv1.size() == 1 && iv1[0].saved == 3 && iv1[0].dropped == 3);
    const auto iv2 = saver.takeIntervalCounts();
    CHECK(iv2.size() == 1 && iv2[0].saved == 0 && iv2[0].dropped == 0);

    // 再次运行从第一件开始抽样，FAIL 不占 PASS 和 NONE 的名额。
    using oi::cli::CycleOutcome;
    sf.stations[0].save_ok_every = 10;
    for (int run = 0; run < 2; ++run) {
        CHECK(saver.init(sf, &dummyWriteFile).ok());
        for (int i = 1; i <= 21; ++i) {
            saver.enqueue(0, makeResult("ng_st", 2 * i - 1,
                                        i == 1 ? CycleOutcome::kNone : CycleOutcome::kPass));
            saver.enqueue(0, makeResult("ng_st", 2 * i, CycleOutcome::kFail));
        }
        saver.stop();
        CHECK(saver.totalCounts()[0].saved == 24);
    }
}

void testByteCapDropsBeforeCountCapAndPendingCount() {
    TempDir tmp("oi_live_saver_bytes");

    oi::StationFile sf;
    oi::StationConfig cfg;
    cfg.id = "cam";
    cfg.save_when = oi::SaveImagesWhen::kAll;
    cfg.save_dir = tmp.path.u8string();
    cfg.save_max_files = 0;
    sf.stations.push_back(cfg);

    // 校验 max_queue_bytes == 0 报错。
    {
        oi::cli::LiveImageSaver bad;
        CHECK(bad.init(sf, &dummyWriteFile, {}, 64, 0).code() == oi::StatusCode::kInvalidArgument);
    }

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool first_entered = false;
    bool allow_finish = false;

    // 每张图 20x10 U8 = 200 字节；张数上限 64、字节上限 450（队列里最多放 2 张 = 400 字节）。
    oi::cli::LiveImageSaver saver;
    CHECK(saver
              .init(
                  sf,
                  [&](const std::string& path, const oi::Image& img) -> oi::Status {
                      {
                          std::unique_lock<std::mutex> lock(gate_mu);
                          if (!first_entered) {
                              first_entered = true;
                              gate_cv.notify_all();
                              gate_cv.wait(lock, [&]() { return allow_finish; });
                          }
                      }
                      return dummyWriteFile(path, img);
                  },
                  {}, /*max_queue_size=*/64, /*max_queue_bytes=*/450)
              .ok());

    const auto tp = std::chrono::system_clock::now();
    // 第 1 张被后台线程取出后卡在闸门里，pendingCount 应为 1。
    saver.enqueue(0, makeResult("cam", 1, oi::cli::CycleOutcome::kPass, 20, 10), tp);
    {
        std::unique_lock<std::mutex> lock(gate_mu);
        CHECK(gate_cv.wait_for(lock, std::chrono::seconds(3), [&]() { return first_entered; }));
    }
    CHECK(saver.pendingCount() == 1);

    // 再入队 5 张 200 字节的图：第 2、3 张入队（400 <= 450），第 4、5、6 张按字节上限丢弃。
    for (std::uint64_t seq = 2; seq <= 6; ++seq) {
        saver.enqueue(0, makeResult("cam", seq, oi::cli::CycleOutcome::kPass, 20, 10),
                      tp + std::chrono::milliseconds(static_cast<int>(seq)));
    }
    // 正在写的 1 张 + 队列中的 2 张 = 3 张待完成。
    CHECK(saver.pendingCount() == 3);

    {
        std::lock_guard<std::mutex> lock(gate_mu);
        allow_finish = true;
    }
    gate_cv.notify_all();

    saver.stop();
    CHECK(saver.pendingCount() == 0);

    const auto total = saver.totalCounts();
    CHECK(total.size() == 1);
    if (total.size() == 1) {
        CHECK(total[0].saved == 3);
        CHECK(total[0].dropped == 3);
    }
}

void testEmptyQueueAcceptsOversizedImage() {
    TempDir tmp("oi_live_saver_oversize");

    oi::StationFile sf;
    oi::StationConfig cfg;
    cfg.id = "big";
    cfg.save_when = oi::SaveImagesWhen::kAll;
    cfg.save_dir = tmp.path.u8string();
    cfg.save_max_files = 0;
    sf.stations.push_back(cfg);

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool first_entered = false;
    bool allow_finish = false;

    // 字节上限 100，小于单张大图（32x32 = 1024 字节）。
    oi::cli::LiveImageSaver saver;
    CHECK(saver
              .init(
                  sf,
                  [&](const std::string& path, const oi::Image& img) -> oi::Status {
                      {
                          std::unique_lock<std::mutex> lock(gate_mu);
                          if (!first_entered) {
                              first_entered = true;
                              gate_cv.notify_all();
                              gate_cv.wait(lock, [&]() { return allow_finish; });
                          }
                      }
                      return dummyWriteFile(path, img);
                  },
                  {}, /*max_queue_size=*/64, /*max_queue_bytes=*/100)
              .ok());

    const auto tp = std::chrono::system_clock::now();
    // 第 1 张小图被后台线程取出并卡在闸门里，此时队列为空。
    saver.enqueue(0, makeResult("big", 1, oi::cli::CycleOutcome::kPass, 8, 8), tp);
    {
        std::unique_lock<std::mutex> lock(gate_mu);
        CHECK(gate_cv.wait_for(lock, std::chrono::seconds(3), [&]() { return first_entered; }));
    }

    // 队列为空时，哪怕单张 1024 字节超过 100 字节上限也必须收下。
    saver.enqueue(0, makeResult("big", 2, oi::cli::CycleOutcome::kPass, 32, 32),
                  tp + std::chrono::milliseconds(10));
    CHECK(saver.pendingCount() == 2);

    // 队列已非空且已超过字节上限，紧接着来的小图（64 字节）必须被丢弃。
    saver.enqueue(0, makeResult("big", 3, oi::cli::CycleOutcome::kPass, 8, 8),
                  tp + std::chrono::milliseconds(20));
    CHECK(saver.pendingCount() == 2);

    {
        std::lock_guard<std::mutex> lock(gate_mu);
        allow_finish = true;
    }
    gate_cv.notify_all();

    saver.stop();
    CHECK(saver.pendingCount() == 0);

    const auto total = saver.totalCounts();
    CHECK(total.size() == 1);
    if (total.size() == 1) {
        CHECK(total[0].saved == 2);
        CHECK(total[0].dropped == 1);
    }
}

void testSavedPart() {
    namespace fs = std::filesystem;
    using namespace oi::cli;
    TempDir tmp("oi_multi_save");
    auto make = [](std::uint64_t seq) {
        auto result = makeResult("box", seq, CycleOutcome::kPass);
        for (const auto& input : {"top", "side_2"})
            result.images.push_back({input, seq, 0, result.image});
        return result;
    };
    const auto tp = std::chrono::system_clock::now();
    auto name = formatLiveImageFileName(tp, "box", 1, CycleOutcome::kPass, "side_2");
    std::string id, input, prefix;
    CHECK(parseLiveSavedImageName(name, &id, &input, &prefix));
    CHECK(id == "box" && input == "side_2" && name == prefix + ".side_2.png");
    CHECK(!isLiveSavedImageName(prefix + ".9abc.png"));
    CHECK(!isLiveSavedImageName(prefix + ".a.b.png"));
    CHECK(!isLiveSavedImageName(prefix + "..png"));
    oi::StationConfig cfg;
    cfg.id = "box";
    cfg.save_dir = tmp.path.u8string();
    cfg.save_when = oi::SaveImagesWhen::kAll;
    cfg.save_max_files = 1;
    oi::StationFile file;
    file.stations.push_back(cfg);
    LiveImageSaver saver;
    // 空队列允许整件超限；写线程占用时再放入一件，后面的必须整件丢。
    for (int limit : {1, 2}) {
        std::mutex gate;
        std::condition_variable wake;
        bool started = false, ready = false;
        auto blocked = [&](const std::string& path, const oi::Image& image) {
            std::unique_lock<std::mutex> lock(gate);
            started = true;
            wake.notify_all();
            wake.wait(lock, [&] { return ready; });
            return dummyWriteFile(path, image);
        };
        CHECK(
            saver.init(file, blocked, {}, static_cast<std::size_t>(limit), limit == 1 ? 1024 : 100)
                .ok());
        saver.enqueue(0, make(1), tp);
        {
            std::unique_lock<std::mutex> lock(gate);
            CHECK(wake.wait_for(lock, std::chrono::seconds(3), [&] { return started; }));
            saver.enqueue(0, make(2), tp);
            saver.enqueue(0, make(3), tp);
            CHECK(saver.pendingCount() == 4);
            ready = true;
        }
        wake.notify_all();
        saver.stop();
        CHECK(saver.totalCounts()[0].saved == 4 && saver.totalCounts()[0].dropped == 2);
        for (const auto& item : fs::directory_iterator(tmp.path)) fs::remove(item.path());
    }
    auto fail = [](const std::string& path, const oi::Image& image) {
        auto st = dummyWriteFile(path, image);
        if (path.find(".side_2.png") != std::string::npos)
            return oi::Status(oi::StatusCode::kUnavailable, "full");
        return st;
    };
    CHECK(saver.init(file, fail).ok());
    saver.enqueue(0, make(1), tp);
    saver.stop();
    CHECK(saver.totalCounts()[0].dropped == 2 && fs::is_empty(tmp.path));
    for (auto old :
         {"20250101_000000_000_box_1_PASS.png", "20250101_000001_000_box_2_PASS.side.png",
          "20250101_000002_000_box_3_PASS.top.png", "20250101_000002_000_box_3_PASS.side.png"})
        std::ofstream(tmp.path / old) << "old";
    std::vector<SavedPart> removed;
    SavedPart saved;
    saver.on_file = [&](std::size_t, std::uint64_t seq, const SavedPart& files) {
        if (seq)
            saved = files;
        else
            removed.push_back(files);
    };
    CHECK(saver.init(file, dummyWriteFile).ok());
    saver.enqueue(0, make(1), tp);
    saver.stop();
    CHECK(saver.totalCounts()[0].saved == 2 && saved.size() == 2);
    CHECK(saved.front().input == "top" && saved.back().input == "side_2");
    for (auto& item : saved) CHECK(item.bytes > 0 && fs::exists(fs::u8path(item.path)));
    CHECK(removed.size() == 3 && removed.back().size() == 2);
    CHECK(std::distance(fs::directory_iterator(tmp.path), fs::directory_iterator{}) == 2);
}
}  // namespace

int main() {
    testSavedPart();
    testFileNameFormatAndMatch();
    testShouldSavePolicy();
    testMaxFilesRotationPreservesOtherFiles();
    testSharedDirRotationScopedPerStation();
    testQueueFullDropsWithoutBlockingAndNgFilter();
    testByteCapDropsBeforeCountCapAndPendingCount();
    testEmptyQueueAcceptsOversizedImage();

    const int failures = g_failures.load(std::memory_order_relaxed);
    if (failures == 0) {
        std::cout << "all oi_cli live_saver tests passed\n";
    }
    return failures;
}
