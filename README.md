# pico-stream

PCの動画を Raspberry Pi Pico 経由で GC9A01（240×240 円形液晶）に表示します。

```
PC: ffmpeg → stream.py（JPEG 圧縮）──USB CDC──▶ Pico コア0: 受信 → 受信枠×4 ─┬─ 上半分 ──▶ コア1: JPEGデコード ─┐
                                                                             └─ 下半分 ──▶ コア0: JPEGデコード ─┴─ DMA/SPI ──▶ GC9A01
```

送り方は2種類あります。

| 方式 | 1フレームのサイズ | 上限を決めるもの | 実測（RP2040、200MHz＋RAM実行） |
|---|---|---|---|
| `jpeg`（既定） | 30fps では最大28KB（`--fps` に合わせて自動で決まる） | SPI（66.7MHz）。1フレーム約12KBを超えると USB の帯域 | 約85fps（テスト映像、`--benchmark`） |
| `raw` | 115.2KB（RGB565） | USB の帯域 | 約8.8fps（1.01MB/s） |

ここまでの高速化と高画質化の経緯、測定結果は [docs/performance-history.md](docs/performance-history.md) にまとめています。

JPEG は既定で、1フレームを上下2枚（240×128 と 240×112）に分けて送ります。
上半分はコア1、下半分はコア0がそれぞれ並列にデコードします。
コア0はデコードの合間（ブロックを1つ描くごと）にUSBの受信も続けます。
デコーダは 4:2:0 と 4:4:4 のベースライン JPEG 専用の自作です（`jpeg420.c`）。ハフマン復号・IDCT・色変換は Cortex-M0+ 用のアセンブリ（`jpeg420_m0.S`）で書き、他のチップでは同じ結果になる C 版を使います。
ブロック（JPEG の処理単位）をいくつかデコードするたびに液晶へDMA転送するため、フレームバッファは使いません。1回に送るのは最大で 80×16画素（18bit では 64×16画素、4:4:4 では 128×8画素）です。
液晶へのSPIは1本なので、2つのコアの転送を1本のキューに並べ、DMA完了割り込みで次々に送ります。各コアは4つ（18bit では3つ）のバッファを順に使うので、転送を待たずに先のブロックをデコードできます。
SPI の信号は PIO で作ります。200MHz 動作では 66.7MHz（ハードウェア SPI では 50MHz）になり、ワードの間に隙間も入りません。
コア1がフレームNの上半分をキューに積み終えた直後にコア0がフレームNの下半分を描き始め、その間にコア1は次フレームN+1の上半分を並列処理する（フェーズシフト並列同期）ことで、2コア並列を保ったまま中央（128行目）の継ぎ目を抑えています。

円形液晶の見えない四隅も利用しています。
- **PC側**：JPEGの処理単位（16×16画素）のうち、丸ごと円の外にある24個（全体の10.7%）を黒く塗ってから圧縮します（4:4:4 では 8×8画素の144個、16%）。
  中身のないブロックはデコードが軽くなり、JPEGも約5%小さくなります。
  塗る範囲はブロックの境目にそろえているので、見える部分の符号化データは変わりません。
- **Pico側**：円の外にあるブロックは IDCT・色変換を丸ごとスキップし、デコードしたブロックも円にかかる列だけに詰め直して液晶へ送ります。
  円にまったくかからないブロックは送りません。SPIで送るデータは16%（4:4:4 では18%）減ります。
  四角い液晶では `config.h` の `LCD_ROUND` を0にしてください。

## ビルドせずに使う

[Releases](https://github.com/Shannon-toppo/pico-stream/releases) の `pico-stream-<版番号>.zip` に、書き込み用の `.uf2` と PC 側の `stream.py` が入っています。

1. [配線](#配線) のとおりに液晶をつなぎます。
2. zip を展開し、`firmware` フォルダから使うボードに合う `.uf2` を選びます。

   | ファイル名の末尾 | ボード | 説明 |
   |---|---|---|
   | `pico-200mhz` | Pico / Pico W | 推奨版。公式に保証された最高クロックの 200MHz で動き、画質がいちばん良い |
   | `pico-125mhz` | Pico / Pico W | 標準のクロックで動く。`pico-200mhz` が起動しないときに使う（純正以外のボードで起こることがある） |
   | `pico2-untested` | Pico 2 | Pico 2 の実機でテストしていないため、動作は保証できない |

3. Pico の BOOTSEL を押しながら USB につなぎ、出てきたドライブへ `.uf2` をコピーします。再起動して液晶にカラーバーが出れば成功です。
   Mac の Finder でコピーに失敗するときは、ターミナルで `cp -X <ファイル名>.uf2 /Volumes/RPI-RP2/` を試してください。
4. PC に Python 3.9 以降と ffmpeg を入れ、展開したフォルダで次を実行します。
   Mac では、代わりに [Mac で使うとき](#mac-で使うとき) の手順で準備してください（次のままでは `pip` が見つからないことがあります）。

   ```powershell
   cd host
   pip install -r requirements.txt
   python stream.py video.mp4
   ```

ほかの使い方は [PC側](#pc側)、映像が乱れるときやコマ落ちするときは [調整](#調整) を見てください。
書き込みに失敗したり起動しなかったりしても、BOOTSEL を押しながらつなげば別の `.uf2` を書き込めます。
Pico 用の2種類は、Pico W の実機で動作を確認しています。

> [!WARNING]
> Pico 2（RP2350）用の `.uf2` はビルドできることだけを確かめたもので、Pico 2 の実機では一度もテストしていません。動作は保証できません。

## 画質

`stream.py` は `--fps` と Pico のクロックから、再生に間に合う範囲でいちばん良い設定を自動で選びます。
200MHz のビルド（`-FastClock`）では次のようになります。

| `--fps` | 色数 | 色の細かさ | 1フレームの上限 |
|---|---|---|---|
| 24 | 18bit | 4:4:4 | 35KB |
| 30 | 18bit | 4:4:4 | 28KB |
| 50 | 18bit | 4:2:0 | 17KB |
| 60 | 16bit | 4:2:0 | 14KB |

標準の 125MHz ビルドでは 30fps でも 4:2:0 になり、50fps では 16bit になります。
`--benchmark` では、特に指定しなければ 16bit、4:2:0、`--quality 5` で測ります。

`--fps` を指定しなければ、動画と同じフレームレートで再生します（最大30fps）。24fps の動画を 30fps で送ると、動画の4コマごとに1コマを2回送ることになり、1フレームに使える容量も減るためです。
フレームレートが一定でない動画、画面キャプチャ、`testsrc` は 30fps で再生します。

- 圧縮の強さ（`--quality`）：上の表の「1フレームの上限」に収まる範囲で、いちばん良い画質をフレームごとに選びます。この上限は USB で送っても再生に間に合う大きさです。
  数値を指定するとそれが画質の上限になり、収まらないフレームだけ画質を下げて送ります。
- 色数（`--color`）：18bit（26万色）にすると、空や肌のなだらかな部分に出る色の段差が減ります。各色は液晶が出せる64段階のうち最も近いものに四捨五入します。
  1画素3バイトで送るため、約56fpsが上限です。自動で 18bit を使うのは、SPI クロックから計算した上限の9割（66.7MHz で約51fps）までです。
- 色の細かさ（`--chroma`）：4:4:4 は1画素ごとに色を持つので、色の付いた文字や細い線がにじみません。4:2:0 は 2×2画素で1つの色を共有します。
  4:4:4 を使えるのは 18bit のときだけです。デコードが重いので、自動で使うのは Pico のクロックから計算した上限（200MHz で 33fps、125MHz で 20fps）までです。
- ディザ（`--dither`）：液晶が出せる64段階の間にある色を、上下の段階を 2×2画素で混ぜて表します。なだらかな部分の段差が目立たなくなる代わりに、一様な色の部分にごく弱い模様が付きます。
  背景とほとんど同じ明るさの文字は模様に埋もれて見えにくくなることがあります。18bit のときだけ使え、既定ではオフです。
- 色の規格：動画に記録された規格（HD は多くが BT.709）で RGB に直してから JPEG（BT.601）にします。
  規格の記録がない動画は、高さ720以上なら BT.709、それ未満なら BT.601 とみなします。

USB や Pico の処理が追いつかないときは、まず1フレームの大きさを自動で減らします。
それでも間に合わないフレームは PC 側で飛ばし、再生速度は実時間に合わせます。

## 配線

| 液晶モジュール | Pico |
|---|---|
| VCC | 3V3(OUT) |
| GND | GND |
| DIN / SDA | GP19 |
| CLK / SCL | GP18 |
| CS | GP17 |
| DC | GP16 |
| RST | GP20 |
| BL | GP21 |

ピン、SPIクロック、向き（MADCTL）は [firmware/src/config.h](firmware/src/config.h) で変えられます。
起動するとカラーバーが表示されます。これが出れば配線は正しいです。

## ファームウェアのビルド

Pico SDK 2.2.0 とコンパイラ（Arm GNU Toolchain 14.3）を使います。Mac での手順は [Mac でビルドする](#mac-でビルドする) を見てください。
[firmware/build.ps1](firmware/build.ps1) は、SDK が `C:\tools\pico-sdk`、コンパイラが `C:\tools\arm-gnu-toolchain-14.3.rel1` にあるものとして動きます。別の場所にあるときは `-SdkPath` と `-ToolchainBin` で指定してください。

```powershell
.\firmware\build.ps1                   # Pico (RP2040)  → firmware/build/pico_stream.uf2
.\firmware\build.ps1 -Board pico2      # Pico 2 (RP2350) → firmware/build-pico2/pico_stream.uf2
.\firmware\build.ps1 -FastClock        # 公式保証の最高クロックで動かす（RP2040 は 200MHz）
.\firmware\build.ps1 -FastClock -Ram   # さらにプログラムを RAM で実行する
```

`-FastClock` は SDK 公式の `PICO_USE_FASTEST_SUPPORTED_CLOCK` を有効にします。
RP2040 は SDK 2.1.1 から、コア電圧 1.15V 以上での 200MHz 動作が公式に認定されており、電圧は SDK が起動時に自動で上げます。
Pico 2（RP2350）は保証上限が標準と同じ 150MHz なので変わりません。Pico 2 用のビルドは実機で動作を確認していません。
純正 Pico 以外のボードでは、フラッシュメモリが 100MHz 読み出しに対応していないと起動しないことがあります。

`-Ram` は SDK の `copy_to_ram` 方式です。起動時にプログラム全体をフラッシュから RAM へコピーし、RAM 上で実行します。
フラッシュからの実行は 16KB のキャッシュ経由なので、RAM 実行にするとキャッシュミスがなくなります。
JPEG デコーダの内側のループは、`-Ram` を付けなくても常に RAM で実行します。
RAM 使用量は RP2040 で 256KB 中 約246KB です（受信枠 96KB、デコーダの作業領域が2コア分で約48KB、USB の受信バッファ 24KB など）。

できた `pico_stream.uf2` を書き込みます。BOOTSEL を押しながらUSBにつなぎ、出てきたドライブへコピーしてください。
2回目以降は、COMポートを1200baudで開くと BOOTSEL モードで再起動します。Mac では `stty -f /dev/cu.usbmodem101 1200`（ポート名は `ls /dev/cu.usbmodem*` で調べる）を実行します。

### Mac でビルドする

[firmware/build.sh](firmware/build.sh) を使います。Apple シリコンの Mac が必要です（Arm は 14.3 の Intel Mac 版を配布していません）。
最初に一度だけ、必要なものを `~/.pico-sdk` に入れます。コンパイラのダウンロードは約140MB です。

```bash
brew install cmake ninja
mkdir -p ~/.pico-sdk/sdk ~/.pico-sdk/toolchain/14_3_Rel1
git clone --depth 1 --branch 2.2.0 https://github.com/raspberrypi/pico-sdk.git ~/.pico-sdk/sdk/2.2.0
git -C ~/.pico-sdk/sdk/2.2.0 submodule update --init --depth 1 lib/tinyusb
curl -fL https://developer.arm.com/-/media/Files/downloads/gnu/14.3.rel1/binrel/arm-gnu-toolchain-14.3.rel1-darwin-arm64-arm-none-eabi.tar.xz | tar -xJ --strip-components 1 -C ~/.pico-sdk/toolchain/14_3_Rel1
```

Homebrew の `arm-none-eabi-gcc` には C の標準ライブラリが入っていないため、使えません。

```bash
./firmware/build.sh                      # Pico (RP2040)  → firmware/build/pico_stream.uf2
./firmware/build.sh --board pico2        # Pico 2 (RP2350) → firmware/build-pico2/pico_stream.uf2
./firmware/build.sh --fast-clock --ram   # 200MHz、RAM で実行（配布している推奨版と同じ設定）
```

`picotool` がないときは、SDK がビルド用のフォルダごとに自動でダウンロードしてビルドします（ネット接続が必要です）。
別の場所にあるときは `--sdk-path` と `--toolchain-bin` で指定してください。ほかのオプションは `--help` で表示します。

### 配布用の zip を作る

```powershell
.\release.ps1   # → dist/pico-stream-<版番号>.zip（Windows 用）
```

`.uf2` 3種類を最初からビルドし、`stream.py`、README、ライセンス文と一緒に zip にまとめます。
版番号は [firmware/CMakeLists.txt](firmware/CMakeLists.txt) の `project(pico_stream VERSION ...)` で決まります。タグは `v<版番号>` にしてください。
コミットしていない変更が残っていると、zip を作らずに止まります。

## PC側

Python 3.9 以降と、PATH の通った ffmpeg が必要です。ffmpeg に同梱の ffprobe も動画の色の規格を調べるのに使います。
Mac では、先に [Mac で使うとき](#mac-で使うとき) の手順で準備してください。

```powershell
cd host
pip install -r requirements.txt   # pyserial、Pillow
python stream.py video.mp4                      # JPEG で再生（COMポートは自動検出）
python stream.py video.mp4 --quality 5          # 画質の上限を固定する（0.5〜31、小さいほど高画質。既定は自動）
python stream.py video.mp4 --fps 60             # 60fpsの動画（既定では30fpsに間引く。色は 16bit、4:2:0 になる）
python stream.py video.mp4 --color 16           # 色数を固定する（16 または 18）
python stream.py video.mp4 --chroma 420         # 色の細かさを固定する（420 または 444）
python stream.py video.mp4 --dither             # 液晶の段階の間にある色を 2×2画素の模様で表す（18bit のときだけ）
python stream.py video.mp4 --split 1            # 1フレーム1枚のJPEG（コア1だけでデコード）
python stream.py video.mp4 --no-mask            # 四隅を黒く塗らない（四角い液晶向け）
python stream.py video.mp4 --loop --fit pad
python stream.py desktop --region 0,0,800,800   # 画面キャプチャ
python stream.py testsrc --benchmark            # 最大速度の計測
python stream.py video.mp4 --codec raw          # 無圧縮
python stream.py video.mp4 --null               # Picoなしで PC 側だけ試す
```

終了時に Pico の統計を表示します。表示数、1つのJPEG（上下分割時は半フレーム）のデコード＋描画の平均時間、そのうち SPI 転送を待っていた時間、コアごとの処理数・平均時間・SPI 待ち時間、エラー数、実行場所（RAM／フラッシュ）です。
SPI 待ちは、自コアの直前転送の完了や非同期送信キューの空きを待った時間です。
Pico の統計は起動時からの累計なので、PC は接続時と終了時の値の差から、その回の実行分だけを計算して `pico (this run)` と表示します。
途中で Pico が再起動していた場合は、累計を `pico (since Pico boot)` と表示します。
`done:` の行の `quality` は使った画質の平均です（ffmpeg の `-q:v` と同じ目盛りで、0.5 が最高）。

終了コードは、ffmpeg が動画を読めなかったときや Pico が見つからないときに1になります。

### Mac で使うとき

[Homebrew](https://brew.sh/ja/) で ffmpeg を入れ、Python のライブラリは仮想環境（venv）に入れます。
Homebrew の Python は、仮想環境の外での `pip install` を受け付けません。
`pip` や `python` が見つからない（`command not found`）と出たら、仮想環境に入っていません。仮想環境の外では、多くの場合 `pip3` と `python3` という名前でしか使えません。下の手順で仮想環境を作り、`source` の行を実行してください。

```bash
brew install ffmpeg
cd host
python3 -m venv .venv
source .venv/bin/activate         # ターミナルを開くたびに実行する
pip install -r requirements.txt
python stream.py video.mp4
```

使い方は Windows と同じです。ポートを指定するときは `--port /dev/cu.usbmodem101` のように書きます。名前は `ls /dev/cu.usbmodem*` で調べられます。
USB 機器の接続を許可するか尋ねられたら、許可してください。BOOTSEL モードの Pico は別の機器として扱われるので、書き込むときにもう一度尋ねられることがあります。

画面キャプチャ（`desktop`）には次の違いがあります。

- 「システム設定」→「プライバシーとセキュリティ」→「画面収録とシステムオーディオ録音」で、使っているターミナルアプリを許可し、アプリを起動し直してください。
- 映すのはメインディスプレイだけです。
- `--region` は画素で指定します。Retina ディスプレイでは、スクリーンショットのときなどに表示される座標の2倍です。画面からはみ出す範囲は画面に収まる位置へずらし、画面より大きい範囲はエラーになります。
- 画面をキャプチャする ffmpeg を同時に2つ動かすと、どちらも映像が届かず止まります。

Mac（macOS 27、Apple M5）と Pico（RP2040、200MHz＋RAM実行）で測った速さは次のとおりです。

| 方式 | Mac | Windows |
|---|---|---|
| `jpeg`（テスト映像、`--benchmark`） | 約84fps | 約85fps |
| `raw` | 約7.1fps（0.82MB/s） | 約8.8fps（1.01MB/s） |

Mac では USB の転送が約2割遅く、送り方を変えても速くなりませんでした。細かい絵柄の映像では、間に合うように画質が自動で少し下がります。

## 通信プロトコル

ヘッダはどれも12バイトです。データ部は Pico の受信枠（24KB×4）の1つに収まる必要があります。
Pico は y が画面の上半分（y < 120）のデータをコア1、それ以外をコア0で処理します。

| 種類 | 内容 |
|---|---|
| 無圧縮 | `"PSF1"` + x, y, w, h（各 u16 LE）+ w×h×2 バイト（RGB565 BE）。PC は1フレームを帯に分けて送る |
| JPEG | `"PSJ1"` + x, y（各 u16 LE）+ 長さ（u32 LE）+ ベースライン JPEG（4:2:0 と、`"PSJ2"`、`"PSJ3"` では 4:4:4 も。ほかの形式はエラーとして数え、描かない）。`"PSJ1"` は16bit、`"PSJ2"` は18bitカラー、`"PSJ3"` はディザ付きの18bitカラーで表示する。画面の下にはみ出した部分は描かない |
| 問い合わせ | `"PSI?"` → `PSTREAM 3 240x240 rp2040 fw=1.1.0 sys=125MHz spi=... max=24576 jpeg=1 dec=2 depth=18 chroma=444 dither=1 frames=... shown=... c0=... c1=... avg_us=... spi_wait_us=... c0_avg_us=... c0_wait_us=... c1_avg_us=... c1_wait_us=... ram=0 jpeg_err=... resyncs=...` |

PC は問い合わせの応答に `depth=18` と `chroma=444` があるかを調べ、ファームウェアが 18bit と 4:4:4 に対応しているかを確かめます。どちらもない古いファームウェアには 16bit、4:2:0 で送ります。`--dither` は、応答に `dither=1` がなければエラーになります。`fw=` はファームウェアの版番号です。

メッセージの合間の 0x00 は読み飛ばします。
Pico は USB を 8KB 単位で受信し、1回の受信は「8KB たまる」か「64バイト未満の短いパケットが来る」まで終わりません。
そのため、PC は1回に書き込むデータの長さがちょうど64の倍数になるときだけ、末尾に 0x00 を1バイト足します（足さないと、最後の部分が次の書き込みまで Pico に届きません）。

途中で同期がずれても、Pico は次のヘッダを探して復帰します。
受信が200ms途切れると、受信途中のデータは捨てます。

## 調整

- コマ落ちするとき（`skipped` が増えるとき）：`-FastClock -Ram` でビルドする、`--chroma 420` にする、`--quality` を 5〜10 に固定する（データが小さくなりデコードも速くなる）、`--fps` を下げる
- 映像が乱れるとき：`LCD_SPI_HZ` を 50MHz、それでもだめなら 40MHz に下げ、配線を短くする
- PIO を別の用途に使いたいとき：`LCD_USE_PIO` を0にするとハードウェア SPI で送る（200MHz 動作では 50MHz、テスト映像で約64fps）
- 左右・上下が反転しているとき：`LCD_MADCTL` を 0x08 / 0x48 / 0x88 / 0xC8 で試す
- 赤と青が入れ替わっているとき：`LCD_MADCTL` のビット 0x08 を反転する

## テスト

### PC上（Pico なし）

```powershell
python firmware/test/run_tests.py   # Mac では python3
```

gcc（Mac では Xcode コマンドラインツールの clang）だけで動き、数秒で終わります（別のコンパイラは環境変数 `CC` で指定）。`stream.py` のテストには ffmpeg と Pillow も必要です。Pico 用のソースをそのまま PC でコンパイルして調べます。
PR と `master` へのプッシュでは、GitHub Actions が同じテストを自動で実行します（Linux と macOS、`--sanitize` でメモリの範囲外アクセスも検査）。

| テスト | 調べること |
|---|---|
| `test_proto.c` | プロトコル解析。区切り位置の違い、ゴミデータ、受信枠の不足など |
| `test_jpeg420.c` | デコーダ（C 版の内側ループ）。テスト内で 4:2:0 と 4:4:4 の JPEG を作り、倍精度の IDCT で計算した色と比べる。リスタートマーカー、長い符号、非対応形式、壊れたデータも試す |
| `test_lcd.c` | 液晶ドライバ。偽の Pico SDK と偽の GC9A01 につなぎ、2つのコアの転送が積んだ順に届くか、送信中のバッファを上書きしないかを調べる。PIO とハードウェア SPI の両方 |
| `test_jpeg.c` | `stream.py` が実際に送るデータを1画面に組み上げ、円の内側の全画素を確かめる（ffmpeg か Pillow がなければ飛ばす） |
| `test_stream.py` | `stream.py` の色の正しさ（HD／SD、色の規格の記録あり／なし）、フレームレート・色数・4:4:4 の自動選択、ディザの指定、JPEG が1フレームの上限に収まるか、送信が遅いときの調整、画面キャプチャの範囲指定、終了コード（ffmpeg か Pillow がなければ飛ばす） |

`test_jpeg` は、手元の動画でも使えます。

```powershell
cd firmware/test
gcc -O2 -fwrapv -I../src test_jpeg.c ../src/jpeg_frame.c ../src/jpeg420.c -o test_jpeg
python ../../host/stream.py video.mp4 --save j.bin
./test_jpeg j.bin out.rgb24        # 240x240、RGB 各8bit
```

### 実機

アセンブリ版のデコーダが C 版と完全に同じ結果になるか、液晶が今の SPI クロックで正しく受け取れているかを調べます。
配線や液晶モジュールを替えて映像が乱れるときの確認にも使えます。

```powershell
.\firmware\build.ps1 -FastClock -Ram -DeviceTest   # → firmware/build/device_test.uf2（Mac では ./firmware/build.sh --fast-clock --ram --device-test）
python firmware/test/run_device_test.py            # 書き込んだ後に実行（約24秒）
```

終わったら `pico_stream.uf2` を書き込み直してください。

## ライセンス

[MIT License](LICENSE) です。

ただし `firmware/src/jpeg420.c` と `jpeg420_m0.S` は、IDCT の計算式と色変換の定数を [bitbank2/JPEGDEC](https://github.com/bitbank2/JPEGDEC) に合わせているため、Apache License 2.0 です（[LICENSES/JPEGDEC-Apache-2.0.txt](LICENSES/JPEGDEC-Apache-2.0.txt)）。

依存ライブラリのライセンスは次のとおりです。いずれもこのリポジトリには含まれず、ビルド時や `pip install` で取得します。
ビルドした `.uf2` には上記のデコーダと、表で「`.uf2` に入る」としたライブラリが組み込まれます。`.uf2` を配布するときはこれらの著作権表示とライセンス文も添えてください。
全文は [LICENSES](LICENSES) にあり、配布用の zip には1つにまとめた `LICENSES.txt` が入ります。

| ライブラリ | ライセンス | `.uf2` に入る |
|---|---|---|
| [Raspberry Pi Pico SDK](https://github.com/raspberrypi/pico-sdk) | BSD-3-Clause（`printf` は MIT） | ○ |
| [TinyUSB](https://github.com/hathach/tinyusb)（Pico SDK 同梱） | MIT | ○ |
| [newlib](https://sourceware.org/newlib/)（コンパイラ同梱の C ライブラリ） | BSD 系 | ○ |
| [pyserial](https://github.com/pyserial/pyserial)（PC側） | BSD-3-Clause | |
| [Pillow](https://github.com/python-pillow/Pillow)（PC側） | MIT-CMU（HPND） | |

PC側が呼び出す ffmpeg は外部コマンドとして実行するだけで、このリポジトリには含まれません。
