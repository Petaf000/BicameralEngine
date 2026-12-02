// beam_lab.cpp — たわむつなぎ目の測り(T-1411・O-2 の捨てる試作。design-objects §3.2)。
// 塊を並べた梁を AvbdSolver(double)のつなぎ目でつなぎ、たわみを梁の式と比べ、反復の回数でどれだけ変わるかを測る。
// 場面: A = 両端をピンで支えた梁(塊 8・16・32)+ 真ん中に重り / B = 片持ち(塊 16)/
//       C = A(16)の真ん中のつなぎ目だけ傷む / D = A(16)の全部のつなぎ目の強さを毎秒下げる(燃える代わり)。
// T-1412: --direct で物の中のつなぎ目を物ごとの連立で直接解く(avbd_objects.cpp)。--cost で塊 16・64・256 の 1 刻みの時間。
// 使い方: physics_lab --beam [--seconds s] [--direct] [--cost]。結果はログに表とたわみの形(つなぎ目の位置の垂れ mm)で出す。
// T-1444: --split-table --split m [--split-hard] で塊 256 の梁を m ごとに別の物に切る(間は物どうしの AVBD の反復)。
//         CaptureTreeObject は木の形の物の連立を写す(object_direct_gpu --mixed)。
// 試験の場面で、ゲームの中身ではない(D-006)。材料の値は木の程度の「硬い」と、作り手が書く「柔らかい」の 2 つ。
#include "beam_lab.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "avbd_solver.h"
#include "core/aliases.h"
#include "core/log.h"
#include "sim/physics_scene.h"

namespace bicameral::lab {

    namespace {

        constexpr double METER = 1 << 20;
        constexpr double GRAVITY = 9.80665;

        // --- 梁の値 ---
        struct BeamMaterial {
            const char* name = "";
            double youngPa = 0;  // 硬さ E
            double density = 600;
        };

        constexpr BeamMaterial STIFF{.name = "硬い(E 10 GPa)", .youngPa = 1e10};
        constexpr BeamMaterial SOFT{.name = "柔らかい(E 0.5 GPa)", .youngPa = 5e8};

        constexpr double BEAM_LENGTH = 4.0;   // m
        constexpr double BEAM_SIDE = 0.2;     // 断面の辺(m。正方形)
        constexpr double BEAM_HEIGHT = 1.0;   // 梁の芯の高さ(m)
        constexpr double CENTER_LOAD = 1000;  // 真ん中の重り(N。場面 A・C・D)

        // Resting = つなぎ目なしで台 2 つに載せる(接触だけで支える。T-1412 の場面 E)
        enum class Support : uint8_t { Pinned, Cantilever, Resting };
        constexpr double REST_HALF_WIDTH = 0.1;  // 台の幅の半分(m。梁の端から台の芯まで)

        struct BeamSetup {
            BeamMaterial material;
            Support support = Support::Pinned;
            int blocks = 16;
            int iterations = 10;
            double seconds = 10;
            int substeps = 1;
            bool geometric = true;    // つなぎ目の 2 階の項の対角
            double damping = 0;       // つなぎ目の減衰(s)
            double softFraction = 1;  // 柔らかい行の罰則の割合(1 未満で λ が力を覚える)
            bool hardJoints = false;  // 退く道: つなぎ目を硬く(たわまない)する
            bool direct = false;      // 物の中のつなぎ目を直接解く(T-1412)
            bool factorOnce = true;   // 直接の解きの左辺を小刻みに 1 回だけ分解する
            bool integer = false;     // 物の連立を整数で解く(T-1425)
            ObjectOrder integerOrder = ObjectOrder::Sequential;
            double refactorThreshold = 0;  // 左辺の変わりがこれより小さければ分解し直さない(T-1437)
            int splitBlocks = 0;     // 0 より大きければ、塊この数ごとに物を切り、間のつなぎ目を物の境にする(T-1444 ①)
            bool splitHard = false;  // 物の境のつなぎ目を硬く(λ で力を覚える。柔らかさは物の中だけ)
            bool sleep = false;      // スリープ(T-1461)
            double sleepSpeed = 0.02;
            int sleepTicks = 30;
        };

        struct Beam {
            AvbdSolver solver;
            int firstBlock = 0;  // 塊の番号の始め(前に支えの物がある)
            int blocks = 0;
            std::vector<int> interfaceJoints;  // 塊どうしのつなぎ目(左から)
        };

        double SegmentLength(int blocks) {
            return BEAM_LENGTH / blocks;
        }

        double SecondMoment() {
            return std::pow(BEAM_SIDE, 4) / 12;
        }

        sim::PhysicsSceneBody MakeBox(double x, double y, double halfX, double halfY, double halfZ, double massKg) {
            sim::PhysicsSceneBody body;
            body.halfExtent = {(int64_t)(halfX * METER), (int64_t)(halfY * METER), (int64_t)(halfZ * METER)};
            body.position = {(int64_t)(x * METER), (int64_t)(y * METER), 0};
            body.massMilligrams = (uint64_t)(massKg * 1e6);
            return body;
        }

        // 支え 2 つ(動かない・梁から離して置く)+ 塊 n 個(x の向きに並べる)
        sim::PhysicsScene MakeBeamScene(const BeamSetup& setup) {
            sim::PhysicsScene scene;
            scene.name = "beam";
            scene.tickCount = (uint64_t)(setup.seconds * 60);
            const double half = BEAM_LENGTH / 2;
            if (setup.support == Support::Resting) {
                const double top = BEAM_HEIGHT - BEAM_SIDE / 2;
                const double center = half - REST_HALF_WIDTH;
                scene.bodies.push_back(MakeBox(-center, top - 0.1, REST_HALF_WIDTH, 0.1, 0.2, 0));
                scene.bodies.push_back(MakeBox(center, top - 0.1, REST_HALF_WIDTH, 0.1, 0.2, 0));
            } else {
                scene.bodies.push_back(MakeBox(-half - 0.3, BEAM_HEIGHT - 0.5, 0.05, 0.05, 0.05, 0));
                scene.bodies.push_back(MakeBox(half + 0.3, BEAM_HEIGHT - 0.5, 0.05, 0.05, 0.05, 0));
            }

            const double segment = SegmentLength(setup.blocks);
            const double blockMass = setup.material.density * segment * BEAM_SIDE * BEAM_SIDE;
            for (int i = 0; i < setup.blocks; ++i) {
                const double x = -half + segment * (i + 0.5);
                scene.bodies.push_back(MakeBox(x, BEAM_HEIGHT, segment / 2, BEAM_SIDE / 2, BEAM_SIDE / 2, blockMass));
            }

            return scene;
        }

        // 塊どうしのつなぎ目の 6 行の硬さ(design-objects §3.1: E A/L・G A/L・G J/L・E I/L)
        std::array<double, 6> InterfaceStiffness(const BeamMaterial& material, double segment) {
            const double area = BEAM_SIDE * BEAM_SIDE;
            const double shearModulus = material.youngPa / 2.5;
            const double torsion = 0.1406 * std::pow(BEAM_SIDE, 4);
            const double bending = material.youngPa * SecondMoment() / segment;
            return {material.youngPa * area / segment,
                    shearModulus * area / segment,
                    shearModulus * area / segment,
                    shearModulus * torsion / segment,
                    bending,
                    bending};
        }

        Joint MakeJoint(const AvbdSolver& solver, int a, int b, Vec3 anchor, std::array<double, 6> stiffness) {
            const LabBody& bodyA = solver.Bodies()[a];
            const LabBody& bodyB = solver.Bodies()[b];
            Joint joint{.bodyA = a, .bodyB = b};
            joint.localA = Transpose(RotationMatrix(bodyA.rotation)) * (anchor - bodyA.position);
            joint.localB = Transpose(RotationMatrix(bodyB.rotation)) * (anchor - bodyB.position);
            joint.stiffness = stiffness;
            joint.area = BEAM_SIDE * BEAM_SIDE;
            joint.sectionModulus = std::pow(BEAM_SIDE, 3) / 6;
            return joint;
        }

        Beam MakeBeam(const BeamSetup& setup) {
            SolverParameters parameters;
            parameters.iterations = setup.iterations;
            parameters.substeps = setup.substeps;
            parameters.jointGeometricStiffness = setup.geometric;
            parameters.jointDampingSeconds = setup.damping;
            parameters.jointSoftPenaltyFraction = setup.softFraction;
            parameters.objectDirectSolve = setup.direct;
            parameters.objectFactorOnce = setup.factorOnce;
            parameters.objectIntegerSolve = setup.integer;
            parameters.objectIntegerOrder = setup.integerOrder;
            parameters.objectRefactorThreshold = setup.refactorThreshold;
            parameters.sleep = setup.sleep;
            parameters.sleepSpeed = setup.sleepSpeed;
            parameters.sleepTicks = setup.sleepTicks;
            Beam beam{.solver = AvbdSolver(MakeBeamScene(setup), parameters), .firstBlock = 2, .blocks = setup.blocks};
            AvbdSolver& solver = beam.solver;
            const double half = BEAM_LENGTH / 2;
            const double segment = SegmentLength(setup.blocks);
            auto stiffness = InterfaceStiffness(setup.material, segment);
            if (setup.hardJoints)
                stiffness.fill(HARD_STIFFNESS);

            const int first = beam.firstBlock;
            const int last = first + setup.blocks - 1;

            // 端: ピン(位置だけ硬い・回りは自由)か、片持ちの根(塊どうしと同じ柔らかさ)。
            // 右のピンは x の向きに滑る(ころ。T-1412: 両端の x を硬く留めると、垂れで梁が伸びて張力が出て、梁の式と比べられない)
            if (setup.support == Support::Pinned) {
                const std::array<double, 6> pin{HARD_STIFFNESS, HARD_STIFFNESS, HARD_STIFFNESS, 0, 0, 0};
                const std::array<double, 6> roller{0, HARD_STIFFNESS, HARD_STIFFNESS, 0, 0, 0};
                solver.AddJoint(MakeJoint(solver, 0, first, {-half, BEAM_HEIGHT, 0}, pin));
                solver.AddJoint(MakeJoint(solver, 1, last, {half, BEAM_HEIGHT, 0}, roller));
            } else if (setup.support == Support::Cantilever) {
                solver.AddJoint(MakeJoint(solver, 0, first, {-half, BEAM_HEIGHT, 0}, stiffness));
            }

            for (int i = 0; i + 1 < setup.blocks; ++i) {
                const Vec3 anchor{-half + segment * (i + 1), BEAM_HEIGHT, 0};
                Joint joint = MakeJoint(solver, first + i, first + i + 1, anchor, stiffness);
                joint.objectBoundary = setup.splitBlocks > 0 && (i + 1) % setup.splitBlocks == 0;
                if (joint.objectBoundary && setup.splitHard)
                    joint.stiffness.fill(HARD_STIFFNESS);

                beam.interfaceJoints.push_back(solver.AddJoint(joint));
            }

            // 真ん中の重り(片持ちでない時): 真ん中の 2 つの塊に半分ずつ
            if (setup.support != Support::Cantilever) {
                solver.SetExternalForce(first + setup.blocks / 2 - 1, {0, -CENTER_LOAD / 2, 0});
                solver.SetExternalForce(first + setup.blocks / 2, {0, -CENTER_LOAD / 2, 0});
            }

            return beam;
        }

        // 梁の式の垂れ(m)。ピン: 5wL⁴/384EI + 対の重り F a(3L² − 4a²)/24EI / 片持ち: wL⁴/8EI
        double ReferenceSag(const BeamSetup& setup) {
            const double ei = setup.material.youngPa * SecondMoment();
            const double w = setup.material.density * BEAM_SIDE * BEAM_SIDE * GRAVITY;
            // 台に載せた時は台の芯どうしの間を支えの間とみなす(目安。はみ出した端の重さは数えない)
            const double l = setup.support == Support::Resting ? BEAM_LENGTH - 2 * REST_HALF_WIDTH : BEAM_LENGTH;
            if (setup.support == Support::Cantilever)
                return w * std::pow(l, 4) / (8 * ei);

            const double a = l / 2 - SegmentLength(setup.blocks) / 2;
            const double f = CENTER_LOAD / 2;
            return 5 * w * std::pow(l, 4) / (384 * ei) + f * a * (3 * l * l - 4 * a * a) / (24 * ei);
        }

        // 塊 index の局所の点の世界の y(m)
        double PointHeight(const AvbdSolver& solver, int index, Vec3 local) {
            const LabBody& body = solver.Bodies()[index];
            return (body.position + RotationMatrix(body.rotation) * local).y;
        }

        // 垂れ(m。正 = 下がった)。ピンは真ん中(塊の数が偶数ならつなぎ目の点)、片持ちは先の端
        double Sag(const Beam& beam) {
            const double segment = SegmentLength(beam.blocks);
            if (beam.solver.Joints().size() == beam.interfaceJoints.size() + 1) {
                const int tip = beam.firstBlock + beam.blocks - 1;
                return BEAM_HEIGHT - PointHeight(beam.solver, tip, {segment / 2, 0, 0});
            }

            const int left = beam.firstBlock + beam.blocks / 2 - 1;
            return BEAM_HEIGHT - PointHeight(beam.solver, left, {segment / 2, 0, 0});
        }

        // つなぎ目の点ごとの垂れ(mm。左の端 → 右の端)
        std::string ShapeText(const Beam& beam) {
            const double segment = SegmentLength(beam.blocks);
            std::string text;
            for (int i = 0; i < beam.blocks; ++i) {
                const double sag = BEAM_HEIGHT - PointHeight(beam.solver, beam.firstBlock + i, {-segment / 2, 0, 0});
                text += std::format("{:.1f} ", sag * 1000);
            }

            const double end = BEAM_HEIGHT -
                               PointHeight(beam.solver, beam.firstBlock + beam.blocks - 1, {segment / 2, 0, 0});
            text += std::format("{:.1f}", end * 1000);
            return text;
        }

        // 2 つの塊の間の折れの角度(度)
        double KinkDegrees(const Beam& beam, int jointIndex) {
            const Joint& joint = beam.solver.Joints()[jointIndex];
            const Quat a = beam.solver.Bodies()[joint.bodyA].rotation;
            const Quat b = beam.solver.Bodies()[joint.bodyB].rotation;
            const Quat relative = Quat{-a.x, -a.y, -a.z, a.w} * b;
            const double sine = std::sqrt(relative.x * relative.x + relative.y * relative.y + relative.z * relative.z);
            return 2 * std::atan2(sine, std::abs(relative.w)) * 180 / 3.14159265358979;
        }

        // --- 場面 A・B: 落ち着いた垂れと揺れ ---
        struct SagReport {
            double finalSag = 0;  // 最後の 0.5 s の平均(m)
            double earlySag = 0;  // 0.5 s の垂れ(m。落ち着く途中の反復への依りかた)
            double swing = 0;     // 最後の 1 s の最大 − 最小(m)
            int settleTick = -1;  // これより後は最後の値の ±5 %(か ±0.1 mm)に入ったまま
            double stepMicroseconds = 0;
            double objectMicroseconds = 0;  // 物の連立の組み立てと解き(1 刻みの平均)
        };

        SagReport RunSag(const BeamSetup& setup) {
            Beam beam = MakeBeam(setup);
            const int ticks = (int)(setup.seconds * 60);
            std::vector<double> sags;
            const auto started = chr::steady_clock::now();
            double objectMicroseconds = 0;
            for (int tick = 0; tick < ticks; ++tick) {
                beam.solver.Step();
                sags.push_back(Sag(beam));
                objectMicroseconds += beam.solver.Stats().objectSolveMicroseconds;
            }

            SagReport report;
            report.objectMicroseconds = objectMicroseconds / ticks;
            report.stepMicroseconds = chr::duration<double, std::micro>(chr::steady_clock::now() - started).count() /
                                      ticks;
            const int window = 30;
            for (int i = ticks - window; i < ticks; ++i)
                report.finalSag += sags[i] / window;

            report.earlySag = sags[std::min(ticks - 1, 30)];
            const auto last = std::span(sags).last(60);
            report.swing = rng::max(last) - rng::min(last);
            const double tolerance = std::max(0.05 * std::abs(report.finalSag), 1e-4);
            for (int i = ticks - 1; i >= 0; --i) {
                if (std::abs(sags[i] - report.finalSag) > tolerance) {
                    report.settleTick = i + 1;
                    break;
                }
            }

            if (report.settleTick < 0)
                report.settleTick = 0;

            return report;
        }

        // 表の全部の行に共通の解き方の値
        struct SolveSettings {
            int substeps = 1;
            double damping = 0;
            double softFraction = 1;
            bool hardJoints = false;
            bool direct = false;
            bool factorOnce = true;
            bool integer = false;
            ObjectOrder integerOrder = ObjectOrder::Sequential;
            double refactorThreshold = 0;
            int splitBlocks = 0;
            bool splitHard = false;
            std::array<int, 3> iterations{5, 10, 20};  // 比べる反復の数
            double seconds = 10;
        };

        void RunSagTable(const BeamMaterial& material, Support support, const std::vector<int>& blockCounts,
                         const SolveSettings& settings) {
            for (const int blocks : blockCounts) {
                GetObjectFactorCounter() = {};
                std::array<SagReport, 3> reports;
                const std::array<int, 3>& iterations = settings.iterations;
                for (int k = 0; k < 3; ++k) {
                    reports[k] = RunSag({.material = material,
                                         .support = support,
                                         .blocks = blocks,
                                         .iterations = iterations[k],
                                         .seconds = settings.seconds,
                                         .substeps = settings.substeps,
                                         .damping = settings.damping,
                                         .softFraction = settings.softFraction,
                                         .hardJoints = settings.hardJoints,
                                         .direct = settings.direct,
                                         .factorOnce = settings.factorOnce,
                                         .integer = settings.integer,
                                         .integerOrder = settings.integerOrder,
                                         .refactorThreshold = settings.refactorThreshold,
                                         .splitBlocks = settings.splitBlocks,
                                         .splitHard = settings.splitHard});
                }

                const BeamSetup reference{.material = material, .support = support, .blocks = blocks};
                const double expected = ReferenceSag(reference);
                const double lowest = std::min({reports[0].finalSag, reports[1].finalSag, reports[2].finalSag});
                const double highest = std::max({reports[0].finalSag, reports[1].finalSag, reports[2].finalSag});
                Log(Channel::Physics, Level::Info,
                    "{} {} 塊 {:2}(切る {}{}): 式 {:.3f} mm / 垂れ(反復の順){:.3f}・{:.3f}・{:.3f} mm(式の "
                    "{:.2f}・{:.2f}・{:.2f} 倍。"
                    "差 {:.1f} %)/ 0.5 s の垂れ {:.3f}・{:.3f}・{:.3f} mm / 揺れ {:.4f}・{:.4f}・{:.4f} mm / "
                    "落ち着く刻み {}・{}・{} / 1 刻み {:.0f}・{:.0f}・{:.0f} µs(物の解き {:.0f}・{:.0f}・{:.0f} µs)",
                    support == Support::Pinned ? "A ピン" : (support == Support::Cantilever ? "B 片持ち" : "E 台"),
                    material.name, blocks, settings.splitBlocks, settings.splitHard ? "・境は硬い" : "",
                    expected * 1000, reports[0].finalSag * 1000, reports[1].finalSag * 1000, reports[2].finalSag * 1000,
                    reports[0].finalSag / expected, reports[1].finalSag / expected, reports[2].finalSag / expected,
                    (highest - lowest) / highest * 100, reports[0].earlySag * 1000, reports[1].earlySag * 1000,
                    reports[2].earlySag * 1000, reports[0].swing * 1000, reports[1].swing * 1000,
                    reports[2].swing * 1000, reports[0].settleTick, reports[1].settleTick, reports[2].settleTick,
                    reports[0].stepMicroseconds, reports[1].stepMicroseconds, reports[2].stepMicroseconds,
                    reports[0].objectMicroseconds, reports[1].objectMicroseconds, reports[2].objectMicroseconds);
                if (settings.refactorThreshold > 0)
                    Log(Channel::Physics, Level::Info, "  分解 {} 回 / 解き {} 回", GetObjectFactorCounter().factors,
                        GetObjectFactorCounter().solves);
            }
        }

        // --- 場面 C・D: 傷んで垂れてから切れる ---
        struct DamageSetup {
            const char* name = "";
            bool centerOnly = true;    // C: 真ん中だけ / D: 全部
            double startRatio = 0.3;   // 傷み始めの時(3 s)の一番重いつなぎ目の力の比
            double threshold = 0.2;    // θ
            double rate = 1;           // 傷みの速さ(1/s)
            double strengthDecay = 0;  // D: 強さを毎秒この割合ずつ下げる
            int iterations = 10;
            SolveSettings settings;
        };

        // 真ん中の曲げの力(N·m): wL²/8 + F a
        double CenterMoment(int blocks) {
            const double w = SOFT.density * BEAM_SIDE * BEAM_SIDE * GRAVITY;
            const double a = BEAM_LENGTH / 2 - SegmentLength(blocks) / 2;
            return w * BEAM_LENGTH * BEAM_LENGTH / 8 + CENTER_LOAD / 2 * a;
        }

        void RunDamage(const DamageSetup& damage) {
            constexpr int BLOCKS = 16;
            constexpr double START_SECONDS = 3;
            constexpr double LIMIT_SECONDS = 30;
            Beam beam = MakeBeam({.material = SOFT,
                                  .blocks = BLOCKS,
                                  .iterations = damage.iterations,
                                  .substeps = damage.settings.substeps,
                                  .damping = damage.settings.damping,
                                  .softFraction = damage.settings.softFraction,
                                  .direct = damage.settings.direct,
                                  .factorOnce = damage.settings.factorOnce,
                                  .integer = damage.settings.integer,
                                  .integerOrder = damage.settings.integerOrder,
                                  .refactorThreshold = damage.settings.refactorThreshold});
            GetObjectFactorCounter() = {};
            const int center = beam.interfaceJoints[BLOCKS / 2 - 1];
            const double sectionModulus = std::pow(BEAM_SIDE, 3) / 6;
            const double strength = CenterMoment(BLOCKS) / (sectionModulus * damage.startRatio);

            std::string healthyShape;
            std::string visibleShape;
            std::string lastShape;
            double healthySag = 0;
            double visibleSeconds = -1;  // 垂れが梁の長さの 1 % を超えた時
            double breakSeconds = -1;
            double lastSag = 0;
            double lastKink = 0;
            double lastDamage = 0;
            const int ticks = (int)(LIMIT_SECONDS * 60);
            for (int tick = 0; tick < ticks; ++tick) {
                const double seconds = tick / 60.0;
                if (tick == (int)(START_SECONDS * 60)) {
                    healthySag = Sag(beam);
                    healthyShape = ShapeText(beam);
                    for (const int index : beam.interfaceJoints) {
                        Joint& joint = beam.solver.Joints()[index];
                        if (damage.centerOnly && index != center)
                            continue;

                        joint.strength = strength;
                        joint.damageThreshold = damage.threshold;
                        joint.damageRate = damage.rate;
                    }
                }

                if (seconds > START_SECONDS && damage.strengthDecay > 0) {
                    const double scale = std::max(0.0, 1 - damage.strengthDecay * (seconds - START_SECONDS));
                    for (const int index : beam.interfaceJoints)
                        beam.solver.Joints()[index].strengthScale = scale;
                }

                const std::string shapeBefore = ShapeText(beam);
                const double sagBefore = Sag(beam);
                beam.solver.Step();
                const bool anyBroken = rng::any_of(beam.interfaceJoints,
                                                   [&](int index) { return beam.solver.Joints()[index].broken; });
                if (anyBroken) {
                    breakSeconds = seconds;
                    lastShape = shapeBefore;
                    lastSag = sagBefore;
                    break;
                }

                lastDamage = 0;
                for (const int index : beam.interfaceJoints)
                    lastDamage = std::max(lastDamage, beam.solver.Joints()[index].damage);

                lastKink = KinkDegrees(beam, center);
                // 1 % を超えた時は傷み始めの後だけ数える(重りを置いた直後の揺れの行き過ぎを数えない)
                if (visibleSeconds < 0 && seconds > START_SECONDS && Sag(beam) > BEAM_LENGTH / 100) {
                    visibleSeconds = seconds;
                    visibleShape = ShapeText(beam);
                }
            }

            Log(Channel::Physics, Level::Info,
                "{}: 健全な垂れ {:.1f} mm(長さの {:.2f} %)/ 切れる前の垂れ {:.1f} mm・真ん中の折れ {:.2f}°・傷み "
                "{:.2f} / "
                "傷み始め {:.1f} s・1 % を超えた {:.2f} s・切れた {:.2f} s → 前触れ {:.2f} s(1 % から)・{:.2f} "
                "s(傷み始めから)",
                damage.name, healthySag * 1000, healthySag / BEAM_LENGTH * 100, lastSag * 1000, lastKink, lastDamage,
                START_SECONDS, visibleSeconds, breakSeconds,
                visibleSeconds >= 0 && breakSeconds >= 0 ? breakSeconds - visibleSeconds : -1.0,
                breakSeconds >= 0 ? breakSeconds - START_SECONDS : -1.0);
            Log(Channel::Physics, Level::Info, "  形(つなぎ目の点の垂れ mm・左端 → 右端)健全: {}", healthyShape);
            Log(Channel::Physics, Level::Info, "  形 1 % を超えた時: {}", visibleShape);
            Log(Channel::Physics, Level::Info, "  形 切れる直前: {}", lastShape);
            if (damage.settings.refactorThreshold > 0)
                Log(Channel::Physics, Level::Info, "  分解 {} 回 / 解き {} 回", GetObjectFactorCounter().factors,
                    GetObjectFactorCounter().solves);
        }

        // 1 つの場面の垂れを 0.1 s ごとに出す(調べる用)
        void Trace(const BeamSetup& setup) {
            Beam beam = MakeBeam(setup);
            const int ticks = (int)(setup.seconds * 60);
            for (int tick = 0; tick < ticks; ++tick) {
                beam.solver.Step();
                if (tick % 6 != 5)
                    continue;

                Log(Channel::Physics, Level::Info,
                    "  t {:.1f} s 垂れ {:.3f} mm・最大の速さ {:.4f} m/s・エネルギー {:.2f} J", (tick + 1) / 60.0,
                    Sag(beam) * 1000, beam.solver.Stats().maxSpeed, beam.solver.Stats().energy);
            }
        }

    }  // namespace

    // 木の形の物(T-1444): 一辺 BEAM_SIDE の立方体を水平の格子(x ≥ 0・z)に、種で決めた枝分かれで 1 つずつ足す。
    // 根(x = 0, z = 0)は −x の面で動かない支えに片持ちで留める。ticks 刻み走らせた次の刻みの物の連立を写し取る
    bool CaptureTreeObject(int blocks, uint32_t seed, int ticks, ObjectCapture& capture) {
        constexpr std::array<int, 4> STEP_X = {1, -1, 0, 0};
        constexpr std::array<int, 4> STEP_Z = {0, 0, 1, -1};
        const double side = BEAM_SIDE;
        const double blockMass = SOFT.density * side * side * side;
        std::vector<std::pair<int, int>> cells{{0, 0}};
        std::vector<int> parents{-1};
        std::set<std::pair<int, int>> used{{0, 0}};
        std::mt19937 random(seed);
        while ((int)cells.size() < blocks) {
            const int from = std::uniform_int_distribution<int>(0, (int)cells.size() - 1)(random);
            const int direction = std::uniform_int_distribution<int>(0, 3)(random);
            const std::pair<int, int> cell{cells[from].first + STEP_X[direction],
                                           cells[from].second + STEP_Z[direction]};
            if (cell.first < 0 || used.contains(cell))
                continue;

            used.insert(cell);
            cells.push_back(cell);
            parents.push_back(from);
        }

        sim::PhysicsScene scene;
        scene.name = "tree";
        scene.bodies.push_back(MakeBox(-1.0, BEAM_HEIGHT - 1.0, 0.05, 0.05, 0.05, 0));
        for (const auto& [x, z] : cells) {
            sim::PhysicsSceneBody body = MakeBox(x * side, BEAM_HEIGHT, side / 2, side / 2, side / 2, blockMass);
            body.position[2] = (int64_t)(z * side * METER);
            scene.bodies.push_back(body);
        }

        SolverParameters parameters;
        parameters.iterations = 2;
        parameters.objectDirectSolve = true;
        AvbdSolver solver(scene, parameters);
        const auto stiffness = InterfaceStiffness(SOFT, side);
        solver.AddJoint(MakeJoint(solver, 0, 1, {-side / 2, BEAM_HEIGHT, 0}, stiffness));
        for (int k = 1; k < (int)cells.size(); ++k) {
            const Vec3 center = solver.Bodies()[1 + k].position;
            const Vec3 parent = solver.Bodies()[1 + parents[k]].position;
            solver.AddJoint(MakeJoint(solver, 1 + parents[k], 1 + k, (center + parent) * 0.5, stiffness));
        }

        for (int tick = 0; tick < ticks; ++tick)
            solver.Step();

        capture = {};
        capture.wanted = true;
        SetObjectCapture(&capture);
        solver.Step();
        SetObjectCapture(nullptr);
        return capture.captured;
    }

    TestBeam MakeTestBeam(bool sleep, int blocks, double sleepSpeed, int sleepTicks) {
        Beam beam = MakeBeam({.material = SOFT,
                              .blocks = blocks,
                              .direct = true,
                              .sleep = sleep,
                              .sleepSpeed = sleepSpeed,
                              .sleepTicks = sleepTicks});
        for (const int index : beam.interfaceJoints) {
            Joint& joint = beam.solver.Joints()[index];
            joint.strength = 1e9;  // 強さは十分に(傷みの試験は strengthScale を下げて見る)
        }

        return {.solver = std::move(beam.solver), .firstBlock = beam.firstBlock, .blocks = beam.blocks};
    }

    double TestBeamSag(const TestBeam& beam) {
        const int left = beam.firstBlock + beam.blocks / 2 - 1;
        return BEAM_HEIGHT - PointHeight(beam.solver, left, {SegmentLength(beam.blocks) / 2, 0, 0});
    }

    bool CaptureBeamObject(bool stiff, bool cantilever, int blocks, int ticks, ObjectCapture& capture) {
        Beam beam = MakeBeam({.material = stiff ? STIFF : SOFT,
                              .support = cantilever ? Support::Cantilever : Support::Pinned,
                              .blocks = blocks,
                              .iterations = 2,
                              .direct = true});
        for (int tick = 0; tick < ticks; ++tick)
            beam.solver.Step();

        capture = {};
        capture.wanted = true;
        SetObjectCapture(&capture);
        beam.solver.Step();
        SetObjectCapture(nullptr);
        return capture.captured;
    }

    int RunBeamLab(std::span<char*> arguments) {
        BeamSetup trace{.material = SOFT};
        bool tracing = false;
        bool geometric = true;
        bool cost = false;
        bool splitTable = false;
        SolveSettings settings;
        for (size_t i = 0; i < arguments.size(); ++i) {
            const std::string name = arguments[i];
            const bool hasValue = i + 1 < arguments.size();
            if (name == "--no-geometric")
                geometric = false;
            else if (name == "--seconds" && hasValue)
                settings.seconds = std::stod(arguments[++i]);
            else if (name == "--substeps" && hasValue)
                settings.substeps = std::stoi(arguments[++i]);
            else if (name == "--damping" && hasValue)
                settings.damping = std::stod(arguments[++i]);
            else if (name == "--hard")
                settings.hardJoints = true;
            else if (name == "--direct")
                settings.direct = true;
            else if (name == "--iterations" && i + 3 < arguments.size()) {
                for (int k = 0; k < 3; ++k)
                    settings.iterations[k] = std::stoi(arguments[i + 1 + k]);

                i += 3;
            } else if (name == "--refactor")
                settings.factorOnce = false;
            else if (name == "--cost")
                cost = true;
            else if (name == "--int")
                settings.integer = true;
            else if (name == "--int-levels") {
                settings.integer = true;
                settings.integerOrder = ObjectOrder::Levels;
            } else if (name == "--refactor-threshold" && hasValue)
                settings.refactorThreshold = std::stod(arguments[++i]);
            else if (name == "--split" && hasValue)
                settings.splitBlocks = std::stoi(arguments[++i]);
            else if (name == "--split-hard")
                settings.splitHard = true;
            else if (name == "--split-table")
                splitTable = true;
            else if (name == "--soft-fraction" && hasValue)
                settings.softFraction = std::stod(arguments[++i]);
            else if (name == "--trace" && i + 4 < arguments.size()) {
                // --trace pinned|cantilever 塊の数 反復 stiff|soft
                tracing = true;
                trace.support = std::string(arguments[i + 1]) == "cantilever" ? Support::Cantilever : Support::Pinned;
                trace.blocks = std::stoi(arguments[i + 2]);
                trace.iterations = std::stoi(arguments[i + 3]);
                trace.material = std::string(arguments[i + 4]) == "stiff" ? STIFF : SOFT;
                i += 4;
            }
        }

        if (tracing) {
            trace.seconds = settings.seconds;
            trace.substeps = settings.substeps;
            trace.damping = settings.damping;
            trace.softFraction = settings.softFraction;
            trace.hardJoints = settings.hardJoints;
            trace.direct = settings.direct;
            trace.factorOnce = settings.factorOnce;
            trace.integer = settings.integer;
            trace.integerOrder = settings.integerOrder;
            trace.geometric = geometric;
            Log(Channel::Physics, Level::Info, "trace: 式 {:.3f} mm", ReferenceSag(trace) * 1000);
            Trace(trace);
            return 0;
        }

        Log(Channel::Physics, Level::Info,
            "beam_lab: 梁 {} m・断面 {} m 角・真ん中の重り {} N・{} s・小刻み {}・減衰 {} s・柔らかい行の罰則の割合 "
            "{}・物ごとに直接 {}(分解は小刻みに 1 回 {}・整数 {}・段の順 {})。垂れは最後の 0.5 s "
            "の平均。"
            "反復 {}・{}・{} の順",
            BEAM_LENGTH, BEAM_SIDE, CENTER_LOAD, settings.seconds, settings.substeps, settings.damping,
            settings.softFraction, settings.direct, settings.factorOnce, settings.integer,
            settings.integerOrder == ObjectOrder::Levels, settings.iterations[0], settings.iterations[1],
            settings.iterations[2]);
        // T-1444 ①: 塊 256 の梁を、そのまま 1 つの物で直接解く(--split 0)か、--split m ごとに物を切って間を AVBD の反復にするか
        if (splitTable) {
            for (const BeamMaterial& material : {STIFF, SOFT}) {
                RunSagTable(material, Support::Pinned, {256}, settings);
                RunSagTable(material, Support::Cantilever, {256}, settings);
            }

            return 0;
        }

        if (cost) {
            for (const BeamMaterial& material : {STIFF, SOFT}) {
                RunSagTable(material, Support::Pinned, {16, 64, 256}, settings);
                RunSagTable(material, Support::Cantilever, {64}, settings);
            }

            return 0;
        }

        for (const BeamMaterial& material : {STIFF, SOFT}) {
            RunSagTable(material, Support::Pinned, {8, 16, 32}, settings);
            RunSagTable(material, Support::Cantilever, {16, 32}, settings);
            RunSagTable(material, Support::Resting, {16, 32}, settings);
        }

        RunDamage({.name = "C 真ん中だけ傷む(速さ 0.5)", .rate = 0.5, .settings = settings});
        RunDamage({.name = "C 真ん中だけ傷む(速さ 2)", .rate = 2, .settings = settings});
        RunDamage({.name = "C 真ん中だけ傷む(速さ 2・反復 5)", .rate = 2, .iterations = 5, .settings = settings});
        RunDamage({.name = "C 真ん中だけ傷む(速さ 2・反復 20)", .rate = 2, .iterations = 20, .settings = settings});
        RunDamage({.name = "D 全部の強さを毎秒 10 % 下げる",
                   .centerOnly = false,
                   .startRatio = 0.15,
                   .strengthDecay = 0.1,
                   .settings = settings});
        return 0;
    }

}  // namespace bicameral::lab
