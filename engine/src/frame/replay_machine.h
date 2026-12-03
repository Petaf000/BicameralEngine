// replay_machine.h — 再生ファイルに書く「機械の指紋」を今の機械から取る(R-10・T-1516・ADR-0584。D-709)。
//
// 決定性は同じ機械・同じ入力まで(D-709)なので、再生のハッシュのずれが不具合か(同じ機械)、機械の違いか(違う機械)を
// 分けるために、記録と再生の両方で指紋を取って比べる(比べ方は save/replay_session の ReplayPlayer::SetCurrentMachine)。
//   GPU とドライバ: デバイスのアダプタ(LUID から DXGI のアダプタを引く)の ID・名前・UMD の版
//   エンジンのビルド: 実行ファイルの中身のハッシュ / シェーダーの版: exe の横の shaders/ の .cso の中身のハッシュ
// 起動の時に 1 回だけ(--record か --replay の時)。ファイルを全部読むので数十 ms かかりうる(未確認)。
#pragma once

#include "save/replay_file.h"

struct ID3D12Device;

namespace bicameral::frame {

    // 取れない部分は 0 / 空のまま。GPU の情報が取れなければ known = false(比べられない = 違う機械として扱われる)
    [[nodiscard]] save::ReplayMachine MeasureReplayMachine(ID3D12Device* device);

}  // namespace bicameral::frame
