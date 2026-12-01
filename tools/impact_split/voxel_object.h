// voxel_object.h — O-3 の試作(T-1413): 物の形のボクセルと、作る時に分けた粗い塊(design-objects §1.2)。
// 形のボクセルは塊の番号だけを持つ(設計の 4 B = 材料 u8・塊 u16・印 u8 のうち、試作は塊の番号だけ。材料は物で 1 つ)。
// 作る時: 形を置く(MakeRock・MakeBox)→ 揺らした格子の種で粗く分ける(SplitCoarse)。
// 分け直し(impact_split.cpp)も同じ「一番近い種」と「つながりで分ける」を使う。
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "impact_math.h"

namespace bicameral::impact {

    inline constexpr uint32_t NO_CHUNK = 0xFFFFFFFFu;

    // 6 つの隣の向き(+x −x +y −y +z −z)
    inline constexpr std::array<std::array<int, 3>, 6> NEIGHBOR_STEPS = {
        {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}}};

    struct Material {
        double
            fractureEnergyJPerM2 = 100.0;  // 割れ面のエネルギー G(石の見積もり。花崗岩の K²/E ≈ 45・コンクリート ≈ 100)
        double minFragmentM = 0.05;        // 欠片の大きさの下限 r0(ボクセル 2 個分以上)
        double coarseChunkM = 0.3;         // 作る時の粗い塊の大きさ(design-objects §1.2 の 0.25〜0.5 m)
    };

    struct Chunk {
        // --- 作った時 ---
        Vec3 seed;                   // 振り分けの種(この塊を作った点。分け直しでは「自分の種」と新しい種の近さを比べる)
        uint32_t origin = NO_CHUNK;  // 分け直しで、この塊を切り出した元の塊(切れたつなぎ目を引き継ぐため)

        // --- ボクセルの和から(UpdateChunkInfo) ---
        uint32_t voxelCount = 0;
        uint32_t exposedFaces = 0;  // 空気に触れる面の数
        Vec3 boundsMin;
        Vec3 boundsMax;
        Vec3 centroid;
        std::array<double, 6> inertia{};  // 重心の回りの慣性(ボクセル 1 個 = 質量 1。xx yy zz xy xz yz)
        std::array<Vec3, 3> axes{};       // 当たりの箱(OBB)の主軸
        Vec3 halfExtents;                 // 主軸に沿った半分の大きさ(m)
    };

    struct VoxelObject {
        std::string name;
        int sizeX = 0;
        int sizeY = 0;
        int sizeZ = 0;
        double voxelM = 0.025;
        std::vector<uint32_t> chunkOf;  // ボクセルごとの塊の番号(NO_CHUNK = 空)
        std::vector<Chunk> chunks;

        size_t Index(int x, int y, int z) const {
            const size_t row = static_cast<size_t>(z) * static_cast<size_t>(sizeY) + static_cast<size_t>(y);
            return row * static_cast<size_t>(sizeX) + static_cast<size_t>(x);
        }

        bool InRange(int x, int y, int z) const {
            return x >= 0 && y >= 0 && z >= 0 && x < sizeX && y < sizeY && z < sizeZ;
        }

        uint32_t ChunkAt(int x, int y, int z) const { return InRange(x, y, z) ? chunkOf[Index(x, y, z)] : NO_CHUNK; }
        Vec3 Center(int x, int y, int z) const { return {(x + 0.5) * voxelM, (y + 0.5) * voxelM, (z + 0.5) * voxelM}; }
        Vec3 Extent() const { return {sizeX * voxelM, sizeY * voxelM, sizeZ * voxelM}; }
        void Decode(size_t index, int& x, int& y, int& z) const;
        size_t SolidCount() const;
        size_t AliveChunks() const;
    };

    // 作り直しの間に使い回す作業の欄(物の大きさ)
    struct Workspace {
        std::vector<uint32_t> visitStamp;
        uint32_t stamp = 0;
        std::vector<uint32_t> queue;
    };

    // 平たい岩(低い周波数の揺らぎで歪めた楕円体)
    VoxelObject MakeRock(double radiusM, double voxelM, uint64_t seed);
    // 直方体(板・梁・柱)
    VoxelObject MakeBox(const std::string& name, Vec3 sizeM, double voxelM);

    // 作る時の粗い塊: 揺らした格子の種に振り分け、つながっていない所を分ける
    void SplitCoarse(VoxelObject& object, const Material& material, uint64_t objectSeed, Workspace& workspace);

    // voxels(そこに出る塊のボクセルを全部含む)の中で、同じ塊の番号でもつながっていない所を新しい塊に分ける。
    // 新しい塊の元(origin)は、firstNewChunk より前の塊ならその塊、この回に作った塊ならその元。新しく作った塊の番号を返す。
    std::vector<uint32_t> SplitDisconnected(VoxelObject& object, const std::vector<uint32_t>& voxels,
                                            uint32_t firstNewChunk, Workspace& workspace);

    // chunkIds の塊の値(数・重心・慣性・箱・空気に触れる面)をボクセルの和から出し直す。voxels はその塊のボクセルを全部含む。
    void UpdateChunkInfo(VoxelObject& object, const std::vector<uint32_t>& voxels,
                         const std::vector<uint32_t>& chunkIds);

}  // namespace bicameral::impact
