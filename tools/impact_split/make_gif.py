# PNG の連番(impact_anim の出力)を GIF にまとめる。題(1 行)と時刻を入れる。
# 使い方: python3 make_gif.py <場面のフォルダ> <出力.gif> <題> <右の注記> [fps] [font]
import sys, glob, os
from PIL import Image, ImageDraw, ImageFont
src, out, title, note = sys.argv[1:5]
fps = int(sys.argv[5]) if len(sys.argv) > 5 else 25
fontpath = sys.argv[6] if len(sys.argv) > 6 else None
files = sorted(glob.glob(os.path.join(src, 'f_*.png')))
def font(size):
    if fontpath:
        return ImageFont.truetype(fontpath, size, index=0)
    return ImageFont.load_default()
big, small = font(15), font(12)
frames = []
for i, f in enumerate(files):
    im = Image.open(f).convert('RGB')
    d = ImageDraw.Draw(im)
    d.text((8, 5), title, fill=(30, 30, 30), font=big)
    w = d.textlength(note, font=small)
    d.text((im.width - w - 8, 7), note, fill=(90, 90, 90), font=small)
    t = f'{i / fps:.2f} s'
    w = d.textlength(t, font=small)
    d.text((im.width - w - 8, im.height - 18), t, fill=(70, 70, 70), font=small)
    frames.append(im)
# 共通の色の表(最初・途中・最後のフレームから)。色を揃えてちらつきを防ぐ
sample = Image.new('RGB', (frames[0].width, frames[0].height * 3))
for k, idx in enumerate([0, len(frames) // 3, len(frames) - 1]):
    sample.paste(frames[idx], (0, frames[0].height * k))
palette = sample.quantize(colors=255, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
q = [fr.quantize(palette=palette, dither=Image.Dither.NONE) for fr in frames]
durations = [round(1000 / fps)] * len(q)
durations[-1] = 1200  # 最後で少し止める
q[0].save(out, save_all=True, append_images=q[1:], duration=durations, loop=0, optimize=False, disposal=1)
print(out, os.path.getsize(out) // 1024, 'KB', len(q), 'frames')
