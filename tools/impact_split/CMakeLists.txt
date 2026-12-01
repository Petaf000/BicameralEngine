# impact_split: 物の列 O-3「当たった所からの分け直し」の試作(T-1413。研究・CPU)。
# 物のボクセルを衝撃の記録 1 つで分け直し、断面と斜めの図(PNG)と CPU の費用を書き出す。
# ツールなので浮動小数点を使ってよい(CLAUDE.md 原則 2)。engine には依らない(捨てる試作。main の共通部分に足さない)。
add_executable(impact_split
  impact_main.cpp
  voxel_object.cpp
  impact_split.cpp
  image_out.cpp
)

# impact_anim: 同じ分け直しで、欠片が離れていく動きを PNG の連番に書く(GIF にするのは外で。動きは簡単化。本番は O-5)
add_executable(impact_anim
  anim.cpp
  voxel_object.cpp
  impact_split.cpp
  image_out.cpp
)
