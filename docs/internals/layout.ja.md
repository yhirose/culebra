ソースの配置: 名前が意味しなければならないこと
==============================================

ファイルをどこに置き、何という名前にするか。以下の規則はどれも、
名前が実態どおりのことを言うように保つものです。機械で押さえ
られる分は`tools/checks/check_header_naming.sh`と
`tools/checks/check_layering.sh`が持ちます。この文書はその規則が
何のためにあるかを書きます。

これらのファイルが実装しているアーキテクチャは[`vm.md`](vm.ja.md)、
メモリ側は[`memory.md`](memory.ja.md)、フロントエンドは
[`frontend.md`](frontend.ja.md)です。英語版は
[`layout.md`](layout.md)。

目次
----

1. [ディレクトリが層である](#1-ディレクトリが層である)
2. [`jit`はLLVMを意味する](#2-jitはllvmを意味する)
3. [`.gen.h`は生成物を意味する](#3-genhは生成物を意味する)
4. [`.inc.h`はヘッダではない](#4-inchはヘッダではない)
5. [標準ライブラリのnamespaceは1ファイル](#5-標準ライブラリのnamespaceは1ファイル)
6. [ファイルを追加するとき](#6-ファイルを追加するとき)

---

## 1. ディレクトリが層である

`include/`には公開ヘッダ1本と10のディレクトリがあり、ファイルがどの
ディレクトリにあるかが、そのまま**どの層に属するか**です。includeは読んだとおりに書きます（`<rt/value.inc.h>`・`<stdlib/http.h>`）。
`CMakeLists.txt`の`include_directories(./include)`ひとつが全部を解決します
（vendorのライブラリは、その横に自分のディレクトリを足します）。

| ディレクトリ | 中身 | includeしてよい先 |
|---|---|---|
| `base/` | エンジン非依存の土台: エラー型、`Runtime`のスロット、割り込み、書式、ハンドル表 | 上位は不可 |
| `frontend/` | 文法、パーサ、lint、関数解析、AST→AST変換、モジュール読み込み | `base` |
| `rt/` | 両エンジンが立つランタイム: 値表現、コレクタ、スラブ、`extern "C"`ヘルパー | `base` |
| `conc/` | isolate、channel、中立な`SendNode`、凍結共有値 | `base`・`rt` |
| `interop/` | C++のクラスとインスタンスを言語に束縛する | `base`・`rt` |
| `stdlib/` | namespaceごとのヘッダ、その下のカーネル、値表現に繋ぐ束縛層 | 下位すべて |
| `vm/` | バイトコード、コンパイラ、executor、セッション、埋め込みAPI | `base`・`frontend`・`rt`・`conc`・`stdlib` |
| `jit/` | LLVM IRへの変換（lowering）とcodegenコンテキスト | `cli`以外すべて |
| `aot/` | `culebra build`がLLVM変換の先で必要とするもの | `base`・`rt`・`frontend` |
| `cli/` | サブコマンド: test・fmt・lint・docs・init・repl・dap・lsp・toolchain・embed-flags | すべて |

層が積み重なっていることが要点で、検査がそれを守ります。逆流は3本あり、
それぞれ本数を記録してあるので、減ることしかできません:

- **`rt` → `frontend`（2）**: `rt.h`がパーサをincludeしているのは
  `peg::codepoint_length`の呼び出し1箇所のためで、必要なのはpeglibで
  あってパーサではありません。もう1本は、`rt.h`が`fn_analysis.h`をincludeしていることです。`jit.h`は`FuncInfo` / `FnAnalysis`を自分ではincludeせず、`rt.h`経由で読んでいます。
- **`rt` → `stdlib`（1）**: `Tensor`はランタイムが知っている値なので、
  `Tensor`が独自のAOT軸を持つnamespaceでもある一方で、`rt.h`がその
  ヘッダをincludeしています。
- **`stdlib` → `jit`（1）**: `stdlib/bindings.h`の1メンバが
  `CULEBRA_JIT_ENABLED`の下で、LLVMモジュール上にランタイムのヘルパーを
  宣言します。

これがディレクトリが与えるものです。「このファイルはどの層か」はパスが
答えるので、検査がそれを保持でき、新しい逆流は、コンパイルも通り全テストも
通る`#include`としてではなく、検査が拒否する`#include`として現れます。

## 2. `jit`はLLVMを意味する

`jit/`は、`<llvm/...>`をincludeするファイルが置かれている唯一の
ディレクトリです。両エンジンが共有するもの — 値表現、コレクタ、文字列、
dispatch、イテレータプロトコル、標準ライブラリ全体 — は構成上LLVM非依存
です。これは整頓の話ではありません。JITを持たないビルドでもプログラムが
動くこと（[`vm.md`](vm.ja.md) §9）と、WASM Playgroundが成立することが、
この性質そのものです。

`jit/`の外で`llvm::`を名指すヘッダが1本あります。上で触れた
`stdlib/bindings.h`の1メンバです。これは設計上の選択ではなく欠陥で、このヘッダの残りはエンジン非依存です。検査はLLVMを名指してよいファイルの明示リストを
保持し、リストは縮小のみ許され増えません。増えるということは、ツリーの
どこかがLLVM無しでビルドできなくなったということで、それは意識して
下すべき判断です。

## 3. `.gen.h`は生成物を意味する

生成物とは、レシピが書き直すファイルのことです。手で編集しても次の
`just gen-*`で失われます。この接尾辞はどれがそれかを示すもので、
**両方向に**正しくなければなりません。接尾辞を付けていない生成物は、手編集が失われることを隠してしまいます。逆に接尾辞を付けた手書きファイルは、存在しない生成元があるかのように主張します。
`frontend/grammar_blob.gen.h`は生成物で、`stdlib/canon_sigs_table.h`は
手で保守するファイルです。検査するのは次の2点です。コミットされた全`.gen.h`の名前が、`justfile`・`misc`・`tools`のどこかに出てくること。生成器が`include/`配下に書く全パスが、`.gen.h`で終わること。

## 4. `.inc.h`はヘッダではない

`rt/rt.h`は1翻訳単位ぶんのランタイムを、サイズの都合で11ファイルに割った
ものです。10本の`rt/*.inc.h`断片はその**本体**であって、意味のある
ヘッダではありません。自前のincludeを持たず、`rt.h`のincludeブロックに依存します。1つの`extern "C"`ブロックが`rt/runtime.inc.h`で開き、3ファイル先の`rt/iter.inc.h`で閉じます。`rt.h`が固定順でincludeしているので、この順序を入れ替えると壊れます。

`.inc.h`はこの制約を名前に表します。`rt.h`冒頭のコメントに書いても、そのファイルまでたどり着いた人にしか読まれません。これはRubyの`.inc`が、インタプリタがテキストとしてincludeするファイルに対して果たしているのと同じ役割です。検査は肝心な半分を強制します:
`rt/rt.h`以外はこれをincludeできません。

## 5. 標準ライブラリのnamespaceは1ファイル

C++で実装された利用者向けnamespaceには、`stdlib/`にその名前を小文字に
したヘッダが1つ対応します。`Http`は`stdlib/http.h`、`SQLite`は
`stdlib/sqlite.h`、`PEG`は`stdlib/peg.h`です。新しいnamespaceもこれに
従います。小さいもの（`Random`・`FS`・`IO`・`Sys`）はヘッダを持たず束縛層の
中に実装され、CMakeオプションの背後にあるもの（`Scene`・`Webview`）は
`src/runtime/culebra_rt_*.cc`にあります。

同じディレクトリにありながらnamespaceそのものではないものが何種かあります:
namespaceが必要とする補助ヘッダ（`Canvas`の背後の`image.h`・
`font_ttf.h`、`pcm_block.h`・`pixel_size.h`・`http_method.h`・
`keynames.h`・`search_model.h`）、その下のエンジン非依存カーネル
（`kernels.h`・`math.h`）、コンパイラのシグネチャ表（`canon_sigs.h`・
`canon_sigs_table.h`）、preambleのローダとその生成された保存データ（`preamble.h`・
`preambles.gen.h`）、そしてそれら全部を値表現に繋ぐ束縛層
（`bindings.h`）です。C++でなくCulebraで書かれたnamespaceは
`src/preambles/<name>.cul`に置かれます。ネイティブ部分のためにすぐ隣に
ヘッダを持つもの（`audio`・`canvas`・`fst`・`peg`・`regex`・`term`）と、
ヘッダを持たないもの（`dir`・`llm`・`log`・`time`・`kauai`ほか）があります。

## 6. ファイルを追加するとき

- **stdlibのnamespace**: `include/stdlib/<name>.h`。加えて`stdlib/bindings.h`の
  binderと、`stdlib/canon_sigs_table.h`の正典シグネチャが要ります。
- **ランタイムの断片**: それは`rt/rt.h`の一部なので`rt/<what>.inc.h`と名づけ、`rt.h`の順序付きブロックに加えます。自前のincludeが要るなら、
  それは断片ではなくヘッダです。素の`.h`にしてください。
- **LLVM変換だけが使うもの**: `jit/`に置きます。他所に置いてそこで
  LLVMに手を伸ばすのは、細部ではなく判断です。
- **生成物**: それを所有する層の下に`<name>.gen.h`として置き、書く
  レシピをjustfileに、古くなったら落ちる`check-`レシピも用意します。
- **すべてに共通**: 抱えられる最も下の層に置きます。上を指すincludeは
  `just check-layering`で落ちます。これは`just test-dev`の中で走ります。
