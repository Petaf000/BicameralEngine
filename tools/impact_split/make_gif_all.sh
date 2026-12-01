#!/bin/bash
# runner/o3_anim/<場面>/ の PNG の連番を GIF にする(Linux 側で。Pillow と Noto Sans CJK を使う)
# 使い方: bash make_all.sh <o3_anim のフォルダ> <make_gif.py>
set -e
dir=$1; py=$2
font=$(fc-list :lang=ja file | grep -m1 -i "NotoSansCJK-Regular\|NotoSansCJK-Medium\|NotoSansCJK" | cut -d: -f1)
note="簡単な動き: 重力・床・少し回転(本番は O-5)"
mkdir -p "$dir/gif"
declare -A title=(
  [rock_point_240J]="岩 約1.2m / 点で打つ / 240 J"
  [rock_line_240J]="岩 約1.2m / 刃(線)で打つ / 240 J"
  [plate_point_40J]="板 2×1×0.1m / 点で打つ / 40 J"
  [plate_line_40J]="板 2×1×0.1m / 刃(線)で打つ / 40 J"
  [plate_point_twice_40J]="板 / 点で 2 回(真ん中→0.25m横)/ 40 J ×2"
  [beam_point_24J]="梁 3×0.2×0.3m / 点で打つ / 24 J"
  [beam_line_24J]="梁 3×0.2×0.3m / 刃(線)で打つ / 24 J"
  [column_point_64J]="柱 0.4×0.4×2.4m / 点で打つ / 64 J"
  [column_line_64J]="柱 0.4×0.4×2.4m / 刃(線)で打つ / 64 J"
)
for scene in "${!title[@]}"; do
  python3 "$py" "$dir/$scene" "$dir/gif/$scene.gif" "${title[$scene]}" "$note" 25 "$font"
done
