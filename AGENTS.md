- 必要な情報のみ簡潔かつ明確に記述する。不要な注意書き、当たり前の事実、既知情報の繰返し、冗長表現、過度な断り書きは禁止。情報追加は必要性と実用価値が明確な場合に限る。
- 答えに情報が足りんときは推測で埋めず、追加情報の提示を求める。
- 調査は想像や一般論でなく、実際の資料で行う。Web 情報収集は積極的にし、公式一次資料を優先する。
- 過去の試行錯誤・意味不明な挙動は無視し、最終的に何をしたいかを正確に把握する。現在進行中の作業にとらわれず、矛盾点を全体から洗い出す。
- git リポジトリでは必ずブランチを切り、命名は `端末名_日付`。
- ユーザーが明確に指定する場合を除き、コードの「省略」「削除」「不必要な改変」を禁ずる。
- コマンド実行時は日本語が文字化けしていないか確認する。
- インデントは必ずスペース4つ。
- Docker は `docker run` ではなく `docker compose` を使う。
- Python で pip 等の追加パッケージを使う場合は必ず仮想環境を使う。
- スクリプト作成時: シェルは `show_help()` で `-h` / `--help` と引数なしにヘルプを表示し UTF-8 で保存。PowerShell は `Get-Help` のコメントベース＋`#region` で実装し UTF-8 BOM で保存。バッチは先頭で shift-JIS を使い、引数なしヘルプはユーザー入力があるまで消えんようにする。Docker 内に組み込む等、人間が直接実行せんものはヘルプ実装不要。引数なしで実行できん場合も同じヘルプを表示する。
- 検証デバイスはSC-52Bを使用。
  - 接続方法: sc-52b.bass-uaru.ts.net
  - 接続プロトコル: SSH.ADB
  - 画面ロック解除関係: lockctlを使用。PINは0000
  - 画面操作: 基本はADB-MCPを使用し、ADB-MCPの範囲外、ADB-MCPで操作不能な場合のみ、SSを撮り状況把握、操作を許可

# PS Camera Capture 仕様

## 目標
PlayStation Camera（CUH-ZEY1/ZEY2）を root で起動し、libusb 等時（Isochronous）転送のみで左右映像＋4ch 音声を取得して 3D プレビューを表示し、映像＋AAC ステレオ×2 の fragmented MP4 を `DCIM/PSCamera` に保存する。

## 構成
- `~/Documents/PS-Camera-App` を基盤にし、既存の `ps4_frame_parser` / `audio_pair` / `media_encoder` / `fmp4_writer` / `yuv_convert` を再利用する。
- 本番の入力は libusb 等時転送のみ。`V4L2Backend` は `poc_v4l2` に残す。
- 通常プロセスは UI・ファーム取得・libsu `RootService` クライアント。カメラ処理は root プロセス＋JNI。
- 映像エンコーダは HEVC / AVC ともにハードウェアエンコードのみ（`MediaCodecInfo.isHardwareAccelerated()`）。ソフトウェアエンコーダは選択しない。起動時のプローブも HW のみ。
- HEVC を優先し、HEVC が存在しない場合、または HEVC が入力フレームレートに追従できない場合のみ HW AVC を使う。

## バージョン
- `compileSdk = 37` / `buildToolsVersion = "36.0.0"` / NDK 30 / AGP 9.5.1 を維持。
- `minSdk = 29` / `targetSdk = 29`。`isHardwareAccelerated()` は API 29 で追加されたため。これより上げない。
- バージョン値を 1 つに統一する（`versionName` / `versionCode` / `nativeVersion()` / `nativeVersionCode()`）。

## USB / UVC
- `05A9:0580` にファーム 68032 バイトを書き、`05A9:058B` / `058A` を待つ。SHA-1 `8b8a6621d358f6782c2e3b31aac2cdfb25102c00` を検証。取得元は既存 URL のまま。
- interface 0 と interface 1（alt 1）を claim。`uvcvideo` の占有を detach し、各戻り値を確認する。
- EP `0x81`。パケット長は `libusb_get_max_alt_packet_size(dev, 1, 1, 0x81)` の値を使う。転送は 8 transfer × 8〜16 packet、USB メモリ上限以下。submit 戻り値と各 `iso_packet_desc[i].status` を確認する。
- 12 バイト UVC ヘッダの PTS/FID/EOF でフレームを再構成し `ps4_frame_parser` へ渡す。
- 行は `[32B header][64B audio][eye A][eye B][interleave]`。音声 4ch×8 sample×16bit を 48kHz へ。main = ch0+ch3、sub = ch1+ch2。SBS = eye B → eye A。
- モードは `1280×800@60` / `640×400@120` / `320×192@240`。

## カメラ制御
- 制御は UVC class request のみ。V4L2 の `setControl` は使わない。
- 先に Camera Terminal へ `CT_AE_MODE = 0x02`（auto）を SET して control pipe を有効化する。省略すると以降の制御がすべて `LIBUSB_ERROR_PIPE` になる。
- Camera Terminal と Processing Unit の entity ID は UVC ディスクリプタから取得する（実機は 1 と 3）。ハードコード禁止。
- 失敗時は EP0 の `libusb_clear_halt` と `VS_PROBE GET_CUR` で resync してからリトライする（最大 2 回）。
- 制御長は `WB_AUTO` / `POWER_LINE` が 1 バイト、`WB_TEMP` / `SATURATION` / `PU_GAIN` が 2 バイト。
- `PU_GAIN` と `CT_AE_MODE = auto` は ISP に打ち消されない。打ち消されるのは露出時間の明示書き込みとシャッター優先モードだけ。
- 接続時に現在値を GET し、`WB_AUTO = 1`（オート）を明示 SET する。手動 WB は UI で選ばれた場合のみ `WB_TEMP`（2800〜6500）を SET する。
- アンチフリッカーは UI で `オフ / 50Hz / 60Hz` を選び `POWER_LINE` に反映する。既定は 50Hz。
- `PU_GAIN` は暗所専用の固定トリムとして接続時に設定する。録画中は変更しない。
- AK5703 のレジスタ書き込みは interface 1 を alt setting 1 にする前に行う。alt 1 後は 72 本中 34〜36 本しか届かない。
- マイクゲインは既定で自動（ALC）にする。手動も残し、UI で切替える。
- 自動は `0x09`（WTM/RFST）、`0x0B`（REFA=0xE1、+30dB）、`0x0A` の `ALC4=1` で 4ch リンク ALC を有効化する。ALC パラメータは動作中に変更できないため、切替は再接続時に反映する。
- 手動は `0x0A` の `ALC4=0` に戻し、`0x02` / `0x12` の MGAINA / MGAINB（bits 6:4、0〜+36dB、8 段階）と IVOL を固定する。
- `ps4_frame_parser` の ±16 gray-world 色補正はカメラ側 WB の残差補正として残す。

## fMP4
- 保存するファイルは ISO BMFF（ISO/IEC 14496-12）に完全に沿った、特殊性のない普通のファイルでなければならない。
- 3 トラックのみ（1 = 映像、2 = main AAC、3 = sub AAC）。
- `stsd` は選択した映像コーデックに従い `hvc1`+`hvcC` / `avc1`+`avcC` とする。`avcC` は CSD_0 の SPS/PPS から生成し、固定 hvcC を AVC に使わない。
- ボックス順は `ftyp` → `moov` → (`moof` → `mdat`)×N → `mfra`。`moov` に `mvex/trex` ×3。
- `stbl` は `stsd` と空の `stts`/`stsc`/`stsz`/`stco`。
- `esds` は `ES(0x03)` → `DecoderConfig(0x04)` → `DecoderSpecificInfo(0x05, AudioSpecificConfig)` → `SLConfig(0x06, predefined=2)`。ASC は MediaCodec の `CSD_0`。length は実バイト数。
- `moof` は `mfhd` + `traf` ×3。`tfhd` flags `0x020000`、`tfdt` version 1、`trun` flags `0x000701`。`trun.data_offset` は moof 先頭から mdat ペイロード。サイズは構築値から算出する。
- 映像 PTS はフレーム番号＋実到着ギャップ。音声 duration は消費サンプル数 × `1024/48000`。AAC は全パケットをキューし各 PTS で mux。codec config はサンプルに書かない。
- `ftyp` compatible brands に `iso6` / `hvc1` / `avc1` / `mp41`。音声 `tkhd` は volume `0x010000`、width/height 0。
- `mfra` は映像の `tfra` 1 個＋`mfro`。`tfra` は `[ver+flags:4][track_ID:4][length_size word:4 = 0x0000003F][entry_count:4]`、v1 entry は `[time:u64][moof_offset:u64][traf#:u32][trun#:u32][sample#:u32]`。音声には `tfra` を作らない。
- B-frame が有効な場合のみ `ctts`。`fwrite` 戻り値を確認し、失敗時にオフセットを進めない。

## 削除（利用者明示）
- `CommandReceiver` ＋ Manifest receiver ＋ proguard keep。
- AGC / AE XU 固定 / `setControl` 一式（AIDL・JNI・Kotlin・status）。
- `NativeBridge` と 10 JNI、`PreviewActivity`、`UsbHelper`、`usb_device_filter.xml`、`nativeVersionCode`、PoC の APK リンク、root サービス内の `printf`。
- 最終目標と無関係な試行錯誤コード（未使用フィールド／関数、重複定数、no-op 変換）。

## UI / 状態
- UI は Material Design 3 準拠。ベーステーマは `Theme.Material3.*` とし、フォントファミリを直接指定しない。
- ダイナミックカラーは `DynamicColors.applyToActivityIfAvailable()` で適用する。OLED（純黒）選択時は適用しない。
- プラットフォームの `RadioButton` / `SeekBar` / `Switch` は使わず、`MaterialRadioButton` / `Slider` / `MaterialSwitch` を使う。`Slider` は `valueFrom` / `valueTo` / `stepSize` を明示する。
- 色はハードコード禁止。`?attr/color*` の M3 カラートークンを使う。
- シングルタップ 5 モード維持。ダブルタップは直前のモードへ戻す。
- `refreshStatus()` の 2 秒 early-return 廃止。
- `recordingActive` / `connected` を単一來源にする。
- `onConfigurationChanged()` はレイアウトパラメータのみ更新する。
- CAMERA 権限と `android.hardware.camera` を削除（`USB host` は維持）。
- 既存録画の走査は MediaStore クエリに変更する（targetSdk 29 の scoped storage）。
- `mkdir` は `0700`。`outputPath` / USB fd はロック。stop → 確定 → MediaScan の順。
- 画像設定ダイアログで WB オート／手動＋色温度、フリッカー防止、映像ゲイン、マイクゲイン（自動／手動＋ゲイン）を設定し、SharedPreferences に保存して接続時にも反映する。録画中は映像ゲインを変更しない。

## 検証
- ブランチ `SC-52B_20261130`。
- `./gradlew :app:assembleDebug :app:lintDebug`。
- 3 モードすべてで接続・プレビュー・録画・停止。
- `ffprobe` で 3 トラック（映像 + aac 48000Hz 2ch ×2）、再生時間、音声非ゼロ、シークを確認。
- 実機で WB 手動（U/V 平均の変化）、50/60Hz 切替、映像ゲイン（輝度の変化）、マイクゲイン（ALC 自動と手動の RMS の変化）の効きを確認する。
