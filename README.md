# UnoQ-video-pipeline

UVC カメラ画像と計測データを UTC タイムスタンプで同期させ、Arduino UNO Q 上で
4 画面分割の動画（1280×960）に合成するパイプラインです。

```
+-------------+-------------+
| cam0        | cam1        |
| 640x480     | 640x480     |
+-------------+-------------+
| 計測値      | グラフ      |
+-------------+-------------+
```

- 撮影側（Linux / NI Linux RT / Windows）：YUY2 640×480 を 1 フレーム 1 ファイルで保存。
  ファイル名とインデックスに UTC タイムスタンプを記録し、`-s FPS` で UTC 基準の枠に間引き。
- 計測側：ダミー DAQ（8 ch、UTC タイムスタンプ付き CSV）。
- UNO Q 側：Python + Pillow + ffmpeg（libx264）で、UTC を目印に画像と計測値を合わせて動画化。
  15 fps 撮影の 1 枚を 2 フレームに使い 30 fps 動画にします。中間ファイルは残します。

## 構成

| パス | 内容 |
|---|---|
| `capture/uvc_capture.c` | Linux V4L2 キャプチャ（cRIO / UNO Q 用） |
| `capture/uvc_capture_win.c` | Windows Media Foundation キャプチャ（試験用） |
| `capture/dummy_daq.c` | ダミー計測データ生成（8 ch, 既定 100 Hz） |
| `capture/capture_common.h` | UTC タイムスタンプ・枠計算の共通処理 |
| `unoq/make_video.py` | 動画生成（`timeline` → `panels` → `compose`） |
| `win/run_session.ps1` | Windows での一連の試験（撮影 → 転送 → 動画化 → 取得） |

## ビルド

```sh
cd capture
make                 # Linux ネイティブ
make static          # 静的リンク（切り替え時は make clean）
make CC=x86_64-nilrt-linux-gcc SYSROOT=/path/to/sysroot   # NI Linux RT クロス
make win             # Windows 版（mingw-w64）
```

## 使い方

```sh
# 撮影（15 fps 枠に間引き、2 台分として保存、30 秒）
./uvc_capture -d /dev/video0 -o session1 -s 15 -c 2 -t 30
./dummy_daq -o session1/data -t 34

# UNO Q で動画化（session1/out/video.mp4）
python3 make_video.py session1
```

UNO Q 側には `python3`、`Pillow`、`ffmpeg`、Noto Sans CJK フォントが必要です。
各オプションは `-h` で確認できます。

## 出力形式

- 画像：`camN/YYYYMMDDTHHMMSS.ffffffZ_NNNNNNNN.yuy2`
- インデックス：`index.csv`（`frame,sequence,cam_ts_ns,utc_ns,arrival_utc_ns,slot,file`）
- 計測：`data/measurements.csv`（`utc_ns,ch1..ch8`）、`data/channels.csv`

## ライセンス

[MIT License](LICENSE)

---
このリポジトリは別の開発用リポジトリから GitHub Actions で自動同期しています。
