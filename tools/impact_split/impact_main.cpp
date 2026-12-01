// impact_main.cpp — O-3 の試作(T-1413)の道具: 4 つの形(岩・板・梁・柱)× 点 / 線 × エネルギー 2 段で分け直し、
// 断面と斜めの図を 1 枚の PNG にまとめ、CPU の費用を測る(design-objects §2.2・§2.4・§7 の O-3)。
// 使い方: impact_split [--out フォルダ(既定は環境変数 BICAMERAL_OUT か .)] [--no-images] [--no-bench] [--repeat n]
// 書き出し: <out>/o3_images/o3_<形>_<点|線>_<E>J.png・<out>/o3_cases.csv(場面ごと)・<out>/o3_bench.csv(ボクセル数ごとの時間)。
// 絵の並び(3 × 2): 上段 = 断面 XY・XZ・YZ(当たった点の少し奥を通る・塊の色分け)/ 下段 = 主な断面の当たった所の拡大・
// 斜め(組んだまま)・斜め(切れていないつなぎ目でつながった欠片ごとに、当たった点から離す)。黒い線 = 切れたつなぎ目・灰 = つながったまま。
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "image_out.h"
#include "impact_split.h"
#include "voxel_object.h"

using namespace bicameral::impact;
namespace fs = std::filesystem;
namespace chr = std::chrono;

namespace {

    constexpr int PANEL_WIDTH = 480;
    constexpr int PANEL_HEIGHT = 360;
    constexpr int PANEL_GAP = 6;
    constexpr double VOXEL_M = 0.025;  // 形のボクセル 2.5 cm(5 cm の欠片の下限がボクセル 2 個分)

    struct Options {
        fs::path outputDirectory = ".";
        bool images = true;
        bool bench = true;
        int repeat = 5;
    };

    struct Scene {
        std::string shape;
        VoxelObject object;
        std::vector<Joint> joints;
        ImpactRecord point;
        ImpactRecord line;
        int mainAxis = 1;                   // 下段の欠片の断面の向き
        std::array<double, 2> energiesJ{};  // 弱い・強い(物を横に 1 回切る G × 断面 の 1 倍と 4 倍が目安)
    };

    // ランナーの run が渡す書き出し先(BICAMERAL_OUT)。無ければ今のフォルダ
    fs::path EnvironmentOutput() {
#ifdef _MSC_VER
        char* value = nullptr;
        size_t length = 0;
        if (_dupenv_s(&value, &length, "BICAMERAL_OUT") != 0 || value == nullptr)
            return ".";
        fs::path path = value;
        std::free(value);
        return path;
#else
        const char* value = std::getenv("BICAMERAL_OUT");
        return value != nullptr ? fs::path(value) : fs::path(".");
#endif
    }

    Options ParseOptions(int argc, char** argv) {
        Options options;
        options.outputDirectory = EnvironmentOutput();
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--out" && i + 1 < argc)
                options.outputDirectory = argv[++i];
            else if (arg == "--no-images")
                options.images = false;
            else if (arg == "--no-bench")
                options.bench = false;
            else if (arg == "--repeat" && i + 1 < argc)
                options.repeat = std::max(1, std::atoi(argv[++i]));
        }
        return options;
    }

    ImpactRecord MakeImpact(Vec3 point, Vec3 direction, uint64_t key) {
        ImpactRecord impact;
        impact.pointM = point;
        impact.direction = Normalize(direction);
        impact.key = key;
        return impact;
    }

    ImpactRecord MakeBlade(Vec3 point, Vec3 direction, Vec3 lineDirection, double lengthM, uint64_t key) {
        ImpactRecord impact = MakeImpact(point, direction, key);
        impact.line = true;
        impact.lineDirection = Normalize(lineDirection);
        impact.lineLengthM = lengthM;
        return impact;
    }

    // 岩の上の面の点(真ん中から少しずらした列の一番上)
    Vec3 RockTop(const VoxelObject& rock) {
        const int x = rock.sizeX / 2 + 3;
        const int y = rock.sizeY / 2;
        for (int z = rock.sizeZ - 1; z >= 0; --z) {
            if (rock.ChunkAt(x, y, z) != NO_CHUNK)
                return rock.Center(x, y, z) + Vec3{0, 0, rock.voxelM * 0.5};
        }
        return rock.Center(x, y, 0);
    }

    std::vector<Scene> MakeScenes(const Material& material, Workspace& workspace) {
        std::vector<Scene> scenes;

        Scene rock{.shape = "rock", .object = MakeRock(0.6, VOXEL_M, 11)};
        const Vec3 top = RockTop(rock.object);
        rock.point = MakeImpact(top, {0.25, 0.1, -1}, 101);
        rock.line = MakeBlade(top, {0, 0, -1}, {0, 1, 0}, 0.5, 102);
        rock.mainAxis = 1;
        rock.energiesJ = {60, 240};  // 断面 ≈ 0.6 m²(× G 100 = 60 J)
        scenes.push_back(std::move(rock));

        Scene plate{.shape = "plate", .object = MakeBox("plate", {2.0, 1.0, 0.1}, VOXEL_M)};
        plate.point = MakeImpact({1.0, 0.5, 0.1}, {0, 0, -1}, 201);
        plate.line = MakeBlade({1.0, 0.5, 0.1}, {0, 0, -1}, {0, 1, 0}, 1.2, 202);
        plate.mainAxis = 2;
        plate.energiesJ = {10, 40};  // 断面 1.0 × 0.1 m
        scenes.push_back(std::move(plate));

        Scene beam{.shape = "beam", .object = MakeBox("beam", {3.0, 0.2, 0.3}, VOXEL_M)};
        beam.point = MakeImpact({1.5, 0.1, 0.3}, {0, 0, -1}, 301);
        beam.line = MakeBlade({1.5, 0.1, 0.3}, {0, 0, -1}, {0, 1, 0}, 0.4, 302);
        beam.mainAxis = 1;
        beam.energiesJ = {6, 24};  // 断面 0.2 × 0.3 m
        scenes.push_back(std::move(beam));

        Scene column{.shape = "column", .object = MakeBox("column", {0.4, 0.4, 2.4}, VOXEL_M)};
        column.point = MakeImpact({0.4, 0.2, 1.0}, {-1, 0, 0}, 401);
        column.line = MakeBlade({0.4, 0.2, 1.0}, {-1, 0, 0}, {0, 1, 0}, 0.6, 402);
        column.mainAxis = 1;
        column.energiesJ = {16, 64};  // 断面 0.4 × 0.4 m
        scenes.push_back(std::move(column));

        for (size_t i = 0; i < scenes.size(); ++i) {
            SplitCoarse(scenes[i].object, material, 7000 + i, workspace);
            scenes[i].joints = BuildAllJoints(scenes[i].object);
        }
        return scenes;
    }

    // 1 つの場面の絵(3 × 2 の板)
    Image DrawSheet(const VoxelObject& object, const std::vector<Joint>& joints, const ImpactRecord& impact,
                    int mainAxis, double zoomM) {
        uint32_t pieceCount = 0;
        const std::vector<uint32_t> pieceOf = FindPieces(object, joints, pieceCount);
        std::unordered_map<uint64_t, uint32_t> jointOf;
        for (size_t i = 0; i < joints.size(); ++i)
            jointOf[PairKey(joints[i].chunkA, joints[i].chunkB)] = static_cast<uint32_t>(i);

        SectionInput input{.object = &object, .joints = &joints, .jointOf = &jointOf};
        input.marks.pointM = impact.pointM;
        input.marks.line = impact.line;
        input.marks.lineA = impact.pointM - impact.lineDirection * (impact.lineLengthM * 0.5);
        input.marks.lineB = impact.pointM + impact.lineDirection * (impact.lineLengthM * 0.5);
        const Vec3 through = impact.pointM + impact.direction * (2.5 * object.voxelM);

        Image sheet(3 * PANEL_WIDTH + 4 * PANEL_GAP, 2 * PANEL_HEIGHT + 3 * PANEL_GAP, {48, 48, 48});
        auto place = [&](const Image& panel, int column, int row) {
            sheet.Blit(panel, PANEL_GAP + column * (PANEL_WIDTH + PANEL_GAP),
                       PANEL_GAP + row * (PANEL_HEIGHT + PANEL_GAP));
        };
        place(DrawSection(input, 2, through, 0, PANEL_WIDTH, PANEL_HEIGHT), 0, 0);
        place(DrawSection(input, 1, through, 0, PANEL_WIDTH, PANEL_HEIGHT), 1, 0);
        place(DrawSection(input, 0, through, 0, PANEL_WIDTH, PANEL_HEIGHT), 2, 0);
        place(DrawSection(input, mainAxis, through, zoomM, PANEL_WIDTH, PANEL_HEIGHT), 0, 1);
        place(DrawOblique(input, 0, PANEL_WIDTH, PANEL_HEIGHT), 1, 1);

        input.pieceOf = &pieceOf;
        const double explode = 0.05 + 0.06 * Length(object.Extent());
        place(DrawOblique(input, explode, PANEL_WIDTH, PANEL_HEIGHT), 2, 1);
        return sheet;
    }

    std::string CsvRow(const std::string& name, const VoxelObject& object, const std::vector<Joint>& joints,
                       const ImpactRecord& impact, const SplitReport& report) {
        uint32_t pieceCount = 0;
        const std::vector<uint32_t> pieceOf = FindPieces(object, joints, pieceCount);
        std::vector<uint32_t> pieceVoxels(pieceCount, 0);
        for (size_t c = 0; c < object.chunks.size(); ++c) {
            if (pieceOf[c] != NO_CHUNK)
                pieceVoxels[pieceOf[c]] += object.chunks[c].voxelCount;
        }
        const uint32_t largest = pieceVoxels.empty() ? 0 : *std::ranges::max_element(pieceVoxels);
        const double largestShare = static_cast<double>(largest) / static_cast<double>(object.SolidCount());
        const SplitTimings& t = report.timings;
        return std::format(
            "{},{},{:.0f},{},{:.3f},{},{},{},{},{},{},{},{},{:.4f},{:.2f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:."
            "3f},{:.3f}\n",
            name, impact.line ? "line" : "point", impact.energyJ, object.SolidCount(), report.radiusM,
            report.targetChunks, report.targetVoxels, report.seeds, report.chunksBefore, report.chunksAfter,
            report.jointsAffected, report.jointsCut, pieceCount, largestShare, report.energyUsedJ, report.cutAreaM2,
            t.targetMs, t.seedsMs, t.assignMs, t.connectMs, t.infoMs, t.jointsMs + t.cutMs, t.TotalMs());
    }

    void RunCases(const Options& options, const Material& material, const SplitParameters& parameters) {
        Workspace workspace;
        std::vector<Scene> scenes = MakeScenes(material, workspace);
        const fs::path imageDirectory = options.outputDirectory / "o3_images";
        fs::create_directories(imageDirectory);
        std::ofstream csv(options.outputDirectory / "o3_cases.csv");
        csv << "shape,kind,energy_j,voxels,radius_m,target_chunks,target_voxels,seeds,chunks_before,chunks_after,"
               "joints_affected,joints_cut,pieces,largest_piece_share,energy_used_j,cut_area_m2,target_ms,seeds_ms,"
               "assign_ms,connect_ms,info_ms,joints_cut_ms,total_ms\n";

        for (const Scene& scene : scenes) {
            for (const bool line : {false, true}) {
                for (const double energy : scene.energiesJ) {
                    VoxelObject object = scene.object;
                    std::vector<Joint> joints = scene.joints;
                    ImpactRecord impact = line ? scene.line : scene.point;
                    impact.energyJ = energy;
                    const SplitReport report = SplitAtImpact(object, joints, impact, material, parameters, workspace);
                    const std::string row = CsvRow(scene.shape, object, joints, impact, report);
                    csv << row;
                    std::printf("%s", row.c_str());
                    if (options.images) {
                        const auto file = std::format("o3_{}_{}_{:.0f}J.png", scene.shape, line ? "line" : "point",
                                                      energy);
                        WritePng(DrawSheet(object, joints, impact, scene.mainAxis,
                                           std::clamp(1.2 * report.radiusM, 0.25, 0.6)),
                                 imageDirectory / file);
                    }
                }
            }
        }

        // --- 同じ物を 2 回打つ(design-objects §2.4 の場面 5): 板の真ん中と、その 0.25 m 横 ---
        const Scene& plate = scenes[1];
        VoxelObject object = plate.object;
        std::vector<Joint> joints = plate.joints;
        ImpactRecord first = plate.point;
        first.energyJ = plate.energiesJ[1];
        SplitAtImpact(object, joints, first, material, parameters, workspace);
        ImpactRecord second = MakeImpact({1.25, 0.5, 0.1}, {0, 0, -1}, 203);
        second.energyJ = plate.energiesJ[1];
        const SplitReport report = SplitAtImpact(object, joints, second, material, parameters, workspace);
        const std::string row = CsvRow("plate_twice", object, joints, second, report);
        csv << row;
        std::printf("%s", row.c_str());
        if (options.images)
            WritePng(DrawSheet(object, joints, second, 2, 0.5), imageDirectory / "o3_plate_point_twice_40J.png");
    }

    double Median(std::vector<double> values) {
        std::ranges::sort(values);
        return values[values.size() / 2];
    }

    // ボクセル数ごとの CPU の時間(岩をまるごと分け直す = V が全部 / 大きな岩の一部)
    void RunBench(const Options& options, const Material& material, const SplitParameters& parameters) {
        std::ofstream csv(options.outputDirectory / "o3_bench.csv");
        csv << "case,voxels,energy_j,target_voxels,seeds,chunks_after,joints_affected,target_ms,seeds_ms,assign_ms,"
               "connect_ms,info_ms,joints_ms,cut_ms,total_ms,ns_per_target_voxel\n";
        struct BenchCase {
            int targetVoxels;
            double energyJ;
        };
        const std::vector<BenchCase> cases = {{2000, 1e7},   {20000, 1e7}, {100000, 1e7},
                                              {260000, 1e7}, {260000, 60}, {260000, 240}};
        constexpr double ROCK_VOLUME_M3 = 0.62;  // 半径 0.6 m・高さ 0.7 の岩(揺らぎ込みの見積もり)
        for (const BenchCase& bench : cases) {
            const double voxelM = std::cbrt(ROCK_VOLUME_M3 / bench.targetVoxels);
            Workspace workspace;
            VoxelObject rock = MakeRock(0.6, voxelM, 11);
            SplitCoarse(rock, material, 7000, workspace);
            const std::vector<Joint> baseJoints = BuildAllJoints(rock);
            ImpactRecord impact = MakeImpact(RockTop(rock), {0.25, 0.1, -1}, 101);
            impact.energyJ = bench.energyJ;

            std::vector<SplitTimings> runs;
            SplitReport last;
            for (int r = 0; r < options.repeat; ++r) {
                VoxelObject object = rock;
                std::vector<Joint> joints = baseJoints;
                last = SplitAtImpact(object, joints, impact, material, parameters, workspace);
                runs.push_back(last.timings);
            }
            auto median = [&](auto field) {
                std::vector<double> values;
                for (const SplitTimings& t : runs)
                    values.push_back(field(t));
                return Median(values);
            };
            const double total = median([](const SplitTimings& t) { return t.TotalMs(); });
            const std::string row = std::format(
                "rock_{}k,{},{:.0f},{},{},{},{},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.1f}\n",
                bench.targetVoxels / 1000, rock.SolidCount(), bench.energyJ, last.targetVoxels, last.seeds,
                last.chunksAfter, last.jointsAffected, median([](const SplitTimings& t) { return t.targetMs; }),
                median([](const SplitTimings& t) { return t.seedsMs; }),
                median([](const SplitTimings& t) { return t.assignMs; }),
                median([](const SplitTimings& t) { return t.connectMs; }),
                median([](const SplitTimings& t) { return t.infoMs; }),
                median([](const SplitTimings& t) { return t.jointsMs; }),
                median([](const SplitTimings& t) { return t.cutMs; }), total,
                total * 1e6 / std::max<uint32_t>(1, last.targetVoxels));
            csv << row;
            std::printf("bench %s", row.c_str());
        }
    }

}  // namespace

int main(int argc, char** argv) {
    const Options options = ParseOptions(argc, argv);
    fs::create_directories(options.outputDirectory);
    const Material material;
    const SplitParameters parameters;

    const auto start = chr::steady_clock::now();
    RunCases(options, material, parameters);
    if (options.bench)
        RunBench(options, material, parameters);
    std::printf("done %.1f s -> %s\n", chr::duration<double>(chr::steady_clock::now() - start).count(),
                options.outputDirectory.string().c_str());
    return 0;
}
