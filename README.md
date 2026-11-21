# PS Camera Capture (Android)

PlayStation Camera (CUH-ZEY1/ZEY2) を Android で撮影する root 専用アプリ。

## 要件

- Magisk 導入済みの Android 端末
- USB 3.0 (SuperSpeed) ホスト
- CFI-ZAA1 などの AUX→USB3 アダプタ

libusb 等時転送ではこのカメラの映像を取得できなかったため、映像は
`uvcvideo` の V4L2 ノード (`/dev/video*`) から取得する。したがって root が必須。

## 構成

- 通常プロセス: Material 3 の XML UI、ファーム取得、libsu `RootService` への bind
- root プロセス: libsu `RootService` + JNI
  - `ps4_firmware.cpp`: ファーム書込み (libusb control transfer)
  - `v4l2_backend.cpp`: `/dev/video*` からフレーム取得
  - `ps4_frame_parser`, `audio_pair`: 左右結合と4ch音声処理
  - `media_encoder`: HEVC/H.264 + AAC×2 で MP4 を出力

## ビルド

```sh
./gradlew :app:assembleDebug
```

APK: `app/build/outputs/apk/debug/app-debug.apk`

## 検証済み (Linux ホスト)

- ファーム書込み → `05A9:058B` 再列挙
- V4L2 で 3 モードすべてのフレーム取得
  - 3448x808 @60 (eye 1280x800)
  - 1748x408 @120 (eye 640x400)
  - 898x200 @240 (eye 320x192)
- 左目 1280x800 の画像と 64バイト/行の音声フィールドを確認
- フレーム解析で左右2560x800を生成し、4ch音声を2ステレオ(48kHz)に変換
- SBS出力は右目→左目の順(実機で左右が逆だったため)。解析時にコピー順を入れ替えるだけなので負荷は実質ゼロ
- TextureViewのSurfaceをrootプロセスへ渡し、ANativeWindowにプレビュー描画
- 連続60フレームからSBS YUYV＋2ステレオWAVを生成し、FFmpegで
  H.264/AAC×2の3トラックMP4にmuxできることを確認(ffprobeで構成検証)

## 実機検証済み (SC-52B)

- libsu `RootService` の bind、rootプロセスから `/dev/video3` をオープン
- Qualcomm HW HEVCエンコーダをSurface入力でconfigure/start
- 2560x800@60 / HEVC + AACステレオx2 / 60フレームのMP4を出力
- ffprobeで `hevc 2560x800 60fps` + `aac 48000Hz 2ch` x2 を確認
- SBS出力は右目→左目の順で書き出されている
- V4L2コントロール11個(Brightness/Contrast/Saturation/Hue/Gain/Exposure/White Balance/Sharpness等)を列挙
- 撮影中に `setControl` でBrightnessを変更し、映像の平均輝度が172.9→132.5に変化することを確認
- プレビューをSurfaceViewの3.2:1(モード2は3.3333:1)固定にし、全モードで歪みなく表示
- 接続するだけで常時ライブプレビューが動き、ステータスにデバイス/解像度/ライブフレーム数を表示
- Record/Stopを非同期化。録画中は `REC mm:ss | N frames | ファイル名`、停止後は `Saved ファイル名 (N frames)` を表示
- 映像ptsをV4L2タイムスタンプからフレーム数基準に変更し、A/V長を4.18秒/4.20秒に一致
- 全モード(1280x800@60 / 1280x400@120 / 640x192@240)で自動再接続とプレビューを確認
- フレームドロップを実到着時刻から計測し、接続時/録画中/保存結果に表示
- 端末負荷(CPU全体/アプリ/メモリ/GPU使用率・クロック/温度)を200msごとに計測表示
- GPUはAdreno660v2の`gpu_busy_percentage`/`clock_mhz`を読み取り、録画中に2%→4%へ上昇することを確認
- 設定UIのスライダーにV4L2コントロールの最小値をオフセットとして設定
- 3D SBSの露出: 左右でAEが個別に動くと輝度差が生まれて立体視が破綻するため、接続時にAEをマニュアル固定し両目へ同じ露出時間を適用する
- AGCはNuvo方式（デッドバンド65-85、片側クリッピング即応答、sqrt補正、settle 4フレーム）を採用。暗い側に重み付けし、逆光で暗い側が潰れるのを防ぐ
- 右カメラが隠された場合は分散でノイズを検出し、左目の輝度を基準に露出を制御（「同期: 左基準」）
- 保存先は`DCIM/PSCamera/PS3D_yyyyMMdd_HHmmss.mp4`。親ディレクトリはrootプロセスが生成
- フルスクリーンプレビュー: 「フルスクリーン」で切替、タップでSBS／左目／右目、ダブルタップで戻る。SBS 3.2:1、個別 1.6:1の比率を保持
- 横画面レイアウト(`layout-land`)を追加。プレビューと操作パネルを左右に配置し、横画面でもSBSの比率を保持
- `Surface.setFrameRate(120, FIXED_SOURCE)`で120Hz対応機は120Hz表示
- Material 3準拠: Dynamic Colorsテーマ、MaterialAlertDialogBuilder、MaterialSlider、MaterialButton、MaterialAutoCompleteTextView
- テーマはライト/ダーク/OLED（純黒）/オート（システムに従う）から選択し、SharedPreferencesに保存
- フレームドロップは`nextFrame()`待ちを除いた実処理時間で分類し、通信／エンコード／プレビューの由来を区別
- ドロップした実時間を`accumulatedGapUs`としてptsに加算し、フレーム複製なしの可変フレームレートでmuxする。映像・音声の両方に適用
- GLESのテクスチャUVを反転し、保存動画の上下反転（180°回転）を解消
- プレビュー軽量化: UVCフレーム末尾のインターリーブ領域からpsxdevの`getFrame`方式で640x400の左右を展開し、RGBA変換量を削減
- プレビューは録画処理の後回し。録画が重いときは描画をスキップして録画を優先
- フルスクリーンでタップするごとにSBS／左目／右目／2D重ね合わせ／アナグラフを切替。通常プレビューは軽量、フルスクリーンはフル解像度
- ドロップは「通信」（V4L2バッファ未着）と「処理」（実処理時間>8.3ms）の2分類のみ表示

## 既知の問題

- 端末のV4L2経由では音声領域が常に0で、左カメラ側からマイクを叩いても無音。LinuxのV4L2では同領域が非零(max=255)なので、端末のuvcvideoドライバ側の制約。libusb生パケットからの取得が必要

## ライセンス

GPL-3.0-or-later。`LICENSE` と `THIRD_PARTY_NOTICES.md` を参照。
ファームウェアは APK に同梱せず、実行時に取得して SHA-1 検証する。
