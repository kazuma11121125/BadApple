# BadApple

ターミナル上で動画をカラー表示する C++ プロジェクトです。  
描画は UTF-8 のハーフブロック（`▀`）を使い、1 文字セルで上下 2 ピクセルを表現します。

- 動画フレーム処理: `OpenCV`
- 音声再生: `SFML (audio)`
- 文字列組み立て/出力最適化: `fmt`、セル差分描画、端末速度に応じた自動画質調整

## 動作環境

- Linux（Ubuntu 想定）
- CMake 3.18+
- Ninja
- g++

## 依存パッケージ

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build libopencv-dev ffmpeg libsfml-dev libfmt-dev
```

## クイックスタート

1. プロジェクト直下に再生したい動画ファイル（例: `sen.mp4`）を置く
2. 実行時に動画パスを指定する（省略時は [main.cpp](main.cpp) の `FILENAME`）
3. ビルドする
4. 実行する

### ビルド

Release（デフォルト）:

```bash
sh cmake.sh
```

Debug:

```bash
sh cmake.sh Debug
```

### 実行

```bash
sh run.sh
sh run.sh 別動画.mp4
sh run.sh "空白入りの動画.mp4"
# 実行ファイルを直接使う場合:
./build/Bad-Apple "別の動画.mp4"
```

`Bad-Apple [動画パス]` の第1引数で動画を切り替えられます。引数省略時は `FILENAME` を使います。
音声キャッシュは動画の絶対パス・サイズ・mtime（ナノ秒精度）が一致し、`output.wav` が通常ファイルの場合だけ再利用します。
音声なし・抽出失敗・音声オープン失敗時は警告を出し、無音で映像だけ再生します。動画を開けない、または先頭フレームを読めない場合は画面を操作せず非0終了します。

途中で止めるときは `Ctrl+C` を押します。カーソルなどの端末設定を元に戻して終了します（端末が詰まって終わらないときは、もう一度押すと強制終了します）。

### ログ監視（任意）

```bash
sh log.sh
```

## 設定項目

主な調整パラメータは [main.cpp](main.cpp) です。

- `volume`: 音量
- `speed`: 再生速度倍率
- `sleep_value`: プリバッファ制御（正の値で有効、目標は最大63枚）
- `FILENAME`: 引数を省略したときの動画ファイル名
- `FONT_CORRECTION`: 端末フォント縦横比補正
- `MAX_RENDER_WIDTH`: 描画幅の上限
- `COLOR_TOLERANCE`: 余裕があるときのチャンネル差許容値（既定0＝元の色そのまま）
- `MAX_COLOR_TOLERANCE`: 端末が追いつかない重いフレームで許容値を上げる上限（既定20。なめらかな面ではこの0.3倍まで抑える）。`COLOR_TOLERANCE` と同じ値にすると自動調整なし
- `MIN_SEND_TIME_RATIO` / `MAX_SEND_TIME_RATIO`: 1フレームの時間のうち端末への送信に使う割合（既定0.5〜0.65。端末に余裕がある間だけ上限へ近づけ、送信が1フレームの時間を超えたら下げる。上げると高画質、下げると滑らか）
- `FRAME_RING_CAPACITY`: フレームリングバッファ容量（64スロット、実容量63枚）
- `is_debug`: デバッグログ制御

## 仕組み（概要）

1. `ffmpeg` で動画から音声を `output.wav` に抽出
2. OpenCV で動画を読み込み、端末サイズに合わせてリサイズ
3. 縮小した画像（フルカラー）をSPSCリングへswapで受け渡し
4. 描画済みセルとの差分だけをハーフブロック+24bit ANSIカラーで送信
5. steady時計を音声offsetで補正し、各フレームの提示時刻で表示（次フレームがある場合だけ遅延フレームを破棄）

動画は指定されたファイルを直接デコードします。MJPEGキャッシュは生成・参照・削除しません。
端末サイズ変更時は画面をクリアして全セルを再描画します（描画解像度は起動時のまま）。
先頭フレームの実寸でアスペクト比を決め、そのフレームも表示します。
フレーム時刻はread直後の `CAP_PROP_POS_MSEC` を先頭基準に正規化し、不正・停滞・逆行時は直近の間隔（なければ `1/fps`）で補います。OpenCV側が時刻を返さない動画では元の可変間隔を再現できません（実測は詳細ドキュメント参照）。
`is_debug` 有効時は提示予定時刻 `pts`・実際のメディア時刻 `media`（秒）、パッチバイト数、write時間、累積ドロップ数、使った許容値 `tol`、送信量の目安 `budget`、送信時間の割合 `ratio` と終了時の集計をログへ出します。

## 生成物

- `build/Bad-Apple`: 実行ファイル
- `output.wav`: 抽出された音声
- `output_wav_source.txt`: 音声キャッシュの元動画情報（絶対パス・サイズ・mtime）
- `output.txt`: 実行ログ

## トラブルシューティング

- `Error: Could not open file` が出る
	- 動画パス（省略時は `FILENAME`）と動画ファイルの配置場所を確認
- 音が出ない
	- `ffmpeg` と `libsfml-dev` の導入状態を確認
- 文字が崩れる / 重い
	- ターミナルを広げる、`MAX_RENDER_WIDTH` を下げる
- ビルド失敗
	- [cmake.sh](cmake.sh) 実行後に `build/build.log` を確認

## 詳細ドキュメント

- 実装の詳細説明: [docs/DETAILS.md](docs/DETAILS.md)
