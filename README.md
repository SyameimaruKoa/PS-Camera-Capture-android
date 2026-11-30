# PS Camera Capture (Android)

PlayStation Camera (CUH-ZEY1/ZEY2) を root 専用 Android で起動し、3D プレビューと MP4 録画を行う。

## 要件

- Magisk 導入済みの Android 端末
- USB 3.0 (SuperSpeed) ホスト
- CFI-ZAA1 などの AUX→USB3 アダプタ
- Android 9 (API 29) 以上

## 構成

- 通常プロセス: XML UI、ファーム取得、libsu `RootService` への bind
- root プロセス: libsu `RootService` + JNI
  - `ps4_firmware.cpp`: ファーム書込み (libusb control transfer、SHA-1 検証)
  - `iso_capture.cpp`: libusb 等時転送で UVC フレームを再構成
  - `ps4_frame_parser.cpp` / `audio_pair.cpp`: 左右分離と 4ch 音声の 48kHz ステレオ化
  - `media_encoder.cpp`: HW HEVC (不可時は HW AVC) + AAC×2
  - `fmp4_writer.cpp`: fragmented MP4 (映像 1 + 音声 2 トラック)

映像・音声は同一の等時転送ストリームから取得する。V4L2 は本番パスでは使用しない（`poc_v4l2` のみ）。

## 操作

- 「カメラに接続」でファーム確認・書込み、カメラ起動、プレビュー開始
- プレビューをタップすると SBS / 左目 / 右目 / 2D重ね合わせ / アナグラフを切替、ダブルタップで直前の表示に戻る
- モードは 1280×800@60 / 640×400@120 / 320×192@240
- 「カメラ画像設定」で WB（オート／手動＋色温度）、フリッカー防止、映像ゲイン、マイクゲイン（自動／手動）を設定
- 「MP4を録画」→「停止」で `DCIM/PSCamera/PS3D_yyyyMMdd_HHmmss.mp4` を保存

## ビルド・検証

```sh
./gradlew :app:assembleDebug :app:lintDebug
```

APK: `app/build/outputs/apk/debug/app-debug.apk`

## ライセンス

GPL-3.0-or-later。`LICENSE` と `THIRD_PARTY_NOTICES.md` を参照。
ファームウェアは APK に同梱せず、実行時に取得して SHA-1 検証する。
