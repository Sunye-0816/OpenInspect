// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// calib.to_world 插件的测试：用写在中文目录里的标定文件换算位姿，检查图像尺寸和相机 ID 的核对、
// 换算不出的点、参数错误，以及流程文件里按相对路径找到标定文件。退出码 = 失败的检查数。
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

#include "oi/calibration.h"
#include "oi/flow.h"
#include "oi/plugin_loader.h"

namespace fs = std::filesystem;

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

constexpr double kPi = 3.14159265358979323846;

// 绕 x、y、z 轴依次旋转（角度），返回按行存放的 R = Rz·Ry·Rx。
std::array<double, 9> rotationXYZ(double ax_deg, double ay_deg, double az_deg) {
    const double ax = ax_deg * kPi / 180.0, ay = ay_deg * kPi / 180.0, az = az_deg * kPi / 180.0;
    const double cx = std::cos(ax), sx = std::sin(ax), cy = std::cos(ay), sy = std::sin(ay),
                 cz = std::cos(az), sz = std::sin(az);
    return {cz * cy,
            cz * sy * sx - sz * cx,
            cz * sy * cx + sz * sx,
            sz * cy,
            sz * sy * sx + cz * cx,
            sz * sy * cx - cz * sx,
            -sy,
            cy * sx,
            cy * cx};
}

// 正对测量平面的相机：距离 500 mm，焦距 1000 像素，无畸变。
// 像素 (740, 480) 对应平面上的 (50, 0)，像素 (640, 380) 对应 (0, -50)。
oi::CameraCalibration straightDown() {
    oi::CameraCalibration c;
    c.camera_id = "cam1";
    c.image_width = 1280;
    c.image_height = 960;
    c.fx = 1000.0;
    c.fy = 1000.0;
    c.cx = 640.0;
    c.cy = 480.0;
    c.rotation = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    c.translation = {0.0, 0.0, 500.0};
    return c;
}

// 倾斜、有畸变、没有相机 ID 的相机，结果和 pixelToPlane 逐个比较。
oi::CameraCalibration tilted() {
    oi::CameraCalibration c;
    c.image_width = 2048;
    c.image_height = 1536;
    c.fx = 2400.0;
    c.fy = 2398.0;
    c.cx = 1030.0;
    c.cy = 770.0;
    c.distortion = {-0.08, 0.1, 0.0004, -0.0003, -0.02};
    c.rotation = rotationXYZ(20, -10, 30);
    c.translation = {-30.0, 20.0, 350.0};
    return c;
}

// 绕 x 轴倾斜 70° 的平面：图像里 y ≥ 844 的像素（归一化坐标 v ≥ 0.364）视线碰不到平面。
oi::CameraCalibration steep() {
    oi::CameraCalibration c = straightDown();
    c.camera_id.clear();
    c.rotation = rotationXYZ(70, 0, 0);
    c.translation = {0.0, 0.0, 300.0};
    return c;
}

std::string writeCalibration(const fs::path& dir, const std::string& name,
                             const oi::CameraCalibration& calib) {
    const fs::path path = dir / fs::u8path(name);
    std::ofstream(path, std::ios::binary) << oi::calibrationToJson(calib);
    return path.u8string();
}

oi::Pose2D pose(double x, double y, double angle = 0.0, double scale = 1.0, double score = 0.0) {
    oi::Pose2D p;
    p.x_px = x;
    p.y_px = y;
    p.angle_deg = angle;
    p.scale = scale;
    p.score = score;
    return p;
}

struct Result {
    oi::Status status;
    std::vector<oi::Pose2D> poses;
};

// 用给定参数初始化 calib.to_world，对一张图片和一组位姿运行一次。
Result runToWorld(const oi::Registry& reg, const oi::Params& params, int width, int height,
                  const std::string& camera_id, const std::vector<oi::Pose2D>& poses) {
    Result r;
    std::unique_ptr<oi::IOperator> op = reg.create("calib.to_world");
    if (!op) {
        r.status = {oi::StatusCode::kNotFound, "calib.to_world is not registered"};
        return r;
    }
    r.status = op->init(params);
    if (!r.status.ok()) return r;
    oi::Image image = oi::Image::allocate(width, height, 1, oi::PixelDepth::kU8);
    image.camera_id = camera_id;
    oi::Context ctx;
    ctx.set("cam.image", image);
    ctx.set("locate.poses", poses);
    r.status = op->run(ctx, {"cam.image", "locate.poses"}, {"world.poses"});
    if (!r.status.ok()) return r;
    const auto* out = ctx.get<std::vector<oi::Pose2D>>("world.poses");
    if (out == nullptr) {
        r.status = {oi::StatusCode::kInternal, "no output"};
        return r;
    }
    r.poses = *out;
    return r;
}

void testInfo(const oi::Registry& reg) {
    std::unique_ptr<oi::IOperator> op = reg.create("calib.to_world");
    CHECK(op != nullptr);
    if (!op) return;
    const oi::OperatorInfo info = op->info();
    CHECK(info.license == "Apache-2.0");
    CHECK(info.inputs.size() == 2 && info.inputs[0].name == "image" &&
          info.inputs[0].type == "Image" && info.inputs[1].name == "poses" &&
          info.inputs[1].type == "std::vector<Pose2D>");
    CHECK(info.outputs.size() == 1 && info.outputs[0].name == "poses" &&
          info.outputs[0].type == "std::vector<Pose2D>");
    CHECK(info.params.size() == 1 && info.params[0].name == "calibration_path" &&
          std::holds_alternative<std::string>(info.params[0].default_value));
}

void testStraightDown(const oi::Registry& reg, const fs::path& dir) {
    const std::string path = writeCalibration(dir, "相机1.calib.json", straightDown());
    const Result r = runToWorld(reg, {{"calibration_path", path}}, 1280, 960, "cam1",
                                {pose(740, 480, 12.5, 1.1, 0.9), pose(640, 380)});
    CHECK(r.status.ok());
    CHECK(r.poses.size() == 2);
    if (r.poses.size() != 2) return;
    const oi::Pose2D& a = r.poses[0];
    CHECK(a.has_physical);
    CHECK(std::fabs(a.x_mm - 50.0) < 1e-9 && std::fabs(a.y_mm) < 1e-9);
    // 其它字段原样保留，角度仍是图像上的角度。
    CHECK(a.x_px == 740.0 && a.y_px == 480.0 && a.angle_deg == 12.5 && a.scale == 1.1 &&
          a.score == 0.9);
    const oi::Pose2D& b = r.poses[1];
    CHECK(b.has_physical);
    CHECK(std::fabs(b.x_mm) < 1e-9 && std::fabs(b.y_mm + 50.0) < 1e-9);
}

void testTiltedMatchesCore(const oi::Registry& reg, const fs::path& dir) {
    const oi::CameraCalibration calib = tilted();
    const std::string path = writeCalibration(dir, "倾斜.calib.json", calib);
    std::vector<oi::Pose2D> poses;
    for (int j = 0; j <= 4; ++j) {
        for (int i = 0; i <= 4; ++i) poses.push_back(pose(i * 511.75 + 0.25, j * 383.5 + 0.5));
    }
    // 没有相机 ID 的标定不核对相机 ID。
    const Result r = runToWorld(reg, {{"calibration_path", path}}, 2048, 1536, "any_camera", poses);
    CHECK(r.status.ok());
    CHECK(r.poses.size() == poses.size());
    if (r.poses.size() != poses.size()) return;
    // 标定文件写成 17 位有效数字，读回来与内存里的完全相同，所以结果应逐位一致。
    for (std::size_t k = 0; k < poses.size(); ++k) {
        oi::Point2D mm;
        const bool ok = oi::pixelToPlane(calib, {poses[k].x_px, poses[k].y_px}, &mm);
        CHECK(ok);
        CHECK(r.poses[k].has_physical == ok);
        CHECK(r.poses[k].x_mm == mm.x && r.poses[k].y_mm == mm.y);
    }
}

void testNoSolution(const oi::Registry& reg, const fs::path& dir) {
    const std::string path = writeCalibration(dir, "陡.calib.json", steep());
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const Result r = runToWorld(reg, {{"calibration_path", path}}, 1280, 960, "",
                                {pose(640, 480), pose(640, 900), pose(nan, 100)});
    CHECK(r.status.ok());
    CHECK(r.poses.size() == 3);
    if (r.poses.size() != 3) return;
    CHECK(r.poses[0].has_physical);
    CHECK(std::fabs(r.poses[0].x_mm) < 1e-9 && std::fabs(r.poses[0].y_mm) < 1e-9);
    for (std::size_t k = 1; k < 3; ++k) {
        CHECK(!r.poses[k].has_physical);
        CHECK(std::isnan(r.poses[k].x_mm) && std::isnan(r.poses[k].y_mm));
    }
    CHECK(r.poses[1].x_px == 640.0 && r.poses[1].y_px == 900.0);
}

void testChecks(const oi::Registry& reg, const fs::path& dir) {
    const std::string path = writeCalibration(dir, "相机1.calib.json", straightDown());
    const oi::Params params = {{"calibration_path", path}};
    // 图像尺寸与标定时不同。
    Result r = runToWorld(reg, params, 640, 480, "cam1", {pose(10, 10)});
    CHECK(r.status.code() == oi::StatusCode::kInvalidArgument);
    CHECK(contains(r.status.message(), "640x480") && contains(r.status.message(), "1280x960"));
    // 相机 ID 不同。
    r = runToWorld(reg, params, 1280, 960, "cam2", {pose(10, 10)});
    CHECK(r.status.code() == oi::StatusCode::kInvalidArgument);
    CHECK(contains(r.status.message(), "cam2") && contains(r.status.message(), "cam1"));
    // 图像没有相机 ID 时不核对。
    r = runToWorld(reg, params, 1280, 960, "", {pose(10, 10)});
    CHECK(r.status.ok());
    // 空的位姿列表得到空的输出。
    r = runToWorld(reg, params, 1280, 960, "cam1", {});
    CHECK(r.status.ok() && r.poses.empty());
}

void testInitErrors(const oi::Registry& reg, const fs::path& dir) {
    Result r = runToWorld(reg, {}, 1280, 960, "", {});
    CHECK(r.status.code() == oi::StatusCode::kInvalidArgument);
    CHECK(contains(r.status.message(), "calibration_path"));
    r = runToWorld(reg, {{"calibration_path", std::string()}}, 1280, 960, "", {});
    CHECK(r.status.code() == oi::StatusCode::kInvalidArgument);
    r = runToWorld(reg, {{"calibration_path", std::int64_t{3}}}, 1280, 960, "", {});
    CHECK(r.status.code() == oi::StatusCode::kInvalidArgument);
    CHECK(contains(r.status.message(), "string"));
    const std::string missing = (dir / fs::u8path("不存在.calib.json")).u8string();
    r = runToWorld(reg, {{"calibration_path", missing}}, 1280, 960, "", {});
    CHECK(!r.status.ok());
    CHECK(contains(r.status.message(), "calibration_path") &&
          contains(r.status.message(), "不存在.calib.json"));
    const fs::path broken = dir / fs::u8path("坏的.calib.json");
    std::ofstream(broken, std::ios::binary) << R"({"format": "openinspect.calibration"})";
    r = runToWorld(reg, {{"calibration_path", broken.u8string()}}, 1280, 960, "", {});
    CHECK(r.status.code() == oi::StatusCode::kInvalidArgument);

    // 没有初始化成功就运行。
    std::unique_ptr<oi::IOperator> op = reg.create("calib.to_world");
    CHECK(op != nullptr);
    if (!op) return;
    CHECK(!op->init({}).ok());
    oi::Context ctx;
    ctx.set("cam.image", oi::Image::allocate(4, 4, 1, oi::PixelDepth::kU8));
    ctx.set("locate.poses", std::vector<oi::Pose2D>{});
    CHECK(op->run(ctx, {"cam.image", "locate.poses"}, {"world.poses"}).code() ==
          oi::StatusCode::kFailedPrecondition);
}

// 流程文件里的 calibration_path 写相对路径，按流程文件所在目录找到标定文件。
void testFlowFile(const oi::Registry& reg, const fs::path& dir) {
    writeCalibration(dir, "相机1.calib.json", straightDown());
    const auto writeFlow = [&dir](const std::string& name, const std::string& calibration) {
        const fs::path path = dir / fs::u8path(name);
        std::ofstream(path, std::ios::binary) << R"({
  "format": "openinspect.flow",
  "version": 1,
  "name": "像素换算成毫米",
  "inputs": [
    {"name": "image", "type": "Image"},
    {"name": "poses", "type": "std::vector<Pose2D>"}
  ],
  "nodes": [
    {
      "id": "world",
      "op": "calib.to_world",
      "params": {"calibration_path": ")" + calibration +
                                                     R"("},
      "inputs": {"image": "input.image", "poses": "input.poses"}
    }
  ],
  "outputs": ["world.poses"]
})";
        return path.u8string();
    };

    std::unique_ptr<oi::Flow> flow;
    const oi::Status st =
        oi::Flow::fromFile(writeFlow("换算.json", "相机1.calib.json"), reg, &flow);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
    if (st.ok()) {
        oi::Image image = oi::Image::allocate(1280, 960, 1, oi::PixelDepth::kU8);
        oi::Context ctx;
        ctx.set("input.image", image);
        ctx.set("input.poses", std::vector<oi::Pose2D>{pose(740, 480)});
        oi::FlowRunReport report;
        CHECK(flow->run(ctx, &report).ok());
        const auto* out = ctx.get<std::vector<oi::Pose2D>>("world.poses");
        CHECK(out != nullptr && out->size() == 1);
        if (out != nullptr && out->size() == 1) {
            CHECK((*out)[0].has_physical && std::fabs((*out)[0].x_mm - 50.0) < 1e-9);
        }
    }
    // 标定文件不存在时，加载流程就报错，并指出是哪个节点、哪个参数。
    const oi::Status bad =
        oi::Flow::fromFile(writeFlow("坏的流程.json", "没有.calib.json"), reg, &flow);
    CHECK(!bad.ok());
    CHECK(contains(bad.message(), "world") && contains(bad.message(), "calibration_path"));
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load = loader.load(OI_CALIB_TO_WORLD_PLUGIN_PATH, reg);
    if (!load.ok()) std::cerr << "failed to load plugin: " << load.message() << "\n";
    CHECK(load.ok());
    if (!load.ok()) return g_failures;

    const fs::path dir = fs::temp_directory_path() / fs::u8path("oi_标定换算测试");
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    testInfo(reg);
    testStraightDown(reg, dir);
    testTiltedMatchesCore(reg, dir);
    testNoSolution(reg, dir);
    testChecks(reg, dir);
    testInitErrors(reg, dir);
    testFlowFile(reg, dir);
    fs::remove_all(dir, ec);

    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
