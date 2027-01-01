# SpecQR Reader 0.1.1

SpecQR Reader is a dependency-free C++17 reader for QR Code Model 2. It decodes caller-sampled module grids and searches grayscale or RGB images for planar symbols. It returns exact payload bytes and raw segment/control metadata, including ECI, FNC1 and Structured Append information.

English entry points: [build commands](#build-and-test), [API contract and examples](docs/api.md), [limitations](docs/limitations.md) and [validation evidence](docs/validation.md). Detailed documentation is primarily in Japanese.

SpecQR Reader は、QR Code Model 2 を対象とする実験段階の Reader です。新規に作成したコードと文書を MIT ライセンスで公開しています。入力サイズと処理量に上限を設け、独立した実装によるフィクスチャ確認とネイティブ環境での移植性検証を行っています。ただし、QR 仕様全体への適合、形式的な正しさ、あらゆる写真からの確実な読み取りを保証するものではありません。

このソースは、[ブラウザー実験版の PR #2](https://github.com/SpecQR/SpecQR-Reader/pull/2) に高速化と画像探索の改良を重ね、[統合版 c88124f](https://github.com/SpecQR/SpecQR-Reader/commit/c88124f0f8a452551a4eb7a8ee713ef1b0e67cee) からさらに計算とメモリー確保の重複を減らしたものです。C++ の公開ヘッダー、CLI の入出力形式、既定の探索上限を維持しています。ブラウザーでも同じ C++ の復号処理を使います。[変更の順序と検証範囲](docs/validation.md#revisions) から各段階のソースを確認できます。

## 読み取り速度と精度

[統合版 c88124f からの処理時間とメモリー使用量の改善](docs/efficiency.md) では、コードのない背景、ほかのバーコード、小さなコード、ぼけ、複数のコードを含む画像を比較しています。探索上限、入力解像度、受け入れ条件は維持しました。手元でも [同じ入力を使った比較](docs/efficiency.md#reproduce) ができます。

統合版とこのソースを同じ Mac で測りました。表は入力ごとの処理時間の中央値です。Wasm 版は Node.js で測定しました。両環境でそれぞれ変更前後の応答が一致しました。

| 入力 | ネイティブ（ms） | Wasm（ms） |
| --- | ---: | ---: |
| コードなしの正方形 240 枚 | 13.38 → 8.03 | 29.69 → 14.10 |
| ほかのバーコード 920 枚 | 1.66 → 1.10 | 3.01 → 1.76 |
| 従来の正解付き画像 12,219 枚 | 1.69 → 1.19 | 3.29 → 1.96 |

細かな模様では、改善後も処理に時間がかかり、探索上限に達することがあります。上位パーセンタイル、メモリーの使用量、ブラウザーの測定、合成した連続画像の応答時間は [詳しい比較](docs/efficiency.md) を参照してください。スマートフォン実機での測定値は含みません。

以下は統合前の各段階の結果です。

| 比較 | 入力と測定対象 | 変更前 → 変更後 |
| --- | --- | ---: |
| 高速化前 → 高速化版 | 1,920×1,080 画素の合成 RGB 画像、ネイティブの処理時間 | 6.047 → 1.145 ms |
| 高速化版 → 精度改善版 | 基本画像 1,280 枚の完全一致 | 1,223 → 1,280 枚 |
| 高速化版 → 精度改善版 | 歪み付き画像 320 枚の完全一致 | 177 → 319 枚 |
| 高速化版 → 精度改善版 | 調整に使わなかった新しい画像 1,280 枚の完全一致 | 626 → 1,217 枚 |
| 高速化版 → 精度改善版 | 両版で同じ出力を得た基本画像 1,223 枚の処理時間 | 0.313 → 0.242 ms |

完全一致の条件は、元のバイト列・個数・重複数の一致です。基本画像で新たに読めた高密度の 57 枚は、全件で探索上限のフラグも立ちました。成功時も `work_limit_reached` を確認してください。拒否を期待した 2,791 枚では、両版とも出力がありませんでした。これらの有限の試験から、実写全般の正解率や誤読の確率は求められません。

統合前の表の時間は Mac で測定した中央値です。画像の展開やカメラの起動を含みません。精度改善時の追加探索のため、コードが写っていない画像などでは遅くなる場合があります。例えば、ラベルのないフル HD 画像 24 枚は 3.226 → 20.738 ms でした。[高速化の測定条件](docs/performance.md)、[精度改善後の比較・実写の照合・残る課題](docs/accuracy.md)、[合成画像の再生成手順](docs/accuracy.md#replay) を参照してください。

## 依存関係と対応範囲

ライブラリが使用するのは C++17 標準ライブラリだけです。C++17 を選ぶことで、インタープリターや画像コーデックに依存せず、画像処理の中核を移植して一般的なネイティブアプリケーションへ組み込めます。一方、バッファーの寿命管理とメモリー確保失敗への対処は呼び出し側の責任です。任意のコマンドラインアダプターは PNM 画像とテキスト形式のグリッドを読み取ります。PNG/JPEG の読み込み、カメラ接続、文字列変換、Structured Append の再結合は、アプリケーション側のアダプターで行います。Reed–Solomon 訂正は Reader の内部構成要素であり、独立した ECC API ではありません。

文書の基本言語は日本語です。英語の短い概要、正式名称、API 識別子、コード例を維持し、空白の細則はリンゴとデスクに合わせます。[言語・表記方針](docs/project-language.md) を参照してください。

<a id="build-and-test"></a>
## ビルドとテスト

C++17 コンパイラー、Make、Python 3.8 以降がある環境では、次を実行します。

```sh
make -j2 all
make test
./build/consumer fixtures/grids/segno-v01-H-m0.grid
./build/specqr-reader grid fixtures/grids/segno-v01-H-m0.grid
```

`make test-core` は Python を使わず、独立した C++ テストを実行します。`make test-gate` は Python 標準ライブラリだけを使い、評価器と速度比較の対照テストを実行します。`make test-writing` は表記チェッカーのテストと文書の表記検査を実行します。`make test` は、この 3 種類を実行します。同梱フィクスチャのデータは固定されており、これらのテストで参照データをダウンロードしたり再生成したりすることはありません。任意の `make test-reference` には、別途保管している過去の完全なコーパスと参照アダプターが必要です。このソースパッケージには含まれていません。

CMake 3.16 以降を使う場合は、次を実行します。

```sh
cmake -S . -B out -DCMAKE_BUILD_TYPE=Release -DSPECQR_BUILD_TESTS=ON
cmake --build out --config Release --parallel
(cd out && ctest -C Release --output-on-failure)
cmake --install out --config Release --prefix "$PWD/install"
```

CMake ではテストを明示的に有効にします。`SPECQR_BUILD_TOOLS=OFF` と `SPECQR_BUILD_EXAMPLES=OFF` を指定すると、それぞれ任意のコマンドラインツールとサンプルを無効にできます。インストールされるパッケージ名は `SpecQRReader`、インポートするターゲット名は `SpecQR::specqr_reader` です。

```cmake
find_package(SpecQRReader 0.1 REQUIRED CONFIG)
add_executable(my_reader main.cpp)
target_link_libraries(my_reader PRIVATE SpecQR::specqr_reader)
```

利用側プロジェクトの構成時に、`CMAKE_PREFIX_PATH` をインストール先のプレフィックスへ設定します。公開ヘッダーは `<specqr/reader.hpp>` です。ライセンスと表の出典に関する通知文も、既定ではインストール先の `share/licenses/SpecQRReader/` に入ります。

複数のプラットフォームで共通の CI ドライバーは、CMake テストの構成とビルド、評価ハーネスの対照テスト、ライブラリのインストールを行います。さらに、インストール先を移動し、ソースツリーから独立した利用側プログラムをビルドします。

```sh
python3 tests/run_ci.py --work-dir /absolute/path/to/new-ci-work
```

Python の実行ファイル名は、使用するプラットフォームに合わせてください。作業ディレクトリには、まだ存在しない、ソースツリーの外側のパスを指定します。CI の設定だけでは実行の証拠になりません。実際に確認したコミットと検証範囲は [検証記録](docs/validation.md) を参照してください。

対応するコンパイラーとランタイムでは、`make sanitize` により、有限個の中核テストを AddressSanitizer と UndefinedBehaviorSanitizer の下で実行します。リーク検査は Darwin 以外では既定で有効、Darwin では報告済みの Apple ランタイムの制約により既定で無効です。必要に応じて `SANITIZER_DETECT_LEAKS=0` または `1` で上書きできます。サニタイザーを使用できるかどうかは、選択したツールチェーンに依存します。

## ソース配布の照合

リポジトリのルートで `python3 tools/source_manifest.py` を実行します。ソース一覧と SHA-256 を `MANIFEST.sha256` に照合し、実行時ソースの一覧・バイト数・SHA-256 を `SOURCE_IDENTITY.json` と比較します。対象の実装を変更した場合は、先に `SOURCE_IDENTITY.json` の説明と `files` を確認・更新してください。配布対象を確認した後に `python3 tools/source_manifest.py --update` で `MANIFEST.sha256` を更新し、再度照合します。

ソース ZIP に収録するのは、マニフェストに列挙されたファイルと `MANIFEST.sha256` 自体です。生成した `browser/trial/assets/`、ビルド出力、検証結果、Git の管理情報は対象外であり、作業ツリー全体をそのままアーカイブしません。Wasm を含む実行用試験版は、ソース配布とは別の成果物マニフェストで管理します。

## ブラウザー試験版

`browser/trial/` には、日本語の試験画面、Web Worker、固定サンプル、検証ハーネスを含めています。実際の C++17 Reader を Emscripten 6.0.12 で WebAssembly にビルドし、画像の選択、読み取り、停止、結果の確認をブラウザー内で行います。PNG/JPEG の展開はブラウザーの画像機能が担当し、QR の解析は Reader が担当します。

ソースチェックアウトには、生成物 `specqr.mjs` と `specqr.wasm` を含めていません。[ブラウザー版のビルド手順](browser/README.md) に従って `browser/trial/assets/` へ生成した後、リポジトリのルートで次を実行します。

```sh
python3 browser/trial/serve.py
```

表示されたループバック URL を同じコンピューターのブラウザーで開きます。ビルド済みファイルを含む試験版フォルダーが手元にある場合は、[起動と利用の説明](browser/trial/はじめに.md) を参照してください。この案内は、ビルド済みバイナリーのリリースや公開ホスティングの存在を意味しません。

透過画素は白に合成し、解析用画像は自動縮小しません。元のバイト列、セグメント、ECI、FNC1、Structured Append、部分結果と処理量制限の状態を保持します。カメラ、文字コードの自動変換、Structured Append の再結合は含みません。iPhone と iPad での動作は未検証です。[ブラウザー版の検証方法](browser/trial/tests/README.md) と [Reader の制約](docs/limitations.md) を確認してください。

## Reader の使い方

`decode_grid()` は、明モジュールを `0`、暗モジュールを `1` とする、モジュール当たり 1 バイトの入力を受け取ります。クワイエットゾーンは含めません。QR Code Model 2 の一辺は 21～177 モジュールで、4 モジュール刻みです。`read_image()` は、行が上から下へ並ぶ 8 ビットのグレースケール画像、または RGB 成分が交互に並ぶ画像バッファーを受け取り、画像内の各位置にあるシンボルの一覧を返します。入力バッファーの所有権は呼び出し側にあり、呼び出し終了後にライブラリが保持することはありません。

ペイロードは Unicode 文字列ではなく、バイト列です。セグメント境界と ECI 割り当てを保持します。FNC1 の英数字モードにおける `%` のエスケープも、そのままのバイト列として残し、解釈をアプリケーションへ委ねます。[API の契約](docs/api.md) と [利用例](examples/consumer.cpp) を参照してください。

画像の結果は、`error`、`symbols`、`work_limit_reached` を一緒に確認してください。成功した結果でも探索が未完了の場合があり、メモリー確保に関連する `resource_limit` の結果に有効な部分結果のシンボルが残る場合もあります。成功したことも、処理量制限のフラグが偽であることも、全シンボルの検出を保証しません。これらの API は `noexcept` ではなく、メモリー確保に失敗すると `std::bad_alloc` が伝播する場合があります。

コマンドラインアダプターは、バイナリーデータを損なわずに表現する JSON を出力します。

```sh
./build/specqr-reader image input.pgm --trace
./build/specqr-reader image input.ppm --invert --repeat 3
```

画像入力は、最大サンプル値が 255 のバイナリー P5/P6 PNM に限ります。アダプターは `--trace`、`--invert`、`--strict-padding`、`--repeat N` に対応しています。グリッドファイルは、先頭行に一辺の長さを十進数で記し、その後に指定した行数ちょうどの `0`/`1` の文字列を並べます。終了ステータス 0 は成功、2 は拒否、資源の枯渇、入力エラーのいずれかを表します。部分結果のシンボルと処理量フラグは、必ず JSON で確認してください。ペイロードは `bytes_hex` で表現し、読み取った URL やコマンドを実行することはありません。

## 検証と配布

[継続的な検証](docs/validation.md#continuous-checks) と [読み取りの制約](docs/limitations.md) を確認してください。実写を含む外部の画像、写真から復元したデータ、詳細な測定ログは同梱していません。このソースの検証に使用した外部のデコーダーは Reader の実行時には必要ありません。

[MIT ライセンス](LICENSE) は、既存の `Copyright (c) 2026 SpecQR contributors` の帰属表示を使用し、新規に作成したコードと文書に適用します。個別に適用される権利表示と生成データの来歴は、[第三者由来の情報](THIRD_PARTY.md) を参照してください。
