バイトコードVM: アーキテクチャ
=============================

この文書はculebraの実行エンジンがどう作られているかを説明する。仕様書
ではない — 観測可能な言語契約は[`language.md`](../language.ja.md)が
規範であり、両者が食い違う場合は`language.ja.md`が勝つ。ランタイムの
メモリ管理側 — 参照カウント、LLVM IRへの変換（lowering）の所有権規律、tracing
backstop — は別の文書[`memory.md`](memory.ja.md)にある。以下の各ファイルが
どの層に属し、その名前が何を意味してよいかは[`layout.md`](layout.ja.md)に
ある。

英語原本は[`vm.md`](vm.md)。

目次
----

1. [概要](#1-概要)
2. [1回の実行のパイプライン](#2-1回の実行のパイプライン)
3. [ランタイム層](#3-ランタイム層)
4. [共有フロントエンド](#4-共有フロントエンド)
5. [バイトコード](#5-バイトコード)
6. [executor](#6-executor)
7. [LLVM変換（lowering）](#7-llvm変換lowering)
8. [セッションとホスト](#8-セッションとホスト)
9. [ビルド構成](#9-ビルド構成)
10. [検証](#10-検証)
11. [設計判断](#11-設計判断)

---

## 1. 概要

フロントエンドは1つ、消費者は2つ。パーサがASTを作り、バイトコード
コンパイラがそれをレジスタベースでslot解決済みのバイトコードに変える。
そして同じバイトコードを、インタプリタループ（*executor*、既定
エンジン）とLLVM変換（`--jit`、および事前ビルドバイナリ用の
`culebra build`）のどちらかが消費する。

```text
  .cul source
      │  parse (peglibの文法)
      ▼
     AST
      │  AST→AST変換 (algebraic effects)
      ▼
  FnAnalysis      locals / slot、capture、EH + defer領域           fn_analysis.h
      ▼
  vm::Compiler    →  VmProgram (バイトコードのchunk群)              vm.h
      │
      ├──► vm::Exec        インタプリタループ (既定、`--vm`)         vm.h
      │
      └──► vm::Lowering    LLVM IR → ORC JIT (`--jit`)               jit/lowering.h
                           LLVM IR → オブジェクトファイル (`culebra build`)
```

両方の消費者は1つのランタイム層（`rt.h`）の上で動く: 値表現、演算子・
コンテナ・dispatch・標準ライブラリを実装する`extern "C"`ヘルパー、
スラブアロケータ、コレクタ。executorはそれらのヘルパーを直接呼び、
LLVM変換はそれらへの呼び出しを生成する。2つのレーンが同じヘルパーの
上で同じ命令列を実行するので、このプロジェクトの中心的な要件 —
振る舞い・エラーのkind/文面/位置・チェックの*順序*がすべてのレーンで
一致すること — は手作業で保つ規律ではなく、パイプラインの構造的な
性質になっている。

各要素の置き場所:

| 要素 | ヘッダ | 備考 |
|---|---|---|
| ランタイム値表現とヘルパー | `rt.h`とそれがincludeする`rt_*.inc.h`断片 | LLVM非依存。stdlib全体がこの上に載る（`stdlib/bindings.h`） |
| フロントエンド解析 | `fn_analysis.h` | `FuncInfo` / `FnAnalysis`。両消費者が共有 |
| バイトコード形式・コンパイラ・executor | `vm.h` | `Op`、`Chunk`、`VmProgram`、`vm::Compiler`、`vm::Exec` |
| LLVM変換、`--jit`、AOT | `jit/lowering.h` | LLVMを必要とする唯一のVMヘッダ |
| LLVM codegenコンテキスト | `jit.h` | `struct JIT`: emitter群、所有権ハンドル、ORC/`exec`、object cache |
| セッション（REPL、`culebra test`、embedding） | `vm/session.h`、`cli/repl.h`、`cli/test_engine.h`、`vm/embed.h` | プログラムより長生きするトップレベル束縛 |
| デバッガ | `cli/debug_engine.h`、`vm/debug.h`、`cli/dap.h` | 6問のエンジンインターフェースの上のDAPプロトコル |
| 正典stdlibシグネチャ | `canon_sigs.h`、`canon_sigs_table.h` | 全レーンが束縛の根拠にするパラメータ名/型/デフォルト |
| コレクタ、スラブ | `rt/gc.h`、`rt/slab.h` | [`memory.md`](memory.ja.md)参照 |

名前が境界を表す。`jit`はLLVMが絡むことを意味し、その層に属するのは
`jit.h`だけである。両エンジンが共有するランタイムは`rt.h`と、それが
includeする`rt_*.inc.h`断片群になる。`.inc.h`は「独立したヘッダでは
ない」ことを言っている: これらは`rt.h`の本体であり、この層が`jit.h`の
先頭約1万行から切り出されたときにサイズの都合で分割したものである。
1つの`extern "C"`ブロックが4ファイルにまたがるため、`rt.h`が固定順で
includeし、他のどこからもincludeしない。

## 2. 1回の実行のパイプライン

`culebra prog.cul`（`src/main.cc`）:

1. **ロード。** `ModuleLoader::load_program`がエントリファイルと
   そこからimportされる全モジュールをパースし、`LoadedModule`の
   リストをトポロジカル順（依存先が先、エントリが最後）で返す。
   各モジュールはパースされ、書かれたままの形からスコープの検査を
   読み取り（§10.6）、そのあと変換がASTに対して走る
   （`apply_transforms`）: effectsの変換（§5.8）と、generatorの検査
   （`yield`を書ける場所の検査、§5.7）である。
   検査の結果は全モジュールを読み終えてから報告する。エントリ以外の
   モジュールでは、`Dir.embedded`に渡す名前をエントリスクリプトの
   ディレクトリからのパスに書き換える（`frontend/embed_paths.h`）。
   リテラルはリテラルのまま、計算した名前は`Dir._embedded_in(base, name)`
   になるので、実行時もAOTの走査も、名前を解決する基準は1つで済む。
2. **stdlib preambleを差し込む。** `splice_stdlib_preamble`がAST群の
   トークンをスキャンしてstdlib名（`Time`、`Regex`、`Path`、
   `assert_*`ファミリー、…）を探し、プログラムが名指ししている遅延
   モジュールだけのビルダーを持つ合成`<stdlib>`モジュールを先頭に
   付け加える（`stdlib/preamble.h`、ソースは`stdlib/preambles.gen.h`）。
   したがってstdlib名はコンパイル時に、コンパイラがその名前を見た
   時点で解決される。
   LLVM変換の2つのレーンは、このバイナリが**bake**したモジュールを
   preambleから再び取り出す（`resolve_baked_preamble`）: ビルドが
   各stdlibモジュールを独立したネイティブオブジェクトにコンパイル
   してあり（`culebra_preamble_cc`、モジュールごとに1つの
   `culebra_preamble_<Name>`エントリ、driverと`libculebra_rt.a`が
   持ち運ぶ）、変換されたプログラムは各エントリの呼び出しで
   始まる — 差し込まれたソースが行うのと同じ`_lazy_ns_register`を
   実行する — ので、モジュールあたり約2万行のIRを抱え込まずに済む。
   中核の組み込みtrait（`Stringer`、`Iterator`、…）も`__Traits`と
   いう名前で同じようにbakeされるが、エントリ一覧への入り方が違う。
   どのプログラムも名指しせずに登録するものなので、そもそもspliceの
   対象ではなく、コンパイルするレーンはすべてのプログラムで自前の
   prologueとしてLLVM IRに変換することはしない。
   `with_baked_traits`がこのエントリをstdlibのエントリ
   より前に置き、同時にコンパイラへprologueを省くよう伝える
   （`BakedLane::traits`）。呼び出しを出しつつソースも残すと二重に
   登録してしまうので、この2つは必ず一緒に動かす。
   デフォルトを使えるプログラムにだけ持たせたい組み込みtraitは、代わりに
   **trait単位**にする（`builtin_trait_units`、`base/shared.h`）。
   `Eq`、`Comparable`、`Dir`がそれで、そうしなければそのデフォルトが
   ビルドした`print("hello")`の大半を占めてしまう。spliceは単位を
   モジュールと同じように選ぶ。プログラムがデフォルトに届きうるとき、
   つまりtrait名を名指すか、プログラムだけが呼ぶデフォルト（`neq`、`lt`など）
   を呼ぶか、`Dir`の場合（ライブラリがconformする値のデフォルトを名前で
   呼ぶ）はtraitの要求するメソッドをすべて名指すか、wrapしたクラスが
   それをすべて持つときである。宣言はモジュールより前に置き、
   `__<Trait>Trait`としてbakeする。AOTのスキャンは、単位のデフォルト本体を
   中核のtraitと同じように読む。そのメソッド名が名指されたときに数え、
   名指すのはプログラムか、単位が`library_calls`に挙げたデフォルトなら
   ライブラリである。
   executorは差し込まれたソースをコンパイルし続けるので、対称性
   検査は毎回bakeされたコードをそれと比較する。
   `CULEBRA_PREAMBLE_SOURCE=1`でLLVM変換のレーンも再びソースを
   差し込む。traitも同様で、`check_baked_preamble.sh`はこの
   切り替えが生きていることをそこで読み取る。
   この差し替えのあとにも1つだけ、コンパイル時の情報が要る。bakeされた
   モジュールの`@value`クラス宣言である。`parse_baked_value_decls`
   がソースに`@value`を含む各bakedモジュールをparseし
   （コンパイルはしない）、コンパイラがその宣言だけを登録する
   （`register_stdlib_value_decls`）— これがないと§5.3の
   スコープ一括unboxはこれらのレーンでstdlibクラスに対して決して
   発火できない。spliceはinlineする宣言そのものを必要とするからだ。
3. **コンパイル。** `vm::Compiler::compile_modules`が先頭のpreamble
   を剥がし、各依存モジュールをそれぞれのスコープでコンパイルした後、
   エントリモジュールをコンパイルして1つの`VmProgram`にする。
   プログラムのchunk 0はエントリモジュールのトップレベルであり、
   関数リテラル・メソッド本体・コンストラクタはそれぞれchunkを1つ
   追加する。
4. **実行。** `vm::Exec::run(prog)`か
   `vm::run_modules_via_llvm(modules, …)`のどちらか — 後者は同じ
   プログラムをコンパイルして`vm::Lowering`に渡す。

`--vm-dump`は実行せずバイトコードを表示し（`vm::dump(prog)`）、
`--jit --emit-llvm`は変換されたIRを表示する。どちらも2つの
レーンが食い違ったときに最初に手を伸ばすツールである。

他のエントリポイントは、この4ステップの薄いバリエーションである:

| エントリ | コンパイルに使う | 実行先 | 備考 |
|---|---|---|---|
| `culebra prog.cul` | `compile_modules` | executor | 既定 |
| `culebra --jit prog.cul` | `compile_modules` | LLVM変換 (ORC) | `--jit-faststart`、`-O<n>`、`--emit-llvm` |
| `culebra build prog.cul` | `compile_modules` | LLVM変換 (オブジェクトファイル) | `libculebra_rt.a`とリンク |
| REPL（ファイルなしの`culebra`） | 入力ごとに`compile_repl_line` | executor | セッションcell、§8.1 |
| `culebra test` | ファイルごとに`compile_session_modules` | executor | §8.2 |
| `culebra test --doc` | ブロックごとに`compile_modules` | executorまたはLLVM変換 | ブロックごとに新しい`Runtime` |
| `culebra dap` | `Debug::Step`付き`compile_modules` | executor | §8.3 |
| `vm::Embed`（C++ホスト） | `compile_session_modules` | executor | §8.4 |
| Playground (wasm) | `compile_modules` | executor | §9 |

エンジン選択はリポジトリ内では明示的である: すべての`just`レシピと
CIワークフローは`CULEBRA_REQUIRE_EXPLICIT_ENGINE=1`を設定しており、
この下では既定エンジンを選ぶ起動はabortする（`main.cc`の
`require_explicit_engine`）。これによりテストレーンは自分が何を
測っているかを名指しせざるを得ず、既定の変更が黙って検査を別
エンジンに動かすことができなくなる。唯一の意図的な例外は
release-diffの検査（§10.3）で、そこでは既定そのものが対象である。

## 3. ランタイム層

`rt.h`は両消費者が立つ土台である。固定順で、値表現
（`rt/value.inc.h`）、決定的な`__drop__`のためのowned-resourceスタック
（`rt/owned.inc.h`）、文字列（`rt/string.inc.h`）、中核の`extern "C"`
ヘルパー（`rt/runtime.inc.h`）、固定レイアウトのビューとクラス構築
（`rt/fixed.inc.h`）、マルチメソッドdispatchとキーワード呼び出し機構
（`rt/dispatch.inc.h`）、イテレータプロトコル（`rt/iter.inc.h`）、参照
カウント実装（`rt/mem.inc.h`）、generatorがresumeの間に保持するフレーム
（`rt/gen.inc.h`、§5.7）をincludeする。どれもLLVMを名指しない。

### 3.1 値表現

値は16バイト: `JitValue { int64_t tag; int64_t data; }`。tagが
`int8`でなく`int64`なのはABI上の理由からである: `{i8, i64}`の戻り値
はCコンパイラとLLVMで異なる形に強制変換されるため、LLVM変換が生成
する呼び出しはヘルパーのCシグネチャと厳密に一致していなければ
ならない。

| tag | ペイロード |
|---|---|
| `TAG_NIL`、`TAG_BOOL`、`TAG_LONG`、`TAG_FLOAT` | 即値（Floatは`double`のビットパターン） |
| `TAG_STRING`、`TAG_STRINGVIEW` | インラインの長さヘッダ+バイト列へのポインタ。参照カウントされずコレクタがトレースする |
| `TAG_ARRAY`、`TAG_TUPLE`、`TAG_SET`、`TAG_OBJECT`、`TAG_FUNC`、`TAG_TENSOR` | 参照カウント付きヒープ構造体（`JitArray`、`JitObject`、`JitClosure`、…）へのポインタ |
| `TAG_UNFILLED`、`TAG_KWREST`、`TAG_NO_SELF` | 呼び出し規約で使うセンチネル（呼び手が省略したデフォルト付きパラメータ、`**rest`マーカー、「receiverなし」） |

参照カウント付き構造体はすべて`int64_t refcount`をoffset 0に持つので、
retainまたはreleaseはどちらのレーンが発行しても1回のメモリ操作で
済む。コレクタ自身のper-objectメタデータはオブジェクトの外側、
アドレスをキーとするレジストリに置かれる（§`memory.md` 6.3）。

VMが必要とするヒープオブジェクトはランタイムの既存のものである:

- `JitCell` — 値を1つ持つ参照カウント付きボックス。captureされた
  変数は1つのcellに住む（LuaのupvalueにあたるC形状）。cellは前方
  参照とREPLセッション束縛の表現でもある（§4.2、§8.1）。
- `JitClosure` — `fn_ptr` + `JitCell*`のcapture配列 + arity。
  executorが構築するクロージャは`fn_ptr`にVM trampolineを持ち、
  自分のchunkをパラメータのメタデータ経由で名指す（§6.1）。LLVM変換が
  構築するクロージャはそこにネイティブ関数を持つ。どちらも同じ*JitFn ABI*
  で呼ばれる: `void (JitValue* ret, JitClosure*, int8_t self_tag,
  int64_t self_data, int64_t n_args, JitValue* args)`。
- `Shape`付き`JitObject` — V8スタイルのhidden classと固定slot、
  プロパティサイトのインラインキャッシュ（`JitPropIC`）、非String
  キー用のany-keyサイドマップ。インスタンスは自分のクラスオブジェクト
  への`+1`を持つ（`JitObject::cls`）。読みサイトのICは、ヒットをインラインで2つの形で答える。1つは自分のslot、もう1つはprotoのslotである。後者はクラスインスタンスでメソッドを読むときに使う（データは自分のslot、メソッドは`proto`の先の共有metaにある）。protoのslotは（受け手のshape、protoのshape）の対としてキャッシュされ、ランタイムhelperのmiss経路が埋める。view（packed・Shared・
  SharedBuffer・FixedArray・BoundedArray）はランタイムがslotより先にアクセスに答える
  ので、そのshapeは専用のroot（`ShapeRegistry::view_root`）から伸ばす。
  Objectが温めた読みや書きのキャッシュがviewに一致することはない。
  書きサイトのIC
  （`JitPropSetIC`）は温まった更新を呼び出し1つ、`object_set_update`で
  済ませる。これはtransitionや拒否にはfalseを返し、サイトはそのとき
  `object_set_fast`を呼んでエラーを組み立てさせる。
  複合代入（`o.k op= v`、`Op::PropWr`）の読みの側は、読みサイトの自分の
  slotの枝を持つ。missは`prop_wr`が受け持つ。サイトのキャッシュを
  温めるのは、`prop_wr`が扱う普通のObjectだけである。
  isolateは同じコンパイル済みコードを走らせるので、これらのキャッシュを
  共有し、1つのサイトを同時に温めうる。そのためキャッシュのエントリは
  1語で、丸ごと書き丸ごと読む（下位48bitがShapeへのポインタ、その上に
  記録したslot）。読み手が、あるshapeと別のshapeのslotの組を見ることは
  ない。書きサイトのtransition先は2語目に置き、その親（`Shape::parent`）
  がエントリの守るshapeであるときだけ信用する。クラスの宣言フィールドの
  レイアウト（`Op::FieldsInit`）も同じく、行き先のshapeだけをキャッシュする。
  executorも同じキャッシュを持つ。プロパティを扱う命令（`PropVal`、
  `PropRaw`、`PropSet`、`PropWr`、`PropCo`、`MethGate`）は、`c`で
  `Chunk::PropSite`を指す。そこに名前と、書き込みが負う名前による検査
  （`prop_key_kind`）と、そのサイトの`JitPropIC`と`JitPropSetIC`がある。
  executorの腕はIRと同じことを同じ順に尋ね（`_ic_own_hit`、次に
  `_ic_proto_hit`。`object_set_update`、次に`object_set_fast`）、missは
  IRのmissと同じhelperに渡し、そこでキャッシュが温まる。温まった読み書きは
  shapeの比較1回で、shapeの名前を順に探さない。欄の多いインスタンスでは
  この探索が長く、90個目の欄の読み出しに約400 nsかかっていた。
- `JitArray`、`JitSet`、タプル、`JitTensor`。

オブジェクトはper-`Runtime`のスラブアロケータ（`rt/slab.h`）から
割り当てられる: サイズ別に分離され、moveせず、ロックしない —
なぜなら`Runtime`（ヒープ、名前空間キャッシュ、クラス・オーバー
ロードレジストリ、deferスタック、例外キャリアのスレッドローカルな
ルート）はisolateごとに1つだからである。2つのisolateが共有するのは
コードだけで他は何も共有しない（§3.4）。

### 3.2 ヘルパー

コンパイル済みコードとexecutorは`culebra_runtime_*`関数を通じて
言語の意味論に到達する: 算術・比較のdispatch（演算子オーバーロード
込み）、添字・プロパティアクセス、コンテナ構築、マルチメソッド
レジストリ、クラスmetaとインスタンス構築、キーワード引数の解決
（`JitParamMeta`）、イテレータプロトコル、`throw`/`try`の変換と
deferスタック、`__drop__`の解決。ヘルパーは自分が投げる診断 — kind、
メッセージ、どの位置を報告するかの方針 — を自分で持つので、両レーン
は同じ関数を呼ぶ結果として同じエラーを報告する。

マルチメソッドレジストリは必要なときだけ解決する。テーブルに
オーバーロードがちょうど1つしかないdispatcherは、それを
monomorphicショートカットとして記録し（`JitMultifnDispatcher`、
テーブル変更のたびに更新）、そのarityが受け付ける位置引数呼び出しは
直接それを呼ぶ。素の`fn name`がこれに当たる。候補が1つしかない選択の
ために型スコアリングとtrait走査を払っていた経路である。型注釈のある
オーバーロードでは、一度だけ解釈して覚えた注釈（`culebra::TypeAnnotation`）
で引数ごとのゲートを通す: 注釈が名指す組み込み型のタグと、クラス名・列挙型名は、
タグの検査とポインタの比較で決まる。それ以外（trait、`Enum.Variant`、
`Function`の下の呼び出せるインスタンスなど）はpicker自身のスコアで判定する。
ゲートが断った呼び出しはpickerに回るので、型の合わない呼び出しは本体の
TypeErrorではなく、これまでどおりpickerのDispatchErrorになる。本体の入口の
検査（`Op::ChkArg`、`Op::ChkTypeAt`）も`Chunk::type_sites`を通して同じ覚えた
注釈を読み、型付きfieldの書き込みも同じものを読む。

ヘルパーは渡される値について小さな所有権契約の集合（borrow、
consume-on-every-exit、transfer）に従う。`memory.md` §4.3が一覧に
している。ヘルパー自身のC++コードには2つのRAII形式が繰り返し現れる:
`JitOwnedVal`（すべての出口で解放される所有ずみ引数）と
`JitUnwindRelease`（ヘルパーがthrowしたときだけ解放する）。

呼び出しフレームが触るスレッドローカルな状態は、2つのオブジェクトに
まとめてある: `_jit_thread`（`rt/runtime.inc.h`）が呼び出しの発行する
ソース位置すべてと再帰深さを持ち、`_culebra_rt`（`shared.h`）が
このスレッドの現在の`Runtime`と既定`Runtime`のキャッシュを持つ。
これは整頓ではない。Mach-Oにはinitial-exec TLSモデルが無く、
ヘルパーが触る`thread_local`変数は1つごとにdyldの`_tlv_get_addr`
呼び出しを払う。そこで呼び出し位置の発行が触る変数は、12個の
スレッドローカルでなくこの2つのオブジェクトに置く。

それでもヘルパー1つにつき`_tlv_get_addr`が1回かかり、呼び出し1つでは4回
踏む: 呼び出し側の位置発行、呼ばれた側の再帰ガードのenterとleave、
owned stackのホットポインタである。コンパイルされたフレームは
エントリブロックで`_jit_thread`のアドレスを1度だけ取り
（`culebra_runtime_thread_state`、JIT側は`thread_state_ptr`）、残りは
そのポインタ経由で済ませる: 再帰ガードはload・上限との比較・storeで、
ヘルパーはthrowのためだけに残す（`RecursionError`はexecutorとバイト単位で
同じ）。位置発行はポインタを受け取る形（`culebra_runtime_set_call_site_at`、
`..._positions_at`）になり、`JitThreadState::owned`が現在の`Runtime`の
owned stackをキャッシュして、`RuntimeScope`の切り替えごとに捨てられ
（`RuntimeTls::on_switch`）、次のフレームの取得で解決し直される。
executorとランタイム自身からユーザーコードへの呼び戻しはポインタ無しの
形のままで、同じオブジェクトを自分で解決する。フレームあたりの参照は
4回でなく1回である。

### 3.3 標準ライブラリ

`stdlib/bindings.h`が標準ライブラリを束縛する。ネイティブ名前空間（`Math`、`IO`、`Random`、`FS`、`Net`、`Canvas`、…）は、実行時が名前で解決する名前空間ごとの`kNsRows_*`テーブルとして束縛する。名前空間単位にまとめてあるのは、AOTバイナリがソースの名指しした名前空間だけをlinkするためである（`ns_groups()`、`deployment.md` §4）。組み込みグローバル（`to_string`、`type_of`、`range`、…）は`kBuiltinFns`として束縛し、行ごとに別のシンボルにして、AOTバイナリが同じくソースの名指したものだけをlinkするようにしてある（`builtin_fns()`）。値型のメソッドはメソッドとして束縛する。プログラムは`install_jit_stdlib()`を1回呼んでこれを
インストールし、これが`install_extension`（`rt.h`）が登録する
`ExtensionHooks`を埋める — 同じ差し込み口をembedderが自分の名前空間
を追加するのにも使う（`deployment.md` §2）。フックはASTを一切運ば
ない: 拡張への呼び出しが何にemitされるかを決めるのはバイトコード
コンパイラなので、フックはbuildされているモジュールにヘルパーを
*宣言*するだけであり（`declare_runtime`、LLVMを必要とする唯一の
メンバ）、`is_builtin_var`に答えるだけである。

Culebraで書かれたstdlibモジュール（`Time`、`Regex`、`Path`、
`Vector`、assertionヘルパー群、…）は、
§2のpreamble差し込みを通じて、ユーザーコードと同じコンパイラで
ソースからコンパイルされる。

すべてのnativeが宣言するパラメータリスト — 名前・型・デフォルト・
keyword-onlyおよびrestマーカー・arity境界 — は1つの生成テーブル
`canon_sigs_table.h`であり、`canon_sigs.h`経由でコンパイラ（コンパイル
時チェックと`f.params`のintrospection用）、ランタイムのバインダー
（キーワード呼び出しと型付きパラメータエラー用）、AOTアーカイブが
読む。シグネチャの変更はこのテーブルを直接編集する。

### 3.4 isolate

`Isolate.spawn`、`Channel`、`Parallel`は`isolate_core.h`（channel
の本体、fan-in、worker pool、teardownのjoin — すべてエンジン
非依存で`SendNode`を語る）と`conc/sendable.h`（値シリアライザ）の
上に構築されている。クロージャはスレッド境界を、自分のコード参照
に位置ベースでコピーされたcaptureを添えて越える: 子は同じ順序で
cellを自分の`Runtime`上に再構築する。`mut`束縛をcaptureしている
クロージャは拒否される（`Chunk::mut_capture_names`がメッセージ用に
名前を運ぶ）。C++で書かれたクロージャが越えられるのは、portableの印
（`JIT_CLOSURE_PORTABLE`）が付いたときだけで、本体はプロセス共通、
captureはそのクロージャ専用の値なので、ほかのクロージャと同じように
コピーされる。derivedメソッド、`self`だけを読むハンドルのメソッド、
variantのコンストラクタ、束縛メソッドがそれで、
`tools/checks/check_portable_closure_door.sh`が印を付ける場所をそれらの
コンストラクタに限る。クロージャ、クラスオブジェクト、enumオブジェクト、
メタ、データの入れ物は、何度たどり着いても1通のメッセージの中で1つの
ノードで、自身をたどる前に番号を振られる（`JitSerCtx::first`）。ほかの
入れ物の要素として出会った、参照カウントが1の入れ物は、その入れ物を
通してしかたどり着かないので、番号を振らない（`first_data`）。Objectのノードは、それが何であるか
（クラスならメタ、enumなら宣言したvariantのメタ、インスタンスならメタと
連れて行くクラス）を中身より先に運ぶ。enumの場合、受け手はそれらのメタを
コピーに結び直す。これらはObjectを訪問済みと数える前にたどる。そのため、自分のクラスのインスタンスをstaticが持っていても、そのインスタンスは循環とは見なされず、その場では元のインスタンスを指す。受け手は、メタのメソッドがそのクラスを指すインスタンスに届く前に、クラスに印を付けておける。

## 4. 共有フロントエンド

これより前のパーサ、ローダ、書き換えは[`frontend.md`](frontend.ja.md)にあります。
この節はコンパイラが始まるところから書きます。

`FnAnalysis`（`fn_analysis.h`）は各関数のAST — モジュールトップ
レベルを含む — に対してコンパイルの前に走り、`FuncInfo`を生成する:

- **capture。** どの名前が外側の関数からcaptureされたものか
  （`free_vars`、ソースの位置順。メソッド呼び出し`v.name(...)`だけが
  名指すUFCS候補は`optional_free_vars`）、自分のlocalsのうちどれを
  ネストしたクロージャがcaptureするか（`captured_locals` — これが
  cellに昇格されるもの）。これらはスコープ規則の唯一の記述である
  `resolve.h`から導く: ある関数が読む名前の変数を別の関数が宣言して
  いれば、読む側からその宣言側の手前までの各関数の自由変数になり、
  宣言側がcaptureする（コンパイラ自身のlookupも§10.6で同じ解決に
  縛られている）。
- **EHとdeferのフラグ。** 本体が`try`かdeferを持つスコープを含む
  か（`has_eh`）、任意の深さでdeferを含むか（`has_any_defer`。これが
  `return`/`break`/`continue`に保留中のdeferを実行させる）、defer
  を持つスコープと`try`領域（`scope_has_defer`、
  `try_region_has_defer`）。
- **本体自身の名前。** 装飾なしの`fn name`や`let name = fn …`
  リテラルは自分自身の名前をプロローグで束縛されるlocalとして見る
  （`own_name`、`own_name_source`）。宣言スコープのcellをcapture
  するのではない — captureしてしまうと参照カウントの環（cell →
  closure → body → cell）が閉じてしまい、tracing backstopでしか
  回収できなくなるからである。
- `uses_fn`、`uses_args`: `fn`再帰ハンドルやoverflow引数Arrayが
  読まれることがあるかどうか。それらに一度も言及しないフレームが
  何も払わずに済むようにする。

この解析は`is_builtin_var`という1つの述語で注入されており、stdlib
機構から独立している。shadowingは同じ解決結果の上で
`lint::scope_diagnostics`がチェックし、`culebra lint`と単一のソースを共有する。

### 4.1 宣言の意味論

宣言はそれが*実行される*時点から効力を持つのであって、文リスト全体
にわたって効くのではない。コンパイラはこれをcellと実行時の
mutabilityビットでモデル化する:

- 文リストのすべての`fn name`、そして後のクロージャが宣言される
  前にcaptureするすべての`let`は、スコープ入口で**事前宣言**され、
  unboundセンチネルを保持する所有cellになる。リストの前の方で
  構築されたクロージャは本物のcellをcaptureする（相互再帰が動く）。
  宣言文が走る前の読み取りは`UnboundErr`（遅延cellの読み取り
  ガード）経由で`NameError`を送出する。
- `if` / `cond` / `?:`の各腕はブロックとしてコンパイルされる
  （`compile_block_into`）。腕は独自のスコープと独自の`defer`スコープを
  持ち、腕が宣言した名前は腕の終わりで消える。スキップされうる式の中の
  宣言だけが条件付きの事前宣言として残る: `if` / `cond`の後ろのテスト、
  短絡評価がスキップするオペランド（`c && (let h = f())`）、`?.`以降の
  チェーンの残り、`??=`の右辺である。このときどの宣言が走ったかは
  この呼び出しの事実である: コンパイラは各宣言の`mut`をその隣のslotに
  記録し（`Binding::mut_slot`）、bareな書き込みはそれを参照する。この
  bindingがcellになるのはクロージャがその名前をcaptureするときだけで、
  それ以外は同じセンチネルを保持する素のslotになる。LLVM変換はheapからの
  loadでなく値そのものを見るので、そのタグは他のローカルと同じように
  畳まれる。
- 宣言はborrowされたcaptureを通して書き込むことは決してない:
  `fn () { let sh = sh + 1 }`は外側の`sh`を代入するのではなく
  shadowする。cellを所有していることが両者を区別する。
- captureされたループ変数はイテレーションごとに新しいcellを得る。

### 4.2 関数の外にある名前

bareなstdlibグローバル（`println`、`to_string`、…）は`NsGet`に
コンパイルされる。これは名前を`culebra_runtime_namespace_get`経由で
`Runtime`ごとに解決し、ふつうの関数値を返す — したがって直接呼び出し
と値経由の呼び出し（`let f = to_string; f()`）は1つのコードパスと
1組の診断を共有する。字句上の束縛は依然として組み込みをshadowする。
stdlibグローバル名へのbareな代入は`ImmutableError`である。

## 5. バイトコード

### 5.1 形式

1命令は固定幅である: `Op`と4つの`int32`オペランド（`Insn { Op op;
int32_t a, b, c, d; }`）。レジスタはフレームのslotであり、それぞれ
`JitValue`である。chunkは必要な数を宣言する（`num_slots`、最大
`kMaxSlots` = 8192。依存するモジュールもすべてその中で走るトップ
レベルのchunk 0は`kMaxTopSlots` = 32768 — これはexecutorのフレームが
使う機械スタック量の上限であって、形式自体の上限ではない）。シリアライズは存在しない:
バイトコードはコンパイラと2つの消費者の間のインメモリ契約であり、
どのコミットでも自由に変えてよい。

`VmProgram`は`Chunk`の配列である（chunk 0がトップレベル。関数
リテラルは生成順に予約されるので、ネストしたリテラルは自由に
入り組める）。加えてキーワード解決器が読むchunkごとの
`JitParamMeta`（`param_metas`）と、executorが準備した後に、chunk
ごとに自分のクロージャが指す1つの`VmFnDesc`を持つ。

`Chunk`は`code`の他に以下を運ぶ:

| フィールド | 用途 |
|---|---|
| `consts`、`str_arena` | スカラー値と、ヘルパーがヒープ文字列と同様に読めるようランタイムの文字列形式でレイアウトされた文字列定数 |
| `positions` | run-lengthのサイドテーブル`insn → (line, col)`。エラーパスがこれを読むので、位置は手作業で運ぶのでなく構造的である |
| `slot_names`、`slot_debug` | デバッグテーブル: 常に持つslotごとの名前と、デバッグセッション向けにコンパイルされたときのbindingごとの生存区間（`SlotDebug`） |
| `arity`、`required`、`param_names/types/has_default/mut`、`kwargs_rest_idx`、`first_kw_only_idx`、`cb_min/cb_max`、`variadic`、`return_type`、`multifn_name` | シグネチャ: 呼び手が束縛の根拠にするもの、`f.params`が報告するもの |
| `self_slot`、`fn_slot`、`fn_bound_slot`、`is_getter`、`forwards_args`、`counts_frame` | フレームの形: receiverと`fn`ハンドルの置き場所、getter本体か合成コンストラクタthunkかどうか |
| `capture_src_slots`、`mut_capture_names` | capture list: 各自由変数について、生成側フレームでそのcellを保持するslot |
| `slot_rank`、`slot_cell_rank` | 宣言順（release ladderは新しい方から歩く）と、各slotがいつcellになったか — インデックスは初めは一時値で、後にcaptureされた束縛のcellになることがある |
| `cleanups`、`temp_points`/`temp_slots`、`defer_mark_slot`、`owned_depths` | unwindテーブル（§5.5） |
| `call_argpos`、`kwcalls`、`arity_checks`、`name_tables` | 呼び出しごとの引数位置、キーワード呼び出しのレイアウト、組み込みのarity腕、クラスのメソッド名テーブル |
| `call_names` | メソッド呼び出しごとに、呼び先を読むのに使ったメンバー名。存在しないメソッド（メンバーは`nil`として読める）の呼び出しは、これで名前を伝える |
| `call_targets` | 呼び出し命令ごとに、その呼び先が解決された唯一の関数chunk、そのchunkがレジスタの値とどう対応するか（`Chunk::Reach`）、そして呼び先をcellから直接読むかどうか（§5.3） |

### 5.2 命令列の中の所有権

参照カウントは明示的である: コンパイラが`MoveRetain`と`Release`を
emitし、消費者はそれを実行するだけである。値移動を担う5つのop —
`LoadConst`（生コピー。定数は参照カウントされない）、`Move`（生
コピー）、`MoveRetain`（自分の`+1`を持つコピー、つまりborrow）、
`Take`（転送: sourceがnilになる）、`Release` — が語彙を作る。
すべての式は結果レジスタに`+1`を残し、文の一時値は文末のsweepで解放される。

**borrowオペランド契約**がthrowを支配する: 演算子やヘルパーは
オペランドをborrowするので、throwしたときすべてのレジスタは依然
フレームが所有しており、unwindテーブル（§5.5）が唯一の解放者に
なる。これがthrowパスの後始末をサイト単位の判断ではなくテーブル
の巡回にしている理由である。

captureされた変数は6つのop — `CellNew`、`CellGet`、`CellSet`、
`CellRelease`、`BindCapture`、`ImmutErr` — を通じてcellに住むので、
共有される可変状態の参照カウントは命令列の中で可視のままである。
`MakeClosure`は呼び先chunkの`capture_src_slots`から新しいクロージャ
のcaptureを埋める。

### 5.2.1 コンパイラが死んでいると証明したbookkeeping

上記のbookkeepingは無条件に発行される。どのスコープも抜け際にslotへ`Release`を出し、借用のコピーには必ずretainを付け、どのスコープにもmark/exitの対を出す。コンパイラは1回の前方passで発行するので、あるslotが`Long`以外を一度も持たないことも、あるスコープがdrop可能なリソースを一度も登録しないことも、その時点ではまだ知り得ないからである。`compile_unit`は1回だけコンパイルし、その後2つの静的解析が
不要と証明したものを不動点まで削除する: 1つの命令を削除すると別の命令が
証明可能に死ぬことがある（解析が「生きている」と仮定するしかなかった
slotの最後の読みだったと判明する`Release`のように）。どちらの解析も
1つのchunkだけを読むので、chunkごとに不動点まで回し、あるラウンドで
何も変わらなかったchunkは再び走査しない。どちらの解析も
安全側に倒れる — モデル化していないopや分岐は、削除されずにその領域の
bookkeepingを保持させる側に回る — ので、見落としはパフォーマンスの
損にしかならず、正しさを損なうことはない。

**参照カウントの削除**（`plan_rc_elision`）はchunkごとの前方データフロー
で、各slotが持ちうる値の種類を追う。種類は6つ（`Nil`、`Bool`、`Long`、
`Float`、Stringのように参照カウントされないほかの値、参照カウントされる
値）の集合で、種類ごとに1枚のビットマップの平面を持つので、合流は語ごとの
ORのままである。これで、`MoveRetain`がコピー元にするslotがそこで参照
カウント型を持ちうるか（以下の`NonRc`は持ちえないことを指す）、`Release`
が指すslotがヒープの値を持ちうるかを判定する。Stringは参照カウントされ
ないが、slotが持つあいだはコレクタが回収できないからである。フレームが
戻るときの解放の並びと、次の命令がそのslotに別の値を入れるところでは、
参照カウントされる値だけが`Release`を残す。`LoadConst`はその定数の種類を与え、算術は
被演算子の種類が許すものを与える: Long同士ならLong、Floatと数ならFloat、
参照カウントされない値同士なら同じくそうでない値、参照カウントされる
被演算子があれば何でも（その`__op__`が走る）。すべてexecutor自身の
switchから読み取ったもので、モデル化していないもの（コンテナ操作、…）は
すべてのslotを何でもありにする。各opが何をするかは`kOpEffects`の
1行で、`Op`のenumの隣に置き、その順序とコンパイル時に照合するので、行の
ないopはない: 制御がどこへ行くか、書き込み先に何を残すか、どのレジスタを
読むか、そしてほかのpassが問う3つの事実（結果を別の先へ書かせてよい、
プログラムのコードを走らせうる、`c`がプロパティのサイトを指す）。executor
のswitchから効果を読み取っていないopは保守的な行（Clobberと`kReadsAll`）
を持つ。削除の転送関数・生存解析・辺、coalescing、版の継ぎ合わせの純粋性
検査（§5.3.6）、JITのloweringのブロックの先頭は、それぞれがopの一覧を
持たずに、この表を読む。

呼び出しも未モデルのまま放置せずモデル化してあり、重要なのは戻り値でなく引数の側である。
`Call a, b, c, d`が呼び手のフレームに書くのはちょうど2箇所である:
戻り値が`a`に入り（呼び先が返したものなので`Unknown`）、引数の並び
`c … c+d-1`は**nilにされる** — 呼び先が引数それぞれの`+1`を持って
いったので、呼び手のslotは抜けるときに空になる。戻るときもthrowのときも同じ
である（ループが入ったフレームでは`pop_inline`、ほかの呼び出しでは
`Drain`）。`CallM`は1slot幅が広く、
レシーバが引数の手前の`c`に座る。フレームの他は何も動かない — 呼び先は
自分のレジスタで走る — ので、呼び出しがすべてのslotを引き上げる必要は
もう無い。呼び出しの周りのbookkeepingが落とせるようになったのはこれが
理由である: 引数のslotは呼び出しから証明可能に`NonRc`で出てきて、その
前後の定数は持っていた状態をそのまま保つ。`fib`のchunkは`Release`が
10本から4本になり、残る4本は残るべきもの（各呼び出しの戻り値、
`MfSelf`のハンドル、パラメータ）である。

getter、setter、dunderも自分のフレームで走るので、プロパティの読み、
フィールドへの格納、版のガードが動かすのは自分の書き込み先だけである。
コンパイラが型を付けたフィールド（`PropVal`の`d`）はスカラーとして読む。
検査を通った場所では状態が絞られる: exactな注釈（`TypeAnnotation::exact`）
に対する`ChkTypeAt`や`ChkArg`の後ではslotは注釈の種類だけを持ち、
その手前にある`JumpIfTag`のゲートが飛んだ辺ではそのタグの種類を、
`ArgTag`の後ではそのタグの集合の種類を持つ。入口で何でもありうるのは
引数、レシーバ、関数自身のslotだけで、ほかのslotはどちらのレーンでも
nilで始まる。これにより、フィールドのrunに対する文（§5.3.6）は、runと
Floatの引数で計算するとき、最初の版にrefcountの命令を1つも残さない
（`tests/resolve_shape_test.sh`）。

**型付きの算術。** 同じ状態から、算術の演算子の被演算子が両方Floatか
両方Longかも分かる: 検査を通った型付きの引数、リテラル、flatな`@value`の
runのフィールド（`ValueUnbox`の`d`が`Chunk::value_unbox_tags`で各
フィールドのタグを指す。宣言のflatな配置がそれしか許さない）、それに
前の型付きの結果である。そうした演算子は型付きのop（`AddF` … `NegF`、
`AddL` … `NegL`）に付け替えられ、汎用のopの数値の腕だけを、周りに何も
付けずに走らせる: executorはタグの判定を飛ばし、loweringは汎用のopが
7ブロックほどのdispatchを出すところに、その腕だけを出す。腕は各レーンに
1つずつで（executorは`Exec::dispatch`の`long_arith`と`float_arith`、JITは
`emit_long_arith`と`emit_float_arith`）、汎用のopと共有するので、結果、
Longの折り返し、0で割ったときのエラーとその位置は汎用のopそのものに
なる（`tests/test_typed_arith.cul`）。LongとFloatの組は汎用のままにする。
その腕は変換を伴うからである。フィールドのrunに対する文では、これが
最初の版の算術にあたる: 剛体の1ステップでは、JITが起動時にコンパイル
する関数が4692ブロックから3394ブロックになった。

`MoveRetain`のretainを落とす（ただの`Move`が残る）には前方passだけで
足りるが、
`Release`を落とすには後方向のliveness解析がもう1本要る。`Release`は
破壊的（slotをnilにする）で、後続のコードがそのnilに依存しているから
だ — 外側のスコープのladderとthrowパスのunwindは、内側の段が既に
空にしていたおかげで同じ範囲を二重解放せずに済んでおり、`for`-in
カーソルのslotは次の世代がそれを生きたiteratorとして読んでしまわない
よう、古い値を引き継いではならない（`ForSlot`、§5.5）。liveness解析
はまさにそこが問題になるslot（カーソルの12-slot全域、スコープのdefer
mark、handlerのcaught slot）をどこでもliveに固定する。ふつうのslot
はthrowパスに何も借りがない — 非参照カウント値をそこでreleaseするのは
既にno-opだからだ。同じ理由で、前方passが`NonRc`と証明したslotの
`Release`は、liveness解析では何も読まない。そこにある値がnilでもそう
でなくても何もしないので、前の`Release`のnilを生かしておくことはない。
読みとして数えていたときは、文ごとに使い回すslotの`Release`が次の文の
ものが消えるのを待ち、不動点に文の数だけラウンドがかかっていた。
livenessのワークリストは最後のpcから先に渡す。livenessは後ろ向きに
流れるからだ。先頭から渡していたときは、各pcがその下で変化が起きる
たびに再び走査され、トップレベル関数n個のモジュールchunk（slotがn個、
pcが約6n個）はnビットの集合をO(n²)回走査していた。n=4000で、
2.4秒の起動のうち2.1秒がこれだった。

**owned stackの削除**（`owned_plan_for_chunk`）は`OwnedMark`/
`OwnedExit`の対（§5.5、`memory.md`の「owned stack」節）を狙う: ネストした
スコープの対（frame自身の対＝深さ0は対象外 — throwパスは
`marks[owned_frame_depth]`を直接読むので、その`OwnedMark`を消すと
その読みはslotが最後に持っていた値を見ることになる）は、`OwnedMark`
から同じ深さの最初の`OwnedExit`までの区間が次の2つを満たすときに
死んでいる。drop可能なオブジェクトを登録しうるもの（インスタンス構築、
`__drop__`を束縛するプロパティ書き込み（`fixed.inc.h`の
`_jit_owned_bind_drop`呼び出し箇所）、呼び出し。呼び先はこの対だけが
dropできる循環を返しうる）が一切ないこと。そしてその`OwnedExit`以外に
出口がないこと、つまり区間内の分岐が前方へ飛ぶジャンプとテストだけで、
飛び先がその`OwnedExit`を越えないこと。throwパスはframeのmarkだけを解決する
ので、ネストした対は同期パス限定の最適化であり、unwindからは見えない。
このチェックは単純な逐次スキャンでCFG走査ではない: この形の区間の命令は
すべてスキャンが見た命令である。計算だけの`if`の腕はこれで対を失う
（`acc += i`はin-placeの結果かどうかをテストする）。区間内のループや
`OwnedExit`を迂回する分岐があれば対は残る。中に`if`があるループ本体は
最初のラウンドでは保守的なままだが、不動点反復がその大半を取り戻す:
削除可能だった内側の対が削除されると、
かつてネストしていた本体は次のラウンドではフラットなコードとして
読まれ、それを囲む外側の対も削除可能になり得る。

**行き先の合体**が3つ目で、これは参照カウントの話ではない: `Take`の
3分の2は`<producer> X ; Take Y, X`の後半である — 式がコンパイラの
用意した一時スロットへ計算し、その次の命令がそれを値の本来の居場所へ
移すだけ、という形だ。producerが直接`Y`へ書けばよい。変わるのは以降
`X`が何を持つかで、`Take`ならそこをnilにするところ、producerは触ら
ないので以前の値を持ったままになる。その両面とも押さえてある —
liveness解析が「誰も読まない」と言い、かつ古い値が解放されることも
ない（producerは`X`を解放せずに上書きしていたのだから、そこに生きた
値があれば元のコードの時点で漏れていた）。`Take`に飛び込むjumpは
producerを経ずに到達するので、jump先は決して候補にしない。

**転送になる借用**が4つ目。`MoveRetain X, Y`の直後に`Release Y`が続く
ときは、コピーの`+1`と解放の`-1`が打ち消し合う（その間に値が最後の参照に
なることはないので`__drop__`は走らない）ので、2命令をまとめて1つの
`Take X, Y`にする。`Y`は`Release`のときと同じくnilになる。関数が引数を
そのまま返すときの形がこれである。

**梯子の融合**が5つ目で、上の4つと違って何も証明しない — データフロー
ではなくコードの形の話なので、他の4つが不動点に達した後に1度だけ走る。
スコープを解放するのはコンパイラが既に一括で下した1つの判断であり、その
段ごとに1命令を使うことが`Release`をbytecodeの30%に押し上げていた。
連続する`Release`は、同じスロットを同じ順で並べた1つの`ReleaseMany`に
なる。スロットは`Chunk::release_slots`に端から端まで並べる（サイトごとの
配列ではなくchunkに1本: 梯子はたいてい2段か3段で、その長さでは2段目の
間接参照が融合で浮いたディスパッチより高くつく）。梯子は途中から入れない
ので、jumpの飛び先、およびcleanupのstart・end・handlerにあたるpcで連続を
打ち切る — unwindが走らせる梯子を選ぶのがこの範囲だからである。参照
カウントと所有スタックの解析にはこの新しいopcodeの腕が要らない:
`kOpEffects`の行と所有スタックの解析の`default`は、どちらも全クロバー・
全読みという安全側なので、両者が主張する事後条件はより慎重になるだけで
ある。

命令の削除や書き換えは完成した`Chunk`への1回のpassであって、2回目の
発行ではない: pcを持つ8つの表（`code`のjumpオペランド、`positions`、
`cleanups`、`slot_debug`、`temp_points`、`call_argpos`、`call_names`、
密な`call_targets`）は1つの`pc → pc'`写像とともに移動する。これが閉じて
いるのは、bytecodeが一切シリアライズされない（§5.1）からで、pcには
このコンパイルの外に読み手がいない。`while i < n { i = i + 1 }`は
これによってループ1反復あたり13命令から8命令へ減る: 3本の`Release`
（このループはLongしか運ばない）と、ループ本体の`OwnedMark`/
`OwnedExit`の対（中でdrop可能なオブジェクトを何も構築しない）である。
testsと言語front endを合わせたコーパス全体では、4つのpassが
1,684,313命令を1,608,765命令にする。5つ目はその残りをさらに25%削る —
解放の梯子は2段か3段で、ほとんどのスコープの終わりに1本ある。

### 5.3 opcodeのファミリー

161個のopcodeを分類すると:

| ファミリー | op | 備考 |
|---|---|---|
| 値 | `LoadConst` `Move` `MoveRetain` `Take` `Release` `ReleaseMany` `ValueBox` `PropPeek` `DeclMatch` `ValueUnbox` `ValueStore` | §5.2。`ReleaseMany`はshape passが発行する、融合された解放の梯子（§5.2.1）。`ValueBox`はunboxされた`@value`の連なりをrebox（§5.3.4）。残りの4つは、フィールドの値をrunとして読み書きする（§5.3.6） |
| 算術・ビット演算・比較 | `Neg` `Not` `Add` … `Pow` `MatMul` `BitAnd` … `UShr` `BitNot` `Eq` … `Ge` `JumpIfSame` | それぞれ1回のランタイムdispatch。算術と比較のopは両Long・両数値の腕をまずinlineで決める（`Neg`はLongとFloatの腕）。算術opの`d=1`は複合代入のin-place Tensorステップを示す |
| 型付きの算術 | `AddF` `SubF` `MulF` `DivF` `ModF` `NegF` `AddL` `SubL` `MulL` `DivL` `ModL` `NegL` | コンパイラは出さない。§5.2.1の解析が、Float同士かLong同士の`Add` … `Neg`を付け替える。汎用のopの数値の腕だけ |
| コンテナ | `ArrayNew/Append/Push/Extend/Resize` `TupleNew/Push/FromArray` `ObjectNew/NewShaped/Set/SetAny/Merge` `SlotInit` `RangeNew` `ChkLong` `ChkNum` | コンテナは要素の`+1`を吸収する。`SlotInit`はShapeを事前構築したリテラル向けの、スロット番号による`ObjectSet`（§5.3.5） |
| アクセス | `Index` `IndexWr` `IndexCo` `IndexSet` `PropSet` `PropWr` `PropCo` `PropVal` `PropRaw` `HasProp` `UfcsTakes` `NsWrChk` `NilChk` | 添字とプロパティアクセスの読み/書き/coalescing-write形。`PropVal`はgetterを呼ぶこともある素のプロパティ読み取り |
| 呼び出し | `Call` `CallM` `CallKw` `Ret` `RecEnter` `RecLeave` `ModuleEnter` `ArgsRest` `KwRest` `JumpIfFilled` `ChkArg` `ChkTypeAt` `PosSnap` `BoundPos` `ArgTag` | JitFn ABI。`ArgTag`はパラメータのentry checkが確定させたtagを記録する（§5.4）。`CallM`はreceiver上のメソッド（ユーザー定義または組み込み）を解決する。`RecEnter`はパラメータが束縛された後、フレームを再帰上限に対してカウントし、エラーのtraceが見せるフレームを始める（§6.2）。`ModuleEnter`はchunk 0がこの後トップレベルを走らせるモジュールをtraceのために示し、コードを走らせない |
| 組み込みメソッド | `MethGate` `ChkParam` `BMeth` `BArity` `CbType` `ArityChk` `BareMethChk` | §5.4 |
| クロージャと名前 | `MakeClosure` `CellNew` `CellGet` `CellSet` `CellRelease` `BindCapture` `ImmutErr` `UnboundErr` `NsGet` `LazyNsReg` `FnHandle` `ModReg` `ModGet` | §4.1、§4.2。`ModReg`/`ModGet`はモジュールのexportオブジェクトを公開/読み取る |
| 関数とクラス | `MultifnReg` `MfSelf` `ClsSelf` `ClassMeta` `ClassObj` `MakeInst` `FieldsInit` `FieldInit` `BindStatic` `SelfMerge` `DeriveFn` `RegPack` `EnumVariant` `TraitReg` `TraitDefault` `TraitReset` `ClsParamsChk` `ClsParamsWalk` `WkErr` | `MultifnReg`はランタイムのarity-dispatchレジストリに本体を登録する。クラス宣言はmetaを構築しメンバを登録する |
| パターン | `TypeMatch` `SeqChk` `SeqGet` `SeqRest` `ObjGet` `ObjPlain` `ObjRest` `DestrErr` `JumpIfTag` | `match`の腕とdestructuring。テストが失敗すると次の腕へジャンプし、その時点で何も生きていない。値が読まれないdestructuringの文で、右辺が左辺と同じ数の要素を持つリテラル、左辺が名前（`_`を除く）か代入先だけのもの（`(a, b) = (b, a)`）は、これらを使わない。リテラルの要素をそのまま左辺へ書き、Tupleを作らない |
| 制御フロー | `Jump` `JumpIfFalse` `JumpIfTrue` `JumpIfNil` `JumpIfNotNil` `Halt` | `JumpIfFalse`は共有のtruthiness変換を運ぶ（非Bool条件はTypeError） |
| ループ | `ForPrep` `ForLoop` `ForOpen` `ForNext` `ForDispose` `Safepoint` | Long範囲の数え上げ`for`は融合されたペア（sinkの`for _ in 0..n`も含む）。それ以外は12個のslotからなるカーソル（`ForSlot`）でプロトコルを歩く |
| 例外とdefer | `Throw` `Rethrow` `CaughtPos` `RaiseErr` `DeferMark` `DeferPush` `DeferRunTo` `OwnedMark` `OwnedExit` `DropSuppress` `Drop` `DropChk` | §5.5。`OwnedMark`/`OwnedExit`は決定的`__drop__`のためowned-resourceスタック上でスコープを括る |
| 文字列と出力 | `Fmt` `StrCat` `Disp` `Println` `SetOpPos` | 補間、および`println(<引数1個>)`のpeephole |
| namespace関数 | `NsCall` `ToFloat` | 直接の`Math.f(args)` / `to_float(x)`はresolverもclosureも経ずにhelperへ届く（§5.4） |
| セッションとデバッグ | `ReplCell` `ReplBind` `DbgStmt` | §8.1、§8.3 |
| generatorとeffectの本体のフレーム | `GenStart` `Yield` | §5.7、§5.8 |

**コンパイラが名指しできる呼び先。** その文リストが1度だけ宣言する
`let name = fn …`は、その関数リテラルに束縛されたままである:
`mut`を取らず、再代入もできず、変えうるものは同じスコープでの同名の
2度目の宣言だけである。コンパイラはこれを`Binding::Known`として追跡する
— chunk、そこへの到達のしかた、答えを繋ぎ止めるcell、そして（後述）その
名前への`.new`が入るコンストラクタを、1つのレコードにまとめたものである。
captureはこれを引き継ぐ。borrowするcellはその束縛が所有する当のcellだから
であり、後の宣言がそのcellを書き換えたときは、それを通して解決済みの
呼び出しサイトを取り消す。呼び出し命令ごとの答えは`call_targets`に記録する。

同じレコードは、リテラルから1度だけ書かれた`let`が持つスカラーも運ぶ
（`Known::constant`）。そうした名前をcell越しに読む — captureされた
`DT = 0.016` — と、読みはその定数そのものになり、`CellGet`があった場所に
`LoadConst`が置かれる: どちらのエンジンもcellを辿らず、タグがコードの中に
あるので、LLVM変換のSCCPが下流の算術・比較のdispatchを畳める。plainな
slotにはこの事実は要らない — LLVM変換はそこに何が格納されたかを既に見て
いる。取り消しも同じ1つである: 再宣言は、畳まれた読みをそれが代わりを
務めていたcellの読みへ書き戻す（`const_sites_by_cell`）。
静的なのはコードだけである: closure自体は
レジスタに乗ったままで、そのcaptureは呼び手のものだからだ。両consumer
は同じ3つを飛ばす — 2つのcold probeを伴う`TAG_FUNC`の確認、
`check_pos_count_cls`の背後にあるパラメータmetaの引き当て（上限は
呼び先chunkのもの、位置引数の個数はサイトのものなので、答えは
コンパイル時に出る）、そして`fn_ptr`の間接である。executorは名指し
されたchunkに入り、LLVM変換はそのchunkの関数への直接
callを出す。

この形に実行時のフォールバックは無い: サイトは渡された値を検査しない。
それを検査するのはexecutorの解決済み腕にある`assert`で、実際に現れた
closureと突き合わせる。つまりassertレーン（§10、`just test-assert`と
CIのlinux-assertジョブ）が予測をarmedにしたままスイープ全体を回し、
releaseビルドは何も払わない。

`Chunk::Reach`は、解決済みサイトが3つの形のどれであるかを表す。3つはフラグ
ではなく択一である: `Direct`が今述べた形、`Mono`と`Guarded`が以下の2つ。
それぞれが実行時に問う質問は高々1つなので、executorはそれを1箇所で問い
（`resolved_entry`、`Call`と`CallM`が共有する）、LLVM変換は質問を持つ形に
共通のダイヤモンドを1つ出す。

**`fn name`の場合。** `fn name`が束縛するのはclosureではなくdispatcher
であり、overloadはランタイムのregistryの中にあるので、body自体は呼び出し
サイトから辿れない。それでも辿れる形が1つある — その文リストがちょうど
1度だけ宣言する名前である。dispatcherのテーブルに追記するのは同じスコープ
での2度目の宣言だけ（`MultifnReg`の`into`オペランド）なので、この形の
テーブルはdispatcherが生きている限りエントリを1つ持ち続け、そのエントリは
dispatchが選びうる唯一のメソッドである。コンパイラはこれを`Known::chunk`＋
`via_mono`として記録し、サイトには`Reach::Mono`の印を付ける。注釈のある
パラメータがあれば`Reach::MonoGated`で、そのサイトはdispatcherのゲートが
通す引数（`culebra_runtime_mono_admits`）のときだけbodyに入り、それ以外は
dispatcherを呼ぶので、型の合わない呼び出しはこれまでどおりpickerの
`DispatchError`になる。dispatcherはそのbodyを2つ目のcapture
cellに持ち、テーブルが書き換わるたびにこのcellも書き換わる。解決済み
サイトはこのcellを読み（ロード3段で、registryは引かない）、bodyをフレームの
closureとして、名指しされたchunkに入る。記録するのは唯一のoverloadが
受け付ける引数個数だけなので、それ以外の個数は今までどおりdispatcherに
届き、その`DispatchError`になる。body自身の名前も同じ扱いである:
`MfSelf`はこのbodyが登録されたdispatcherを返すので、素朴な再帰が直接
callになるのはこれによる。

この形が問うのは、そのcellがまだbodyを持っているかである。payloadが
nullなら、そのサイトが元々取っていた動的な腕に落ちる。上のassertはこの腕も
見ている: 渡されるのはdispatcherが導いたbodyそのものだからである。

**クラス名の後ろのコンストラクタ。** `C.new(args)`はpostfix連鎖の中で解決
できる唯一の一歩である: コンストラクタは頭そのものではなくクラスオブジェクト
を経由して届くので、`head_callee`はこれを一度も見ない。クラス宣言はその名前を
同じ「ちょうど1度だけ書かれる」規則で束縛するので、`Known::ctor`は新しい根拠を
要さずその論証を引き継ぎ、同じcellに繋ぎ止められ、同じ取り消しで消える。
実行時に答えが動きうる場合は付与しない — overload集合はコンストラクタを
chunkではなくdispatcherにするし、コンパイル時マーカー以外のデコレータは
クラスでないものを返しうる。

メンバの中では、クラス名は**レシーバ**から読まれる（`ClsSelf`）ので、chunkは
分かっていても値は実行時の問いである: メソッド値が別のオブジェクトへ移されて
いれば、同じ名前が別のクラスに解決されうる。そうしたサイトは`Reach::Guarded`
になる — chunkは保ったまま、入る前に「この呼び先は本当にそのchunkのclosureか」
を問う。executorは`call_target_holds`（上のassertが使う述語そのもの）で問い、
LLVM変換はclosureの`fn_ptr`をターゲットが名指しする関数と比較する。外れれば
元々取っていた動的な腕へ落ちる。宣言スコープ由来やcapture由来のクラス名は
ガード無しの答えのままである。

**呼び先の借用。** 呼び出しは呼び先を借用する: 呼び手の`+1`が呼び先に
渡ることは、どの腕でもどのレーンでも無い。だから、呼び出しの最中に
値が変わりえないとコンパイラが既に知っている名前なら、呼び先には
レジスタすら要らない。これが`call_targets`の運ぶ3つ目の事実である:
`b`オペランドが指すのは**cell**で、呼び先はその中の値である。読みの
retainと、それに対応する文末の`Release`が両方消え、executorからは
命令が1つ丸ごと消える — そのサイトは`Call`だけになる。この印は
サイトのchunkが解決されたかどうかとは独立に同じ行に乗る: 呼び先を
どこから読むかは命令自身の事実であって、届くコードの事実ではないので、
chunkを取り消す再宣言もこのビットには触らない。

借用が健全である理由は2つあり、どちらも値ではなくcellの性質である。
呼び出しの最中にcellを書く者がいないこと: その束縛は`mut`を取らず、
条件付きでもsession cellでもないので、書き手は宣言だけになる。そして
宣言はこのフレームの文であり、そのフレームは呼び出しの中で止まって
いる。もう1つは、呼び出しの最中にcellが解放されないこと: cellを解放
するのはslotを所有するフレームのladderで、それが同じこのフレームだ
からである。**capture**は前者を満たすが後者を満たさない — cellは
走っているclosureのもので、そのclosureが呼び出しより長生きするとは
サイトのどこにも書かれていない — ので、捕獲された名前は従来どおり
コピーする。判定が`is_cell`ではなく`slot_cell_`なのはこのためである。
`Exec::BorrowWitness`がassertレーン（§10.2）でこの主張を検査する:
呼び出しが終わった時点でcellが同じ値を持っていること、throw経路も
含めて。

呼び手から`+1`を受け取っていないFunctionをランタイムが呼ぶ所でも、
同じ規則が効く。名前や約束事で引いたメソッド（演算子の`__add__`、
`__str__`、`hash`、呼べるインスタンスの`__call__`、`for`の`iter`・
`next`・`dispose`）と、利用者の入れ物から見つけたコールバックである。
2つの条件を両方満たすのはクラスのmetaだけで、そのメソッドは宣言の後で
変わらず、インスタンスがmetaを生かしている。インスタンス自身の欄は1つ目を
満たさない（メソッドがその欄に代入できる）。traitの既定の表も同じで、
traitを宣言し直すと持っていた本体を手放す。そこで引く関数は
`JitHeldMethod`を返す。クラスのmetaのメソッドは借り、それ以外はランタイムが
呼んでいる間だけ参照を持つ。CPythonの借用参照の規則と同じである。
`for`は開いたときの`has_next`と`next`を巡回の間ずっと持つ（カーソルの
Functionの欄2つに置き、runのladderが手放す）。自分を置き換える`next`も
次の一歩ではその古い方が呼ばれ、巡回が終わるときに解放される。遅延の連鎖も
同じものをcapture cellに持つ。探りで見つけた`__call__`は`+1`で返り、
コンパイル済みのコードは`culebra_runtime_call_held`を通して呼ぶ。この
関数が呼び出しの間その参照を持つ。executorはC++の側で参照を持ち、
rootedでない形で呼ぶので、wasmでもその下で回収は走らない。クラス自身の
`__call__`は借りるので、従来どおりrootedで呼ぶ。生の
`JitClosure*`へのcastは`tools/checks/check_borrowed_closure_door.sh`が
ファイルごとに数えるので、新しい借用は着地の前に人の目を通る。

関数に限らず、ネイティブのコードが参照を持たずに読んだ値（配列、欄、cellから）を、
プログラムのコードを走らせうる呼び出し（閉包の呼び出し、`__drop__`を走らせる解放、
回収が`__drop__`を走らせる確保）をまたいで持つときも、規則は同じである。
`tools/checks/check_gc_hazard.sh`が、ランタイムをclangで解析してそうした保持を
見つける（V8のgcmoleと同じ形）。借りた値を呼ぶ先にする、借りた値を
`std::function`や欄に持つ、借りた値がそうした呼び出しの後まで生きる、の3つである。
健全な理由とともに名指しした保持（走っている閉包自身のcapture、解放されない
String、呼び出しの下でプログラムが変えられない表）と、直すまで別に並べる既知の穴の
ほかは1つも許さない。
`JitOwnedVal`や`JitHeldMethod`を通して持つ値は所有なので、保持に数えない。
JITが出すIRはこの解析から見えない。
解析が読めないところは、走らせて見張る。`just asan`（CIのlinux-asan）は、
スラブのブロックをすべて`malloc`に渡すAddressSanitizerのビルド（memory.md §3）で、
埋め込みのsmoke、vm/jitのスイープ、gc-stressのスイープを回す。まだ値を持っている
呼び出しの下でその値が解放されれば、executorでも、JITのコードが呼ぶランタイムでも、
読んだところで報告される。JITのコード自身は計装されない。

ネイティブのオブジェクトが、渡された呼び出しの後まで関数を持つときは、
回収器から見える所で参照を持つ。Searchの索引は解析器のhookを、Http.serverは
ハンドラを、ハンドルのC++の半分に持ち、ハンドルの辺として報告する
（`JitHandle::each_value`、memory.md §6.2）。回収器がたどる辺なので、自分の索引に
届くhookも索引と一緒にゴミになる。pinは根なので、必ず終わる区間（リクエストのbodyのproducer、
partのstream、レスポンスのstream）にだけ使い、送り終われば何もpinされて
残らない。

### 5.3.1 flatな`@value`連鎖は呼ばれず、コンパイルされる

呼び先を名指しするのは§5.3の解決の到達点だが、コードは静的でも呼び出し
自体は起きる。宣言field全部がmachine scalarな`@value`クラスはもう一歩
先へ行く: `C.new(args)`とその結果へのfield読み取り・同クラスメソッド
呼び出しの連鎖は、**連鎖全体がその形を保つ限り**、インスタンスを1つも
作らず呼び出しも一切出さずにスロットへコンパイルされる。`C(args)`は
同じコンストラクタを呼ぶので同じ構築である（`culebra::construction_call`が
両方の形と、それぞれの引数の位置に答える）。

適格性は`try_inline_value_chain`が命令を1つも出す前に3つの問いで決め、
どれか1つでも`no`なら従来どおりのboxed形をそのままコンパイルする —
半端な状態も実行時フォールバックも無い。クラスはflatなlayoutを持つ
必要がある(`FnAnalysis::value_layouts`): 宣言fieldが1つ以上、全部スカラー、
どれも初期化式を持たない(初期化式はfield-init thunk = フレームを
通る)。layoutはクラスの名前ではなく宣言ごとに持つ。2つのクラスが同じ
名前を持つことはあり(トップレベルと関数の中、あるいはプログラム自身の
`Vector2`とstdlibのもの)、宣言ごとに自分のfieldとその型を持つ。各メンバの本体はsplice可能でなければならない(`inline_body_ok`):
straight-lineな制御フロー、入れ子の`fn`/classリテラルなし、そして
コンストラクタ以外では`self.x =`書き込みなし(boxedインスタンスでは
これはfreezeの`ImmutableError`)。そして本体が読む全ての名前は、
展開された先でも、書かれた場所と同じ意味を持たなければならない。
自由変数を持つ本体は断る: その変数はプログラムのもの(プログラム自身の
`Math`、UFCS呼び出しが名指す関数)で、展開先からは見えないか、別のものが
見える。`fn`を読む本体も断る: `fn`はフレーム自身のハンドルで、spliceすると
展開先のフレームのものになる。それ以外は、残りの識別子を全部歩いて`self`、
パラメータ、本体のlocal、クラス自身の名前、stdlibのglobal・namespaceの
どれかであることを確認する — 歩く必要があるのは、namespaceが変数ではなく
`FuncInfo::free_vars`に一度も現れないからである。

この検査は展開先について何も問わない。spliceが展開先で名前を読まない
からである。本体をspliceしている間、そして本体について問い合わせている
だけの間も、メンバごとのレコードが`Compiler::member_frames_`の先頭にあり、
名前による検索(`lookup_name_mut`)は全てそれを通して答える: splice自身が
開いたスコープ(パラメータとlocal)、次に本体が自分のクラスを呼ぶ名前
(綴りではなく宣言で探す、`Binding::Known::value_class`)、それ以外は
何も見えない。`self`はレコードが指すrunである。束縛の見つからない名前は
したがってstdlibのものになる。だからブロックが自分の`Vector2`や`Math`を
宣言してからstdlibの`Vector2`のメソッドを呼んでも、そのメソッドの中身は
何も変わらない。事前の問い合わせ(`let`でのスコープ全体の走査)とsplice
時点の問い合わせが食い違うこともない。

spliceそのもの(`emit_inline_body`)は普通の文コンパイラ
`compile_statement`/`compile_expr`をそのまま再利用する — `if`や`for`の
本体が周囲のフレームへ「そのまま」コンパイルするのに既に使っている
機構と同じである。手作りが要るのはパラメータ束縛だけ: 各引数は
既にコンパイル済みの`ExprResult`なので、束縛は単なるslot storeであり、
型付きパラメータは`Op::ChkArg`ではなく`Op::ChkTypeAt`で検査する —
`ChkArg`の失敗経路は実呼び出しがpublishするthread-localから報告
位置を解決するが(`culebra_runtime_param_pos`)、インラインされたサイト
は何もpublishしない。インラインされたサイトでは位置は静的(引数自身の
式)なので、そこに`ChkTypeAt`をスタンプする。2つのruntime helperは
同じformat stringを共有するので、診断文言はどちらの経路でも同一。

本体の一時スロットは本体と一緒に、そのスコープをpopする前に終わる。
boxedな呼び出しの一時スロットがそのフレームと一緒に終わるのと同じで、
呼び出し側の文の終わりまでは残らない。スコープのpopは、文のsweepリストにまだ載っている一時スロットを、どの構文が取ったものであっても、再び使える状態に戻さない。戻すと、呼び出し側の次のrun（続くステップの結果で、`let`がコピーなしで自分の置き場所にするもの）がそのスロットに載り、文の終わりでreleaseされることがあるからである。

連鎖はスカラーの末端までunboxの形を保つときにしかそのマーカーを
渡されない — runが他の消費者に届く形はそもそも構築対象外なので、
`let v = C.new(...)`が値として使われる場合は従来どおりコンパイルされる。
この制約が**reification無しで着地できる理由**である: このコードが
生み出すunboxedな値は、必ず同じコンパイル時機構によって再帰的に
消費される。これは同クラスを構築して返すメソッド(`V2.__add__`が
`V2.new(...)`を返す形)を、別途SROAパスを設けずに畳み込む仕組みでも
ある。

そのため、連鎖のステップを歩く判定(`chain_end`)の答えは2通りではなく
3通りある: **却下**(どこかのステップがオブジェクトを必要とする)、**スカラー**
(フィールド読みで終わった、または値が自クラスでないメンバで終わった)、
**run**(インスタンスを保持したまま終わった)。unboxのまま終わる2通りを
分けておくのは、消費者が違うからである。スカラーは1スロットの普通の値。
runはNスロットで、runを求めた消費者しか受け取れない: §5.3.2の演算子の
オペランドとメンバ自身の末尾、§5.3.3の`let`と書き込み。
emitterは呼び出し元がどちらを受け取るかを渡される
(`try_inline_value_chain(ast, want)`。プログラム中のpostfix連鎖は
スカラーを求める)。runの消費者が必ず尋ねる先読み
`chain_resolves_to_class`はrunの答えにだけクラスを返す。
両方を1つの「連鎖は適格」で答えていたときは、スカラーで終わる連鎖が、
途中で構築したクラスのrunとして読まれた(実際に踏んだ例:
`let d = C.new(3.0, 4.0).len()`が`d`を`C`のフィールドとして配置し、
それを表示すると隣のローカルが2つ目のフィールドとしてboxされた)。

### 5.3.2 その値への演算子もspliceされる

`v + g * DT`はboxedの経路では他のあらゆる算術演算と同じruntime dispatch
経由で`__add__`/`__mul__`に届く。両辺がflatな`@value`クラスなら、
`Op::Add`/`Sub`/`Mul`/`Div`/`Mod`/`MatMul`/`Neg`は§5.3.1の連鎖における
`.method()`ステップと同じ形でdunderをspliceする — 1クラス、1インスタンス、
1回のsplice、やはりオブジェクトは1つも作らない。boxedのdispatchが最初に
届くのは左オペランド自身のdunderなので、runと証明されたoperand[0]は
ちょうどそのメソッドに届く。

左が数の`k * v`では、数は演算子のメソッドを持たないので、boxedのdispatchは
ランタイムの順（`arith_asks`）で次に`v`の側を尋ねる。反転したメソッド
`v.__rmul__(k)`、続いて`+`と`*`に限り`v`自身の`v.__mul__(k)`。`k`が数だと
分かり、`v`のクラスが反転したメソッドを宣言していれば、それを`v`を
レシーバとしてspliceする（オーバーロードの組は、左の場合と同じく展開しない）。
宣言していないクラスでも、トレイトの既定メソッドが実行時に答えうるので、
`__mul__`しか持たないクラスの`k * v`は演算子のまま。`k`が数だと分かるのは、
数のリテラル、宣言が数である名前（一度だけ宣言された数の`let`は
`number_let`、`Long`、`Float`、`Long | Float`と注釈した引数は
`FnAnalysis::number_declarations`）、それらの算術（`static_number`）。名前は、コンパイルが今いる有効範囲の
束縛ではなく、解決器が与える宣言で尋ねる。ループの本体がコンパイルされる前に
決める回と、本体自身のコンパイルとが、本体で再宣言された`let k = ...`に
ついて食い違わないため。foldを先頭と手順（dunderとそのオペランド）の並びとして
読むのは`fold_steps`の1か所だけで、`k op v ...`は先頭が`v`、最初の手順が
`k`を渡す反転したdunderになる。foldの先読み、歩み、出力はどれもfoldを
そこから受け取る。このとき`k`は`v`の後に評価されるが、それが観測できないのは
`v`が読んでも何も起きない名前だから（`k`は`1 / 0`のようにthrowしうる）。

演算子fold(`ADDITIVE`/`MULTIPLICATIVE`、および1オペランド・演算子1個
に縮小した`UNARY_MINUS`)は、演算子ごとにではなく何もコンパイルする
前に決める: 命令を一切出さない純粋な先読み`fold_resolves_to_class`を
まず演算子列**全体**に対して尋ねる。operand[0]はrunへ解決しなければ
ならず(`chain_resolves_to_class`。§5.3.1の適格性検査をrunを求めて
尋ねるもの)、連鎖中の全演算子が、operand[0]が生成する
であろうクラス上のsplice可能なdunderへ解決しなければならない。これは
splice本体が実際に走らせる3つの検査(そのメソッドが存在する・
適格である・引数を1つ取る)と全く同じ基準で確認する — トークンが
dunder名にマップされるという構文だけの確認ではない。全演算子が
適格だった場合に限り、operand[0]はrunで終わる§5.3.1の連鎖
(スカラーではなくインスタンスそのものを保持したまま連鎖を終える)
としてコンパイルされる。プログラム
中の他の全てのオペランドは常に従来どおりboxed経路へreifyされる。
このfold全体の先読みがあるおかげでfoldループは無条件になる:
accumulatorが一度unboxされれば、その先の演算子は全て既にsplice
できると証明済みなので、既にunboxed化したaccumulatorを
re-materializeし直す必要が生じる「途中での却下」は決して起きない
— §5.3.1自身と同じ「一度だけ決め、出すか出さないか」という規律を、
連鎖ステップの列ではなく演算子の列に対して適用しているだけである。

本体の末尾が演算子**そのもの**であるメンバ — `__add__`の本体が
自クラスの`C.new(...)`で終わる形 — には§5.3.1に無かった要素が
もう1つ要る: その末尾自身もrunとしてspliceされなければならず、
連鎖がクラス自身を保持したまま終わることを決して許さない通常の
`compile_expr`降下でコンパイルしてはならない。メンバの本体が何を
残すかは、そもそもspliceできるかの答えの一部である(`inline_body_end`:
却下・スカラー・run)。メンバの結果の大きさを決めるものは全てそこから
読む: あるステップが次のステップにrunを残すかを決める連鎖の歩みと、
そのステップの結果をNスロットで確保するか1スロットで確保するかを
決めるsplice。runになるのは、末尾がメンバ自身のクラスのconstruction
連鎖で、かつ**runで終わる**ときである。クラスを名指ししているだけでは
足りない: `C.new(...).x`はインスタンスを構築してスカラーを返す。
constructionだけを見て結果の大きさを決めると、最初の1スロットだけが
書き込まれ、それ以降の全スロットはrunのzero-initが残したものを
保持したままになる(実際に踏んだ例: `getx() { C.new(self.x, 1.0).x }`
に対する`C.new(5.0, 6.0).getx().y`が、boxedのクラスならTypeErrorになる
ところで0.0を読んだ)。本体を1回歩けば両方の答えが出るので、他の
メンバを経由して連なる末尾はメンバごとに1回だけ歩かれる。「spliceできるか」
と「何を残すか」を別々に尋ねると、末尾を各段で2回歩くことになり、
そういう末尾の深さに対して指数的になる。

**spliceが消費するオペランドもrunでよい。** ここまでの記述は
**もう一方の**オペランドがどう届くかを何も言っていない——それは
通常の`compile_expr`降下を通っていたので、`v = v + C.new(...)`は
ステップごとにインスタンスを1つ組み上げ続けていた。accumulatorは
確保をやめたのに、オペランドはやめていなかった。次の2つが成り立つ
ときオペランドもrunのままでいられ、どちらもコンパイル前に安く
問える:

- オペランド自身がunboxedに解決すること——書き込みのRHSが受ける
  のと同じ3形（`C.new(...)`連鎖・`g * DT`のようなfold・否定）
- dunderのパラメータが、runで賄える使われ方しかしていないこと

2つ目は新しい規則ではない。runに束縛されたパラメータはsplice
の間ふつうのunboxed bindingなので、body内の`o.x`はマークされた
ローカル自身の連鎖が通るのと同じ機構でコンパイルされる。適格性の
問い自体も§5.3.3の全スコープwalkが既に答えているものを、文の列
ではなくdunderのbodyについて尋ねるだけである。パラメータが
どこかで裸に読まれる（`o == nil`）か、runのクラスを受け入れない
型注釈を持つ場合は却下される。受け入れる注釈（`o: C`、`o: Any`）には
検査することが残っていない。既知のクラスのrunは構築からして通るので、
runを返すメンバーの戻り値の型と同じ判定で足りる。

この却下は**refinementであって拒否権ではない**: foldの事前scanは
boxedパラメータでdunderがspliceすることを既に証明済みなので、
ここでの却下は「このオペランドを従来どおりコンパイルする」以上の
意味を持たない。これがscanと発行側を食い違えなくしている——scanの
約束はどちらでも成り立ち、オペランドが最終的にどちらの束縛形を
取るかをscanは知らなくてよい。両側がunboxedになると
`v = v + C.new(...)`のステップは確保をまったく行わず、それが載る
ループ本体は自身の算術に還元される。

**メソッドの引数も同じ規則で束縛される。** spliceされたメソッド呼び出し
（`p.rot(b)`）は、演算子がオペランドをdunderのパラメータに束縛するのと
まったく同じに引数をパラメータへ束縛する。だから各引数は同じ2つを問う
（`member_param_takes_run`。dunderの1つのパラメータから、任意のメンバーの
`index`番目へ一般化したもの）。runに解決し、パラメータがrunとしてしか
読まれないならrunのまま、そうでなければ通常どおりコンパイルする。
全スコープwalkは`chain_args_ok`で答え、発行側（`splice_member_arg`）は
引数ごとに同じ問いを写す。どちらも取らない引数は、これまでどおり
reboxの境界（§5.3.4）になる。

**ローカルへの連鎖はrunで終わってよい。** `p.rot(b)`は`p`と同じクラスの
インスタンスを残す。裸の`p`がrunとして置ける所——foldのoperand[0]、
書き込みのRHS、複合代入のオペランド——には、そういう連鎖も置ける。
`chain_resolves_to_class`がローカルのbindingから答え、
`try_inline_value_chain`がその段をローカルのスロットへspliceし、walkは
それを名前に根ざすものと数える（`run_rooted_at_name`）。だから
`p += p.rot(b) * 0.5`は何も作らない。

consumer側の規則が2つ、runがtagged Valueを期待するコードに届くのを
防いでいる:

- **foldがspliceしようとする全dunderは、それ自体がrunを残さねば
  ならない(`inline_body_end`)**。正しいarityで存在するだけでは足りない。
  spliceされた演算子の結果のあらゆるconsumer——fold自身の
  accumulator、再代入のcopy-back、後続連鎖のフィールド読み——は
  結果をNスロットのrunとして扱うが、スカラーを返すdunderは
  1スロットしか渡さない（スカラーを返す`__add__`の`(a + b).x`は
  結果の**手前**のスロットを読むことになる）。そのような
  dunderを持つクラスはその演算子を決してspliceせず、boxed経路が
  答える——スカラー結果へのフィールド読みが投げるTypeErrorも含めて。
- **メンバ本体内の裸の`self + o`や`-self`は決して分類されない。**
  `receiver_refs_stay_unboxed`は、receiverをオペランドに持つ
  foldや否定を本体の外でだけ受理する。本体の内側には
  それが生むrunのconsumerが存在しない——メンバのoutスロットがrun
  になるのは`C.new(...)`末尾の場合だけであり、本体内のfold起点連鎖
  にはそれを消費する先読みがなく（`try_inline_run_headed_chain`は
  operand[0]を`Binding`経由で解決するが、`self`はBindingを持たない）、
  それ以外の場所はすべてtagged Valueを期待する。受理すると1つの原因から
  4通りの誤動作になる: `addp(o) { self + o }`は自分の
  第1**フィールド**を返し、`-self`は生フィールドに`Op::Neg`を
  かけ、`println(self + o)`はそれを印字し、`(self + o).len()`は
  TypeErrorを投げる。そのようなメンバは丸ごと却下され、その
  全consumerはboxedでコンパイルされる。

メソッド内でのクラス自身の名前(`FuncInfo::own_name`。captureした
cellではなくreceiver経由で読む)が無効化されるのは、実際のdecorator
(そのbindingはdecoratorの返り値であり、クラスそのものでない場合すらある)
が付いたクラスだけである。コンパイラ自身が読むcompile-time marker
(`@value`/`@packable`/`@derive`)は無効化しない。これによって、§5.3.1が
説明している同クラス末尾再帰(`V2.__add__`が`V2.new(...)`を返す形)も
inlineされる。

### 5.3.3 ローカルはスコープ全体でunboxedのままでいられる

§5.3.1/§5.3.2がunboxできるのは**1つの式の中で今まさに手にしている値**
だけだ — リテラルの`C.new(...)`連鎖、あるいは演算子foldの
operand[0]自身。`v = v + g * DT`をループの反復をまたいで再利用する
形は、同じ値が1つの文から次の文へ生き延びる必要があり、どちらの
機構もそこには届かない: `v`の裸読みは通常のboxedな`ExprResult`を
生成するので、foldの先読みはoperand[0]として適格なものを何も
見出せず、毎反復reifyする。

`let [mut] v = <unboxed rhs>`はこの隙間を**whole-scope eligibility、
reification不要**という形で埋める: `v`のスコープの文を1つも
コンパイルする前に、`precheck_value_bindings_at`が同じ文リスト内の`v`への
以降の全参照を歩き（`value_ref_ok`）、それぞれがこのsplice機構が
既に理解している形であることを証明する——`v.<field>`/
`v.<method>(...)`という連鎖、スカラーで終わるfold・否定起点のpostfix
連鎖（`(v + g).len()`）、RHSがfold・否定・construction形である
書き込み`v = <rhs>`（`value_write_ok`）、そして複合ステップ
`v += e`/`v -= e`/`v *= e`（desugarした再代入と同じdunderを
spliceする）。宣言自身のRHSも書き込みと同じ3つの形——runで終わる
construction連鎖・fold・否定——を受け付けるので、
`let d = C.new(...) + C.new(...)`は§5.3.2が組み上げたrunをそのまま
持続させ、`let d = C.new(...).len()`は普通のローカルになる。foldの
operand[0]自体もこの3つのどれでもよい（`p * 0.5 + v`）。ローカルへの
メソッドの連鎖で、そのクラスのrunで終わるもの（`let r = a.over(i)`）は、
foldと同じく、それが宣言・書き込みする束縛のステップになる。その束縛の
書き戻しがrunを受け取るので、`a`もrunのままでいられる。

宣言や書き込みは、同じ回のほかの候補に頼ってよい（`let w2 = w + g`、
`acc = acc + w2 @ w`）。回が決めている間、先読みは名前を、その候補の宣言
より後に現れる所では回自身の仮定から答え（`assumed_runs_`、読むのは
`run_class_named`）、各周で全候補の宣言そのものを問い直すので、外れた
候補に頼っていたものも一緒に外れる。同じクラスのほかのrunへの演算子で
あるオペランド（`w2 / k @ name`）は、中の`name`の出現がどれも同じように
消費されるなら、spliceされたパラメータが受け取るrunである
（`is_run_of_name`）。スコープの後ろの文に入れ子になった文の並び（ループの
本体の`let d = v * DT`）の候補も同じ回に加わるので、入れ子の`let`が消費する
runは、その`let`と一緒に決まる。名前が、回の歩む範囲で別の束縛も指す入れ子の
候補は、自分の並びの回に任せる。
素の`let`は単一代入の
退化ケースである: 歩みはそれへのいかなる書き込みも分類しないので、
後からの`v = …`——今日ImmutableErrorになるもの——はbindingを却下し、
通常経路が同一のエラーをそのまま保つ。

未分類の出現が1つでもあれば——引数・`println`・比較・captureされた
クロージャ・shadowする再宣言・未対応の複合演算子——スコープ**全体**
が却下される。`v`は宣言の時点からずっと通常のboxedローカルのまま、
この段階が存在しなかった場合と全く同じになる。中間状態も実行時判断
も存在しない: 全参照が既に適格であるか、1つも適格でないかの
どちらかである。特に、`v`を含む裸のfold・否定が分類されるのは
その結果のconsumerがrunを受け取れると証明できる場所——`v`自身への
書き戻し、スカラーで終わるpostfix連鎖、そして§5.3.2のオペランド
規則以降は、**同じクラスの別のbinding**をrunに保つステップの中の
演算子オペランド——**だけ**である。それ以外ではrunがtagged Valueを
期待するコードへ届いてしまうため、その出現がbindingを却下する——
§5.3.2のescape一覧と同じものが1段上で実機発見された。ただし§5.3.4が
再ボックス化する場所（`println(v + g)`・配列要素）では、runが先に
instanceになる。

この3つ目の文脈が、1つのスコープのbindingを列ではなく**グラフ**に
する。`p = p + v * DT`で`v`がオペランドになれるかは`p`がrunである
ことに依存し、`p`自身の適格性も同じように`v`に依存しうるので、
どんな順序でも決着しない: 宣言順に決めれば前方を指す組はすべて
「不可」になり、それは物理ステップの普通の書き方そのものである。
代わりに全候補を**まとめて**、最大不動点として決める——その文の列
の候補を全部「適格」と仮定して始め、walkが失敗したものを落とし、
何も変わらなくなるまでラウンドを繰り返す。live集合は有限の候補
リスト上で縮む一方なので停止し、生き残らなかった仮定は次のラウンド
でそれに寄りかかっていた出現をまとめて道連れにする——それらの文が
1つもコンパイルされる前に、である。真の循環（`v = v + w * DT`と
`w = w + v * DT`が並ぶ形）は最大不動点にとって問題ではなく、それを
生き残る答えそのものだ: 両方ともrunであり、各々のconsumerが他方の
spliceになる。

同名の候補が2つある場合はどちらも仮定されない——walkが2つの
bindingの出現を区別できないからで、shadowが却下されるのと同じ理由
である。またラウンドは自分の開始位置以降の全候補について答えるので、
その文の列のコンパイルループが後で問い直してはならない: 後から始まる
ラウンドは候補が少なく、そのうち1つに違う答えを出しうるが、その
時点で最初の答えに寄りかかったbindingは既にコンパイルされている。

これは§5.3.1/§5.3.2と同じ規律を、1つの式からbindingの字句的な
広がり全体へ拡張したものだ——`value_ref_ok`は
`receiver_refs_stay_unboxed`（§5.3.2の`self`安全策）の構造的な
近縁種であり、1回のspliceにつき固定1個の名前という制約を、その
スコープがunboxedだと証明済みの任意のbindingへ一般化したものである。
ここから2点が導かれる:

- **クロージャが生きた参照をこの歩みの外へ持ち出すことは決して
  できない。** 入れ子の`FUNCTION`/`CLASS_DECL`/`ENUM_DECL`/
  `MULTIFN_DECL`リテラルは、`receiver_refs_stay_unboxed`が`self`に
  対してそうするのと同じ理由で丸ごとスキップされる——根拠は
  `info_->captured_locals`で、歩みを始める前に一度だけ確認する:
  この関数内のどのリテラルも`v`という名前をcaptureしていなければ、
  その内側にある**この**bindingへの生きた参照はあり得ない（shadowする
  か、そもそも一切言及しないかのどちらか）ので、内側へ踏み込むのは
  shadowが持つ独自の出現をこちらの出現と誤読するリスクしかない。
- **`v`自身がfoldのoperand[0]であるという適格性の問いは、
  `chain_resolves_to_class`の通常の`lookup()`ベースのIDENTIFIER
  caseを経由できない**——あのcaseは`Binding::unboxed_class`を読んで
  答えるが、この歩み全体の目的はそのフィールドをそもそも立てるか
  どうかを決めることにある。`value_write_ok`は同じ問いを
  名前ベースで直接尋ねる（`value_run_ok`）。
  `chain_resolves_to_class`/`fold_resolves_to_class`
  に処理を委ねるのは、その形が明らかに「`v`が自分自身を読む」の
  **ではない**場合（新規construction、あるいは既に実在する別の
  bindingを起点とする連鎖）に限られる。全てのfold RHS
  を通常の先読み経由にすると`v = v + g * DT`が常に却下される。
  `v`のbindingはこの問いに答えるべき時点でまだ存在し得ないからだ。

**循環だけでなく順序も重要になる。** `@value class`の登録
（`register_value_class_layout`）はクラス宣言自身をコンパイルすることの副作用
なので、この歩みは`predeclare_forward_refs`がやるようにブロック
全体を1パスでどれもコンパイルする前に処理することはできない——
自クラスの宣言より後ろに書かれた`let mut v = C.new(...)`は、その
宣言が一度も走っていない時点で問うことになってしまう。
`precheck_value_bindings_at`は代わりに文ごとに1回、それをコンパイルする
のと同じループの中で（`compile_block`、`compile_body_into`、
トップレベルスクリプト、`for`の本体）呼ばれる。これは§5.3.1/
§5.3.2が自分の問いを`compile_expr`の中で遅延して尋ねることで
タダで手に入れている順序保証を、そのまま保つ。**ラウンド**は最初に
候補となった文で開かれ、そこから先の、その時点でクラスが登録済みの
全候補について答える。途中で宣言されたクラスの候補はまだ候補ではなく
誰もそれを仮定できない。その宣言に到達した時点で自分のラウンドを
開く（ラウンドは同じパスの先行ラウンドの答えを問い直さずそのまま
引き継ぐ）。

宣言が一度通ると、`Binding`自身がその答えを運ぶ
（`unboxed_layout`/`unboxed_class`。一度立てたら二度と取り消されない）:
裸の識別子読み（`compile_expr`の`IDENTIFIER`case）はrunをそのまま
返す——inlineフレーム内で`self`がそうするのと同じ無条件のやり方で。
`v.<field>`/`v.<method>(...)`は`try_inline_name_chain`を通じて
spliceされ、`self`自身の連鎖（メンバの中の`self.len()`）も同じ1本の経路を
通る（どちらの名前も既にrunであり（`name_run`）、`chain_end`を
index 1から問う）。再代入（`compile_assignment`）と複合
ステップ（`compile_compound_assign`）はRHSを§5.3.2が既に持つのと
同じfold・否定・連鎖の機構でコンパイルし
（`compile_unboxed_value_expr`、`try_inline_operator`）、その結果の
各フィールドを`v`の永続slotへコピーする——これがこの機構が支払う
唯一のコピーであり、その間の全ての読み（`v`自身の再代入RHSを含む）
はそれらのslotへ直接届く。`v`の**宣言**はコピーを一切支払わない:
新規construction自身の名前付きrun（`alloc_zeroed_run`は文一時値では
なく`alloc_slot`を使うので、既に永続的である）がそのままbindingの
本拠地になる。

計測（`tools/bench/value_inline.cul`の`mut, reused`行を、名前を
辿れないconstruction経由で同じ算術を行う`mut, boxed`行と比較）:
ステップのもう半分に§5.3.2のオペランド規則が効くので、boxedな1反復が
払う2つの確保はどちらも起きず、ループ本体に残るのは
算術だけになる。`mut, compound`行は同じループを`v += …`で書いた
もので、`mut, reused`と一致することがその行の眼目である。

`tools/bench/value_physics.cul`は、この一連の作業が目指していた
ループそのものを測る——`v = v + g * DT; p = p + v * DT`で、どの
bindingも別のbindingのオペランドなので、3つがまとめて決着するまで
1つもunboxされない。その`@value, boxed`行は、各ベクタが
constructionを辿れない呼び出し経由で届く同一のループであり、
全行が手書きfloatと同じchecksumを出す。それがこのファイルの
オラクルである。

### 5.3.4 境界での再ボックス化

§5.3.3の規則はall-or-nothingである: `v`の出現が1つでもfield/method
連鎖・run-nativeな書き込み・適格なオペランドのいずれでもなければ、
他の全出現が適格だったとしても**binding全体**がスコープ全体で
boxedになる。`takes_untyped(v)`・`[v, other]`・`arr[i] = v`——通常の
呼び出し引数・コンテナリテラルの要素・コンテナへの格納——はまさに
この形である。どれもrunを理解しないが、理解する必要もない。欲しいのは
通常のfrozenなinstanceだからだ。

`Op::ValueBox`（`regs[a] = regs[b..b+N)をmaterialize`。Nはそのサイトの
`Chunk::ValueBoxSpec`から、組み立てるclass objectは`regs[d]`）はこの隙間を、§5.3.1〜
§5.3.3のdecide-once機構に一切手を触れず**加算的に**埋める:
`value_ref_ok`は既存の形に加えて、呼び出し引数・コンテナリテラルの
要素（array/tuple/set/object）・コンテナへの格納のRHS（`arr[i] = v`、
`obj.prop = v`）として到達した`name`の**裸の出現**を、却下する代わりに
materialization siteとして印を付ける（`value_boundary_ok`、
`Compiler::materialize_at_`）。`compile_expr`の`IDENTIFIER`case——
`Binding::unboxed_class`に対して既にrunをそのまま返している同じ
チョークポイント——はこの印をまず確認し、代わりに`materialize_run`を
呼ぶ: `culebra_runtime_materialize_value`はrunの既に計算済みの
フィールド値からfrozenなinstanceを新しく組み立てる——`new`なし、
field-initなし、何も実行しない——同じクラスのboxed constructionが
解決するのと同一のShapeを使うので、結果は構造的に区別が付かない。
runそのもののslotはスナップショット**読み**であり消費ではない: 呼び出し
後もbindingは以前と全く同じように動き続ける。`v`自身の適格性
（あるいはそのslot）は何も変わらないからだ。

`name`をrunとして消費する式もmaterialization siteになる: それに対する
演算子や否定（`send(v + g)`）と、それに対するメソッドの連鎖でrunで
終わるもの（`send(v.rot(w))`）である。通常の形でコンパイルすると、
dunderやメソッドはboxedな`v`に対して呼ばれるので、`v`はスコープ全体で
boxedになるしかない。印があれば、`compile_expr`は書き込みが受け取るのと
同じrunを組み立て（`compile_unboxed_value_expr`）、それを1回だけ再ボックス
化する。spliceは呼び出しと同じ値を計算し、同じエラーを同じ位置で投げる。
書き込みの場合と同じである。スコープの文と`return`の値も境界になる。
どちらも`compile_expr`を通って値としてコンパイルされるからだ: 最後の文が
`a + b`や`a`の関数は、`a`をrunのまま保ち、最後に1つだけinstanceを作る。
spliceされるメンバの本体はこの規則なしで歩く。その最後の文は
`compile_expr`ではなくspliceが扱うからだ。先頭がそのクラスのrunでない
fold（`2.0 * v`、反射したdunderを通る）はこのどの形でもなく、今も却下する。

instanceはclass object（`regs[d]`）によって組み立てられる。`new`が作った
ものと同じである: `JitObject::cls`がそれを持つので、自分のクラスを名前で
呼ぶメンバは再ボックス化された受け手からも同じ経路で読め
（`culebra_runtime_class_self`）、instance metaはhelperがそこから取る
（`class_meta_of`）。`value_class_object`はrunのある場所でクラスを読む。
runが存在するのはconstructionがそのクラスを名指しした場所だけなので、
宣言がクラスを渡した束縛（`Binding::Known::value_class`）はそこでスコープに
ある。宣言自身のcellか、入れ子の`fn`がその名前のために既に持っている
captureである。stdlibモジュールのクラスは束縛を持たないので、その名前の
namespaceから読む（`Op::NsGet`）。追加のcaptureは無く、クラスに届かない
runも無いので、どのrunも再ボックス化できる。

値として読まれる代入はこれに依っている。unboxedな束縛への宣言や書き込みは
runに評価される。文ならそれで正しい。その値は誰も読まないからだ。値が
読まれるbodyをそれが締める場所では`compile_value_into`が再ボックス化し、
束縛そのものはunboxedのまま残る。（式の中で書かれる束縛はunboxedに
ならないので、代入の値をほかで読む側がrunに出会うことはない。）
文として書かれた`if`・`cond`・`match`・`try`の値も誰にも読まれず、
その腕の値も同じである。`compile_unread`がそれを腕に伝えるので、
`tools/bench/vector_loop.cul`のstepにある`if p.y < 0.0 { ... }`の腕を
締める書き込みは何も確保しない。この両方を`tests/resolve_shape_test.sh`が
バイトコードの上で押さえている。

`tests/test_value_materialize.cul`は、このファイル自身のトップレベル・
それを使う関数の中でローカルに宣言されたクラス・そして**外側**の
関数で宣言され入れ子の`fn`1段・2段から読まれるクラスの全てを検証する
——どれも上記の境界の形すべてでmaterializeし、`--vm-dump`で
`ValueBox`が出ることを出力の一致だけでなくバイトコード上でも
裏付けている。

### 5.3.5 構築はレイアウトを実行前に確定する

ここまでは値をunboxする話だった。この節はboxed経路そのものを、必要以上に
遅くしないための話である。プログラムが作るオブジェクトの大半（リテラル、
配列に保持されるクラスインスタンス）はrunの資格を満たさない。そうした
オブジェクトについて、宣言時点で分かっているので、構築のたびに名前から
導き直さないことが3つある。

**リテラルのスロットは番号である。** `{class: 'V', x: a, y: b}`は最終
Shapeを一度に確保していた（`ObjectNewShaped`）が、各プロパティの格納は
`object_set`経由で、Shapeの名前列を走査してスロットを探し、名前に依存する
2つの契約検査（well-known名、`__drop__`）をキー文字列から導き直していた。
Shapeを構築したキー列そのものが各キーの番号を与えるので、キーが全て
識別子のリテラルは番号で格納する: `SlotInit`はスロット番号・プロパティの
可変性・2つの答え（`culebra::prop_key_kind`）を1オペランドに載せ、ランタイム
側（`culebra_runtime_object_slot_init`）は`object_set`のis_init経路が
していた上書きから検索だけを除いたものである。重複キーは今も最初の出現に
解決され、後勝ちで上書きされる。

**クラスの宣言フィールドは1つのレイアウトである。** `class C { x: Float;
y: Float }`は`new`のたびに、フィールドごとに1つの`ObjectSet`、すなわち
shape遷移を1回ずつ払うことはしない。コードを走らせないフィールド（初期化子が
ないか、宣言型が受け取るリテラルであるもの。`culebra::field_runs_code`）の
極大な連続区間は1つの`FieldsInit`である。`Chunk::FieldLayoutSpec`が持つのは、
名前、それぞれの最初の値（リテラルか型のゼロ値）、一部を埋めるコンストラクタ
引数（`new(@x)`）のレジスタ、そしてサイトが初回実行時にキャッシュする、その
区間が遷移させる先のShapeである。その`n`代前の祖先が、インスタンスが持って
くるべきShapeになる（新しいインスタンスならShapeなし）。引数はレイアウトが
できてから添字で入り、それぞれslotの宣言型で検査される。初期化子がコードを
走らせるフィールドはその場で独立した格納のままなので、宣言順と、初期化子から
見える下のフィールド（`nil`、docs/language.md §10）は変わらない。ただし
宣言型が検査されるとき（スカラか、specが注釈を併せて運ぶ
`FieldType::Named`のとき）は、その格納の直前に1フィールドだけの
`FieldsInit`が入る。これが、格納が上書きするslotに宣言型を載せる経路で
ある。それ以外の状態で到着したインスタンスは、ランタイムが保持するフィールド
ごとの格納に落ちる。specの最初の値の中でビットパターンでなくアドレスになるのは
`String`だけなので、`culebra build`はこれを自分が書き出すmoduleへ出し直す
（コンパイル時プロセスへのポインタは、ビルドされたバイナリ自身の実行では
死んだアドレスになる）。

**クラスのmetaは特殊メソッドを表で答える。** インスタンスへの演算子
（`v + w`、`a == b`、`str(x)`）は`_lookup_special`を通ってクラスのdunderに
達する。`build_class_meta`は`Special`の全集合（演算子dunder、
`hash`/`cmp`/`eq`、`__str__`、`__call__`、`__index__`/`__setindex__`）をmetaが
所有する`JitSpecialTable`に一度だけ解決し、クラスが`__drop__`を束縛しているか
（`methods_drop`）も同時に答える。これで、dunderの検索も構築も
メソッド名を走査しない。インスタンス側の優先順位は保たれる: Shapeは自分の名前列に
特殊名が含まれるかを記録し（`Shape::any_special`）、自分のShapeがそれを
含むインスタンスか辞書モードのオブジェクトだけが名前の走査を取るので、
あるインスタンスへの`c.__add__ = f`はクラス側を隠す。同じ理屈で、
メンバが自分のクラス名を読む束縛は、本体内のclosureがそれを捕獲しない限り
cellでなくフレームの素のslotになる（`ClsSelf`でフレームに読み、lazyなslot
同様`UnboundErr`で守る）: 演算子本体の中の`Name.new(...)`は呼び出しごとの
cell確保を払わない。

3つとも、§5.3.1の意味でコンパイル側の「一度決めたら戻らない」形である:
命令が既に言っていることをランタイムが名前から導き直すことはなく、両
エンジンは同じヘルパを呼ぶ。`tests/test_object_layout.cul`が、置き換えた
検索それぞれが決めていた観測可能な振る舞いを固定する。

**`==`の規則は1つ、それに答える関数も1つ。** どちらかの側の`__eq__`、
次に両側が宣言した`eq`、最後に構造: `_culebra_value_equal`。演算子がこれを
呼び、「等しい」を意味する他の全て — `contains`、`index_of`、導出された
`cmp`、`chunk_by`の区切り — も、その裏にある構造の走査も要素の対ごとに
これを呼ぶ。最後の点が`a == b`から`[a] == [b]`を導く:
Setのメンバーとobjectのキー（こちらは`eq`を通る）は、それを入れた
コンテナと一致する。走査の名前は走査の外に現れてはならず、
`check_value_equal_door.sh`がそれを保つ。`eq`を定義しないプログラムに
払わせない代償が2つある: あるObjectが`==`でユーザーメソッドを走らせうるかは
1つの問いで決まり（クラスの特殊メソッド表の2スロット、またはShapeの
`any_special`フラグ）、走査が入り込んでいるコンテナの保持は遅らせる —
各段は自分の対をCスタック上で連結し（`JitEqWalk`）、ユーザーの`__eq__` /
`eq`が走る直前にだけretainする。そのメソッドがどれかへの最後の参照を
落としうるからで、走査自体が毎ステップ両方のサイズを見ながら添字で進むのも
同じ理由による。

**`<`の規則も1つ、それに答える関数も1つ**で、同じ形をしている。左の値が
何かで分かれる — Objectは`__lt__` / `__le__`、次にその`cmp`で答え、Tuple
どうしは`==`でない最初の対で、それ以外はスカラーとして答える:
`_culebra_value_order`（演算子を引数に取る）。4つの演算子がこれを
呼び、「前に並ぶ」を意味する他の全て — `sort` / `sorted`、`sort_by` /
`sorted_by`のキー、`min` / `max`と`min_by` / `max_by`のキー、導出された
`cmp`のフィールド — もこれを呼ぶので、キーやフィールドがそれ自体
Comparableなら、同じ対に`<`が答えるのと同じ順序になる。規則の最後の段
（`_culebra_scalar_order`）の名前は規則の外に現れてはならず、
`check_value_order_door.sh`がそれを保つ。Tupleの走査は`==`と同じ
`JitEqWalk`の連結に繋がるので、要素の`cmp`が走るとき、その要素を持つ
Tupleはretainされている。ユーザーのコードを走らせずに順序が決まるキーは、
ソートが先に列へ並べる（`_SortColumns`）。Tupleの各部分を横に並べ、`desc`は
その列の向きに変え、対の順序はやはり`<`が決める。

**宣言を持たないクラスにもmetaがある。** `Range`、`try_recv`や
`ws_receive`が返すバリアント、`wrap<T>`宣言で束ねたC++クラス — どれも
culebraで書かれたクラスを持たない値だが、いずれもmetaに届く。Runtimeごとの
表がクラス1つにつき1つ持ち、pinする。表はcycle collectorから見えない根なので、
pinしないとtrial-deletionが「metaの参照数はインスタンスからの分で全部説明が
付く」と判断して、生きているインスタンスの足元でmetaを没収してしまう。
これがあるおかげで、識別を問う経路 — 名前・`==`・演算子・クラス型の引数・
多重ディスパッチの採点・traitの適合 — はmetaだけを読めばよい。
ラップしたクラスはmetaを2つ持ち（所有ハンドル用と借用ハンドル用。違うのは
`__drop__`だけ）、インスタンスではなくクラスについて真であることをそこに置く:
どのC++型か、インスタンスが別のisolateへ渡せないこと、そして列挙すべき
フィールドを持たないこと（`keys()`・`size()`・spread・JSON・表示は、id表へ
届くための管理情報を一切見せない）。

### 5.3.6 フィールドの値をrunとして読む

ここまでの仕組みがunboxするのは、ローカルが持つ値だけである。フィールドが
持つのは箱で、その読み取りは、フィールドが何を持っていてもよいように
コンパイルされたプロパティの読み取りになる。`vel: V3`のフィールドに対する
`b.vel = b.vel + g * k`は、インスタンスを読み、`__mul__`と`__add__`を
ランタイム経由で呼び、毎ステップ2回割り当てる。フィールドがスコープ中の宣言の
`V3`を持つとは、言語のどこにも書いていない。nilかもしれず、同じ名前の別の
クラスかもしれず、同じ宣言を別にコンパイルしたものが作ったインスタンスかも
しれない。だからコンパイラはそれを仮定しない。文ごとに確かめ、確かめが外れた
場合は、すべて書かれたとおりの文を実行する。

**2通りにコンパイルされる文。** 右辺が`recv.field`を読み、受け手の宣言された
クラスがそのフィールドのクラスを名指していて（`b: Body`と`vel: V3`、または
メンバー自身の`@vel`）、そのクラスが平らに配置できる代入は、2回コンパイル
される。先頭にそのようなフィールドごとの確かめがある。`PropPeek`はフィールドを
自分のデータプロパティとしてだけ読み、getter、proto、トレイトの既定、エラーの
どれも起こさない。続く`DeclMatch`は、そのインスタンスを作ったのが、文の位置で
その名前が解決される1つの宣言で、そのフィールドを持つことを確かめる（スコープ中の
束縛ではなくresolve.hで引くので、`Quat`のフィールドを読む関数が`Quat`を名指す
必要はない）。`ValueUnbox`はインスタンスのフィールドをrunへ写す。確かめの後の版は、各
フィールドをそのrunとして、ローカルのrunと同じ接ぎ木の仕組みで読む
（`field_runs_`。`chain_resolves_to_class`、`try_inline_value_chain`、
`try_inline_name_chain`がここから答える）。確かめが1つでも外れると飛ぶ先の版は、
書かれたとおりの文である。どちらの版が実行されたかは見えない。
2つは同じ値を計算し、同じ位置で同じエラーを投げる。確かめと2つの版が配置する
runはその文のもので、それらを包むスコープが文の終わりでスロットを返す。

宣言の同一性は、コンパイルされたプログラムごとにその宣言へ初めて使うときに
振られるidである（`culebra_runtime_class_decl_id`。プロセス全体のカウンタから、
実行器の`VmProgram::class_decls`か、lowerしたモジュールの`__vm_class_decl.<k>`へ）。
その`ClassMeta`が作るmetaはすべてこれを持ち（`JitSpecialTable::class_decl`）、
送信は受け手が作り直すmetaへこれを運ぶ。1つの宣言は何度実行されても同じidを
持つので、関数の中で宣言したクラスが以前の呼び出しで作ったインスタンスも確かめを
通る。別にコンパイルされた宣言（別のREPL入力、別のプログラム、焼き込んだ標準
ライブラリのモジュール）は別のidを持ち、そのインスタンスは2つ目の版を通る。

**プログラムのコードを1つも実行しない文だけ。** 確かめは文の始まる前にすべての
フィールドを読む。書かれたとおりの文は、それぞれを自分の番に読む。2つが
一致するのは、その間にフィールドを書けるものがない間だけなので、1つ目の版を
コンパイルするのは、それがプログラム自身のコードを何も実行しないときに限る。
引数がパラメータの受けるrunか数である接ぎ木、数の演算、runのフィールドの読み、
`Math`の関数だけである（`pure_scalar`、`pure_run`。引数は`splice_member_arg`と
同じように束縛し、メンバーの本体はパラメータの種類を持って歩く）。読みがgetterを
実行しうるオペランドがあれば、その文は1通りのままである。

**書き込み。** `recv.field = e`や`recv.field op= e`が1つ目の版を持つのは、新しい
値がフィールド自身のインスタンスの演算であるとき、つまり`e`のrunが`recv.field`
からそれ自身のメンバーを通って来るとき（`run_lineage`）だけである。そのとき
クラスはそのインスタンスのクラスになる。`ValueStore`がその版を締めくくる。
runを、PropSetが値を格納するのと同じように、フィールドが持っていたインスタンスの
クラスのインスタンスとして格納する。PropSetがそのインスタンスを置き換えるだけで
あるとき（フィールドのスロットがそのサイトのキャッシュの知る書き換えられる
スロットで、フィールドと文のレジスタのほかにインスタンスを持つものがなく、
`__drop__`を持たないとき）は、インスタンスがその場で新しいフィールドを受け取り、
インスタンスは作られない。

**周りのローカル。** 1つ目の版がrunとして使うローカル（`b.vel + g * k`の`g`）を
決めるのは§5.3.3のスコープ全体の歩きで、それだけではフィールドのrunが見えない。
そこでコンパイルと同じ問いを尋ねる（`rhs_plan`、`field_write_plan`を
`versioned_rhs_takes`から）。2通りにコンパイルされる文の中では、そのローカルの
使い方は1つ目の版のものとして扱い、裸の読みには、2つ目の版で`compile_expr`が
出会ったときに箱に戻す印を付ける（`materialize_at_`）。2つの問いはそれぞれ1つの
関数なので答えは同じになる。答えが頼った候補を、そのラウンドの仮定が後で
外しても、印があるのでrunが外へ漏れることはない。数の`let`は、ラウンドが
尋ねる時点でコンパイル済みかどうかにかかわらず、宣言から数として扱う
（`number_let`）。

`tests/test_value_field_runs.cul`はプログラムから見える振る舞いを、
`tests/resolve_shape_test.sh`は確かめ、格納、そして1つ目の版が何も呼ばない
ことを押さえる。

### 5.4 組み込みメソッドはテーブルである

値型メソッド（`'ab'.upper()`、`xs.map(f)`、`it.count()`、…）は1つの
テーブル`bmeth_specs()`で駆動される: `(name, argc)`ごとに1行の
`BMethSpec`が、receiverのタグマスク、引数ごとの宣言型、末尾の
オプション引数のデフォルト、任意のkeyword-onlyパラメータ、idを
持つ。コンパイラはこの行からreceiverの確認とパラメータチェックを
読み取り（`MethGate` → `ChkParam` → `BMeth`）、executorとLLVM変換
はidでswitchする。`BMeth`は行を指す: 組み込みはデフォルトを埋めた
行の引数を読み、同じ名前のreceiver自身のメソッドは呼び出しが書いた
`argc`個だけを受け取る。どのreceiverがどのarityでその名前を解決するかが
`ArityError`とメソッドmissのどちらになるかを決めるので、**specの
receiverマスクはその名前・arityを解決するreceiverの集合と厳密に
一致していなければならない** — マスクの外はすべてmissとして答え
られる。高階な形式（`map`、`filter`、`sorted(by:)`、…）は、
バインダーがパラメータを順に歩くのと同じ順で、まずcallbackパラメータ
を型チェックする。

namespace関数も1段上で同じ形を取る。直接の`Math.f(args)` — namespace
識別子がshadowされておらず、keywordがなく、位置引数の個数を正準
シグネチャが認める — は`NsGet` + `PropRaw` + `CallM`の
代わりに`nsfn_specs()`のidを持つ`NsCall`にコンパイルされ、両エンジンは
namespace closureのadapterが届いたであろうhelperへ1つのdispatch
（`culebra_runtime_ns_call`）で届く。helperのエラーには呼び出し自身の
位置が渡る。行が持つのは名前とidだけである: arityとパラメータの宣言型は
`canon_sigs_table.h`から読み、型付きパラメータは引数リスト全体が走った後に
その引数の位置で`ChkTypeAt`で検査する — closure trampolineと同じ順で
ある。LLVM変換はFloat系（`sqrt`、`sin`、`exp`、…、`abs`、`atan2`）を
数値タグの検査の背後にinlineする — helperが呼ぶのと同じCORE-MATHの関数
（`base/core_math.h`。`sqrt`だけはIEEEのsqrtがもともと正しく丸めるので
LLVM intrinsic）を呼ぶ — ので、タグが既知ならdispatchは畳まれて
呼び出しだけが残る。`min`、`max`、`clamp`、`f32`にも腕がある
（両方Longと、いずれかFloat）: helperの規則（`reduce_min_max`、`clamp`、
`scalar_bytes::round_f32`）を比較とselectで綴ったもので、
`tests/test_math_inline_arms.cul`が、emitterにタグの見えないオペランドを
通してhelperとビット単位で一致することを固定する。それ以外の綴り
（`Math?.f`、`let m = Math`、値としての`Math.f`、keyword）は汎用経路と
その診断のままである。

#### 宣言fieldの型と、読みがそれをどう使うか

クラスの宣言fieldの型は書き込みのたびに検査される（`docs/language.md`
§10）ので、型は推測ではなく答えである。*スカラ*（`Float`・`Long`・
`Bool`）は1つのtagで答える。それ以外の検査される注釈は
`FieldType::Named`で、slotは書き込みを検査する注釈
（`culebra::TypeAnnotation`）を持つが、1つのtagには決まらないので、読み
がそれに合わせてコンパイルされることはない。ただし注釈は、**次の**段が
読むfieldを持つクラスを名指すので（`field_class_in`）、`s.pos.x`は
`let p = s.pos; p.x`と同じだけ型付きになる。`Op::PropVal`はそれを`d`で運ぶ:
受け手が「宣言クラスがそのfieldをスカラ型で宣言している名前」のとき、
コンパイラがこれを埋める — クラスを名指す注釈を持つパラメータかローカル、
そのクラス自身のメンバ内の`self`、あるいはクラス型fieldを辿った次の段で
ある（`Compiler::declared_read_tag`、`culebra::class_fields_by_name`）。
`self.n += 1`の読みである`Op::PropWr`は、同じ答えを`d`で、DOTの位置を
持つconstの番号と並べて運ぶ（`Chunk::PropWrOperand`）。

LLVM変換がそれで何をするかが要点である。読みはslotのペイロードを
**定数**のtagとともに作るので、tag付きの値が負っていたものが全て
emit時に畳まれる: 読みが行うはずだったretain、statement末尾のrelease、
そして消費側のtag検査。`acc += p.x`はdouble phi上の`fadd`になる。
読み2回と乗算は8.2 nsから3.6 nsへ、読み1回は5.8 nsから2.0 nsへ。

入口の検査は値が*名乗る*クラスを見るが、Objectはどんなクラス名でも
名乗れる。そこでemitされる読みは、約束されたtagと実際のtagを比較し、
違えば冷たい`[[noreturn]]`のrejectを呼ぶ — 予測可能な分岐1つで、
2.0 nsのうち0.08 nsである。実行器は同じ命令に同じ問いを立てるので、
偽装された受け手は両レーンで同じ`TypeError`になる。
`tests/test_typed_fields.cul`がこれを固定し、`remove`が検査されるfield
を拒否すること（消えうるfieldは契約にならない）も併せて固定する。

入口の検査は名前を比べるので、読み手が注釈から受け取れるのは**名前**が
約束するものであり、1つの名前を持つものは1つとは限らない。2つのクラス、
あるいはクラスと並んでenum・enumのvariant・traitが同じ名前を持ち、その
インスタンスや適合する値も同じ検査を通る。そこで名前で引くレジストリ
（`culebra::class_fields_by_name`、読むのは`class_field_types_of`と
`class_field_classes_of`）は、名前ごとに、その名前で登録されたクラス全部が
同じ型で宣言しているfieldだけを保ち、クラスでないものがその名前を持てば
何も保たない（`culebra::register_class_fields`）。
`Compiler::settle_class_names`は、chunkを1つもemitする前に、コンパイル
全体の宣言を登録する（宣言で引く`FnAnalysis::class_fields`と
`FnAnalysis::enum_trait_decls`）。だから答えは、どの宣言が先にコンパイル
されるかにも、読み手がクラスより上にあるかどうかにも依らない。クラス自身の
メンバは名前を経由しない: `self`は宣言で読む。

stdlibの型は、どのレーンにも同じ形で届かなければならない。`@value`クラスは
宣言から登録する。焼き込み済みの入口を呼ぶレーンもその宣言はパースする
（`parse_baked_value_decls`）。それ以外の型は名前だけで知る
（`culebra::is_stdlib_type_name`: culebraソースのモジュールのクラス、組み込みの
trait、`Range`や`Generator`のようにネイティブに作られるオブジェクトが持つ
名前、そして`Any`）。プログラムのクラスがその名前、エラーのkindの名前
（`culebra::is_error_kind_name`: そのkindを持つクラスなしのObjectもその名前に
答える。この一覧をソースが発生させるkindに合わせておくのは
`tools/checks/check_error_kinds.sh`）、またはプリミティブ型の名前を持つなら、
その名前は何も約束しない。この一覧をソースに合わせておくのは
`culebra_preamble_cc`で、検査は片方向である: 一覧に無い型を宣言する
モジュールは焼き込みを拒否する。

登録は名前の答えを狭めるだけで、取り消されない。レジストリはコンパイルより
長く生きるので、REPLの後の行は前の行が宣言したクラスを読める。後の行が
同じ名前の2つ目のクラスを宣言すれば、それ以降にコンパイルされる読み手に
対して名前は狭まる。それより前にコンパイルされた読み手は、受け取った答えを
保つ。

`@value`のfieldが書けない名前は、モジュールごとに決まる。そのモジュールが
`@value`でないクラスに付けている名前で、宣言の場所は問わない。stdlibの値の
クラス（`Vector2`・`Vector3`）は名前で知っているので、lintはそれを宣言する
モジュールが解析される前でも受け入れる。ただし、モジュールがその名前で何も
宣言していない場合に限る。コンパイラ（`Compiler::module_root_`を渡して
`FnAnalysis::declared_types`に尋ねる）とlintは、同じモジュール根から同じ走査
（`culebra::collect_declared_type_names`）でモジュールの名前を読むので、両者の
判定はずれない。

#### パラメータの宣言型を、捨てずに保つ

同じ形の1段手前。パラメータの注釈は入口で検査される（`docs/language.md`
§14）が、検査はその答えを捨てていたので、本体は問い続けていた。
`Op::ArgTag`がそれを保つ: emitterはこれを検査の後、かつ「tagが既に
合っていれば検査を飛ばす」`JumpIfTag`の分岐の合流点より後に置くので、
どちらの経路もここに到達する。LLVM変換はtagを定数として書き戻し、
ペイロードには触れない。実行器は値からtagを読むので何もすることがなく、
その腕は配置が正しいことのassertである（`just test-assert`がスイープ全体を
これに対して回す）。

定数が買うのは「switchの代わりに腕1本」である。組み込みメソッド名は受け手の
型をまたいで共有される — `size`はString/Array/Object/Set/Tupleで解決するので
`emit_size_probe`は5腕とその合流を出し、合流を跨ぐ値は全て生存させられる。
tagを差し込むと型が名指す腕1本に畳まれる。`-O3`ビルド、300万反復での実測:
パラメータへの`s.size()`が4.28 → 1.31 ns、`Long`パラメータの`n * 2 + 1`が
2.99 → 0.49 ns。

`Function`は除外する（`__call__`を持つクラスが構造的に満たすので、単一の
tagを名指さない）。`mut`パラメータも除外する（再代入は再チェックされない）。
`tools/checks/check_param_tag_fold.sh`が生成IRで畳み込みを固定し、無注釈の
対照を自分で持つので、何も測っていない状態では通らない。

限界: **連鎖が畳まれるのは頭のtagが分かっているときだけ**。`trim`は既に結果を
`make_string`で作っているので、組み込みメソッドの戻りtagはLLVM変換の側に、
`CanonSig`が言えるより正確に既にある。頭が不明だと最初の呼び出しがmiss腕を
持ち、その結果はphiになる。定数と非定数のphiは定数ではない。だから
`CanonSig::return_type`を埋めても畳み込みは広がらず、攻められるのは頭だけである。

### 5.5 例外、`defer`、unwind

`try`領域は静的である: `Chunk::cleanups`内のスコープエントリが
`handler`のpcと`caught_slot`を持つ。すべての字句スコープ、ループ
本体、`try`本体、`match`の腕、`if` / `cond` / `?:`の腕は、閉じる際に
1つの`Cleanup`エントリを記録する（innermost-first順）。そのslot範囲、deferを宣言していれば
そのdeferマークslot、その時点で存在していたcellの数
（`cells_before`）、親を伴う。

`pc`でのthrowはスコープごとに解体される:

1. その文の実行中の一時値（`chunk_unwind_temps_at(pc)`。catchする`try`が
   確立するfloorより上）が解放される。
2. 各囲みスコープについて、内側から外側へ: 保留中のdeferをそのマーク
   まで実行し、自分自身のslotを宣言の新しい順で解放し
   （`release_order_by_rank`、通常出口と同じ順序）、`for-in`
   イテレータをそのrungで破棄する。
3. handlerを持つスコープでは、`culebra_runtime_try_translate`が
   例外を分類する: culebraのエラーはエラーオブジェクトとして
   実体化し、ユーザーのthrowは既に値を運んでいる — どちらも
   `caught_slot`に収まり実行はhandlerで再開する。foreignなC++例外は
   unwindを続ける。
4. フレームを去るときはフレーム自身のdeferを実行し、owned領域を
   1回解決し（`culebra_runtime_owned_scope_exit`）、再帰深度を
   減算する。

各段と各一時値の点が解放するものは、参照カウントの除去が終わった後に
コンパイラが作る表である（`rc_detail::plan_unwind`、`Chunk::unwind_slots`。
読むのは`chunk_unwind_run`と`chunk_unwind_temps_at`）。スコープのslot、
または点の一時値から、そこを通るどのthrowも参照カウントされる値を
持つと見つけ得ないslotを除いたものである。そうした値の解放は何もせず、
除去の前向きの走査（§5.2.1）は、slotがどこでそれを持ち得るかを
知っている。あるpcでのthrowは、slotを命令が見たとおりか、命令が
残したとおりに見つける。段は、その段を`Cleanup`チェーンが通るどれかの
pcで、slotを参照カウントされる値として見つけ得るとき、そのslotを残す。
値として読まれるslot（for-inのカーソルのrun、deferの印、caughtの
slot）、ライブラリのフレームの呼び出し箇所、一度でもcellになるslotは、
何を持っていても解放する。cellのポインタはLongとして載るので、先の
解放が残すnilが、後の段がスカラーをポインタとして読まないことを
保証している。フィールドのrunの文（§5.3.6）はrunのFloatを専用の
スコープに置くが、throwはそこを解放なしで通る。executor、
LLVM変換のpad、generatorのstack mapは同じ1つの表を読み、assertの
レーンはexecutorがunwindする場所でそれを確かめる: 表が除いたslotは
参照カウントされる値を持たない。デバッグ用のunitはすべてのslotを
残す。デバッガは一番上でないフレームのレジスタを書けるからである。
`--vm-dump`は各chunkのコードの後にこの表を出す。

handlerは`catch`節の並びで、`caught_slot`に対する`match`として
コンパイルされる — 腕の頭（`compile_arm_head`）は両者で共通である。
payloadを丸ごと束縛する節（`catch e`、`catch _`）はスロットの参照を
引き取り、検査をする節は借用して、節が値を受けた時点で解放する。
すべてを受ける節が無い場合、handlerは`CaughtPos`で始まる。これは
ガードが自前でthrowしてcatchする前に、値がどう届いたかを書き留める —
ユーザーのthrowならその位置、padがエンジンのエラーから値を作ったなら
その印である。handlerの末尾は`Rethrow`で、届いたときのものをもう一度
上げる（`culebra_runtime_rethrow_caught`）。ユーザーのthrowは同じ値が
その位置で進む。エンジンのエラーは、このhandlerが作ったObjectから
組み直したそのエラーとして進む: `CulebraError`とユーザーのthrowを
見分ける境界には`catch`が無かったときと同じものが届き、割り込みは
割り込みに戻る。これを値の形で決めないのは、エラーオブジェクトが
catchしたエラーの`throw e`で投げられる値でもあるからである。

`defer`本体は0-arityのクロージャであり、ランタイムのグローバルな
LIFO deferスタックに積まれる（`DeferPush`）。マークはフレームごと・
スコープごとに取られ（`DeferMark`）、`DeferRunTo`はそのマークまで
実行する。`try`は本体のfall-throughのdefer実行より前に自分の領域を
終えるので、try本体の正常な出口でthrowするdeferは自分自身の`catch`
から逃れる。

手順2の途中でdeferがthrowすると、その例外が進行中の例外を置き換え、
巻き戻しはそのスコープから置き換え後の例外で続く。`unwind`はそれを
`exception_ptr`として持ち、そのスコープの解放と外側の手順を最後まで
済ませ、途中のhandlerが引き取らなければフレームの末尾でre-raiseする。
`defer_run_to`がすでに置き換え後の例外をキャリアに入れ（置き換えられた
payloadの参照も終わらせ）ており、handlerが読むのはキャリアだけである。
唯一それを見ないhandlerはそのスコープ自身のもの — `try`本体のdeferは、
正常な出口と同じく、throwでの出口でも自分の`catch`の外にある。
プログラム終了はトップレベルの束縛を`__drop__`を発火させ
ずに解放する（`suppress_frame_drop`、`language.md` §17）。

### 5.6 コンパイラが拒否するもの

コンパイラはコンパイルできない構文に対して`Unsupported`をthrowし、
`compile_unit`はそれを`VmError`に変換する。関数リテラルの内側では
拒否は`compile_fn_chunk`が捕捉し、本体全体がそれをraiseするchunkに
なる。したがってモジュール自体はコンパイルを続け、その構文に実際に
到達する呼び出しだけが失敗する。コンパイラ自身の拒否は一握りの構造的な形 —
slot上限を超えるフレーム、深すぎるスコープのネスト、ループの外の
`break`／`continue`、前方参照のキャプチャ — である。さらに2つの形は
そこに届かない: or-patternの中のbinding alternativeはパーサが、effectの
本体の`defer`の中の`perform`はeffects変換が拒否するので、どのレーンも
同じように拒否する。

### 5.7 generatorはフレームを保持する

本体がyieldする関数（`fn name`、`fn`式、クラスのメソッド、traitの既定
メソッド）は書かれたままコンパイラに届き、そのchunkは
generatorになる（`Chunk::is_generator`）: 呼び出しはプロローグを実行して
イテレータを返し、本体は`yield`のたびにスタックを離れ、次のresumeで
戻るフレームの中で走る。

これを運ぶopcodeは2つ。`GenStart`はプロローグ — パラメータの束縛、
既定値の評価、型検査、`RecEnter` — の後に置かれるので、プロローグが
raiseするものは呼び出しがraiseする。`Yield a`はフレームを中断し、
`regs[a]`の`+1`はresumeした側へ渡る。`yield`式そのものの値はnilである。
どちらも`c`に、chunk内でのその中断点の番号（命令順に1から数える）を
持つ。そこで中断している間のフレームの状態であり、どのレーンでも同じ
番号である。

**closeはreturnである。** generatorは、フレームが中断している間に
イテレータがdisposeまたはdropされるとcloseされる。中断命令はそれぞれ
レジスタ`b`を名指し、resumeがそこに書く: 続行ならfalse、closeならtrue。
コンパイラはその命令の後に`JumpIfFalse b`を置き、その地点に書かれた
`return`がコンパイルされる出口 — 文の途中にある一時値、開いている
各スコープのdeferと束縛を内側から、フレーム自身のdefer、`Ret` — を
飛び越えさせる（`Compiler::emit_gen_suspend`）。したがってcloseは、
本体の`defer`をreturnと同じ順で走らせ、ローカルを同じ順で解放する。
それをするのはchunk自身の命令であり、unwinderは関与せず、3レーンが
1つのladderを共有する。本体からのthrowはフレームが終わるもう1つの
道で、これは通常のthrowである（§5.5）: 本体のdeferが走り、束縛が解放
され、generatorは終わる。

**stack map。** 中断しているフレームが所有するものは、中断の次の命令で
throwが起きたら解放されるものと同じである: そこで途中にある一時値、
続いて`Cleanup`チェーンを上る各スコープの段が解放するもの（§5.5の表）。
各slotはcellか値かのどちらかである（`chunk_gen_owned_slots`）。
`Chunk::gen_owned`はこれを中断点ごとに持つ — 点の数、各点の記録の開始
位置、記録（`JitGenPoint`）の並び。記録はフラグ、3つの個数、所有するslot
（各`slot * 2 + is_cell`）、そこで開いている`for`のカーソル、リテラルを
組み立てている途中のslotからなる。最後に、キャプチャを置くslotの一覧
（`_jit_gen_captures`）が1つ付く。組み立ては
`compile_unit`で、pcを動かしレジスタの所有者を決める除去パス
（§5.2.1）の後に行う。コレクタは中断フレームをこの表を通して読む
（`memory.md` §6.3）。

`yield from e`に専用の命令はない: コンパイラは`e`に対する`for`が行う
走査を、本体の位置に各要素の`Yield`を置いてemitする
（`Compiler::compile_yield_from`）。カーソル（`ForSlot`）は`for`と同じな
ので、その中断点でのcloseは、`for`の本体からの`return`と同じように、
走査中のイテレータを出がけに閉じる。要素の`+1`はカーソルから、
フレームをresumeした側へ直接渡る。

`yield`を拒否する場所は今も2種類ある（`generator_rules.h`）: `defer`
（closeがそれを走らせるので、再び中断できない）と、関数やメソッドの本体
でない場所（トップレベル、`|...|`ラムダ、`new`、`__drop__`）である。`try`や
`catch`の中の`yield`はフレームの普通のコードである: 領域はhandlerつきの
pc範囲で、resumeは同じpcからそこへ戻り、closeは`return`と同じように
そこを抜ける。yieldするメソッドは、フレームにレシーバを持つ普通のメソッド
としてコンパイルされ、yieldする`@value`のメソッドは呼び出し側に展開されず
呼ばれる（`is_straightline_body`）。

書かれたままコンパイルされた本体は、名前の束縛も文の実行も普通の
`fn`と同じで、§10.7がそれを保つ。

### 5.8 effectの本体もそのフレームである

`effect fn`と`handle`の本体は、generatorと同じようにフレームを保持する。
命令も、stack mapも、closeも同じである。effectの本体から呼ぶと
*computation*、つまりまだ始まっていないフレームが返る。その呼び出しは
レシーバに印（`kJitEffStart`）を持つ。印がなければ（普通のコードからの
呼び出し）、`GenStart`はフレームを`culebra_runtime_eff_enter`へ渡し、
これが呼び出しの位置で最後まで走らせる。だからeffect fnは、どこから
呼ばれても1つのchunkであり1つの値である。

**中断が求めるもの**は、yieldする値である。`perform`なら要求`[op, args,
at]`、effect fnの呼び出しならそのcomputationになる。ドライバ
（`rt/eff.inc.h`の`_jit_eff_drive`）は、入れ子に中断しているcomputationを
Arrayに底から順に持ち、一番上を進める。computationがyieldされれば積み、
フレームが返れば降ろして値を1つ下へ送り、要求は届く範囲の節へ渡す。

**答えは、その位置に届く。** resumeは値かthrowを送る（`JitGenSent`）。
命令の後半（`culebra_runtime_gen_answer`）が、値を`regs[a]`に置くか、その
場所でthrowする。だから本体の`try`、`defer`、解放は、effect fnのthrowにも、
節のthrowにも、ハンドラのない操作にも、普通の呼び出しと同じように働く。
abortも同じthrowで、どの`catch`も受け取らないシグナル
（`CulebraEffAbort`）を運ぶ。

**2回resumeするとフレームを写す。** 継続は中断した時点のスタックを持ち、
呼ばれるたびに写しを先へ進める（`JitEffFork`）。写しはそれ自身が1つの
computationである。写すのは、stack mapが名指すレジスタと、computationの
変数ごとの新しいcellで、cellはそこに届くclosureの写しが共有する。cellは
自分がどのcomputationの変数かを番号で持つ（`JitCell::computation`）ので、
effectの本体の中の`handle`は、その外側の変数を全forkのものとして残す。
リテラルを組み立てている途中のArray・Tuple・Objectは、できている所までを
写す。それらはstack mapが挙げる（`Chunk::gen_filling`）。キャプチャのcellを
借りているレジスタは、フレームの参照には数えない。mapはそれをchunkに1度
だけ挙げ、写しは自分のclosureから取り直す。computationの変数に届かない
多重定義のfnは1つの値のままなので、中断の後で1つのforkが宣言した節は、
全forkのものに加わる。`for`のイテレータは、フレームだけが持っていて、状態が
すべてその値であるとき（`_iter_is_its_values`）に写す。それ以外は共有し、
写しのカーソルの`kForDisposed`を立てるので、どのforkも閉じない。

末尾resume節とabort節は継続をキャプチャせず、中断しているフレームの上で、
nativeスタックの上を走る。

## 6. executor

`vm::Exec`はラベルのアドレスを並べた表を引いてディスパッチする。各腕は
`switch`が共有する1箇所へ戻るのではなく、腕ごとに自前の間接jumpで次の
opcodeの腕へ飛ぶ。共有された1箇所はプログラムが実行する全opcodeを見るので
どれも学習できないが、腕ごとの分岐点はそのopcodeの次に来るものだけを見る
ので、たいてい行き先は1つに決まる。表はopcodeで引くので、並びは`Op`列挙の順そのものである。行を足さずにopcodeを増やせばstatic_assertが落ちる。しかし、**行の位置が違う**ことは言語の側では捕まえられない。ラベルのアドレスは定数式ではなく、表に自分で添字を書かせられないからである。並びを保つのは`tools/checks/check_vm_dispatch_table.sh`で、
書き下された唯一の並びである`kNames`と突き合わせる。

各腕は`do { … } while (0)`である。これが、書き換えではなく改名で済ませる
仕掛けになっている: 腕がもともと持っていた`break`は今もその腕を出る意味の
ままで、入れ子のループの`break`はそのループに掛かり、腕を出るのは通常の
スコープ脱出のままなので、腕が作ったもののdestructorも走る。ラベルと
gotoを裸で並べた形にはこの性質がない — 生きたスコープからcomputed gotoで
飛び出すとdestructorが飛ばされ、switchには無かった漏れになる。

`run_frame`はフレームのレジスタウィンドウを機械スタック上の可変長配列として確保
し（chunkの`num_slots`からサイズを決めるので、小さな関数は小さな
フレームしか払わない）、プロローグでパラメータ・receiver・`fn`
ハンドルを束縛して（`bind_params`）`dispatch`に入る。このウィンドウが
C++スタック上にあるのはコレクタのためである: 保守的スキャンが登録なしに
すべてのレジスタをrootとして見つけられる。

プログラム自身のコードの呼び出しは`run_frame`に入り直さない。呼び先を
コンパイラが解決した場合（`Chunk::call_targets`）も、実行時に分かる場合
（メソッド、変数に入ったFunction、dispatcherが選んだoverload、
コンストラクタ。`call_dynamic`）も同じである。`dispatch`が呼び先のフレーム — `VmFrame`の記録、その
レジスタ、所有スタックのmark — をRuntimeの`VmStack`に積み、同じループの
まま走り続ける（`enter_inline`）。`Ret`がそれを降ろして呼び出し側を再開
する（`leave_inline`）。これはLuaと同じ形である: ネイティブコードからの
1回の進入につきC++の活性化は1つで、その下のculebraの呼び出しがどれだけ
深くても変わらない。呼び出しにC++のプロローグも機械スタック上のレジスタ
ウィンドウも要らず、throwはC++のフレームを越えずにculebraのフレームを
越え、再帰の上限は機械スタックの許す量ではなく言語が定めた値になる。
`VmStack`はヒープ上のメモリなので、機械スタックのスキャンでは歩かれない。そこで`Exec::prepare`が`vm_stack_roots`をインストールする。コレクタはスタックをフレームごとに歩き（各記録が自分のブロックの長さを持つ）、各レジスタのpayloadをrootの候補として取る。規則は機械スタックのスキャンと同じで、タグでは絞らない。cellスロットの`JitCell`やfor-inカーソルのクロージャは、中身と無関係なタグで載っているからである。

次のものは`run_frame`を通る。

- デバッグセッションのフレーム（`run_frame`のguardがスタックを保つ）
- segmentより大きなchunk
- ネイティブコードからの呼び出し（コールバック、演算子のメソッド、
  インスタンスを組み立てる側が呼ぶ`new`の本体）
- キーワード引数の付いた呼び出し
- 別のプログラム（REPLの前の行）のクロージャと、その呼び出しだけが持つ
  クロージャ

ループは命令ポインタだけで回り、unwinderのために各dispatchでそれを
フレームに書き込む。途中で読み戻すことはなく、これがpcを各命令の
クリティカルパスから外している。

### 6.1 クロージャとtrampoline

executorのクロージャは本物の`JitClosure`であり、`fn_ptr`は
`Exec::trampoline`である。executorのクロージャは全部この1つの番地を
共有するので、どのchunkを解釈するかを言うのはクロージャの`meta`である。
キーワード解決器が読むパラメータのメタデータは`VmChunkRef`の先頭
メンバで、その後ろに`VmFnDesc`（`{program, chunk}`）がある。ネイティブ
コードはVM関数を変換済みの関数と全く同じ方法で呼ぶ。クロージャを
部品から組み直す側（isolateの受け取り側、遅延名前空間のレジストリ）は
もともと`fn_ptr`・フラグ・`meta`を写していて、それで全部である。
captureは本体自身のものだけで、変換済みのクロージャと同じ配列に
なる。

そのクロージャが何であるかを知るのに、フックも第二の入口も要らない。
getter本体であることはchunkの性質なので、`MakeClosure`がchunkから
読み取り（`chunk_closure_flags`）、両レーンともクロージャの構築子に
渡す。クロージャは`JIT_CLOSURE_GETTER`を生まれた時から持っている。
コードの番地ではこれに答えられない。解釈実行のchunkはすべて1つの
`fn_ptr`を使い、`Runtime`と一緒に解放されたJITのアリーナは次の
`Runtime`に渡されるからである。クロージャが持つので、答えは値と一緒に
isolate境界も越える。

descriptorは不変でプログラムのものなので、クロージャごとのカウントも
持ち主も要らず、cellでなくクロージャの`meta`に載る（chunkのすべての
クロージャで1つのcellを共有するのは誤り: 1つのプログラムのクロージャは
複数のisolateで同時に実行されることがあり、`JitCell`の参照カウントは
単なる`int64_t`である）。だから両レーンはクロージャに同じオブジェクトを
確保し、`GC.stat().rc_objects`は一致し、refcountレーンのdifftestの
許可リストは空である。

### 6.2 throw

`run_frame`は`dispatch`を`catch (...)`で包み`unwind`を呼ぶ。これは
§5.5のテーブルを歩き、handlerで再開するかフレームをカウント解除
してre-raiseする。その上に積まれたインラインのフレームも同じhandlerの
中で、上から順に巻き戻され（`unwind_frames`）、1つずつ降ろされる。
スコープの巻き戻し中に`defer`がthrowすると、その例外が下のフレームに
とっての進行中の例外に置き換わる。`unwind_frames`は自分のhandlerの内側から再帰するので、置き換えた例外が次の`run_frame`の`catch`に見えるものになる。

捕捉されなかったエラーはエンジン境界（`run_prepared`）でフォーマットされる。ユーザーの`throw`はどのレーンでも同じ`uncaught: …`の行になり、位置を持たない
`CulebraError`は最後に公開されたop位置から埋め戻される。interruptは
そのどちらにも届かない: `culebra::Interrupted`という基底を持たない
独立の型なので、エラーを報告するために書かれたハンドラはそれを
捕まえる型を名指せない。スクリプト側への届き方は変わらない —
padの分類はC++の型ではなくpending carrier（§5.5）を通す。

ユーザーの`throw`そのものは、C++のフレームを`culebra::CulebraException`
として越える。これも同じ理由で基底を持たない: ライブラリの失敗のために
書かれたハンドラ（`catch (const std::exception&)`）が、スクリプトの値を
うっかり受け取ることはない。スクリプトのコードを走らせて、その失敗を
自分で止めるネイティブコードは`culebra_runtime_call_from_host`を通す。
そこで値のthrowは構造化されたエラーになる。どちらの型でも閉じられない
のが`catch (...)`で、これは2つのratchetが読む: runをホストするファイルを
見る`check_interrupt_discipline.sh`と、ツリー全体を見る
`check_thrown_value_discipline.sh`。投げ直さないcatch-allには、そこで
interruptが（または値のthrowが）どうなるかの注記をハンドラに置かせる。

culebraのどれでもない例外（ネイティブが外に出したC++例外、
`NSException`）は、どのpadも分類せず、どの`run_frame`も投げ直すので、
rootまで進む: `main`、AOTのbootstrap、isolateや`Parallel`のワーカーの
settle、あらゆる`SizedThread`の本体。どれも本体を`run_root`
（`base/root_guard.h`）の下で走らせ、途中のスコープがdeferを走らせた後で、
その例外をstderrに名指ししてabortする。そこにハンドラがなかった頃は、
executorの最後の投げ直しは`std::terminate`へ行き、JITのそれはフレームの
cleanup padの末尾から抜け落ちていた。`check_root_guard.sh`が、すべての
rootを`run_root`の上に、それ以外のスレッドをculebraのコードの外に保つ。

ライブラリのうちCulebraで書かれたモジュールは、`__raise(kind, message)`で
エラーを発生させる。これはnativeのモジュールが投げるのと同じ
`CulebraError`を投げるnativeで、モジュールがどちらの言語で書かれていても、
ライブラリが発生させるものは1種類になる。`check_error_kinds.sh`は、
エラーをObjectとして投げるライブラリのソース（モジュール、組み込みtraitの
既定メソッド、変換器が書くコード）と、Stringとして投げるもの（モジュール）
を拒否する。`__raise_at`は位置も受け取る。すでに位置を持つエラーのためのもので、Kauaiは、
曲が持ち込んだ音を作るときに起きたエラーを、文面の前にその音の名前を付けて、
同じ位置で発生させ直す。

ライブラリの中で起きたエラーは、ユーザーがそのライブラリを呼んだ位置を
報告する。コンパイラはライブラリのソース（`<stdlib>`のpreamble、
`<builtin>`のtrait、`culebra test`の`<test>`のambient）から取る位置すべての
行に`kLibraryLineBit`を立てる。このため印は既存の経路をそのまま通って運ばれる。経路とは、chunkの位置、LLVM変換の定数、公開される呼び出し位置、引数位置、carrierである。ライブラリの関数はprologueで
自分を呼んだ位置を控え（`PosSnap`で`Cleanup::site_slot`へ）、フレームの段でその位置を`culebra_runtime_reanchor`に渡す。ユーザーの行を持たないまま（ライブラリの印の付いた位置か、位置なしのまま）フレームを抜けるエラーは、控えた位置がユーザーのものであれば、その位置を持つ同じエラーに置き換わる（throwする`defer`が置き換えるのと同じ。位置を持たない割り込みは割り込みのまま）。控えた位置にも印があれば、その位置が属するライブラリのフレームに任せる。executorの
`unwind`とLLVM変換のframe padは同じ段で同じヘルパーを呼び、ヘルパーは
carrierしか読まないので、JITのpadにC++の再検査は要らない。名前空間のbuilderは
呼び出しから入らないので位置を控えず（`JitBorrowedCallSite(0, 0)`）、それを
起動したexecutorの`NsGet`が自分の位置へ付け替える。

位置なしのエラーを埋める公開されたop位置は、後から読まれる。catch pad
（`culebra_runtime_try_translate`）やエンジンの境界で読むときには、それを
公開したライブラリのフレームはとうに戻っているかもしれない。そこでこの読み手は、
印の付いた位置を位置なしとして扱う（`_jit_backfilled_op_pos`）。付け替える
ライブラリのフレームを持たないプログラムやホストへ渡るエラー（isolateの
`join()`、`culebra_runtime_call_from_host`）は、残った印を落とす
（`drop_library_pos`）。フォーマッタも、印の残った位置は位置なしで表示する。

控える位置は、読む呼び出し位置が正しい限りでしか正しくない。runtimeは
自分でもclosureを起動する: 演算子のdunder、キーの`hash`/`eq`、getter、
`__str__`、イテレータの`next`。そうした起動はどれも、公開されたop位置を
呼び出し位置として貸し（`JitBorrowedCallSite`、`_culebra_invoke_method*`と
反復の起動のすべての周り）、そこへ到達しうる入口はどれも先に自分のop位置を
公開する — 演算子と添字のヘルパーは自分の`line`/`col`から、ネイティブの
trampolineと組み込みメソッドの腕は呼び出しから、`Disp`・getterの読み出し・
`ForNext`は命令から。deferの本体と`__drop__`は位置を貸さない: それを囲む
ライブラリのフレームが付け替える。

エラーのtrace（`e.trace`、未捕捉の報告の下に並ぶ行）は、エラーが作られる
ときにスタックから読み、コードが走る間はそのために何も残さない: 呼び出しは
自分が誰かを書かない。`CulebraError`のコンストラクタとユーザの`throw`が
それを取る（`capture_error_trace`、rtの`_trace_capture`）。executorの
フレームはpcと一緒にヒープにあり、いちばん内側のフレームはRuntimeの
`VmStack::top`で、dispatchがそれを自分の`top`として保つ。どのループも
（`run_frame`、ジェネレータの再開）それを自分のベースフレームにし、
置き換えたフレームをそのベースフレームに持たせる（`VmFrame::outer`。
いちばん外側のループではnull）。`Exec::trace_runs`はそこから、各フレームをそのpcで、
`parent`を、ループのベースでは`outer`をたどって歩く。
コンパイル済みコードのフレームは機械スタックにある: unwinderが戻り番地を
並べ、それぞれがloweringの書いた行テーブル（`Lowering::TraceDebugInfo`）を
通して自分の呼び出しを名指す。ユーザコードのchunkごとにtrace用の名前を
付けた関数が1つあり、各命令はその位置にある。インライン化は呼ばれた側の
位置を呼び出しの位置の下に残すので、最適化が畳んだ呼び出しも見える。JITは
リンクする各オブジェクトを、リンカがそのコードの各部分を置いた場所とともに
取っておき、そのコードを通る最初のエラーでDWARFを読む（`jit/trace_dwarf.h`、
`TraceCodeMap`）。戻り番地はオブジェクトの中のそのバイトへ引き戻し、
シンボルは通さない。リンカはコードを残したままシンボルを落とすことがある。バイナリは
読むための行テーブルを持たないので、`culebra build --error-trace`がそれを
表に読んでプログラムの隣にリンクする（`build_trace_object`）。フラグが
なければ、loweringは行テーブルを書かず、表もそれを読むコードもリンクされず、
エラーはtraceを持たない。表（`TraceTable`）の行は、戻り番地の指すものが
関数のコードの中で変わるところにある。行はコードの中の呼び出しと同じくらい
多いが、行の言うことは繰り返しなので、呼び出しは、それがインライン化された
先の呼び出しとともに1度だけ書き、行は前の行からの2つのLEB128の差（オフセットと、
呼び出しの番号）で書く。64行ごとに自分のオフセットを持つブロックが始まり、
探すときはブロックを二分探索するので、関数がどれだけ長くても復号するのは
1ブロックまで。executorの歩き方と行テーブルは、chunkのコードを同じように読む
（`trace_scope_step`）: 関数のフレームは`RecEnter`から数え（既定値の式の
括弧を含む）、プロローグのチェックは自分のフレームを見せない。chunk 0は
最後に来た`ModuleEnter`のモジュールのもので、このopはコードを走らせない。
代わりにraiseが辿る分を払い、それは深さとともに伸びる。JITのオブジェクトの
コードを通る最初のraiseは、その行テーブルも読む。各フレームはファイルと
関数（`Chunk::trace_file`、`trace_function`。ライブラリのコードはなし）を
名指し、それはプロセスの間ずっと生きるようinternする（`TraceNames`）ので、
traceはそれを作ったプログラムやisolateより長く生きられる。それを保留中の
キャリアに載せて`catch`（`JitErrorTrace`。最初に`e.trace`を読んだときに
Arrayにする）か、それを表示する境界まで運ぶ。各フレームの位置はその
フレームが今いるところ（している呼び出し）で、最も内側はエラー自身の
位置。ライブラリのフレームは飛ばし、`defer`本体のフレーム
（`Chunk::trace_continues`）は、その下で走っているフレームの代わりになる
（`TraceBuilder`）。再送出は起きたときのtraceを保つ: `Rethrow`はタグ・
値・位置が投げられたものと同じなら保留中のtraceを使い（ガードがその後に自分の値を
投げて捕まえていれば上書きされているので、誤ったtraceではなくtraceなしで
先へ渡す）、エンジンのエラーのObjectは作り直す`CulebraError`にtraceを
持ち帰る。

### 6.3 safepoint

ループは`Safepoint`をemitする。これはプロセス全体のwakeフラグ
（Ctrl-Cとisolateごとのcancel）をpollし、`Interrupted`をthrowする。
wasmではコレクタは、dispatchマクロの中の別のpollで全命令の前に動く（§9）: 閾値超過は
pending flagを立てるだけであり、executorは次の命令境界でcollectを
行う — そこではすべてのフレームの生きた値がスキャンの見えるレジスタ
ウィンドウの中にある（機械スタック上か、rootのフックが覆う`VmStack`
上か）。

### 6.4 デバッグ対応

`Debug::Step`でコンパイルすると、ユーザーソースのすべての文が
`DbgStmt`をemitし、これがスレッドローカルな`DbgState::hook`を
呼ぶ。`run_frame`は入口で`DbgFrame`（program、chunk、レジスタ
ウィンドウ、pc）をpushし、すべての出口でpopする。追跡中のセッションは
インラインのフレームを作らないので、culebraのどのフレームにも
`run_frame`がある。`Debug::Break`は
`debugger`文が必要とするものだけをemitする。通常の実行
（`Debug::Off`）はどちらもemitしない。

### 6.5 generatorのフレーム

`GenStart`（§5.7）はフレームをスタックから外す。レジスタウィンドウとowned markを`JitGenFrame`（`rt/gen.inc.h`）にコピーし、ウィンドウをクリアして（値はもうフレームのものである）、returnと同じようにその命令から出る。返る値は、フレームがぶら下がるオブジェクトであり、これがプログラムの持つイテレータである。フレームはprogram、chunk、戻るべき
pcを記録する。

`Exec::gen_resume`がそれを戻す: 機械スタック上のウィンドウに
レジスタをコピーして（フレーム側はクリアする）、markもコピーして、中断命令の`b`
レジスタにcloseフラグを書き、保存したpcからdispatchに入る。`Yield`では
dispatchがyieldされた値を持って戻り、レジスタはフレームへ帰る。
レジスタに入っていないものが3つ、一緒に動く:

- **defer。** deferスタックは`Runtime`ごとに1本のLIFOで、markは高さで
  ある。中断するフレームの未実行のdeferはスタックから切り取って
  フレームに持たせ、resumeでpushし直し、そのpcで開いているスコープの
  defer markレジスタを高さの差だけ動かす（`gen_rebase_defers`）。
- **再帰の深さ。** resumeは1フレームとして数え、yieldで数え戻す。
  数えるのは何かを動かす前なので、resumeでのRecursionErrorはフレームを
  中断したまま無傷で残す。
- **呼び出し元の位置。** ライブラリのフレームが公開する呼び出し位置は、
  いまresumeした側のものになる（`culebra_runtime_gen_resnap_site`）。

owned stackは何も要らない: そのmarkは高さでなくidである。デバッグ
セッションでは、resumeされたウィンドウを`DbgFrame`としてpushする
（§6.4）ので、本体の中で止まると、本体がresumeした側の上に見える。

イテレータのメソッド（`iter`、`has_next`、`next`、`dispose`、および
オブジェクトがプログラムに出ていくときに束縛される`__drop__`）は、すべての
generatorが共有する1つのmeta（`_jit_gen_meta`）上のnativeで、それぞれ
レシーバから自分のフレームを引く。`has_next()`は本体をresumeして値を
1つ先読みする。`--jit`でもビルドしたバイナリでも同じもので、違うのは
フレームのresumeの仕方だけである（§7.3）。

## 7. LLVM変換（lowering）

`vm::Lowering`（`jit/lowering.h`）は`VmProgram`をchunkごとにLLVM IRへ
変換する: 各chunkはJitFn ABIを持つ1つのLLVM関数になり、各レジスタは
mem2regがSSAに昇格させるエントリブロックの`alloca`になり、各`Insn`
はいくつかのIR命令かランタイムへの呼び出しになる。executorがヘルパー
を呼ぶところで、LLVM変換は`struct JIT`上の対応するemitter
（`emit_arith_step`、`emit_comparison_i1`、`value_to_bool`、
プロパティのインラインキャッシュ）を呼ぶ — したがってある構文の
dispatchは1回定義され2回消費される。

LLVM変換を共有する2つのエントリポイントがある: `run_program`は
モジュールを構築し最適化し（`JIT::optimize_module`、既定の`-O2`
パイプライン）、`JIT::exec`経由でORCに渡す — isolate-joinと
teardown-collectのガード、捕捉されなかったエラーの変換はここに
ある。`build_object`は`TargetMachine`のオブジェクトファイルと、
`__culebra_main`を`libculebra_rt.a`内の`culebra_aot_bootstrap`に
渡すC言語の`main`をemitする（`deployment.md` §1）。
`deployment.md`が公開するembedding名 — `JIT::run`、
`JIT::run_modules`、`JIT::build_object` — はこれらの上で定義
されている。

変換されたプログラムのために、ホスト側に登録するものは何もない。キーワード呼び出しが解決の根拠にするパラメータメタデータは、モジュールのグローバルとしてemitされる（`param_meta_global`。それを必要とする最初の`MakeClosure`サイトでemitする。`CreateGlobalString`が挿入ブロックを必要とするためである）。そのおかげで、同じLLVM変換がオブジェクトファイルに対しても使える。

`--jit-faststart`はIRパイプラインを飛ばしバックエンドの高速パス
を使い（`JIT::apply_fast_codegen`。2つのレベルは一緒に動く）、
object cache（`JIT::FileObjectCache`）はコンパイルしたものを残す。
`culebra`コマンドでは既定で有効（`JIT::cache_by_default`）、組み込み
では`CULEBRA_JIT_CACHE`を設定したときだけ有効で、justfileはレシピの
下で無効にしている。objectには2つのキーから届き、どちらのキーも、それが飛ばさせる
段が読むはずだったものだけでできている:

| キー | 中身 | ヒットで飛ぶもの | 有効な範囲 |
|---|---|---|---|
| ソースキー（`source_key_for`） | LLVM変換後のモジュールのbitcode、最適化レベル、このバイナリのパス・サイズ・時刻、`backend_identity`（下記） | IRパイプラインとバックエンド | それを書いたバイナリ |
| objectキー（`object_key_for`） | 最適化後のモジュールのテキストと`backend_identity`: バイナリが持つLLVM、ホストCPU、`kBackendKnobs`の設定 | バックエンド | このモジュールをこのバックエンドに渡すすべてのビルド |

大きなプログラムは、いくつかのobjectに分けて並列にコンパイルする
（`JIT::split_into_parts`、`JIT::optimize_parts`）。パイプラインと
バックエンドは、1つのモジュールに1スレッドしか使わないからである。
1分割あたり`kPartInstructions`を超えると、`kMaxParts`を上限に関数を
振り分ける。ある関数と、それが直接呼ぶもののうち`kJoinCalleeInstructions`
未満の小さなものは同じ分割に置き（エントリからの呼び出しは除く）、
パイプラインが小さな呼び先に推論する属性が呼び出し側のコードに届く
ようにし、大きいまとまりから順に詰める。この境はinlineの限度ではなく
釣り合いのつまみである。LLVM変換した関数どうしのinlineは起きず
（Kauaiの関数間の直接呼び出し665か所は`-O2`の後も残る）、多くの関数が
呼ぶ小さな呼び先はそれらを全部つなぐので、500を1,000にするとKauaiの
58%が1つの分割に入った。各スレッドは1つのbitcodeを自分のコンテキストに
遅延読み込みし、担当する関数の本体を持つ。グローバルは、それを使う
コードが1つの分割にしかなければその分割が、そうでなければ分割0が
定義し、定数は畳み込めるように写しを持つ。公開するのはほかの分割が
使うものだけで、分割をまたぐ参照はスナップショットと同じ間接参照を
通る（`refer_to_other_object`）。分け方はプログラムだけで決まるので、
同じ種類の機械なら同じobjectになる。`tests/jit_parts_test.sh`が1にする
`CULEBRA_JIT_PART_SIZE`は、ソースキーに含まれる。分割した
プログラムは分割ごとにobjectキーを持つ。ソースキーはその全部を並べ、
ヒットには全部が要り、objectキーは変わらなかった分割のバックエンドを
飛ばす。LLVM変換したモジュールは分割のコンパイルの前に解放し、その
メモリをOSに返す（`os_release_free_heap`）。終わった分割が解放した
メモリも、スレッドと同じ数の分割が終わるごとに返す。スレッドは
それぞれ自分のarenaから割り当てるので、ほかのarenaの空きページは
最大使用量を増やすだけになる。`kMaxReoptimizedBlocks`を超えるトップレベルは、
プログラムの大きさによらず、これらとは別に専用の分割を持つ（後述）。
`--emit-llvm`と`--jit-faststart`はモジュールをまとめてコンパイルする。

`culebra build`も、どの`-O`でも同じ規則でプログラムを分け、分割ごとに
1つのobjectを書き、システムのリンカがつなぐ（`JIT::ObjectLink::linked`、
次の段落）。M1 Proでは、18,000行のプログラムのビルドが109秒から36秒に
なり、メモリの最大使用量は半分で、できたバイナリの速さは変わらない。
`--error-trace`では、各objectが自分の関数の番地の配列を持ち、全部のobjectの
行テーブルから1つの表を作る（`trace_dwarf::trace_table`）。埋め込み側が呼ぶ
`JIT::build_object`は、渡された1つのファイルに書くので、分けない。

焼き込み済みのプリアンブルも、CMakeLists.txtがモジュールの分割数を
宣言したもの（`_baked_parts_<Name>`）は同じように分け、分割ごとに1つの
objectを書く。1スレッドで焼くモジュールがビルドの最後尾になるからで、
Kauaiはまとめて46秒、8分割で13秒だった。最適化後のコードの差は
737,000命令のうち264命令（分割をまたぐ呼び出しから見えない属性と引数）
である。分割はORCが読み込むのではなく、システムのリンカがドライバと
`libculebra_rt.a`にリンクする（`JIT::ObjectLink`）。ある分割が公開する
記号はhiddenで直接参照され、2つのモジュールの分割が1つのイメージの中で
ぶつからないよう`<entry>.<name>`という名前になる。`.`があるので、
`culebra_*`に合う公開記号の一覧にも載らない。
`tools/checks/check_baked_preamble.sh`は、そうしたモジュールを2つ使う
プログラムをビルドして走らせ、ドライバがその記号を1つも公開しないことを
確かめる。

`run_program`はLLVM変換の後でソースキーで尋ね
（`JIT::cached_objects`）、ヒットすれば保存されたobjectをリンクして
モジュールは読まずに捨てる。ミスならパイプラインを走らせ、object
キーでもう一度尋ねる（`JIT::keyed_object`）。このときobjectキーを
ソースキーの下に記録し、モジュールをその名前にする — バックエンドが
走ることになった場合にcompile layerがobjectを保存する名前である。
ソースキーは、変換に入ったものの一覧ではなく変換後のモジュールから作る
ので、変換の入力（ソース、`--debug`、環境変数）を入れ忘れることがない。
LLVM変換・ランタイム・パイプラインへの変更は、objectキーに入れなくてよい。変更の結果はモジュールのテキストに現れるからである。テキストに現れないのはバックエンド自身なので、その素性を明示してキーに入れてある。LLVMについては、CMakeがリンクしたライブラリの印（`CULEBRA_LLVM_BUILD_ID`。パッケージのsnapshotは同じ版数のままライブラリを差し替える）を使う。バックエンドの設定については、`tune_backend`がそれを適用するのと同じ表を使う。エントリは名前の隣に書いてからrenameで置き、ヒットは時刻を更新するので、追い出されるのは最も長く読まれていないエントリである。missのあと、キャッシュを`CULEBRA_JIT_CACHE_MAX_MB`の下に収める（ディスクのブロック単位で数える）。編集したプログラムや作り直したバイナリは古いエントリを二度と読まない。そこで、Goのビルドキャッシュが5日使われなかったものを消すのと同じく、5日読まれていないものは上限と関係なく消す。この走査は全エントリをstatするので、これもGoのキャッシュと同じく、ディレクトリに置いた印で、共有する全プロセスを通じて10分に1回までに抑える。コンパイルのたびに13.5万エントリを走査していたゲートでは、走査がコンパイルより長くかかっていた。
`tests/jit_cache_test.sh`が、どちらのキーでヒットした実行もcold
startの実行と同じであることを、2つのバイナリにまたがって保っている。
そしてfaststartもcacheも、coldな`--jit`の
起動が安い理由ではない: プログラムが名前で呼ぶstdlibモジュールも、
どのプログラムも登録する組み込みtraitも、そもそもモジュールの中に
無い（§2、焼き込みpreamble）ので、変換されるのはユーザーの
コードである。距離のほとんどはこれで稼いでいる — `let x = 1`が
変換されるIRは既定の`-O2`で21行である（`--jit --emit-llvm`）。
`Lowering::build_preamble_object`
は同じLLVM変換をモジュールごとのエントリ名で走らせたもので、ビルド時
に`culebra_preamble_cc`が実行する。`lower_program`は`__culebra_main`を
プログラムが名前で呼ぶ焼き込みエントリそれぞれへの呼び出しで開き、
シンボルはレーンのリンクが供給する — JITはドライバの表から定義し
（`JIT::define_baked_preambles`）、ビルドされたバイナリはアーカイブ
メンバーを引く。

起動の残りが何に使われているかは`CULEBRA_JIT_TIME_PASSES`で読める:
4つのフェーズ（lower・optimize・codegen・run）と、IRパイプラインと
バックエンドそれぞれについてのLLVM自身のパス別レポートである。
cacheがあるときの`key`は、ソースキーを作る時間である。
分割したプログラムは1分割ずつ順に計り、`split`のあと、全分割の
パイプラインとバックエンドをまとめて`optimize`と報告する。
cacheのヒットは`cached`と報告される — ソースキーが答えたときは
`optimize`の代わりに、objectキーが答えたときはその後に（分割した
プログラムはどちらでも`optimize`の代わりで、全分割がヒットしたとき
だけ）— そして`codegen`はobjectのリンクになる。
`tests/`のどのファイルでも実行は数msで、残りの大きい方の半分は
バックエンドにある。フラットなスクリプト — 1つの関数で、トップ
レベルのスロットとthread-stateポインタがその全体にわたって生きて
いる — はそのほとんどをregister coalescerに使う。呼び出し
サイトごとのそれらのコピーを、interval全体に対して1つずつjoinする
からである。`JIT::tune_backend`はこれをLLVMの
`large-interval-freq-threshold`（16。LLVMの既定は256）で抑える。`tools/bench/`
のthroughputの行は動かない。ホットループ自身のコピーが先にjoin
されるからである。この上限はrefcountガードの形に敏感で、
`emit_tag_is_refcounted`でsentinelタグを`& 31`で畳む形（サイトごとに
2命令少なく、モジュールは5%小さい）にすると同じファイルのcoalescerが
1.2sから9.2sになる。範囲テストはそのために残している。

起動が遅くなるもう1つの形は長い関数である。どの文もunwindとreleaseの
経路で数十のブロックに降ろされ、パイプラインの両側のいくつかのパス
（CorrelatedValuePropagation、InstCombine、coalescer、greedyのレジスタ
割り当て、control-flow optimizer）は関数の大きさより速く重くなる。
13,500ブロックの277行の関数は13s、48,000ブロックの関数は74sかかった。
そこで`run_program`は、パイプラインの前に`JIT::cut_big_functions`
で`kMaxOptimizedBlocks`（4096）を超える関数を`optnone` + `noinline`にする。
clang自身の関数単位の`-O0`と同じ形で、IRのパスは`OptNoneInstrumentation`
（`optimize_module`はそのためにこれを登録する）を通してその関数を飛ばし、
バックエンドはFastISelで命令を選ぶ。ただしレジスタ割り当てはモジュールで
1つなので、greedyのままである。モジュールの残りはこれまでどおり最適化される。上限が数えるのは実行され得るブロックで、
どこからも届かないブロック（loweringが`return`の後に出すコードなど）は
先に取り除く。277行の関数は2.5sで起動し、`-O2`より約4割
遅く走る。Float演算は、上限を越えると算術の並びの写し（後述）も
なくなるので、もっと遅くなる。フライトモデルの接地の計算（5,379ブロック）は、
1回4.6 µsかかる（最適化すれば1.4 µs）。`DropSettledRefcounts`は必須のパスなので、そこでも走る。
焼き込むpreambleは、どの関数にもパイプライン全体を通す。
コンパイルはビルドのときに1度払うだけで、stdlibにもこの線を超える関数が
ある（kauaiのパーサー、synthの`lower`）。
`tests/jit_big_function_test.sh`がこの切り分けをIRから読む。

`culebra build`もどの関数にもパイプライン全体を通すが、
`kMaxReoptimizedBlocks`（16,384ブロック）を超えるトップレベルだけは別で、
`--jit`でも`culebra build`でも`JIT::cut_big_top_level`が-O0のままにする。
全部のモジュールのトップレベルは1つの関数で、SROAは変数ごとにそのブロックを
たどり直す。ある3Dゲームのもの（変数14,000個、256,000ブロック）は、20分の
ビルドのうち15分をそこで使っていた。これはプログラムの大きさによらず単独の
分割に入れて、速いバックエンドでコンパイルする（`JIT::compiles_fast`）。
greedyのレジスタ割り当てにかかる時間は、関数の大きさより速く増えるからである。
それはこのビルドのうち4分を占め、今のビルドは90〜114秒になる。`--jit`の起動では
約80秒を占め、速いほうでは12秒で済む（M1 Pro）。そのようなトップレベルに
直接書いたループは約2倍の時間がかかり、フレームは大きくなって（このゲームで
1.1 MB。メインスレッドは8 MB）、捨てた値をより多く残す（`memory.md` §6.2）。
ほかの関数を速いバックエンドに回さないのは、このフレームのためで、再帰する
関数は再帰の上限より先にスタックを使い切る。分割にほかの関数を入れないのは、
最適化器が手を入れたパッドに対して速いレジスタ割り当てが正しくないからである
（理由は`apply_fast_codegen`にある）。

大きさだけでは、プログラムが毎ステップ呼ぶ関数と1回しか走らない関数
（コンストラクタやトップレベル）を見分けられない。そこで、上限を超えた
関数は、プログラムが何度も呼んだところで最適化し直す。どのコードに
コンパイルの費用を払うかを、JVM、.NET、V8と同じく、実際に走ったもので
決める形である。その関数へのすべての経路（直接の呼び出し、closureが
持つコード、自分自身の再帰）は`<f>.entry`を通り、`<f>.entry`は`<f>.code`が
指すコードへ末尾呼び出しで飛ぶ（`JIT::reach_through_code_pointer`）。
上限の処理の前に、`JIT::snapshot_for_reoptimizing`が、降ろしたままの
関数を`<f>.opt`という名前でbitcodeに書き出す。直接の呼び出しで届く関数と、
読む定数は、available_externallyの写しとして一緒に入れるので、その
パイプラインはプログラム全体のパイプラインと同じものをインライン化し、
畳み込む。それ以外の参照はプログラム自身のシンボルの宣言になり、
プログラムのパイプラインが手を入れる前に、写しの側がそのシンボルを
externalにする。アドレスに意味のない定数は宣言にせず複製するので、
プログラムの側では今までどおり同じ中身の定数とまとめられる。-O0の本体は、
モジュールのリンクの後にホストが`<f>.calls`に書いた数から呼ばれるたびに
1を引き（`JIT::count_calls`。allocaを静的に保つため入口のブロックの末尾に
置く）、0にした呼び出しがその関数を実行の`JIT::Reoptimizer`に渡す。
Reoptimizerは写しをプログラムと同じ最適化レベルで同じLLJITにコンパイルし、
そのコードを`<f>.code`に書く。すでに-O0のコードに入っているフレームは、
そのまま最後まで走る。オブジェクトのキャッシュは、写しを、それを取った
実行のオブジェクトの横に置く。source keyが当たったときは、自分で降ろした
モジュールを捨ててそのオブジェクトをリンクするので、そのオブジェクトと
名前の合う写しから最適化し直す。写しから作ったオブジェクトも、写しを
変換後のモジュールの代わりにして、プログラムと同じ2つの鍵でキャッシュする。IRは設定に依らないので、キャッシュしたオブジェクトは
どの設定にも使える。
`CULEBRA_JIT_REOPTIMIZE_CALLS`が回数（100）、`CULEBRA_JIT_REOPTIMIZE`が
コンパイルを走らせる場所である。既定では専用のスレッドで走り、その間も
プログラムは進む。`wait`では回数に達した呼び出しのスレッドで走るので、
次の呼び出しから最適化したコードになる。ベンチとテストはこれを使う。
`off`では走らせない。先に実行が終わったとき（returnでも、巻き戻さない
`Sys.exit`でも。後者は終わる前に走らせる後始末がコンパイルを止める）は、待ち行列を
捨て、走っているコンパイルの残りの省略できるパスを飛ばす。始まった
バックエンドは最後まで走る。`kMaxReoptimizedBlocks`（16,384）を超える関数は
-O0のままである。generatorの本体は再開のたびに入り直すので、最初の
コードのままにする。トップレベルのように1度しか入らない関数は、回数に
届かない。最適化し直すと、フライトモデルの地上の1ステップは3.6 µsになる
（-O0では6.7 µs、事前にビルドすれば3.7 µs。x86-64、`just build`）。
コンパイルは4.4 sかかり、上限の処理と写しは8 sの起動のうち0.1 sである
（`[jit-time] reopt`と`cut`）。

長い関数のブロックが何でできているかは`CULEBRA_JIT_BLOCK_STATS=<n>`で
読める。LLVM変換が作るnブロック以上の関数ごとに、2つの表をstderrに出す。
1つ目はブロックを作ったものごとの数で、ブロックを作ったのはそのブロックを
生んだバイトコード命令の変換か、プロローグ、ジャンプ先、unwindのパッドの
どれかである。それぞれに、その命令を変換した数と、ブロック名を並べる。2つ目はブロック名ごとの
ブロック数と命令数である。数えるのはパイプラインに入る前の、変換した
ままのIRで、`--jit -O0 --emit-llvm`が出すものと同じである。277行の関数
ではunwindのパッドがブロックの4分の1近くを作り、mini-culebra・mini-js・
mini-lua（`examples/languages/`）の最大の関数では52〜76%を作っていた。

このパイプラインのうち1つのパスはLLVM変換自身のものである。
4つのrefcountヘルパーはそれぞれガードで始まる — 値の2つは
`_is_refcounted_value_tag`とnullペイロードに対して、cellの2つは
nullのcellに対して。したがってそれを満たす定数で到達する呼び出しは
何もしない。emitされたモジュールの中でランタイムは不透明な宣言なので、
LLVMはそれを見ることができない。しかもそうした定数の多くはemitter側
ではなくオプティマイザ自身の産物である。`-O0`ではテストファイル1本が
1つも出さない — その時点でタグはまだレジスタslotからのloadだからで、
パイプラインが確定させるのはSROAがそのslotから昇格した`Long`、素の
呼び出しが渡す`TAG_NO_SELF`のレシーバ、直接参照だと判明した捕獲の
nullのcellである。そこで`JIT::DropSettledRefcounts`が、パイプラインの中でそれらの呼び出しを落とす（LLVMのARC optimizerの縮小版）。落とすのは各`InstCombine`の後と、末尾でもう1度である。ループのpeelingとvectorizerは、どのpeephole回も見ないタグを確定させるからである。消えるのはコードだけで、その呼び出しがしたはずのことは、どのレーンでも何もない。peepholeが黙って
止まっても他の誰も気づかないので、`optimize_module`は生き残りが
ないことをassertする（§10.2）。

ここまでは、定数で確定するタグの話である。フレーム経路で普通なのは、実行時まで分からないタグのほうで、解放される仮引数、レシーバ、スコープが畳むslotがそれにあたる。これらはどれも、「この値は何も所有していない」と教わるためだけに不透明なヘルパーを呼ぶことになる。そこで解放のemitter
（`emit_value_release`）はヘルパー自身の検査をIRで先に置く:
参照カウントするタグはすべて32bitのマスクに収まるので、所属判定は
シフト1回であり、呼び出しはその後ろに入る。ヘルパーは自分の検査を
持ち続ける — これは速い経路であって契約ではない — し、emitterの時点で
分かるタグはその場で答えるので、確定した解放は畳むべき分岐すら出さない。

その分岐は全解放サイトのIRになる。これが代償の側で、
`tests/test_core.cul`では最適化後のモジュールが3割ほど増え、`--jit`が
最初の命令に到達するまでの時間が1.5倍近くになる。executorは何もlower
しないので、払うのは`--jit`と`culebra build` — スループットのために
選ばれた2レーンである。

線を超える関数は、片付けのパッドではこれを払わない。パッドはスコープの
slotを解放し、投げうる箇所ごとに、そこで置き去りにする文の一時値も
解放する。だから長い関数の解放の箇所の多くは例外の経路にあり、そこでは
検査は何も得をせず、1箇所につき2ブロックかかる。emitterはパッドの検査に
印（`culebra.pad_release_test`）を付け、線が決まった後で
`JIT::settle_pad_release_tests`が、線を超える関数では印の付いた検査を
ヘルパーの呼び出しだけにする。残った印は`optimize_module`が外すので、
最適化する関数は、`--jit`でも焼き込むpreambleでも`culebra build`でも、
これまでと同じIRでパイプラインに入る。最適化する関数で検査を残すのは、
すべてのパッドから外すと、ループ本体のIRは変わらないのにgreedyのレジスタ
割り当てがループの入口で多くspillし、`tools/bench/value_physics.cul`の
scalarsの行が12.0から17.0 ns/opになったからである。線を超える側では、
277行の関数は12,700ブロックでなく10,300ブロックでバックエンドに渡り、
mini-culebra・mini-js・mini-luaの最大の関数は36〜56%少なくなる。277行の
関数のモジュールの読み込みは、optimizeとcodegenで2.82秒から2.65秒に、
mini-culebraは48秒から40秒になる。

文の一時値は例外である。その段（`vm.temps.rel*`）は、最適化する関数でも
そうでない関数でも、ヘルパーの呼び出しだけにする。段は投げる箇所の間で
共有されるので、検査は1段につき2ブロックと、それをつなぐphiを作っていた。
一時値から外しただけで、`dev/look.cul`の`--jit`の翻訳は108秒から98秒に
なり、`value_physics.cul`と`vector_loop.cul`の各行は動かない（スコープの
パッドは検査を残す。上のscalarsの行が頼っているのはそちらである）。

値として読むプロパティ（宣言の型のない`PropVal`、
`JIT::emit_property_value`）は、プログラムが最も多く書く読み出しの形に
してある。サイトのキャッシュが形を知っているObjectの自分の欄は、その場で
読んでretainする。それ以外 — 束縛するFunctionや発火するgetter、protoの
欄、キャッシュの外れ、Objectでない受け手 — は、`culebra_runtime_prop_value`
の1回の呼び出しにする。これはexecutorの`PropVal`そのもので、キャッシュを
更新する`prop_get`を通り、続けて`bind_method_value`を通る。
`emit_property_get`のインラインのprotoの腕は、呼び出しがするメソッドの
読み出し（`MethGate`）のために残す。値としての読み出しがそこでFunctionを
見つけても、どのみちヘルパーで束縛するからである。宣言された欄から
コンパイラが型を決めた読み出しは、確かめたviewそのものになる。
束縛するものもretainするものもないscalarで、executorと同じである。
277行の関数は13,500ブロックから12,700に
なり、そのモジュールの読み込みは3.3秒から2.9秒になった。最適化しないときの
1ステップは空中で8.3から6.7 µs、地上で15.0から13.6 µsになった。
`tools/bench/ops.cul`で増えた行はなく、getterの行は25から17 nsになった。

パイプライン自前のもう1つのpassは、Floatの運ばれ方に関するものである。`Value`はFloatを`i64`のペイロードに持つので、ループがFloatを運ぶphiは`i64`になる。入ってくる辺は`bitcast double`で、使う側はすぐに`bitcast`で戻す。整数レジスタと浮動小数レジスタが別のマシンでは、これは毎反復、ループのクリティカルパス上でレジスタを往復させるmoveになる。`InstCombine`にはこれを畳むfoldがあるが、すべてのincomingが、他に使用者のいないbitcastである場合にしか働かない。ここでは同じbitcastを2つ目のphi（解放のために値を保持する文の一時変数）も使うので、最も効くはずのループでfoldが発火しない。
`JIT::PromoteFloatPhis`は代わりにphiの連結成分単位でこれを行い、
入り口には定数とpoisonを許し、bitcast to double以外の使用箇所には
bitcastを1つ戻して払う — LLVM自身のfoldが発火したときに残すのと同じ
境界で、この形ではunwind経路に落ちる。ループpassがphiの形を確定
させた後、最後に走り、出ていくbitcastが入ってくるものと同数以上の
ときだけ変換する。ただし数えるときは、それぞれがどこに置かれているかで
重みを付ける — ブロック頻度が言うとおり、ループ本体のbitcastは毎反復
払うが、unwind経路のものは一度も払わないかもしれない。1つずつ数えると、
最も素朴な形で変換を見送っていた: 関数の中の`while`がFloatを1つ運ぶ
だけの形で、冷たい2つの使用箇所（戻り値のstoreとunwindのrelease）が
ループ自身の1つを上回り、そのループは`for`で書いた同じループの4倍
遅いままだった。健全性はincoming側の検査だけで担保される:
どの辺も既にdoubleを運んでいるか、ビット単位でdoubleとして
解釈し直せる定数である。つまりphiの型は変わるが値は変わらない —
どこかで整数やポインタとして読まれるペイロードは`i64`のphiのまま
残る。`optimize_module`は変換後もモジュールがverifyを通ることを
assertし、`tools/checks/check_float_carry.sh`がその結果をemitされた
IR上に固定する — このpassが黙って止まっても他の何も気づかない
からである（§10.2）。

フィールドや配列、型のない引数から読んだ値は、どのコンパイラにも型が
分からない。その値の演算は2つの被演算子を判定し、整数の腕、doubleの腕、
ヘルパーの呼び出しを1つのphiにまとめる。その合流で型が失われるので、
次の演算はまた判定する。loweringはこうした演算の並びを丸ごと扱う。
`Lowering::arith_runs`が1つのブロックの中で2つ以上続く演算を見つけ
（間にコピー、解放、数の定数を挟んでよい。呼び出しやプロパティの読み出しで
並びは切れる。型付きのop（§5.2.1）は畳む判定を持たないので、数えずに
並びに入れる）、loweringはその並びを、入力（並びが書く前に被演算子として
読むスロット）に対する1つの判定の下で2回出す。1回目はふだんどおりの
コードで、2回目は入力がすべてFloatのときに通る同じコードである。
2つの写しは命令ごとに同じ出力なので、結果もエラーもその順序も食い違い
ようがない。判定の下では型を忘れる合流へ戻る道がないので、パイプラインは
各演算の判定を畳み、素のdouble演算だけを残す。並びの中にジャンプ先は
ないので、walkはその範囲を巻き戻すだけでよい。ふだんどおりの写しを先に
出すので、そのブロックと例外の着地点は写しが無いときとまったく同じ場所に
できる。2つ目の写しを畳むのはパイプラインだけなので、パイプラインの無い
lowering（`-O0`、`--jit-faststart`）は写しを作らない
（`lower_program`の`optimized`）。ブロック数の上限は関数を写しを除いて
数える（`JIT::arith_versions`）ので、写しだけで関数が上限を越えることはない。
上限の内側の関数は写しを残し、越えた関数からは写しを取り除く
（`JIT::drop_float_copies`）。1呼び出しで20回のFloat演算は、フィールドからで42.7から
16.0 ns、型のない引数からで36.8から13.8 nsになった（x86-64、`just build`）。
フライトモデルの1ステップは空中で2.86から2.04 µs、地上で8.12から
6.91 µsになった。地上では接地の計算が上限を越えている（事前にビルドすれば
3.7 µs）。`tests/*.cul`全体で、最適化後のIRは0.04%、JITの
コンパイル時間は0.35%増えた。`tools/checks/check_arith_runs.sh`が
この畳み込みを固定する（§10.2）。

もう1つ、バックエンド自体に触るノブがある。AArch64のearly
if-conversionは小さな`if`の腕を分岐の確率に関係なく`fcsel`に
投機し、その腕がループの持ち回るFloatへ代入していると`fcmp`と
`fcsel`がループのクリティカルパスに乗る。`tools/bench/vector_loop.cul`
のscalars行はこれに1stepの6分の1を払っていた一方、Vector2行の腕は
大きすぎて変換されず、払っていなかった。`JIT::tune_backend`がこの
passをtarget initの2経路の両方で切る。x86は元から走らせていない。
実際に払っていたのはJITだけで、JITはhostのCPU向けにコンパイルする一方
`culebra build`はCPUを指定せずgenericになりこのpassは発火しない。
つまりAOT側の呼び出しは今何かを直すためではなく、レーンがずれないように
するためにある。切れているかどうかはIRに現れないので、
`tools/checks/check_early_ifcvt.sh`がJITの出したobjectを読み戻して
確かめる（§10.2）。

### 7.1 LLVM変換の中の所有権

LLVM変換のC++は、すべての一時的な`+1`を`JIT::Owned`に保持する。
これは正確に1回消費されなければならないmove-onlyのRAIIハンドル
である。そこから読み出された値は消費されたベーシックブロックに
`Pinned`される。throwしうる呼び出しは`invoke`としてemitされ、
呼び出しの期間だけ生きているハンドルを関数のunwind-tempプールへ
spillする。`memory.md` §4が全体像である。cleanup padは
`JIT::CleanupPad`で構築され、そのデストラクタがunwindを継続する
edgeをemitするので、領域は継続されずに開かれることがない。
handlerだけが例外を開き（`emit_handler_prologue`）、
`tools/checks/check_eh_balance.sh`がそれをemitされたIR上で検証する。

呼び出しがメモリ経由で受け取るもの、返すもの（引数、ポインタ経由で
返る結果、ランタイムヘルパーのValue）は、関数ごとに1つの領域
`JIT::CallArea`を通るので、フレームは呼び出しの数で大きくならない。
`with_call_area`が領域を埋め、呼び出しをemitし、埋めたところを消す。
`take_call_result`と`with_call_out_pair`はresult slotを読んで消す
（`open_call_result`、`close_call_result`）。消去は、Valueごとに
1つの、slotのアラインメント8でのvolatileな16バイトのnilのstoreである
（`clear_values`。最適化器が走るところでは、slotとともに16に上げる）: 窓全体を1つのstoreで消すと、SROAが切り出した断片に
ベクタのアラインメントを与え、スタックの16を超えてしまう。例外の辺の
ためには、`emit_call`が各landing padに、そこへunwindするinvokeが
開いていたものを記録し（`note_call_area_unwind`）、`lower_chunk`の
最後の`settle_call_area`がそれをpadの最初で消すので、通常の経路は
そのために何も払わない。同じsettleがLLVM変換したIR上で規則を検査し
（`call_area::breaches`、`include/jit/call_area_rule.h`）、
`check_call_area_survivors`が最適化されたモジュールを検査する
（`call_area::survivors`）。どちらもassertが有効なとき、または
`CULEBRA_JIT_CHECK_CALL_AREA`が設定されているときに走る（§10.2）。
規則と、コンパイル済みフレームがそれでも持ち続けるものは`memory.md`
§6.2にある。

### 7.2 unwindの形

LLVM変換はexecutorのテーブル（§5.5）をブロック単位で写す:
スコープごとに1つのcleanup pad（`vm.scope.k`。関数のフレームも含む）
があり、それぞれが外側のスコープのpadへ続く。throwは最も内側の
スコープのpadに着地し、そのpadがスコープのunwindのrun（§5.5）を
宣言の逆順に解放する。padは着地点と本体（`vm.scope.k.body`）の
2ブロックからなる。スコープ自身の範囲からのthrowは着地点に届き、
内側のスコープは分岐で本体へ続く。throwがフレームに着地するのは、
スコープがどれだけ深く入れ子になっていても1回で（culebraのものでない
例外を先へ渡す`try`は、分類を閉じるrethrowでもう1回加える）、
フレームのpadで1回re-raiseして出ていく。1つのフレームのスコープ間で
re-raiseすると、そのたびに新しい2フェーズのunwindになり、同じフレームで
また止まる（`check_eh_balance.sh`がそれを拒む）。slotはnilで始まるので、
初期化されなかった束縛の解放は何もせず、
束縛ごとの入口は要らない。throwが放棄する文の一時値だけが共有の下降
チェーンを持つ: 異なる集合ごとに1つのpadを得て、prefixによってrung
（`vm.temps.rel{N}`）を共有し、足元（`vm.temps.done`）で1回だけ
スコープのpadへ分岐する。`try`スコープのpadは、自分の解放の後に
例外を分類する（`emit_classify_tail`）。これはexecutorが使う順序と同じ
である。

ステップのdefer実行は、padの中でただ1つの`invoke`である。そのunwind
edgeはrelay（`emit_landingpad`の`replaces`モード）で、領域が運んでいた
例外をそこで終わらせ — その場で開いて閉じる。それが例外オブジェクトを
解放する — 置き換え後の例外を領域のslotに入れてステップに戻るので、
padの残りはその例外で走る。`try`スコープはどちらのedgeから来たかを
phiで読み、自分のdeferが投げた置き換えは分類せずに先へ渡す。

landing padに生きたまま入る値はspillされなければならない —
unwinderはcallee-savedレジスタしか復元しないので — したがって
throwする可能性のある呼び出しを多く持つ関数は、`-O2`でレジスタ圧を払う:
バイトコードのレジスタファイルはSSAに昇格されており、変換された
コードがループで速く走るのも同じ事実による。

検討したがやっていないこと: フレーム内のどの`try`の外にもあるpadを、
`resume`で終わる`cleanup`のlandingpadにできる。Clangがデストラクタに
出す節である。phase 1はそのフレームを素通りし、深さdのthrowが引く
unwind情報は26 + 8d回から24 + 6d回ほどに減る。`cleanup`はphase 1が
上にhandlerを見つけたときにしか走らないので、C++からコンパイル済み
コードへ入るすべての経路が、rootだけでなく、`catch (...)`で終わって
いなければならない。それを構造で保つ設計: C++がコンパイル済みコードを
呼ぶ5か所に型付きの関門を1つ置き、コンパイル済みの入口を不透明な
ハンドルに入れて関門を迂回する呼び出しをコンパイルエラーにし、
障壁はスレッドの一番外側のコンパイル済み入口にだけ、thread-localな
フラグで置く。C++からコンパイル済みコードへ入るたびに障壁を置くと、
そこでre-raiseして1回の通過ごとに約7回引くので、コールバックが
ライブラリを通るプログラム（`map`、ソートのキー）では得が消える。
JITのthrowに残る大きな費用はtraceで、コンパイル済みコードは
フレームポインタの鎖を持たないため、`capture_error_trace`がunwinderで
スタック全体を歩く。深さ4のthrowの約22%にあたる。ABIが鎖を保証する
ところ（macOS arm64）でのフレームポインタによる走査が次の候補である。

### 7.3 generatorの本体

generatorのchunk（§5.7）は2つのLLVM関数になる。`__vm_fn_N`は
クロージャが名指すJitFnで、rampである: `culebra_runtime_gen_ramp`を
1回呼ぶだけで、これが本体のプロローグをramp自身のスタック上の
レジスタで走らせ、本体が`GenStart`で出たら、それを新しいフレームに
移してイテレータを返す。したがって引数は、executorと同じく、何かを
確保する前に受け取られる。
`__vm_gen_N`は同じ`lower_chunk`を通したchunkで、フレームの
`JitGenRegs`を指す7番目のパラメータを持つ。普通のchunkとの違いは
5箇所である:

- レジスタは`alloca`でなくフレームのレジスタ配列へのGEPで、owned
  markも同じ。したがって中断時に何もコピーしない
- entryブロックは、フレームに保存した状態での`switch`で終わる。
  中断点ごとに1 case、defaultはプロローグである
- `GenStart`と`Yield`は中断点の番号をstoreして`ret`する
- resumeが入るブロックは、padが戻す先の再帰の深さをstoreし、そのpcの
  cleanupチェーン（中断点ごとに静的に決まる）のdefer mark slotに
  deferスタックの移動量を足し、ライブラリのフレームなら呼び出し位置を
  公開し直し、`b`レジスタにcloseフラグを書いて次の命令へ分岐する
- `for-in`カーソルのnativeな6フィールドは、entryブロックのallocaでは
  なくフレームのscratchワードに置く

LLVM変換がレジスタの外に持つその他のもの — 引数のslab、unwind用の
一時値プール、例外slot — は1命令の中で完結するので`alloca`のままで
ある。cleanup padは変わらない: closeはそこに届かず（§5.7）、本体からの
throwはどの関数とも同じようにpadを使う。chunkのstack mapはprivateな
定数（`__vm_gen_owned_N`）としてrampに渡る。ビルドしたバイナリには
問い合わせる`Chunk`がないからである。

resumeの後にフレームから読み直したレジスタはtagが分からないので、
resumeに続くループは、普通の関数の同じループなら畳み込まれるtag
dispatchを持ち続ける: 300回のyieldの間に3000万回のFloat演算を回す形が
0.55秒、普通のループは0.12秒（`just build`）。

## 8. セッションとホスト

executorは、プログラムのトップレベルの束縛がそれを作ったプログラム
より長生きしなければならない場面、あるいはすべての本体をコンパイル
することがレイテンシしか買わない場面のエンジンである。LLVM変換
レーンにはREPLもデバッガもユニットテストホストもない。

### 8.1 セッション

`vm::ReplSession`（`vm.h`）はトップレベル名ごとに1つのcellを持ち、
unboundセンチネルを保持した状態で鋳造され、GC rootとしてpinされる。
`repl = true`でコンパイルされた1単位（`compile_repl_line`、
`compile_session_modules`）は自分のトップレベル名を`ReplCell`
（ある名前のセッションのcellをロードする）と`ReplBind`（3つの
mutabilityモードで宣言/代入する）を通じて束縛する。これにより後の
入力はそれらを見ることができ、前に構築されたクロージャは後の入力
がそこに格納するものを見る。`ReplCell`は各使用箇所で持ち上げず
再emitされる: 束縛はスコープ全体に及ぶがこの命令はそうではなく、
ある`if`の腕の内側で最初に言及された名前は、別の腕が実行されても
なおロードされなければならないからである。

`vm::Session`（`vm/session.h`）は両方のセッション消費者が必要と
するものを加える: 保持されたプログラム群（クロージャは自分の
プログラムを指すdescriptorを通じてそのバイトコードに到達するので、
セッションが実行したプログラムは生き続けなければならない）、
1回限りのbuilt-in traitsプロローグ、そして**stdlibデルタ**である。セッションは一度に1つの入力しか見ないので、各入力は、前のどの入力もまだ登録していないものだけを登録する。同じビルダーを2回登録すると、名前空間の2つ目のインスタンスが作られてしまうからである。何を選ぶかは、その入力だけでなく、セッションの入力がそれまでに名指したすべての名前から決める。trait単位（§2）は、1行に1メソッドずつ名指しされることがあるからである。

セッション単位の関数リテラルは、自分が束縛しない名前を、本体から名前で引かずに**cellとして捕獲する**。名前で引く本体は、それを走らせるスレッドの上で引くことになるが、isolateや`Parallel`のワーカーには、セッションも、そのcellを作った`Runtime`も無い。クロージャがスレッド境界を越えるときに運ぶのはfn_ptrとキャプチャであって、名前は運ばない（§3.4）。
キャプチャは束縛の`shadowed_builtin`フラグを一緒に運ぶので、まだ未束縛
のセルは「その名前のstdlibグローバル」を意味し、読むスレッド自身の上で
解決される。sendableの表現にはそのセンチネルの種別があり、だからその
ようなキャプチャも越えられる。代償は相異なる自由名ごとに1つのキャプチャ
で、stdlib名も含む — 実測でクロージャの生成1回あたり約30ns/キャプチャ。

破棄は構築と逆順に走る。セッションのcellは、保持されたプログラムより先、
`Runtime`より先に返される。cellの解放はculebraのコード（`__drop__`の本体）
を走らせ得て、そのコードはプログラムを指すdescriptorを通じてバイトコード
に到達するからである。`release_all`はマップを走査せずdrainする。`__drop__`が
カーソルの手前にcellを鋳造し得るためである。

REPL（`cli/repl.h`）は1行ずつ`Session`に送り込まれるものであり、
最後の文の値はセッションの結果cellから反響される。

### 8.2 `culebra test`

ユニットテストランナー（`test_runner.h`）は9個のメソッドからなる
`TestHost`インターフェースの上でエンジン非依存である — ファイルを
実行する、グローバルを読む、ArrayやObjectを歩く、関数を呼ぶ、現在の
throwを説明する。そして`VmTestHost`（`cli/test_engine.h`）は自分の
`Session`からそれらに答える。`test`と`parametrize`はculebraソース
（`src/preambles/test_ambient.cul`）であり、したがってホストが読み
戻すレジストリはプログラムが構築した普通のArrayである。各ファイルは
セッション単位としてコンパイルされ、これがランナーが実行後にその
ファイルへコールバックできる理由である。値はホスト自身のstoreへの
インデックスとしてインターフェースを越え、使用したテストが終わると
マークまで解放されるので、fixtureの`__drop__`はそのテストが捕捉した
出力の中で正しく発火する。

**ファイルは1つのプログラムである。** 各ファイルは自分の`Runtime`
（名前空間キャッシュとクラス/オーバーロード登録簿が住む場所）、自分の
セッションとcell、自分のエントリスクリプト（`Sys.script`、および
`Dir.embedded(...)`が基準にするディレクトリ）、自分のisolate join
ガードを持つ。そしてランナーは、全ファイルを先に読み込むのではなく、
そのスコープが開いている間にそのファイル自身のテストを走らせる。
ファイルがトップレベルに書いたものは次のファイルには届かない。
ファイルは`import`できる: そのモジュール一式が1つのセッション単位
として走り、リストにpreambleがsplice済みでなければ
`Session::run_modules`が自分でstdlibデルタを要求する。

この検査は`tests/*.cul`の全部をランナーに通し、終了コードとファイル数の
両方を検査する — これらのファイルは`test(...)`を登録しないので、
`passed`はカバレッジについて何も言わない。スイープ全体でセッションの
スコープ規則を通す唯一のレーンである。対称性スイープは同じファイルを
スクリプトとして走らせる。

doctestランナー（`doctest_runner.h`）はセッションを必要としない:
`(name, code) → {ok, kind, message}`という`BlockRunner`を取り、
`main.cc`がエンジンごとに1つ供給し、各ブロックに新しい`Runtime`を
与える。

### 8.3 デバッガ

`cli/dap.h`はDAPプロトコル、ブレークポイントテーブル、pause/resumeの
状態機械、出力の転送を保持し、`DebugEngine`（`cli/debug_engine.h`）を
通じてエンジンに6つの質問をする: run、frames、variables、has_name、
evaluate、set_variable。`VmDebugEngine`は`Debug::Step`でコンパイル
し、chunkのテーブルから答える: `slot_debug`の生存区間は、`pc`で
停止しているフレームがどの名前を見られるか、その値がどこにあるか
を語る（slot単独では答えられない — 同じインデックスがあるスコープ
では一時値で次のスコープでは束縛になることがあるため）。
`DbgState::frames`がコールスタックである。

すべてのクエリは*停止しているデバッギースレッド上で*、stopフックの
内側から実行される: フレームのレジスタウィンドウはそのスレッドの
機械スタックであり、`Runtime`とコレクタはスレッドごとだからである。
`evaluate`と`set_variable`は式をフレームの束縛に対するREPLの1行
としてコンパイルする（`vm/debug.h`）。これが`set_variable`の
`ImmutableError`がただで手に入る理由である。

### 8.4 embedding

`vm::Embed`（`vm/embed.h`）はC++ホストAPI（`deployment.md` §2）で
あり、自分が実行するスクリプトより長生きする束縛を持つセッション
である。これによりホストはソースを実行してからグローバルを読んだり
関数を呼んだりできる。`vm::Value`は境界を越える値の所有ハンドルで
あり、すべてのretainとreleaseはその内側に留まる。各`Embed`は自分
自身の`ReplSession`を持ち、すべての呼び出しの間それをswap inする
ので、1つのスレッド上の2つのembedは何も共有しない。

値の操作面はexecutor自身のopcodeが呼ぶのと同じランタイムヘルパを
通る。`Value::operator[]`と`at()`は`Op::Index`の、`set()`は
`Op::IndexSet`のディスパッチであり、ホストの読みはスクリプトの読みと
同じKeyErrorを投げ、ホストの書き込みも同じ`mut`フラグに従う。Object
とArrayは参照なので、読みが返すのはコピーではなく親が持つその値で
ある。`Embed::eval`は失敗を整形テキストではなく`CulebraError`で返す
入口で、`Session::run_reported`が押し込むメッセージの横に構造化された
エラーを残しているために成り立つ（整形すると種別と位置は1行に
畳まれてしまう）。

## 9. ビルド構成

`CULEBRA_JIT_ENABLED`は「LLVMがリンクされている」ことを意味する。
これは`jit.h`、`jit/lowering.h`、`stdlib/bindings.h`の`declare_runtime`
メンバ、AOT bootstrapをガードする。それ以外 — ランタイム層、
コンパイラ、executor、stdlib、セッション — はこれなしでビルド
できるので、LLVMなしのビルド（JITオプションoffの`cmake`、
`just build-no-jit`）はレーン1つの完全なエンジンであり、
`--version`はそのバイナリがどのレーンを持つか（`vm`か`vm+jit`か）
を告げる。`just test-no-jit`は単にリンクを確認するのではなく、
その構成を実際に実行する。

AOTランタイムアーカイブ（`libculebra_rt*.a`、`src/runtime/`）は
ドライバと同じヘッダを、ビルドされたプログラムがリンクするライブラリ
にコンパイルする。LLVM変換が名指す`culebra_runtime_*`シンボル集合
は両方に存在しなければならない（`tools/checks/check_jit_host_symbols.sh`、
`tools/checks/check_rt_archive_tls.sh`）。さらに、base archiveが
解決するものはそれをリンクするプログラムが供給できるものでなければ
ならない — そこから機能側の外部ライブラリを参照すると、その機能を
名指していないプログラムのリンクが壊れる
（`tools/checks/check_rt_archive_backend_free.sh`）。

Playground（`playground/wasm_main.cc`、`em++`でビルド）はwasm上の
executorである。2つのプラットフォーム上の事実がこれを形作る。
1つ目は、`Runtime`がページごとではなく実行ごとに作られることである。名前空間キャッシュが、それを構築したプログラムを指すからである。2つ目は、保守的コレクタがwasm localsを見られないことである。wasm localsは線形メモリの外側にあり、レジスタの退避もそれらをそこへspillしない。そこで`gc::kDeferToSafepoint`（`__EMSCRIPTEN__`でのみon）の下では、inlineでのcollectを一切走らせない。閾値を超えてもフラグを立てるだけで、executorが命令境界で`safepoint_collect()`をpollする。さらに、helper-to-userのすべての呼び出しは`_jit_invoke`を通り、その`SafepointUnsafeScope`が、2つのVMフレームの間で中断しているヘルパーが自分のlocalsに唯一の参照を持っているかもしれない間、pollを延期する。すべてをレジスタに保つよう監査されたdispatchサイトは
`_jit_invoke_rooted`を使い、collectableであり続ける。
`just check-playground`はコミット済みのwasmをnode上で走らせ、各
ケースを1つのインスタンス内で2回、ネイティブのexecutorと比較する。

## 10. 検証

エンジン同士、frozenな期待値、そして前のリリースに対して互いを
突き合わせる。すべてのレーンは自分のエンジンを名指しし（§2）、
すべての比較はexit codeを畳み込む — stdoutだけではsegfaultが一致
として読まれてしまう。

### 10.1 レーン間の対称性

| 検査 | 何を比較するか | どこで |
|---|---|---|
| vm/jit対称性 | `tests/*.cul`を`--vm`と`--jit`で、stdout + exit code。`tools/checks/jit_shape_set.txt`のop被覆とブランチが触ったファイル、または全ファイル | `just test-dev`（op被覆）、`just test`（全ファイル） |
| isolateスイート | `tests/isolate/*.cul`を両レーンで | `just test-dev`、`just test` |
| `vm_cases` | `tools/bench/vm_cases/`: 両レーンをfrozenな`expected/`の出力とexit codeに対して、さらに`CULEBRA_GC_STRESS=1`下と`CULEBRA_GC_REFS=1 CULEBRA_GC_STRESS=1`下でも | `just test`（`compare.sh`。`--freeze`が意図的な変更を再記録する） |
| doctest | すべてのドキュメントブロックを両レーンで | `just doctest` |
| difftest | 生成されたtemplate-combinatorコーパス（`tools/difftest/gen.cul`、約2万1千ケース）を`--vm`対`--jit`でバイト単位一致 | `just test`（`tools/difftest/run.sh`） |
| AOT | `culebra build`の出力 == テストごとの`--vm`の出力 | `just test`（10ファイルごとに1つ）、CIのaotシャード（全ファイル） |
| codegenバックエンド | `-O0`と`--jit-faststart`を`--vm`に対して | `just test-dev`、`just test` |

`misc/run_all_backends.sh`は対称性チェックの単一スクリプト版で
あり、Windows CIジョブが使う。

### 10.2 LLVM変換の出力へのチェック

- `culebra --jit --emit-llvm f.cul | opt -passes=verify` — LLVM変換
  作業の常設チェック。`run_program`も自分が変換するすべての
  関数を検証し失敗時にthrowする。
- **IR diffing。** codegenを変えてはいけないリファクタは、
  `tests/*.cul`全体に対する`--jit -O0 --emit-llvm`を前後で比較し、
  stderrを含めてバイト単位で一致することで検証する。
- `tools/checks/check_eh_balance.sh`（すべての`__cxa_begin_catch`が
  閉じられているか。unwind edgeのないrethrowがないか）、
  `tools/checks/check_alloca_discipline.sh`（一時slotがエントリブロック
  に留まっているか — ループ中の非エントリ`alloca`は毎パス
  スタックを伸ばす。また、領域を使うすべてのemit箇所に届くprobeで、
  call areaの規則（§7.1）が守られているか。windows-aot-buildも
  Win64のLLVM変換に対してこれを走らせる）、
  `tools/checks/check_float_carry.sh`
  （`tools/bench/vector_loop.cul`のscalar行とVector2行を写したprobeで、
  どの辺もdoubleを運ぶphiがdoubleのphiになっているか。`i64`のphiのまま
  bitcastで読み戻されていないか — `PromoteFloatPhis`が消す形そのもので、
  戻ってもテストは何も見ずにループが3割遅くなるだけ）、
  `tools/checks/check_arith_runs.sh`（フィールドから読んだFloatの演算で、
  1つの演算のdoubleが判定を挟まずに次の演算へ渡るか。呼び出しで並びを
  切った対照と比べ、`-O0`にFloatの写しが残っていないことも見る）、
  `tools/checks/check_early_ifcvt.sh`（同じ行の機械語を
  `CULEBRA_JIT_CACHE`と`objdump`で読み戻し、ループに`fcsel`が無いこと
  でAArch64のearly if-conversionが切れたままだと確かめる — IRには
  現れないノブなので、そのcodegenがあるホストでだけ検査する）、
  `tools/checks/check_rc_discipline.sh`（`jit/jit.h`、
  `stdlib/bindings.h`、`conc/sendable.h`内の手書きretain/releaseサイトの
  数は減る一方であるべき）。
- **assert。** 出力からは決して分からない3つの不変条件がassert
  レーン（`just test-assert`、CIの`linux-assert`。`NDEBUG`なしで
  同じスイープを回す）に乗っている: 解決済み呼び出しの予測chunkが
  実際に現れるクロージャと一致すること（§5.3）、借用された呼び先の
  cellが呼び出し終了時にも同じ値を持っていること（§5.3）、そして
  確定したrefcount呼び出しがパイプラインを通ったあとに1つも
  残っていないこと（§7）。
- **call areaの規則**（§7.1、`memory.md` §6.2）を、ゲートが変換する
  すべてのプログラムで検査する。assertビルドは常に検査する。
  `_run-tests`と`_doctest`は`CULEBRA_JIT_CHECK_CALL_AREA`をexport
  してリリースビルドにも検査させ、最初に
  `tools/checks/check_call_area_live.sh`を走らせる。これは、走る場所で
  変数が立っていないとき、またはバイナリが検査しないときに失敗する
  （2行のプログラムが`CULEBRA_JIT_TIME_PASSES`の下で`[jit-time] check`
  の行を出さない）。バイナリを直接走らせるCIのWindowsのJITとAOTの
  ジョブは、ジョブ全体に変数を立て、同じスクリプトを走らせる。
  検査する実行は、検査しない実行がキャッシュしたオブジェクトを取らない
  （`jit_cache_salt`）。キャッシュのヒットは最適化器とそのあとの検査を
  飛ばすからである。`tests/jit_call_area_rule_test.cc`は、規則を破る
  それぞれのやり方を手書きのIRで書き、規則そのものがそれを報告する
  ことを確かめる。

### 10.3 前のリリースをオラクルとして使う

両消費者は1つのコンパイラからバイトコードを渡されるので、
コンパイラのバグは両レーンに同じ誤答をさせ、§10.1は緑のままに
なる。独立した第二の実装は前のリリースのバイナリである: 既に
ビルド済みで、固定されており、3つのプラットフォーム向けに
ダウンロード可能である。`tools/difftest/release_diff.sh`は生成
コーパスをbaselineバイナリとこのビルドの両方で実行し、振る舞いが
変わったすべてのケースを報告する。両側とも既定エンジンで、フラグ
なしで実行される。すべての差分は、`tools/difftest/release_diff_allow.txt`にケースラベルに対するglobとして書かれていなければならない。一覧にない変更は検査を失敗させ、どのケースにもマッチしない一覧上のパターンは、ファイルを縮められるよう報告される。これによりこのファイルはリリースノートの下書きになる。コーパスが今使っている構文
より前のbaselineはケースごとに処理される（`::: unsupported`）。
comparator自身のセルフテスト（`release_diff_selftest.sh`）があり、
静かな報告は検査済みの比較であることを保証する。CIはmasterへの
すべてのpushで、最新公開リリースに対してこれを実行する。

**ランダムなプログラム。** コーパスは構文を1つずつ網羅する。
`tools/difftest/fuzz.py`は構文をランダムに組み合わせ、
`--jit-faststart`、`--jit`、`culebra build`が作る実行ファイル、割り当ての
たびに回収する実行系の4つを、ふつうの`--vm`の結果と突き合わせる。
プログラムの多くは、1つのループか1つの関数呼び出しを数百回繰り返す。
さらに、一部の数値を恒等関数に
通した同じプログラムとも比べる。コンパイラの誤答は両エンジンで同じに
なるが、この比較なら第二の実装がなくても見つけられる。
`value_twin.py`は`@value`について同じことを、デコレータを外した同じ
クラスとの間で行う。食い違いは縮小してから報告する（`fuzz_core.py`）。
プログラムは文法が引いた選択の列なので、列を短くすれば、構文の正しい
小さなプログラムになる。どちらも手動で走らせる。起動しない
プログラムが一定の割合を超えた実行は、差なしとは報告せず失敗にする。

### 10.4 共有サーフェスのカバレッジ

`just coverage`（`tools/coverage/run.sh`、`-DCULEBRA_COVERAGE=ON`）
は、共有運命サーフェス — `vm::Compiler`、`culebra_runtime_*`
ヘルパー、`JIT`のemitter — のうち、生成コーパスだけが到達し手書き
テストが1つも到達しない関数を測定する。`tools/coverage/corpus_only_coverage.txt`
がその集合をratchetとして保持する: 新しいcorpus-only関数は報告を
失敗させ、このファイルは空である。35分かかる計装ビルドでの計測で
あり、PRごとの検査の外にある。

### 10.5 メモリ

リーク検査（leak-fuzz、leak-abort、rc-leakバッテリー、GC stress、
assertレーン）はコレクタと一緒に`memory.md` §5〜6で説明されている。

### 10.6 名前解決をresolve.hと突き合わせる

スコープの規則は`include/frontend/resolve.h`（エディタ支援が読み、
`FnAnalysis`のcapture（§4）の源にもなる解決器）に1度だけ書かれ、
コンパイラは自前のスコープのスタックを持つ。`CULEBRA_SCOPE_CHECK`が
ディレクトリを指すと、コンパイラは引いたすべての名前をresolve.hと
突き合わせて報告する
（`include/frontend/scope_check.h`）。名前のノードを引くときは
`lookup_at`（と`check_use`）を、宣言は`push_binding`（と
`note_declaration`）を通るので、resolve.hと別の変数を読み書きする
出現、クロージャが1つのcellから捕獲した変数に2つ目のcellが
できること、cellでない捕獲がそれぞれ所見になる。resolve.hには、
コンパイラがソースの外から知っていること、つまりstdlibのグローバルな
名前（それへの裸の書き込みは宣言でなく拒否される）と、セッションでは
前の入力が宣言した名前を渡す。
`tools/checks/scope_agreement.py`は、コーパス、生成した格子（スコープ
を開く構文 × 宣言の形、外側に同名の変数がある場合とない場合）、
`culebra test`のセッション、REPLのテストをこの状態でコンパイルし、
`tools/checks/scope_agreement_allow.txt`にない所見、載っているのに
もう出ない所見、成功したのに報告を書かなかったコンパイルのどれかで
失敗する。その行`scope agreement`は`just test`とCIで走る。検査の有無で出力するバイトコードは変わらない。

スコープの規則を読むほかの箇所は、規則を書き直さずresolve.hから
受け取る。ロード時のlint（`include/frontend/lint.h`）はモジュールごとに
1度解決し、スコープに関わる3つの検査をその結果から読む。見える宣言の
ない読みが未定義名の`NameError`、関数が書かれた位置で外側の関数の
変数である名前の宣言が`ShadowError`、`let`の後のその変数への裸の
書き込みが`ImmutableError`になる。解決するのは書かれたままの
モジュールで、effectの変換の前である
（`lint::scope_diagnostics`。ローダーがパースと変換の間で呼ぶ）。
節点の位置が許すものの検査（`RuleWalker`）は変換後のモジュールを読む。
スコープであるブロックはその節点の下に記録され
（`Resolution::block_scope`）、関数のものでないスコープがすべてそこに
あることを`resolve_test`が確かめる。

### 10.7 generatorとeffectの本体を普通の関数と突き合わせる

generatorの本体とeffectの本体は書かれたままコンパイルされるが、`yield`や
`perform`をまたいで持つものは、スタックを離れたフレームの中にある
（§5.7、§5.8）。
`tools/checks/lowering_diff.py`は1つの文を、普通の関数、
generatorの本体、effectの本体の同じ行と列に書き、それぞれが出力する
ものと投げるもの（種類、文面、位置、ロード時か実行時か）を比べる。
掃引するのは、文の形 × 条件 × 値を本体の途中・末尾・唯一の文として
書いたもの、`for`が歩く対象、そして名前が書かれた位置で持つ意味
（宣言か再代入か、届くか届かないか、可変か不変か、どのクロージャが
捕獲するか）。違いが1つでもあれば失敗する。
その行`lowering diff`は`just test`とCIで走る。

### 10.8 generatorのプローブ

yieldする`tests/*.cul`のファイルは他と同じコーパスで、上のレーンが
すべて掃く。`tests/gen_frames/`にあるのは、assertionでは測りにくい
ものである: closeが各種の中断点でdeferとdropを走らせる順序、中断中の
フレームを通してcollectionが回収するもの、値としてのgeneratorを出力する
プログラムで、それぞれ凍結した出力と突き合わせる
（`tools/checks/gen_frames_probes.sh`。`--freeze`が出力を書き直す）。
`just test-dev`の行はこれをexecutorと`--jit`で回す。`just test`の行は
`CULEBRA_GC_STRESS`・`CULEBRA_GC_REFS`・リーク監査の下で両エンジンで、
さらに`culebra build`を通して回す。WindowsのCIは前者を回す。

## 11. 設計判断

- **スタックベースでなくレジスタベース。** レジスタは解析が既に
  計算しているフレームレイアウトと、LLVM変換のSSA値に直接対応
  する。インタプリタループは式あたりのdispatch回数が減る。
- **RCは命令列の中で明示的。** 1つのemitter、2つの消費者:
  リーク検査はコンパイラの配置を1回だけ検証し、executorと
  LLVM変換はそれを継承する。代替案 — 各消費者が自分でretainを
  決める — は一致させておくべき配置が2つになってしまう。
- **位置とデバッグテーブルがバイトコードに乗る。** chunkごとの
  サイドテーブルが、エラー位置とデバッガをすべてのemitterが手で
  運ぶのでなく構造的なものにする。
- **バイトコードは内部専用。** シリアライズなし、バージョンなし、
  ディスクに書かれることもない。これが、ある構文が必要とするたびに
  形式を自由に変えられる理由である。
- **generatorもeffectの本体もフレームを保持する。** どちらも以前は
  コンパイラの手前で状態機械に書き換えていたので、スコープ、`defer`、ループの
  意味をもう1度書き表すことになり、食い違いがそのまま不具合になっていた。
  ヒープとスタックの間を移るフレーム（§5.7）は、本体を書かれたまま走らせる。
  effectの継続は複数回resumeできるが、その代価はresumeごとのフレームの写し
  （§5.8）であって、2つ目のコンパイルの模型ではない。
- **組み込みメソッドはデータである。** `(name, argc)`ごとの
  テーブル行が、拒否の判断、executor、LLVM変換を1つの定義の上に
  保つ（§5.4）。
- **呼び先を名指ししても買えるのはdispatchであって本体ではない。**
  呼び出しを1つのchunkに解決すると（§5.3）、単相呼び出しは`--jit`で
  約1/5、executorで数%速くなる。呼び先がinlineされるようには
  ならない: `-O2`のコストモデルは自前のlandingpadを持つ本体を断り、
  強制的にinlineさせても数字は同じである。呼び出しごとに残るのが
  不透明なランタイムヘルパー — 呼び出し位置のpublish、再帰カウンタの
  enter/leave、owned scopeの括り、引数のretain/release対 — であり、
  外部シンボルへのcallをまたいでSROAがこれらを打ち消せないからだ。
  `fn name`の宣言形は解決対象にすらならない: そのcellが持つのは
  マルチメソッドdispatcherで、本体closureはレジストリの中にしか
  居ない。
- **セッションはcellであって第二の名前解決器ではない。** REPL、
  テストホスト、embedding API、デバッガの`evaluate`はすべて同じ
  機構を再利用する（§8.1）。
- **Culebraで書かれたstdlibはユーザーコードと同じようにコンパイル
  される。** 遅延preambleモジュールは同じコンパイラを通るので、
  stdlibモジュールが同じことを言うユーザーモジュールと違う振る舞い
  をすることはあり得ない。
- **先行研究。** interpreterとJITの両方を持つ成熟した動的言語実装は
  すべてその間でバイトコードを共有している — CPython、Ruby
  (YARV + YJIT)、Lua/LuaJIT、V8 (Ignition + TurboFan)、
  SpiderMonkey。ランタイム値表現は`memory.md` §3〜4に記載されて
  おり、その設計の系譜は`memory.md` §7にある。

受け入れられている既知のコスト: LLVM変換のレーンにはREPLもデバッガもない。
