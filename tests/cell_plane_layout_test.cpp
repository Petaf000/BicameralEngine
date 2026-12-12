// cell_plane_layout_test.cpp — 新しいセルの欄の型と頁の面の並び(T-1407 = C-0。design-cells §1.1〜§1.3)の CPU のテスト。確かめること:
//   1. セルの 48 B の欄(共通の登録 common/cell_planes.hlsli・T-1651・design-gpuworld-pages §2: 物質 ID u8 × 8・量 u16 × 8・
//      温度 u16・液体の P の暖めた始まり f16・気体の q f16・気体の前の Δp' f16・気体の面の速さ f16 × 3・圧のずれ f16・
//      液体の面の速さ f16 × 3・印 u16)を登録の順に置くと、面 5 枚(8・16・8・8・8 B)・頁 24 KB の並びが登録から出て、
//      シェーダーが読む番地の定数(CELL_PLANE_* ほか)と同じ
//   4. 手で書いた番地(液体 shaders/sim/liquid_pressure.hlsli の LQ_*・試作 shaders/bench/cell_page.hlsl の CP_PLANE_*・
//      soft_pressure.hlsl の SP_*)をファイルの文字から読み、登録の番地と同じか(番地の二重持ちを見張る。T-1651)
//   2. SfDescValid: 新しい型の決まり(保存量は U16 か整数・F16 は頁の面だけで保存量にしない・頁の面は真実のセル/面の小さい型)
//   3. SfValueFits: U8 / U16 / F16 の範囲
// 今の欄(I64 / I32 / U32)の決まりは変えていない(既存の試験 field_storage・field_owner・placement_refine などが確かめる)。
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include "common/cell_planes.hlsli"
#include "common/state_field.hlsli"
#include "core/log.h"
#include "core/singleton.h"

using namespace bicameral;
using namespace bicameral::state_field;
using namespace bicameral::cell_planes;

namespace {

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        Log(Channel::Sim, Level::Error, "FAILED: {}", text);
        ++failureCount;
    }

    constexpr uint32_t PLANE_TRUTH = SF_FLAG_HASHED | SF_FLAG_PAGE_PLANE;

    // --- セルの 48 B の登録(共通の登録 common/cell_planes.hlsli・T-1651。design-gpuworld-pages §2 の順)---
    struct CellField {
        const char* name;
        SfFieldDesc desc;
        SfPlaneSlot expected;  // シェーダーが読む番地の定数で書いた置き場
    };

    SfPlaneSlot MakeSlot(uint32_t plane, uint32_t pageOffset, uint32_t stride, uint32_t cellOffset) {
        return SfPlaneSlot{
            .plane = plane, .pageOffsetBytes = pageOffset, .strideBytes = stride, .cellOffsetBytes = cellOffset};
    }

    std::array<CellField, CELL_FIELD_COUNT> CellFields() {
        constexpr std::array<const char*, CELL_FIELD_COUNT> NAMES = {"物質 ID",        "量",
                                                                     "温度",           "液体の P の暖めた始まり",
                                                                     "気体の q",       "気体の前の Δp'",
                                                                     "気体の面の速さ", "圧のずれ p'",
                                                                     "液体の面の速さ", "印"};
        std::array<CellField, CELL_FIELD_COUNT> fields{};
        for (uint32_t field = 0; field < CELL_FIELD_COUNT; ++field)
            fields[field] = {NAMES[field], CellPlaneFieldDesc(field), CellPlaneSlot(field)};

        return fields;
    }

    bool SameSlot(SfPlaneSlot a, SfPlaneSlot b) {
        return a.plane == b.plane && a.pageOffsetBytes == b.pageOffsetBytes && a.strideBytes == b.strideBytes &&
               a.cellOffsetBytes == b.cellOffsetBytes;
    }

    // --- 1. 48 B の並びが登録から出る ---
    void TestCellLayout() {
        SfPlaneCursor cursor = SfMakePlaneCursor();
        for (const CellField& field : CellFields()) {
            Expect(SfDescValid(field.desc), std::string("登録が通る: ") + field.name);

            const SfPlaneSlot slot = SfPlaneSlotOf(cursor, field.desc);
            Expect(SameSlot(slot, field.expected), std::string("置き場: ") + field.name);
            Log(Channel::Sim, Level::Info, "  {}: 面 {}・頁の中 {} B・1 セル {} B の {} B 目", field.name, slot.plane,
                slot.pageOffsetBytes, slot.strideBytes, slot.cellOffsetBytes);

            cursor = SfPlaceOnPage(cursor, field.desc);
        }

        Expect(cursor.planeCount == 5u, "面は 5 枚");
        Expect(SfPlaneCellBytes(cursor) == 48u, "1 セル 48 B");
        Expect(SfPlanePageBytes(cursor) == 24u * 1024u, "頁 24 KB");

        Expect(CellPlanesMatchRegistration(), "番地の定数 = 登録の並び(cell_planes.hlsli の static_assert と同じ)");
        Expect(cursor.used == cursor.capacity, "面 E の余り 0 B");

        // 面 C の余りも 0 B(T-1519 の食い違いを ADR-0585 の並びで解いた形)
        Expect(CellPlaneSlot(CELL_FIELD_GAS_PREVIOUS_CHANGE).cellOffsetBytes + 2u == CELL_STRIDE_C, "面 C の余り 0 B");

        // 欄を足しても並びは登録から出る(例: u16 × 4 を足すと面がもう 1 枚 = 56 B)
        const SfFieldDesc extra = SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, PLANE_TRUTH,
                                                  4);
        const SfPlaneSlot extraSlot = SfPlaneSlotOf(cursor, extra);
        Expect(SameSlot(extraSlot, MakeSlot(5, 24576, 8, 0)), "足した欄は 6 枚目の面");
        Expect(SfPlaneCellBytes(SfPlaceOnPage(cursor, extra)) == 56u, "足すと 1 セル 56 B");

        // 小さい欄が大きい面の残りに入る(16 B の面に 12 B + 4 B)
        SfPlaneCursor packed = SfMakePlaneCursor();
        const SfFieldDesc twelve = SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME,
                                                   PLANE_TRUTH, 6);
        const SfFieldDesc four = SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, PLANE_TRUTH,
                                                 2);
        packed = SfPlaceOnPage(packed, twelve);
        Expect(SameSlot(SfPlaneSlotOf(packed, four), MakeSlot(0, 0, 16, 12)), "16 B の面の残りに入る");
        packed = SfPlaceOnPage(packed, four);
        Expect(SfPlaneCellBytes(packed) == 16u && packed.planeCount == 1u, "面 1 枚 16 B");

        // U8 の奇数個は 2 B に切り上げ
        const SfFieldDesc threeBytes = SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U8, SF_PHASE_NONE, SF_SCALE_SAME,
                                                       PLANE_TRUTH, 3);
        Expect(SfPlaneFieldBytes(threeBytes) == 4u, "U8 × 3 は 4 B");
    }

    // --- 2. 登録の決まり ---
    void TestDescRules() {
        const auto make = [](uint32_t place, uint32_t type, uint32_t scale, uint32_t flags, uint32_t components) {
            return SfMakeFieldDesc(place, type, SF_PHASE_NONE, scale, flags, components);
        };

        // 疎な欄の置き場でも U8 / U16 は使える(U16 は保存量にできる)
        Expect(SfDescValid(make(SF_PLACE_CELL, SF_TYPE_U16, SF_SCALE_VOLUME, SF_FLAG_CONSERVED | SF_FLAG_HASHED, 1)),
               "疎な U16 の保存量");
        Expect(SfDescValid(make(SF_PLACE_CELL, SF_TYPE_U8, SF_SCALE_SAME, SF_FLAG_HASHED, 1)), "疎な U8");
        Expect(SfDescValid(make(SF_PLACE_CELL, SF_TYPE_I64, SF_SCALE_VOLUME, SF_FLAG_CONSERVED | SF_FLAG_HASHED, 1)),
               "今の I64 の保存量はそのまま");

        // 保存量は U16 か整数
        Expect(!SfDescValid(make(SF_PLACE_CELL, SF_TYPE_U8, SF_SCALE_VOLUME, SF_FLAG_CONSERVED | PLANE_TRUTH, 1)),
               "U8 は保存量にしない");
        Expect(!SfDescValid(make(SF_PLACE_CELL, SF_TYPE_F16, SF_SCALE_VOLUME, SF_FLAG_CONSERVED | PLANE_TRUTH, 1)),
               "F16 は保存量にしない");

        // F16 は頁の面だけ・ハッシュに入る
        Expect(!SfDescValid(make(SF_PLACE_FACE, SF_TYPE_F16, SF_SCALE_SAME, SF_FLAG_HASHED, 3)),
               "F16 は疎な置き場に置かない");
        Expect(!SfDescValid(make(SF_PLACE_FACE, SF_TYPE_F16, SF_SCALE_SAME, SF_FLAG_PAGE_PLANE, 3)),
               "頁の面の欄はハッシュに入る");

        // 頁の面は真実のセル・面の小さい型
        Expect(!SfDescValid(make(SF_PLACE_CELL, SF_TYPE_I64, SF_SCALE_SAME, PLANE_TRUTH, 1)),
               "頁の面に I64 は置かない");
        Expect(!SfDescValid(make(SF_PLACE_CELL, SF_TYPE_U32, SF_SCALE_SAME, PLANE_TRUTH, 1)),
               "頁の面に U32 は置かない");
        Expect(!SfDescValid(make(SF_PLACE_BLOCK, SF_TYPE_U16, SF_SCALE_SAME, PLANE_TRUTH, 1)),
               "ブロックの欄は頁の面でない");
        Expect(!SfDescValid(make(SF_PLACE_CELL, SF_TYPE_U16, SF_SCALE_SAME, SF_FLAG_PAGE_PLANE | SF_FLAG_TICK_ONLY, 1)),
               "この刻みだけの欄は疎な器");
        Expect(!SfDescValid(make(SF_PLACE_CELL, SF_TYPE_U16, SF_SCALE_SAME, SF_FLAG_PAGE_PLANE | SF_FLAG_DERIVED, 1)),
               "導かれる値は頁の面でない");
        Expect(!SfDescValid(make(SF_PLACE_CELL, SF_TYPE_U16, SF_SCALE_SAME, PLANE_TRUTH, 12)),
               "1 セル 24 B の欄は面に収まらない");
        Expect(SfDescValid(make(SF_PLACE_CELL, SF_TYPE_U16, SF_SCALE_SAME, PLANE_TRUTH, 8)),
               "1 セル 16 B の欄は収まる");
    }

    // --- 3. 値の範囲 ---
    void TestValueFits() {
        const SfFieldDesc u8 = SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U8, SF_PHASE_NONE, SF_SCALE_SAME, PLANE_TRUTH, 8);
        const SfFieldDesc u16 = SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, PLANE_TRUTH,
                                                1);
        const SfFieldDesc f16 = SfMakeFieldDesc(SF_PLACE_FACE, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, PLANE_TRUTH,
                                                3);

        Expect(SfValueFits(u8, 255) && !SfValueFits(u8, 256) && !SfValueFits(u8, -1), "U8 の範囲");
        Expect(SfValueFits(u16, 65535) && !SfValueFits(u16, 65536) && !SfValueFits(u16, -1), "U16 の範囲");
        Expect(SfValueFits(f16, 0x3C00) && SfValueFits(f16, 0xFFFF) && !SfValueFits(f16, 0x10000),
               "F16 はビットの範囲");
    }

    // --- 4. 手で書いた番地と登録の突き合わせ ---
    std::optional<std::string> ReadSource(std::string_view relative) {
        std::ifstream file(std::string(BICAMERAL_SOURCE_DIR) + "/" + std::string(relative), std::ios::binary);
        if (!file)
            return std::nullopt;

        std::ostringstream text;
        text << file.rdbuf();
        return text.str();
    }

    // 「static const uint NAME = 123u;」(= の後の改行・空白・u を許す)の数を読む
    std::optional<uint32_t> ReadConstant(const std::string& text, std::string_view name) {
        const std::string key = "static const uint " + std::string(name);
        const size_t at = text.find(key);
        if (at == std::string::npos)
            return std::nullopt;

        size_t cursor = at + key.size();
        while (cursor < text.size() && std::isspace(static_cast<unsigned char>(text[cursor])) != 0)
            ++cursor;
        if (cursor >= text.size() || text[cursor] != '=')
            return std::nullopt;

        ++cursor;
        while (cursor < text.size() && std::isspace(static_cast<unsigned char>(text[cursor])) != 0)
            ++cursor;

        uint32_t value = 0;
        bool any = false;
        for (; cursor < text.size() && std::isdigit(static_cast<unsigned char>(text[cursor])) != 0; ++cursor) {
            value = value * 10u + static_cast<uint32_t>(text[cursor] - '0');
            any = true;
        }

        return any ? std::optional<uint32_t>(value) : std::nullopt;
    }

    struct HandConstant {
        std::string_view name;
        uint32_t expected;
    };

    void ExpectConstants(std::string_view file, std::initializer_list<HandConstant> constants) {
        const std::optional<std::string> text = ReadSource(file);
        Expect(text.has_value(), std::string("読める: ") + std::string(file));
        if (!text)
            return;

        for (const HandConstant& constant : constants) {
            const std::optional<uint32_t> value = ReadConstant(*text, constant.name);
            Expect(value.has_value() && *value == constant.expected, std::string(file) + " の " +
                                                                         std::string(constant.name) + " = 登録の番地 " +
                                                                         std::to_string(constant.expected));
        }
    }

    void TestHandWrittenAddresses() {
        ExpectConstants("shaders/sim/liquid_pressure.hlsli", {{"LQ_PAGE_BYTES", CELL_PAGE_BYTES},
                                                              {"LQ_PLANE_A", CELL_PLANE_A},
                                                              {"LQ_PLANE_B", CELL_PLANE_B},
                                                              {"LQ_PLANE_C", CELL_PLANE_C},
                                                              {"LQ_PLANE_D", CELL_PLANE_D},
                                                              {"LQ_PLANE_E", CELL_PLANE_E},
                                                              {"LQ_WARM_OFFSET", CELL_C_LIQUID_WARM}});
        ExpectConstants("shaders/bench/cell_page.hlsl", {{"CP_PLANE_A", CELL_PLANE_A},
                                                         {"CP_PLANE_B", CELL_PLANE_B},
                                                         {"CP_PLANE_C", CELL_PLANE_C},
                                                         {"CP_PLANE_D", CELL_PLANE_D},
                                                         {"CP_PLANE_E", CELL_PLANE_E}});
        // 試作 C-2b は Δp' を面 C の 2 B 目に置いていた(T-1519 の食い違いの元。面の始まりだけ突き合わせる)
        ExpectConstants("shaders/bench/soft_pressure.hlsl", {{"SP_PAGE_BYTES", CELL_PAGE_BYTES},
                                                             {"SP_PLANE_A", CELL_PLANE_A},
                                                             {"SP_PLANE_B", CELL_PLANE_B},
                                                             {"SP_PLANE_C", CELL_PLANE_C},
                                                             {"SP_PLANE_D", CELL_PLANE_D},
                                                             {"SP_PLANE_E", CELL_PLANE_E}});

        // 読み方そのものの見張り(無い名前は読めない)
        Expect(!ReadConstant("static const uint X = 1u;", "Y").has_value(), "無い名前は読めない");
        Expect(ReadConstant("static const uint X =\n    12288; // c", "X") == std::optional<uint32_t>(12288u),
               "改行をまたいで読める");
    }

}  // namespace

int main() {
    TestCellLayout();
    TestDescRules();
    TestValueFits();
    TestHandWrittenAddresses();

    if (failureCount == 0)
        Log(Channel::Sim, Level::Info, "cell_plane_layout_test: 全部通った");

    SingletonFinalizer::Finalize();

    return failureCount == 0 ? 0 : 1;
}
