# pico-stream

PCの動画を Raspberry Pi Pico 経由で GC9A01（240×240 円形液晶）に表示します。

```
PC: ffmpeg → stream.py ──USB CDC──▶ Pico コア0: 受信 → 受信枠×4 ─┬─ 上半分 ──▶ コア1: JPEGデコード ─┐
                                                                    └─ 下半分 ──▶ コア0: JPEGデコード ─┴─ DMA/SPI ──▶ GC9A01
```

送り方は2種類あります。

| 方式 | 1フレームのサイズ | 上限を決めるもの | 実測（RP2040、200MHz＋RAM実行） |
|---|---|---|---|
| `jpeg`（既定） | 約5〜15KB（`--quality` で変わる） | SPI（50MHz） | 約55fps（テスト映像） |
| `raw` | 115.2KB（RGB565） | USB の帯域 | 約8.3fps（0.96MB/s） |

ここまでの高速化の経緯と測定結果は [docs/performance-history.md](docs/performance-history.md) にまとめています。

JPEG は既定で、1フレームを上下2枚（240×128 と 240×112）に分けて送ります。
上半分はコア1、下半分はコア0がそれぞれ並列にデコードします（下半分に付く16行の余白はデコード前に切り落とします）。
コア0はデコードの合間（ブロックを1つ描くごと）にUSBの受信も続けます。
どちらのコアも、4:2:0 RGB565 専用の高速デコード経路（事前計算テーブルによる色変換・単色ブロックの直接塗りつぶし）を使い、1ブロック（16×16画素のかたまり）を数個デコードするたびに液晶へDMA転送するため、フレームバッファは使いません。
液晶へのSPIは1本なので、ハードウェアスピンロックとDMA完了割り込みの非同期キューで2つのコアの転送を順番に並べ、16-bit SPI/DMA で送ります。
コア1がフレームNの上半分を描き終えた直後にコア0がフレームNの下半分を描き始め、その間にコア1は次フレームN+1の上半分を並列処理する（フェーズシフト並列同期）ことで、2コア並列を保ったまま中央（128行目）の継ぎ目を抑えています。

円形液晶の見えない四隅も利用しています。
- **PC側**：JPEGの処理単位（16×16画素）のうち、丸ごと円の外にある24個（全体の10.7%）を黒く塗ってから圧縮します。
  中身のないブロックはデコードが軽くなり、JPEGも約5%小さくなります。
  塗る範囲はブロックの境目にそろえているので、見える部分の符号化データは変わりません。
- **Pico側**：円の外にある24ブロックは IDCT・色変換を丸ごとスキップし、デコードした64×16画素のブロックも円にかかる列だけに詰め直して液晶へ送ります。
  円にまったくかからないブロックは送りません。SPIで送るデータは16.4%減ります。
  四角い液晶では `config.h` の `LCD_ROUND` を0にしてください。
間に合わないフレームは PC 側で飛ばし、再生速度は実時間に合わせます。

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

このPCでは SDK 2.2.0 を `C:\tools\pico-sdk`、コンパイラ 14.3 を `C:\tools\arm-gnu-toolchain-14.3.rel1` に入れてあります。
[firmware/build.ps1](firmware/build.ps1) はこの場所を既定値として使います。

```powershell
.\firmware\build.ps1                   # Pico (RP2040)  → firmware/build/pico_stream.uf2
.\firmware\build.ps1 -Board pico2      # Pico 2 (RP2350) → firmware/build-pico2/pico_stream.uf2
.\firmware\build.ps1 -FastClock        # 公式保証の最高クロックで動かす（RP2040 は 200MHz）
.\firmware\build.ps1 -FastClock -Ram   # さらにプログラムを RAM で実行する
```

`-FastClock` は SDK 公式の `PICO_USE_FASTEST_SUPPORTED_CLOCK` を有効にします。
RP2040 は SDK 2.1.1 から、コア電圧 1.15V 以上での 200MHz 動作が公式に認定されており、電圧は SDK が起動時に自動で上げます。
Pico 2（RP2350）は保証上限が標準と同じ 150MHz なので変わりません。
純正 Pico 以外のボードでは、フラッシュメモリが 100MHz 読み出しに対応していないと起動しないことがあります。

`-Ram` は SDK の `copy_to_ram` 方式です。起動時にプログラム全体をフラッシュから RAM へコピーし、RAM 上で実行します。
フラッシュからの実行は 16KB のキャッシュ経由ですが、JPEG デコーダのコードだけで約 50KB 超あるため、RAM 実行にするとキャッシュミスがなくなり速くなります（RP2040 で約 +15%）。
RAM 使用量は RP2040 で 256KB 中 約249KB になります（デコーダの作業領域約18KBが2コア分、円形トリミング用バッファ8KB、4:2:0 色変換用テーブル約6.5KBがあるため）。

JPEG デコーダ [bitbank2/JPEGDEC](https://github.com/bitbank2/JPEGDEC)（Apache-2.0）は、初回の cmake 実行時にコミット固定で自動ダウンロードされます。
オフラインでビルドするときは `-DFETCHCONTENT_SOURCE_DIR_JPEGDEC=<JPEGDECのフォルダ>` を指定してください。

できた `pico_stream.uf2` を書き込みます。BOOTSEL を押しながらUSBにつなぎ、出てきたドライブへコピーしてください。
2回目以降は、COMポートを1200baudで開くと BOOTSEL モードで再起動します。

## PC側

```powershell
cd host
pip install -r requirements.txt   # pyserial
python stream.py video.mp4                      # JPEG で再生（COMポートは自動検出）
python stream.py video.mp4 --quality 3          # 高画質（2〜31、小さいほど高画質でデータが大きい。既定5）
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
ffmpeg が PATH 上に必要です。

## 通信プロトコル

ヘッダはどれも12バイトです。データ部は Pico の受信枠（24KB×4）の1つに収まる必要があります。
Pico は y が画面の上半分（y < 120）のデータをコア1、それ以外をコア0で処理します。

| 種類 | 内容 |
|---|---|
| 無圧縮 | `"PSF1"` + x, y, w, h（各 u16 LE）+ w×h×2 バイト（RGB565 BE）。PC は1フレームを帯に分けて送る |
| JPEG | `"PSJ1"` + x, y（各 u16 LE）+ 長さ（u32 LE）+ ベースライン JPEG。画面の下にはみ出した部分は描かない |
| 問い合わせ | `"PSI?"` → `PSTREAM 3 240x240 rp2040 sys=125MHz spi=... max=24576 jpeg=1 dec=2 frames=... shown=... c0=... c1=... avg_us=... spi_wait_us=... c0_avg_us=... c0_wait_us=... c1_avg_us=... c1_wait_us=... ram=0 jpeg_err=... resyncs=...` |

メッセージの合間の 0x00 は読み飛ばします。
Pico は USB を 1KB 単位で受信し、1回の受信は「1KB たまる」か「64バイト未満の短いパケットが来る」まで終わりません。
そのため、PC は1回に書き込むデータの長さがちょうど64の倍数になるときだけ、末尾に 0x00 を1バイト足します（足さないと、最後の部分が次の書き込みまで Pico に届きません）。

途中で同期がずれても、Pico は次のヘッダを探して復帰します。
受信が200ms途切れると、受信途中のデータは捨てます。

## 調整

- 遅いとき：`-FastClock -Ram` でビルドする、`--quality` を上げる（データが小さくなりデコードも少し速くなる）、Pico 2 を使う
- 映像が乱れるとき：`LCD_SPI_HZ` を 40MHz に下げ、配線を短くする
- 左右・上下が反転しているとき：`LCD_MADCTL` を 0x08 / 0x48 / 0x88 / 0xC8 で試す
- 赤と青が入れ替わっているとき：`LCD_MADCTL` のビット 0x08 を反転する

## テスト（PC上）

```powershell
cd firmware/test
gcc -I../src test_proto.c ../src/proto.c -o test_proto; ./test_proto     # プロトコル解析
```

JPEG の描画経路は、Pico 用の `jpeg_frame.c` と `jpegdec_lib.c`（JPEGDEC ＋ 4:2:0 高速デコード経路）をそのまま PC でコンパイルして確認します。
液晶は偽物で代用し、16-bit 転送の受け取りと DMA が最後まで読み終えていない状況を再現します。
上下分割のストリームでは、2つのデコーダを交互に使って1枚の画面に組み上げます。

```powershell
# 先に一度 build.ps1 を実行して JPEGDEC を取得しておく
gcc -O2 -D__MCUXPRESSO -DNO_SIMD -I../src -I../build/_deps/jpegdec-src/src test_jpeg.c ../src/jpeg_frame.c ../src/jpegdec_lib.c -o test_jpeg
python ../../host/stream.py video.mp4 --save j.bin
./test_jpeg j.bin out.rgb565be
```

## ライセンス

[MIT License](LICENSE) です。

ただし `firmware/src/jpegdec_lib.c` は [bitbank2/JPEGDEC](https://github.com/bitbank2/JPEGDEC) のコードをもとに改変したもので、Apache License 2.0 です（[LICENSES/JPEGDEC-Apache-2.0.txt](LICENSES/JPEGDEC-Apache-2.0.txt)）。

依存ライブラリのライセンスは次のとおりです。いずれもこのリポジトリには含まれず、ビルド時や `pip install` で取得します。
ビルドした `.uf2` には JPEGDEC・Pico SDK・TinyUSB が組み込まれるため、`.uf2` を配布するときはこれらの著作権表示とライセンス文も添えてください。

| ライブラリ | ライセンス |
|---|---|
| [bitbank2/JPEGDEC](https://github.com/bitbank2/JPEGDEC) | Apache-2.0 |
| [Raspberry Pi Pico SDK](https://github.com/raspberrypi/pico-sdk) | BSD-3-Clause |
| [TinyUSB](https://github.com/hathach/tinyusb)（Pico SDK 同梱） | MIT |
| [pyserial](https://github.com/pyserial/pyserial)（PC側） | BSD-3-Clause |

PC側が呼び出す ffmpeg は外部コマンドとして実行するだけで、このリポジトリには含まれません。
