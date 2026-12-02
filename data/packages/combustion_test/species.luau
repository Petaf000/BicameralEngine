-- species.luau — サンプルの世界の物質(1 mol あたり)。
-- 現実の物質は標準パッケージ real_matter の値を写し、熱伝導率だけに倍率を掛けて書き直す(units.luau。2026-10-24 から倍率 1 = 現実の値。T-1066)。
-- ほかの欄(組成・生成エンタルピー・比熱と、real_matter に足された欄)は現実の値のまま写す(値は real_matter の 1 か所。出典もそこ)。
-- 依存の標準パッケージの鍵をゲーム本体が書き直すのは、作り手が自分の世界の値を決める形で、「改造された世界」の印は付かない
-- (ADR-0183 の追記・T-0498)。require("@real_matter") は real_matter の表の写し(書き換えても real_matter の表は変わらない)。
local units = require("units")
local realMatter: any = require("@real_matter") -- 依存の表の写し(物質の表は下で型を付けて受ける)
local realSpecies: { [string]: Species } = realMatter.species

-- 倍率は固体と気体で違う(units.luau)。固体はこの一覧、ほかは気体として扱う(固体を real_matter に足したら、ここにも足す)
local SOLIDS: { [string]: boolean } = {
    cellulose = true,
    carbon = true,
    water = true, -- 液体の水と氷も凝縮相の倍率(T-0611)
    ice = true,
}

-- 足す物質: 触るための仮の魔素(気体。T-0225・D-449・D-451)。エディタで値を動かして試すための試験用の物質で、ゲームの中身ではない(D-006)。
-- 値は動きが見えるだけの仮の値: 生成エンタルピー 0(元素の単体)・比熱は単原子の理想気体の定圧の 5/2 R(セルは定積の 3/2 R で読む。T-0597)・熱伝導率は気体並み。
-- 本当の魔素(性質・反応・湧き出し)は非公開側で決める
local species: { [string]: Species } = {
    mana_test = {
        composition = { mana_test = 1 },
        formation_enthalpy_j_per_mol = 0,
        heat_capacity_mj_per_mol_k = 20786,
        thermal_conductivity_mw_per_m_k = units.gas_conductivity(20),
        -- 押す物質の印と見え方(T-1451)。試験の値: 押す物質はそれ自体が見える(D-701 の芯の案)ので、透明な気体に光りを付けた
        pushed = true,
        look = { tint = "#8060ff", glow_cd_per_m2 = 20 },
    },
}

-- 現実の物質の見え方(T-1451。表の網羅の検査 ② を本物の表で流すための**試験の値**で、ゲームの中身ではない。D-006)。
-- 明るさと透けは光の値(real_matter)のまま。ここで書くのは色合い・光り・透明な気体が何で見えるかだけ
local LOOKS: { [string]: SpeciesLook } = {
    cellulose = { tint = "#b08850" },
    carbon = { tint = "#404040" },
    ice = { tint = "#e0f0ff" },
    water = { tint = "#a0d0ff" },
    oxygen = { seen_by = "flame" }, -- 燃える所の炎の大きさで見える
    nitrogen = { seen_by = "heat_haze" },
    argon = { seen_by = "heat_haze" },
    carbon_dioxide = { seen_by = "heat_haze" }, -- 熱い排気の陽炎
    carbon_monoxide = { seen_by = "heat_haze" },
    water_vapor = { seen_by = "reaction" }, -- 冷えて出来る水で見える(湯気)
}

-- 書き直す物質: 現実の物質を全部写し、熱伝導率に倍率を掛けて見え方(上の試験の値)を足す
for name, real in realSpecies do
    local scaled = table.clone(real)
    local conductivity = real.thermal_conductivity_mw_per_m_k
    scaled.thermal_conductivity_mw_per_m_k = if SOLIDS[name]
        then units.solid_conductivity(conductivity)
        else units.gas_conductivity(conductivity)
    scaled.look = LOOKS[name]
    species[name] = scaled
end

return species
