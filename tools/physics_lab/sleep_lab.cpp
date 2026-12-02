// sleep_lab.cpp — 物のスリープの測り(T-1461・物の列 O。design-objects §1.4)。physics_lab --sleep で走らせる。
// ① 止まり方: 積み木(10 段)・壁(れんが 300)・山(箱 50。16 s で囲いの壁を 1 枚消す)・梁(塊 16・ジョイント)を
//    スリープのありとなしで走らせ、止まってから全部スリープするまでのティック・終わりの位置の差・梁の垂れの差を比べる。
// ② ウェイク: スリープした積み木を 押す / 上から箱を落とす / 一番下の箱を消す、スリープした梁のジョイントの強さを下げる で、
//    条件が来たティックからウェイクまでの遅れ(ティック)と、その後の動きがスリープなしと同じかを見る。
// ③ 2 回流して同じか(D-709)。
// 試験の場面で、ゲームの中身ではない(D-006)。
#include "sleep_lab.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <functional>
#include <string>
#include <vector>

#include "avbd_solver.h"
#include "beam_lab.h"
#include "core/aliases.h"
#include "core/log.h"
#include "sim/physics_scene.h"

namespace bicameral::lab {

    namespace {

        constexpr double METER = 1 << 20;
        constexpr int TICKS_PER_SECOND = 60;
        constexpr int EVENT_TICK = 420;      // ウェイクの試験の条件が来るティック(積み木が止まってスリープした後)
        constexpr int SETTLE_LIMIT = 120;    // 止まってからスリープするまでの上限(2 s)
        constexpr double SAME_RATIO = 0.01;  // ありとなしの差の目安(±1 %)

        struct SleepOptions {
            double sleepSpeed = 0.02;
            int sleepTicks = 30;
            int traceFirst = -1;  // --trace a b: 山のティック a〜b のありとなしを並べて出す
            int traceLast = -1;
        };

        // 1 回の走り
        struct Trace {
            std::vector<LabBody> bodies;  // 終わりの状態
            std::vector<StepStats> stats;
            double awakeMicroseconds = 0;  // 解いたティックの平均
            double quietMicroseconds = 0;  // 解きを全部飛ばしたティックの平均
            int quietTicks = 0;
            uint64_t hash = 0;
        };

        using TickHook = std::function<void(AvbdSolver&, int)>;

        uint64_t HashBodies(const std::vector<LabBody>& bodies) {
            uint64_t hash = 1469598103934665603ull;
            const auto mix = [&](double value) {
                uint64_t bits = 0;
                std::memcpy(&bits, &value, sizeof(bits));
                for (int i = 0; i < 8; ++i) {
                    hash ^= (bits >> (8 * i)) & 0xFF;
                    hash *= 1099511628211ull;
                }
            };
            for (const LabBody& body : bodies) {
                for (const double value : {body.position.x, body.position.y, body.position.z, body.rotation.x,
                                           body.rotation.y, body.rotation.z, body.rotation.w})
                    mix(value);
            }

            return hash;
        }

        // before は Step の前、after は Step の後に呼ぶ(ティックの番号を渡す)
        Trace Run(AvbdSolver& solver, int ticks, const TickHook& before = {}, const TickHook& after = {}) {
            Trace trace;
            double awake = 0;
            double quiet = 0;
            for (int tick = 0; tick < ticks; ++tick) {
                if (before)
                    before(solver, tick);

                const auto started = chr::steady_clock::now();
                solver.Step();
                const double microseconds = chr::duration<double, std::micro>(chr::steady_clock::now() - started)
                                                .count();
                trace.stats.push_back(solver.Stats());
                if (solver.Stats().awakeBodies == 0 && solver.Stats().sleepingBodies > 0) {
                    quiet += microseconds;
                    ++trace.quietTicks;
                } else {
                    awake += microseconds;
                }

                if (after)
                    after(solver, tick);
            }

            trace.bodies = solver.Bodies();
            trace.hash = HashBodies(trace.bodies);
            trace.quietMicroseconds = trace.quietTicks > 0 ? quiet / trace.quietTicks : 0;
            trace.awakeMicroseconds = ticks > trace.quietTicks ? awake / (ticks - trace.quietTicks) : 0;
            return trace;
        }

        SolverParameters Parameters(bool sleep, const SleepOptions& options) {
            SolverParameters parameters;
            parameters.sleep = sleep;
            parameters.sleepSpeed = options.sleepSpeed;
            parameters.sleepTicks = options.sleepTicks;
            return parameters;
        }

        // スリープなしの走りで、これより後は最大の速さが閾値の下のままのティック(止まった時)
        int SettleTick(const Trace& trace, double speed, int from = 0, int to = -1) {
            const int last = to < 0 ? (int)trace.stats.size() : to;
            int settle = from;
            for (int tick = from; tick < last; ++tick) {
                if (trace.stats[tick].maxSpeed >= speed)
                    settle = tick + 1;
            }

            return settle;
        }

        // from から後に、ティックの終わりで動く塊が全部スリープした最初のティック(-1 = ならない)
        int FirstAllSleepingTick(const Trace& trace, int dynamicBodies, int from = 0) {
            for (int tick = from; tick < (int)trace.stats.size(); ++tick) {
                if (trace.stats[tick].sleepingBodies == dynamicBodies)
                    return tick;
            }

            return -1;
        }

        int FirstWakeTick(const Trace& trace, int from) {
            for (int tick = from; tick < (int)trace.stats.size(); ++tick) {
                if (trace.stats[tick].wokenBodies > 0)
                    return tick;
            }

            return -1;
        }

        int DynamicCount(const std::vector<LabBody>& bodies) {
            return (int)rng::count_if(bodies, [](const LabBody& body) { return body.IsDynamic() && body.active; });
        }

        // 動く塊の終わりの位置の差の最大(m)と、重心の高さの差(m)
        struct Difference {
            double maxPosition = 0;
            double centerHeight = 0;
            double centerHeightBase = 0;  // 比べる元の重心の高さ(地面の上)
        };

        Difference Compare(const std::vector<LabBody>& a, const std::vector<LabBody>& b) {
            Difference difference;
            double mass = 0;
            double heightA = 0;
            double heightB = 0;
            for (size_t i = 0; i < a.size(); ++i) {
                if (!a[i].IsDynamic() || !a[i].active)
                    continue;

                difference.maxPosition = std::max(difference.maxPosition, Length(a[i].position - b[i].position));
                mass += a[i].mass;
                heightA += a[i].mass * a[i].position.y;
                heightB += b[i].mass * b[i].position.y;
            }

            if (mass > 0) {
                difference.centerHeight = std::abs(heightA - heightB) / mass;
                difference.centerHeightBase = heightB / mass;
            }

            return difference;
        }

        double MaxSpeedBetween(const Trace& trace, int from, int to) {
            double speed = 0;
            for (int tick = from; tick < std::min(to, (int)trace.stats.size()); ++tick)
                speed = std::max(speed, trace.stats[tick].maxSpeed);

            return speed;
        }

        bool Report(bool passed, const std::string& text) {
            Log(Channel::Physics, Level::Info, "{} {}", passed ? "OK  " : "FAIL", text);
            return passed;
        }

        // --- ① 止まり方 ---
        bool CompareSettling(const std::string& name, const sim::PhysicsScene& scene, int ticks,
                             const SleepOptions& options, bool byCenter) {
            AvbdSolver plain(scene, Parameters(false, options));
            AvbdSolver sleepy(scene, Parameters(true, options));
            const Trace off = Run(plain, ticks);
            const Trace on = Run(sleepy, ticks);

            const int dynamic = DynamicCount(on.bodies);
            const int settle = SettleTick(off, options.sleepSpeed);
            const int asleep = FirstAllSleepingTick(on, dynamic);
            const Difference difference = Compare(on.bodies, off.bodies);
            const double size = 2 * Length(on.bodies.back().halfExtent) / std::sqrt(3.0);  // 箱の辺の目安
            const double ratio = byCenter ? difference.centerHeight / std::max(difference.centerHeightBase, 1e-9)
                                          : difference.maxPosition / size;
            const bool sleptInTime = asleep >= 0 && asleep - settle <= SETTLE_LIMIT;
            const bool same = ratio <= SAME_RATIO;
            return Report(sleptInTime && same,
                          std::format("{}: 止まった {} → 全部スリープ {}(差 {} ティック)/ 位置の差 最大 {:.2f} mm・"
                                      "重心の高さ {:.2f} mm({}{:.2f} %)/ 終わりの速さ なし {:.4f} m/s / "
                                      "解きを飛ばしたティック {} / 1 ティック 解く {:.0f} µs・飛ばす {:.1f} µs(CPU)",
                                      name, settle, asleep, asleep - settle, difference.maxPosition * 1000,
                                      difference.centerHeight * 1000, byCenter ? "重心で " : "箱の辺に ", ratio * 100,
                                      MaxSpeedBetween(off, ticks - 60, ticks), on.quietTicks, on.awakeMicroseconds,
                                      on.quietMicroseconds));
        }

        // ティックごとの動く塊の位置(差が初めて開くティックを見る)
        struct PositionLog {
            std::vector<std::vector<Vec3>> ticks;

            TickHook Hook() {
                return [this](AvbdSolver& solver, int) {
                    std::vector<Vec3> positions;
                    for (const LabBody& body : solver.Bodies())
                        positions.push_back(body.position);
                    ticks.push_back(std::move(positions));
                };
            }

            // other と位置の差が limit(m)を初めて超えたティック(-1 = 超えない)と、to の前のティックの差の最大
            [[nodiscard]] std::pair<int, double> Diverge(const PositionLog& other, double limit, int to) const {
                int first = -1;
                double atEnd = 0;
                for (int tick = 0; tick < to; ++tick) {
                    double worst = 0;
                    for (size_t i = 0; i < ticks[tick].size(); ++i)
                        worst = std::max(worst, Length(ticks[tick][i] - other.ticks[tick][i]));
                    if (first < 0 && worst > limit)
                        first = tick;
                    atEnd = worst;
                }

                return {first, atEnd};
            }
        };

        // 山: 16 s で囲いの壁が消える = 支えが消えたウェイクも見る。落ちて積もる・崩れるはカオスなので、差は
        // 「スリープなしで、初めてスリープが起きたティックに 1 つの箱を 0.1 mm ずらした時の差」(カオスの目安)と並べて見る
        bool ComparePile(const SleepOptions& options) {
            const sim::PhysicsScene scene = sim::MakePileScene(1);
            const int ticks = (int)scene.tickCount;
            int removeTick = -1;
            for (const sim::PhysicsSceneBody& body : scene.bodies) {
                if (body.removeTick != UINT64_MAX)
                    removeTick = (int)body.removeTick;
            }

            PositionLog logOff;
            PositionLog logOn;
            PositionLog logChaos;
            AvbdSolver plain(scene, Parameters(false, options));
            AvbdSolver sleepy(scene, Parameters(true, options));
            AvbdSolver nudged(scene, Parameters(false, options));
            const Trace off = Run(plain, ticks, {}, logOff.Hook());
            const Trace on = Run(sleepy, ticks, {}, logOn.Hook());
            int firstSleep = 0;
            while (firstSleep < ticks && on.stats[firstSleep].fellAsleep == 0)
                ++firstSleep;

            // ずらすのは、その時に一番新しく現れた箱(まだ落ちている。接触で戻されない)
            int nudgeBody = -1;
            for (int i = 0; i < (int)scene.bodies.size(); ++i) {
                const sim::PhysicsSceneBody& body = scene.bodies[i];
                if (body.massMilligrams > 0 && (int)body.spawnTick <= firstSleep &&
                    (nudgeBody < 0 || body.spawnTick >= scene.bodies[nudgeBody].spawnTick))
                    nudgeBody = i;
            }

            const Trace chaos = Run(
                nudged, ticks,
                [&](AvbdSolver& solver, int tick) {
                    if (tick == firstSleep)
                        solver.Push(nudgeBody, {0.0001 * TICKS_PER_SECOND, 0, 0});  // 1 ティックで 0.1 mm
                    else if (tick == firstSleep + 1)
                        solver.Push(nudgeBody, {-0.0001 * TICKS_PER_SECOND, 0, 0});
                },
                logChaos.Hook());

            const int dynamic = DynamicCount(on.bodies);
            const int settle = SettleTick(off, options.sleepSpeed, 0, removeTick);
            const int asleep = FirstAllSleepingTick(on, dynamic);
            const auto [divergeOn, beforeOn] = logOn.Diverge(logOff, 0.001, removeTick);
            const auto [divergeChaos, beforeChaos] = logChaos.Diverge(logOff, 0.001, removeTick);
            const int wake = FirstWakeTick(on, removeTick);
            const int settleAfter = SettleTick(off, options.sleepSpeed, removeTick, ticks);
            const int asleepAfter = FirstAllSleepingTick(on, dynamic, removeTick);
            const Difference after = Compare(on.bodies, off.bodies);
            const Difference baseline = Compare(chaos.bodies, off.bodies);
            double kickOn = 0;
            double kickOff = 0;
            for (int tick = 0; tick < ticks; ++tick) {
                kickOn = std::max(kickOn, on.stats[tick].kick);
                kickOff = std::max(kickOff, off.stats[tick].kick);
            }

            if (options.traceFirst >= 0) {
                for (int tick = options.traceFirst; tick < std::min(options.traceLast, ticks); ++tick) {
                    const StepStats& a = on.stats[tick];
                    const StepStats& b = off.stats[tick];
                    double worst = 0;
                    int worstBody = -1;
                    for (size_t i = 0; i < logOn.ticks[tick].size(); ++i) {
                        const double d = Length(logOn.ticks[tick][i] - logOff.ticks[tick][i]);
                        if (d > worst) {
                            worst = d;
                            worstBody = (int)i;
                        }
                    }
                    Log(Channel::Physics, Level::Info,
                        "  {} あり: ウェイク中 {} スリープ {} ウェイク {} 寝た {} 食い込み {:.1f} mm 飛び {:.2f}(#{}) "
                        "最深 #{}-#{} / "
                        "なし: 食い込み {:.1f} mm 飛び {:.2f}(#{}) / 差 {:.2f} mm #{}",
                        tick, a.awakeBodies, a.sleepingBodies, a.wokenBodies, a.fellAsleep, a.maxPenetration * 1000,
                        a.kick, a.kickBody, a.deepestBodyA, a.deepestBodyB, b.maxPenetration * 1000, b.kick, b.kickBody,
                        worst * 1000, worstBody);
                }
            }

            // 合否: 止まってからスリープするまで・ウェイクの遅れ
            // 速度の飛びと位置の差は、落ちて積もる所がカオス(--trace で見ると、差はスリープの前後の 0.01 mm から
            // 落ちてくる箱との当たりで広がり、食い込みと飛びはありとなしで同じ)なので合否に入れず、目安と並べて出す
            const bool passed = asleep >= 0 && asleep - settle <= SETTLE_LIMIT && wake >= 0 && wake - removeTick <= 1;
            return Report(
                passed,
                std::format(
                    "山(箱 50・30 s): 止まった {} → 全部スリープ {}(差 {})/ 初めのスリープ {} / 壁が消える {}(スリープ "
                    "{} 個)→ "
                    "ウェイク {}(遅れ {} ティック・{} 個)/ 崩れて止まった {} → 全部スリープ {} / 速度の飛びの最大 あり "
                    "{:.2f}・なし {:.2f} m/s / 位置の差が 1 mm を超える あり {}・カオスの目安 {}、壁が消える前の差 "
                    "あり {:.0f}・目安 {:.0f} mm / 終わりの重心の高さの差 あり {:.1f}・目安 {:.1f} mm / "
                    "1 ティック 解く {:.0f} µs・飛ばす {:.1f} µs(CPU)",
                    settle, asleep, asleep - settle, firstSleep, removeTick, on.stats[removeTick - 1].sleepingBodies,
                    wake, wake - removeTick, wake >= 0 ? on.stats[wake].wokenBodies : 0, settleAfter, asleepAfter,
                    kickOn, kickOff, divergeOn, divergeChaos, beforeOn * 1000, beforeChaos * 1000,
                    after.centerHeight * 1000, baseline.centerHeight * 1000, on.awakeMicroseconds,
                    on.quietMicroseconds));
        }

        bool CompareBeam(const SleepOptions& options) {
            constexpr int BLOCKS = 16;
            constexpr int TICKS = 600;
            TestBeam plain = MakeTestBeam(false, BLOCKS, options.sleepSpeed, options.sleepTicks);
            TestBeam sleepy = MakeTestBeam(true, BLOCKS, options.sleepSpeed, options.sleepTicks);
            std::vector<double> sagOff;
            std::vector<double> sagOn;
            const Trace off = Run(plain.solver, TICKS, {},
                                  [&](AvbdSolver&, int) { sagOff.push_back(TestBeamSag(plain)); });
            const Trace on = Run(sleepy.solver, TICKS, {},
                                 [&](AvbdSolver&, int) { sagOn.push_back(TestBeamSag(sleepy)); });

            const int settle = SettleTick(off, options.sleepSpeed);
            const int asleep = FirstAllSleepingTick(on, BLOCKS);
            const double ratio = std::abs(sagOn.back() - sagOff.back()) / sagOff.back();
            return Report(
                asleep >= 0 && asleep - settle <= SETTLE_LIMIT && ratio <= SAME_RATIO,
                std::format("梁(塊 16・ジョイント・10 s): 止まった {} → 全部スリープ {}(差 {})/ 垂れ なし "
                            "{:.3f} mm・あり {:.3f} mm(差 {:.3f} %)/ 終わりの速さ なし {:.5f} m/s / "
                            "1 ティック 解く {:.0f} µs・飛ばす {:.1f} µs(CPU)",
                            settle, asleep, asleep - settle, sagOff.back() * 1000, sagOn.back() * 1000, ratio * 100,
                            MaxSpeedBetween(off, TICKS - 60, TICKS), on.awakeMicroseconds, on.quietMicroseconds));
        }

        // --- ② ウェイク(積み木)---
        struct WakeCase {
            const char* name;
            std::function<void(sim::PhysicsScene&)> editScene;
            TickHook before;
        };

        bool WakeOnStack(const WakeCase& wakeCase, const SleepOptions& options, uint64_t* hash) {
            constexpr int TICKS = 900;
            sim::PhysicsScene scene = sim::MakeStackScene();
            if (wakeCase.editScene)
                wakeCase.editScene(scene);

            AvbdSolver plain(scene, Parameters(false, options));
            AvbdSolver sleepy(scene, Parameters(true, options));
            int contactTick = -1;  // スリープなしで、新しい物と積み木の一番上の接触ができたティック
            const int top = 10;
            const int dropped = (int)scene.bodies.size() - 1;
            const Trace off = Run(plain, TICKS, wakeCase.before, [&](AvbdSolver& solver, int tick) {
                if (contactTick < 0 && dropped > top && solver.Manifolds().contains({top, dropped}))
                    contactTick = tick;
            });
            const Trace on = Run(sleepy, TICKS, wakeCase.before);
            if (hash != nullptr)
                *hash = on.hash;

            const int asleepBefore = on.stats[EVENT_TICK - 1].sleepingBodies;
            const int wake = FirstWakeTick(on, EVENT_TICK);
            const int reference = contactTick >= 0 ? contactTick : EVENT_TICK;
            const int delay = wake - reference;
            const Difference difference = Compare(on.bodies, off.bodies);
            const double speedOn = MaxSpeedBetween(on, wake, wake + 30);
            const double speedOff = MaxSpeedBetween(off, wake, wake + 30);
            // 位置の差は崩れる場面(押す・消す)ではカオスで広がるので合否に入れない。弾けないことは速さで見る
            const bool passed = asleepBefore == 10 && wake >= 0 && delay <= 1 && speedOn <= speedOff * 1.2 + 0.05;
            return Report(passed,
                          std::format("積み木 {}: 条件 {}(前にスリープ {} 個)→ ウェイク {}(遅れ {} ティック・{} 個)/ "
                                      "ウェイク後 0.5 s の最大の速さ あり {:.3f}・なし {:.3f} m/s / "
                                      "終わりの位置の差 最大 {:.2f} mm",
                                      wakeCase.name, reference, asleepBefore, wake, delay,
                                      wake >= 0 ? on.stats[wake].wokenBodies : 0, speedOn, speedOff,
                                      difference.maxPosition * 1000));
        }

        // --- ② ウェイク(梁のジョイントの強さが下がる = 燃える代わり)---
        bool WakeOnBeam(const SleepOptions& options) {
            constexpr int BLOCKS = 16;
            constexpr int TICKS = 900;
            constexpr double SMALL_RATIO = 0.3;  // 傷み始め(0.5)の下: ウェイクしない
            constexpr double LARGE_RATIO = 0.8;  // 上: ウェイクして傷み、垂れてから切れる
            const int smallTick = EVENT_TICK;
            const int largeTick = EVENT_TICK + 60;

            // 強さの割合は、スリープした梁の覚えた力から決め、なしの走りにも同じ値を使う
            double baseRatio = 0;
            const auto setScale = [&](AvbdSolver& solver, double target) {
                if (baseRatio == 0) {
                    for (const Joint& joint : solver.Joints())
                        baseRatio = std::max(baseRatio, joint.loadRatio);
                }

                for (Joint& joint : solver.Joints()) {
                    if (joint.strength > 0)
                        joint.strengthScale = baseRatio / target;
                }
            };
            const TickHook before = [&](AvbdSolver& solver, int tick) {
                if (tick == smallTick)
                    setScale(solver, SMALL_RATIO);
                else if (tick == largeTick)
                    setScale(solver, LARGE_RATIO);
            };
            const auto firstBreak = [](const std::vector<int>& broken) {
                return broken.empty() ? -1 : broken.front();
            };

            TestBeam sleepy = MakeTestBeam(true, BLOCKS, options.sleepSpeed, options.sleepTicks);
            std::vector<int> brokenOn;
            const Trace on = Run(sleepy.solver, TICKS, before, [&](AvbdSolver& solver, int tick) {
                if (brokenOn.empty() && rng::any_of(solver.Joints(), [](const Joint& joint) { return joint.broken; }))
                    brokenOn.push_back(tick);
            });
            TestBeam plain = MakeTestBeam(false, BLOCKS, options.sleepSpeed, options.sleepTicks);
            std::vector<int> brokenOff;
            Run(plain.solver, TICKS, before, [&](AvbdSolver& solver, int tick) {
                if (brokenOff.empty() && rng::any_of(solver.Joints(), [](const Joint& joint) { return joint.broken; }))
                    brokenOff.push_back(tick);
            });

            const int asleepAtSmall = on.stats[smallTick - 1].sleepingBodies;
            const int wakeSmall = FirstWakeTick(on, smallTick);
            const int wake = FirstWakeTick(on, largeTick);
            const int breakOn = firstBreak(brokenOn);
            const int breakOff = firstBreak(brokenOff);
            const bool passed = asleepAtSmall == BLOCKS && (wakeSmall < 0 || wakeSmall >= largeTick) && wake >= 0 &&
                                wake - largeTick <= 1 && breakOn >= 0 && std::abs(breakOn - breakOff) <= 2;
            return Report(passed,
                          std::format("梁のジョイントの強さを下げる: 力の比 {:.1f} {}(前にスリープ {} 個)→ ウェイク "
                                      "{} / 力の比 {:.1f} {} → ウェイク {}(遅れ {} ティック)/ 最初に切れる "
                                      "あり {}・なし {}",
                                      SMALL_RATIO, smallTick, asleepAtSmall,
                                      wakeSmall >= 0 && wakeSmall < largeTick ? std::to_string(wakeSmall) : "なし",
                                      LARGE_RATIO, largeTick, wake, wake - largeTick, breakOn, breakOff));
        }

        sim::PhysicsSceneBody DroppedBox(const sim::PhysicsScene& scene) {
            sim::PhysicsSceneBody body = scene.bodies.back();
            body.massMilligrams = 100ull * 1000000;
            body.position[1] += 3 * (int64_t)METER;
            body.position[0] += (int64_t)(0.2 * METER);
            body.spawnTick = EVENT_TICK;
            return body;
        }

    }  // namespace

    int RunSleepLab(std::span<char*> arguments) {
        SleepOptions options;
        for (size_t i = 0; i + 1 < arguments.size(); ++i) {
            const std::string name = arguments[i];
            if (name == "--sleep-speed")
                options.sleepSpeed = std::stod(arguments[++i]);
            else if (name == "--sleep-ticks")
                options.sleepTicks = std::stoi(arguments[++i]);
            else if (name == "--trace" && i + 2 < arguments.size()) {
                options.traceFirst = std::stoi(arguments[++i]);
                options.traceLast = std::stoi(arguments[++i]);
            }
        }

        Log(Channel::Physics, Level::Info, "スリープ: 速さ {} m/s の下で {} ティック続いたら島ごと", options.sleepSpeed,
            options.sleepTicks);
        int failures = 0;
        const auto count = [&](bool passed) {
            failures += passed ? 0 : 1;
        };

        // --- ① 止まり方 ---
        count(CompareSettling("積み木(1 m × 10 段・10 s)", sim::MakeStackScene(), 600, options, false));
        count(CompareSettling("壁(れんが 300・10 s)", sim::MakeWallScene(), 600, options, false));
        count(ComparePile(options));
        count(CompareBeam(options));

        // --- ② ウェイク ---
        uint64_t firstHash = 0;
        const WakeCase push{.name = "押す(一番上を 1 m/s)", .before = [](AvbdSolver& solver, int tick) {
                                if (tick == EVENT_TICK)
                                    solver.Push(10, {1, 0, 0});
                            }};
        count(WakeOnStack(push, options, &firstHash));
        count(WakeOnStack({.name = "上から箱を落とす(100 kg・3 m)",
                           .editScene = [](sim::PhysicsScene& scene) { scene.bodies.push_back(DroppedBox(scene)); }},
                          options, nullptr));
        count(WakeOnStack({.name = "一番下の箱を消す",
                           .editScene = [](sim::PhysicsScene& scene) { scene.bodies[1].removeTick = EVENT_TICK; }},
                          options, nullptr));
        count(WakeOnBeam(options));

        // --- ③ 2 回流して同じ ---
        uint64_t secondHash = 0;
        WakeOnStack(push, options, &secondHash);
        count(Report(firstHash == secondHash,
                     std::format("2 回流して同じ(押す): {:016x} / {:016x}", firstHash, secondHash)));

        Log(Channel::Physics, Level::Info, "スリープの測り: 不合格 {}", failures);
        return failures == 0 ? 0 : 1;
    }

}  // namespace bicameral::lab
