# Culebra 標準ライブラリ

本書はCulebraの**組み込みライブラリのAPIリファレンス**です。
ランタイムユーティリティをまとめた名前空間オブジェクト
（`Math`, `IO`, `Sys`, `FS`, `Time`, `Args`, `Random`, `String`）
を対象とします。ここに記載のものは`import`文なしで利用できます。

実例つきの導入とイディオムは [`handbook.ja.md` §14](handbook.ja.md#14-標準ライブラリ)
を参照してください。

言語レベルの組み込み関数（`to_long`, `to_float`, `to_string`,
`type_of`, `range`, `iota`, `repeat`）は [言語仕様 §19](language.ja.md)
を参照してください。matcher一族 (`assert_true` / `assert_eq` /
`assert_throws`等) は [§13 Matchers](#13-matchers) で扱います。
組み込み型（`String`, `Array`, `Object`）のメソッドは
[言語仕様 §18](language.ja.md) に規定されています。

これに加えて、`inspect`・`print`・`println`が`IO.inspect` / `IO.print` /
`IO.println`のエイリアスとしてグローバルに束縛されます（[言語仕様
§22](language.ja.md)参照）。これは無条件なので、埋め込みで動かす
プログラムからも、スクリプトと同じように見えます。

本書で用いる記法:

* 型注釈は[言語仕様 §14](language.ja.md) に従います。`Any`は任意の
  値を示します。
* 例外条項は実行時エラーの種類（`TypeError`等）を示します。
  [言語仕様 §15](language.ja.md) を参照。
* 名前空間は**閉じて**います：名前空間が持たないメンバーを読むと、`nil`を
  返すのではなくアクセス地点で
  `AttributeError: namespace 'IO' has no member 'read_all'`を送出します。
  これにより、タイプミスや廃止APIの使用が、後続の呼び出しでの分かりにくい
  失敗ではなく、即座に捕捉可能なエラーになります。（プレーンなdictは寛容な
  ルールのままで、未定義キーは`nil`です。）dictの組み込みメソッド
  `keys`/`values`/`has`/`get`/`size`は名前空間でも従来通り使えます。唯一の
  例外は`Path`で、これは名前空間ではなくクラスなので、未定義プロパティは
  他のクラスと同様に`nil`を返します。
* **ネイティブのハンドル**（`File`、`Proc`、データベース、ソケット、モデル、
  ラップしたC++のインスタンスなど）は、自分が何でどの資源を指すかを、
  フィールドではなくランタイムの中に持ちます。表示はその型（`[File]`。ラップした
  インスタンスは`Counter {}`）で、フィールドを持たず（`keys()`は`[]`、
  フィールドへの書き込みと削除は`TypeError`。`Listener`と`UdpSocket`の`host`と
  `port`だけは読み取り専用のフィールド）、展開・`**`・キーのfor-in・
  `JSON.stringify`/`TOML.stringify`は拒まれ、Sendableではありません。それに
  似せただけのObjectはハンドルではなく、メソッドに渡すと`TypeError`を送出
  します。

## 目次

1. [`Math`](#1-math) — 数値ユーティリティ・定数・整数列
2. [`IO`](#2-io) — 出力・標準入力（ファイルI/Oは`FS`）
3. [`FS`](#3-fs) — パス操作・ファイル/ディレクトリ問い合わせ・更新
4. [`File`](#4-file) — ストリーミング読み書き/seekの状態付きハンドル
5. [`Time`](#5-time) — `Instant` / `Duration`クラス、ISO 8601、カレンダー算術、ナノ秒精度
6. [`Random`](#6-random) — シード可能なPRNG（uniform / gauss / shuffle / choice / weighted_choice）
7. [`Sys`](#7-sys) — argv / exit / env / executable。`GC`ヒープ情報の取得も同節
8. [`Tensor`](#8-tensor) — N次元数値テンソル、BLAS対応lazy graph
9. [`JSON`](#9-json) — stringify / parseの相互変換
10. [`Args`](#10-args) — 宣言的なCLI引数パーサ (positional / option / subcommand / `--help`)
11. [`Proc`](#11-proc) — 外部コマンドを同期実行しstdout/stderr/終了コードを取得
12. [`Isolate`](#12-isolate) — クロージャを別スレッド（独立ヒープ）で実行、値は境界でコピー。`Channel` / `Parallel` / `Signal`（Ctrl+Cをチャネルへ振り向け）/ `SharedBuffer`（zero-copy共有する固定レイアウトデータ）/ `Shared`（参照共有するimmutable値）も同節
13. [Matchers](#13-matchers) — `assert_true` / `assert_eq` / `assert_throws` / `assert_close`一族
14. [`Regex`](#14-regex) — 線形時間・grapheme単位の正規表現
15. [`Http`](#15-http) — 同期HTTP/HTTPSクライアント（get/post/put/delete/head/request）、サーバー（ルーティング・静的ファイル・WebSocket）、Server-Sent Events
16. [`Encoding`](#16-encoding) — スキーム別のテキストコーデック（`Encoding.html`、`Encoding.base64`、`Encoding.hex`、`Encoding.url`、`Encoding.utf16`）
17. [`Compress`](#17-compress) — データ・ファイルのgzip / deflate圧縮/展開と、ファイルをZIPアーカイブに詰めること
18. [`Hash`](#18-hash) — SHA-256/SHA-1/SHA-512/MD5ダイジェストとHMAC（hex出力）
19. [`CSV`](#19-csv) — RFC 4180流のCSVをparse / stringify
20. [`Env`](#20-env) — dotenv形式の`.env`をparse / load
21. [`UUID`](#21-uuid) — v4（ランダム）/ v7（時刻順）UUID生成
22. [`Term`](#22-term) — TUI向けの端末の色・カーソル制御・サイズ・キー/マウス入力
23. [`Log`](#23-log) — stderrへのレベル付き構造化ログ（text / JSON、child logger）
24. [`TOML`](#24-toml) — TOML設定をparse / stringify
25. [`XML`](#25-xml) — XMLをparse / 検索（XPathの部分集合） / stringify。大きな文書向けの遅延イベント列
26. [`SQLite`](#26-sqlite) — 組み込みSQLデータベース（query / execute / プリペアド文 / トランザクション）
27. [`Canvas`](#27-canvas) — ゲーム向けイミディエイトモード2Dフレームバッファ（図形 / スプライト / オフスクリーン描画先 / テキスト / キー・マウス・ゲームパッド / ウィンドウ制御）
28. [`Scene`](#28-scene) — 手続きジオメトリ向けのretained-mode 3Dレンダラ
29. [`Net`](#29-net) — 生のTCP / UDPソケットと名前解決（`Http`の下位レイヤ）
30. [`Desktop` / `Webview`](#30-desktop--webview) — ネイティブWebViewのデスクトップアプリ: ローカルHTTPサーバ + ウィンドウを1呼び出しで
31. [`Vector2`](#31-vector2) — グラフィックス/ゲーム向けの最小限の2D floatベクトル（「Point」の代わりも兼ねる）
32. [`Vector3`](#32-vector3) — `Vector2`の3D版
33. [`Deque`](#33-deque) — 両端キュー、両端のpush/popが償却O(1)
34. [`PriorityQueue`](#34-priorityqueue) — 二分ヒープ、push/popがO(log n)
35. [`PEG`](#35-peg) — PEGパーサジェネレータ。文法を書くと構文木が返る
36. [`CodeGen`](#36-codegen) — 小さな言語のIRを手で組み立てて実行する
37. [`StateMachine`](#37-statemachine) — 入れ子にできる状態機械。テキストでも書ける
38. [`FST`](#38-fst) — 書き換えない辞書を圧縮して持つ。前方一致・補完・あいまい検索
39. [`Search`](#39-search) — 自分の文書を全文検索して順位をつける
40. [`Audio`](#40-audio) — ウィンドウの有無によらず使える音: WASM-4のtone、効果音、ストリーム再生の音楽、合成するPCM、マイク
41. [`MIDI`](#41-midi) — MIDIの鍵盤やウインドコントローラからの入力と、それへの出力
42. [`Dir`](#42-dir) — ディスク・メモリ・バイナリへの焼き込み・ZIPアーカイブのどこにあるファイルの集まりも、同じ読み方で（`Dir.disk` / `Dir.memory` / `Dir.embedded` / `Dir.zip`と`Dir` trait）
43. [`LLM`](#43-llm) — LLMのクライアント。提供元（Messages APIかChat Completions）への1ステップ、関数をツールとして使う会話、素通しのリクエスト
44. [`Llama`](#44-llama) — このプロセス内で動くモデル。GGUFを読んで`generate`か`chat`（ビルドオプション）
45. [`Kauai`](#45-kauai) — Kauaiで書いた曲を読み、検査し、`Audio`のruntimeで演奏する
46. [`Synth`](#46-synth) — 音を式として書き、`render`のときに`Audio.Graph`として組み立てる
47. [`Page`](#47-page) — プログラムを動かすブラウザのページに、WebSocketとしてつなぐ
48. [設計上の注記](#48-設計上の注記)
49. [未収録（将来検討）](#49-未収録将来検討)

**目的別索引**

| やりたいこと | 参照先 |
|---|---|
| 定数（π、e、inf、nan） | [§1 Math 定数](#math-pi) |
| スカラー演算（abs / min / max / log / exp / sqrt / floor / ceil / round） | [§1 Math](#1-math) |
| 三角関数（sin / cos / tan / asin / acos / atan / atan2、ラジアン） | [§1 Math](#1-math) |
| 標準出力 | `IO.inspect`（改行 + クォート付き） / `IO.println`（改行、生） / `IO.print`（生、改行なし） |
| 呼び出しが印字した内容を読み戻す | [§2 IO](#2-io) — `IO.capture(fn)` |
| ファイル全体を読む | `FS.read`（失敗時throw） |
| ファイルをストリーム（行 / チャンク / seek） | [§4 File](#4-file) — `File.open` / `File.with` |
| パス操作（join / basename / dirname / stem / extension） | [§3 FS](#3-fs)；流暢な`Path`ラッパ: [§3 `Path`](#path--流暢なラッパ) |
| stat / walk / glob / copy / rename / symlink / chmod / chown | [§3 FS](#3-fs) |
| ディレクトリの変更監視 | [§3 FS](#3-fs) — `FS.watch` |
| ディレクトリ列挙・作成・削除 | `FS.list_dir`、`FS.mkdir`、`FS.remove` |
| ZIPアーカイブ、バイナリに焼き込んだアセット、メモリ上のファイルを同じやり方で読む | [§42 Dir](#42-dir) — `Dir.zip(path)` / `Dir.embedded("assets")` / `Dir.memory({...})` |
| `Instant` / `Duration`クラス、ISO 8601、カレンダー算術 | [§5 Time](#5-time) |
| 負になりうるインデックスを`0..n`に巻き戻す | [§1 Math](#1-math) — `Math.wrap(i, n)`（`%`は切り捨てなので負のまま） |
| 乱数 | `Random.int`、`.uniform`、`.gauss`、`.shuffle`、`.choice`、`.weighted_choice` |
| CLI引数解析 | [§10 Args](#10-args) |
| プロセス情報 | `Sys.argv`、`Sys.exit`、`Sys.env`、`Sys.set_env`、`Sys.getcwd`、`Sys.chdir`、`Sys.executable`、`Sys.script`、`Sys.os`、`Sys.on_uncaught` |
| プロセスを越えて残すデータの保存先 | [§7 Sys](#7-sys) — `Sys.data_dir("myapp")`（プラットフォームごとのユーザーデータディレクトリ） |
| 外部コマンド実行 | [§11 Proc](#11-proc) — `Proc.run(["git", "status"])` |
| HTTP/HTTPS APIを呼ぶ | [§15 Http](#15-http) — `Http.get("https://api.example/x")` |
| HTTPを提供する（ルーティング・静的ファイル・WebSocket） | [§15 `Http.server()`](#httpserver---object) — `Http.server().get("/", h).listen(8080)` |
| 生のTCP / UDPを話す、ホスト名を解決する | [§29 Net](#29-net) — `Net.connect(host, port)` / `Net.listen(port)` / `Net.udp()` / `Net.resolve(host)` |
| HTMLエンティティのescape / unescape | [§16 Encoding](#16-encoding) — `Encoding.html.unescape("a &amp; b")` |
| base64 / hex / urlのエンコード・デコード | [§16 Encoding](#16-encoding) — `Encoding.base64.encode(s)` |
| データ・ファイルのgzip / gunzip | [§17 Compress](#17-compress) — `Compress.gzip(s)` / `Compress.gunzip(z)` |
| ファイルをZIPアーカイブに詰める | [§17 Compress](#17-compress) — `Compress.zip(files)` |
| gzipの封筒なしで圧縮 | [§17 Compress](#17-compress) — `Compress.deflate(s, level: 9)`（展開は`Compress.gunzip`） |
| ハッシュ / チェックサム / HMAC | [§18 Hash](#18-hash) — `Hash.sha256(s)` / `Hash.hmac_sha256(key, s)` |
| CSVのパース / 生成 | [§19 CSV](#19-csv) — `CSV.parse(text)` / `CSV.stringify(rows)` |
| TOMLのパース / 生成 | [§24 TOML](#24-toml) — `TOML.parse(text)` / `TOML.stringify(obj)` |
| XMLのパース / 検索 / 生成 | [§25 XML](#25-xml): `XML.parse(text)` / `root.find_all(".//item")` / `el.stringify()` |
| `.env`設定ファイルの読込 | [§20 Env](#20-env) — `Env.load(".env")` / `Env.parse(text)` |
| UUIDの生成 | [§21 UUID](#21-uuid) — `UUID.v4()` / `UUID.v7()` |
| レベル付き / 構造化ログ | [§23 Log](#23-log) — `Log.info("msg", {k: v})` / `Log.with({req: id})` |
| 別スレッドで処理を実行（CPU並列） | [§12 Isolate](#12-isolate) — `Isolate.spawn(\|\| fib(40))` |
| 固定レイアウトデータをスレッド/プロセス間で共有（zero copy） | [§12 SharedBuffer](#sharedbuffer--zero-copy-で共有する固定レイアウトデータ) — `SharedBuffer.new(n, FloatPair)` / `.file` / `.shared` |
| 可変長のread-onlyデータをスレッド間で共有（コピーなし） | [§12 Shared](#shared--参照共有する-immutable-値) — `Shared.new(value)` |
| Ctrl+C / SIGINTを綺麗に扱う | [§12 Signal](#signal--signalnotify--signalreset) — `Signal.notify(tx)` / `Signal.reset()` |
| デスクトップGUI（ネイティブWebView + ローカルサーバ） | [§30 Desktop](#30-desktop--webview) — `Desktop.run({title, assets, routes})` |
| プログラムを動かしているブラウザのページとやり取りする | [§47 Page](#47-page) — `Page.socket()`のあとはWebSocketと同じく`send` / `try_receive` |
| MIDIの鍵盤やウインドコントローラで演奏する | [§41 MIDI](#41-midi) — `MIDI.inputs()` / `MIDI.Input.new(id).messages()` / `input.control(2)` |
| 音を鳴らす（tone・効果音・音楽）、音を合成する | [§40 Audio](#40-audio) — `Audio.tone(440, 10)` / `Audio.Sound.new(bytes).play()` / `Audio.Music.new(bytes)` / `Audio.PCM.new(44100, 1, 1024)` / `Audio.Capture.new(44100)` |
| Kauaiで書いた曲を演奏する | [§45 Kauai](#45-kauai) — `Kauai.new(text).play()` / `Kauai.load(path)` |
| ヒープ情報・リークチェック | [§7 GC](#gc--ヒープ情報の取得) — `GC.stat()` → `{live_objects, rc_objects, heap_bytes, shapes}` |
| 2D/3Dベクトル演算（dot、length、normalize、distance） | [§31 `Vector2`](#31-vector2) / [§32 `Vector3`](#32-vector3) |
| FIFOキュー、スライディングウィンドウ、前後両端のスタック | [§33 `Deque`](#33-deque) — `Deque.new()` — `push_back`/`pop_front` |
| 優先度スケジューリング、イベントシミュレーション、最短経路探索 | [§34 `PriorityQueue`](#34-priorityqueue) — `PriorityQueue.new()` — `push`/`pop` |
| 自前の言語・設定フォーマットをパースする | [§35 PEG](#35-peg) — PEG文法を書いて`PEG.parser(grammar)`、`enable_ast()`、`parse(text)`。返る木は`match`で分解できる |
| 手順・通信手順・画面のモードを状態とイベントで表す | [§37 `StateMachine`](#37-statemachine) — `StateMachine.parse(text)`、または記述用の`Object` |
| 変わらない大きな語彙から前方一致で補完する | [§38 FST](#38-fst) — `FST.Set.new(FST.compile_set(words))` → `.predictive_search("hel")` |
| 綴りの直し・あいまい検索 | [§38 FST](#38-fst) — `.edit_distance_search(word, 1)`／`.suggest(word)` |
| 言語モデルに質問する、自分の関数を呼ばせる | [§43 LLM](#43-llm) — `LLM.ask(prompt, provider: LLM.anthropic(), model:)` / `LLM.chat(provider:, model:, tools: [LLM.tool(f, "...")])` |
| たくさんの文書を語で検索して順位をつける | [§39 Search](#39-search) — `Search.Index.new()` → `.add(key, text)` → `.search("quick -dog")` |
| 行列・テンソル演算（BLAS対応） | [§8 Tensor](#8-tensor) |
| String / Array / Objectのメソッド | [言語仕様 §18](language.ja.md) |
| 整数列（`range`, `iota`） | [言語仕様 §19](language.ja.md) |
| `n`個の値で`Array`を埋める | [言語仕様 §19](language.ja.md) — `repeat(n, value)` |
| 変換（`to_long`、`to_float`、`to_string`、`type_of`） | [言語仕様 §19](language.ja.md) |

---

## 1. `Math`

数値ユーティリティ群。整数専用ルーチン（`pow`・`sign`・
`wrap`）は`Long`入力を保ち、`clamp`と浮動小数点ルーチン（`log`ほか）は
`Long` / `Float`のいずれかを受け取ります。`Long`と`Float`の相互作用は
言語仕様 §4 / §7を参照。

このセクションのサブグループは、**定数**（`Math.pi`、`Math.e`、
`Math.inf`、`Math.nan`）、**スカラー演算**（`abs`、`min`、`max`、
`log`、`exp`、`sqrt`、`floor`、`ceil`、`round`、`pow`、`sign`、
`clamp`、`wrap`）、**三角関数**（`sin`、`cos`、`tan`、`asin`、`acos`、
`atan`、`atan2`、ラジアン）です。整数列ファクトリ`range` / `iota`は
言語コアグローバルで、[言語仕様 §19](language.ja.md#19-コア組み込み関数) を参照。

<a id="math-correctly-rounded"></a>
`log`、`exp`、三角関数と`Float`の`**`は、正しく丸めた結果（真の値に最も
近い`Float`）を返します。どのエンジンもプラットフォームの数学ライブラリ
ではなく[CORE-MATH](https://gitlab.inria.fr/core-math/core-math)の関数で
計算するので、結果はどのマシンでも、executor、`--jit`、ビルドした
バイナリのどれでも同じビットです（NaNの符号ビットはハードウェアが決めるので
除きます）。`sqrt`はIEEE 754そのものが正しく
丸めます。

### 定数

`Math.pi` / `Math.e` / `Math.inf` / `Math.nan`は`Float`の
プロパティです。`--jit`でもコンパイル時定数として展開されます。

<a id="math-pi"></a>
#### `Math.pi`

`π` ≈ `3.141592653589793`。

#### `Math.e`

ネイピア数 ≈ `2.718281828459045`。

#### `Math.inf`

正の無限大（`Math.inf > 1e308 == true`）。負の場合は`-Math.inf`。

#### `Math.nan`

quiet NaN。`Math.nan == Math.nan`はIEEE-754通り`false`。

```culebra
inspect(Math.pi)               # => 3.141592653589793
inspect(Math.e)                # => 2.718281828459045
inspect(Math.inf > 1e308)      # => true
inspect(Math.nan == Math.nan)  # => false
```

### スカラー演算

### `Math.abs(x: Long|Float) -> Long|Float`

絶対値。`Long`入力なら`Long`、`Float`入力なら`Float`を返します。

```culebra
inspect(Math.abs(-7))    # => 7
inspect(Math.abs(-7.5))  # => 7.5
```

### `Math.min(a, ...) -> Long|Float`、`Math.max(a, ...) -> Long|Float`

1つ以上の数値引数から最小 / 最大を取ります。引数が1つならそれ自身が
答えです。全て`Long`なら`Long`、1つでも`Float`が含まれれば結果は`Float`
です。引数がない場合、または数値以外が混じる場合は`TypeError`になります。

```culebra
inspect(Math.min(3, 1, 4, 1, 5))  # => 1
inspect(Math.max(1.5, 2, 0.5))    # => 2.0
inspect(Math.max(7))              # => 7
```

### `Math.log(x: Long|Float) -> Float`

自然対数。`Math.log(0)`は`-inf`、負の値は`nan`を返します。
整数値を返す場合でも戻り値は常に`Float`。

### `Math.log2(x: Long|Float) -> Float`

2を底とする対数。ほかの`Math`と同じく正しく丸めるので、2のべき乗はその指数をちょうど返す（`Math.log(x) / Math.log(2)`は1ビットずれることがある）。`0`は`-inf`、負の値は`nan`。

```culebra
inspect(Math.log2(536870912))  # => 29.0
inspect(Math.log2(0.125))      # => -3.0
```

### `Math.exp(x: Long|Float) -> Float`

`e`の`x`乗。

### `Math.sqrt(x: Long|Float) -> Float`

主平方根。`Math.sqrt(-1.0)`は`nan`。

### `Math.sin(x) -> Float`、`Math.cos(x) -> Float`、`Math.tan(x) -> Float`

三角関数。`x`は**ラジアン**（`Long`または`Float`）。

```culebra
inspect(Math.sin(Math.pi / 2))  # => 1.0
inspect(Math.cos(0))            # => 1.0
```

### `Math.asin(x) -> Float`、`Math.acos(x) -> Float`、`Math.atan(x) -> Float`、`Math.atan2(y, x) -> Float`

逆三角関数。戻り値はラジアン。`asin` / `acos`は`x`が`[-1, 1]`
範囲（外は`nan`）。`Math.atan2(y, x)`は`y / x`の象限を考慮した
逆正接。

```culebra
inspect(Math.atan2(1.0, 1.0))  # => 0.7853981633974483
# (= pi/4)
```

### `Math.floor(x: Long|Float) -> Long`、`Math.ceil(...) -> Long`、`Math.round(...) -> Long`

整数への丸め。`Long`入力はそのまま返します。`Math.floor`は
`-∞`方向、`Math.ceil`は`+∞`方向、`Math.round`は
**偶数丸め（bankers' rounding）**。結果がLongに収まらないFloat
（NaN、無限大、±2⁶³を超える値）は`ValueError`。

```culebra
inspect(Math.floor(-1.5))  # => -2
inspect(Math.ceil(-1.5))   # => -1
# ちょうど半分は偶数側へ丸めるので 2.5 も 3.5 も偶数になる:
inspect(Math.round(2.5))  # => 2
inspect(Math.round(3.5))  # => 4
```

### `Math.f32(x: Long|Float) -> Float`

最も近い`float`（IEEE binary32）に丸めて`Float`として返します。
単精度で書かれた計算（ゲームの乱数生成器、32bit値を格納するファイル形式
など）を`Float`のまま再現するためのものです。`float`の最大値をわずかに
超える値はその最大値に戻り、さらに外側は`±inf`、`nan`は`nan`のままです。

```culebra
inspect(Math.f32(0.1))       # => 0.10000000149011612
inspect(Math.f32(16777217))  # => 1.6777216e+07
```

### `Math.pow(base: Long, exp: Long) -> Long`

整数累乗。繰り返し二乗法で`base ** exp`を計算します。
`Math.pow(x, 0)`は`x`に関わらず`1`（`0`を含む）。

**例外**: `exp < 0`のとき`TypeError`。

後方互換のため残してあります。**基本は`**`演算子を使ってください**
（`Float`・負指数も扱えます。言語仕様 §7）。

```culebra
inspect(Math.pow(2, 10))  # => 1024
inspect(Math.pow(7, 0))   # => 1
inspect(Math.pow(-3, 3))  # => -27
```

### `Math.sign(x: Long) -> Long`

負数で`-1`、ゼロで`0`、正数で`1`を返します。

```culebra
inspect(Math.sign(-5))  # => -1
inspect(Math.sign(0))   # => 0
inspect(Math.sign(42))  # => 1
```

### `Math.clamp(x: Long|Float, lo: Long|Float, hi: Long|Float) -> Long|Float`

`x`を閉区間`[lo, hi]`に収めます。`lo > hi`の場合はエラーに
ならず`hi`を返します。`x`・`lo`・`hi`が全て`Long`なら`Long`、
いずれかが`Float`なら`Float`を返します（`Math.min`/`Math.max`と
同じ昇格ルール）。

```culebra
inspect(Math.clamp(5, 0, 10))         # => 5
inspect(Math.clamp(-5, 0, 10))        # => 0
inspect(Math.clamp(15, 0, 10))        # => 10
inspect(Math.clamp(0.5, 0.0, 1.0))    # => 0.5
inspect(Math.clamp(-3.0, 0.0, 10.0))  # => 0.0
```

### `Math.wrap(x: Long, n: Long) -> Long`

`x`を幅`n`に巻き戻します。`%`では得られない **floor剰余** です
（`%`は切り捨てなので結果は`x`の符号を持つ。[言語仕様 §7](language.ja.md#算術)）。
`Math.wrap`の結果は`n`の符号を持つので、`n`が正なら必ず`[0, n)`
に入ります。巡回インデックスが欲しいのはこちらで、インデックス0の
1つ手前は負の添字ではなく末尾の要素になります。

```culebra
inspect(Math.wrap(3, 320))    # => 3
inspect(Math.wrap(-3, 320))   # => 317
inspect(-3 % 320)             # => -3
inspect(Math.wrap(320, 320))  # => 0
```

`x`が非負の範囲では両者は一致するので、`Math.wrap`が効くのは`x`が
負になりうるとき（スクロール量、折り返すタイル座標、逆向きに進めた
角度など）だけです。

```culebra
let frames = ['a', 'b', 'c']
let prev = fn (i) {
  frames[Math.wrap(i - 1, frames.size())]
}
inspect(prev(0))  # => 'c'
```

`n`が負なら全体が反転し、結果は`(n, 0]`に入ります。`n`が`0`の
場合は`x % 0`と同じく`divide by 0 error`を送出します。

---

## 2. `IO`

出力と標準入力。ファイルの読み書きは`FS`（`FS.read` / `FS.write` /
`FS.exists`）にあります。

### `IO.inspect(x: Any) -> Nil`

`x`を改行付きで標準出力に書き出します。参照型は
`Array`/`Object`の既定の`to_string`と同じ書式で整形され、
文字列は**シングルクォートで囲んで**出力されます。

```culebra
IO.inspect('hi')      # → 'hi'
IO.inspect(42)        # → 42
IO.inspect([1, 'a'])  # → [1, 'a']
```

### `IO.print(x: Any) -> Nil`

`x`を**末尾改行なし**で標準出力へ書き出します。書式は`to_string`
と同じで、文字列は**引用符なし**で出力されます。複数回の書き込みで
1行を組み立てたい場合に便利です。

```culebra
IO.print('Hello, ')
IO.print('world!')
IO.println('')  # → Hello, world!
```

### `IO.println(x: Any = '') -> Nil`

`x`を改行付きで標準出力に書き出します。書式は`to_string`と同じで、
文字列は**引用符なし**で出力されます。`inspect`の生表示版であり、
`print`の改行付き版です。`x`は`''`がデフォルトなので、`println()`単体は
空行だけを出力します。

```culebra
IO.println('hi')  # → hi
IO.println(42)    # → 42
IO.println()      # → (空行)
```

### `IO.input() -> String`

標準入力から1行読み取ります。末尾の改行は除かれます。EOFのとき
`''`（空文字列）を返します。

```culebra
# doctest: skip — stdin を読む
println('name?')
name = IO.input()
println("Hello, {name}")
```

### `IO.stdin() -> Stdin`

標準入力に対する読み取り専用ハンドルを返します。`File`ハンドルと同じreader
インターフェースなので、入力元を問わないコードがどちらでも動きます。

| メソッド | 結果 |
| --- | --- |
| `.read()` | 標準入力をEOFまで全て（`FS.read("/dev/stdin")`の移植可能な代替。POSIX専用ではない）。即EOFなら空文字列 |
| `.read(n: Long)` | 最大`n`バイト（EOF時のみ少なく返る） |
| `.lines()` | 入力行の遅延iterator。末尾改行を除去し、EOFで停止 |

`.lines()`は定数メモリでストリーミングするので、巨大な入力や無限の入力（`tail -f \| script`）を
扱うUnixフィルタのイディオムになります。読み取りはブロッキングですが割り込み可能で、Ctrl+Cを1回押すと待機が解除されます。
標準入力は単一消費者で、各メソッドは内部バッファを共有するので`.read(n)`の後の`.lines()`
はバイト読みの続きから続行します。

```culebra
# doctest: skip — stdin を読む
# フィルタ: "error" を含む行を大文字化
for line in IO.stdin().lines() {
  if line.contains("error") {
    IO.println(line.upper())
  }
}

let src = if IO.stdin_is_terminal() {
  read_clipboard()
} else {
  IO.stdin().read()
}
```

### `IO.einspect(x: Any) -> Nil` / `IO.eprint(x: Any) -> Nil` / `IO.eprintln(x: Any) -> Nil`

標準エラーへ書き出します（`inspect` / `print` / `println`の双子）。
`einspect`は文字列をクォートし改行を付けます（`inspect`同様）、
`eprint`は末尾改行なしの生の表示形（`print`同様）、`eprintln`は
改行付きの生の表示形（`println`同様）。stdoutに混ぜたくない診断
出力に使います。

```culebra
# doctest: skip
IO.einspect("warning: retrying")  # → stderr
if !ok {
  IO.eprint("error: {msg}\n")
}
IO.eprintln("done")
```

### `IO.stdin_is_terminal() -> Bool` / `IO.stdout_is_terminal() -> Bool` / `IO.stderr_is_terminal() -> Bool`

指定した標準ストリームが端末に接続されているか（POSIX `isatty`）を返し
ます。対話性に応じた分岐に使えます。たとえばstdinならプロンプトを出すかパイプ
から読むか、stdout / stderrなら色を付けるかプレーンに出すかを切り替えます。
ストリームがファイルやパイプにリダイレクトされている場合は`false`を返し
ます。

```culebra
# doctest: skip
let src = if IO.stdin_is_terminal() {
  read_clipboard()
} else {
  FS.read("/dev/stdin")
}
if IO.stdout_is_terminal() {
  println(colorize(msg))
} else {
  println(msg)
}
```

### `IO.capture(f: Function) -> String`

`f`をstdoutをバッファに向けた状態で実行し、書き出された内容を返します。
`f`の戻り値は捨てられます（返す値ではなく印字する値が目的なので）。
「返さずに出力する」関数をテストで検証する手段です:

```culebra
let out = IO.capture(fn () {
  println('hello')
})
assert_eq(out, "hello\n")
```

リダイレクトは**呼び出したスレッドのもの**です。`f`の実行中に別スレッドが
印字したものはstdoutへ出ますし、2つのスレッドが同時にcaptureしても互いの
出力を奪いません。`f`がthrowしてもリダイレクトは元に戻り、throwはそのまま
伝播します。入れ子にもでき、内側のcaptureは端末ではなく外側のバッファに
戻します。`IO.eprint`系はstderrに書くので捕捉されません。

`IO`は標準ストリームとコンソールの名前空間です。ファイルの読み書きは
`FS`（`FS.read` / `FS.write` / `FS.exists`）にあります。

---

## 3. `FS`

ファイルシステムのパス操作とディレクトリ操作。実装は
`std::filesystem`。変更系の呼び出しは失敗時に構造化された
`IOError`（`{kind: "IOError", message, line, col}`）をthrowし、
埋め込み側でソース位置に紐づけてエラー処理できます。

### パス操作

#### `FS.join(parts...: String) -> String`

プラットフォームの区切り文字（POSIXでは`/`、Windowsでは`\`。下の
`FS.sep()`を参照）でパス要素を結合します。引数0個は`""`を返します。
`std::filesystem::path::operator/=`と同じく、途中要素の末尾区切り文字は
尊重されます。

```culebra
inspect(FS.join('a', 'b', 'c.txt'))       # => 'a/b/c.txt'
inspect(FS.join('/usr', 'local', 'bin'))  # => '/usr/local/bin'
inspect(FS.join())                        # => ''
```

上の例はPOSIXの区切り文字での表示です。結合したパスをリテラルと比較する
プログラムは、`/`を決め打ちせず`FS.sep()`で組み立てるか、パスの
構成要素同士を比較してください。

#### `FS.sep() -> String`

プラットフォームのパス区切り文字です。`FS.join`と`Path`の`/`が要素間に
挿みます。POSIXでは`/`、Windowsでは`\`です。

```culebra
inspect(FS.join('a', 'b') == "a{FS.sep()}b")  # => true
```

#### `FS.basename(path: String) -> String`

最終要素（ファイル名＋拡張子）。末尾区切り文字のみのパスは`""`。

```culebra
inspect(FS.basename('a/b/c.txt'))  # => 'c.txt'
inspect(FS.basename('/'))          # => ''
```

#### `FS.dirname(path: String) -> String`

親パス。親が無い場合は`""`（`'c.txt' -> ''`）。

#### `FS.extension(path: String) -> String`

拡張子（先頭ドット込み）。無ければ`""`。ドットファイル
（`.hidden`）は拡張子なしとして扱います（`std::filesystem`の仕様
どおり）。

```culebra
inspect(FS.extension('a/b/c.txt'))  # => '.txt'
inspect(FS.extension('.hidden'))    # => ''
```

#### `FS.stem(path: String) -> String`

拡張子を除いたbasename。

```culebra
inspect(FS.stem('a/b/c.txt'))  # => 'c'
```

### ファイル全体の読み書き

#### `FS.read(path: String) -> String`

`path`のファイル全体を`String`として読み込みます（open + read +
closeを1呼び出しで）。常にバイナリで、戻り値は任意の内容を往復できる
byte stringです。逐次／ストリーミング読みは`File`ハンドルを使います。
ファイルが存在しない・読込不可・ディレクトリの場合は`IOError`をthrowします。

```culebra
# doctest: skip
contents = FS.read('data.txt')
```

#### `FS.write(path: String, content: String) -> Nil`

`content`を`path`に書き込みます（作成または上書き）。バイナリ、
改行変換はありません。親ディレクトリが無い・書込不可の場合は`IOError`をthrowします。

```culebra
# doctest: skip — 隣にファイルを書く
FS.write('out.txt', 'hello\n')
```

### 問い合わせ

#### `FS.exists(path: String) -> Bool`

`path`に何かが存在するか。ファイル／ディレクトリ／シンボリック
リンクの区別はありません。空文字列や不正なパスは`false`です。

#### `FS.is_file(path: String) -> Bool`

`path`が通常ファイルならtrueです。シンボリックリンクは辿ります。

#### `FS.is_dir(path: String) -> Bool`

`path`がディレクトリならtrueです。シンボリックリンクは辿ります。

#### `FS.size(path: String) -> Long`

ファイルサイズ（バイト）です。`path`が存在しない／通常ファイルで
ない場合は`IOError`をthrowします。

### ディレクトリ変更系

#### `FS.list_dir(path: String) -> Array<String>`

`path`の直下エントリをファイル名（プレフィックスなし、`.` /
`..`除く）の配列で返します。順序はファイルシステム任せなので
必要なら明示的にソートしてください。`path`がディレクトリでなけ
れば`IOError`をthrowします。

```culebra
# doctest: skip
let names = FS.list_dir('/tmp/build')
assert_true(names.contains('out.o'))
```

#### `FS.mkdir(path: String) -> Nil`

ディレクトリを作成します。途中の親ディレクトリもまとめて作成します
（`mkdir -p`セマンティクス）。既存ならno-opです。パスがファイル
として存在する場合や作成に失敗した場合は`IOError`をthrowします。

#### `FS.temp_dir() -> String`

このマシンが一時ファイルを置くディレクトリです。POSIXでは`$TMPDIR`と
そのフォールバック、Windowsでは`GetTempPath`を使います。末尾に区切り文字を
付けないので、`FS.join`で区切りが二重になりません。プラットフォームが返した
パスがディレクトリでない場合は`IOError`をthrowします。

```culebra
assert_true(FS.is_dir(FS.temp_dir()))
```

#### `FS.mkdtemp(prefix: String) -> String`

`FS.temp_dir()`の下に`prefix`で始まる名前の新しいディレクトリを
作成し、そのパスを返します。名前を決めるだけでなく実際に**作成**するので、
同時に走る2つのプログラムが同じディレクトリを受け取ることはありません
（サフィックスは`Random`のエンジンではなくOSから引くので、`Random.seed`で
同じ種を与えた2つの実行でも一致しません）。削除は呼び出し側の責任です。

`prefix`はパスではなく名前です。存在しない親ディレクトリを含む場合は、
暗黙の`mkdir -p`は行わず`IOError`になります。

```culebra
let dir = FS.mkdtemp('build-')
assert_true(FS.is_dir(dir))
assert_eq(FS.dirname(dir), FS.temp_dir())
FS.remove(dir, recursive: true)
```

#### `FS.remove(path: String, recursive: Bool = false) -> Nil`

既定ではファイルまたは空ディレクトリを削除します。非空ディレクトリは
`IOError`になります。`recursive: true`ならディレクトリツリーを削除します（`rm -rf`）。
対象が存在しない場合や削除できない場合も`IOError`です。

```culebra
# doctest: skip
FS.remove('/tmp/build/out.o')
FS.remove('/tmp/build', recursive: true)
```

#### `FS.rename(src: String, dst: String) -> Nil`

`src`を`dst`にリネーム／移動します（同一ファイルシステム内ではatomic）。
失敗時は`IOError`をthrowします。

#### `FS.copy(src: String, dst: String, recursive: Bool = false) -> Nil`

ファイルをコピーします（`dst`が既存なら上書き）。`recursive: true`なら
ディレクトリツリーをコピーします。失敗時は`IOError`をthrowします。

#### `FS.chmod(path: String, mode: Long) -> Nil`

`path`の権限ビットを`mode`（整数、通常は8進リテラル`0o755`/`0o644`）に
設定します。`mode`は下位12ビット（所有者/グループ/その他の`rwx` +
setuid/setgid/sticky）にマスクされ、既存ビットを置き換えます。現在のビットは
`FS.stat(path).mode`で読めます。存在しない場合や権限変更に失敗した場合は
`IOError`です。

プラットフォームをまたいで通用するのは所有者のwriteビットだけです。Windows
は権限ビットではなく読み取り専用属性を1つ持つので、どのファイルも`0o666`か
`0o444`として読め、modeは往復しません（`FS.chmod(p, 0o755)`の後の
`FS.stat(p).mode`は`0o666`）。所有者writeを落とす（`0o444`）・再び立てる、
という操作だけがどこでも同じように振る舞います。

```culebra
# doctest: skip
FS.chmod('deploy.sh', 0o755)        # 実行可能にする
inspect(FS.stat('deploy.sh').mode)  # 493  (0o755)
```

#### `FS.chown(path: String, owner = nil, group = nil) -> Nil`

`path`の所有者・グループを変更します。`owner`/`group`はそれぞれ名前（`String`）・
数値id（`Long`）・`nil`（その項目は変更しない）を受け取ります。現在のidは
`FS.stat(path).uid` / `.gid`で読めます。所有者の変更には通常rootが必要で、グループは
所属グループへなら一般ユーザでも変更できます。存在しないパス・不明な名前・権限失敗は
`IOError`、String/Long/Nil以外の引数は`TypeError`です。

```culebra
# doctest: skip
FS.chown('app.log', group: 'staff')   # グループだけ名前で設定、所有者は維持
FS.chown('data', 'deploy', 'deploy')  # 両方を名前で（root）
```

### stat / メタデータ

#### `FS.stat(path: String) -> Object`

`{size, is_dir, is_file, is_symlink, mtime, mode, uid, gid}`を返します。`size`は
バイト（非通常ファイルは0）、`mtime`はUnix epoch秒、`mode`は権限ビットの整数
（8進と比較します: `st.mode == 0o644`）、`uid`/`gid`は所有者・グループidです。
`is_symlink`はリンク自体を、他フィールドはリンク先を見ます。存在しなければ
`IOError`です。

WindowsにはPOSIXの所有者モデルが無いので、`uid`と`gid`は代替値を持つのでは
なく**フィールドごと存在しません**。`st.uid`は`nil`になり、そのプラット
フォームが所有者idを持つかは`st.has('uid')`で問います。`mode`はどこにでも
ありますが、Windowsは権限ビットではなく読み取り専用属性を1つ持つだけなので
意味が薄くなります（下の`FS.chmod`を参照）。

```culebra
# doctest: skip
let st = FS.stat('config.toml')
inspect(st.size)
```

### 再帰探索

#### `FS.walk(path: String) -> Array<String>`

`path`配下の全パスを、再帰的に深さ優先で返します。各要素はフルパスです。
読む権限の無いディレクトリは要素には入りますが、その中へは降りません。
`path`がディレクトリでないとき、`path`自体が読めないとき、配下の読み込みが
それ以外の理由で失敗したときは`IOError`です。

#### `FS.glob(pattern: String) -> Array<String>`

glob `pattern`にマッチするパス（ソート済み）。セグメント単位で
`*` / `?` / `[...]`、`**`で再帰下降。1文字はコードポイントなので、
`?`は`é`をまるごと1文字として合わせます。シェル流globで`Regex`とは
別物です。

```culebra
# doctest: skip — 作業ディレクトリを読む
let sources = FS.glob('src/**/*.cul')
```

### 変更の監視

#### `FS.watch(path: String, recursive: Bool = true, match: Array? = nil) -> WatchHandle`

ディレクトリの変更を監視します。ハンドルの反復は次の変更までブロック
し、`{path, kind}`を返します。`path`は絶対・正規化済み（シンボリック
リンク解決済みなので、macOSでは`/tmp`配下が`/private/tmp`配下として
報告される）、`kind`は`'created'` / `'modified'` / `'deleted'`。
`match`は指定拡張子で終わるパスだけを通します（先頭ドットは有無どちら
でも可。`'cul'`と`'.cul'`は同じフィルタです）。判定はイベントをキューに積む
前に行うので、弾かれた変更はキューに入りません。
ディレクトリでなければ`IOError`、`match`が文字列配列でなければ
`TypeError`。

`recursive: false`は監視をそのディレクトリ直下の項目に絞ります。サブ
ディレクトリの*下*で起きた変更は報告されませんが、サブディレクトリ項目
そのものの変更は報告されることがあります。中のファイルが書かれたときに
タイムスタンプが動いたことを、Windowsは報告しますが、inotifyとFSEventsは
報告しません。

バックエンドはmacOSがFSEvents、Linuxがinotify、Windowsが
`ReadDirectoryChangesW`。

```culebra
# doctest: skip — 割り込みまで監視を続ける
for e in FS.watch('src', match: ['.cul']) {
  println("{e.kind} {e.path}")
}
```

イベントは監視を開いた時点から積まれるので、最初の取り出しより前に起き
た変更も届きます。ハンドルはそのまま反復でき、`break`しても使えるまま
です。名前付きハンドルは再度反復できます:

```culebra
# doctest: skip — 割り込みまで監視を続ける
let w = FS.watch('src')
for e in w { break }        # ハンドルは開いたまま
for e in w { break }        # 前のループの続きから
w.close()
```

`close()`で監視を止めます。スコープを抜けたハンドルは自分で閉じるので、
匿名の`for e in FS.watch(p)`はループ終了時に停止します。監視は開いた
スレッドに属し、isolateへ送ることはできません。

意図的に約束していないことが3点あります。**kindはOSの粒度でのbest
effort**です。FSEventsは短い窓の中で同一パスへの複数の変更を1イベント
に畳み、inotifyは個別に報告するため、同じ編集が片方では1イベント、もう
片方では2イベントになりえます。**renameはペアになりません**。旧パスの
`deleted`と新パスの`created`として別々に届きます。**重複排除も
debounceもせず**、キューは無制限です。木の変化より遅い消費者はイベント
を落とすのではなくメモリを消費します。

待機中の反復を終わらせられるのは`break`・Ctrl+C・実行中のisolateの
キャンセルだけです。タイムアウトやノンブロッキング取得はありません。

### パス解決

#### `FS.abspath(path: String) -> String`

`path`の絶対・正規化形（カレントディレクトリ基準）。シンボリック
リンクは解決しません。

#### `FS.realpath(path: String) -> String`

シンボリックリンクを解決した正準パス（`weakly_canonical`、末尾の
存在しない要素は保持）。

#### `FS.normpath(path: String) -> String`

ファイルシステムに触れず字句的に正規化（`.` / `..` / 重複区切りを
畳む）。

#### `FS.is_abs(path: String) -> Bool`

`path`が絶対パスか。

### シンボリックリンク

#### `FS.symlink(target: String, link: String) -> Nil`

`target`を指すシンボリックリンクを`link`に作成。

#### `FS.readlink(path: String) -> String`

シンボリックリンクの参照先を読みます。`path`がリンクでなければ
`IOError`です。

#### `FS.is_symlink(path: String) -> Bool`

`path`がシンボリックリンク自体か（参照先でなく）。

### `Path` — 流暢なラッパ

`Path`は`FS.*`ヘルパの上の薄い**不変**ラッパです。`FS`が原始層
（生の`String`パスを受け、`String`／値を返す）で、`Path`はパスを持ち
回る糖衣層で、パス文字列を手で引き回さずに済みます。各操作は新しい
`Path`（成分は`String`）を返し、`Path`は決して破壊的に変更されません。

短いスクリプトでは`FS.*`を、パスを段階的に組み立てたり複数の操作へ
渡したりする所では`Path`を使います。`/`演算子とプロパティ連鎖の方が読みやすく
なります:

```culebra
# doctest: skip
let root = Path.new(FS.dirname(Sys.script)).resolve()
for src in root.glob("*/content.src.js") {
  let dst = src.parent / "content.js"  # vs FS.join(FS.dirname(src), …)
  dst.write(transform(src.read()))
  IO.print("{src.parent.name}/content.js\n")  # vs FS.basename(FS.dirname(src))
}
```

`Path.new(s)`で構築します（`s`は`String`または別の`Path`）。パスを
取るメソッド（`join`, `/`, `rename`, `==`）はいずれも`String`か`Path`
を受けます。文字列補間（`"{p}"`）と`to_string(p)`は生のパス文字列を
返します。

| メンバー | 返り値 | 委譲先 |
|---|---|---|
| `p / other` / `p.join(other)` | `Path` | `FS.join` |
| `p.name` | `String`（末尾成分） | `FS.basename` |
| `p.stem` | `String`（拡張子なしの名前） | `FS.stem` |
| `p.suffix` | `String`（ドット込み拡張子） | `FS.extension` |
| `p.parent` | `Path` | `FS.dirname` |
| `p.resolve()` | `Path`（絶対） | `FS.abspath` |
| `p.exists()` / `p.is_file()` / `p.is_dir()` | `Bool` | `FS.*` |
| `p.read()` / `p.write(content)` | `String` / `Nil` | `FS.read` / `FS.write` |
| `p.mkdir()` | `Nil`（親も作成） | `FS.mkdir` |
| `p.remove(recursive=false)` | `Nil` | `FS.remove` |
| `p.rename(dst)` | `Path`（移動先） | `FS.rename` |
| `p.list()` | `Array<Path>`（ディレクトリ項目） | `FS.list_dir` |
| `p.glob(pattern)` | `Array<Path>` | `FS.glob` |
| `p.walk()` | `Array<Path>`（再帰） | `FS.walk` |
| `p.str()` | `String`（エスケープハッチ） | — |

`name` / `stem` / `suffix` / `parent`は **getter**（純粋な文字列導出）で、
括弧なしで読みます。`p.parent().name()`ではなく`p.parent.name`と書きます（括弧付き
の呼び出しも動きます）。下段のファイルシステム操作はI/Oを行いthrowし
うるためメソッドのままです。

2つの`Path`は内部パス文字列で比較します: `==`（`String`相手も可）と
`<` / `<=` / `>` / `>=`。よって`Path`配列はソート可能（`paths.sorted()`）で、
`min` / `max` / `Set`でも使えます。非パスとの順序比較は`TypeError`（意味のある
答えがないため）、一方`==`の非パス相手は単に`false`です。

`FS.*`ヘルパと`File.open` / `File.with`は、パスを取る所ならどこでも
`Path`を受けます（パス引数の型は`String | Path`）。よって`Path`は
`.str()`なしでそのまま流し込めます:

```culebra
# doctest: skip
let cfg = Path.new("/etc") / "app.conf"
let text = FS.read(cfg)  # FS.read(String | Path)
for line in File.open(cfg).lines() {
}  # File.open(String | Path)
```

こうしてopt-inするのは*パスを取る*標準ライブラリ関数だけです。それ
以外では`Path`と`String`は**別の型**のままです。ふつうの`fn(x: String)`
は`Path`を受け付けないので、型境界は意味を保ちます。`String`専用APIに
生文字列を渡すには`p.str()`（または`"{p}"`）を使ってください。

---

## 4. `File`

`File`はストリーミングI/O用の**状態を持つハンドル**で、`FS`の
一発の全読み書き（`FS.read` / `FS.write`）と対になります。`File.open`
またはスコープ付きの`File.with`で開きます。I/Oは常にバイナリ
（テキストモードの改行変換なし）で、`String`はbyte stringなので
任意の内容が往復します。

ハンドル（以下`f`）は4つのメソッド群を実装します — **Reader**（`read` /
`lines` / `chunks`）、**Writer**（`write` / `flush` / `sync`）、**Seekable**
（`seek` / `tell`）、**Closeable**（`close`）。どれが有効かはopen
モードに依ります。

### 開く

#### `File.open(path: String, mode: String = "r") -> File`

`path`を開きます。`mode`はCの`fopen`と同じで、`"r"`（読み）、`"w"`
（切り詰めまたは作成して書き）、`"a"`（追記、なければ作成）と、それぞれに
`+`を付けて逆向きも加えたものです。`"r+"`はファイルを切り詰めずにその場で
読み書きし、ファイルは存在しなければなりません。`"w+"`は切り詰めて、
書いたものを読み戻せます。`"a+"`はどこでも読め、書き込みは常に末尾に
入ります。`"a"`と`"a+"`のハンドルは末尾から始まります。それ以外のモードは
`ValueError`、開けなければ`IOError`です。

両方向に開いたハンドルは1つの位置で読み書きします。書き込みは直前の読みが
止まった所に入り、書いた後の読みはその先から始まります。間にseekは要りません
（Cのstdioでは要ります）。

#### `File.with(path: String, mode: String = "r", fn: Function) -> Any`

`path`を開き`fn(handle)`を呼び、あらゆる脱出経路（正常・`return`・
例外）でハンドルを閉じます。`fn`の戻り値を返します。`open` +
`defer { close }`のnative版で、ハンドルの寿命が1ブロックに収まる
時に最も明快です。

```culebra
# doctest: skip
let head = File.with('big.log', 'r', fn (f) {
  f.read(256)
})
# ファイルの4 KBをその場で書き換え、ディスクに載せる
File.with('pages.db', 'r+', fn (f) {
  f.seek(4096)
  f.write(page)
  f.sync()
})
```

### 資源安全 — 閉じる3つの方法

| パターン | 使う場面 |
|---|---|
| `File.with(p, m, fn (f) { … })` | ハンドルの寿命が1ブロックに収まる |
| `let f = File.open(p, m); defer { f.close() }` | 寿命が広い／他のロジックと混ざる |
| `for line in File.open(p).lines() { … }` | ストリーミング。iteratorがループ脱出（`break`含む）で閉じる |

明示的に閉じられなかったハンドルはGCバックストップが閉じますが、
それに頼らず上記3つのどれかを使ってください。

### Reader メソッド

#### `f.read() -> String` / `f.read(n: Long) -> String`

現在位置からストリーミングで読みます。`read()`は残り全部、`read(n)`
は最大`n`バイトを返します（EOFでは少なくなります）。ハンドル不要の一発全読みは
`FS.read(path)`を使います。

#### `f.lines() -> Iterator<String>`

行を順に返し、各行から末尾改行を取り除きます（`\n` / `\r\n` / `\r`の
すべてに対応）。iteratorがハンドルを所有し、ループ終了やbreakで閉じます。

```culebra
# doctest: skip
for line in File.open('access.log').lines() {
  if line.contains('ERROR') {
    inspect(line)
  }
}
```

#### `f.chunks(n: Long) -> Iterator<String>`

最大`n`バイトの固定長チャンクを順に返します（最後は短いことがあります）。
`lines()`と同じclose-on-exit契約。

### Writer メソッド

#### `f.write(data: String) -> Nil`

現在位置に`data`を書き込みます（生バイト、改行変換なし）。読み取り
専用ハンドルでは`IOError`です。

#### `f.flush() -> Nil`

バッファした書き込みをOSにフラッシュします。

#### `f.sync() -> Nil`

バッファした書き込みをフラッシュし、OSにファイルをディスクへ書かせます。
`sync`が戻った後にマシンが落ちても、書いた内容は残ります（`fsync`。macOSでは
ドライブ自身のキャッシュも書き出させる`F_FULLFSYNC`で、Rustの`sync_all`と
同じ）。`flush()`だけではバイトをOSに渡すだけです。書き込み用に開いて
いないハンドルでは`IOError`です。

#### `f.truncate(size: Long) -> Nil`

バッファした書き込みを反映したうえで、ファイルの長さを`size`バイトにします。
`size`より後ろは切り捨て、短いファイルはゼロのバイトで埋めます。カーソルは
動かないので、カーソルより手前で切り捨てた後に`write`すると、間がゼロの
バイトになります。先に`seek`してください。書き込み用に開いていないハンドル
では`IOError`、負の`size`は`ValueError`です。

### Seekable メソッド

#### `f.seek(offset: Long, whence: String = "set") -> Nil`

カーソルを移動します。`whence`は`"set"`（先頭から）/ `"cur"`（相対）/
`"end"`（末尾から。負の`offset`を使います）です。

#### `f.tell() -> Long`

現在のバイトオフセット。`f.seek(0, "end")`の後の`f.tell()`がファイルの
サイズです。

### Closeable

#### `f.close() -> Nil`

ハンドルを閉じ、書き込みをフラッシュします。冪等で、二重closeはno-opです。
閉じたハンドルへの操作は`IOError`です。

---

## 5. `Time`

Wall-clock時刻とmonotonic時刻、ISO 8601の入出力、カレンダー算術を扱います。
モジュールが提供するクラスは`Instant`（時点）と
`Duration`（時間幅）の2つで、内部表現はUnix epoch起点の`i64`
ナノ秒です（範囲 ±292年、完全ナノ秒精度）。この範囲を超える結果は
桁あふれせず`ValueError`になります。

タイムゾーンは**UTCとlocalのみ**です（`Asia/Tokyo`等の名前付き
ゾーンは将来対応）。各methodはkw-only `utc:`フラグを取ります。
`iso`は`utc: true`がデフォルトで（Z付きISO 8601がinteropの
wire formのため）、それ以外は`utc: false`（local）がデフォルトです。

### 取得

#### `Time.now() -> Instant`

現在のwall-clock時刻。NTPや手動時計調整の影響を受けるので、
経過計測には`Time.monotonic`を使ってください。

#### `Time.monotonic() -> Float`

プロセスの起動からの経過秒数です（sub-秒精度）。厳密に非減少で、
壁時計の変更の影響を受けません。ベンチやtimeoutの基本ツールです。
`Sys.time()`も同じ時計を同じ原点から読み、`CULEBRA_GC_TRACE`が出す
時刻も同じです。

```culebra
# doctest: skip
let t0 = Time.monotonic()
do_work()
inspect("elapsed: {Time.monotonic() - t0} s")
```

#### `Time.sleep(secs: Float) -> Nil`

現在のスレッドを`secs`秒以上ブロックします。負値や0はno-opです。

### `Instant` コンストラクタ

#### `Time.from_iso(s: String) -> Instant`

ISO 8601タイムスタンプをparseします。受け付けるvariantは次のとおりです:

- `2026-05-20T15:30:00Z`
- `2026-05-20T15:30:00.123Z`
- `2026-05-20T15:30:00.000123456Z`（ns精度の入力）
- `2026-05-20T15:30:00+09:00`
- `2026-05-20T15:30:00-0900`
- `2026-05-20`（日付のみ。UTC 0:00として扱います）
- `2026-05-20T15:30`（秒省略）

不正な入力は`ValueError`をthrowします。暦の範囲外の値（`2026-13-01`、
`2025-02-29`、`T25:00`）も不正な入力で、翌月や翌日への繰り上げは行いません。

#### `Time.from_unix(secs: Long|Float) -> Instant`

Unix epoch秒から構築します。Longなら正確に、Floatならsub-秒精度で、
最も近いナノ秒に丸めます。

#### `Time.from_parts(p: Object, utc: Bool = false) -> Instant`

parts dictからtimestampを組み立てます（`Instant.parts`の逆操作）。
認識するキーは`year`、`month`、`day`、`hour`、`minute`、`second`、
`nanosecond`で、デフォルトは`year=1970`、`month=1`、`day=1`、その他0です。それ
以外のキーは無視されます。認識するキーの値がLongでなければ`TypeError`、暦の範囲
（`month`は1〜12、`day`はその月の日数まで、`hour`は0〜23、`minute`と
`second`は0〜59、`nanosecond`は10⁹未満）を外れると`ValueError`です。

#### `Time.parse(s: String, fmt: String) -> Instant`

非ISO入力向けの厳格なstrftime parseです。formatはPOSIX `strptime`
に準拠します。`s`が`fmt`に一致しないとき、`fmt`を読み終えても文字が
残るとき、項目が暦の範囲（`Time.from_parts`と同じ）を外れるときは
`ValueError`をthrowします（`2026-02-30`は3月に繰り上げずに拒否します）。`fmt`に
ない項目は`Time.from_parts`と同じ既定値（`year=1970`、`month=1`、
`day=1`、その他0）になります。結果はlocal timeとして解釈されます。

```culebra
Time.parse("2026/05/20 15:30:00", "%Y/%m/%d %H:%M:%S")
```

### `Instant` method

#### `t.iso(utc: true) -> String`

ISO 8601形式で、完全ナノ秒精度です（小数部が0の場合は省略）。デフォ
ルトはUTC（`...Z`）で、`utc: false`ならlocal time + `±HH:MM` offsetになります。

#### `t.format(fmt: String, utc: false) -> String`

strftime formatで整形します。デフォルトはlocal timeです。

```culebra
# doctest: skip
t.format("%Y-%m-%d %H:%M:%S")  # local
t.format("%Y%m%d", utc: true)  # 20260520
```

#### `t.parts(utc: false) -> Object`

`{year, month, day, hour, minute, second, nanosecond, weekday,
dayofyear}`に分解します。`weekday`はISO 8601起点（`0=Mon`、`6=Sun`）、
`dayofyear`は1-based（`1..366`）です。

```culebra
let p = Time.now().parts()
if p.hour >= 9 && p.hour < 17 {
  inspect("business hours")
}
```

#### `t.weekday(utc: false) -> Long`

weekday単体（0=Mon..6=Sun）を返します。`parts()`のObject allocationを
避けたい場合に使います。

#### `t.add(years=0, months=0, days=0, hours=0, minutes=0, seconds=0, utc: false) -> Instant`

カレンダー算術です。`years` / `months`は**月末clamp**セマンティ
クスです: `2026-01-31 + 1ヶ月 → 2026-02-28`、
`2024-01-31 + 1ヶ月 → 2024-02-29`（うるう年）。日以下の単位は単純
加算です。

```culebra
let next_month = Time.now().add(months: 1)
let next_quarter = Time.now().add(months: 3)
let next_year = Time.now().add(years: 1)
```

#### `t.start_of(unit: String, utc: false) -> Instant`

カレンダー単位の先頭に丸めます。`unit`は`"year"` / `"month"` /
`"day"` / `"hour"` / `"minute"`のいずれかで、それ以外は`ValueError`です。

```culebra
# doctest: skip
let day_bucket = t.start_of("day")
let hour_bucket = t.start_of("hour")
```

#### `t.unix() -> Float`、`t.unix_nanos() -> Long`

Unix epochをFloat秒（現在時点で約400ns精度）またはLong ns
（loss-less）で取得します。

### `Duration` コンストラクタ

```culebra
# doctest: skip
Time.seconds(n)  # n 秒
Time.milliseconds(n)
Time.minutes(n)
Time.hours(n)
Time.days(n)
```

`n`はLongでもFloatでも構いません。Longは正確に換算し、小数単位は最も近い
ナノ秒に丸めます。

### `Duration` method

#### `d.seconds() / .milliseconds() / .minutes() / .hours() / .days() -> Float`

指定単位での値（小数単位をround-tripするため常にFloat）。

#### `d.abs() -> Duration`

絶対値（負のdurationを正に）。

### 演算子オーバーロード

```culebra
# doctest: skip
let t = Time.now()
let one_hour = Time.hours(1)

t + one_hour            # Instant + Duration → Instant
t - one_hour            # Instant - Duration → Instant
t1 - t2                 # Instant - Instant → Duration

Time.minutes(1) + Time.seconds(30)   # → Duration (90s)
one_hour * 2                          # → Duration（Longは正確）
one_hour / 2                          # → Duration（Longは切り捨て）
-one_hour                             # → Duration

a < b, a <= b, a == b                 # 両クラスで自然な順序
```

どちらもナノ秒を包むクラスですが、互換ではありません。意味を持たない
組み合わせ（`t1 + t2`、`t < one_hour`、どちらかが素の数値）は、黙って
計算せずに受け取った型を明示した`TypeError`になります。等値比較だけは
例外で、他の型との`==`はエラーではなく`false`です。

---

## 6. `Random`

乱数生成。Mersenne-Twister-64エンジンを使います（VMとJITで同じ）。
メインのプログラム、各isolate、`Parallel`の各要素、サーバーの各
ワーカーは、それぞれ自分のエンジンから引きます。`Random.seed(n)`は
呼んだコードのエンジンをリセットし、そこでの以降の引きを1回の
プログラム実行内で再現可能にします。`seed`を呼ばなければ、メインの
プログラムのエンジンは`std::random_device`で初期化されます。

ほかのエンジンは、それを始めたエンジンから種を受け取るので、メインの
プログラムで1回`Random.seed`すればそこまで届きます。

- isolate（`Isolate.spawn`、`Isolate.spawn_source`、
  `Channel.fan_in(items, fn)`が始める生産者）は、起動したエンジンから
  1回引いた値を種にします。`Random.seed(n)`の後、同じ順に起動した
  isolateは同じ数を引きます。起動のたびに、起動した側の系列は1回分
  進みます。
- `Parallel`は1回の呼び出しで1回引き、各要素はその値と要素の番号から
  作った種で始めます。そのため、どのワーカーが走らせても、要素は同じ
  数を引きます。
- サーバーのワーカー（`Http.server`のハンドラー、`listener.serve`）も
  同じように、ワーカーごとに種を受け取ります。どのワーカーがどの
  リクエストに答えるかは決まっていないので、実行ごとに同じ数には
  なりません。

### `Random.seed(n: Long) -> Nil`

呼んだコードのエンジンを再シードします。同じ`n`なら同じ系列になります。

```culebra
Random.seed(42)
```

### `Random.int(lo: Long, hi: Long) -> Long`

半開区間`[lo, hi)`からの一様整数です。`hi > lo`が必須で、
違反すると`TypeError`になります。

```culebra
Random.seed(0)
inspect(Random.int(0, 10))  # 0..9
```

### `Random.uniform(lo: Float, hi: Float) -> Float`

半開区間`[lo, hi)`からの一様実数。`Long`引数も受け付け、
`Float`に昇格します。

### `Random.gauss(mu: Float, sigma: Float) -> Float`

平均`mu`、標準偏差`sigma`のガウス分布から1サンプルを取ります。
`Long`引数は`Float`に昇格します。

```culebra
Random.gauss(0.0, 1.0)  # 標準正規
```

### `Random.shuffle(a: Array) -> Nil`

Fisher–Yatesによるインプレース置換。`nil`を返し、引数は破壊的に
並び替えられます。

### `Random.weighted_choice(pop: Array, weights: Array) -> Any`

対応する`weights`に比例する確率で`pop`から1要素を取り出します。
`weights`はすべて数値かつ`pop`と同じ長さである必要があります。
空の場合や長さが一致しない場合は`TypeError`です。重み`0`は選ばれません。負または
有限でない重み、およびすべてが`0`の重みは`ValueError`です。

```culebra
Random.weighted_choice(['hit', 'miss'], [1, 9])  # ~10% 'hit'
```

### `Random.choice(pop: Array) -> Any`

`pop`から一様な確率で1要素を取り出します。`pop`が空なら`TypeError`。

```culebra
Random.seed(0)
Random.choice(['rock', 'paper', 'scissors'])
```

---

## 7. `Sys`

プロセスレベルの情報。

### `Sys.argv -> Array`

スクリプトにコマンドラインで渡された`String`引数の配列。最初の
非フラグ引数がスクリプトパスで、**それより後ろ**がすべて`argv`
として取り込まれます。culebra自身のフラグ
（`--jit`・`--debug`など）はスクリプトパスより前に置く必要があり
ます。末尾引数が無い場合やREPL実行時は空配列です。

```culebra
# doctest: skip — マシン固有の値を印字する
# $ culebra run.cul hello world
inspect(Sys.argv)  # ['hello', 'world']
# $ culebra --jit run.cul hello   →  ['hello']   (--jit は culebra 用)
```

単独の`--`は任意のescape hatchです。フラグ解析を打ち切るので、
ダッシュで始まるファイル名でも次の引数をスクリプトにできます
（例: `culebra -- -weird.cul`）。通常は不要です。

`culebra build`で作ったバイナリも同じ形で（プログラム名を同様に除いて）
実行時の引数を返します。値はプロセス全体で共有されるので、
[isolate](#12-isolate)やworkerスレッド上のHTTPハンドラでも
メインスレッドと同じ配列が読めます。唯一の例外は
[`Isolate.spawn_source`](#isolatespawn_sourcesource-args-name--source---handle)
で実行したソースで、渡された引数を読みます。

### `Sys.exit(code: Long) -> Nil`

指定の終了コードでプロセスを即座に終了します。呼び出しは戻らず、
保留中の`defer`文も**実行されません**。ほかのisolateはその場で止まります。
複数のisolateから同時に呼んでもプロセスは1度だけ終わり、終了コードは
そのうちのどれか1つになります。

```culebra
# doctest: skip
if error_occurred {
  Sys.exit(1)
}
```

### `Sys.on_uncaught(f: Function) -> Nil`

捕まえられなかったエラーでプログラムが終わるときに、`f`を1回呼びます。引数は、
プログラムがこれから標準エラーに出す文（`Kind: message`と、起きた
場所、そこに至った呼び出し）です。標準エラーを誰も見ないプログラム（ダブル
クリックで開くゲームなど）が、理由をファイルに残すためのものです。ほかは何も
変わりません。文は今までどおり出て、終了コードも同じです。

`f`は、エラーが通り抜けた`defer`のあとに動きます。この呼び出しより後の`import`
の中で起きたエラーも届くので、最初に`import`するモジュールで設定すれば、その後の
モジュールすべてのエラーを受け取れます。捕まえなかったCtrl+Cは`"interrupted"`
です。`Sys.exit`はエラーではないので、呼ばれません。`f`自身が捕まえなかった
エラーは表示され、プログラムは元のエラーで終わります。`f`の中で`Sys.exit`を呼ぶと、
その終了コードでそこで終わり、報告の文は出ません。

呼ばれるのは最後に設定した`f`です。設定したプログラムだけのもので、isolateの中の
エラーは`join()`に届くため、isolateの中で設定した`f`は呼ばれません。

```culebra
# doctest: skip — プログラムが終わる
Sys.on_uncaught(fn (report) {
  File.with('crash.txt', 'a', |f| f.write("{Time.now().iso()} {report}\n"))
})
throw 'no map'
# 標準エラー:  uncaught: no map
#                at prog.cul:4:1
#                    4 | throw 'no map'
#                      | ^
# crash.txt:   2026-01-02T03:04:05Z uncaught: no map（続く行も同じ）
```

### `Sys.env(name: String, fallback = '') -> Any`

環境変数`name`の値を返します。未設定の場合は`fallback`をそのまま返します。
既定値が`''`なので、1引数形式は従来どおり`String`を返します。

`fallback`は型を問わずそのまま返るため、`nil`を渡すことで「未設定」と
「空文字列が設定されている」を区別できます。1引数形式はどちらも`''`に
なります。

```culebra
# doctest: skip — マシン固有の値を印字する
inspect(Sys.env('HOME'))                # '/Users/alice'
inspect(Sys.env('NOT_A_VAR'))           # ''
inspect(Sys.env('PORT', '8080'))        # '8080'（PORT未設定時）
inspect(Sys.env('NOT_A_VAR', nil))      # nil — 未設定
inspect(Sys.env('SET_BUT_EMPTY', nil))  # '' — 設定済みで空文字列
```

### `Sys.set_env(name: String, value: String) -> Nil`

環境変数`name`を`value`に設定します（既存の値は上書き）。変更はこのプロセス
（`Sys.env`経由）と、以降に起動する子プロセス（例: `Proc.run`）から見えます。
失敗時（不正な変数名など）は`IOError`を送出します。

```culebra
Sys.set_env('CULEBRA_MODE', 'fast')
inspect(Sys.env('CULEBRA_MODE'))  # => 'fast'
```

### `Sys.getcwd() -> String`

現在の作業ディレクトリの絶対パスを返します。パス中のシンボリックリンクは
解決されます。ディレクトリを特定できない場合（プロセスの足元でディレクトリが
削除された等）は`IOError`を送出します。

```culebra
# doctest: skip — マシン固有の値を印字する
inspect(Sys.getcwd())  # '/Users/alice/project'
```

### `Sys.chdir(path: String) -> Nil`

プロセスの作業ディレクトリを`path`に変更します。パスが存在しない、または
ディレクトリでない場合は`IOError`を送出します。

```culebra
# doctest: skip — マシン固有の値を印字する
Sys.chdir('/tmp')
inspect(Sys.getcwd())  # '/tmp'（または解決後のパス）
```

### `Sys.data_dir(app: String) -> String`

`app`がプロセスを越えて残すデータ（セーブファイル、ハイスコア、設定）を
置くユーザーごとのディレクトリを返します。規約はプラットフォームのものに
従います:

| プラットフォーム | ディレクトリ |
|---|---|
| macOS | `~/Library/Application Support/<app>` |
| Windows | `%APPDATA%\<app>`（未設定なら`%USERPROFILE%\AppData\Roaming\<app>`） |
| その他 | `$XDG_DATA_HOME/<app>`、未設定なら`~/.local/share/<app>` |

ディレクトリは**作成しません**。最初に書き込むときに`FS.mkdir`が親ごと作ります。
`app`は単一のパスセグメントでなければならず、空文字列・`/`や`\`や`:`を含む
名前・`.`・`..`はいずれも`ValueError`になります。したがって戻り値がベース
ディレクトリの外を指すことはありません（Windowsのドライブレターは、付け足す
のではなくベースを置き換えてしまうため）。プラットフォームのベースディレクトリを
決定できない場合（`HOME`が無い、`APPDATA`も`USERPROFILE`も無い）は`IOError`を
送出します。

```culebra
# doctest: skip
let dir = Sys.data_dir('samegame')
FS.mkdir(dir)
FS.write(FS.join(dir, 'scores.json'), JSON.stringify(scores))
inspect(dir)  # '/Users/alice/Library/Application Support/samegame'
```

### `Sys.executable -> String`

実行中のculebraバイナリの絶対パスです。`culebra`が`PATH`にあることに頼らず、
culebraのworkerコピーを起動するのに使います。例:
`Proc.run([Sys.executable, "worker.cul"], ...)`。（AOTビルドされたプログラムでは
その単体バイナリ自身のパスになります。）

```culebra
# doctest: skip — マシン固有の値を印字する
inspect(Sys.executable)  # '/usr/local/bin/culebra'
```

### `Sys.script -> String?`

実行中スクリプトの絶対パス（`__file__`相当）です。カレントディレクトリに頼らず、
スクリプトの隣にあるファイルを解決するのに使います:
`FS.join(FS.dirname(Sys.script), "data.txt")`。実行時にソースファイルが存在しない
場合（REPL、パイプした`stdin`、`.cul`を持たないAOTビルドされたバイナリ。AOTの
場合は`Sys.executable`を使います。`Isolate.spawn_source`で実行したソース）は
`nil`です。

```culebra
# doctest: skip — マシン固有の値を印字する
inspect(Sys.script)  # '/Users/alice/project/build.cul'
```

### `Sys.os() -> Object`

プログラムが動いているOSを、3つのStringで返します。

| キー | 値 |
|---|---|
| `name` | `"macos"`、`"linux"`、`"windows"`、`"wasm"` |
| `version` | macOSの製品版（`"15.6"`）、Linuxのカーネルのリリース、Windowsの`major.minor.build`（`"10.0.26100"`）。分からないときは`""` |
| `arch` | 実行ファイルが対象とするCPU：`"arm64"`、`"x64"`、`"wasm32"` |

```culebra
let os = Sys.os()
inspect(['macos', 'linux', 'windows'].contains(os.name))  # => true
```

### `Sys.time() -> Float`

**単調時計**で測った、プロセスの起動からの経過秒数。壁時計の補正で
巻き戻ることがないので、コード区間の計測にはこちらを使います（日時が
必要なら`Time.now()`、§5）。`Time.monotonic()`（§5）は同じ値を返します。

```culebra
let t0 = Sys.time()
let sum = range(1000).reduce(0, |a, x| a + x)
inspect(Sys.time() - t0 >= 0.0)  # => true
```

### `Sys.memory_footprint() -> Long?`

このプロセスが今使っているマシンのメモリをバイトで返します。macOSでは
physical footprint（アクティビティモニタが出す値）、Linuxでは常駐サイズ、
Windowsではワーキングセットです。分からない環境（WASM）では`nil`です。
`GC.stat()`と違い、GCのヒープだけでなくプロセス全体の値で、ランタイムと
そのバッファも入ります。コレクションは走らず、軽いので、フレームを描き
ながら呼べます。

```culebra
inspect(Sys.memory_footprint() / 1_048_576)  # メガバイト。例: 12
```

### `Sys.recursion_limit() -> Long`

同時に開いていられる関数呼出しの数の上限です。これを超える次の呼出しは
`RecursionError`（言語仕様§15）になり、下の`Sys.set_recursion_limit`で
変えられます。上限は
Pythonと同じ1000です。わざと深く再帰するプログラム（入れ子の入力を読む
パーサなど）は上げ、暴走した再帰を早く失敗させたいテストは下げます。1未満は
`ValueError`です。設定したプログラム（またはisolate）にだけ効き、isolateや
ワーカーは1000から始まります。

1000フレームまでは数だけで確かめます。それを超えると呼出しのたびに
ネイティブスタックの残りも確かめるので、スタックに収まらない上限は、
クラッシュではなく、そう告げる`RecursionError`（`the stack is full at
depth N`）で終わります。どこまで深く行けるかはエンジンによります。
`--jit`では単純な再帰関数が、プログラムが走る16MBのスタックでおよそ
65,000フレームまで行けます。VMはフレームをヒープに置くので上限まで
行けますが、フレームごとにメモリ（約300バイト）を使います。段ごとに
ネイティブコードを通る再帰（`map`のコールバック、演算子のメソッド、
コンストラクタ）は、VMでもネイティブスタックを使い、数千段で終わります。

```culebra
let depth = fn (n) { n == 0 ? 0 : 1 + depth(n - 1) }
inspect(Sys.recursion_limit())                       # => 1000
inspect(try { depth(1500) } catch e { e.message })   # => 'maximum recursion depth exceeded (1000)'
Sys.set_recursion_limit(2000)
inspect(depth(1500))                                 # => 1500
Sys.set_recursion_limit(1000)
```

### `Sys.set_recursion_limit(limit: Long) -> Nil`

`Sys.recursion_limit()`が答える上限を、この後の呼出しに対して設定します
（上を参照）。

### `GC` — ヒープ情報の取得

`GC.stat()`はフルコレクションを実行し、その直後の生きたヒープを表す
`Object`を返します:

| キー | 型 | 意味 |
|---|---|---|
| `live_objects` | `Long` | 到達可能なヒープオブジェクト数 |
| `rc_objects` | `Long` | 到達可能な *参照カウント* オブジェクト数（traced-onlyなString/StringViewを除く） |
| `heap_bytes` | `Long` | それらが占めるバイト数 |
| `shapes` | `Long` | これまでに作られたオブジェクト配置の数（プロセス内の全isolateの分） |

先にコレクションを走らせるので、数値はsweep待ちの循環残渣ではなく
*到達可能な* 状態を表します。呼び出し自体が結果`Object`を確保するため、
連続して読むと小さな定数分だけ差が出ます。絶対値ではなく対象コード前後の
差分（delta）を測ってください。

このコレクションは根をスタック走査ではなく参照カウント（CPythonの
`gc_refs`）から決めるので、プログラムのどのオブジェクトが生き残るか、
つまりどの孤児の`__drop__`が発火するかは参照カウントだけで決まり、どの
backendでも毎回同じになります。したがって`rc_objects`は同じプログラムなら
決定的な値で、executorと`--jit`は同じ値を返します。
`live_objects`は保守的なスタック走査でトレースされるStringも数えるので
数個ぶれることがあります。2回の呼び出しの間に走るバックグラウンドの
コレクションも保守的で、より安価です。`--jit`と、`culebra build`で
作ったプログラムでは、関数が呼び出しに渡したString、または呼び出しから
受け取ったStringを捨てても、その関数が戻るまで到達可能なまま残ることが
あります。走っている関数ごとに多くて数個なので、深い再帰では1段ごとに
1つほど残りえ、それぞれその段が戻るときに解放されます。最適化器を
通っていないコードでは、関数の中で呼び出しをする箇所ごとに1つ残り
えます: `--jit-faststart`や`-O0`ではすべての関数で、`--jit`では長い
関数（コンパイルしたコードのサイズの上限を超えたもの。呼び出しをする文が
数十あれば届きえます）でそうなります。長い関数は何度も呼ばれるまで
最適化されずに走るので、トップレベルやメインループのように一度だけ
入る関数では、戻るまで残ります。`culebra build`はサイズによらずすべての
関数を最適化します。executorは、関数が呼び出しに渡したStringを持ち
続けません。executorで残るのは上の数個です。ローカル変数が持つStringは、
どのエンジンでも、変数を最後に使ったあとも、そのブロックが終わった
あとも、関数が戻るまで到達可能なまま残ることがあります。`--jit`と
ビルドしたプログラムでは、変数がもう使われなければ、それより早く解放
されることもあります。

```culebra
# doctest: skip
let base = GC.stat().live_objects
build_some_structure()
inspect(GC.stat().live_objects - base)  # 構造が保持しているオブジェクト数
```

これはリーク回帰テストの土台になります。多数の反復をまたいでdeltaが有界に
留まることをassertします。メモリはそれ以外は自動管理です。メモリモデルと
確定的`__drop__`は言語仕様を参照してください。

`shapes`はヒープ上のオブジェクトの数ではありません。プログラムのObjectが
これまでに必要とした固定スロット配置の数で、配置はプロセスが終わるまで
残るので、この値は増えるだけです。ウォームアップを終えたプログラムでは
止まります。増え続けるなら、キーの組ごとに配置を作っているということで、
これは他のどの数にも表れません。プログラムが計算したキー（添字のキーや
パースした文書のキー）が作る配置はプロセス全体で8,192個までで、それを
超えて新しい配置が要るObjectは自分専用のハッシュ表にキーを持ちます
（言語仕様のObjectの節を参照）。そのため、その場合もこの値は頭打ちに
なります。最初の`GC.stat()`は自分の結果に要る配置をいくつか作ります。

`GC.refcount(value)`はヒープ値が開いている参照の数を返します。参照カウントを
持たない値では`nil`です。`Long`・`Float`・`Bool`・`nil`は即値で、`String`は
カウントでなくトレースで管理されます。これは`GC.stat()`では答えられない
問いに答えます。決して回収されない値（例えばnamespaceから到達可能なもの）は、
参照がいくら積み上がってもオブジェクト数を1つも増やさないので、そうした値に
対して漏れた参照はオブジェクト数の計測には写りません。

```culebra
let obj = {a: 1}
let base = GC.refcount(obj)
for _ in range(100) {
  let alias = obj
}
inspect(GC.refcount(obj) - base)  # => 0
```

絶対値ではなく必ずdeltaとして読んでください。答えを返している間その呼び出し自身が
参照を1つ持っていますし、ランタイムがrootとして保持している値は、プログラムから
見える数よりはるかに大きな値を返します。

---

## 8. `Tensor`

N次元数値テンソル。lazy計算グラフを構築し、`Tensor.eval(...)`で
BLAS / vDSP経由のカーネルを起動して値を確定します。dtypeは
`Float32`のみ、形状はvariadicか`[m, n]`
配列で指定します。`transpose` / `slice` / `reshape`はzero-copy viewです。

```culebra
let A = Tensor.from([[1.0, 2.0, 3.0], [4.0, 5.0, 6.0]])    # [2, 3]
let B = Tensor.from([[1.0, 0.0], [0.0, 1.0], [1.0, 1.0]])  # [3, 2]
let C = A.dot(B) + 1.0                                     # lazy: グラフを作るだけ
Tensor.eval(C)                                             # ここで BLAS GEMM が走る
inspect(C.shape())                                         # => [2, 2]
inspect(C.to_array())                                      # => [[5.0, 6.0], [11.0, 12.0]]
```

### 構築（名前空間関数）

#### `Tensor.zeros(...) -> Tensor` / `Tensor.ones(...)` / `Tensor.randn(...)`

形状をvariadic（`Tensor.zeros(3, 4)`）またはArray
（`Tensor.zeros([3, 4])`）で受け取ります。dtypeは文字列タグを
**第一引数**に置くJulia流です。dtypeは`"f32"`のみです（float64は
GPUバックエンドに高速パスがないため）：

```culebra
let a = Tensor.zeros(3, 4)           # F32 default
let a32 = Tensor.zeros("f32", 3, 4)  # 明示
let dims = [3, 4]
let b = Tensor.zeros(dims)  # 計算済み形状
let r = Tensor.randn(2, 3)  # 標準正規
```

#### `Tensor.from(arr: Array) -> Tensor`

ネストされたCulebra配列をTensorに変換します。1D（`[1.0, 2.0]`）
または2D（`[[1.0, 2.0], [3.0, 4.0]]`）を受け、F32で格納します:

```culebra
let v = Tensor.from([1.0, 2.0, 3.0, 4.0])      # [4]
let m = Tensor.from([[1.0, 2.0], [3.0, 4.0]])  # [2, 2]
```

#### `Tensor.concat(parts: Array, axis: Long = 0) -> Tensor`

Tensorを`axis`方向（既定は軸0＝行）に積み重ね、1つのTensorに
します。すべてのpartはdtype・rank、`axis`以外の次元が一致して
いる必要があります。結果の`axis`方向の長さは各partの合計です。
微分可能で、勾配は各partに対応する`axis`方向のwindowに切り分けて
戻されます。

```culebra
let a = Tensor.from([[1.0, 2.0], [3.0, 4.0]])  # [2, 2]
let b = Tensor.from([[5.0, 6.0]])              # [1, 2]
let c = Tensor.concat([a, b])                  # [3, 2]

let k1 = Tensor.randn(2, 4, 8)   # [B, T, D]
let k2 = Tensor.randn(2, 1, 8)   # 新しい1ポジション分
let kv = Tensor.concat([k1, k2], 1)  # [2, 5, 8] — KVキャッシュへの追記
```

#### `Tensor.where(cond: Tensor, a, b) -> Tensor`

要素ごとの選択で、3つのオペランド全てを（他のbinopと同じ規則で）
broadcastします: `cond != 0 ? a : b`。`a`/`b`はスカラーでもよく、
`cond`のdtypeに合わせてliftされます。masking（attention mask、
padding mask）の基礎部品です。微分可能で、`da = g*cond`、
`db = g*(1-cond)`です。`cond`自体には勾配が流れません
（numpy/PyTorch自身の`where()`と同じ規約）。

```culebra
let mask = Tensor.from([[1.0, 0.0, 1.0]])   # [1, 3]、行方向にbroadcast
let scores = Tensor.randn(4, 3)
let masked = Tensor.where(mask, scores, -1.0e9)  # padding maskのパターン
```

#### `Tensor.adam_step(p, m, v, g, lr, beta1, beta2, eps, step) -> Nil`

Adamの更新を1パラメータ分その場で行います: モーメント`m`と`v`が勾配`g`で進み、
続いて`p`がバイアス補正済みの比の分だけ動きます。4つは同じ形・同じdtypeで、
`p`・`m`・`v`は書き換えられるのでviewであってはならず、3つとも評価済みである
必要があります。`step`は1始まりで、バイアス補正の指数です。

式に開くと`m = m*beta1 + g*(1-beta1)`、`v = v*beta2 + g*g*(1-beta2)`、
`p -= m/(1-beta1^step) * lr / (sqrt(v/(1-beta2^step)) + eps)`となり、
1パラメータあたり15個前後の演算と、そのそれぞれがパラメータと同じ大きさの
バッファを確保します。融合したこの形なら4つを1回なめるだけで、CUDAでは
カーネル起動も1回です。

```culebra
# doctest: skip
for i in range(params.size()) {
  let p = params[i]
  Tensor.adam_step(p, moments[i], velocities[i], p.grad(),
                   lr: 3.0e-4, beta1: 0.9, beta2: 0.95, eps: 1.0e-8,
                   step: t)
}
```

#### `Tensor.index_add(indices: Tensor, values: Tensor, target_shape: Array) -> Tensor`

`.index_select()`の正確な双対です。`t.index_select(indices)`のような形の
`values`を、`target_shape`の新規ゼロバッファへscatter-addします。
同じインデックスが重複すれば累積され、embeddingテーブルの勾配はこれに
あたります。`values`について微分可能です（入ってきた勾配に対する
`.index_select(indices)`）。`indices`には勾配が流れません。

```culebra
let idx = Tensor.from([1.0, 1.0, 0.0])       # 行1が2回ヒット: 累積される
let values = Tensor.from([[10.0, 20.0], [30.0, 40.0], [1.0, 2.0]])
let grad = Tensor.index_add(idx, values, [4, 2])  # [[1,2],[40,60],[0,0],[0,0]]
```

#### `Tensor.scatter_to_axis(indices: Tensor, values: Tensor, size: Long) -> Tensor`

新規の末尾軸（長さ`size`）へのone-hot scatterです。`indices[...] == k`のとき
`out[..., k] = values[...]`、それ以外は0になります。`indices`/`values`は同じ形状
である必要があります。poolingレイヤー自身の手書きbackwardが`.fold()`と
組み合わせてpadded input勾配を再構築するネイティブプリミティブです。
`.max(axis)`/`.argmax(axis)`がwindowから1要素選ぶのに対し、これは
勾配を同じwindow形状へscatterして戻します。`values`について微分可能です。
各値はちょうど1つのスロットに入るので、勾配はそのスロットから取り出す
だけです。`indices`には勾配が付きません。

```culebra
let idx = Tensor.from([2.0, 0.0, 1.0])
let values = Tensor.from([5.0, 7.0, 9.0])
let out = Tensor.scatter_to_axis(idx, values, 4)
# [[0,0,5,0], [7,0,0,0], [0,9,0,0]]
```

#### `Tensor.from_csv(path: String) -> Tensor`

CSVファイルを直接contiguousなTensorに読み込みます。常に
**rank-2**を返し、単列CSVは`[N, 1]`（biasベクトル形式）になります。
nested Arrayを経由しないので、`Tensor.from(load_2d(path))`
パターンより3-5x速くなります（MNIST規模で実測）:

```culebra
# doctest: skip
let W1 = Tensor.from_csv("W1.csv")  # [30, 784]
let b1 = Tensor.from_csv("b1.csv")  # [30, 1]
let X = Tensor.from_csv("X.csv")    # [N, 784]
```

#### `Tensor.eval(t1, t2, ...) -> Nil`

可変長のTensorを受け、依存グラフをtopological順に評価します。
共有部分式は一度だけ計算されます。学習ループのmini-batch境界で
**必ず一度呼んでください**（呼ばないとグラフが累積してメモリが膨張します）。

```culebra
# doctest: skip
W2 -= d2.dot(a1.transpose()) * lr
b2 -= d2.sum(1).reshape([N_OUT, 1]) * lr
W1 -= d1.dot(xb.transpose()) * lr
b1 -= d1.sum(1).reshape([N_HID, 1]) * lr
Tensor.eval(W1, b1, W2, b2)  # 4 つを 1 パスで評価
```

### 活性化関数

Tensorのインスタンスメソッドです。ユーザのクラスが独自に`relu` /
`sigmoid` / `softmax`を定義していても（microgptの`Value.relu()`
など）、メソッド解決はクラスメソッドをビルトインより優先するため衝突
しません。

```culebra
# doctest: skip
let h = z.sigmoid()       # 1/(1+exp(-z)) elementwise
let r = x.relu()          # max(0, x)
let p = logits.softmax()  # 最終軸で online stable
let l = p.log()           # 自然対数、elementwise
let t = z.tanh()          # 双曲線正接
let s = z.sin()           # elementwise sin/cos
let c = z.cos()
let m = z.clamp(-1.0, 1.0)  # elementwise clip、[lo, hi]に収める
```

### Tensor のメソッド

形状・線形代数・reductionはメソッド構文：

| メソッド | 戻り値 | 説明 |
|---|---|---|
| `.shape() -> Array` | Array of Long | 形状をArrayで返す |
| `.dot(other: Tensor) -> Tensor` | lazy | 行列積。rank-1/2、またはbatched（rank>=3、先頭次元が完全一致） |
| `.linear_sigmoid(x, b) -> Tensor` | lazy | 融合`sigmoid(self @ x + b)` |
| `.pow(exp) -> Tensor` | lazy | elementwise冪、expはTensorまたはscalar |
| `.gt(other) / .lt(other) / .ge(other) / .le(other) / .eq(other) / .ne(other) -> Tensor` | lazy | elementwise比較、`1.0`/`0.0`のマスクを返す。otherはTensorまたはscalar |
| `.tanh() / .sin() / .cos() -> Tensor` | lazy | elementwiseな三角関数・双曲線正接 |
| `.clamp(lo, hi) -> Tensor` | lazy | `[lo, hi]`へのelementwise clip |
| `.rope(pos: Long, base) -> Tensor` | lazy | 回転位置埋め込み（half-split方式）、最後の軸に適用。selfは`[H, D]`または`[H, T, D]`、行rの位置は`pos + (r % T)` |
| `.causal_attention(k, v) -> Tensor` | lazy | 因果的なself-attention: `softmax(self·kᵀ / sqrt(D))·v`、行`t`は行`0..t`だけを見る。`self`・`k`・`v`は同じ形で`[H, T, D]`または`[T, D]`（下記参照） |
| `.layer_norm(gamma, beta) -> Tensor` | lazy | 最後の軸についてのlayer normalization: 行ごとに`(self - mean) / sqrt(var + 1e-5) · gamma + beta`。`gamma`・`beta`は`[D]`または`[1, D]`（下記参照） |
| `.transpose() -> Tensor` | view | 全軸逆順（rank-2で行列転置） |
| `.permute(axes: Array) -> Tensor` | view | 任意軸並べ替え。`axes[i]`が結果の軸`i`に対応する自分自身の軸を指定 |
| `.slice(start, end) -> Tensor` | view | 軸0を`[start, end)`で切り出し |
| `.narrow(params: Array) -> Tensor` | view | `[axis, start, end]`。`.slice()`を任意軸に一般化 |
| `.reshape(dims: Array) -> Tensor` | view / new buffer | 新形状。連続入力ならview、そうでなければ連続なコピー |
| `.unfold(params: Array) -> Tensor` | view | `[axis, win, step]`。`axis`沿いのスライディングウィンドウ、末尾に長さ`win`の軸を追加 |
| `.pad(params: Array) -> Tensor` | new buffer | `[axis, before, after]`。`axis`沿いにゼロパディング |
| `.fold(params: Array) -> Tensor` | new buffer | `[axis, orig_size, step]`。`.unfold()`の逆。重なる窓をscatter-addで`axis`へ戻す |
| `.sum() -> Float` | scalar | 全要素和（暗黙eval） |
| `.sum(axis: Long?, keepdims: Bool = false) -> Tensor` | lazy | 軸を1つ畳む。axisがnilなら軸指定なし＝スカラー形と同じ。`keepdims: true`なら畳んだ軸を長さ1で残すので、結果はそのまま入力にブロードキャストできる: `x - x.mean(1, keepdims: true)` |
| `.mean() / .mean(axis, keepdims:)` | Float / Tensor | 同様 |
| `.max() / .max(axis, keepdims:)` | Float / Tensor | 同様 |
| `.argmax(axis: Long, keepdims: Bool = false) -> Tensor` | lazy | 軸を畳んでインデックスをFloatで格納 |
| `.index_select(indices: Tensor) -> Tensor` | lazy | 軸0方向の行gather: `out[i] = self[indices[i]]`（embeddingテーブルのlookup） |
| `.softmax_cross_entropy(targets: Tensor) -> Tensor` | lazy | `[N, C]`のlogitsの行ごとにsoftmax + cross-entropyを融合。行あたり1つのloss（`[N]`） |
| `.to_array() -> Array` | eager | Culebra Arrayへ変換（暗黙eval） |
| `.item() -> Float` | eager | 唯一の要素をFloatとして取り出す。要素数が1でない（任意rank）場合は例外 |

`.item()`はスカラーの取り出し口で、`.to_array()`（形状を持つデータ用）と対をなします。
lossなど単一要素の結果をreshapeせず読むのに使います。`loss.item()`は
`to_float(loss.to_array()[0])`の置き換えです。

#### `.softmax_cross_entropy(targets: Tensor) -> Tensor`

クラス方向のsoftmaxと`targets`に対するcross-entropyを1つのopに融合したもの。
`self`は`[N, C]`のlogits、`targets`は行あたり1つのクラスid（`[N]`、
`.index_select()`のindicesと同じくFloat値。`[0, C)`の外のidは`.index_select()`の
範囲外indexと同じく`ValueError`）。
結果は行ごとのlossなので、どう畳むかは呼び手が決めます:

```culebra
# doctest: skip
let rows = logits.softmax_cross_entropy(targets)
let loss = rows.mean(0)                        # 素直なバッチ平均
let sft = (rows * mask).sum(0) * (1.0 / kept)  # 一部の行だけ採点する場合
```

自前で合成しても値は同じですが、道のりが長くなります。合成した場合、
forwardは`[N, C]`のsoftmaxとone-hotとclampしたlogを作ってから行ごとの
lossに畳み、`.backward()`はその全部を遡ります。融合すると、forwardは
各行を`logsumexp(self) - self[target]`に畳むだけで`[N, C]`のものを
何も作らず、VJPは閉形`softmax(self) - onehot`の1パスになります。
RTX 3090の`[512, 1000]`で、forwardが91 µsに対し47 µs、backwardが
203 µsに対し59 µsです。

合成版に必要なclampはop内部にあります。確率が0にアンダーフローした
クラスは、無限大のlossではなく`-log(1e-15)`を寄与します。dezero自身の
融合`SoftmaxCrossEntropy`と同じく、backwardは閉形を取り、このclampは
微分しません。

#### `.causal_attention(k, v) -> Tensor`

因果的なself-attentionを1つのopで計算します。各headの各行`t`について
`softmax(self[t]·k[0..t]ᵀ / sqrt(D))·v[0..t]`を求めます。行は自分と自分より前の
行だけを見て、後ろの行は見ません。`self`・`k`・`v`は同じ形で、
`[H, T, D]`（head数、行数、headの幅）か、1 headなら`[T, D]`です。係数は
`1/sqrt(D)`に固定です。別の係数にしたいときは`self`を先にスケールして
ください。積は双線形なので、それで同じopになります。

```culebra
# doctest: skip
let q = x.dot(Wq).reshape([T, H, D]).permute([1, 0, 2])  # [H, T, D]
let k = x.dot(Wk).reshape([T, H, D]).permute([1, 0, 2])
let v = x.dot(Wv).reshape([T, H, D]).permute([1, 0, 2])
let ctx = q.causal_attention(k, v)                        # [H, T, D]
```

同じ積を手で書くと、`.dot()`、`[T, T]`のスコアへのマスクの加算、
`.softmax()`、もう1つの`.dot()`になります。融合版は、CUDAで`D`が64か
128のときforwardが1つのカーネルになり、query行のブロックごとに`k`と
`v`を流し込んで`[T, T]`のスコアを一度も書き出しません。それ以外では
同じ結果を返す参照ループです。backwardは融合前のopで確率を作り直して
attentionの標準的なpullbackを当てるので、融合したforwardも合成版と
同じように学習できます。

#### `.layer_norm(gamma, beta) -> Tensor`

最後の軸についてのlayer normalizationを1つのopで計算します。行ごとに
平均`mean`と分散`var`（`D`で割ったもの）を求め、
`(x - mean) / sqrt(var + 1e-5) · gamma + beta`を返します。`gamma`と
`beta`は最後の軸の要素1つにつき重みを1つ持ち、形は`[D]`か`[1, D]`です。
`self`のrankは1以上なら何でも構いません。epsilonは`1e-5`に固定です。

```culebra
# doctest: skip
let gamma = Tensor.ones(1, D)
let beta = Tensor.zeros(1, D)
let h = x.layer_norm(gamma, beta)  # x: [T, D] または [B, T, D]
```

同じ結果を手で書くと、`.mean(last, keepdims: true)`、引き算、2乗、
もう1回の平均、`+ 1e-5`、`.pow(-0.5)`、2つの積と足し算の9個のopになり、
そのどれもが`self`と同じ大きさのバッファを新しく書きます。融合版は
CPUでは行ごとに1回なめるだけ、GPUでは1つのカーネルで済み、書き出すのは
結果だけです。backwardは閉形の式で勾配を求めます。CUDAでは3つのカーネルが
行ごとの統計量を計算し直して3つの勾配を直接書き、それ以外では融合前のopで
正規化した行を作り直します。どちらでも合成版と同じ勾配になります。

### 自動微分（reverse-mode）

Tensorプリミティブはネイティブなreverse-mode自動微分エンジンを
持ちます。forwardグラフがそのままtapeを兼ね、`.backward()`が
C++側でそれを辿ります。スクリプト側のラッパは不要です。値を計算する
op自身がvector-Jacobian productを知っています。tapeが記録される
のは`requires_grad`な葉に繋がるopだけです。forward-onlyな処理
（推論、あるいはbackwardを自前で書く学習ループ）はtapeを一切
記録しないので、下層のテンソルライブラリと同等のコストで済みます。

| メソッド | 戻り値 | 説明 |
|---|---|---|
| `.requires_grad() -> Tensor` | self | 葉に勾配累積を要求。チェーン可 |
| `.backward() -> Tensor` | self | `dL/dself = 1`を起点に全葉へ伝播 |
| `.grad() -> Tensor` | Tensor | 累積勾配（`backward`前はzeros） |
| `.zero_grad() -> Tensor` | self | 次ステップ前に勾配をクリア |
| `.detach() -> Tensor` | Tensor | グラフも勾配も持たないmaterializedコピー |
| `.clone() -> Tensor` | Tensor | ディープコピー。materialized、グラフも勾配追跡も持たない |
| `Tensor.no_grad(fn) -> Any` | Any | 勾配追跡を抑制して`fn`を実行し、`fn`の戻り値を返す（下記） |

`requires_grad`はforwardに伝播します。勾配追跡する入力を持つop
の出力も勾配を追跡します。微分可能なopは`+ - * /`、`.pow()`（底に
ついて）、`.dot()`、軸`.sum()` / `.mean()`、`.relu()`、`.sigmoid()`、
`.softmax()`、`.log()`、`.tanh()`、`.sin()`、`.cos()`、`.clamp()`、
`.transpose()`、`.permute()`、`.reshape()`、`.slice()`、`.narrow()`、
`.pad()`、`.unfold()`、`.fold()`、
`.rope()`、`.causal_attention()`、`.layer_norm()`、`.softmax_cross_entropy()`、
`Tensor.concat()`、`Tensor.where()`、`Tensor.scatter_to_axis()`、
`.index_select()` /
`Tensor.index_add()`（互いが相手のVJP）。勾配は自動でun-broadcastされる
ので、バッチ越しに加えたbiasは元の形状に和を取って戻ります。
`.permute()`のVJPは逆置換です。これによりattentionのhead分割
（`[B, C, H, D]`から`[B, H, C, D]`）が学習できます。`.transpose()`は
*全*軸を反転するので、rank 3以上では別の操作であって、これの短縮形では
ありません。置換はノード自身のスカラースロットに1軸4ビットで収めるため、
rank 16以上の`.permute()`を通した`.backward()`は、切り詰めた置換を
保存するのではなく例外を投げます。`.rope()`も何も保存しません。
回転行列の逆は自身の転置であり、head次元の後ろ半分の符号を反転して
から回して戻せばその転置になるので、backwardは順方向をもう一度
走らせるだけで済みます。使ったcos/sinの表を持ち回る必要がありません。
im2colの3つは2組の双対として微分されます: `.pad()`のVJPは`.narrow()`が
行うcropで、`.narrow()`のVJPがそのpadです。`.unfold()`のVJPは`.fold()`で、
`.fold()`のVJPは`.unfold()`です。各ノードが持つのは軸とstepだけで、
windowサイズと復元する長さは前後の形状から取れます。つまりpad -> unfold
-> reshape -> `.dot()`と書いた畳み込みは、backwardを一行も書かずに
`.backward()`で学習できます。`examples/tensor/mnist_conv.cul`を参照してください。
windowが重なる位置では`.fold()`がコピーを足し合わせるので、これは逆関数
ではなく転置です。
`.gt()` / `.lt()` / `.ge()` / `.le()` / `.eq()` / `.ne()`（および`.max()` /
`.argmax()`）は恒久的に微分不可能です。比較を通した`.backward()`は常に
例外を投げます（PyTorch/numpyと同じ）。0/1マスクは`*`で合成してください
（ReLU系のbackward gateが具体例）。Tanh/Sin/Cos/Clipのbackwardを
これらのopから自前で組み立てるやり方も、ネイティブVJPと共存する
選択の一つとして今も有効です。どちらの経路でも動きます。

```culebra
let w = Tensor.from([[2.0, 0.0], [0.0, 3.0]]).requires_grad()
let x = Tensor.from([[1.0], [1.0]]).requires_grad()
let y = w.dot(x)  # [2, 1]
let loss = (y * y).sum(0).sum(0)
loss.backward()
Tensor.eval(w.grad(), x.grad())
let gw = w.grad().to_array()  # dL/dw
```

典型的な学習ステップは、勾配をゼロ化 → forward → `.backward()` →
optimizer更新のため`.grad()`を読む → 新しい重みを`.detach()`して
次ステップをクリーンな葉から始める、という流れです。
`benchmarks/microgpt/microgpt_tensor.cul`のtransformerが完全な実例
（embedding、KVキャッシュ付きattention、RMSNorm、MLP、交差エントロピー、
Adam）で、すべてこれらのメソッドだけで構築されています。

`.backward()`はforwardバッファから勾配を読むためlossの
`Tensor.eval`を伴います。`.grad()`は他と同じTensorを返すので、
`.to_array()`の前に`Tensor.eval`でmaterializeしてください。

勾配を保持するのは葉だけです。中間ノードの勾配は、そのノードの入力へ
渡した時点で解放されるので、`.backward()`後のそのノードの`.grad()`はzerosを返します。
同じグラフに2回目の`.backward()`を通すと、葉にはその回の寄与だけが
加算されます。

`Tensor.no_grad(fn) -> Any`は勾配追跡を抑制して`fn`を実行します。
内部の演算はautogradグラフを作らず（テープも`requires_grad`伝播も
発生しない）、`fn`の戻り値をそのまま返します。推論など、逆伝播しない
forwardに使います。

```culebra
# doctest: skip
let logits = Tensor.no_grad(fn () {
  model_forward(x)
})
```

### 演算子オーバーロード

`+ - * /`はブロードキャストelementwise（numpy / silarray規則）で、
スカラーとの混在も自動です:

```culebra
let M = Tensor.ones(3, 4)
let v = Tensor.ones(4)     # → [3, 4] にブロードキャスト
let r = Tensor.ones(3, 1)  # → [3, 4] にブロードキャスト
Tensor.eval(M + v, M + r, M + 1.0, M * 2.0)
```

`@`演算子は未実装です（`.dot()`を使ってください）。

### 複合代入 (`+=` `-=` `*=` `/=` `**=`) と in-place 書き込み

複合代入は左辺のTensorバッファに直接書き戻します（新規Tensorを
確保しない）。条件は「LHSが自前バッファを所有していて、形が右辺の
broadcast結果と一致する」ことで、view・未評価グラフノード・形状不一致
の場合は通常経路（新規Tensor）に自動でフォールバックします。

```culebra
# doctest: skip
mut W = Tensor.randn('f32', 1024, 256)
let alias = W
W -= grad * lr      # W のバッファを直接書き換え
Tensor.eval(alias)  # alias の to_array() でも更新後の値が見える
```

SGD形式の重み更新で`W = W - grad * lr`と書くと毎ステップWサイズ
分の確保が起きます。`-=`ならその確保が消えるので、巨大重みでループが
回るほど差が広がります（実測で5000ステップ・1024×256 f32のloopで
plain `=` 5.5s → `-=` 3.6s）。

サポートするopは`+= -= *= /= **=`です（`%=`と`@=`は対象外です。`%`は
Tensorで意味づけしておらず、`@`は出力形状が変わるためin-place不可です）。

### dtype / 形状の制約

- dtypeはF32のみ（float64はGPUバックエンドに高速パスがない。
  `.item()` / `.to_array()`などスカラー出口は`Float`を返す）
- `.dot()`はbatched matmul対応（rank 3以上）。両オペランドの先頭
  次元が一致していれば、それぞれの末尾2軸同士でmatmulが走る
  （GPU上でもbatchのsliceごとにdispatchされる）
- `.reshape()`・`.softmax()`とも非連続入力（`.transpose()`や
  `.permute()`の結果など）をそのまま受け付ける。明示的な
  materialize手順は不要。`.reshape()`は元が非連続なら内部で
  連続バッファへclone、`.softmax()`はstrided入力を直接読む

### バックエンドとデバイス選択

評価はvendoredな`cpp-tensorlib`エンジンに委譲されます。lazy graph・カーネル融合・デバイスバックエンドはすべて
そちら側の責務です:

- **CPU** — ベクトル化カーネル（AVX2 / NEON）。macOSではBLAS形状の
  カーネルにAccelerateを使用
- **GPU** — macOSはMetal、Linux / WindowsはCUDA

デバイスはプロセスグローバル（VM / JIT / AOTで共有）で、実行時に
切り替えられます:

| 関数 | 効果 |
| --- | --- |
| `Tensor.use_cpu() -> Nil` | すべての演算をCPUで評価 |
| `Tensor.use_gpu() -> Nil` | GPUバックエンドで評価 |
| `Tensor.use_auto() -> Nil` | 演算ごとに問題サイズで選択（デフォルト） |
| `Tensor.gpu_available() -> Bool` | GPUバックエンドがビルドに含まれ到達可能か |
| `Tensor.device() -> String` | 現在の選択: `'cpu'` / `'gpu'` / `'auto'` |

```culebra
inspect(type_of(Tensor.gpu_available()))  # => 'Bool'
inspect(Tensor.device())                  # => 'auto'
```

`device()`が返すのは選択であって、個々の演算がどこで走ったかではありま
せん。`'auto'`では演算ごとに決まりますし、GPUに送った演算も到達できな
ければCPUで実行されます。

`use_auto`がデフォルトなのは、小さいテンソルがカーネル起動コストに
負けるからです。小さい演算はCPUに留め、移送コストに見合う大きさの
演算だけをGPUに送ります。行列積をどの大きさからGPUに送るかは、
`auto`での最初の評価のときにそのマシン上で測って決めます（正方行列の
積を数個、両デバイスで計時します。一度きりで数ミリ秒）。別のマシンで
測った表ではなく、実際に載っているCPUとGPUの力関係で分かれます。
`use_cpu()` / `use_gpu()`を呼べば、最初のテンソルを作る前でも
以降の演算はそのデバイスに固定されます。

GPUが無いビルドで`use_gpu()`を呼んでもthrowせずCPU経路に
フォールバックするので、プログラムは可搬なままです。選択が結果を
左右する場合は`gpu_available()`を確認してください。格納はどのデバイス
でもF32のまま（上のdtype制約参照）。

Metalはビルド時に何も要りません。CUDAは`nvcc`が見つかったときに
組み込まれます（`CULEBRA_TENSOR_CUDA=AUTO`がデフォルト。`ON`は`nvcc`
が無ければconfigureエラー、`OFF`はバックエンドを外す）。CUDAドライバ
自体は実行時にロードされるので、CUDAを有効にしたバイナリはGPUの無い
マシンでもそのまま動き、`gpu_available()`が`false`を返すだけです。

### プロファイル

| 関数 | 効果 |
| --- | --- |
| `Tensor.profile(fn) -> Array` | エンジンのプロファイラを有効にして`fn`を実行し、記録した行を返す |
| `Tensor.profile_scope(label, fn) -> Any` | `label`という名前のスコープの下で`fn`を実行し、`fn`の戻り値を返す |

`Tensor.profile`が返すのは`fn`の実行中にプロファイラが記録した行で、
`fn`自身の戻り値は捨てられます。セッション中、エンジンは実行する演算ごとに
その名前のスコープ（`dot`・`sum_to`・`layer_norm`・`adam_step`など）を開き、
`.backward()`は`backward`と、VJPごとにCulebra側の演算名（`Dot`・`LayerNorm`）
のスコープを開きます。入れ子のスコープは`/`でつないだパスになります。
バックエンドが行うカーネル起動・ホストとデバイス間のコピー・ブロックする
待ちは、そのとき一番内側で開いているスコープに帰属します。

`Tensor.profile_scope`は自分で名付けたスコープ（学習のフェーズ、層など）を
`fn`の周りに足し、`fn`の戻り値をそのまま返します。セッションの外では単に
`fn`を呼ぶだけです。

各行はObjectです:

| フィールド | 意味 |
| --- | --- |
| `kind` | スコープ自身の行は`'scope'`。その下の仕事は`'launch'`・`'transfer'`・`'wait'` |
| `path` | スコープのパス（`'step/backward/Dot/dot'`） |
| `kernel` | 起動はカーネル名。転送は`'h2d'` / `'d2h'`。それ以外は`''` |
| `count` | スコープに入った回数、または起動 / 転送 / 待ちの回数 |
| `host_ms` | スコープ: 中身を含む経過時間。転送と待ち: ホストがブロックされた時間 |
| `device_ms` | 起動: デバイス上のカーネル時間の合計（バックエンドが計れる場合） |
| `device_timed` | その行の起動のうち`device_ms`に含まれる数 |
| `bytes` | 転送: 転送したバイト数 |

行はパスごとにまとまり、パスはスコープの経過時間の降順、各パスの中は
スコープ自身の行が先で、起動はデバイス時間の降順です。`device_ms`は
CUDAでは起動ごとに計ります。Metalは起動ではなくコマンドバッファ単位でしか
計れないので、起動の行は`device_timed`が0で、バッチの時間は行に含まれ
ません。WebGPUは起動回数だけを数えます。`device_timed`が`count`より小さい
行は計れなかったのであって、速いのではありません。

```culebra
let w = Tensor.from([[1.0, 2.0], [3.0, 4.0]]).requires_grad()
let rows = Tensor.profile(fn () {
  Tensor.profile_scope('step', fn () {
    w.dot(w).sum(0).sum(0).backward()
  })
})
let paths = rows.map(|r| r.path)
inspect(paths.filter(|p| p.starts_with('step/backward/Dot')).size() > 0)  # => true
```

環境変数`TL_PROFILE=1`を付けると、プログラム全体を最初の評価から
プロファイルし、終了時に同じ行を表としてstderrに出します。コードの
変更は要りません。

---

## 9. `JSON`

Culebraの値とJSONテキストの相互変換。両バックエンドで同じAPI
を提供します。

### `JSON.stringify(v, indent=0, sort_keys=false, lines=false) -> String`

`v`をJSON文字列にシリアライズします。

* `indent > 0`でそのスペース数でインデントしpretty-printします
  （カンマの後に改行、`":"`の代わりに`": "`）。`indent <= 0`は
  コンパクト出力。結果が確保できないほど大きくなる`indent`は
  `ValueError`（`JSON.stringify() result is too large`）。
* `sort_keys=true`で`Object`のキーを挿入順ではなく辞書順で
  出力します。diff / ハッシュ向けの決定論的出力に役立ちます。
* `lines=true`で**JSON Lines**を出力します。`Array` / `Tuple` /
  `Set`の各要素をそれぞれ独立した行としてcompact形式で出力し、
  末尾に`\n`が付きます。空コレクションは空文字列を返します。`indent > 0`
  との併用や、Array/Tuple/Set以外への指定はどちらも`TypeError`です。

旧APIとの互換のため、位置引数の2番目を`indent`として受けます。
`JSON.stringify(v, 2)`は`JSON.stringify(v, indent: 2)`と等価です。

サポート対象:

| Culebra            | JSON                              |
|--------------------|-----------------------------------|
| `Nil`              | `null`                            |
| `Bool`             | `true` / `false`                  |
| `Long`, `Float`    | 数値（非有限Floatは`ValueError`を投げる） |
| `String`           | クォート文字列、`\n`/`\t`/`\r`/`\"`/`\\`/`\u00xx`エスケープ |
| `Array`            | JSON配列                          |
| `Tuple`            | JSON配列（`Array`と同じ形）         |
| `Set`              | JSON配列、メンバーは挿入順            |
| `Object`（Stringキーのみ）| JSONオブジェクト、キーは挿入順       |

`Function`, `Tensor`、および非Stringキーを持つObjectは
シリアライズ不可で`TypeError`を投げます。

### `JSON.parse(s, lines=false, number_mode='auto', jsonc=false) -> Any`

JSON文字列をCulebraの値に変換します。

* `number_mode='auto'`（既定）: 小数点や指数を含まない数値は`Long`、
  それ以外は`Float`。`Long`に収まらない整数も`Float`として読みます（JSONは
  数の大きさを制限しません）。`Float`の範囲を超えれば`ValueError`です
  （JSONには読み込む先の無限大がない）。範囲より小さければIEEE 754の
  とおり非正規化数か`0.0`に丸めます。
* `number_mode='float'`: すべての数値を`Float`にします。生産者側が
  数値型を統一している場合に、round-trip安全性を高められます。
* `lines=true`: 入力を`\n`で分割し、空でない各行を独立したJSON
  値として解析、`Array`を返します。
* `jsonc=true`: **JSONC**として解析します。`//`行コメント・`/* */`
  ブロックコメント・オブジェクト/配列の末尾カンマを許容するため、
  既存の設定ファイル（`tsconfig.json`、VSCodeの`settings.json`等）を
  事前に除去せず読めます。既定は厳格なJSONで、コメントや末尾カンマは
  `ValueError`で拒否します。

オブジェクト内で同じキーが2回現れたときは、最初のキーの位置のまま最後の
値が残ります。

不正な入力には`ValueError`が投げられ、構造化Errorの
`e.line` / `e.col`（共に1-based、エラー位置の文字）にJSON内部の
位置が乗ります:

```culebra
let r = try {
  JSON.parse('{"a": ,}')
  nil
} catch e {
  e
}
inspect(r.message)           # => 'JSON.parse: expected value'
inspect("{r.line}:{r.col}")  # => '1:7'
```

`\uXXXX`エスケープはUTF-8に復号されます。BMP外の文字はJSONの規定どおり
UTF-16のサロゲートペアで書かれ、2つで1文字に合成されます。片方だけでは
どの文字も指さないので`ValueError`です。`stringify`は制御バイトを`\u00xx`で
出すので、自身の出力は常に読み戻せます。

```culebra
# Goのencoding/jsonは`<`・`>`・`&`をこの形でエスケープするため、Go製
# サービスの応答にはこれが含まれる。
inspect(JSON.parse('"\u003cb\u003e"'))        # => '<b>'
inspect(JSON.parse('"\uD83D\uDE00"'))         # => '😀'
```

ネストの深さには上限があります。コンテナのネストが1000段を超えると、Cスタックを
使い果たす代わりに`ValueError`（`nesting too deep (limit 1000)`）を投げます。
`stringify`も走査する値の木に同じ上限を適用します。

例:

```culebra
let v = {name: 'alice', age: 30, tags: ['admin', 'staff']}
# 既定はコンパクト。`sort_keys` はキーを辞書順に並べる。
inspect(JSON.stringify(v))                   # => '{"name":"alice","age":30,"tags":["admin","staff"]}'
inspect(JSON.stringify(v, sort_keys: true))  # => '{"age":30,"name":"alice","tags":["admin","staff"]}'
let back = JSON.parse(JSON.stringify(v))
inspect(back.name)  # => 'alice'
let arr = JSON.parse("1\n2\n3\n", lines: true)
inspect(arr)  # => [1, 2, 3]
let cfg = JSON.parse(
  '{
  // コメントと末尾カンマを許容
  "port": 8080,
}',
  jsonc: true,
)
inspect(cfg.port)  # => 8080
```

`indent`は整形出力、`lines`はJSON Linesを出します。どちらも複数行に
なります:

```culebra
let v = {name: 'alice', age: 30, tags: ['admin', 'staff']}
inspect(JSON.stringify(v, indent: 2))
inspect(JSON.stringify([1, 2, 3], lines: true))
# => |
# '{
#   "name": "alice",
#   "age": 30,
#   "tags": [
#     "admin",
#     "staff"
#   ]
# }'
# '1
# 2
# 3
# '
```

JITメモ: ビルトインの`JSON.{stringify, parse}`は他の名前空間
メソッドと同じ正準呼び出しリゾルバを経由するため、すべての呼び出し
形がVMと同一に振る舞います。具体的には、位置引数の束縛
（`JSON.stringify(v, 2)`は`indent`、`JSON.parse(s, true)`は
`lines`）、キーワード引数、リテラル`**{...}`と動的`**variable`
splatの両方です。第一級の値として使った場合も束縛は同じです
（`let f = JSON.stringify; f(v, indent: 2)`）。

---

## 10. `Args`

宣言的なCLI引数パーサ。specはculebra `Object`でpositional / option /
subcommandを列挙し、`Args.parse`はparse結果を`Object`で返します。
`--help`が指定されるとhelpをstdoutに出して`Sys.exit(0)`し、パースエラー時は
stderrにerrorを表示して`Sys.exit(2)`します。プログラムで制御したい場合は
`Args.try_parse`を使います。`ArgParseError`が発生し、`--help`では
`{kind: "ArgParseHelp", help}`がthrowされます。

### `Args.parse(argv: Array<String>, spec: Object) -> Object`

`argv`（通常`Sys.argv`）を`spec`に従ってparseします。`--help` / `-h`でhelp
をstdoutに出力して`Sys.exit(0)`し、パースエラーではstderrに出力して`Sys.exit(2)`します。
`subcommands`を持つspecに引数が1つも無いときは、subcommandを並べたhelpを
stderrに出力して`Sys.exit(2)`します。

### `Args.try_parse(argv, spec) -> Object`

同じエンジンですが、exitせず例外をthrowします。テストや独自UXの構築に使います。

### `Args.help(spec: Object) -> String`

parse / exitせずにhelp文字列だけを取得します。別のメッセージに埋め込みたい
時などに使います。

### Spec 形式

各引数は次のフィールドを持つ`Object`:

| field | 型 | デフォルト | 意味 |
|---|---|---|---|
| `name` | `String` | (必須) | parse結果のkey |
| `type` | `String` | `"String"` | `"String"` / `"Long"` / `"Float"` / `"Bool"` |
| `short` | `String` | (なし) | 短縮形 (`"v"` → `-v`)。指定するとoption扱い。 |
| `default` | `Any` | (なし) | 省略時の値。指定するとoptional。 |
| `doc` | `String` | `""` | help用説明文 |
| `repeated` | `Bool` | `false` | 複数指定可、`Array`で集約 |
| `positional` | `Bool` | (推論) | `true`でpositional、`false`でoptionに固定 |

`type: "Bool"`の場合は値を取らない**flag**（`--verbose` / `-v`）です。それ以外
の型は次のトークンを値として消費します（`--count 5` / `--count=5`）。

`short`も`default`も無い引数は**positional**扱いです。また`default`を持つか
`repeated`か`Bool` flagのいずれかであれば**省略可能**、そうでなければ必須です。
`positional`はこの2つの規則が食い違う場合にどちらかを明示します。省略可能な
positionalは「省略時の値」を言うために`default`が要りますが、それだけだと
optionと見なされてしまうためです。

```culebra
{name: "file", positional: true, default: "-"}   # cat [<file>]
{name: "file", positional: true, default: nil}   # 同じ。省略時はnil
{name: "out", positional: false}                 # 必須の--out
```

positionalはspec順にマッチしますが、省略可能なものは「後続の必須positionalが
必要とする数」より多くトークンが残っている時だけ受け取ります。つまり
`[{name: "files", repeated: true}, {name: "dest"}]`は`a b d`を
`files == ["a", "b"]` / `dest == "d"`とparseします。

### 例

```culebra
# doctest: skip
let spec = {
  name: "wc-lite",
  doc: "count lines and words",
  args: [
    {name: "input", type: "String", doc: "input file"},
    {
      name: "lines",
      short: "l",
      type: "Bool",
      default: false,
      doc: "count lines",
    },
    {
      name: "words",
      short: "w",
      type: "Bool",
      default: false,
      doc: "count words",
    },
    {name: "encoding", type: "String", default: "utf-8"},
  ],
}

let args = Args.parse(Sys.argv, spec)
inspect(args.input)
if args.lines {
  inspect("lines: ...")
}
if args.words {
  inspect("words: ...")
}
inspect("encoding: {args.encoding}")
```

```
$ ./wc-lite -l file.txt
lines: ...
encoding: utf-8

$ ./wc-lite --help
wc-lite - count lines and words

Usage: wc-lite [options] <input>

Arguments:
  input  input file

Options:
  -l, --lines     count lines
  -w, --words     count words
      --encoding
  -h, --help      show this help and exit
```

### サブコマンド

`spec.subcommands`は`Array<Object>`で各要素がsub-spec (top-levelと
同形）です。指定すると最初のpositionalトークンがsubcommand名として扱われます。
それより前のoptionはspec自身の`args`として（gitが`git --no-pager log`を
受け取るように）、後ろのトークンはselected subcommandのspecに従ってparse
されます。parse結果には両方の値（指定が無いものは既定値）と、名前の入った
`subcommand`フィールドが入ります。両方が同じ名前を宣言しているとき、
`subcommand`という名前の引数があるとき、spec自身がpositionalを持つとき
（最初のpositionalトークンはsubcommand名なので）は`ArgParseError`です:

```culebra
# doctest: skip
let spec = {
  name: "git-lite",
  subcommands: [
    {name: "add", doc: "stage files", args: [{name: "files", type: "String", repeated: true, doc: "the files to stage"}]},
    {name: "commit", doc: "record the staged files", args: [{name: "message", short: "m", type: "String"}]},
  ],
}

let args = Args.parse(Sys.argv, spec)
match args.subcommand {
  "add" => stage_files(args.files),
  "commit" => commit_with_message(args.message),
}
```

ヘルプはsubcommandをそれぞれの`doc`とともに並べ、subcommandのヘルプ
（`git-lite add --help`）は実行するときの名前で表示されます:

```
$ ./git-lite --help
Usage: git-lite <command>

Commands:
  add     stage files
  commit  record the staged files

Options:
  -h, --help  show this help and exit

$ ./git-lite add --help
git-lite add - stage files

Usage: git-lite add [<files>...]

Arguments:
  files  the files to stage

Options:
  -h, --help  show this help and exit
```

### エラーハンドリング

`Args.parse`はエラー時にexitします。`Args.try_parse`はthrowします:

```culebra
let r = try {
  Args.try_parse(["--bogus"], spec)
} catch e {
  e
}
# r.kind == "ArgParseError", r.message == "unknown option '--bogus'"
```

発生しうる`kind`は次のとおりです:

| `kind` | 意味 | 付随フィールド |
|---|---|---|
| `ArgParseError` | parse失敗（不明オプション、型不一致、必須欠落、etc.）。実行時エラー | `message`、`line`、`col` |
| `ArgParseHelp` | `--help` / `-h`指定。throwされたObjectで、エラーではない | `help`（help文字列） |

---

## 11. `Proc`

外部コマンドを同期（blocking）実行し、その出力を取得します。コマンドは
`Array<String>`で、`cmd[0]`が実行ファイル（PATH解決）、残りが引数です。
シェルを介さないのでクォートやインジェクションの心配がありません
（`["git", "commit", "-m", msg]`は`msg`をそのまま渡します）。

`Proc`が起動するコマンドはそれぞれ自分専用のプロセスグループ（POSIX）／
ジョブオブジェクト（Windows）を持つので、この名前空間が行うkillは全て
（`timeout:`、`Proc.all`の`fail_fast:`、`Proc.race`の敗者、`h.kill()`、
未`wait()`の`Proc.spawn`ハンドルへのGCの`SIGKILL`）、直接の子だけでなく
そのプロセスが生んだツリー全体に届きます。自分自身のグループ／ジョブを
新たに作る子孫（デーモン化するサーバなど）はそこから抜けるので、別の
手段で届かせる必要があります。

### `Proc.run(cmd: Array<String>, cwd=nil, env=nil, input="", check=false, timeout=0, share=nil, inherit_env=true, stdin="pipe", stdout="pipe", stderr="pipe") -> Object`

`cmd`を完了まで実行し、結果Objectを返します:

| フィールド | 型 | 意味 |
|---|---|---|
| `code` | `Long` | 正常終了時の終了コード。シグナル死した場合は`-1` |
| `stdout` | `String` | コマンドがstdoutに書いた全内容（一括取得）。`stdout`が`"pipe"`でなければ`""` |
| `stderr` | `String` | stderrに書いた全内容。`stderr`が`"pipe"`でなければ`""` |
| `ok` | `Bool` | `code == 0`かつ`signal == nil`のとき`true` |
| `signal` | `String?` | シグナル死した場合のシグナル名（`"SIGTERM"`等）、それ以外は`nil` |
| `error` | `String?` | 起動失敗時のメッセージ。コマンドが実際に走った場合は常に`nil`。これを設定するのは`Proc.all`（allSettledのエラー表現）のみで、`Proc.run`では起動失敗はthrowされるため常に`nil`。 |
| `timed_out` | `Bool` | `timeout`超過でkillされた場合`true`、それ以外`false`。 |

キーワード引数:

- `cwd: String`: 子プロセスの作業ディレクトリ（既定: 親を継承）。
- `env: Object`: 子プロセスに設定する環境変数（既定: 継承する分以外は無し）。
  値は`String`であること。
- `inherit_env: Bool`: `env`が乗る土台が親自身の環境かどうか（既定: `true`
  なので`PATH`等は維持されます）。`false`にすると子は何も無い状態から始まり、
  `env`が与えたものだけを持ちます。親の環境にある秘密を、それを読む理由の無い
  子プロセスから遠ざける手段です:

  ```culebra
  # doctest: skip
  Proc.run(cmd, inherit_env: false,
           env: {PATH: Sys.env("PATH"), HOME: "/tmp"})
  ```

  2つは独立しています。`env`だけなら追加、`inherit_env: false`だけなら空、
  両方でちょうど1つの環境を組み立てます。`share`で渡したバッファはそれ自身が
  環境変数として運ばれるので、どちらの場合も子に届きます。
- `input: String`: 子プロセスの標準入力に書き込むバイト列。書き込み後にクローズ
  されます（既定: 空）。
- `stdin`、`stdout`、`stderr: String`: 子プロセスの標準入出力それぞれの行き先
  （既定: 3つとも`"pipe"`）。
  - `"pipe"`: このプログラムとのパイプ。stdinには`input`を渡し、stdoutと
    stderrに書かれたものは結果に取っておきます。
  - `"inherit"`: このプログラム自身のもの。子は同じ端末から読み、同じ端末へ
    実行中に書きます。このプログラムが先に書いたものとの順番も保たれます。
    結果の`stdout`や`stderr`は`""`になり、`check: true`のエラーにも
    stderrの内容は載りません。
  - `"null"`: どこにもつながりません。子のstdinは空で、書いたものは捨てられます。

  ほかの語は`ValueError`をthrowします。`stdin`が`"pipe"`でないのに`input`を
  渡した場合も同じです。3つのどれかを引き継ぐ子は、このプログラムのプロセス
  グループに入ります。自分専用のグループにいる子は、端末を読んだり端末の設定を
  変えたりすると止められるためです（ページャやパスワードの入力など）。そのため
  Ctrl+Cは子にも直接届き、`timeout`で止まるのは子だけで、子が起動したプロセスは
  止まりません。そのプロセスが子のパイプを握っている間は、呼び出しも待ち続けます。
- `check: Bool`: `true`のとき、非0終了・シグナル死・timeoutで`{ok: false}`を
  返す代わりに`ProcessError`をthrowします（既定: `false`）。
- `timeout: Long`: ミリ秒。これを超えて走るとコマンドはkillされ（`SIGTERM` →
  短い猶予の後`SIGKILL`）、結果は`ok: false` / `timed_out: true`になります
  （既定: `0` = 無制限）。**プロセスツリー全体**がkillされます。コマンドは
  自分専用のプロセスグループ（POSIX）／ジョブオブジェクト（Windows）の中で
  走るので、そこから抜けていない子孫も道連れになります。

**非0終了**や**シグナル死**はエラーではなく通常の結果です。`ok` / `code` /
`signal`で分岐してください。**起動失敗**（実行ファイルが存在しない等）や
`check: true`での失敗のみが`ProcessError`をthrowします。非Array・非String
要素・空コマンドは`TypeError` / `ValueError`をthrowします。

```culebra
# doctest: skip
let r = Proc.run(["git", "rev-parse", "--abbrev-ref", "HEAD"])
if r.ok {
  IO.inspect("on branch " + r.stdout.trim())
} else {
  IO.print(r.stderr)
}

# 標準入力を渡して変換結果を読む。
let up = Proc.run(["tr", "a-z", "A-Z"], input: "hello\n")
assert_eq(up.stdout, "HELLO\n")

# 長いビルドの進み具合をその場で見せ、通ったかどうかだけを取っておく。
let build = Proc.run(["make", "-j8"], stdout: "inherit", stderr: "inherit")

# ディレクトリと環境変数を指定し、失敗時に throw。
Proc.run(
  ["make", "install"],
  cwd: "/src/app",
  env: {PREFIX: "/usr/local"},
  check: true,
)
```

結果に取っておく出力は全量バッファされるため、パイプへの巨大な出力はそのぶん
メモリを使います。stdoutとstderrは並行して読み出すので、両方を埋めるコマンドでも
デッドロックしません。

`share: {名前: buf}`は1つ以上の`SharedBuffer.shared(...)` bufferを子プロセス
へ渡します（子は`SharedBuffer.receive(name, Class)`で再アタッチします）。子はculebra
プロセスである必要があり、通常は`[Sys.executable, "worker.cul"]`です。詳細は
[SharedBuffer › プロセス間での共有](#プロセス間での共有zero-copy)。

### `Proc.all(commands: Array<Array<String>>, limit: Long = <CPU数>, timeout: Long = 0, fail_fast: Bool = false, retries: Long = 0, share: Object? = nil, inherit_env: Bool = true) -> Array<Object>`

複数コマンドを並列実行し、結果Objectを入力順で返します。各コマンドは
`Array<String>`（`Proc.run`の第1引数と同形）。同時実行数は最大`limit`です（既定は
オンラインCPU数。絞るには小さい値、広げるには大きい値を渡します）。`timeout`（ms、
`0` = 無し）は各コマンドにその起動時刻から適用され、発火時は結果に
`timed_out: true`を立てます。

既定は**allSettled**です。1個の失敗が他を巻き込みません。走って非0終了した
コマンドは`{ok: false, code: N, error: nil}`、そもそも起動できなかった（実行
ファイルが無い等）コマンドは`{ok: false, error: "<メッセージ>"}`で、どちらも
throwしません。空リストは`[]`を返します。

**`fail_fast: true`**の場合は最初の失敗（非0終了・シグナル・timeout・起動失敗）
で残りの実行中コマンドを`SIGKILL`し、該当コマンドを示す`ProcessError`をthrow
します（既定の`Promise.allSettled`に対する`Promise.all`形）。全コマンド成功時は
通常どおり結果配列を返します。

**`retries`**は失敗したコマンドをその回数だけ再実行し、最終試行の結果を採用します。
再実行は空きが出た`limit`プールに割り込みます。`fail_fast`と併用した場合、コマンドが
失敗とみなされるのはretriesを使い切った後だけです。

**`share: {name: buf}`**は`SharedBuffer.shared(...)`バッファを**全**子に渡します
（各子が`SharedBuffer.receive`で再アタッチします）。`Proc.run`の`share:`と同じで、
ワーカープールが共有結果バッファに書けます（競合するセルは`buf.with_lock`）。
`inherit_env: false`は`Proc.run`と同様に、各子へ独自の環境を与えます。

```culebra
# doctest: skip — この checkout に無いプログラムを起こす
let results = Proc.all(
  [["git", "fetch", "origin"], ["npm", "test"], ["cargo", "build"]],
  limit: 2,
)
for r in results {
  if !r.ok {
    IO.print(r.error ?? r.stderr)
  }
}
```

### `Proc.race(commands: Array<Array<String>>, share: Object? = nil, inherit_env: Bool = true) -> Object`

全コマンドを起動し、**最初に完了した1個**の結果Objectを返し、残りに`SIGKILL`
を送ってreapします。冗長なプロバイダの競争や「最速のミラーが勝ち」に使えます。空
リストは`ValueError`をthrowします。`share: {name: buf}`が共有バッファを子に渡し、
`inherit_env: false`が親の環境を子から遠ざけるのは`Proc.run`/`Proc.all`と同様です。

```culebra
# doctest: skip — この checkout に無いプログラムを起こす
let fastest = Proc.race([
  ["curl", "-s", "https://mirror-a.example/file"],
  ["curl", "-s", "https://mirror-b.example/file"],
])
IO.print(fastest.stdout)
```

### `Proc.spawn(cmd: Array<String>, cwd=nil, env=nil, input="", share=nil, inherit_env=true, stdin="pipe", stdout="pipe", stderr="pipe") -> handle`

コマンドを起動し、完了を待たずに即座に**ライブハンドル**を返します。ハンドルは
3つのメソッドを持ちます:

| メソッド | 戻り値 | 意味 |
|---|---|---|
| `h.wait()` | 結果Object | 子の終了まで待ち、出力をdrainする（ブロッキング） |
| `h.poll()` | 結果Objectまたは`nil` | 終了していれば結果、まだなら`nil`（非ブロッキング） |
| `h.kill(sig = 15)` | `nil` | シグナル送出（既定`SIGTERM`）。次の`wait`/`poll`がreap |

`wait()` / `poll()`は冪等で、子をreapした後はどちらも同じキャッシュ済み結果
Object（通常の`{code, stdout, stderr, ok, signal, error, timed_out}`）を返します。
起動失敗は`Proc.run`と同様`ProcessError`をthrowし、`cwd` / `env` / `input` /
`share` / `inherit_env`と`stdin` / `stdout` / `stderr`の意味も`Proc.run`と同じです。一度もwaitされずに
捨てられたハンドルはGCがreapし（子を`SIGKILL`）、ゾンビとして残りません。ただし
明示的に`wait()` / `kill()`する方が明快です。`Proc.run`の`timeout:`と同様、
`kill()`（およびGC自身の`SIGKILL`）はプロセスツリー全体に届きます。詳細は
本節冒頭を参照。

```culebra
# doctest: skip — 外部プログラムを起こす
let server = Proc.spawn(["python", "-m", "http.server", "8000"])
# ... サーバに対して作業 ...
server.kill()  # SIGTERM
let r = server.wait()
IO.inspect("server exited via " + (r.signal ?? to_string(r.code)))

# ブロックせずに完了をポーリング。
let job = Proc.spawn(["make", "-j4"])
while job.poll() == nil {
  IO.print(".")  # ...他の作業...
}
```

`input`はspawn時に一度だけ渡されてクローズされます。逐次streaming I/Oと
パイプライン（`a | b`）は将来追加予定です。

### `Proc.exec(cmd: Array<String>, env=nil, inherit_env=true) -> Nil`

このプログラムを`cmd`に置き換えます。プロセスがそのコマンドになり、呼び出しは
戻らないので、その後のコードは実行されません。`cmd`、`env`、`inherit_env`の
意味は`Proc.run`と同じです（`cmd[0]`は、コマンドが受け取る環境の`PATH`で
探します）。コマンドはこのプログラムの標準ストリームを引き継ぎ、呼び出しの前に
このプログラムが書いたものは先に書き出されます。

呼び出しの後、このプログラムは何も続きません。ウィンドウは閉じ、音は止まり、
ほかのisolateはその場で終わります。`defer`は実行されず、`Sys.exit`が片付ける
ものも片付けません。持っているもの（ウィンドウ、書き込み中のファイル、端末の
モード）は先に閉じてください。`Proc.spawn`で起こしたコマンドはkillされず、
POSIXでは新しいプログラムの子になります。

- **POSIX**（macOS、Linux）：このプロセスで`execvp`し、プロセスIDは変わり
  ません。このプログラムが開いていたファイルとソケットはexecで閉じます。
- **Windows**にはexecがありません。コマンドはこのプログラムの標準ストリームを
  持つ別のプロセスとして起動し、このプログラムはその後コード`0`で終わります。
  このプログラムを待っていたシェルは`0`を受け取り、コマンドが動いている間に
  先へ進みます。

起動できないコマンド（プログラムが無い、権限が無い）は`ProcessError`をthrowし、
プログラムはそのまま続きます。Arrayでない、String以外の要素を含む、空のコマンドは
`Proc.run`と同じく`TypeError` / `ValueError`です。`culebra test`の中では、
`Sys.exit`と同じく代わりに`ExitError`をthrowし、テストがランナーを置き換えない
ようにします。

プログラムが自分自身を再起動する（たとえば環境の設定を変えて）には、自分を
起動したコマンドを実行します。`Sys.argv`はプログラム自身の引数だけを持つので、
残りは書き出します。executorでは`Sys.executable`と`Sys.script`、JITでは
エンジンのフラグも（`Sys.argv`には入りません）、`culebra build`で作ったバイナリでは
`Sys.executable`だけです（`Sys.script`は`nil`）:

```culebra
# doctest: skip — プロセスを置き換える
let me = if Sys.script == nil {
  [Sys.executable]  # `culebra build`で作ったバイナリ
} else {
  [Sys.executable, "--jit", Sys.script]  # executorでは"--jit"を除く
}
Proc.exec(me + Sys.argv, env: {DETAIL: "high"})
```

---

## 12. `Isolate`

クロージャを専用OSスレッド上で（独立したGCヒープを持たせて）実行し、真の
CPU並列を得ます。isolate間で可変メモリは共有されません。値は境界を越える際に
**コピー**されるため、2つのisolateが同じオブジェクトで競合することは決して
ありません。[§11 `Proc`](#11-proc)（プロセス並列）のスレッド版に当たります。

> `Isolate.spawn`・`Channel`・`Parallel`はいずれもVMと`--jit`の
> 両方で動作します（クロージャは共有コード参照（VMはバイトコード、JITは
> コンパイル済み`fn_ptr`）とコピーした捕獲で越境し、子の自前ヒープで実行されます）。

### `Isolate.spawn(fn, *args) -> handle`

`fn`を別スレッドで実行し、即座にライブハンドルを返します。位置引数`args`は
`fn`に渡されます。

```culebra
# doctest: skip
let h = Isolate.spawn(|| 1 + 2)
h.join()  # => 3

let h2 = Isolate.spawn(|n| n * n, 7)
h2.join()  # => 49
```

ハンドルのメソッド:

| メソッド | 戻り値 | 意味 |
|---|---|---|
| `h.join()` | クロージャの戻り値 | isolateの完了を待ち、（コピーされた）結果を返す |
| `h.poll()` | 結果または`nil` | 完了済みなら結果、未完了なら`nil`（ノンブロッキング） |
| `h.drop()` | `nil` | isolateがまだ動いていればキャンセルしてjoinする。以後の`join()`と`poll()`は`nil`を返す |

クロージャが例外を投げた場合、その例外は`join()`を呼んだスレッド上で
（kindを保ったまま）再送出されます。`join()`されずに消えるハンドルは`drop()`と同じく
isolateをキャンセルしてjoinするため、スレッドが取り残されることはありません。

ハンドルはisolateそのものを持ちます。表示は`[Isolate]`（`drop()`後は`[dropped Isolate]`）で、
フィールドを持たず、Sendableではありません。

### Sendable: 境界を越えられる値

クロージャ・その引数と、クロージャが返す値・投げる値は**Sendable**でなければなりません。
違反は`SendError`を投げます（黙ってコピーはしません）。クロージャと引数なら`spawn`の時点で、
返す値・投げる値なら`join()`で投げます:

| Sendable | Sendableでない |
|---|---|
| 数値・`String`・`Bool`・`nil` | ネイティブハンドル（`Proc` / `File` / isolateハンドル） |
| Sendable値からなる`Array` / `Object` / `Set` / `Tuple` | `Tensor`（将来はバッファ経由で共有） |
| `enum` / クラスのインスタンス（`@value`や`@derive`のものも） | `mut`変数を捕獲したクロージャ |
| Sendable値のみを捕獲したクロージャ | 自己参照する値（循環参照。ただしクラスやenumを通るものは除く。メッセージはそれらを1つだけ運ぶ） |
| 自由関数（`fn name(...)`、参照で捕獲） | ジェネレータ（yieldされる値を送るか、送り先でジェネレータ関数を呼ぶ） |
| クラス（staticを含むコピーとして） | `@packable`のクラス |
| `enum`（コピーとして）とそのコンストラクタ（`Shape.Circle`） | 値として取り出した標準ライブラリの関数（`Math.abs`、`Time.now`、`println`） |
| 値として取り出したメソッド（`p.area`、`C.new`。レシーバのコピーと一緒に。`self`に一度も触れない通常の関数は、レシーバなしで） | |
| クロージャが読む、importしたモジュールの要素（`mod.f`）。その要素だけで、モジュールのほかの要素や、それらが持つ`mut`は運ばない（language.ja.md §24「モジュールの要素」） | |

届くのは、元と同じように読めるコピーです。Objectのエントリは、キーの
種類によらず、元の並び順のまま届きます。Setの要素と`String`以外のキーは、
格納されたときのハッシュを持ったまま届きます。1つのメッセージは、同じ値に
何度たどり着いても、その値のコピーを1つだけ作ります。2回渡したArrayは1つの
Arrayとして届き、同じトップレベルのObjectを捕獲した2つの関数は、送り先でも
1つのコピーを共有します。別々のメッセージは別々のコピーを作ります。コピーを組み立て直す間は、
プログラムのコードを走らせません（受け取る側で`hash()`も`eq()`も呼ばない。
キーのクラス自体が、同じメッセージでまだ届いている途中かもしれないため）。

捕獲はコピーされるため、捕獲したコレクションを変更するクロージャは**自分の
コピー**を変更します。親側の値はそのままです:

```culebra
# doctest: skip
let xs = [1, 2, 3]
let h = Isolate.spawn(fn () {
  xs.push(99)
  xs.size()
})
h.join()  # => 4   (isolate 側のコピー)
xs        # => [1, 2, 3]   (親は不変)
```

`mut`の捕獲は黙ってスナップショットを取らず拒否します。値は引数として
渡してください:

```culebra
# doctest: skip
mut total = 0
Isolate.spawn(|| total)      # SendError: mutable 変数 'total' を捕獲
Isolate.spawn(|t| t, total)  # ok — 値渡し
```

クラスのインスタンスはメソッドごと渡るので、向こう側でもメソッドが動きます。
準拠するtraitの既定メソッド（`Eq`の`neq`、`Comparable`の`lt`、ユーザーtraitの
既定）も同様で、ワーカーはspawn時点で宣言されていたtraitを持って始まります。
既定メソッドが捕獲している値は、送るクロージャの捕獲と同じくspawnのときに
コピーされ、ワーカーがその既定メソッドを呼んだときにだけ組み立て直されます。

クラスそのものも渡せます。クロージャが名指したもの（トップレベルの`Sq`を
名指す`Isolate.spawn(|| Sq(1))`）、引数で渡したもの、戻り値で返したもの、
いずれも届くのはコピーで、staticは送った時点の値です。staticを変えても、
変えた側にしか見えません。コピーはメッセージごとに別々です。インスタンスは、
メソッドがクラスを名指すときにクラスを連れて行きます。そのため、新しい
インスタンスを作るメソッド（`update() { Player(self.x + 1) }`）が向こう側でも
動き、`class_of`はそのコピーを答えます。それ以外のインスタンスはクラスを
置いて行くので、届いたものの`class_of`は`nil`です。`class_of(self)`を通して
しかクラスを読まないメソッドは、クラスを名指ししたことにはなりません。クラスのメンバー（`new`、
staticメソッド、static）が送れないときは`SendError`になり、`クラス名.メンバー名`の
形でそのメンバーを示します。
`@packable`のクラスは、バイト配置が宣言したisolateに残るのでSendableでは
ありません。そのインスタンスは、メソッドがクラスを名指さない限り渡せます。

enumもクラスと同じように渡せます。クロージャが名指したもの、引数で渡したもの、
取り出したコンストラクタ（`let circle = Shape.Circle`、enumに結び付いている）を
通して渡したもの、いずれも届くのはコピーで、そのenumが宣言したvariantはコピーを
指します。向こう側でコピーから作ったvariantにも、同じメッセージで届いたvariantにも、
`class_of`はそのコピーを答えます。enumと一緒に届かなかったvariantの`class_of`は`nil`です。

値として取り出したメソッド（`let area = p.area`）はレシーバに結び付いていて、
レシーバのコピーと一緒に渡ります。メソッドが向こう側で変えたものは、向こう側に
残ります。レシーバが渡せないもの（`File`の`f.read`）は、メソッドも渡せません。
例外は、`self`に一度も触れない通常の関数（`{n: 1, f: fn () { 42 }}`の`o.f`）です。
レシーバを読むものが何もないので、オブジェクトが何を持っていても、関数だけが
渡ります。クラスのメソッドは、いつもレシーバを保ちます。

`@value`のインスタンスは値として届きます。凍結されたままで、送ったものと
フィールドで比べて等しく、ハッシュも同じです。Sendableになるのは`new`が
戻ってからです。`new`が戻っていないもの（その`new`の中から送ったもの、
投げた`new`の後に残ったもの）は凍結されないままなので、送ると`SendError`に
なります。

### 並列度の上限

同時に生きているisolateには上限があります（既定はマシンのコア数、環境変数
`CULEBRA_ISOLATE_LIMIT`で上書き可）。上限を超えるspawnは**その場でjoin**
されます。専用のスレッドとヒープで走りますが、呼び出し側が終わるまで待つので、
再帰的並列が数千スレッドに爆発しません。`join()`は同じ結果を返し、変わるのは
タイミングだけです。channelを持つクロージャや引数は、待つとデッドロックし得る
ので、常に専用のスレッドで走ります。

```culebra
# doctest: skip
# 並列 map: 仕事を isolate に分配して集約。
let parts = [[1, 2, 3], [4, 5, 6], [7, 8, 9]]
mut handles = []
for p in parts {
  handles.push(Isolate.spawn(|| p.reduce(0, |a, b| a + b)))
}
mut total = 0
for h in handles {
  total += h.join()
}
total  # => 45
```

### キャンセル

isolateは協調的にキャンセル可能です。`join()`せずにハンドルをdropする（または
GCが回収する）とisolateに停止が伝わり、次の文境界またはchannelのブロッキング
境界で巻き戻ります。暴走中・待機中のisolateがプログラムをハングさせることは
ありません。実行中の`Time.sleep`は最後まで待ってから巻き戻るので、dropはその
間待たされます。

### `Isolate.spawn_source(source, *args, name = "<source>") -> handle`

`String`で渡したプログラム`source`を専用のisolateで実行し、`Isolate.spawn`と
同じハンドルを返します。`join()`はソースの最後の式の値を返し、`drop()`は
終わらないソースを止めます。

```culebra
# doctest: skip
Isolate.spawn_source("1 + 2").join()  # => 3

let h = Isolate.spawn_source("Sys.argv[0] * 2", 21)
h.join()  # => 42
```

- **見えるもの**: 標準ライブラリと、`Sys.argv`としての`args`（文字列に限らず
  Sendableな値なら何でも）。起動したプログラムのものは何も見えず、プログラムが
  束縛した名前はソースの中では未定義の名前です。ファイルではないので
  `Sys.script`は`nil`で、`import`もできません。
- **エラー**: ソースの失敗（`SyntaxError`を含む）は、kindとソース内の行・列を
  保って`join()`が送出します。ソース内に位置を持たない失敗（戻す値の`SendError`
  など）は`join()`の位置で送出します。投げた値は`Isolate.spawn`と同じく値のまま越えます。
  `name`は構文エラーがソースを呼ぶ名前です。
- **エンジン**: ソースは、プログラムをどのレーンで実行していても（`--jit`や
  ビルドしたバイナリでも）バイトコードコンパイラでコンパイルされ、executorで
  動きます。そのためどこでも同じに振る舞います。
- **戻るもの**: どのisolateとも同じくコピーです。ソースが定義した関数は
  isolateの終了とともに解放されるので、それを運ぶ値（関数、ソースやその標準
  モジュールが宣言したクラスのインスタンス）は、`join()`・throw・channelの
  どれでも外へ出られず、`SendError`になります。プログラムが渡した関数は
  プログラムのものなので戻せます。

`culebra build`で作ったバイナリは、プログラムが`spawn_source`を名指ししたとき
だけコンパイラを持ち、名前空間はプログラムが名指ししたものだけを持ちます。
ソースがそれ以外を使うときは`culebra build app.cul -o app --with Synth,Audio`
のように並べます（[deployment](deployment.ja.md#1-standalone-バイナリビルドculebra-build)）。
リンクされていない名前空間に触れると、その名前を挙げたエラーになります。

### Channel — `Channel.new(cap = 1) -> (tx, rx)`

channelはisolate間で値を渡す有界・ブロッキングのキューです。**(tx, rx)** の組を
返します。`tx.send(v)`で投入し、`rx`で取り出します。channelの
endpointはSendable規則の唯一の例外で、（参照で）共有されます。クロージャが
`tx`/`rx`を捕獲して、spawnしたisolateに持ち込めます。値そのものはコピーで渡り、
共有されるのはchannelだけです。

```culebra
# doctest: skip
let (tx, rx) = Channel.new(10)  # 有界・容量 10
let prod = Isolate.spawn(fn () {
  for line in source() {
    tx.send(parse(line))
  }
  tx.drop()  # この送信端を解放
})
tx.drop()  # 親側の送信端も解放
for record in rx {
  process(record)
}  # 全 tx が drop されると終了
prod.join()
```

| メソッド | 対象 | 意味 |
|---|---|---|
| `tx.send(v)` | tx | `v`を投入（バッファ満杯ならブロック）。closedなら`ChannelError` |
| `tx.clone()` / `rx.clone()` | 両方 | 同一channelの別endpoint（multi-producer / multi-consumer） |
| `tx.drop()` / `rx.drop()` | 両方 | このendpointを解放 |
| `rx.recv()` | rx | 1値をブロッキング取得。closedかつ空なら`nil` |
| `for v in rx { ... }` | rx | closedまでdrain（綺麗なend-of-streamの形） |
| `rx.try_recv()` | rx | ブロックせず1値取得。`Value(v)` / `Empty` / `Closed`を返す |
| `rx.drain(max = nil)` | rx | 今キューにある分を最大`max`件までブロックせず取得（Array、空もあり） |

**auto-closeがデッドロック安全網です。** アクティブな送信端を数え、**最後の`tx`
がdropされた**時（producer isolateが正常／例外終了）にchannelがcloseし、
`for v in rx`が終了します。producerがクラッシュしてもconsumerはハングせず、
原因はproducerを`join()`してsurfaceします。multi-producerの罠に注意:
channelが閉じるには全ての`tx`（親の元のtx含む）がdropされる必要があります。
保持しないtxはdropしてください。

**cloneしたendpointは競合し、複製はしません。** 各値はちょうど1つのendpoint
（最初に`recv`が届いたもの）に渡るので、`rx`のcloneはストリームをconsumerに
分散させるのであって、各consumerにコピーを配るのではありません。1つの
consumerでは捌ききれない時に`rx`をcloneします: 共有キューに長時間実行の
consumerを複数並べれば、producerがバッファ満杯で止まらずに済み、単一
consumerなら直列化されるバーストも吸収できます。consumerごとにコピーが
欲しい場合は、consumerごとのchannelへ送ってください。

**endpointはchannelへのハンドルです。** 表示は`[Channel tx]`または
`[Channel rx]`で、フィールドを持ちません（`keys()`は`[]`、代入は`TypeError`）。
2つのendpointは同じchannelの同じ側なら`==`なので、cloneは元と等しくなります。
endpointを作るのは`Channel.new`と`clone`、それに`Channel.fan_in(items, fn)`が
各producerに渡す`tx`だけで、endpointに似せたObjectは、channelを通した後も
Objectのままです。dropしたendpointは、
cloneがchannelを開いたままにしていても閉じたものとして振る舞います
（`send`は`ChannelError`、`recv`は`nil`、表示は`[dropped Channel tx]`）。

**`Channel.new(0)`はrendezvous channel**（容量0）です。`send`は受信者が値を
受け取るまで返りません。バッファ無しの同期ハンドオフです。backpressure
（producerがconsumerを追い越せない）に使えます。単一isolate内ではdeadlock
（渡す相手がいない）するのでisolate間で使います。容量は`0以上`です。

#### ブロックしない受信 — `rx.try_recv`と`rx.drain`

`recv()`と`for v in rx`はブロックします。channelだけが仕事のconsumerには
それが正解ですが、自分のスケジュールで進み続けなければならない呼び出し側
（`Canvas.run`のフレームコールバック、TUIのキーループ、その他あらゆる時間駆動の
ループ）はそこで止まれません。ブロックしたフレームは落ちたフレームです。
`try_recv()`は常に即座に返ります。

戻り値は`enum`の形をした3つのvariantのいずれかです:

```culebra
enum ChannelResult { Value(Any), Empty, Closed }
```

`Value(v)`はキューにあった値を運び、`Empty`は**今は**何もない（channelは
openのままなので後でまた聞く）、`Closed`はもう二度と何も来ない（全`tx`が
無くなりキューも空）ことを意味します。

```culebra
# doctest: skip
match rx.try_recv() {
  Value(ev) => world.apply(ev),
  Empty()   => nil,        # このフレームは何もなし — 続行
  Closed()  => running = false,
}
```

`Empty()`と`Closed()`の`()`に注意してください。matchのアームでの裸の`Empty`は
識別子パターンで、**何にでも**マッチして束縛するため、それ以降のアームは
決して実行されません。マッチしたものに名前を付けたければ`x: Empty`も使えます。

`nil`を返さず3つのvariantにしたのは、ここでは`nil`が3つの意味を同時に
持たざるを得ないからです: `recv()`は既に本物の`nil`ペイロードとend-of-stream
の両方で`nil`を返しており、ノンブロッキング読み出しではそこに「まだ何もない」
が加わります。`while (v = rx.try_recv()) != nil`と書いたループは、本物の`nil`
が流れてきた最初の瞬間に早期終了してしまいます。variantなら各ケースに
答えられます。

`drain()`はキュー全体を一度に取ります。フレームが欲しいのは通常こちらです:

```culebra
# doctest: skip
for ev in rx.drain() { world.apply(ev) }
```

返るのはArrayで、何もなければ空、closedなchannelでも空なので、closeを
検知する必要があれば`try_recv()`と併用してください。返るのは**呼んだ瞬間に
キューにあった分**で、1ステップで取り出されます。これは見た目以上に重要です:
1件ずつpopするとスロットが空き、ブロック中のsenderが起きて、次のpopが見る前に
補充するため、容量4のchannelに対する`try_recv()`ループが数百件を返す例が
実測されています。`drain()`はこの暴走をしませんが、自分で書いた`try_recv()`
ループはします。

キュー自体が長くなりうる場合は、`max`でバッチをさらに縛れます:

```culebra
# doctest: skip
for ev in rx.drain(16) { world.apply(ev) }   # このフレームは最大16件
```

残りはキューに留まり次回に回ります。`max`は`Long`（件数）か制限なしの`nil`
で、負値は`ValueError`になります。

値を受け取るときはプログラムのコードを走らせない（`hash()`も`eq()`も
呼ばない。[§12](#12-isolate)のSendableの規則を参照）ので、送った値は送った
ときのまま届きます。追加した後で`hash()`がthrowするようになった`Set`の要素も
同じです。

どちらのメソッドも`Channel.fan_in`のreceiverではまだ使えません。プレーンな
`rx`専用です。

#### `Channel.fan_in(items: [rx]) -> rx`

複数のreceiverを1つに束ねます。返る`rx`は、readyなsourceから順に値を
返し（全sourceを同時に待ちます。Goの`select` / core.asyncの`merge`と同じ
イベント駆動で、pollではありません）、**全**sourceがcloseしたら終了します。これに
より各producerが`tx.clone()`で1本を共有する代わりに**自分専用のchannel**を
持てるので、multi-producerの罠（clone-drop忘れでconsumerがhang）を回避でき
ます。各channelの`tx`は1個だけで、1:1でdropします。

```culebra
# doctest: skip
mut handles = []
mut sources = []
for w in workers {
  let (tx, rx) = Channel.new()
  handles.push(Isolate.spawn(fn () {
    produce(w, tx)
  }))        # producer の tx は終了時 auto-drop
  tx.drop()  # 親自身の tx（1:1、自明）
  sources.push(rx)
}
for v in Channel.fan_in(sources) {
  consume(v)
}  # 1 本のストリーム、全 producer
for h in handles {
  h.join()
}  # handle を保持・エラー回収
```

mergeは渡したreceiverを**引き取り**ます — 元のrxを直接読まず、束ねた`rx`
経由でのみ読んでください（元を読むとmergeと競合）。source間の順序は保たれ
ません（mergeの性質上）。空リストは即closedな`rx`になり、source 1個はパススルーです。

#### `Channel.fan_in(items, fn) -> rx`

オールインワン形です。各itemにproducer isolateを起動して`fn(item, tx)`を実行し、
出力をmergeします。`fn`は自分の`tx`にsendし、fan_inがchannel作成・親
txのdrop・producer handleの所有をすべて引き受けるので、consumerは**txも
dropもhandleも一切書きません**。`fn`と各itemはSendableである必要があります。

```culebra
# doctest: skip
let merged = Channel.fan_in(workers, fn (w, tx) {
  for x in produce(w) {
    tx.send(x)
  }
})
for v in merged {
  consume(v)
}
merged.join()  # producer を join、最初のエラーを再送出
```

`merged.join()`（stream終了後）はproducerをjoinして最初のエラーを再送出します。
呼ばなければproducerのエラーは握り潰されます（`Isolate.spawn` handleをjoinしない
のと同じです）。producerは専用スレッドで実行されます。

どちらの形でも、束ねた`rx`はendpointがchannelへのハンドルであるのと同じく、
mergeへのハンドルです。表示は`[merged Channel rx]`で、フィールドを持たず、
Sendableではありません。`drop()`はsourceを手放し、まだ動いているproducerを
キャンセルします。束ねた`rx`を既に読んでいる`for`ループは、`drop()`の後も
全sourceが終わるまで読み続けます。

### Parallel — `Parallel.map` / `each` / `map_settled` / `race`

高レベル形。配列の各要素に関数をisolateプールで並列適用します（ハンドル管理
不要）。`fn`と各要素はSendableでなければなりません（`Isolate.spawn`と同じ規則）。

```culebra
# doctest: skip
Parallel.map([1, 2, 3, 4], |x| x * x)       # => [1, 4, 9, 16]  (入力順)
Parallel.map(urls, |u| fetch(u), limit: 8)  # 同時 isolate は最大 8
Parallel.each(jobs, |j| process(j))         # 副作用のみ、nil を返す
Parallel.map_settled(urls, |u| fetch(u))    # => [{ok, value, error}, ...]
Parallel.race(mirrors, |m| download(m))     # 最初の成功が勝つ
```

| 呼び出し | 戻り値 | 備考 |
|---|---|---|
| `Parallel.map(items, fn, limit = <コア数>)` | `Array` | 要素ごと1結果、**入力順**、fail-fast |
| `Parallel.each(items, fn, limit = <コア数>)` | `nil` | 副作用用、結果は集めない、fail-fast |
| `Parallel.map_settled(items, fn, limit = <コア数>)` | `Array` | 要素ごと1 `Result`、入力順、**fail-fastしない** |
| `Parallel.race(items, fn, limit = <コア数>)` | `Any` | **最初に成功**した要素、残りはキャンセル |

`limit`は同時に走るisolate数の上限（既定はコア数）。要素は1つの共有キューから
取り出すので、要素数ぶんでなく合計`limit`個のisolateです。

**`map` / `each`はfail-fast**: 最初に例外を投げた要素で残りを停止し、要素
index付きの`ParallelError`として再送出します（例: `Parallel.map: element[2]
failed: ...`）。`failed:`の後ろはエラーのmessageです。投げられた値の場合は、
`message`が空でないStringのObjectならその`message`、それ以外は未catchの
`throw`が表示するのと同じ形になります（`__str__`は使われません）。
`map_settled`の`error`と`race`の失敗も同じ文面を運びます。

**`map_settled`はfail-fastしない**: 各要素は`Result` Object
`{ok: Bool, value: Any, error: String?}`（`Proc.all`と同じ形）を返すので、1つの
失敗で他の成果を失いません（`r.ok ? r.value : r.error`）。

**`race`は最初の成功**を返し、残りの要素をキャンセルします。*全要素*が例外を
投げたら`ParallelError`になります。空配列でも`ParallelError`です（返す結果が無いため）。

**`on_progress:`で進捗報告。** どのメソッドも`on_progress: |done, total|`
callbackを受け取れます。`fn`と違い**Sendableではありません**。呼び出し
スレッド上で実行されるので、捕獲した状態（カウンタや進捗バー等）を自由に読み
書きできます。要素が完了するたびに「完了数・総数」で呼ばれ、callbackが例外を
投げると実行はキャンセルされます。

```culebra
# doctest: skip
Parallel.map(
  urls,
  |u| fetch(u),
  on_progress: |done, total| IO.print("\r" + done.to_string() + "/" + total.to_string()),
)
```

（`map_reduce`は予定しています。）

### Signal — `Signal.notify` / `Signal.reset`

既定ではCtrl+Cは協調的な`Interrupted`をthrowします（言語ガイドの
*割り込み*節を参照）。長時間動くサービスでは逆に、シグナルを一箇所で受けて
自分の都合でshutdownしたいことが多いです。`Signal.notify(tx)`はCtrl+Cを
*throw*から*配信*に切り替えます。各押下が実行中コードを中断する代わりに
チャネルの`tx`に`"SIGINT"`を送るので、プログラムは`rx.recv()`（または
`for sig in rx`）でブロックして自前のgraceful shutdownを駆動できます。Goの
`signal.Notify`モデルです。

```culebra
# doctest: skip
let (tx, rx) = Channel.new(1)
Signal.notify(tx)  # Ctrl+C は throw でなくチャネルへ
serve_in_background()
rx.recv()  # 最初の Ctrl+C までブロック
inspect("shutting down…")
drain_and_close()
```

| 呼び出し | 備考 |
|---|---|
| `Signal.notify(tx)` | Ctrl+Cをこのチャネルの`tx`へ流す（非ブロッキング送信。バッファ満杯なら超過分はドロップされ、Goと同じ）。有効中はthrowを抑制します。バッファ付き（`Channel.new(1)`）を使ってください。 |
| `Signal.reset()` | 既定の`Interrupted` throw動作に戻し、`notify`が保持していたチャネルを解放。 |

`notify`は自分用の送信端をチャネルに保持するので、こちらの`tx.drop()`後も
開いたままになります（`reset()`で解放）。notify有効中は強制終了へのエスカ
レーションはありません（自分でシグナルを扱うと宣言したため。後続のCtrl+Cで
中断させたいなら`reset()`を呼んでください）。配信はバックグラウンドのポーラ経由なので、
押下は数十ミリ秒以内に観測されます。

### SharedBuffer — zero-copy で共有する固定レイアウトデータ

`SharedBuffer`は固定レイアウトのレコード列を保持し、複数のisolateが
**コピーせず**読み書きできます。isolateモデルで唯一mutableメモリを共
有する場所であり、レコードを固定スカラフィールド（参照やポインタを含
まない）に限定することで安全性を保ちます。

レコード型は`@packable`を付けた通常のクラスで、各フィールドは型注釈
と任意のデフォルトを持ちます:

```culebra
@packable
class FloatPair {
  x: Float32 = 0.0
  y: Float32 = 0.0
}
```

`@packable`はバイトレイアウト（C ABI自然アライメント）を確定します。
各フィールドは固定スカラ（`Float32`, `Float64`/`Float`, `Int8`,
`Int16`, `Int32`, `Int64`/`Long`, `Byte`, `UInt16`, `UInt32`, `Bool`）でなければならず、
非スカラフィールドはロード時に`SyntaxError`になります。デフォルトを省略すると型の
ゼロ値（`0` / `0.0` / `false`）になります。

#### `SharedBuffer.new(count, type: Class) -> buffer`

`Class`のレイアウトで`count`個のゼロ初期化レコードを確保します。
`buffer.size`（`.count` / `.len`も同じ）が要素数を返します。バイトはこのプロセス
のヒープに置かれ、isolate（スレッド）間では共有できますが、プロセス間では
共有できません。レコード全体がアドレスできない、または確保できないほど大きい
`count`は`ValueError`（`count is too large`）で、`SharedBuffer.file`と
`.shared`も同じです。

#### `SharedBuffer.file(path, count, type: Class) -> buffer`

同じbufferを、メモリマップしたファイル（POSIX `mmap(MAP_SHARED)`、Windows
`CreateFileMapping`）で裏打ちします。書き込み
はファイルのページに届きます。**永続**（ファイルはプロセスより長生き）で、同じ
`path`をマップした別プロセスからも見えます。ハンドルに`flush()`（dirtyページを
ディスクへ）が付きます。ファイルは普通のファイルなので`FS.remove(path)`
で削除します。`path`をRAM上の場所（Linuxなら`/dev/shm/...`など）に向ければ、
ディスク永続なしの共有メモリになります。

```culebra
# doctest: skip — 大きなバッファを worker pool で回す
@packable
class Cell {
  v: Int64 = 0
}
let buf = SharedBuffer.file("/tmp/grid.bin", 100, Cell)
buf[0].v = 42
buf.flush()  # ディスクへ永続化
```

#### `SharedBuffer.shared(count, type: Class) -> buffer`

同じbufferを、**匿名の**共有メモリ（名前のないfd。Linuxは`memfd`、macOSは
即unlinkしたPOSIX shmオブジェクト、Windowsはpagefile-backedの
`CreateFileMapping`）で裏打ちします。ディスクにも
触れません。全ハンドルがdropされるとカーネルが解放します。用途は、`Proc.run` /
`Proc.spawn`の`share:`で**子プロセス**へ渡すことです（下記
[プロセス間での共有](#プロセス間での共有zero-copy)）。

#### `buffer[i] -> view`

添字アクセスは要素`i`の**view**を返します（負の添字は末尾から数えます）。
`view.field`の読み書きはbacking bytesに直接届き、レコードごとのオブ
ジェクトは生成されません:

```culebra
@packable
class FloatPair {
  x: Float32 = 0.0
  y: Float32 = 0.0
}
let buf = SharedBuffer.new(3, FloatPair)
inspect(buf.size)  # => 3
buf[0].x = 1.5     # その場でバイトを書く
let v = buf[0]     # 保持した view は同じ要素を指す
v.y = 2.5
inspect([buf[0].x, buf[0].y])  # => [1.5, 2.5]
```

要素まるごとの代入（`buf[i] = ...`）は`TypeError`です。レコードは単独の値
形を持たないので、フィールドを個別に設定してください。未知のフィールドは
`AttributeError`、範囲外の添字は`IndexError`です。

buffer自体はバイト列へのハンドルです。表示は`[SharedBuffer of 3]`で、
自分のフィールドを持ちません（`keys()`は`[]`、代入は`TypeError`）。2つの
ハンドルは同じバイト列を指していれば`==`です。viewは読み出し元のbufferを保持し、
それを通して読むので、`buf.drop()`の後は`buf`のviewはすべて`ValueError`
（`SharedBuffer has been dropped`）になります。他のisolateが持つハンドルは、
そのisolateのためにバイト列を保ちます。別のisolateに送ったviewは、ハンドルを
一緒に持っていきます。

viewもハンドルで、表示・展開（`{...v}`、`[...v]`）・`JSON.stringify` /
`TOML.stringify`では、その時点のバイト列を読み解いた値として読まれます。
レコードはフィールドのObject（表示ではclass名が前に付きます）、`FixedArray`と
`BoundedArray`のフィールドはArray、`BoundedSet`はSet、`BoundedMap`はキーを
キーにしたObjectになります（そのため`BoundedMap`を持つレコードは、String以外の
キーを持つObjectと同じく`JSON.stringify`できません）。viewは自分のフィールドを
持ちません。レコードの名前はそのフィールドで（`v["x"]`は`v.x`を読み書きします）、
それ以外のviewに名前を代入すると`TypeError`です。2つのviewは、同じバイト列を
同じものとして読んでいれば`==`です。dropしたbufferのviewは
`[dropped SharedBuffer view]`と表示されます。

```culebra
@packable
class Cell {
  v: Int64 = 0
  near: BoundedArray<Int32, 4>
}
let cells = SharedBuffer.new(2, Cell)
cells[0].v = 42
cells[0].near.push(1)
inspect("{cells[0]}")                      # => 'Cell {v: 42, near: [1]}'
inspect(JSON.stringify(cells[0].near))     # => '[1]'
inspect([cells[0] == cells[0], cells[0] == cells[1]])  # => [true, false]
```

#### isolate 間での共有（zero copy）

bufferはisolate境界を**参照で**越えます。子は同じバイトを読み書きしま
す。他のすべての値（境界でコピーされる）と異なり、SharedBufferは共有
されます（channelと同じ例外）。これにより、ワーカーがdisjointな要素を
更新する典型的なデータ並列パターンがアロケーションなしで書けます:

```culebra
# doctest: skip — 大きなバッファを worker pool で回す
@packable
class Cell {
  v: Int64 = 0
}
let cells = SharedBuffer.new(8, Cell)

Parallel.each([0, 1, 2, 3, 4, 5, 6, 7], fn (i) {
  cells[i].v = i * i
})

# cells は 0, 1, 4, 9, 16, 25, 36, 49 を保持
```

**disjointな**要素を書くワーカーは同期不要です。同じ要素を複数のisolate
が同時に書くのはデータ競合であり、作業を分割して（上記のように）各要素
のwriterを1つにするか、共有更新を[`with_lock`](#bufferwith_lockfn-で同期する)
で守るのは呼び出し側の責任です。

#### プロセス間での共有（zero copy）

`SharedBuffer.shared(...)`のbufferは、別のisolateだけでなく**子プロセス**へ
も渡せます。親は`Proc.run`（または`Proc.spawn`）の`share:`キーワード（`名前 ->
buffer`のObject）で渡し、子はその名前で`SharedBuffer.receive(name, Class)`に
よって再アタッチします。両プロセスが同じ物理ページをマップするので、コピーや
シリアライズなしで書き込みが見えます。

```culebra
# doctest: skip — この checkout に無いプログラムを起こす
# --- parent.cul ---
@packable
class Cell {
  v: Int64 = 0
}
let grid = SharedBuffer.shared(4, Cell)
grid[0].v = 100
Proc.run([Sys.executable, "worker.cul"], share: {grid: grid})
inspect(grid[0].v)  # 子の書き込みをここで読み戻す
grid.drop()
```

```culebra
# doctest: skip
# --- worker.cul ---
@packable
class Cell {
  v: Int64 = 0
}
let grid = SharedBuffer.receive("grid", Cell)
for i in 0..grid.count {
  grid[i].v = grid[i].v + (i + 1) * 10
}
grid.drop()
```

`receive`が取るのは名前と`@packable`型だけで、要素数は親から決まります（その
ため`grid.count`が一致します）。子は同じ`@packable`クラスを宣言します。
`receive`はレコードサイズの一致を確認し、レイアウトが合わない場合と未知の
名前の場合は`ValueError`を投げます。ヒープbufferやファイルbufferを`share:`に
渡すと、子を起動する前に`Proc.run`自身が`ValueError`で拒否します（この方法で
渡せるのは`SharedBuffer.shared(...)`のbufferだけです。ファイルbufferは
`path`を開き直して共有します）。`Sys.executable`は実行中のculebraバイナリの
パスで、culebraのワーカーコピーを起動するのに使います。

`Proc.run`は子の終了までブロックするので、戻った時点で子の書き込みは完了して
います。並行な子は`Proc.spawn`してそれぞれ`wait()`します。isolateと同様、各子が
**disjointな**要素を持つようにして、書き込みが競合しないようにします。

#### `buffer.with_lock(fn)` で同期する

disjointな書き込みに同期は要りません。2つの書き手が本当に**同じ**データに
触れざるを得ないとき（カウンタや、一貫性を保ちたい複数フィールドの更新など）
には、`with_lock`がescape hatchになります。callbackをbufferのロックを保持した
まま実行し、callbackの戻り値を返します。ロックは例外送出を含むあらゆる脱出
経路で解放されます。

```culebra
# doctest: skip — 大きなバッファを worker pool で回す
@packable
class Counter {
  n: Int64 = 0
}
let tally = SharedBuffer.new(1, Counter)

Parallel.each(iota(0, 8), fn (w) {
  for _ in 0..1000 {
    tally.with_lock(fn () {
      tally[0].n = tally[0].n + 1
    })
  }
})
inspect(tally[0].n)  # ちょうど 8000 — lost update なし
```

同じ呼び出しが**プロセス間**でも効きます。`.shared` / `.file`のbufferは
プロセス共有ロックを持つので、`share:`で渡された子（あるいは同じファイル
`path`を再オープンした別プロセス）どうしが排他されます。callbackは短く保って
ください。すべてのholderを直列化するためです。ロックは**再入不可**で、
callbackの中から同じbufferの`with_lock`を再度呼ぶとデッドロックします。引数が
関数でなければ`TypeError`、drop済みのbufferは`ValueError`です。

`.file`のbufferはこのロック用に先頭へ小さな固定ヘッダを確保するので、その
バイト列は素のレコード配列ではなくculebraのコンテナ形式になります。外部ツールが
ファイルを直接読む場合は注意してください。このヘッダのないファイル（ほかの
プログラムが書いたもの）は`IOError`で拒否し、`count`レコード分に足りない
ファイルも同じです。空のファイルは、新しいファイルと同じく初期化します。

#### 固定個数フィールド: `FixedArray<T, N>`

`@packable`フィールドには`FixedArray<T, N>`を使えます。スカラ`T`をちょうど
`N`個持つ配列で、前に何も置かずに`[T × N]`としてインラインに並びます（Cの
`T[N]`）。個数は変わらないので`push`は無く、各要素は書くまで0です。レコードの
形式で長さが決まっている配列に使います（形の3つの次元、色の3チャンネル、
予約領域など）。

```culebra
@packable
class Voxel {
  pos: FixedArray<Int16, 3>
  rgb: FixedArray<Byte, 3>
}
let grid = SharedBuffer.new(2, Voxel)
let v = grid[0]
v.pos[0] = -4
v.rgb[2] = 255
inspect([v.pos.size(), v.pos[0], v.rgb[2], v.rgb[0]])  # => [3, -4, 255, 0]
```

viewは`.size()` / `.capacity()`（どちらも`N`）/ `.get(i)` / `.set(i, v)` /
`arr[i]`（読み書き）/ `for x in arr`をサポートします。`0...N`の外の添字（負の
数は末尾から数えます）は`IndexError`です。`BoundedArray`と同じく、フィールド
まるごとの代入は`TypeError`なので、要素に書きます。

#### 可変個数フィールド: `BoundedArray<T, N>`

`@packable`フィールドには`BoundedArray<T, N>`を使えます。スカラ`T`を
**容量**`N`個まで保持する固定容量のインラインコレクションで、**個数**は
実行時に変わります。完全インライン展開（`[len][T × N]`、ポインタなし）なので、
可変個数のデータも共有レコードに載ります（VARCHAR(N)の手法）。

```culebra
# doctest: skip
@packable class Body {
  mass: Float32 = 0.0
  trail: BoundedArray<Float32, 8>   # 最大 8 点、初期は空
}

let bodies = SharedBuffer.new(100, Body)
let b = bodies[0]
b.trail.push(1.5)
b.trail.push(2.5)
b.trail.size()        # => 2   (capacity() => 8)
b.trail[0]            # => 1.5
b.trail[1] = 9.0
for p in b.trail { ... }
```

viewは`.size()` / `.capacity()` / `.push(v)` / `.get(i)` / `.set(i, v)` /
`arr[i]`（読み書き）/ `for x in arr`をサポートします。容量を超える`push`と
範囲外の添字は`IndexError`です。要素型は固定スカラに限ります。フィールド
まるごとの代入（`record.field = ...`）は`TypeError`なので、view経由で変更
します。viewはレコードのバイトをその場で読み書きするので、bufferとともに
isolate間で共有されます。

#### テキストフィールド: `BoundedString<N>`

`@packable`フィールドには`BoundedString<N>`を使えます。最大`N`バイトの
UTF-8文字列を保持する固定容量のインライン文字列です（`[len][byte × N]`、
ポインタなし）。`BoundedArray`と違い、**まるごと`String`値として**読み書き
します（VARCHAR(N)の手法）:

```culebra
# doctest: skip
@packable
class Row {
  id: Int32
  name: BoundedString<16>
}

let rows = SharedBuffer.new(100, Row)
rows[0].name = "alice"  # まるごと書き込み（≤ 16 バイト）
rows[0].name            # => "alice"   （本物の String）
rows[0].name.upper()    # => "ALICE"   （String の全メソッドが効く）
rows[1].name            # => ""        （ゼロ値は空文字列）
```

`N`は**バイト**容量です。`N`バイトを超える文字列は`CapacityError`、String
以外の代入は`TypeError`です。読み出しは格納バイトの新しい`String`コピーを
返します。バイトはbufferとともにisolate間で共有されるので、子isolateの書き込みが
親の読み出しに見えます。

#### ハッシュコレクション: `BoundedSet<T, N>` / `BoundedMap<K, V, N>`

`@packable`フィールドには`BoundedSet<T, N>`（最大`N`個のスカラ値）や
`BoundedMap<K, V, N>`（最大`N`組のスカラkey→value）も使えます。どちらも完全
インライン展開（`[count][states][entries]`、ポインタなし）のopen-addressing
ハッシュテーブルで、view経由でその場で変更します:

```culebra
# doctest: skip
@packable class Bag {
  tags:   BoundedSet<Int32, 16>
  counts: BoundedMap<Int32, Int32, 16>
}

let b = SharedBuffer.new(100, Bag)
let s = b[0].tags
s.add(5); s.add(7); s.add(5)   # 重複は no-op
s.size()                       # => 2   (capacity() => 16)
s.contains(7)                  # => true
s.remove(7)                    # => true（無ければ false）
for x in s { ... }

let m = b[0].counts
m.set(42, 1)
m.get(42)                      # => 1   （無ければ nil）
m.contains(42)                 # => true
m.set(42, 2)                   # 上書き。size() は不変
m.remove(42)                   # => true
m.keys()                       # => [Int32, ...]
for k, v in m { ... }          # (key, value) タプルを yield
```

容量を超える`add` / `set`は`CapacityError`です。キー/値型は固定スカラに限り、
等価はスカラのバイト比較です（`BoundedSet<Float32>`は`0.0`と`-0.0`を別物と
みなします）。フィールドまるごとの代入は`TypeError`なので、viewのメソッド経由で
変更します。view自体はバイトへの道筋しか持たないので、viewへの書き込み
（`m.note = 1`、`m[42] = 1`）は`TypeError`です。バイトはレコード内にあるので、
bufferとともにisolate間で共有されます。

#### Optional フィールド: `T?`

`@packable`フィールドにはoptionalスカラ`T?`も使えます。値または`nil`を持つ
スロットで、レイアウトは`[present:byte][T]`です。まるごと値として読み書きし、
presentバイトが0なら`nil`、そうでなければスカラです:

```culebra
# doctest: skip
@packable
class Node {
  id: Int32
  parent: Int32?  # 疎な「親なし」スロット
}

let n = SharedBuffer.new(100, Node)
n[0].parent  # => nil   （ゼロ値）
n[0].parent = 5
n[0].parent        # => 5
n[0].parent = nil  # クリア
n[0].parent ?? -1  # => -1
```

`0`は実値で`nil`とは別です。packableなのはスカラoptionalのみです（`T`は固定
スカラ）。主な用途は疎構造（id→optionalスロットの配列）で、tagged payloadは
packable enumと組み合わせます。

#### タグ付き共用体: `@packable enum`

`@packable` enumは固定のタグ付き共用体`[tag:i32][payload]`です。各variantの
スカラpayloadが最大のvariantに合わせた1つの領域を共有し、tagがどのvariantが
liveかを選びます。`@packable`クラスのフィールドにそのenum型を使えます。
component種別・メッセージ型など、共有レコード内の判別付きpayloadに使います:

```culebra
# doctest: skip — 大きなバッファを worker pool で回す
@packable
enum Shape {
  Circle(Float32),
  Rect(Float32, Float32),
  Point,
}

@packable
class Obj {
  id: Int32
  shape: Shape
}

let objs = SharedBuffer.new(100, Obj)
objs[0].shape = Shape.Rect(2.0, 3.0)  # variant 値を書く
match objs[0].shape {
  # 読み戻して match
  Rect(w, h) => w * h,
  Circle(r) => 3.14 * r * r,
  Point => 0.0,
}
```

variant payloadは全て固定スカラに限ります（非スカラpayloadはvariant位置で
`SyntaxError`）。そのenumのインスタンスでない値を書くと`TypeError`です。読み出しは
バイトからvariantインスタンスを再構築する（enum namespace不要）ので、あるisolateが
書いた値を別のisolateが共有buffer越しに読めます。

#### 生バイト: `Bytes<N>`

`@packable`フィールドには`Bytes<N>`も使えます。長さprefixなしで**ちょうど**`N`
バイトをインライン保持し、まるごとbyte `String`として読み書きします。ハッシュ・
UUID・固定長のバイト列用です:

```culebra
# doctest: skip
@packable
class Entry {
  id: Int32
  digest: Bytes<32>  # 例: SHA-256
}

let e = SharedBuffer.new(100, Entry)
e[0].digest = some_32_byte_string
e[0].digest  # => 32 バイト（バイナリ安全）
```

書き込む`String`は**ちょうど**`N`バイトでなければなりません（違えば`ValueError`）。
String以外は`TypeError`です。バイトはバイナリ安全で、埋め込みNULも保持します。
`BoundedString<N>`（長さprefix付きの可変長テキスト）と違い、`Bytes<N>`は固定長の
バイト列です。

#### ネストレコード: `@packable` クラスのフィールド

`@packable`クラスのフィールドに別の`@packable`クラスを使えます。そのレコードが
インラインで格納され、`outer.inner`がそのバイトへのviewを返すので、ネストした
フィールドへの代入はその場に書き込まれます:

```culebra
# doctest: skip
@packable
class Point {
  x: Float32
  y: Float32
}
@packable
class Line {
  id: Int32
  start: Point
  end: Point
}

let lines = SharedBuffer.new(100, Line)
lines[0].start.x = 1.0  # インライン Point のバイトに書く
lines[0].start.y = 2.0
lines[0].start.x               # => 1.0
lines[0].end = lines[0].start  # サブレコードまるごとコピー（memcpy）
```

ネストするクラスは、それを含むクラスより前に（`@packable`で）宣言する必要があります。
サブレコードまるごとの代入は**同じ**クラスの別レコードのバイトをコピーします（違えば
`TypeError`）。個別フィールドの設定はview経由（`outer.inner.field = v`）で行います。

#### バイト列としてのレコード: `String.pack`

`@packable`クラスは、二進のファイルや通信のメッセージの中のレコードを
表すのにも使える。[`String.pack` / `String.unpack`](language.ja.md#バイナリデータ-stringpack--stringunpack)
の`type`に渡すと、要素1つがレコード1件になる。フィールドは宣言した順に、
**詰め物を入れずに**並び、各スカラーは呼び出しの`endian:`の順序で書かれる
（指定しなければlittle）。これは上のSharedBufferの置き方とは別のものです。
SharedBufferはフィールドをCと同じ規則で整列させ、機械のバイト順のまま
置く（isolateの間で共有するメモリのため）。こちらはファイルに載る
バイト列のためのもので、ファイル形式で半端な位置にあるフィールドも、
その位置どおりに宣言すればよい。

| フィールド | バイト数 | 書くとき | 読むとき |
|---|---|---|---|
| `Int8` … `Int64`、`Byte`、`UInt16`、`UInt32` | 型の幅 | 型の範囲内の`Long`（範囲外は`ValueError`） | `Long` |
| `Float32`、`Float64` | 4、8 | `Float`か`Long`。`Float32`は`Math.f32`と同じ規則で丸める | `Float` |
| `Bool` | 1 | `1` / `0` | 0以外は`true` |
| `Bytes<N>` | `N` | ちょうど`N`バイトのString（違えば`ValueError`） | その`N`バイト |
| `BoundedString<N>` | `N` | `N`バイトまで。残りはNULで埋める（Cの`char[N]`。`N`を超えると`CapacityError`） | 最初のNULの手前まで |
| `FixedArray<T, N>` | `T`の幅 × `N` | 要素がちょうど`N`個の`Array`。各要素は上の`T`の規則で書く | `N`個の`Array` |

値を入れていない（`nil`の）`Bytes<N>`・`BoundedString<N>`・`FixedArray<T, N>`
フィールドは0のバイトとして書きます。それ以外の種類（`BoundedArray`、`BoundedSet`、
`BoundedMap`（個数が変わるものは固定長のレコードに収まりません）、optional、
enum、入れ子のレコード）にはバイト列の形がなく、そういうフィールドを持つ
クラスを渡すと`TypeError`になります。その部分はスカラーの
`String.unpack`で読むか、別のレコードに分けてください。`pack`にはそのクラスの
インスタンスを渡します（ほかの値は`TypeError`）。エラーのメッセージには
レコードの番号とフィールド名が入ります。`unpack`はレコードを**`new`を呼ばずに**
作ります。`@packable`のレコードの状態は宣言したフィールドがすべてで、
そのどれもがバイト列から埋まるからです。返るのはそのクラスの普通の
インスタンスで、メソッドも使え、後でフィールドに書くときの型の検査も
効きます。`String.pack_size(Class)`はレコード1件のバイト数で、ちょうど1件分
だけ読むときに使います:

```culebra
@packable
class Lump {
  offset: Int32
  size: Int32
  name: BoundedString<8>
}
let l = Lump()
l.offset = 12
l.size = 4096
l.name = "E1M1"
let bytes = String.pack(Lump, [l])
inspect(String.pack_size(Lump))  # => 16
inspect(bytes.slice(8, 16).bytes().collect())  # => [69, 49, 77, 49, 0, 0, 0, 0]
let back = String.unpack(Lump, bytes)[0]
inspect([back.offset, back.size, back.name])  # => [12, 4096, 'E1M1']
```

### Shared — 参照共有する immutable 値

`Shared.new(value)`は普通の値（オブジェクト・配列・タプル・セット・スカラの
任意のネスト）を**凍結**し、すべてのisolateがコピーなしで使える
**読み取り専用view**を返します。可変長の読み取り専用データ
（トークナイザ辞書、パース済み設定、検索インデックス）のためのレーンです。
channelレーンはタスクごとにコピーし、`SharedBuffer`は固定レイアウトを
要求します。凍結ツリーは1つで、読み手は何個でも持てます:

```culebra
# doctest: skip
let dict = Shared.new(JSON.parse(FS.read("vocab.json")))

let workers = [0, 1, 2, 3].map(|i| Isolate.spawn(fn () {
  dict["hello"]  # 全 isolate が同じ凍結ツリーを読む
}))
```

読みは普通のコレクションアクセスと同じです。`view.field`・`view[key]`・
`view[i]`・`view.size()`・`view.has(k)`・`view.keys()` / `view.values()`・
`for ... in view`が使えます（Object viewは`(key, value)`ペア、Array/Tuple/Set
viewは要素を返します）。スカラフィールドは読み手のheapに材料化され、
コンテナフィールドは別の共有viewとして返ります（コピーなし）。ローカルの
作業コピーが要る時は、`view.copy()`で普通の可変値へ深く材料化します。
`view[key]`と`view.has(key)`は、凍結したObjectと同じやり方でキーを
見つけます。そのObjectが持っていたキーならTupleも`nil`も引け、型をまたいで
一致することはありません。

viewは、凍結したコレクションと同じ答え方をする問い合わせを3つ持ちます。
Objectの`view.get(key, fallback)`とArrayの`view.get(i, fallback)`、Set
（要素をキーと同じやり方で探す）とArray・Tuple（要素を`==`で探す）の
`view.contains(x)`、Arrayの`view.index_of(x)`です。Arrayのviewは、Arrayの
`view.map(f)`と`view.filter(f)`も持ちます。どちらも普通のArrayを返し、
コンテナの要素はviewとして`f`に渡り、`filter`が残した要素もviewのままになります。
これら以外の列の操作には、viewのイテレータを使います。
`view.iter()`は全体をコピーせずに要素を1つずつ返すので、
`view.iter().map(f)`、`.sum()`などのイテレータのメソッドが、凍結した木を
直接読みます。

viewの`for`とviewのイテレータは、凍結した木を自分で保持します。途中でviewを
dropしても走査は終わりません。

view自身のメソッド名（`size`、`has`、`get`、`contains`、`index_of`、
`keys`、`values`、`copy`、`iter`、`map`、`filter`、`__drop__`）は、`view.name`でもパターンでも
そのメソッドとして読まれます。凍結したObjectが同じ名前のキーを持っていても、
そのキーは`view['name']`で読めます。`drop`はこの中に入りません。
`view.drop()`は、解放フックを持つほかの値と同じようにviewを解放します。
ただし凍結したObjectが自前の`drop`キーを持つときは、`view.drop`はその
キーを読みます（`view.__drop__()`なら、どちらの場合も解放します）。

viewの表示、`JSON.stringify(view)`、`TOML.stringify(view)`、展開
（`{...view}`と`[...view]`）は、凍結した値そのもの（`view.copy()`が返す
もの）を読みます。したがって展開の結果は奥まで普通の値になります。キーワードの
splatにはその展開を渡します（`f(**{...view})`）。`**view`そのものは
`TypeError`です。パターンはviewのキーを`view.name`と同じように読みます
（`let {port} = view`）。`==`はviewの中身を見ないので、`view.copy()`を
比べてください。dropしたviewは`[dropped Shared value]`と表示されます。

凍結できるのはisolateへ送れる値と同じで、Sendableなものは凍結できます。
これに加えて、次の2つは拒否されます。**関数**（`Shared`の値はデータのみ）と
**nativeハンドル**（channel・buffer・別の`Shared` view）は`SendError`です。
すべての書き込みは`ImmutableError`です。更新は構造上copy-on-writeで、
新しい値を作って再度`Shared.new`し、新しいviewを配ります。`view.drop()`
は参照を解放します（冪等）。ツリー本体はどこかの最後のviewがdropした時に
解放され、以降の読みは`ClosedError`です。

| | レーン | 共有 | 読み手ごとのコピー |
|---|---|---|---|
| 固定レイアウトレコード | `SharedBuffer` | read **+ write** | なし |
| 可変長・読み取り専用 | `Shared` | read | なし |
| 任意・可変 | channel | コピー | あり |

---

## 13. Matchers

テスト用 / 実行時不変条件チェック用のアサーションmatcher。全10
個のmatcherが`import`不要のグローバル名としてすべての環境に
bindされています。失敗時は`{kind: "AssertionError", message: ...}`
形のculebra Objectをthrowするので、`try/catch`で捕捉できます。

捕捉されなかった失敗は`assert_*`呼び出しの位置を報告します:

```
AssertionError: assert_eq failed:
  left:  foo
  right: bar
  at prog.cul:12:1
     12 | assert_eq(name, 'bar')
        | ^
```

`assert_throws`以外のmatcherは末尾に省略可能な`label`を取り、失敗
メッセージがそれを繰り返します。ラベルが役に立つのは、位置では2つの失敗を
区別できない場面です。呼び出し元に代わってassertするヘルパーは、どの
失敗も自分自身の同じ1行として報告するからです:

```culebra
let check = fn (got, want, label) {
  assert_eq(got, want, label)
}
check(1, 1, "first")   # pass
# ここで失敗すれば: assert_eq failed: second
```

`assert`キーワード / builtinは存在しません。用途ごとに専用matcher
を使います。productionの不変条件には`if`/`throw`を直接書きます:

```culebra
# doctest: skip
if !cond {
  throw {kind: "AssertionError", message: "invariant violated"}
}
```

### 真偽 matcher

* **`assert_true(x: Bool, label: String? = nil) -> Nil`** — `x`がtruthyならpass。失敗
  時は`assert_true failed:\n  value: {x}`。`x`は`Bool` / `Long` /
  `Float`のみで、それ以外は`TypeError`です。暗黙のtruthinessは無く、
  空文字列・空配列はfalsyではありません。
* **`assert_false(x: Bool, label: String? = nil) -> Nil`** — `assert_true`の逆。

### 比較 matcher

各比較matcherは**同名の演算子と同じdispatch**を行います。
`assert_eq(a, b)`は`a == b`と等価で、クラスインスタンスの
`__eq__` / `__lt__` / `__le__`が尊重されます。失敗messageは
`to_string`で両辺を表示します（ユーザ定義の`__str__`も尊重されます）。

* **`assert_eq(a, b, label: String? = nil) -> Nil`** — `a == b`。
* **`assert_ne(a, b, label: String? = nil) -> Nil`** — `a != b`。
* **`assert_lt(a, b, label: String? = nil) -> Nil`** — `a < b`。
* **`assert_le(a, b, label: String? = nil) -> Nil`** — `a <= b`。
* **`assert_gt(a, b, label: String? = nil) -> Nil`** — `a > b`。
* **`assert_ge(a, b, label: String? = nil) -> Nil`** — `a >= b`。

```culebra
assert_eq(1 + 1, 2)  # 成功時は無音

let r = try {
  assert_eq("foo", "bar")
  nil
} catch e {
  e
}
inspect(r.kind)  # => 'AssertionError'
inspect(r.message)
# => |
# 'assert_eq failed:
#   left:  foo
#   right: bar'
```

### `assert_throws(kind: String, f: Function, *, message: String? = nil) -> Any`

0引数`f()`を呼び、`kind`に一致する`kind`を持つエラーがthrow
されることを表明します。組み込みエラー（`ZeroDivisionError`, `TypeError`
等）は`e.kind`を持ち、ユーザの`throw {kind: "X", ...}`も同じように
照合します。`f`の引数数が0以外なら`ArityError`です。

throwされた値を返すので、テストはその先でエラーのどの部分でも確かめられます。
`message:`を渡すと、エラーの`message`がそれと完全に一致することも表明します。
`message`を持たない値（数値や、そのキーの無いObject）がthrowされた場合は
失敗です。`message`はキーワード専用で、他のmatcherの末尾の`label`とは
違います。

```culebra
assert_throws("ZeroDivisionError", fn () {
  let _ = 1 / 0
})
assert_throws("MyError", fn () {
  throw {kind: "MyError", message: "boom"}
})
assert_throws("ZeroDivisionError", || 1 / 0, message: "divide by 0 error")
let e = assert_throws("TypeError", || 'ab' * 3)
assert_true(e.message.contains("String"))
```

### `assert_close(a, b, tol: Float, label: String? = nil) -> Nil`

`|a - b| <= tol`ならpassします。`a` / `b` / `tol`のいずれかがNaNなら
**故意に失敗**します（素朴な`diff > tol`だとNaNがsilentlyにpassして
しまうため）。浮動小数の比較には`assert_eq`ではなくこちらを使ってください。

`a`と`b`が両方ともArrayなら、入れ子のArrayも含めて要素ごとに比べます。
長さが一致している必要があり、失敗したときは許容差を超えた最初の要素の
添字を示します（`at:   [1][0]`）。

```culebra
assert_close(3.14, 3.1415, 0.01)
assert_close([1.0, [2.0, 3.0]], [1.0, [2.0, 3.0000001]], 1e-6)
```

### 実装ノート

比較系・真偽系のmatcherはネイティブの組み込みで、`assert_throws`だけが
culebraソースで定義されlazy module機構でbindされます。どちらも
3 backend (VM / JIT / AOT) で同じ実装を共有します。matcher内部の`==` / `<`等の演算子dispatchは各
backendが既に実装している演算子dispatchそのもので、matcher専用
のdrift防止ロジックは不要です。

---

## 14. `Regex`

線形時間・grapheme単位の正規表現（エンジン: vendor化した [cpp-regexlib](https://github.com/yhirose/cpp-regexlib)）。パターンは
Unicodeの **extended grapheme cluster** 単位でマッチし、コードポイント単位では
ありません — `.`は1つのユーザー知覚文字を消費します（`/./`が`🇯🇵`に1要素として
マッチ）。マッチは**線形時間**（Thompson NFA / Pike VM + lazy DFA fast path）で、
そのためcatastrophic backtrackingは起きず、backreferenceもありません。
オフセットは**バイトオフセット**（Go流）で常にgrapheme境界上です。

`Regex`は **`Regex.compile`で一度コンパイルして再利用**します（コンパイル済み
プログラムが高コスト部分）。以降はメソッドで問い合わせます:

**パターンはシングルクォートのraw文字列で書きます**（`'\d+'`、`"\\d+"`ではなく）:
シングルクォートはエスケープ処理も`{...}`補間も行わないので`\d`や`{n}`がそのまま
通ります。アポストロフィを含むパターン（トークナイザの
`'s`/`'t`など）はバッククォートraw文字列`` `...` ``を使います（同じくrawで、
`'`・`"`・`{`も含められる）。フラグは`compile`に文字列で渡す
（`Regex.compile('hello', "i")`）か、パターン内にインライン: `(?i)`大文字小文字
無視、`(?m)`複数行、`(?s)` dotall。

定数パターンには [`re"..."`リテラル](language.ja.md#regex-リテラル)が
`Regex.compile(...)`の短縮形として使えます — `re'\d+'`や`re"hello"i`は
同じコンパイル済み`Regex`で、本体は常にraw、フラグは閉じクォートの直後。
リテラルは`${expr}`補間も使えます（Stringはエスケープ、`Regex`は合成
— 下記`Regex.interp`参照）。**全体**を実行時に組み立てるパターンは
`Regex.compile(...)`を直接使ってください。

パターンと対象文字列はどちらの文字列型（`String` / `StringView`）も受け付ける
ので、`String.split` / `.slice`が返す`StringView`をそのまま渡せます:
`Regex.compile('\d+').find_all(line.slice(0, 80))`。

| コンストラクタ / 静的 | 結果 |
| --- | --- |
| `Regex.compile(pattern)` | `Regex` — コンパイル（再利用）。不正パターンは送出 |
| `Regex.compile(pattern, flags)` | `Regex` — `flags`は`"i"` / `"m"` / `"s"`の文字列 |
| `Regex.escape(s)` | `String` — メタ文字を全てバックスラッシュエスケープし`s`をリテラル一致に |
| `Regex.interp(x)` | `String` — `re"...${x}..."`用の合成ヘルパ: `Regex` → `(?:src)`、それ以外 → エスケープしてリテラル一致 |

その場限りの利用には、下のnamespaceメソッドがパターンを直接受け取るので、
`compile`を書かずに済みます。エンジンがパターンをキャッシュするため、one-shot形でも
再コンパイルのコストはかかりません。1つのパターンを多数の入力に再利用するなら
`Regex.compile(pattern)`を使います。フラグはインライン（`(?i)` / `(?m)` / `(?s)`）で指定します。

| one-shot | 等価 |
| --- | --- |
| `Regex.find(pattern, s)` | `Regex.compile(pattern).find(s)` — `Match`または`nil` |
| `Regex.match(pattern, s)` | 先頭アンカーのマッチ |
| `Regex.find_all(pattern, s)` | `[Match]` |
| `Regex.test(pattern, s)` | `Bool` |
| `Regex.split(pattern, s)` | `[String]` |
| `Regex.replace_all(pattern, s, repl)` | `String` — テンプレートまたは`fn (Match) -> String`のrepl、全マッチ置換 |
| `Regex.replace_first(pattern, s, repl)` | `String` — replは同じ、最左マッチのみ置換 |

```culebra
inspect(Regex.find('(\d+)', "ab12")[1])                 # => '12'
inspect(Regex.test('(?i)hello', "HELLO"))               # => true
inspect(Regex.replace_all('[;；]', "a;b；c", "、"))  # => 'a、b、c'
# ミスは nil なので `?.` / `??` と合成できます:
inspect(Regex.find('x', "y")?.value ?? "none")  # => 'none'
```

| メソッド | 結果 |
| --- | --- |
| `re.test(s)` | `Bool` — `s`のどこかにマッチするか |
| `re.find(s)` | `Match`または`nil` — 最左マッチ |
| `re.match(s)` | `Match`または`nil` — 先頭anchoredマッチ |
| `re.find_all(s)` | `[Match]` — 全ての非重複マッチ |
| `re.find_all_str(s)` | `[String]` — マッチ文字列のみ（`Match`を作らない。match-denseで約12倍速） |
| `re.find_all_index(s)` | `[Long]` — flatなバイトspan `[s0, e0, s1, e1, …]`（位置のみ・確保は配列1個） |
| `re.count(s)` | `Long` — 非重複マッチ数（オブジェクト確保なし） |
| `re.find_iter(s)` | `Iterator<Match>` — 遅延。途中終了可（`.take(n)`） |
| `re.replace_all(s, repl)` | `String` — `repl`はテンプレート（`$1` / `$<name>` / `$$`）**または** `fn (Match) -> String`、全マッチ置換 |
| `re.replace_first(s, repl)` | `String` — `repl`の文法は同じ、最左マッチのみ置換。マッチなしなら`s`をそのまま返す |
| `re.split(s)` | `[String]` — マッチで`s`を分割 |

**bulk APIの選び方。** `find_all`はマッチごとに完全な`Match`
オブジェクト（テキスト・span・`groups`・`named`）を構築します。match-dense
な入力では、マッチングそのものより**このオブジェクト構築が支配的**になり、
エンジンの生スキャンの数十倍のコストになります。マッチごとのcaptureが不要なら
leanな変種を使ってください。個数だけなら`count`、byte spanなら`find_all_index`、
マッチ文字列なら`find_all_str`、途中で止めるなら`find_iter`です。
`groups`/`named`をマッチごとに実際に使うときだけ`find_all`を使います。

`Match`はデータオブジェクト（`nil`はマッチなし）:

| フィールド | 意味 |
| --- | --- |
| `m.value` | マッチ全体の文字列（`String`） |
| `m.start`, `m.end` | バイトオフセット |
| `m.groups` | `[Group \| nil]`; `groups[0]`はマッチ全体 |
| `m.named` | `{name: Group}` — 名前付きキャプチャ |

添字はキャプチャ専用アクセサです。`m[i]`は位置グループ`i`の文字列（`m[0]`は
マッチ全体、負数は配列同様にラップ）、`m["name"]`は名前付きグループの文字列を返します。
ミス（範囲外・未マッチの省略可能グループ・無い名前）はすべて`nil`なので`?? ""`と
合成できます。添字はキャプチャだけに届きレコードのフィールドには届かないため、マッチ全体は
`m.value`か`m[0]`で読みます（`m["value"]`ではありません）。spanが要る時はdotフィールド
（`m.groups[i].start`）を使います。

`Group`は`.value` / `.start` / `.end`を持ちます。不正なパターンは`RegexError`を送出。

```culebra
let d = Regex.compile('\d+')
inspect(d.test("abc 123"))                                 # => true
inspect(Regex.compile('\w+').find("  hello world").value)  # => 'hello'
inspect(d.find("no digits"))                               # => nil
inspect(d.find_all("a1 b22 c333").size())                  # => 3
```

キャプチャは位置（`m[1]`）でも名前（`m["year"]`）でも取れます。`m[0]`は
マッチ全体、ミスは`nil`。`m.groups` / `m.named`の`Group`オブジェクトは
文字列に加えてspanも持ちます:

```culebra
let m = Regex.compile('(?<year>\d{4})-(\d{2})').find("2026-05")
inspect(m[1])                   # => '2026'
inspect(m["year"])              # => '2026'
inspect(m[0])                   # => '2026-05'
inspect(m[9] ?? "none")         # => 'none'
inspect(m.groups[1].value)      # => '2026'
inspect(m.named["year"].value)  # => '2026'
```

置換と分割 — 置換文字列は`$n`テンプレートか、`Match`を受け取る関数です。
`replace_all`は全マッチを置換し、`replace_first`は最左マッチだけを置換して
残りはそのまま残します（マッチが無ければ`s`をそのまま返すno-op）:

```culebra
let d = Regex.compile('\d+')
inspect(d.replace_all("a1 b22 c333", "#"))                         # => 'a# b# c#'
inspect(d.replace_first("a1 b22 c333", "#"))                       # => 'a# b22 c333'
inspect(Regex.compile('(\w+)@(\w+)').replace_all("x@y", '$2.$1'))  # => 'y.x'
inspect(d.replace_all("a1 b22", fn (m) {
  "<{m.value}>"
}))                                                       # => 'a<1> b<22>'
inspect(Regex.compile('\s+').split("the quick  brown"))   # => ['the', 'quick', 'brown']
inspect(Regex.compile('hello', "i").test("HELLO world"))  # => true
```

`find_iter`は遅延なので走査を途中で止められます。
`for m in d.find_iter(s) { break }`はbreakしたマッチより先には進みません:

```culebra
let d = Regex.compile('\d+')
inspect(d.find_iter("1 2 3").take(2).collect().size())  # => 2
inspect(Regex.escape("a.b(c)"))                         # => 'a\.b\(c\)'
```

対応構文（literal / `.` / 文字クラス / `* + ? {n,m}` greedy・lazy / `|` /
キャプチャ・名前付きグループ / `\d \w \s \b` / lookahead / 可変長lookbehind /
`\p{…}` Unicodeプロパティ）とマッチモデル・資源上限は、vendor化したエンジン
[cpp-regexlib](https://github.com/yhirose/cpp-regexlib)に記載しています。`\p{…}`に
書けるのはGeneral_Categoryのすべての値とグループ（`\p{L}`、`\p{Mn}`、`\p{Sc}`…、
長い名前の`\p{Letter}`も）、`\p{White_Space}`、そして`is_alpha()`と同じ集合の
`\p{Alphabetic}`です。それ以外の名前はパターンのコンパイル時にエラーになります。

---

## 15. `Http`

同期HTTP/HTTPSクライアント（エンジン: vendorの`cpp-httplib` + OpenSSLを
静的リンク）。各呼び出しはレスポンスが返るまで **blocking** で、async/awaitは
ありません。この名前空間は提供側も兼ねていて、後述の`Http.server()`が
ルーティング・静的ファイル・WebSocketを担い、`events:`引数（`GET`用の短縮形が
`Http.sse`）と`Http.ws`がクライアントとして2つのストリーミングプロトコルを話します。
`https://` URLではTLSが自動で有効になり、サーバ証明書の検証には
システムの信頼ストア（macOSはkeychain、LinuxはプラットフォームのCAバンドル）
を使います。`gzip` / `deflate`のレスポンスは透過的に展開され、`body`は常に
デコード済みの内容です。

各メソッドは **レスポンスObject** を返し、例外を投げるのは *トランスポート* 失敗の
ときだけです:

| フィールド | 型 | 意味 |
|---|---|---|
| `status` | `Long` | HTTPステータスコード（`200`、`404` …） |
| `ok` | `Bool` | `status`が`[200, 300)`の範囲なら`true` |
| `reason` | `String` | ステータス文言（`"OK"`、`"Not Found"` …） |
| `body` | `String` | レスポンスボディ（生バイト列） |
| `headers` | `Object` | レスポンスヘッダ（名前→値、String→String）。同じ名前（大文字小文字を区別しない）が複数回届いたときは1つのエントリで、値は届いた順に`", "`でつなぐ |
| `header_pairs` | `Array` | すべてのレスポンスヘッダを`[名前, 値]`の組にして、届いた順に並べた配列。繰り返しも含む。`, `でつなぐと表せない`Set-Cookie`にはこちらを使う |
| `json()` | `Any` | `body`をJSONとしてパース（`JSON.parse(r.body)`の糖衣） |

**4xx/5xxは通常の結果**（`ok: false`）でありエラーではありません — `status` /
`ok`で分岐してください。**トランスポート失敗**（DNS・接続拒否・TLSハンドシェイク・
タイムアウト）は`HttpError`を投げます。スキーム/ホストの無い不正なURLも
`HttpError`、不正な`headers`値は`TypeError`を投げます。

| メソッド | 結果 |
| --- | --- |
| `Http.get(url, headers=nil, timeout=0, follow_redirects=true)` | レスポンスObject |
| `Http.delete(url, headers=nil, timeout=0, follow_redirects=true)` | レスポンスObject |
| `Http.head(url, headers=nil, timeout=0, follow_redirects=true)` | レスポンスObject |
| `Http.post(url, body="", content_type="text/plain", headers=nil, timeout=0, follow_redirects=true)` | レスポンスObject |
| `Http.put(url, body="", content_type="text/plain", headers=nil, timeout=0, follow_redirects=true)` | レスポンスObject |
| `Http.request(method, url, body="", content_type="text/plain", headers=nil, timeout=0, follow_redirects=true)` | レスポンスObject — 任意のメソッド（PATCH、OPTIONS …）を書いたとおりに送る。メソッドはHTTPのtoken（英数字と``!#$%&'*+-.^_`\|~``）で、それ以外 — 空白・CR/LF・空文字 — は送る前にその値を示す`ValueError` |
| `Http.sse(url, on_event, headers=nil, timeout=0, follow_redirects=true)` | レスポンスObject — `GET`を開いてServer-Sent Eventsを`on_event`にストリーム（後述） |
| `Http.client(base_url, headers=nil, timeout=0, follow_redirects=true)` | 永続クライアントハンドル（ベースURL + デフォルトヘッダ + 接続再利用、後述） |
| `Http.server()` | HTTPサーバハンドル（ルート + `static` + `ws`を登録して`listen`、後述） |
| `Http.ws(url)` | WebSocketクライアント接続。ハンドル（`send`/`receive`/`for`/`close`/`is_open`）を返す（後述） |

キーワード引数（全メソッド共通）:

- `headers: Object` — リクエストヘッダ。値がすべて`String`の`Object`。
  非`String`値は`TypeError`（デフォルト: なし）。
- `params: Object` — クエリ文字列パラメータ。`String`値の`Object`で、URLに
  percent-encodeして付与（`?k=v&…`、URLに既存のクエリがあれば保持）。非`String`
  値は`TypeError`（デフォルト: なし）。
- `timeout: Long` — connect / read / writeの各フェーズのタイムアウト（**秒**）。
  `0`はライブラリのデフォルト（デフォルト: `0`）。
- `follow_redirects: Bool` — `3xx`の`Location`を追跡する（デフォルト: `true`）。
- `into: String | Function` — レスポンスボディをバッファせずsinkへストリーム
  する（下記ストリーミング参照。デフォルト: `nil`＝`body`にバッファ）。
- `events: Function` — レスポンスボディをServer-Sent Eventsとして読み、
  イベントごとにこの関数を呼ぶ（下記イベントストリーム参照。デフォルト: `nil`）。
  `into` / `events`は最大1つ（両方指定は`TypeError`）。
- `json: Any`（`post` / `put` / `request`のみ）— 値をJSONにシリアライズし、
  `Content-Type: application/json`でボディとして送信。
- `form: Object`（`post` / `put` / `request`のみ）— `String`値の`Object`を
  `application/x-www-form-urlencoded`ボディとして送信（percent-encode）。
- `files: Object`（`post` / `put` / `request`のみ）— `multipart/form-data`ボディ
  （テキストフィールド＋ファイルpart、ストリーミング対応）を送信。下記Multipart参照。
  `body` / `json` / `form` / `files`は最大1つ（複数指定は`TypeError`）。
- `body: String | Function` / `content_type: String`（`post` / `put` /
  `request`のみ）— リクエストボディとその`Content-Type`（bodyが非空で、かつ
  `headers`で明示的な`Content-Type`が指定されていない場合のみ付与）。`String`
  は全体を送信、`Function`は **producer** としてchunkedストリーム（下記参照）。

```culebra
# doctest: skip
let r = Http.get("https://api.example.com/users", params: {page: "2"})
if r.ok {
  let users = r.json()  # レスポンスボディを JSON としてパース
  IO.inspect(users.size().to_string())
} else {
  IO.inspect("request failed: {r.status}")
}

# ヘッダとタイムアウトを指定して JSON を POST（`json:` が serialize + Content-Type 設定）。
let resp = Http.post(
  "https://api.example.com/users",
  json: {name: "alice"},
  headers: {Authorization: "Bearer " + token},
  timeout: 30,
)
assert_true(resp.ok)

# トランスポート失敗は throw するが、404 は throw しない。
let missing = Http.get("https://api.example.com/nope")
assert_eq(missing.ok, false)  # 404 は通常の結果
assert_eq(missing.status, 404)
```

`get`/`post`等はボディ全体を単一の`String`（メモリに読み込み）で返すので、
JSON APIでは [`JSON.parse`](#9-json) と組み合わせます。

**ストリーミング（ダウンロード）— `into:`引数。** メモリに載らない大きな
レスポンスは、`into:`を渡してバッファせずsinkへストリームします。任意のメソッドで
使え、返る`body`は空になります（バイトはsinkへ流れる）。`into:`が受ける型:

* **`String`** — ファイルパス。ボディをそのファイルへ直接書き出します。
* **`Function`** — `|chunk|`クロージャ。到着した各chunkで呼ばれます。コールバックは
  呼び出しスレッド上で実行されるので捕捉した状態を自由に読み書きでき、throwすれば
  転送は中断されエラーが伝播します。

```culebra
# doctest: skip
Http.get("https://example.com/big.tar.gz", into: "big.tar.gz")  # → ファイル

mut bytes = 0
Http.get(
  "https://example.com/big.csv",
  into: fn (chunk) { bytes += chunk.size() },
)

# 任意のメソッド。例: レスポンスがストリームで返る POST:
Http.post(
  "https://example.com/query",
  body: q,
  into: fn (chunk) { handle(chunk) },
)
```

**イベントストリーム — `events:`引数。** `events:`に`Function`を渡すと、
レスポンスボディを
[Server-Sent Events](https://developer.mozilla.org/docs/Web/API/Server-sent_events)
（`text/event-stream`）として読みます。呼び出しはストリームが続く間blockingで、
イベントが届くたびに関数を1回ずつ呼び、サーバが閉じた後にレスポンスObjectを返します。
任意のメソッドと`Http.client`のハンドルで使えるので、回答をストリームで返す`POST`
（ストリーミングするLLM APIの形）も`GET`と同じように読めます:

```culebra
# doctest: skip
let on_event = fn (e) {
  IO.print(JSON.parse(e.data).text) if e.event == "delta"
}
let res = Http.post(
  "https://api.example/v1/chat",
  json: {model: model, messages: messages, stream: true},
  headers: {Authorization: "Bearer " + key},
  events: on_event,
)
IO.println(res.body) unless res.ok
```

各イベントは3つのStringフィールドを持つObjectです:

| フィールド | 意味 |
|---------|---------|
| `event` | `event:`タイプ。サーバが送らない場合は`"message"` |
| `data`  | `data:`ペイロード。複数の`data:`行は`\n`で連結 |
| `id`    | 最後に見た`id:`フィールド。無ければ`""` |

イベントとして読むのはイベントストリームだけ、つまり`Content-Type`が
`text/event-stream`の`2xx`応答だけです。比べるときは大文字小文字と`charset`などの
パラメータを無視します。それ以外はストリームではないので、関数は呼ばれず、ボディは
`body`に残ります。サーバが説明するエラー（レート制限、不正なリクエストなど）も、
ストリーム以外で答えた`2xx`も読めます。後者は`ok`がtrueのままなので、イベントが
必要な呼び出し側は1つでも届いたかを確かめます。ストリームのときは`into:`と同じく
`body`は空です。

リクエスト自身の`headers`が`Accept`を設定しない限り`Accept: text/event-stream`を
送ります。コメント行（`: ...`）と`retry:`フィールドは無視し、チャンク境界が
どこに落ちても（行の途中でも、文字の途中でも）イベントは分かれません。関数は
呼び出しスレッド上で実行され（捕捉した状態を書き換えてよい）、returnでその
イベントの処理を終え、throwするとストリームを中断してエラーを伝播します。
トランスポート失敗は`HttpError`です。

**ストリーミング（アップロード）。** 対称に、`body:`（`post` / `put` /
`request`）へ`Function`を渡すとリクエストボディをchunkedでストリームします
（大きなアップロードもメモリに全部載せない）。producerは繰り返し呼ばれ、次の
chunk `String`を返し、`nil`でストリーム終端を示します:

```culebra
# doctest: skip
let f = File.open("big.bin")
Http.post(
  url,
  body: fn () {
  let chunk = f.read(65536)
  !chunk.empty() ? chunk : nil  # nil で終端
},
  content_type: "application/octet-stream",
)
```

producerは呼び出しスレッド上で実行され（捕捉状態をmutableに扱える）、throwすれば
アップロードは中断されエラーが伝播します。`String`/`nil`以外を返すと`TypeError`。

**Multipartアップロード — `files:`引数。** `files:`（`post` / `put` /
`request`）を渡すと`multipart/form-data`ボディを送信します（boundary付きの
`Content-Type`は自動設定）。`files:`は各エントリが1つのpartとなる`Object`で、
キーがフィールド名です。partの値は:

* **`String`** — 素のテキストフィールド。
* **`Object`** — ボディソースを正確に1つ持つ: `content:`（メモリ上の`String`）/
  `path:`（`String`のファイルパス、ディスクからストリーム）/ `stream:`（producer
  `Function`、ストリーム）。加えて任意の`filename:` / `content_type:`。`path:`の
  partは`filename`をファイルのベース名で既定化します。
* **`Array`** — 上記いずれかの配列。同一フィールド名で複数partを送る（例: 1つの
  `photos`フィールドに複数ファイル）。

`path:` / `stream:`のpartはchunkedでストリームされるので、大きなファイルや
生成に時間がかかるpartもメモリに全部載せません。`stream:` producerはストリーミング
`body:`と同じ規約（次のchunk `String`を返し、`nil`でpart終端）です。

```culebra
# doctest: skip
# テキストフィールド + メモリ上のファイル part
Http.post(
  url,
  files: {
  title: "My report",
  doc:   { content: "a,b,c\n1,2,3\n", filename: "data.csv", content_type: "text/csv" },
},
)

# 大きなファイルをディスクから直接ストリーム（全体をバッファしない）
Http.post(
  url,
  files: { clip: { path: "/movies/big.mp4", content_type: "video/mp4" } },
)

# 生成に時間がかかる part を producer からストリーム
mut row = 0
Http.post(
  url,
  files: {
  export: { filename: "rows.csv", content_type: "text/csv", stream: fn () {
    row += 1
    row <= 1000 ? "{row},{compute(row)}\n" : nil
  } },
},
)

# Array で同一フィールド名に複数 part
Http.post(
  url,
  files: {
  caption: "trip",
  photos:  [ { path: "./1.jpg" }, { path: "./2.jpg" } ],
},
)
```

partの値が`String` / `Object` / `Array`以外、`Object`が`content` / `path` /
`stream`を正確に1つ持たない、`content` / `path`が非`String`、`stream`が非
`Function`、はいずれも`TypeError`。開けない`path`は`IOError`です。

### `Http.sse(url, on_event, headers=nil, timeout=0, follow_redirects=true) -> Object`

ブラウザの`EventSource`と同じく`GET`でServer-Sent Eventsのストリームを開き、
イベントごとに`on_event`を呼びます。`Http.get(url, events: on_event)`と同じで、
イベントのフィールド、ストリームとして読む応答、`Accept`ヘッダ、エラーの扱いは
上記の`events:`引数のとおりです。

```culebra
# doctest: skip
Http.sse("https://api.example/v1/events", fn (e) {
  if e.event == "progress" {
    IO.println("{e.id}: {e.data}")
  }
})
```

### `Http.client(base_url, headers=nil, timeout=0, follow_redirects=true) -> Object`

**1本のkeep-alive接続を再利用**し、**ベースURL** と**デフォルトヘッダ**を保持する
永続クライアント。同じAPIを何度も叩く時に、ホスト・認証ヘッダの繰り返しと毎回の
TLSハンドシェイクを避けられます。返り値は`get` / `post` / `put` / `delete` /
`head` / `request`（フリーの`Http.*`と同じkwarg。ただし第1引数は`base_url`に
連結されるパス）と`close`を持つハンドルです。

| 引数 | 意味 |
|---|---|
| `base_url` | スキーム + ホスト（+ 任意のパス接頭辞）。例: `https://api.example.com/v1` |
| `headers` | 各リクエストの下に敷くデフォルトヘッダ（キー単位でリクエスト側が優先） |
| `timeout` / `follow_redirects` | 接続レベルの既定（リクエストごとではない） |

```culebra
# doctest: skip
let api = Http.client(
  "https://api.example.com/v1",
  headers: {Authorization: "Bearer " + token},
  timeout: 30,
)

let me = api.get("/me").json()             # → GET https://api.example.com/v1/me
let user = api.get("/users/42").json()     # 同じ接続を再利用
api.post("/users", json: {name: "alice"})  # Authorization ヘッダが付く

api.get("/items", headers: {"Idempotency-Key": k})  # 既定の上にマージ
api.close()                                         # 接続を解放
```

リクエストメソッドの第1引数はパスです（`request`ではメソッドの次の第2引数で、そのメソッドは
`Http.request`と同じ規則で検査されます）。先頭スラッシュor素の相対パスは`base_url`に
連結され（`/me` → `…/v1/me`）、スキーム付きの絶対URLは`base_url`を無視しますが
デフォルトヘッダは付きます。リクエストごとの`headers`はクライアント既定の上に
マージされます（同名キーは上書き）。`close()`で接続を解放します（スコープを抜けた
クライアントはGCも閉じるので明示`close`は任意）。`close`後のリクエストは
`HttpError`。リクエスト自身のコールバック（`body:`、multipartのpartの`stream:`、
`into:`、`events:`）は、そのリクエストが使っているクライアントを閉じられず、パスで
別のリクエストも出せません（接続がリクエストの途中のため）。どちらも`ValueError`に
なります。絶対URLのリクエストは接続を使わないので、そこでも出せます。
ハンドルはnon-sendable（1接続・1スレッド）なので、ファンアウトするならisolateごとに
クライアントを作ります。

**並列・レースリクエスト**はHTTP専用APIを使わず、汎用の [`Parallel`](#12-isolate)
コンビネータを`Http.get`に適用します — JSの`Promise.all`/`race`やElixirの
`Task.async_stream`と同じ形です:

```culebra
# doctest: skip
let urls = ["https://api.example/a", "https://api.example/b"]
Parallel.map(urls, |u| Http.get(u).body)     # all、入力順（fail-fast）
Parallel.map_settled(urls, |u| Http.get(u))  # allSettled: [{ok, value, error}, ...]
Parallel.race(urls, |u| Http.get(u))         # 最速成功が勝ち、残りはキャンセル
```

TLSは現在OpenSSLを静的リンクしていますが、将来BoringSSLへ切り替えてもビルド設定
のみの変更で、このAPIには影響しません（BoringSSLはホスト名検証がより厳格なので、
現在通るCNのみの証明書のサーバは拒否される可能性があります）。

### `Http.server() -> Object`

HTTPサーバです。`get`/`post`/`put`/`delete`/`patch`/`options`でルートを登録し、
`static`でファイルを配信し、`listen`で接続を受け付けます。各ハンドラは
`fn(req) -> response`クロージャです。サーバはハンドルで、表示は`[Http.server]`
（`close()`後は`[closed Http.server]`）、フィールドを持たず、Sendableではありません。

```culebra
# doctest: skip
let srv = Http.server()
srv.get("/", fn (req) {
  "Hello, world!"
})
srv.get("/users/:id", fn (req) {
  "user " + req.params["id"]
})
srv.post("/echo", fn (req) {
  req.body
})
srv.get("/json", fn (req) {
  {
    status: 201,
    body: '{"ok":true}',
    content_type: "application/json",
    headers: {"X-Trace": req.headers.get("X-Request-Id", "")},
  }
})
srv.static("/assets", "./public")
srv.listen(8080)  # ブロックする。Ctrl+C で停止
```

| メソッド | 効果 |
| --- | --- |
| `srv.get/post/put/delete/patch/options(pattern, handler)` | そのメソッドとルート`pattern`に`handler`（`fn(req)->response`）を登録。サーバを返す（チェーン可） |
| `srv.static(mount, dir)` | URLプレフィックス`mount`で静的ファイルを配信。`dir`はStringパス（ディスク上のディレクトリをライブ配信）または任意の`Dir`。`Dir.embedded(...)`はAOTではバイナリに焼き込まれる（[Dirを配信する](#dirを配信する) 参照） |
| `sink.write(chunk)` | （`stream:`クロージャ内）1チャンクを送出。クライアント切断時は`false`を返す |
| `srv.bind(port, host="0.0.0.0") -> Long` | listenソケットを開き、実際に取れたポートを返す。`port=0`はOS任せのephemeral port。0〜65535の外の`port`は`ValueError`（`listen` / `listen_async`も同じ）。1回だけ、かつ配信開始後は不可 |
| `srv.serve(workers=0)` | バインド済みソケットでacceptループを回す（中断まで呼び出しスレッドをブロック）。ハンドラはacceptループでなくworkerプールで動くので、遅いハンドラが新規接続の受付を止めない — ハンドラは **Sendable** 必須。`workers=0`（既定）はCPU連動のプールサイズ、正の数で固定 |
| `srv.serve_async(workers=0)` | 同上を背後プールで行い即return。停止は`stop()` |
| `srv.listen(port, host="0.0.0.0", workers=0)` | `bind` + `serve`を1回で。停止するまで返らない |
| `srv.listen_async(port, host="0.0.0.0", workers=0) -> Long` | `bind` + `serve_async`。バインドしたポートを返す |
| `srv.stop()` | 背後（`listen_async`）サーバを停止しスレッドをjoin（別スレッドからも呼べる） |
| `srv.close()` | 配信を停止しサーバを解放（スコープを抜けたサーバはGCも閉じる） |

**リクエスト`req`** は`method`・`path`・`body`（String）と、`headers`・`query`
（解析済みクエリ文字列）・`params`（マッチしたルートのパスパラメータ。例: `:id` →
`req.params["id"]`）をStringのObjectとして持つオブジェクトです（Express流の
名前）。存在しないキーはドット参照（`req.query.page`）なら`nil`ですが、
添字（`req.headers["X-Id"]`）は`KeyError`を投げ、サーバは`500`で応えます。
無いかもしれないヘッダやパラメータは`.get(name, default)`で読みます
（ハイフンを含むヘッダ名はドット参照できません）。

**ハンドラの戻り値**がレスポンスになります:

- `String` → `200`・`text/plain`・その文字列をbodyに;
- `Object` `{status?, body?, headers?, content_type?}` → 全制御（省略時は`200` /
  `""` / `text/plain`）。`headers`はStringのObject。名前はHTTPのtoken、値は制御文字を
  含まない文字列である必要があり、いずれかに違反するとそれを示す`ValueError`が送信前に
  送出されます（例外を投げた場合と同じ`500`になります）;
- `stream:`フィールドにFunctionを持つ`Object` → chunked（ストリーミング）応答（後述）;
- `nil` → `200`・空body。

ハンドラが例外を投げると、その文面をbodyとする`500`になります。値を投げた
場合は、`message`が空でないStringのObjectならその`message`、それ以外は
未catchの`throw`が表示するのと同じ形（`__str__`は使われません）がbodyに
なります。未マッチのルートは`404`です。

**ストリーミング応答（SSE / chunked）。** body全体をバッファせず逐次送出するには、
`stream`フィールドが`fn(sink)`クロージャのObjectを返します。bodyはchunkedで
送られ、`status`・`content_type`・`headers`は通常どおり適用されます（`body`と
`stream`の併用は`TypeError`）。クロージャは`sink`ハンドルで呼ばれ、
`sink.write(chunk)`が1チャンクを送出し、クライアントが切断していれば`false`を
返します（長いループはそこで止められる）:

```culebra
# doctest: skip
srv.get("/events", fn (req) {
  {content_type: "text/event-stream", headers: {"Cache-Control": "no-cache"}, stream: fn (sink) {
    for i in 0..10 {
      sink.write("data: " + i.to_string() + "\n\n")
    }
  }}
})
```

streamクロージャはworkerスレッド上で実行されるため、`workers: 1`では長寿命の
ストリームが単一スレッドを占有します（並行ストリームには`workers: N`）。ストリーム
途中の例外は接続を中断します（status行は送出済みなので`500`にはできません）。
途中で処理したい場合はbodyを`try`で囲みます。

**WebSocket — `srv.ws(pattern, fn(req, ws))`。** WebSocketルートを登録します。
ハンドラはその接続の間ずっと動く長寿命ループで、戻るまでworkerを1本占有します。
`ws`ハンドルでメッセージを読み書きします:

| メソッド | 効果 |
| --- | --- |
| `for msg in ws { … }` | 受信メッセージ（各`String`）を反復。peerのcloseで終了 |
| `ws.receive()` | 次の受信メッセージ（`String`）。peerがcloseすると`nil` |
| `ws.try_receive()` | ブロックせずに1件取る。`Message(String)`・`Empty`・`Closed`のいずれか（`set_timeout`が要る。下記参照） |
| `ws.send(msg)` | テキストメッセージを送信。peer切断時は`false` |
| `ws.set_timeout(ms)` | 読み取りが`Empty`を返すまでの待ち時間。`0`は無期限 |
| `ws.close()` | 接続を閉じる |
| `ws.is_open()` | 接続がまだ開いているか |

```culebra
# doctest: skip
srv.ws("/echo", fn (req, ws) {
  for msg in ws {
    ws.send(msg)
  }
})
srv.ws("/chat", fn (req, ws) {
  while true {
    let m = ws.receive()
    if m == nil {
      break
    }  # peer が close
    ws.send(req.path + ": " + m)
  }
})
```

WebSocket接続はその寿命の間workerを占有するので、`workers: N`が同時WebSocket
接続数になります（`workers: 1`では1接続がサーバをブロック）。culebraから接続するには
[`Http.ws`](#httpwsurl---object) を使います。サーバはリクエスト/レスポンス・
ルートパラメータ・静的ファイル・ストリーミング・WebSocketをカバーします。

**並行性。** ハンドラは常にworkerスレッドのプールで動き（acceptループでは動かない）、
遅いハンドラが新規接続の受付を止めず、複数接続を並列に開くブラウザも直列化されません。
`workers`はプールサイズ:

- `workers: 0`（既定）— CPU連動のプール（最小4・最大8）。ブラウザはページ読み込みで
  複数接続を開き各keep-alive接続がworkerを短時間占有するため最小4、各workerは専用
  ランタイムを持つため上限あり。
- `workers: N` — N固定のプール。リクエストは**真の並列**で処理されます:
  あいだにグローバルなインタプリタロックは挟まりません。

workerは一度に1つの接続を受け持ち、keep-aliveの接続はリクエストの合間も、
クライアントが閉じるかkeep-aliveのタイムアウト（5秒）まで何も来ないままになるまで
そのworkerを占めます。そのため`workers: 1`では、開いたままの永続クライアント
（[`Http.client`](#httpclientbase_url-headersnil-timeout0-follow_redirectstrue---object)）が
ただ1つのworkerを占め、ほかの接続からのリクエストはそのクライアントが閉じられる
（`client.close()`）かタイムアウトするまで待ちます。リクエストをその1つの
クライアントから送るか、workerを増やしてください。

各workerは専用ランタイムを持つため、ハンドラは**Sendable**でなければなりません（可変変数や
非Sendableな値はキャプチャできません）。workerはサーバーのハンドラ全部を1つのメッセージで
受け取るため、ルートどうしはキャプチャしたもののworker内のコピーを共有します。巨大なread-onlyデータは [`Shared.new`](#12-isolate) で
共有し（全workerで1コピー）、workerごとの資源（DB接続）はハンドラ内で開きます。非Sendableな
ハンドラは`listen`時に`SendError`になり、該当ルートが示されます。可変状態を持ちたいなら
`Shared`/channel/hubに寄せます（`Isolate`と同じ規則）。

```culebra
# doctest: skip
let model = Shared.new(load_weights())  # read-only 1 コピーを全 worker で共有
let srv = Http.server()
srv.post("/predict", fn (req) {
  infer(model, req.body)
})
srv.listen(8080, workers: 8)  # 8 ハンドラが並列実行
```

**バックグラウンドサーバ — `listen_async` + `stop`。** メインスレッドが別作業を
する間（GUIの背後など）配信するには`listen_async`を使います。背後スレッドで配信して
すぐに戻り、`stop()`で停止します（別スレッドからも呼べます）。サーバはハンドルを保持している
間だけ動くので、配信し続けたい間は`srv`を参照し続けてください。ハンドラは呼び出し
スレッド外で動くため、**Sendable**でなければなりません（`workers > 1`と同じです）。bind失敗は同期的に
`HttpError`で報告されます。サーバはsingle-useで、一度配信したら再起動は`HttpError`
です — もう一度配信するには新しい`Http.server()`を作ってください。

```culebra
# doctest: skip — ポートを listen して割り込みまで待つ
let srv = Http.server()
srv.get("/health", fn (req) {
  "ok"
})
srv.listen_async(8080, workers: 4)  # 即 return
# … 別作業をしつつ Http.get("http://127.0.0.1:8080/health") …
srv.stop()  # 停止して背後スレッドを join
```

あるいは、ブロッキング`listen`をisolate内で動かし、そのisolateをdrop
（または`Ctrl+C`）してacceptループを止める方法もあります:

```culebra
# doctest: skip — ポートを listen して割り込みまで待つ
let srv_iso = Isolate.spawn(fn () {
  let srv = Http.server()
  srv.get("/health", fn (req) {
    "ok"
  })
  srv.listen(8080, workers: 4)
})
# … メインスレッドから Http.get("http://127.0.0.1:8080/health") …
srv_iso.drop()  # サーバに停止を通知して join
```

**起動完了とポート番号を知る — `bind` + `serve`。** ブロッキング`listen`は返らない
ので何も報告できません。「ソケットが開いた」ことも、`port 0`のときにOSが選んだ番号
も伝えられません。2つに分けると、その両方が判明している地点が生まれます。**`bind`
が返ること自体が起動完了の合図**です — ソケットはバックログ付きで開いているので、
その後に張られた接続は`serve`がacceptを始める前でもカーネルが受けています。

```culebra
# doctest: skip — ポートを listen して割り込みまで待つ
let (tx, rx) = Channel.new(1)
let srv_iso = Isolate.spawn(fn () {
  let srv = Http.server()
  srv.get("/health", fn (req) {
    "ok"
  })
  tx.send(srv.bind(0))  # 0 = 空いているポート。番号を外へ
  tx.drop()
  srv.serve()  # ここでブロック
})
tx.drop()  # 親自身の sender コピー
let base = "http://127.0.0.1:" + rx.recv().to_string()
inspect(Http.get(base + "/health").body)  # => 'ok'
srv_iso.drop()
```

ここにチャネル固有の話は何もありません。ポートはただの`Long`なので、ログに出すのも
`Shared`に置くのもファイルに書くのも自由です。**ハンドラが自分のアドレスを知るには
この値を捕捉するのが唯一の手段**でもあります — サーバハンドルは非Sendableなので
`srv`を読むハンドラは弾かれますが、`Long`はそのままコピーされます。

```culebra
# doctest: skip — ポートを listen して割り込みまで待つ
let srv = Http.server()
let port = srv.bind(0)
Log.info("http server listening", {port: port})
srv.get("/whoami", fn (req) {
  "http://127.0.0.1:" + port.to_string()
})
srv.serve(workers: 4)
```

呼び出しスレッド上なら`listen_async`だけで足ります（バインドしたポートを返すので）。
分割が要るのは呼び出しがブロックする場面だけです。ルート登録は`bind`の前後どちらでも
構いません（必要なのは`serve`の時点）。未バインドでの`serve`、2度目の`bind`、
`bind`後の`listen`はいずれも捕捉可能な`HttpError`で、記録済みのルートは
そのまま残るのでやり直せます。bindに失敗したハンドルも未バインドのまま残るので、
別のポートを試せます。

### `Http.ws(url) -> Object`

WebSocketクライアントを`url`（`ws://host:port/path`）に接続し、サーバ側`ws`と
同じ形のハンドル（`send(msg)`・`receive()`（`String`、peerがcloseすると`nil`）・
`try_receive()`・`set_timeout(ms)`・`for msg in ws`・`close()`・`is_open()`）を
返します。不正なURLや接続失敗は`HttpError`です。

```culebra
# doctest: skip
let ws = Http.ws("ws://127.0.0.1:8080/echo")
ws.send("hello")
inspect(ws.receive())  # => エコーされたメッセージ
for msg in ws {
  handle(msg)
}  # サーバが close するまでメッセージを drain
ws.close()
```

#### 1本の接続で読みながら送る — `set_timeout`と`try_receive`

wsハンドルはそれを開いたスレッドのものです（Sendableではなく、背後のレジストリも
スレッドごと）。つまり接続の送受信は1箇所から動かすことになります。ところが
`receive()`と`for msg in ws`はメッセージが届くまで戻らないので、待っている間は
送信の番が回ってきません。

`set_timeout(ms)`でその待ち時間を区切り、結果を`try_receive()`が答えます。返る形は
[`Channel.try_recv`](#ブロックしない受信--rxtry_recvとrxdrain)と同じ3変種で、理由も
同じです。`nil`に「メッセージ」「まだ来ていない」「もう来ない」の3つを兼ねさせられ
ません。

```culebra
enum WsResult { Message(String), Empty, Closed }
```

```culebra
# doctest: skip
ws.set_timeout(50)  # ミリ秒。0は無期限
while running {
  match ws.try_receive() {
    Message(m) => world.apply(m),
    Empty()    => nil,          # 今回は何も来ていない。このまま送信へ
    Closed()   => running = false,
  }
  for out in outbox.drain() {
    ws.send(out)
  }
}
```

`Empty()`と`Closed()`の`()`は`Channel`のmatchと同じ理由で要ります。裸の`Empty`は
何にでも一致する識別子パターンです。

タイムアウトを設定しても`receive()`と`for msg in ws`の意味は変わりません。どちらも
**次のメッセージ**を待つもので、タイムアウトはメッセージが無いというだけで終端では
ないからです。ただし待ち直す隙にCtrl+Cが届くようになるので、中断できるようには
なります。

---

## 16. `Encoding`

テキストコーデックを**スキームごとのサブ名前空間**にまとめた名前空間
（`Encoding.html`、`Encoding.base64`、`Encoding.hex`、`Encoding.url`、`Encoding.utf16`）。
コーデックのロジックはVMとJIT/AOT両バックエンドで共有しており、
いずれもバイナリセーフ（埋め込みNULバイトも往復で保持）です。

### `Encoding.html`

| 関数 | 結果 |
| --- | --- |
| `Encoding.html.escape(s)` | `String` — HTMLで危険な5文字（`& < > " '`）をエンティティに置換 |
| `Encoding.html.unescape(s)` | `String` — エンティティ参照を元の文字へ戻す |

`escape`は最初に`&`を置換する（出力を再escapeしても安全）ため、
`&amp;` `&lt;` `&gt;` `&quot;` `&#39;`を出力します。

`unescape`は数値参照`&#DDD;`（10進）と`&#xHHH;` / `&#XHHH;`（16進、大小問わず）に
加え、常用の名前付き参照（typographic / Latin-1 / ギリシャ文字 / 数学記号 / 通貨の
よく使うもの。HTML5全 ~2200件ではない）を扱います。参照は`;`で終わる必要があり、
整形式かつ既知でない参照は**そのまま**残します（ブラウザ流の寛容さ）。単独の`&`や
未知のエンティティは素通しされます。

```culebra
inspect(Encoding.html.escape("a & b < c"))                # => 'a &amp; b &lt; c'
inspect(Encoding.html.escape("it's fine"))                # => 'it&#39;s fine'
inspect(Encoding.html.unescape("Tom &amp; Jerry"))        # => 'Tom & Jerry'
inspect(Encoding.html.unescape("caf&eacute; &mdash; x"))  # => 'café — x'
inspect(Encoding.html.unescape("&#65;&#x42;"))            # => 'AB'
inspect(Encoding.html.unescape("&#12354;"))               # => 'あ'
inspect(Encoding.html.unescape("&unknownent;"))           # => '&unknownent;'
```

### `Encoding.base64`

| 関数 | 結果 |
| --- | --- |
| `Encoding.base64.encode(s)` | `String` — base64（RFC 4648標準アルファベット、`=`パディング） |
| `Encoding.base64.decode(s)` | `String` — デコード結果。不正入力は`ValueError` |

`encode`はバイナリセーフ（マルチバイトUTF-8を含む任意のバイト列）。`decode`は
入力中のASCII空白（行折り返しbase64）と`=`パディングを許容し、アルファベット外の
文字は`ValueError`。

```culebra
inspect(Encoding.base64.encode("user:pass"))     # => 'dXNlcjpwYXNz'
inspect(Encoding.base64.decode("dXNlcjpwYXNz"))  # => 'user:pass'
```

```culebra
# doctest: skip
# 例: HTTP Basic 認証ヘッダ
let cred = Encoding.base64.encode(user + ":" + password)
let r = Http.get(url, headers: {Authorization: "Basic " + cred})
```

### `Encoding.hex`

| 関数 | 結果 |
| --- | --- |
| `Encoding.hex.encode(s)` | `String` — 小文字16進、1バイトにつき2桁 |
| `Encoding.hex.decode(s)` | `String` — デコード結果。不正入力は`ValueError` |

`encode`は常に小文字で出力します。`decode`は大小いずれの桁も受け付け、奇数長や
16進以外の文字は`ValueError`。

```culebra
inspect(Encoding.hex.encode("abc"))          # => '616263'
inspect(Encoding.hex.decode("616263"))       # => 'abc'
inspect(Encoding.hex.decode("00FF").size())  # => 2
```

### `Encoding.url`

| 関数 | 結果 |
| --- | --- |
| `Encoding.url.encode(s)` | `String` — パーセントエンコード（RFC 3986） |
| `Encoding.url.decode(s)` | `String` — パーセントエスケープをデコード |

`encode`は非予約集合`A-Z a-z 0-9 - _ . ~`をそのまま残し、それ以外のバイトを
大文字16進の`%XX`にします（空白は`+`ではなく`%20`、マルチバイトUTF-8は
バイト単位でエンコード）。`decode`は寛容で、2桁の16進が続かない`%`は**そのまま**
残し、リテラルの`+`も`+`のまま（`encode`/`decode`がちょうど往復します）。

```culebra
inspect(Encoding.url.encode("a b&c"))      # => 'a%20b%26c'
inspect(Encoding.url.decode("a%20b%26c"))  # => 'a b&c'
inspect(Encoding.url.encode("café"))      # => 'caf%C3%A9'
```

### `Encoding.utf16`

| 関数 | 結果 |
| --- | --- |
| `Encoding.utf16.encode(s: String, bom: Bool = false) -> String` | `String` — `s`のUTF-16のバイト列（ビッグエンディアン）。`bom: true`で先頭にバイトオーダーマーク`FE FF`を置く |
| `Encoding.utf16.decode(bytes: String) -> String` | `String` — テキスト（UTF-8） |

culebraの`String`はUTF-8です。これらは、ファイルやプロトコルが使うもう1つの
符号化（Windowsのツールが書いたXMLファイルなど）を読み書きします。`decode`は
先頭のバイトオーダーマーク（`FE FF`ならビッグエンディアン、`FF FE`ならリトル
エンディアン）でバイト順を決め、マークは取り除きます。マークが無ければRFC 2781の
とおりビッグエンディアンで読みます。JavaのUTF-16と同じ読み方で、Pythonの`utf-16`
とは違います（そちらはマシンのバイト順を仮定します）。奇数バイトと、ペアの無い
サロゲート（バイト位置付き）は`ValueError`です。`encode`はUTF-8でない`String`に
`ValueError`を投げます。

```culebra
let b = Encoding.utf16.encode("héllo")
inspect(Encoding.hex.encode(b))                                   # => '006800e9006c006c006f'
inspect(Encoding.utf16.decode(b))                                 # => 'héllo'
inspect(Encoding.hex.encode(Encoding.utf16.encode("😀", bom: true)))  # => 'feffd83dde00'
inspect(Encoding.utf16.decode(Encoding.hex.decode("fffe6800e900")))   # => 'hé'
```

---

## 17. `Compress`

zlibを用いたgzip / deflate圧縮・展開。どの関数もバイナリセーフ（埋め込み
NULも往復で保持）です。

| 関数 | 結果 |
| --- | --- |
| `Compress.gzip(data: String) -> String` | gzip圧縮したバイト列（RFC 1952ラッパー）。標準の`gzip`ツールと相互運用可。ヘッダは時刻を持たず、OSは255（不明）なので、同じデータはどの機械でも同じバイト列になる |
| `Compress.gunzip(data: String) -> String` | 展開したバイト列。不正な入力は`ValueError` |
| `Compress.deflate(data: String, level: Long = -1) -> String` | zlib圧縮したバイト列（RFC 1950ラッパー）— `gzip`からgzip固有のヘッダを除いたもの |
| `Compress.zip(files: Object \| Dir) -> String` | `files`を持つZIPアーカイブのバイト列 |

`gunzip`はヘッダを自動判別するので、`gzip`と`deflate`の出力をどちらも同じ
1つの関数で展開します — 別に`inflate`はありません。gzipのメンバーが
複数並んでいれば（`cat a.gz b.gz`で作ったものなど）、展開結果はそれらを
つないだものです。切り詰められた入力、認識できない入力、圧縮ストリームの
後ろにgzipメンバーでないバイトが続く入力は`ValueError`。

```culebra
let original = "the quick brown fox the quick brown fox the quick brown fox the quick brown fox"
let z = Compress.gzip(original)
inspect(z.size() < original.size())      # => true
inspect(Compress.gunzip(z) == original)  # => true
```

```culebra
# doctest: skip
# .gz ファイルを読み書き
let text = Compress.gunzip(FS.read("logs.gz"))
FS.write("out.gz", Compress.gzip(text))
```

`deflate`が`gzip`と違うのはラッパーだけです — ファイル名/mtimeヘッダも
CRC-32トレーラも無く、2 byteのヘッダとAdler-32チェックサムだけ。これは
PNGの`IDAT`チャンクが持つ形式そのもので、gzipの封筒が何の得にもならない
場面（メモリ上のバイト列、別のコンテナに埋め込む値）で選ぶとよい小さい方です。

```culebra
let text = "the quick brown fox the quick brown fox the quick brown fox"
let z2 = Compress.deflate(text)       # gzip ではなく zlib ラッパー
inspect(Compress.gunzip(z2) == text)  # 同じデコーダ
# => true
inspect(z2.size() < Compress.gzip(text).size())  # gzip ヘッダが無い分
# => true
```

`level`はzlib自身の規約に従います: `-1`（既定）はzlib内蔵のトレードオフ、
`0`は無圧縮で格納、`9`は最も時間をかけて最小の出力にします。`-1..9`の範囲
外の値はその呼び出しで`ValueError`。

```culebra
let text = "the quick brown fox the quick brown fox the quick brown fox"
inspect(Compress.deflate(text, level: 9).size() <=
  Compress.deflate(text, level: 0).size())  # => true
```

HTTPレスポンスは`Http`クライアントが透過的に展開します（`Accept-Encoding`を
送り、`Content-Encoding: gzip`を自動で展開）。したがって`Compress`は自分で扱う
データやファイル向けで、`Http`のボディには不要です。

`zip`はファイルの集まりをアーカイブに詰めます。渡すのは、1ファイルにつき1つの
キー（`"sub/name.txt"`から中身へ、[`Dir.memory`](#42-dir)が受け取る形）を持つ
Objectか、任意の[`Dir`](#42-dir)です。`\`を含むパスとドライブ（`C:`）で始まるパスは
`ValueError`です。アーカイブを読む側はそれぞれを区切りと根と受け取るからです。
エントリはパスの順に、同じ固定の時刻で
入るので、同じファイルからはいつも同じバイト列ができます。アーカイブを書くのは
`FS.write`、読み戻したり展開したりするのは[`Dir.zip`](#zipアーカイブ)です。

```culebra
let z = Compress.zip({'readme.md': '# hi', 'img/logo.png': 'PNG'})
inspect(z.slice(0, 2))                          # => 'PK'
inspect(z == Compress.zip({'img/logo.png': 'PNG', 'readme.md': '# hi'}))  # => true
inspect(Dir.zip(bytes: z).files())              # => ['img/logo.png', 'readme.md']
```

```culebra
# doctest: skip — ファイルを書く
FS.write("site.zip", Compress.zip(Dir.disk("public")))
```

---

## 18. `Hash`

メッセージダイジェストとHMAC。自前実装（OpenSSL非依存）で、全バックエンドで一致します。
各関数は**小文字hex** のダイジェストを返します。入力はバイナリセーフ（埋め込み
NULも終端でなくメッセージの一部）。

| 関数 | 結果 |
| --- | --- |
| `Hash.sha256(data: String) -> String` | 64文字hexのSHA-256ダイジェスト |
| `Hash.sha1(data: String) -> String` | 40文字hexのSHA-1ダイジェスト |
| `Hash.sha512(data: String) -> String` | 128文字hexのSHA-512ダイジェスト |
| `Hash.md5(data: String) -> String` | 32文字hexのMD5ダイジェスト |
| `Hash.hmac_sha256(key: String, data: String) -> String` | 64文字hexのHMAC-SHA-256 |
| `Hash.hmac_sha1(key: String, data: String) -> String` | 40文字hexのHMAC-SHA-1 |
| `Hash.hmac_sha512(key: String, data: String) -> String` | 128文字hexのHMAC-SHA-512 |

```culebra
inspect(Hash.sha256("abc"))
# => 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad'
inspect(Hash.md5("abc"))
# => '900150983cd24fb0d6963f7d28e17f72'
inspect(Hash.hmac_sha256("Jefe", "what do ya want for nothing?"))
# => '5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843'
```

生（hexでない）ダイジェストが必要なら`Encoding.hex.decode`で復号、別形式に
したいなら`Encoding.base64`と組み合わせます。MD5とSHA-1は既存システム
（チェックサム、レガシーAPI）との互換のために提供しています — 新規の
セキュリティ用途にはSHA-256 / SHA-512を使ってください。

---

## 19. `CSV`

カンマ区切り値（RFC 4180流）のparse / 生成を行います。全backendでbyte一致します。
フィールドはカンマ、レコードは改行で区切られ、カンマ・ダブルクォート・改行を
含むフィールドはダブルクォートで囲み、内部のクォートは`""`に二重化します。

| 関数 | 結果 |
| --- | --- |
| `CSV.parse(text, delimiter=",", header=false, types=nil) -> Array` | Stringフィールドの行、または（`header`指定で）ObjectのArray |
| `CSV.stringify(rows: Array, delimiter: String = ",") -> String` | CSVテキスト。各行はArray、各フィールドは`to_string`同様にレンダリング |

`delimiter:`オプション（1バイト。先頭バイトを使用）でフィールド区切りを選べます
（TSVなら`"\t"`）。位置引数でもキーワードでも渡せます。

既定では`parse`は寛容で、エラーにしません。全フィールドは`String`で返り（数値推論は
しません）、空入力は0行、末尾改行は空行を足しません。LFとCRLFの両方がレコード区切りです。
`stringify`は各フィールドを`to_string`と同じ変換でレンダリングするので数値や
`Bool`も自然に出力され、`stringify(parse(text))`は整形式の入力をround-tripします。

```culebra
let rows = CSV.parse("name,age\nalice,30\nbob,25")
inspect(rows[1])                                                    # => ['alice', '30']
inspect(CSV.stringify([["a,b", "c"], [1, 2]]) == "\"a,b\",c\n1,2")  # => true
inspect(CSV.parse("a\tb", delimiter: "\t")[0])                      # => ['a', 'b']
```

**ヘッダモード — `header: true`.** 1行目を列名とし、以降の各行を（位置Arrayでなく）
その名前をキーにした`Object`にします：

```culebra
let rows = CSV.parse("name,age\nalice,30\nbob,25", header: true)
inspect(rows[0]["name"])  # => 'alice'
```

データ行が無いヘッダ（や空入力）は`[]`になります。ヘッダ名の重複や、ヘッダとフィールド数が
食い違うデータ行は`ValueError`です。

**型付き列 — `types:`.** `types:`（ヘッダ名 → `"String"` / `"Long"` / `"Float"` /
`"Bool"`の`Object`）を渡すとその列を変換します。未指定の列は`String`のままです。変換は
明示的に指定したときだけ行い、推論はしません。郵便番号やIDを`String`と宣言すれば元のテキストが
正確に保たれます（先頭ゼロや精度が失われません）。`types:`には`header: true`が必要です。

```culebra
let rows = CSV.parse(
  "name,age,active\nalice,30,true",
  header: true,
  types: {age: "Long", active: "Bool"},
)
# age はもう本物の Long（String でない）ので算術が効く:
inspect(rows[0]["age"] + 1)  # => 31
# 郵便番号は元テキストのまま — 数値推論なし:
let z = CSV.parse("zip\n01234", header: true, types: {zip: "String"})
inspect(z[0]["zip"])  # => '01234'
```

未知の型名・どの列も指さない`types`キー・変換不能なセル（`Long`への`"hello"`、
空セル等）は、レコード番号と列名付きの`ValueError`になります。Boolは厳密に`"true"` /
`"false"`のみです。変換は前後の空白をトリムしません。

制約検証（範囲・正規表現・許可集合・一意性）は**あえて組み込みません**。それは別の
汎用的な関心事だからです。`types:`を使わない場合は`to_long` / `to_float`で都度変換してください。

---

## 20. `Env`

dotenv形式の`.env`設定をparse / loadします。3 backendでバイト一致します。

| 関数 | 結果 |
| --- | --- |
| `Env.parse(text: String) -> Object` | dotenvテキストを`String`値の`Object`にparse（副作用なし） |
| `Env.load(path: String = ".env", override: Bool = false) -> Object` | ファイルを読み、parseし、各エントリをプロセス環境に設定し、parseした`Object`を返す |

各エントリは1行`KEY=VALUE`:

- 空行と、先頭の非空白文字が`#`の行は無視;
- 先頭の`export `は除去（シェル流の`.env`をそのまま読める）;
- キーはtrimされ、`=`の無い行やキーが空の行はskip;
- ダブルクォート値（`"..."`）は`\n`・`\t`・`\r`・`\\`・`\"`のエスケープを解釈、
  シングルクォート値（`'...'`）はraw、無クォート値はtrimされ、インラインの
  ` # コメント`（空白に続く`#`）は除去（空白を伴わない`#`はリテラル）;
- 重複キーは最初の位置を保ち、最後の値が勝つ。

parseは寛容で、不正な行はskipします。複数行の値は非対応です。`Env.load`はファイルを開けない
場合`IOError`を送出します。デフォルトでは既に環境にある変数を上書きしません（実環境が優先）。
`override: true`で既存値を置き換えます。読み込んだ変数は`Sys.env`から見え、以降に
起動する子プロセス（例: `Proc.run`）に継承されます。

```culebra
let cfg = Env.parse("# app config\nPORT=8080\nNAME=\"my app\"\nDEBUG=true")
inspect(cfg["PORT"])   # => '8080'
inspect(cfg["NAME"])   # => 'my app'
inspect(cfg["DEBUG"])  # => 'true'
```

```culebra
# doctest: skip
Env.load(".env")  # ./.env があれば変数を設定
inspect(Sys.env("PORT"))
```

値を数値や真偽値として使うには、利用箇所で`to_long` / `to_float`で変換してください
（全ての値は`String`です）。

---

## 21. `UUID`

正準の小文字UUID（`8-4-4-4-12`ハイフン形式）を生成します。2種類あります:

| 関数 | 結果 |
| --- | --- |
| `UUID.v4() -> String` | ランダムUUID（122ランダムビット） |
| `UUID.v7() -> String` | 時刻順UUID — 48-bit Unix-ミリ秒プレフィックス + ランダム。作成時刻でソートできる（DBキー向き） |

エントロピーは`Random.*`と同じエンジンから引くので、`Random.seed`で再現できます。
一方で**暗号学的に安全ではない**ため、識別子向けで、トークンや秘密には使えません。
v7の順序はミリ秒単位で、同一ミリ秒内に生成された2値の間に順序はありません
（monotonic counterは持ちません）。

```culebra
inspect(UUID.v4().size())        # => 36
inspect(UUID.v4() != UUID.v4())  # => true
```

---

## 22. `Term`

テキストUI（TUI）を作るための端末制御 — 色・カーソル位置・代替画面・
端末サイズ・非ブロッキングなキー入力。色とエスケープのヘルパーは文字列を
返す純関数なので合成・テストが容易で、状態を持つ部分（rawモード・描画
ループ）は終了時に端末を必ず復帰するようラップされています。

### 色と属性

各関数は引数を対応するANSIコード（＋リセット）で包んで返すので、入れ子に
できます:

| 関数 | 結果 |
| --- | --- |
| `Term.fg(s, n) -> String` | 256色前景（`n`は0–255） |
| `Term.bg(s, n) -> String` | 256色背景 |
| `Term.rgb(s, r, g, b) -> String` | 24bitトゥルーカラー前景 |
| `Term.red(s)` / `green` / `yellow` / `blue` / `magenta` / `cyan` / `white` / `black` | 名前付き16色前景 |
| `Term.bold(s)` / `Term.dim(s)` / `Term.underline(s)` / `Term.reverse(s)` | 文字属性 |
| `Term.style(fg = nil, bg = nil, bold = false, dim = false, underline = false, reverse = false) -> String` | `Screen`セル用のSGRパラメータ文字列。`fg`/`bg`は256色インデックスか`(r,g,b)`タプル |

色は端末の**ケイパビリティレベル**（`0`なし / `1` 16 / `2` 256 / `3`
トゥルーカラー）に適応します。レベルは`isatty`・`NO_COLOR`（あれば無効）・
`FORCE_COLOR`・`COLORTERM`・`TERM`から検出します。レベルを超える色は
ダウンサンプル（トゥルーカラー → 最近傍256 → 最近傍16）され、レベル0では
何も出しません（パイプ / `NO_COLOR`時はプレーン）。`Term.level()`で取得、
`Term.set_level(n)`で上書きできます。`fg`/`bg`/`rgb`/`bold`/… は直接表示用に
文字列を包み、`Term.style(...)`は色付きセル用に`screen.set` / `screen.put`
へ渡すスタイルを返します。

```culebra
inspect(Term.bold(Term.fg("alert", 196)))           # 太字・明るい赤の "alert"（表示用）
let st = Term.style(fg: (255, 128, 0), bold: true)  # Screen セル用
```

### エスケープ・サイズ・幅

| 関数 | 結果 |
| --- | --- |
| `Term.clear() -> String` | 画面クリア＋カーソルを原点へ |
| `Term.move(x, y) -> String` | カーソルを列`x`・行`y`へ（0始まり） |
| `Term.hide()` / `Term.show()` | カーソルの非表示 / 表示 |
| `Term.cols()` / `Term.rows() -> Long` | 端末サイズ（ttyでなければ80×24） |
| `Term.size() -> (Long, Long)` | `(cols, rows)` |
| `Term.width(s) -> Long` | 表示幅（全角 / 絵文字 = 2、結合 = 0） |
| `Term.flush()` | バッファ済み出力をフラッシュ |

### パイプ入力

`Term.attach_tty() -> Bool`はstdinを制御端末へ再接続します（現在のstdinが
パイプでもリダイレクトされたファイルでも上書きします）。raw modeとキー読み取り
（`Term.app`・`Term.poll`）は本物のttyでしか機能しないため、
stdinに内容を流し込まれたスクリプト（`some-command | script.cul`）は、先に
そのパイプを読み切ってから`Term.attach_tty()`を呼ぶと、対話的なキー入力へ
切り替えられます。`less`と同じパターンです。制御端末が一切無い場合（完全に
非対話・CI下など）は`false`を返し、stdinはそのまま変更されません。

```culebra
# doctest: skip
let content = IO.stdin().read()   # 先にパイプを読み切る
if !Term.attach_tty() {
  println(content)                # 対話できる端末が無い
  Sys.exit(0)
}
Term.app(fn (screen) { ... })
```

### 入力イベント

入力は単一のイベントモデルです。`Term.poll(timeout)`（`Term.app`の
コールバック内では`screen.poll(timeout)`としても使えます）が1つの
イベント**Object**を返し、`timeout`秒の間に何も来なければ`nil`を
返します。既に読み込んだエスケープ列を同じ形に変換するのが
`Term.parse(raw)`です。`kind`で種別を判別し、修飾子はboolです。

| `kind` | フィールド |
| --- | --- |
| `"key"` | `key`・`ctrl`・`shift`・`alt` |
| `"mouse"` | `event`・`button`・`x`・`y`・`ctrl`・`shift`・`alt` |
| `"resize"` | `cols`・`rows` |

**キー**の`key`は印字可能文字（`"q"`・`" "`）か名前:
`"up"` / `"down"` / `"left"` / `"right"`・`"enter"`・`"escape"`・`"tab"`・
`"backspace"`・`"insert"`・`"delete"`・`"home"`・`"end"`・`"pageup"`・
`"pagedown"`・`"f1"`…`"f12"`。修飾子は`ctrl` / `shift` / `alt`
（例Ctrl+Right → `{key: "right", ctrl: true}`、Ctrl+C →
`{key: "c", ctrl: true}`、Alt+x → `{key: "x", alt: true}`）。

**マウス**は`event`が`"press"` / `"release"` / `"drag"` / `"scroll"`、
`button`が`"left"` / `"middle"` / `"right"` / `"wheel_up"` / `"wheel_down"`、
`x` / `y`は0始まりのセル。

`Term.resized() -> Bool`は低レベルのリサイズフラグ（SIGWINCH後一度true）、
`poll`はそれを`"resize"`イベントにします。

マウスはオプトイン: `Term.app(..., mouse: true)`（または`Term.mouse_on()` /
`Term.mouse_off()`を自分でprint）で有効化。

```culebra
# doctest: skip
let ev = screen.poll(0.1)
if ev != nil {
  if ev.kind == "key" && ev.key == "q" { ... }
  else if ev.kind == "mouse" && ev.event == "press" { ... ev.x, ev.y ... }
}
```

### `Term.app` と `Screen`

`Term.app(fn (screen) { ... }, mouse: false)`はrawモードと代替画面に入り、
カーソルを隠し、リサイズを監視し（`mouse: true`でマウス報告も有効化）、
**終了時に端末を復帰**します（正常終了・例外・Ctrl+Cいずれも）—
`defer`による保証です。コールバックは`Screen`を
受け取ります:

| メソッド | 効果 |
| --- | --- |
| `screen.size()` / `cols()` / `rows()` | 端末の寸法 |
| `screen.clear()` | バックバッファを空フレーム（現在サイズ）にリセット |
| `screen.set(x, y, glyph, style = "")` | 1グラフェムを（任意の`Term.style`付きで）バックバッファに置く |
| `screen.put(x, y, s, style = "")` | `s`のグラフェムを`style`で連続セルに配置 |
| `screen.render() -> String` | 前フレームから画面を更新する最小エスケープ（フロントバッファも前進） |
| `screen.flush()` | `render()`を出力してフラッシュ |
| `screen.poll(timeout) -> Object?` | 最大`timeout`秒、入力イベント（キー / マウス / リサイズ）を待つ。無ければ`nil` |

`Screen`はセル（グリフ + 任意のスタイル）のダブルバッファです。`flush`は
前フレームから**変化したセルだけ**を、スタイル間の最小SGR遷移付きで出力
するので、ライブUIがちらつかず最小出力で更新されます（全角グリフは2
セル、リサイズは全再描画）。`clear` + `set` / `put`（色は`Term.style(...)`
を渡す）でフレームを組み立て`flush`、入力は`poll`（フレームごとのウェイト
も兼ねる）で読みます。

```culebra
Term.app(fn (s) {
  s.clear()
  s.put(2, 1, "hello")
  s.flush()
  s.poll(2.0)  # 最大 2 秒キー入力を待つ
})
```

---

## 23. `Log`

**標準エラー出力**へのレベル付き構造化ログ（プログラムのstdoutデータを汚さない
＝`myscript | jq`のようなパイプを壊さない）。

| 関数 | 結果 |
| --- | --- |
| `Log.debug(msg: String, fields: Object = {})` | `debug`でログ |
| `Log.info(msg, fields = {})` | `info`でログ |
| `Log.warn(msg, fields = {})` | `warn`でログ |
| `Log.error(msg, fields = {})` | `error`でログ |
| `Log.with(fields: Object) -> logger` | `fields`を全レコードに束縛するchild logger |
| `Log.set_level(level: String) -> Nil` | しきい値を設定（`"debug" < "info" < "warn" < "error"`） |
| `Log.set_format(format: String) -> Nil` | `"text"`（既定）または`"json"` |

各呼び出しはメッセージと省略可能な構造化フィールド`Object`を取ります。しきい値以上の
レコードだけが出力されます（既定は`info`なので`debug`は出力されません）。しきい値とフォーマットは
`LOG_LEVEL` / `LOG_FORMAT`環境変数を既定値とし、`set_level` / `set_format`で上書きできます
（不明なレベル・フォーマットは`ValueError`）。タイムスタンプ（ISO 8601 UTC、ナノ秒まで）は常に付与されます。

`text`は人間可読（stderrが端末ならlevelに色が付く）:

```
2026-06-24T21:30:01.123456789Z info request done method=GET status=200 ms=12.4
```

`json`は1行1オブジェクト（JSON Lines — `jq`やログシッパーへ）:

```json
{"method":"GET","status":200,"ms":12.4,"time":"2026-06-24T21:30:01.123456789Z","level":"info","msg":"request done"}
```

`Log.with(fields)`は**child logger**を返し、`fields`を全行に乗せます
（リクエスト/ジョブ単位の文脈を毎回でなく一度だけ束縛します）。childは親のレベル/フォーマットを
共有し、ネストできます。`json`では予約キー`time`・`level`・`msg`が同名フィールドより優先されます。
`text`では同名のフィールドも普通の`key=value`として出力されます。

```culebra
# doctest: skip
Log.info("server started")
Log.set_level("debug")
Log.debug("cache miss", {key: "user:42"})

let log = Log.with({request_id: id})  # 文脈を一度束縛
log.info("received")                  # ...以後の全行に付与
log.error("upstream failed", {status: 502})
```

値はtextでは`to_string`、jsonではJSON namespaceで直列化されます。致命的な状況は
`error`でログして`Sys.exit(1)`してください（専用の`fatal`レベルは無いためです）。

---

## 24. `TOML`

[TOML](https://toml.io) 設定のparse / 生成を行います。文法と直列化は値中立コアに置かれ、
VM・JIT・AOTでバイト単位に一致します。

| 関数 | 結果 |
| --- | --- |
| `TOML.parse(text: String) -> Object` | 文書を入れ子`Object`として返す |
| `TOML.stringify(v: Object, sort_keys: Bool = false) -> String` | TOMLテキスト。サブテーブルは`[section]`見出しに展開 |

`parse`はTOML v1.0の範囲を受け付けます: bare / quoted / dottedキー、
`[table]` / `[[array.of.tables]]`見出し、4種の文字列形式（basic・literalと
それぞれの複数行`"""` / `'''`）、整数（10進 / `0x` / `0o` / `0b`、`_`区切り可）、
浮動小数（`inf` / `nan`を含む）、真偽値、配列、インラインテーブル。値の対応:

| TOML | Culebra |
| --- | --- |
| table / インラインテーブル | `Object`（挿入順を保持） |
| 配列 | `Array` |
| テーブル配列`[[x]]` | `Array<Object>` |
| 文字列（4形式いずれも） | `String` |
| 整数 | `Long` |
| 浮動小数 | `Float` |
| 真偽値 | `Bool` |
| 日時 / 日付 / 時刻 | `String`（生のまま保持 — 専用の日時型は無い） |

日時は専用型ではなく生テキストとして返るため、往復すると通常の文字列として
再クォートされます。`\uXXXX` / `\UXXXXXXXX`エスケープはUnicodeスカラ値を
指さねばならず、サロゲート（`U+D800`〜`U+DFFF`）や`U+10FFFF`超のコードポイントは
parseエラーになります。これはculebra自身の文字列エスケープと同じ境界です。
不正な入力は`ValueError`を投げ、`e.line` / `e.col`
（いずれも1始まり）が問題の文字を指します:

```culebra
let r = try {
  TOML.parse("x = ")
  nil
} catch e {
  e
}
inspect(r.message)           # => 'TOML.parse: expected value'
inspect("{r.line}:{r.col}")  # => '1:5'
```

ネストの深さには上限があります。木が1000段を超える文書（ネストした配列 /
インラインテーブルでも、dottedキーでも）は、Cスタックを使い果たす代わりに
`ValueError`（`nesting too deep (limit 1000)`）を投げます。`stringify`も
走査する値の木に同じ上限を適用します。

`stringify`は`Object`（TOML文書は常にテーブル）を取り、まずスカラ / 配列 /
インライン値を出力し、続いてサブテーブルを`[section]`見出しへ、テーブル配列を
`[[…]]`ブロックへ展開します。これによりbareキーが必ず該当見出しより前に来ます。
浮動小数は常に小数点を持つのでfloatとして読み戻せます。`sort_keys: true`は
キーをアルファベット順に走査して、出力を決定的にします。関数・テンソル・非Stringキーを
持つObjectは直列化できず、`stringify`は`TypeError`を投げます。

```culebra
let cfg = TOML.parse("""
title = "demo"
ports = [80, 443]

[server]
host = "localhost"
""")
inspect(cfg.title)        # => 'demo'
inspect(cfg.server.host)  # => 'localhost'
```

`stringify`は、裸のキーを、それを飲み込んでしまうヘッダより前に出します:

```culebra
inspect(TOML.stringify({a: 1, b: {c: 2}}))
# => |
# 'a = 1
#
# [b]
# c = 2
# '
```

---

## 25. `XML`

XMLを普通の値として読み込み、小さなパス言語で検索し、書き戻します。専用の要素型は
ありません。要素は4つのフィールドを持つ`Object`です。`parse`が返す要素と、そこから
見つかる要素はメソッドも持ちます。`el.find(path)`は`XML.find(el, path)`と同じで、
ほかも同様です。

| 呼び出し | 結果 |
| --- | --- |
| `XML.parse(text, keep_space=false) -> Object` | ルート要素 |
| `XML.events(text, keep_space=false) -> Iterator` | 文書を遅延評価のイベント列として返す |
| `el.find(path, namespaces={}) -> Object \| Nil` | 最初の一致、無ければ`nil` |
| `el.find_all(path, namespaces={}) -> Array` | すべての一致 |
| `el.find_iter(path, namespaces={}) -> Iterator` | すべての一致を`Iterator`で |
| `el.text(path=".", namespaces={}) -> String \| Nil` | 最初の一致のテキスト、無ければ`nil` |
| `el.stringify(indent=0, declaration=false) -> String` | XMLテキスト |

要素は次の4つのフィールドをこの順で持ちます:

* `tag`: 書かれたとおりの名前。接頭辞も含む（`'item'`、`'m:image'`）。
* `ns`: 名前が解決された名前空間URI。名前空間が無ければ`nil`。
* `attrs`: 値が`String`の`Object`。キーは書かれたとおり、文書中の順。名前空間
  宣言（`xmlns`、`xmlns:m`）もここに残り、`stringify`はこれを使って宣言を書き戻す。
* `children`: 要素と`String`（テキスト）の`Array`。文書中の順。

メソッドはフィールドではなく、parseされたすべての要素が共有するプロトタイプに
あります。そのため`inspect`、`==`、`keys()`、`for`、`JSON.stringify`には4つの
フィールドしか見えず、`type_of`は`'Object'`を返します。`el.has('find')`はクラス
インスタンスのメソッドと同じく`true`を返しますが、`el.get('find', d)`と`el['find']`
からはフィールドとして見えません。手で組み立てた要素や、spreadで作ったコピー
（`{...el}`）はメソッドを持たない普通の`Object`です。`XML`の関数は
この形の`Object`なら何でも受け取るので、そうした要素には関数を使ってください。parseされた
要素は、別の`Isolate`に送っても`Channel`を通してもメソッドを保ちます。`Shared.new`は
これを受け付けません。メソッドは関数で、`Shared`の値はデータだけだからです。

```culebra
let doc = XML.parse('<order id="17"><item sku="a1">Tea</item><item sku="b2">Mug &amp; saucer</item></order>')
inspect(doc.tag)                   # => 'order'
inspect(doc.attrs)                 # => {id: '17'}
inspect(doc.children[1])           # => {tag: 'item', ns: nil, attrs: {sku: 'b2'}, children: ['Mug & saucer']}
inspect(doc.text('item[2]'))       # => 'Mug & saucer'
inspect(XML.text(doc, 'item[2]'))  # => 'Mug & saucer'
inspect({...doc}.find)             # => nil
```

### `XML.parse(text, keep_space=false) -> Object`

文書全体をparseし、ルート要素を返します。

* **テキスト。** 隣り合うテキスト・CDATAセクション・参照は1つの`String`に
  まとまります。コメントと処理命令は捨てられるので、その両側のテキストもまとまります。
  空白（スペース・タブ・改行・復帰）だけのテキストは`keep_space: true`でない限り
  捨てられます。それ以外のテキストは書かれたとおりに残り、前後の空白も削られません。
* **改行。** `\r\n`と単独の`\r`は、テキストでもCDATAでも`\n`として読みます
  （XML 1.0の2.11節）。
* **属性値。** 値の中に直接書かれたタブ・改行・復帰はスペースとして読みます
  （XML 1.0の3.3.3節）。文字参照（`&#10;`）で書かれたものは残り、`stringify`も
  この形で書きます。
* **実体。** 使えるのは定義済みの5つ（`&lt;` `&gt;` `&amp;` `&quot;` `&apos;`）と文字参照
  （`&#10;`、`&#x1F600;`）だけです。それ以外の`&name;`はその名前を示すエラーになります。
* **プロローグ。** XML宣言とDOCTYPE（内部サブセットを含む）は読み飛ばし、残しません。
  DOCTYPEが宣言したものは何も使いません。実体は展開せず、外部のものも取得しません。
  宣言には`version`（`1.`と数字）、続いて省略可能な`encoding`、さらに省略可能な
  `standalone`（`yes`か`no`）を、この順に、それぞれ1回だけ、空白の後に書きます。
* **名前。** 要素名・属性名・実体名と処理命令のターゲットは、XML 1.0の名前文字
  （大半の文字体系の文字と数字、`_`、`-`、`.`、`:`）で書き、1文字ずつ検査します。
  処理命令のターゲットは`:`を含められません。
* **文字コード。** UTF-8のみです。宣言が別の文字コードを名乗ればエラーになります（名前の比較は
  大文字小文字を区別しません）。UTF-8でないバイト列や、XMLが許さない文字（大半の
  制御文字）もエラーです。先頭のバイトオーダーマークは読み飛ばします。
* **名前空間。** 各要素の`ns`は、その位置で有効な`xmlns` / `xmlns:p`宣言から決まります。
  `xmlns=""`は既定の名前空間を外し、接頭辞`xml`は常に
  `http://www.w3.org/XML/1998/namespace`に束縛されます。どの宣言も束縛していない
  要素や属性の接頭辞はエラーです。ほかの接頭辞も既定の名前空間もこの名前空間には
  束縛できず、`http://www.w3.org/2000/xmlns/`には何も束縛できません。1つの要素の
  2つの属性が同じ名前空間と局所名を持つこと（`p`と`q`が同じURIに束縛されたときの
  `p:a`と`q:a`など）もできません。
* **整形式。** ルート要素は1つです。終了タグは対応する開始タグと一致します。属性名は要素内で
  重複せず、値は引用符で囲まれ、`<`を含みません。ルートの外には空白・コメント・処理命令
  しか置けません。
* **深さ。** 1000段を超えて入れ子になった要素は`JSON`と同じく`ValueError`
  （`nesting too deep (limit 1000)`）になります。

不正な文書は`XML.parse:`で始まるメッセージの`ValueError`を投げ、`e.line` /
`e.col`（いずれも1始まり、バイト単位）が文書中の問題箇所を指します:

```culebra
let r = try {
  XML.parse("<a>\n  <b></a>")
  nil
} catch e {
  e
}
println(r.message)           # => XML.parse: mismatched end tag: expected '</b>', got '</a>'
inspect("{r.line}:{r.col}")  # => '2:6'
```

### `XML.events(text, keep_space=false) -> Iterator`

`parse`と同じパーサを1イベントずつ使います。木として持つには大きすぎる文書や、
一部だけが必要な場合に向いています。各イベントは`Object`です:

| `kind` | ほかのフィールド |
| --- | --- |
| `'start'` | `tag`、`ns`、`attrs` |
| `'end'` | `tag`、`ns` |
| `'text'` | `text` |

`<a/>`は`start`と`end`を1つずつ生みます。テキストのまとめ方と空白の扱いは`parse`と
まったく同じで、コメントと処理命令は何も生みません。

呼び出した時点では何も読みません。各ステップは次のイベントまでしかparseしないので、
不正な文書は反復が問題箇所に達したときに、それより前のイベントをすべて返した後で
`XML.events:`で始まるメッセージの例外を投げます。`for`ループを`break`で途中で抜けると
イテレータが閉じてパーサが解放され、残りのテキストは読まれません。

```culebra
let texts = XML.events('<log><e>boot</e> <e>ready</e></log>')
  .filter(|ev| ev.kind == 'text')
  .map(|ev| ev.text)
  .collect()
inspect(texts)  # => ['boot', 'ready']
# The tail is not XML, but the loop stops before reaching it.
for ev in XML.events('<log><e>boot</e><<<') {
  inspect(ev)  # => {kind: 'start', tag: 'log', ns: nil, attrs: {}}
  break
}
```

### `el.find(path, namespaces={}) -> Object | Nil`, `XML.find(el, path, namespaces={}) -> Object | Nil`

### `el.find_all(path, namespaces={}) -> Array`, `XML.find_all(el, path, namespaces={}) -> Array`

### `el.find_iter(path, namespaces={}) -> Iterator`, `XML.find_iter(el, path, namespaces={}) -> Iterator`

`el`以下の木を`path`で検索します。`find_all`はすべての一致を文書順に重複なく返し、
`find`はその最初（無ければ`nil`）を返し、`find_iter`は`find_all`と同じ一致を`Iterator`で
返します。返るのは要素そのもので、コピーではありません。

パス言語はXPathの部分集合で、XPath 1.0の省略形のロケーションパスに、後の版の名前の
形式を2つ加えたものです（XPath 2.0の`*:tag`とXPath 3.0の`Q{uri}tag`）。各形式の意味は
XPathでの意味と同じです。パスは`el`からの相対で、ステップは`/`で区切ります。

| ステップ | 選ぶもの |
| --- | --- |
| `tag` | 名前が`tag`の子要素 |
| `p:tag` | `p`に束縛された名前空間にある、名前が`tag`の子要素 |
| `Q{uri}tag` | 名前空間`uri`にある、名前が`tag`の子要素（`Q{}tag`は名前空間なし） |
| `*:tag` | 名前空間の有無を問わず、名前が`tag`の子要素 |
| `*`、`p:*`、`Q{uri}*` | すべての子要素（その名前空間のもの） |
| `.` | 要素自身 |
| `..` | 親（`el`より上には何も無い） |
| `a//b` | `a`の下の任意の深さにある`b`要素（`.//b`は`el`の下の任意の位置） |

| 述語 | 残す要素 |
| --- | --- |
| `[@attr]` | 属性`attr`を持つ |
| `[@attr='v']` | 属性`attr`が`v`に等しい（`"v"`も可） |
| `[p]` | 相対パス`p`がその要素から選ぶ要素がある（`[title]`、`[pitch/step]`、`[.//b]`、`[../note]`） |
| `[p='v']` | `p`が選ぶ要素のうちテキストが`v`のものがある（`[title='B']`） |
| `[p/@attr]`、`[p/@attr='v']` | `p`が選ぶ要素のうち属性`attr`を持つ（`v`に等しい）ものがある。`p//@attr`はそれらの要素とその下のすべての要素を見る |
| `[n]` | 候補の`n`番目（1始まり） |
| `[last()]`、`[last()-n]` | 最後の候補、またはその`n`個前 |

述語は連ねられ（`book[@lang='en'][2]`）、それぞれが前の述語の残したものをさらに
絞ります。XPathと同じく位置は1つの親の子の中で数えます。`book[1]`は`book`を持つ各親の
最初の`book`で、`.//book[1]`は`el`自身と、その下の各要素の最初の`book`子要素です。
述語中の属性名は文書に書かれたとおりの名前で照合します（`[@xlink:href]`）。

述語中のパスは候補の要素から始まり、外側のパスと同じステップを`.`と`..`も含めて使え、
自身の述語も持てます（`note[pitch[step='C']]`）。その`..`は`el`まで上がり、それより上へは
行きません。名前は外側のパスと同じく解決します。XPathと同じく、`[p='v']`は`p`が選ぶ要素の
どれか1つのテキストが`v`なら成り立ちます。述語の入れ子は1000段までです。

**名前と名前空間。** パス中の接頭辞はまず`namespaces:`で引き、無ければ`el`自身の
`xmlns:p`宣言で引きます（祖先の宣言は見ません。要素は祖先を記録していないためです）。どちらにも
無い接頭辞は`ValueError`です。接頭辞の無い名前は、既定の`xmlns=`の下にあっても名前空間の
無い要素にしか一致しません。そうした要素に一致させるには、`namespaces:`で`""`をそのURIに
対応させる（XPath 2.0の既定要素名前空間）か、`Q{uri}tag`か`*:tag`と書きます。

それ以外はすべて、その構文と桁を示す`ValueError`で拒否します: 軸（`following-sibling::`）、
`last()`以外の関数、`and`、`or`、`=`以外の比較とリテラル以外との比較、和集合（`|`）、
述語中のパスの末尾以外にある属性ステップ（`a/@href`）、絶対パス（`/a`、`//a`。述語中でも
同じ: "a path is relative to the element"）。
`Q`の無い波括弧の名前（`{uri}tag`、`{*}tag`）もXPathではなく、そのエラーはXPathでの
書き方（`Q{uri}tag`、`*:tag`）を示します。

```culebra
let lib = XML.parse('<lib><shelf><book lang="en"><title>A</title></book><book lang="fr"><title>B</title></book></shelf><shelf><book lang="en"><title>C</title></book></shelf></lib>')
let titles = |xs| xs.map(|b| b.text('title'))
inspect(titles(lib.find_all('.//book')))              # => ['A', 'B', 'C']
inspect(titles(lib.find_all(".//book[@lang='en']")))  # => ['A', 'C']
inspect(titles(lib.find_all('.//book[1]')))           # => ['A', 'C']
inspect(titles(lib.find_all('shelf/book[last()]')))   # => ['B', 'C']
inspect(lib.find_all(".//book[title='B']/..").size()) # => 1
inspect(lib.find_iter('.//title').count())            # => 3
lib.find('shelf/following-sibling::shelf')  # !! unsupported path syntax 'following-sibling::' at column 7

inspect(lib.find_all("shelf[book/@lang='fr']").size())             # => 1
inspect(titles(lib.find_all(".//book[../book/title='B']")))        # => ['A', 'B']
inspect(lib.find_all("shelf[book[title='C']/@lang='en']").size())  # => 1
```

名前空間を使う場合は次のようにします:

```culebra
let feed = XML.parse('<feed xmlns="urn:ex:feed" xmlns:m="urn:ex:media"><entry><title>First</title><m:image href="a.png"/></entry></feed>')
inspect(feed.ns)                           # => 'urn:ex:feed'
inspect(feed.children[0].children[1].ns)   # => 'urn:ex:media'
let ns = {f: 'urn:ex:feed'}
inspect(feed.text('f:entry/f:title', namespaces: ns))  # => 'First'
# `m` is not in `ns`; the root's own xmlns:m binds it.
inspect(feed.find('f:entry/m:image', namespaces: ns).attrs.href)  # => 'a.png'
inspect(feed.find('entry'))                                        # => nil
inspect(feed.find_all('entry', namespaces: {'': 'urn:ex:feed'}).size())  # => 1
inspect(feed.find_all('*:entry').size())                                 # => 1
```

### `el.text(path=".", namespaces={}) -> String | Nil`, `XML.text(el, path=".", namespaces={}) -> String | Nil`

`path`に最初に一致した要素のテキストを返します。XPathのstring-value、つまりその下のすべての
テキストを文書順につないだものです。一致が無ければ`nil`、テキストの無い要素なら`''`です。
`parse`が要素の間で捨てた空白は含みません。残すには`keep_space: true`で読んでください。

```culebra
inspect(XML.parse('<p>a <b>bold</b> word</p>').text())  # => 'a bold word'
inspect(XML.parse('<p><q/></p>').text('q'))            # => ''
inspect(XML.parse('<p/>').text('q'))                   # => nil
```

### `el.stringify(indent=0, declaration=false) -> String`, `XML.stringify(el, indent=0, declaration=false) -> String`

要素をXMLテキストとして書きます。`tag`、順序どおりの`attrs`、`children`の順に出力します。
`ns`は読みません。名前空間宣言は`attrs`から出力されます。

* `tag`は`String`でなければなりません。`attrs`と`children`は省略（または`nil`）できます。
  ある場合、`attrs`は値が`String`・`Long`・`Float`・`Bool`の`Object`、`children`は
  要素と`String`の`Array`でなければならず、それ以外は`TypeError`です。
* タグと`attrs`の各キーは`parse`が受け付ける名前（修飾名: 名前文字で書き、`:`は
  1つまでで両端には置かない）でなければならず、そうでなければ`TypeError`です。
  テキストと属性値にUTF-8でないバイト列や、XML文書に含められない文字（大半の
  制御文字）があれば`ValueError`です。
* 子の無い要素は`<tag/>`と書きます。
* テキストは`&`、`<`、`>`と復帰（`&#13;`）をエスケープします。属性値は`"`で囲み、
  `&`、`<`、`"`をエスケープし、タブ・改行・復帰を文字参照で書くので、どれも読み戻すと
  元のままになります。
* `indent > 0`は子要素を1つずつインデントした行に置きますが、対象は子がすべて要素である要素に
  限ります。テキストを1つでも持つ要素は中身全体を1行に保つので、インデントがテキストを
  変えることはありません。
* `declaration: true`は出力の先頭に`<?xml version="1.0" encoding="UTF-8"?>`と改行を
  置きます。
* 1000段を超えて入れ子になった要素は`parse`と同じく`ValueError`になります。

`parse`が返した任意の`e`について、2回のparseが同じ`keep_space`を使えば、`indent`の
有無にかかわらず`XML.parse(XML.stringify(e))`は`e`に等しくなります。

```culebra
inspect(XML.stringify({tag: 'point', attrs: {x: 1, y: 2.5, note: 'a "b"'}}))  # => '<point x="1" y="2.5" note="a &quot;b&quot;"/>'
let page = XML.parse('<page><head><title>Hi</title></head><p>Say <b>hi</b></p></page>')
println(page.stringify(indent: 2, declaration: true))
# => |
# <?xml version="1.0" encoding="UTF-8"?>
# <page>
#   <head>
#     <title>Hi</title>
#   </head>
#   <p>Say <b>hi</b></p>
# </page>
```

---

## 26. `SQLite`

[SQLite](https://sqlite.org) による組み込みSQLデータベース（amalgamationを
vendor同梱・コンパイル済みで、システムライブラリ不要）。`SQLite.open`は
ステートフルな**Database**ハンドルを返します。高レベルの`execute` / `query` /
`transaction`が日常的なCRUDを、`prepare`が返す再利用可能な**Statement**
ハンドルがホットループを担います。どちらのハンドルもスコープを抜けると確定的に
クローズされるので、明示的な`close` / `finalize`は任意です。

| 関数 | 結果 |
| --- | --- |
| `SQLite.open(path: String) -> Database` | DBを開く（無ければ作成）。`":memory:"`でインメモリ |
| `SQLite.version() -> String` | リンクされたSQLiteライブラリのバージョン（例`"3.53.2"`） |

### Database

| メソッド | 結果 |
| --- | --- |
| `db.execute(sql: String, params = nil) -> Long` | 文を1つ実行。影響行数を返す |
| `db.query(sql: String, params = nil) -> Array<Object>` | クエリを実行。各行は列名をキーとする`Object` |
| `db.prepare(sql: String) -> Statement` | 再利用可能な文をコンパイル |
| `db.transaction(fn: Function) -> Any` | `BEGIN` → `fn`実行 → `COMMIT`。throwされると`ROLLBACK`して再送出 |
| `db.close()` | 接続を閉じる（スコープ離脱時にも自動実行） |

### Statement

| メソッド | 結果 |
| --- | --- |
| `stmt.run(params = nil) -> Long` | 実行（INSERT/UPDATE/DELETE）。影響行数を返す |
| `stmt.query(params = nil) -> Array<Object>` | クエリを実行し行を収集 |
| `stmt.finalize()` | 文を解放（スコープ離脱時にも自動実行） |

### パラメータ

`params`はSQLのプレースホルダを束縛します。**Array**は位置プレースホルダ
`?`を左から順に、**Object**は名前付きプレースホルダ`:name`（`@name` /
`$name`も可）をキーで束縛します：

```culebra
# doctest: skip
db.execute("INSERT INTO users VALUES (?, ?)", [1, "Alice"])
db.query("SELECT * FROM users WHERE id = :id", {id: 1})
```

### 型マッピング

値は、読み出し時は列の実行時型で、書き込み時はculebra値の型で対応づけられます：

| SQLite | Culebra |
| --- | --- |
| INTEGER | `Long` |
| REAL | `Float` |
| TEXT | `String` |
| BLOB | `String`（生バイト列） |
| NULL | `nil` |

書き込み側では`Bool`は`0` / `1`として束縛されます。それ以外の型（`Array`・
`Object`・関数など）の束縛は`TypeError`です。SQLエラーや制約違反はSQLite自身の
メッセージを載せた`SQLiteError`を送出します：

```culebra
let db = SQLite.open(":memory:")
db.execute("CREATE TABLE users (id INTEGER, name TEXT)")
db.execute("INSERT INTO users VALUES (?, ?)", [1, "Alice"])

let rows = db.query("SELECT * FROM users")
inspect(rows[0]["name"])  # => 'Alice'

# 再利用可能なプリペアド文
let ins = db.prepare("INSERT INTO users VALUES (?, ?)")
for u in [[2, "Bob"], [3, "Carol"]] {
  ins.run(u)
}
ins.finalize()

# all-or-nothing
db.transaction(fn () {
  db.execute("UPDATE users SET name = 'Bob!' WHERE id = 2")
})

let r = try {
  db.query("SELECT * FROM missing")
  nil
} catch e {
  e
}
inspect(r.kind)  # => 'SQLiteError'

db.close()
```

Database / Statementハンドルは生成したスレッド（isolate）に紐づきます。`Sendable`
ではなく、`Isolate` / `Channel`境界を越えて渡せません。トランザクションはネスト
できません（必要なら`SAVEPOINT`を直接使ってください）。

---

## 27. `Canvas`

小さなゲームやピクセルグラフィックス向けのイミディエイトモード2Dフレーム
バッファです。フレームを描き、`present`で提示し、入力をポーリングして繰り返します。
色はpacked RGBA `Long`、バッファは任意サイズです（WASM-4流の160×160が典型）。
WASM PlaygroundではCanvasプログラムは**Canvasタブ**で動きます。フレームは
`<canvas>`に表示され、キーボード / ポインタが入力になり、音（[`Audio`](#40-audio)）は
WebAudioで鳴ります。ネイティブではmacOS・Linux・Windowsで（`Scene`と同じvendored静的
raylib + SDL3を使い）**実際のデスクトップウィンドウを開きます**。Linuxでの
ビルドにはSDL3が挙げるビルド依存が必要です。configureが探すX11 / 音声のヘッダが
無いとSDL3のconfigureが失敗するので、入っていないマシンでは
`-DCULEBRA_ENABLE_CANVAS_WINDOW=OFF`でconfigureします。Windowsでは追加の
パッケージは不要で、SDL3のWin32バックエンドが要るヘッダはmingw-w64の
ツールチェーンに揃っています。できたバイナリはどこでも動きます。SDL3は
X11/GL/音声（Windowsなら`opengl32.dll`など）を初回使用時に読み込むので、
ウィンドウビルドでもロード時のライブラリ依存は増えず、
ディスプレイの無いサーバでも問題なく起動します。
各`present`はフレームをアップロードし、最近傍で見やすい
サイズに整数倍拡大し、60fpsでvsyncまでブロックします。キーボードとマウスが
`Canvas.buttons` / `Canvas.mouse`になり、ウィンドウを閉じると（クローズボタン、
またはスクリプト自身の`Canvas.quit()`）`run`ループが終わります。Escはここでは
ただのキー（`Canvas.key`参照）であり、組み込みの終了操作ではありません。
**ヘッドレスは宣言するもので、推測されるものではありません**。
ウィンドウバックエンド無しのビルド、および`CULEBRA_CANVAS_HEADLESS`が
空・`0`・`off`以外に設定された実行は**ヘッドレス**になります。ピクセル / スプライト操作は同一に
動きますが（振る舞いはVM / JIT / AOTで一致し、`Canvas.get_pixel`で検証できます）、
何も表示されず、入力は「ボタンなし」を返します。この環境変数は、
ディスプレイの無いサーバや（`just`の全レシピがexportするので）テストスイートが
ウィンドウ対応バイナリを走らせる方法です。`-DCULEBRA_ENABLE_CANVAS_WINDOW=OFF`は
さらに踏み込んでraylib自体をビルドから外します。どちらも宣言していないウィンドウ
ビルドがウィンドウを開けない場合（ディスプレイ無し・使えるGL無し）は、黙って
ヘッドレスのふりをするのではなく、最初の`present`でこの環境変数を案内する
`RuntimeError`を送出します。

### 色

`Canvas.rgba(r, g, b, a = 255) -> Long`は0–255の4チャンネルを1つの`Long`
に詰めます（バイト順`[r, g, b, a]`）。すべての描画呼び出しがこの色を取り、
**アルファは合成されます**。255は不透明に描き、0は何も描かず、その間は図形が
既存の内容の上にブレンドされます（整数source-over。色チャンネルごとに
`(src*a + dst*(255-a) + 127) / 255`で、3 backendで丸めが一致し、不透明な
バッファは不透明のままです）。`rgba(0, 0, 0, 128)`は半暗のオーバーレイで、
2回描けば2回暗くなります。例外は2つあります。`clear`は全ピクセルを与えた値で
**置き換え**ます（フレームのリセットであって薄塗りではありません）。`set_pixel`は
値をそのまま格納し、`get_pixel`と対になります（透過を書き込むのはこの2つの
役目です）。

`Canvas.rgb_to_hsv(r, g, b) -> Tuple`と`Canvas.hsv_to_rgb(h, s, v) -> Tuple`
は2つの色モデルを変換します。RGB側は`rgba`と同じ0–255チャンネル、HSV
側は色相/彩度/明度それぞれ`0.0..1.0`です。パレットを**派生させる**場面は
HSVの出番で、彩度を上げる・明暗ペアを近づける・色相をずらす、といった操作
はどれもHSVでは1行の式になりますが、RGBにはそれに相当する単純な式がありません。
`Canvas.hsv(h, s, v, a = 255) -> Long`は結果をそのまま詰めます。`rgba`と
対になる形です。

```culebra
inspect(Canvas.rgb_to_hsv(255, 0, 0))                         # => (0.0, 1.0, 1.0)
inspect(Canvas.hsv_to_rgb(0.0, 1.0, 1.0))                     # => (255, 0, 0)
inspect(Canvas.hsv(0.0, 1.0, 1.0) == Canvas.rgba(255, 0, 0))  # => true

# 基本色を HSV で 40% 彩度アップしてから詰める
let (h, s, v) = Canvas.rgb_to_hsv(180, 140, 200)
inspect(Canvas.hsv(h, Math.min(1.0, s * 1.4), v))  # => 4291327148
```

2つは0–255のグリッド上で厳密に往復します。`hsv_to_rgb`は各チャンネルを
丸めるので、`rgb_to_hsv`の結果をそのまま`hsv_to_rgb`に戻すとどの入力
でも元の`r, g, b`に一致します。見た目が近いだけの近似ではありません。

### 描画

| 関数 | 効果 |
| --- | --- |
| `Canvas.init(w, h)` | フレームバッファを確保（またはリサイズ）する。`Canvas.run`が代わりに行う |
| `Canvas.clear(color)` | 描画先全体を`color`で置き換える（合成なし） |
| `Canvas.set_pixel(x, y, color)` | 1ピクセルをそのまま格納（範囲外は無視） |
| `Canvas.get_pixel(x, y) -> Long` | ピクセルを読む（範囲外は0）— ピクセル読み戻しの当たり判定用 |
| `Canvas.rect(x, y, w, h, color, fill = true)` | 矩形（クリップ） |
| `Canvas.line(x1, y1, x2, y2, color)` | 線分（両端点を含む） |
| `Canvas.circle(cx, cy, r, color, fill = true)` | `(cx, cy)`中心の円 |
| `Canvas.ellipse(cx, cy, rx, ry, color, fill = true)` | 軸ごとの半径を持つ楕円 |
| `Canvas.triangle(x1, y1, x2, y2, x3, y3, color, fill = true)` | 三角形 |
| `Canvas.polygon(points, color, fill = true)` | 平坦な頂点列からの多角形 |
| `Canvas.width()` / `Canvas.height() -> Long` | 現在の描画先の寸法 |
| `Canvas.to_png() -> String` | 現在の描画先のピクセルをPNGバイト列で返す |
| `Canvas.present()` | フレームを提示（下記ループ参照） |

フレームバッファとスプライトレジストリは1つのisolateのもので、最初に触れた
isolate（描画でも`width`/`get_pixel`のような読み取りでも）が持ち主になります。
2つ目のisolateは競合させる代わりに拒否され、空のキャンバス（ピクセルも
スプライトハンドルも無い）を見ます。エラーを報告できる呼び出しは理由を返します。`init`と
`draw_to`/`to_png`は`RuntimeError`です。他のisolateが一度も触れていなければ、
持ち主がworkerでも構いません。

すべての図形は`fill: false`で、塗りの代わりに1ピクセル幅の輪郭を描きます。
`rect`は同じ塗りの最外周リング、`circle` / `ellipse`はつながった縁、
`triangle` / `polygon`は`line`で描いた辺の閉じた連鎖です（半開区間の塗りと
違い頂点を含みます）。`line`は長軸を1ピクセルずつ歩き、短軸座標を最近傍に
丸めます。先に端点をソートするので、`line(a, b)`と`line(b, a)`は同一の
ピクセルを描きます。半径`r`の円は中心行で`2r + 1`ピクセルにわたり
（`(cx ± r, cy)`が円周上に乗ります）、半径0は1ピクセルです。負の半径は何も
描きません。

位置とサイズの引数はすべて`Long|Float`です。`Float`は −∞ 方向に丸める（ピクセル
*n* が`[n, n+1)`を覆う）ので、隣接するスパンは隙間なく敷き詰まり、負の座標は
0列目に吸着せず範囲外のままになります。非有限値と範囲外の値は例外を投げず飽和し、
`Math.nan`は0になります。これにより、位置を浮動小数で計算するプログラム（投影、
スクロールオフセット）は1つずつ丸めずそのまま渡せます。色 / blitフラグ /
アルファ / スプライトハンドル、フレームバッファとスプライトの寸法
（`Canvas.init`、`Canvas.run`、`Sprite.new` / `blank`）、`Canvas.text`の
`scale`は`Long`のままです。

`Canvas.polygon`の`points`は平坦な`[x0, y0, x1, y1, …]`の頂点列（3頂点
以上、他の座標と同じくLongかFloat）で、輪郭は自動で閉じます。末尾の半端な1個
は無視されます。塗りはeven-odd規則なので、凹んだ輪郭は見たとおりに凹みます。
`Canvas.triangle`は同じ塗りを3頂点で直接書く形で、慣習的な形状呼び出し
（raylib / SDL / GPUラスタライザはいずれも3頂点を取ります）に合わせるとともに、
ホットパスで呼び出しごとに`Array`を作らずに済みます。`Canvas.circle`は半径を
1つにした`ellipse`です。どちらも各行の半幅を正確な整数平方根で求めるので、
どのbackendでも同一の曲線になります。

行とスパンは`rect`と同じ半開区間で、行は「その行を縦スパンに含む辺」に属し、
塗るスパンは`[xl, xr)`です。したがって辺を共有する図形は継ぎ目なく、二重描画もなく
敷き詰まります（矩形を対角線で2つの三角形に切ると、ラスタライズ結果は元の矩形に
正確に戻ります）。補間は全て整数なので、どのbackendでも同一の形になります。座標は
±2³⁰ のガードバンドに飽和するので、どんな入力でも桁あふれしません。

### ウィンドウ

ウィンドウはデスクトップビルドが実際に開いたときにだけ存在します。ヘッドレスと
ブラウザには無く、下の入口はそこでは何もしません。`Canvas`はまずフレーム
バッファであり、ここだけがOSの持ち物です。

| 関数 | 効果 |
| --- | --- |
| `Canvas.title(name)` | ウィンドウ名を設定。ループが始まる前に呼ぶ |
| `Canvas.toggle_fullscreen()` | フルスクリーンを切り替える |
| `Canvas.fullscreen() -> Bool` | 今フルスクリーンかどうか |
| `Canvas.resizable(enabled)` | OSウィンドウをドラッグで拡大縮小できるようにする |
| `Canvas.resized() -> Bool` | このフレームでウィンドウのピクセルサイズが変わったか |
| `Canvas.show_cursor()` / `Canvas.hide_cursor()` | OSマウスカーソルを表示 / 非表示にする |
| `Canvas.cursor_hidden() -> Bool` | 今カーソルが隠れているか |
| `Canvas.clipboard() -> String` | OSクリップボードを読む |
| `Canvas.set_clipboard(text)` | OSクリップボードに書く |
| `Canvas.quit()` | ウィンドウを閉じ、クローズボタンと同じ形で`run`のループを終える |
| `Canvas.can_quit() -> Bool` | 閉じられる実ウィンドウがあるか |

ブラウザで何もしないのは未実装ではなく方針です。タブのタイトルはキャンバスを
載せているページのものであって、その上で動くプログラムのものではありません。
上の他の項目もすべて同じ理由でブラウザとヘッドレスではno-opです。そこには
影響を与えるべきOSウィンドウがそもそも無いからです。

ウィンドウの状態は、タイトルと同じくウィンドウが開く前から設定できます。
`Canvas.run`より前に呼んだ`resizable`、`toggle_fullscreen`、`hide_cursor`は
覚えておかれ、ウィンドウが開くときに適用されます。それまでの`fullscreen()`と
`cursor_hidden()`は、求められた状態を返します。どれもウィンドウを開きません。
開いた後の`fullscreen()`はOSから見たウィンドウの状態を返すので、ユーザーが自分で
フルスクリーンにしたウィンドウ（macOSの緑のボタンや、`resizable`なウィンドウに
出るWindow > Enter Full Screen（Ctrl+Cmd+F））もフルスクリーンと読め、次の
`toggle_fullscreen()`で元に戻ります。

`Canvas`のウィンドウは通常固定サイズです。`resizable`はOSウィンドウ自体を
ドラッグできるようにするだけで、フレームバッファ自身の論理解像度は追従しま
せん — `resized()`は、スクリプトが自分でそれに反応する（新しいサイズで
`init()`し直す、自前のUIをreflowする、あるいは無視する）ための、その1フレーム
だけ立つエッジです。`quit()`は、ウィンドウ自身のクローズボタンが`run`のループ
を止めるのと同じ合図を1フレーム遅れで送ります。`can_quit()`は閉じられる
ウィンドウがそもそもあるかを返すので、ゲームは「終了しますか？」という
プロンプトを出す意味があるかどうかを、実際に出す前に判断できます。

### スプライト

`Canvas.Sprite.new(pixels, w, h, palette = nil)`はスプライトを一度アップロード
し、毎フレーム安価にblitできるハンドルを返します。`pixels`は行優先の平坦配列で、
packed RGBA `Long`、または`palette`を与えたときはそのパレットへのインデックス
（コンパクトなインデックスカラー画像）です。完全透過のソースピクセルはスキップされ
（形マスク）、部分透過のピクセル（PNGのアンチエイリアス縁）は既存の内容に
ブレンドされるので、スプライトは合成されます。スプライトのピクセルは最後の参照が
消えたときに解放されます。

`Canvas.Sprite.new(png: String)`は代わりにPNGのバイト列をデコードします。`String`
はバイト列なので、例えば画像ファイルの`FS.read`をそのまま渡せます。サイズは画像から
得るので、データ以外に渡すものはありません。`Canvas.Sprite.from_png(data)`は、
呼び出し側で意図が読める名前を付けた同じものです。グレースケール / パレット（`tRNS`込み）/
トゥルーカラー / 16bit/chのいずれもフレームバッファと同じpacked RGBAになります。
デコードできない入力は`ValueError: not a valid PNG image`です。

| メソッド | 効果 |
| --- | --- |
| `sprite.draw(x, y, flip_x = false, flip_y = false, transpose = false)` | スプライト全体を`(x, y)`にblit。`transpose`はX/Y入替（対角反射 — flipと組み合わせれば90° 回転） |
| `sprite.draw_sub(x, y, sx, sy, sw, sh, flip_x = false, flip_y = false, transpose = false)` | サブ矩形をblit（スプライトシート用） |
| `sprite.draw_scaled(x, y, w, h, flip_x = false, flip_y = false, smooth = false, alpha = 255)` | `(x, y)`の`w`×`h`矩形に、収まるようリサンプルしてblit |
| `sprite.draw_sub_scaled(x, y, w, h, sx, sy, sw, sh, flip_x = false, flip_y = false, smooth = false, alpha = 255)` | 同じくサブ矩形から |
| `sprite.to_png() -> String` | スプライトのピクセルをPNGバイト列で返す（`from_png`の逆） |
| `sprite.width()` / `sprite.height()` | スプライト寸法 |

拡縮blitのサンプリングは最近傍なので、ドット絵を拡大しても輪郭は鮮明なままです。
`smooth`は縮小時にソースをボックス平均します（どちらの軸も縮小しないときは無視）。
拡縮版に`transpose`はありません。`alpha`（0–255）はblit全体をスケールします。各
ピクセルは自身のソースアルファ × `alpha`で合成されるので、不透明なスプライトの
`alpha: 128`は半分ブレンド、その中の半透明の縁ピクセルは4分の1でブレンド
されます。完全透過のソースピクセルは直接サンプルされてもボックス平均されても
スキップされ、寄与しません。転送先・転送元の矩形の辺が非正なら何も描きません。

スプライトとフレームバッファの負の辺は0として扱います。画像に収まらない大きさ
（`w * h * 4`バイトが2 GiB以上）は`ValueError`です
（`Canvas.Sprite: 24000x24000 is too large`。`Canvas.init` / `Canvas.run`では
`Canvas.init: …`）。

### オフスクリーン描画

`Canvas.Sprite.blank(w, h, color = 0)`は空のスプライトを作り、
`Canvas.draw_to(sprite, fn () { ... })`はクロージャの間だけすべての描画
呼び出しをそこへ向けます。`clear`、図形、`text`、他スプライトの`draw`、
さらに`Canvas.width()` / `height()`と`get_pixel`も描画先に従うので、
中央寄せのコードはオフスクリーンでもそのまま動きます。`present()`は常に
フレームバッファを表示します。前の描画先はどの脱出経路でも（throwでも）
復元され、`draw_to`は呼び出しスタックのようにネストします。

```culebra
# doctest: skip
let bgd = Canvas.Sprite.blank(320, 240)
Canvas.draw_to(bgd, fn () {
  # 背景は一度だけ描く…
  Canvas.clear(sky)
  for i in 0..50 {
    Canvas.circle(Random.int(0, 320), Random.int(0, 240), 2, star)
  }
})
Canvas.run(320, 240, fn () {
  bgd.draw(0, 0)  # …毎フレームは blit 1 回
  true
})
```

スプライトを自分自身に描くこと（blitが自分の書き込みを読んでしまいます）は
`ValueError`になります。いま描画先になっているスプライトの解放も拒否されますが、
`__drop__`のエラーは投げられずログに出るので、プログラムには標準エラーへの
`__drop__: cannot free the sprite currently drawn to`が見え、呼び出しは`nil`を返します。
どちらも他のCanvasエラーと同じくbackend対称です。

### 画像の保存

`sprite.to_png()`と`Canvas.to_png()`はPNGバイト列を返すので、書き出しは
その結果を`FS.write`するだけ、読み戻しは既存の`from_png`です。
`Canvas.to_png()`は`width` / `height` / `get_pixel`と同じく **現在の描画先**
に追随します — `draw_to`の中なら描画中のスプライト、外ならframebuffer。

```culebra
# doctest: skip — 隣にファイルを書く
Canvas.init(320, 240)
Canvas.clear(Canvas.rgba(24, 24, 32))
Canvas.circle(160, 120, 40, Canvas.rgba(240, 180, 90))
FS.write("shot.png", Canvas.to_png())  # スクリーンショット

let tile = Canvas.Sprite.blank(16, 16)  # オフスクリーンで描いてもよい
Canvas.draw_to(tile, fn () {
  Canvas.clear(Canvas.rgba(80, 200, 120))
})
FS.write("tile.png", tile.to_png())
```

出力は8bit truecolor + アルファ、`IDAT`は1個で、各行はスコアが最小に
なるフィルタで符号化されます。平坦でディザのかかったピクセルアートなら
専用エンコーダに近いところまで縮みます。ピクセルが1つもない画像
（`Canvas.init(0, 0)`）と、解放済みのスプライトハンドルはどちらも
`ValueError`です。

### テキスト

`Canvas.text(s, x, y, color, scale = 1)`は内蔵8×8ビットマップフォント
（WASM-4ランタイムのフォント、印字可能ASCII 32–126の大文字・小文字を収録、
範囲外の文字はスキップ）で`s`を描きます。フォントの各ピクセルは`scale`×`scale`
のブロックになり、送りも1文字`8 * scale` pxで追随します。`scale: 2`が
タイトル画面サイズです。非正のscaleは何も描きません。
`Canvas.text_width(s, scale = 1) -> Long`はピクセル幅を返します（中央寄せ /
右寄せ用）。

### TTFフォント

`Canvas.Font(data)`はTTF/OTFのバイト列をパースしてハンドルを返します。
`data`にはフォントファイルの`FS.read`や、AOTバイナリへ焼き込める
`Dir.embedded(...).read(...)`が使えます（`Sprite.from_png`のアセットと
同じ要領です）。`Sprite`と違い`Font`はサイズを固定しません。サイズは
描画のたびに引数で渡すので、1つの`Font`がプログラム内で使う全サイズを兼ねます。
ラスタライズ済みグリフは内部で(font, codepoint, size)ごとにキャッシュされます。
stb_truetypeがパースできないものは`ValueError: not a valid TTF/OTF font`を送出
します。**信頼できるソースのフォントのみ読み込んでください。**大半のTTF/OTFパーサ同様、
stb_truetypeは壊れたファイル内部のオフセットを範囲チェックしません。

| メソッド | 効果 |
| --- | --- |
| `font.draw(s, x, y, color, size)` | `s`を`(x, y)`（視覚上の左上）起点に`color`・`size` pxで描く |
| `font.draw_screen(s, x, y, color, size)` | 同じものを、フレームが実際に表示される解像度で描く |
| `font.text_width(s, size) -> Long` | `size`で`s`が占めるピクセル幅(中央寄せ/右寄せ用) |
| `font.ascent(size) -> Long` | `size`でのベースラインからの上端ピクセル数 |
| `font.advance(codepoint, size) -> Long` | `size`での1コードポイント分の送り幅 |

`draw`は`s`中の全Unicodeスカラー値を歩きます(内蔵ビットマップフォントの`text`はASCII
限定の`.bytes()`ベースですが、こちらはフルUnicodeです)。各グリフはアンチエイリアス付き
で描かれ、他の描画呼び出しと同じアルファブレンドを通るので、部分的にしか覆われて
いないピクセルは完全なon/offでなく`color`へ向かってブレンドされます。フォントに無い
コードポイントはスキップされず、フォント自身の`.notdef`グリフへフォールバックします。
kerningはありません。送り幅は各グリフ自身の幅の和です。
hintingもありません。これは欠落でなく意図的な選択です。hintingを入れるとグリフ形状が
hintingエンジン自体の丸め処理に依存してしまうため、`Canvas.Font`はnative・ブラウザ・
headlessの全backendで同じ結果を目指す、他の全Canvas primitiveと同じ立場を取っています。

```culebra
# doctest: skip
let font = Canvas.Font(FS.read("assets/roboto.ttf"))
Canvas.run(320, 240, fn () {
  Canvas.clear(Canvas.rgba(20, 20, 24))
  font.draw("Score: 42", 8, 8, Canvas.rgba(255, 255, 255), 16)
  true
})
```

#### ディスプレイ解像度でのテキスト描画

フレームはフレームバッファをnearest-neighborで拡大して表示されます。スプライトや
ビットマップフォントにはこれが正しいのですが、グリフのアンチエイリアスされた縁は
ブロック状に拡大されてしまいます。**`font.draw_screen`**は`draw`と同じ引数を同じ
座標系で取り、描かれる位置も`draw`と同じですが、フレームが実際に表示されるサイズで
ラスタライズし、フレームの中でなく上に合成します。そのため、ウィンドウサイズやPlaygroundの
ペイン幅がいくつでもシャープなままです。呼び出しは名前を変えるだけで切り替わり、
`text_width`・`ascent`・`advance`はどちらにも同じように使えます。

画面レイヤーがフレームバッファと別であることから、次の2点が導かれます:

- **毎フレームクリアされる。** フレームバッファは`present()`をまたいで残るので
  描画を積み重ねられますが、画面テキストは毎フレーム描き直す必要があります(`Canvas.run`
  のtickなら元々そうしています)。これは必然で、グリフはアンチエイリアス付きなので
  フレームごとに自分自身の上へ合成し続けると縁がどんどん濃くなってしまいます。
- **`Canvas.to_png()`には写らない。** `to_png`は描画ターゲットを読むもので、画面
  レイヤーはターゲットではありません。フレームバッファへの描画をスプライトへ振り替える
  `Canvas.draw_to`の影響も受けません。保存する画像に入れたいテキストには`draw`を
  使ってください。

ネイティブウィンドウでは、ウィンドウの公称サイズでなくディスプレイの実ピクセル密度で
ラスタライズします。2x(Retina/HiDPI)の画面では640x380のウィンドウは実際には1280x760
ピクセルで、テキストはそのサイズで描かれます。Playgroundも同じで、ペインが表示されて
いる幅にブラウザのデバイスピクセル比を掛けたサイズで描きます。拡大先の
ディスプレイが無い場合(headless、あるいはウィンドウを開けなかった場合)はスケールが
1になり、`draw_screen`は`draw`とまったく同じ位置に描きます。

### 入力

入力は毎フレームのポーリングです（イベントキューでなく現在の状態を反映します）。

| 関数 | 結果 |
| --- | --- |
| `Canvas.buttons() -> Long` | 押下中ボタンのビットマスク |
| `Canvas.mouse() -> Object` | フレームバッファ座標の`{x, y, buttons}` |
| `Canvas.key(name) -> Bool` | 名前で指したキーが今押されているか |
| `Canvas.key_queue() -> Array` | このフレームのキー押下（名前）を引き取る |
| `Canvas.typed() -> String` | ユーザーが打った文字を引き取る |
| `Canvas.wheel() -> Float` | 前フレームからのマウスホイール垂直方向の変化量 |

ボタンビットは定数`Canvas.LEFT` / `RIGHT` / `UP` / `DOWN`（矢印キー、および
第2のセットとしてWASD）と
`Canvas.A` / `B`（アクションキー。`A`はSpace/Z、`B`はX）です。エッジ検出には
`Canvas.Input.new()`が前フレームを覚えます:

| メソッド | 結果 |
| --- | --- |
| `input.update()` | このフレームのボタンをサンプル（毎フレーム1回） |
| `input.down(btn) -> Bool` | 今押されている |
| `input.pressed(btn) -> Bool` | **このフレーム**に押された（フラップのトリガ） |

6ボタンの外側では、`Canvas.key`が任意のキーを名前で報告します。**`Term.poll`
と同じ語彙**なので、キー処理コードは2つのnamespace間をそのまま移動できます:
印字可能文字（`"a"`、`" "`、`"-"`）か特殊キー名（`"up"` / `"down"` / `"left"` /
`"right"`、`"enter"`、`"escape"`、`"tab"`、`"backspace"`、`"insert"`、
`"delete"`、`"home"`、`"end"`、`"pageup"`、`"pagedown"`、`"f1"`…`"f12"`）。
`" "`の読みやすい別名として`"space"`も受け付けます。未知の名前は単に
押されていない扱いです。英字はShiftに関係なく物理キーを指します（`"a"`が両方の
ケースを覆います）。`"shift"`、`"ctrl"`、`"alt"`、`"cmd"`は、それぞれ左右どちらかのキーが押されている間、
押されている扱いです（MacのキーボードではOptionがAlt、`"cmd"`はCommandで、ほかでは
WindowsキーやSuperキーです）。Termではshift、ctrl、altがキーイベントの`shift`、
`ctrl`、`alt`欄で報告され、cmdは端末が送りません。テンキーのキーは本体の同じキーの
名前で、端末と同じく読みます。テンキーの0は`"0"`、Enterは`"enter"`、`+`は`"+"`です。

`Canvas.key_queue()`は前回呼び出し以降に押されたキーを返します（エッジイベントで、
押しっぱなしでリピートさせないバインディング用です）。1つの名前の2つのキーは、最初の
1つが押されたときに1回だけ押されます（2つ目のShiftや、0を押したままのテンキーの0は
何も足しません）。`Canvas.typed()`は打たれた
文字（Shift / 配列 / IME適用済み）を返します。名前入力画面が読むのはこちらです。
どちらも破壊的に引き取り、上限は256件（古い方から溢れます）なので、フレームごとに
1箇所で呼んで結果を配ってください。ネイティブでは最初の`typed()`呼び出しが
プラットフォームのテキスト入力を有効化するので、キーだけをポーリングする
プログラムがIMEポップアップを見ることはありません。ヘッドレスでは何も押されず
キューは空です。

`wheel()`の正の値はユーザーから遠ざかる向き（上スクロール / ズームイン）
で、ブラウザの`-deltaY`の符号規則に合わせています。

### ゲームパッド

| 関数 | 結果 |
| --- | --- |
| `Canvas.pad_available(index = 0) -> Bool` | `index`にゲームパッドが接続されているか |
| `Canvas.pad_axis(axis, index = 0) -> Float` | 軸の値。スティックは-1〜1で中央が0、トリガーは離して-1、引ききって1 |
| `Canvas.pad_held(button, index = 0) -> Bool` | ボタンが今押されているか |
| `Canvas.pad_pressed(button, index = 0) -> Bool` | **このフレーム**に押されたか |
| `Canvas.pad_name(index = 0) -> String` | パッドが報告する名前 |
| `Canvas.pad_rumble(left, right, sec, index = 0)` | 両モーターを強さ0–1で`sec`秒振動させる |
| `Canvas.pad_mappings(db) -> Bool` | バンドル済みDBに無いパッド用の`SDL_GameControllerDB`追加行を読み込む |

`index`（0–3）はどのパッドかを選びます。単一コントローラの一般的なケースなら0、
ローカルマルチプレイならそれ以外を使います。`pad_pressed`は`buttons()`に対する
`input.pressed`と同じ「このフレームだけのエッジ」ですが、raylibがネイティブに
追跡しているため`update()`や前フレーム状態の管理は不要です。ボタン・軸の番号は
raylib自身の`GamepadButton` / `GamepadAxis`の値で、スクリプトがその番号を
知らずに済むよう名前が付けられています:

| ボタン | 軸 |
| --- | --- |
| `Canvas.PAD_UP` / `RIGHT` / `DOWN` / `LEFT`（十字キー） | `Canvas.AXIS_LX` / `LY`（左スティック） |
| `Canvas.PAD_Y` / `B` / `A` / `X`（フェイスボタン、Xbox命名） | `Canvas.AXIS_RX` / `RY`（右スティック） |
| `Canvas.PAD_LB` / `LT` / `RB` / `RT`（肩ボタン / トリガー） | `Canvas.AXIS_LT` / `RT`（アナログトリガー） |
| `Canvas.PAD_SELECT` / `GUIDE` / `START` | |
| `Canvas.PAD_L3` / `R3`（スティック押し込み） | |

`pad_rumble`は触覚フィードバックの無いbackend/パッド（macOSのXboxパッドは
それを駆動するAPIが無い）では黙って何もしません。ゲームパッドの状態は
ブラウザとヘッドレスでは利用できず、`pad_available`は常に`false`です。

### ジョイスティック

SDLのマッピングDBに載っていない機器（フライトスティック、ヨーク、スロットル、
ラダーペダル）はゲームパッドではないので、`pad_*`のスロットには入りません。
`joy_*`は、SDLが見えるすべてのジョイスティック（ゲームパッドを含む）を、機器自身の
軸・ボタン・ハットの番号（0から）で読みます。GLFWの`glfwGetJoystick*`やpygameの
`joystick`と同じ形です。値は生のままで、不感帯、曲線、割り当て直しはプログラムの側で行います。

| 関数 | 結果 |
| --- | --- |
| `Canvas.joy_count() -> Long` | 接続されているジョイスティックの数 |
| `Canvas.joy_name(index = 0) -> String` | 機器が報告する名前 |
| `Canvas.joy_guid(index = 0) -> String` | SDLの16進32桁のGUID。同じ機種なら同じ値で、割り当てのファイルの鍵に使える |
| `Canvas.joy_axes(index = 0) -> Long` / `joy_buttons(index = 0) -> Long` / `joy_hats(index = 0) -> Long` | 機器が持つ数 |
| `Canvas.joy_axis(axis, index = 0) -> Float` | 軸の値（-1〜1） |
| `Canvas.joy_held(button, index = 0) -> Bool` | ボタンが今押されているか |
| `Canvas.joy_hat(hat, index = 0) -> Long` | ハットのビット。1が上、2が右、4が下、8が左（斜めは2つ立つ。中央は0） |

`index`は接続の順番での機器の位置です。最後の機器より後の番号や、機器に無い軸・
ボタン・ハットは、0、`false`、`""`として読めます。ジョイスティックのボタンには
「このフレームだけのエッジ」はないので、前のフレームの`joy_held`と比べます。
ブラウザとヘッドレスでは`joy_count`は0です。

```culebra
# doctest: skip — reads a device
for i in 0..Canvas.joy_count() {
  println("{i} {Canvas.joy_name(i)}: {Canvas.joy_axes(i)} axes, {Canvas.joy_buttons(i)} buttons")
}
let pitch = Canvas.joy_axis(1)   # most sticks: axis 1 is forward/back
```

### 衝突判定

軸並行の重なり・内包判定。ネイティブ側の実装を持たない純粋なculebraコード:

| 関数 | 結果 |
| --- | --- |
| `Canvas.rect_overlap(x1, y1, w1, h1, x2, y2, w2, h2) -> Bool` | 2つの矩形が重なるか |
| `Canvas.circle_overlap(x1, y1, r1, x2, y2, r2) -> Bool` | 2つの円が重なるか |
| `Canvas.point_in_rect(px, py, x, y, w, h) -> Bool` | 点が矩形の内側にあるか |
| `Canvas.point_in_circle(px, py, cx, cy, r) -> Bool` | 点が円の内側にあるか |

`rect`側の`(x, y, w, h)`引数は`Canvas.rect`自身の規約（左上座標とサイズ）
に合わせてあるので、スプライトの当たり判定ボックスと描画する矩形とで
同じ数値をそのまま使い回せます。

### 音声

Canvasは音声を持ちません。音は名前空間[`Audio`](#40-audio)で、Canvasのプログラムも
ほかのプログラムと同じようにそれを使います。

### ゲームループ

`Canvas.run(w, h, tick, frames = 600)`は`w`×`h`のフレームバッファを用意し、
`tick()`を毎フレーム呼んで各回のあとにpresentします。`tick`が`false`を返すと
停止します（例: プレイヤーが終了）。対話的なPlaygroundビルドでは`present()`が
ブラウザの次のアニメーションフレームを待つので、ループは自らペーシングし、協調的に
譲ります。それ以外の場合は`frames`後に停止するので、誰も終われない実行が無限に回り
続けることはありません。無制限に回り続けるには両方の条件が要ります。フレームが実際に画面へ
届いていること（ウィンドウバックエンド無しのビルド、`CULEBRA_CANVAS_HEADLESS`、
ディスプレイの無いマシンはいずれも該当しません）と、実行が対話的であること（パイプ
されたネイティブ実行と非JSPIブラウザは該当しません）です。端末からのヘッドレス実行は
後者しか満たさず（何も表示せず、入力も受けず、閉じるボタンも無い）、他の
自動実行と同じように上限が掛かります。

```culebra
# doctest: skip — ウィンドウを開く
let red = Canvas.rgba(220, 60, 60)
mut x = 0
Canvas.run(160, 160, fn () {
  Canvas.clear(Canvas.rgba(20, 24, 40))
  Canvas.rect(x, 76, 8, 8, red)
  x = (x + 2) % 160
  true
})
```

`tick`のペースは目標フレームレート（既定60、ブラウザのループに合わせて
ある）にvsyncされているので、大半のゲームは以下の関数に触れる必要が
ありません:

| 関数 | 効果 |
| --- | --- |
| `Canvas.dt() -> Float` | 前回の`present()`からの経過秒数 |
| `Canvas.target_fps(n)` | フレームレートの上限を設定（0で無制限） |
| `Canvas.fps() -> Long` | 実測フレームレート |

`dt()`が意味を持つのは、vsyncされたtickが前提とする固定`1/60`の代わりに、
実際に経過した秒数でステップしたい`tick`だけです（このリポジトリ自身の
`lunar_lander.cul`の例がそうしています）。3つともネイティブ限定です —
ブラウザビルドはディスプレイ自身のアニメーションフレームに自らペーシングし、
ヘッドレスにはそもそもフレームレートが無いので、そこでは`dt()` / `fps()`は
`0`を返し、`target_fps`はno-opになります。

---

## 28. `Scene`

手続きジオメトリから組み立てる3D用のretained-modeレンダラです。ノードの
シーングラフ（プリミティブ（box / sphere / cylinder / plane）と手組みメッシュ）
を並べ、マテリアルとトランスフォームを与え、カメラを置いて描画します。
ライティングは物理ベース（metallic / roughnessマテリアル、2カスケード影付き
の指向性sun、sky / fog、SSAA・アンビエントオクルージョン・bloom・被写界深度の
post stack）なので、出力はフラットシェーディングのプリミティブ以上になります。

`Scene`は**ゲームエンジンではありません**。物理・当たり判定なし、モデルのimportなし
（ジオメトリは手続き生成か頂点単位の組み立て。テクスチャはプロセス内で描くか
PNGのバイト列から読みます）、スケルタルアニメーションなしです。狙いは*組み立てる*
3D（可視化、手続き的シーン、チェイスカメラ付きの車両 / フライトデモ）であって、
アセット駆動のゲームではありません。サーキットのメッシュ、チェイスカメラ、
ゲームパッド操作といったレーシングデモの形が、設計の基準になっています。

`Scene`は`Canvas`のウィンドウバックエンドを持つビルドには必ず入ります（macOS・
Linux・Windowsの既定で、リリースバイナリもこれを持ちます）。vendoredな静的SDL3 +
raylibを`Canvas`と共用し、`-DCULEBRA_ENABLE_SCENE=OFF`で外せます。`culebra build`
した`Scene`プログラムはraylibとSDL3を静的リンクし、macOS arm64で約5.1 MBになります
（`print`だけなら約0.4 MB）。フレームを
実際に描いて確認しているのはLinux（毎pushのCIがXvfb下で`tests/scene_api_test.sh`
を回し、全メソッドを両エンジンで呼びます）で、macOSとWindowsは手動で確かめています。
`View`にヘッドレスモードは無いので、`Canvas`と違い`Scene`プログラムはヘッドレスでもPlaygroundでも動きません。
ウィンドウ無しで動くのはCPU側の画像ベイカー`Scene.Image`だけです。

### View とフレームループ

`Scene.View.new(w, h, title)`はウィンドウを開きます。開けない場合
（使えるディスプレイ / GLが無い）は`RuntimeError`を送出します。`Canvas`と
違い、fallbackすべきヘッドレスモードはありません（`View`の観測可能な動作はすべて
GPUを必要とするためです）。位置とサイズは`Float`
（ワールド単位）、色は`0–255`の3または4チャンネル整数で、範囲外の
チャンネルは端に丸められます。1フレームは、
2Dオーバーレイ付きの3Dパス（`render_3d()` → オーバーレイ描画 → `present()`）
か、純2D（`begin_2d()` → 描画 → `present()`）のいずれかです。

| メソッド | 効果 |
| --- | --- |
| `view.target_fps(fps)` | フレームレート上限 |
| `view.closing() -> Bool` | 閉じるボタンが押された、または`quit()`が呼ばれた（trueまでループ） |
| `view.quit()` | スクリプトからループを終える。以降`closing()`はtrue |
| `view.dt() -> Float` | 前フレームからの秒数 |
| `view.width()` / `view.height() -> Float` | ウィンドウ寸法（ポイント） |
| `Scene.View.screen_scale() -> Float` | ウィンドウを開く前に、主ディスプレイでOSがプログラムに求める表示の拡大率（Windowsの175%なら1.75。X11も同じ。macOSのようにOSがポイントごと拡大する場合と、拡大していない場合は1） |
| `Scene.View.screen_width() -> Long` / `Scene.View.screen_height() -> Long` | そのディスプレイでウィンドウが使えるポイント数。タスクバー、またはメニューバーとDockを除く。ディスプレイが無ければ0 |
| `view.gpu() -> String` | ウィンドウを描いているGPUと、そのドライバの版。ドライバの言うとおりの文（`"Apple M2, 4.1 Metal - 88"`）で、ログや不具合の報告のためのもの。分岐には使わない |
| `view.display_density() -> Float` | ウィンドウが今あるディスプレイで、OSが1ポイントを縦横それぞれ何ピクセルで表示するか（Retinaでは2、1ポイントが1ピクセルなら1。下記） |
| `view.camera(px,py,pz, tx,ty,tz, ux,uy,uz, fov, shift_x = 0.0, shift_y = 0.0)` | 視点位置・注視点・upベクトル・垂直FOV・レンズのシフト（下記） |
| `view.render_3d()` | シーングラフを描画し、2Dオーバーレイ用にフレームを開く |
| `view.begin_2d()` | 純2Dフレームを開く（3Dパスなし） |
| `view.present()` | フレームを確定して提示 |
| `view.fullscreen(on)` / `view.is_fullscreen() -> Bool` | フルスクリーンの切替 / OSから見て現在フルスクリーンか（`resizable`なウィンドウはユーザーが自分でフルスクリーンにできる） |
| `view.resizable(on)` / `view.resized() -> Bool` | 端をドラッグしてのリサイズを許す / このフレームでサイズが変わったか |
| `view.size(w, h)` / `view.title(s)` | ウィンドウの寸法 / タイトルを設定 |
| `view.vsync(on)` | `present()`でディスプレイのリフレッシュを待つ |
| `view.cursor(on)` / `view.mouse_capture(on)` | ポインタの表示 / 非表示、ウィンドウに固定（マウスルック用） |
| `view.clipboard() -> String` / `view.set_clipboard(s)` | システムのクリップボード |
| `view.fps() -> Long` / `view.time() -> Float` | 実測フレームレート / ウィンドウを開いてからの秒数 |
| `view.supersample(n)` | ウィンドウの`n`倍で描いて縮小する（1–4。既定の2がアンチエイリアス） |
| `view.clip_planes(near, far)` | 3Dパスのクリップ面（メートル。既定2と8000。コックピットカメラは`near`を手前に） |

3Dのターゲットはウィンドウに追従します。リサイズやフルスクリーン切替が認識された
（その直後の`present()`）後のフレームは、古い解像度を引き伸ばすのでなく新しい
解像度で描かれます。

ウィンドウ・2Dレイヤー・マウスの寸法と位置はポイント単位で、ウィンドウは1ポイントを
1ピクセルとして描きます。`render_3d`のターゲット、`screenshot`、`render_target`を
`sprite`で貼ったものは、どれも`width()`・`height()`と同じピクセル数です。高密度の
ディスプレイでは、OSがさらに各ポイントをディスプレイの`display_density()` ×
`display_density()`ピクセルで表示するので、高さ`view.height()`ポイントのウィンドウは
画面の`view.height() * display_density()`行を占めます。画面の行数で自分のフレームの
大きさを決めるプログラムは、この値を掛けます。呼ぶたびにディスプレイに問い合わせるので、
別のディスプレイへ移したウィンドウは移った先の値を返します。移動ではポイント単位の
寸法は変わらないため、`resized()`はこれを報告しません。

WindowsとX11では、ユーザーが設定した拡大率にかかわらず1ポイントは1ピクセルです。960 × 540の
ウィンドウは、拡大率175%の4Kディスプレイでも同じピクセル数で開き、小さく見えます。
`Scene.View.screen_scale()`は、ウィンドウを開く前に読めるその拡大率です。タイトルバーの分を
除いた`screen_width()` × `screen_height()`に収まる範囲で、大きさに掛けてください。

### シーングラフ

`view.add_node()`は空ノードを追加します。`add_*`ヘルパーはジオメトリを追加して新しい
ノードを返します。ノードは入れ子（`node.add_node()`、`node.add_box()` …）にでき、
トランスフォーム系メソッドはfluentなので、部分木を1式で組めます。永続的な
ジオメトリは一度組んで、毎フレーム動かします。

| メソッド | 効果 |
| --- | --- |
| `view.add_box(w, h, d)` / `add_sphere(r)` / `add_cylinder(r, h)` / `add_plane(w, d)` | プリミティブノードを追加（`node`からも同じ形状を子として追加できる） |
| `view.add_mesh()` / `node.add_mesh()` | 空のカスタムメッシュを追加（下記） |
| `view.add_lines(width = 1.0, world = false, widest = 0.0)` / `node.add_lines(width = 1.0, world = false, widest = 0.0)` | 画面で`width`画素の幅（`world: true`ならワールド座標で`width`の幅。`widest`が0より大きければ、その画素が上限）の、空の3Dの線を追加（下記） |
| `node.move(x, y, z)` | 位置を設定 |
| `node.yaw(a)` / `pitch(a)` / `roll(a)` | 1軸まわりの回転（ラジアン） |
| `node.spin(x, y, z, a)` / `euler(x, y, z)` | 軸角 / オイラー回転 |
| `node.scale(s)` / `scale3(x, y, z)` | 一様 / 軸別スケール |
| `node.tint(r, g, b)` | ノード単位の色 |
| `node.material(m)` | `Material`を割り当て（下記）。`nil`でtintだけに戻る |
| `node.order(n)` | 描画順: 小さいほど先（既定0。ワールド内のHUD板は大きな値に） |
| `node.opacity(a)` | 0–255。マテリアルの値に掛かる |
| `node.quat(x, y, z, w)` | 姿勢をクォータニオンで — 積分器が渡してくる形。オイラー角を置き換える（`spin`は上に重なる） |
| `node.billboard(on = true)` | 毎フレームカメラに正対する（ワールド内のスプライト、遠景の木のカード） |
| `node.hide()` / `show()` / `name(n)` | 可視性 / ラベル |
| `node.x()` / `y()` / `z() -> Float` | 位置を読み戻す |
| `node.world_x()` / `world_y()` / `world_z() -> Float` | 祖先すべての変換を掛けた後の位置 |
| `node.child_count() -> Long` / `node.child_at(i) -> Node` | 子ノード（範囲外は`RuntimeError`） |
| `node.find(name) -> Node` / `node.has(name) -> Bool` | 名前付きの子孫（無い名前の`find`は`RuntimeError`。`has`が判定） |
| `node.remove()` | 親から外す — ハンドルは有効なまま、再追加までどこにも描かれない |
| `node.vertex_count() -> Long` | カスタムメッシュの頂点数（push済みまたはアップロード済み）。上限の前に次のノードへ移るため |
| `node.cull_radius(r)` | カリングに使う境界球（0 = 形状から） |
| `node.bound_radius() -> Float` | その境界球の半径。nodeの拡大の前の、node自身の単位で返す。`cull_radius`で与えた値か、無ければ形状の値（メッシュなら原点から一番遠い頂点まで。グループは0） |
| `node.culling(on)` | このノードをフラスタムカリングの対象から外す（境界が合わない形状向け） |
| `view.remove(node)` / `view.find(name) -> Node` / `view.has(name) -> Bool` | 同じことをシーン全体（ルート含む）に |
| `view.culling(on)` | 境界球が画面外のノードを飛ばす（既定on。絵は決して変わらない） |
| `view.pass_triangles(n)` | 照明のパス1つが描く三角形を最大`n`個にし、残りは別のパスで描く（既定の0は区切らない。下記） |

タイル型のGPU（Apple、たいていのスマートフォン）は、パスが描くものをすべて画面の
タイルに振り分けてから塗ります。その振り分けのメモリは、ドライバがそれまでで最も大きい
パスに合わせて伸ばし、プロセスが終わるまで持ち続けます。M1 Proで、3840 × 2160の
描画先に250万個の三角形を描くと約140 MBで、プロセスのfootprintに数えられます。
`view.pass_triangles(n)`はこれを抑えます。`n`個を越えるノードの手前でパスを送り、残りは
前のパスが書き出したものを読み込む別のパスで描きます（65万個ずつで、その140 MBが56 MB
になりました）。区切りのたびに描画先を書き出して読み込むので、少し時間がかかります。
また、同じ深さに2つの面があるところでは、区切りのどちら側に来るかで見える面が変わる
ことがあり、ところどころの画素が変わります。デスクトップのGPUは描きながら塗るので、
送る回数が増えるだけで、減るものはありません。1つのノードの三角形は1つのパスに入るので、
`n`より大きいメッシュはそれだけで1つのパスになります。

カスタムメッシュは頂点と三角形から組み、最後に確定します: `m.vertex(x, y, z, nx,
ny, nz)`（または`vertex_uv(…, u, v)`）が頂点、`m.tri(a, b, c)`が頂点インデックス
での三角形、`m.build()`がアップロードです。`m.color(r, g, b)`は、以降に積む頂点の色を
決めます（次の呼び出しまで続き、最初の呼び出しより前の頂点は白）。面の中では角の色が
混ざります。色はマテリアルの色とテクスチャに掛かり、照明ありでも`unlit()`でも同じで、
`color`を一度も呼ばないメッシュは今までどおり描かれます。ノード全体を染める`tint`と違い、頂点ごとに変えられます。（raylibは16bitインデックスバッファ
なので1メッシュは65535頂点が上限で、超過は`build()`が拒否します。）テクスチャ座標の
`(0, 0)`は2Dと同じく画像の左上です。プリミティブは画像を正立で見せ、その上辺は`+y`側
（planeでは`-z`側、`+z`のカメラから見て奥の辺）に来ます。アップロード済み
メッシュはアップロードしたviewのもので、`view.drop()`後も残したnodeは変換としては
使えますが、後続のviewでは何も描きません。`build()`はアップロード先のviewが開いて
いることを要求するので、viewが無ければ拒否し、頂点は後のviewのために残ります。

`m.load(positions, indices, normals = "", uvs = "", colours = "", positions_as = "f32")`は、メッシュ全体を
パックしたリトルエンディアンのバイト列でまとめて渡します（`String.pack`で作れます）。
`positions`と`normals`は頂点ごとに`f32`のx, y, z、`uvs`は`f32`のu, v、`colours`は
`u8`のr, g, b, a、`indices`は`u16`で3つが1三角形です。`vertex`と`tri`で積んだものは
置き換えられ、そのあと`build()`と同じ処理に進むので、検査も65535頂点の上限も同じです。
`vertex_uv`が頂点ごとに1回の呼び出しなのに対し、`load`は100万頂点（65535頂点のメッシュ16個）を
数十ミリ秒で読むので、あらかじめ作って保存したメッシュを起動時に読み込めます。バイト列は
Stringからそのまま、途中で写さずにGPUへ送ります。`normals`を
省くと上向きの法線、`uvs`を省くと0、`colours`を省くと白になります。`normals`か`uvs`を
省いたメッシュは、そのバッファを送らず、同じ値を持つ1つの共有のバッファを読みます。GLの
ドライバはバッファごとに1ページ（macOSで16 KB）を取ることがあるので、光を当てない、または
テクスチャを貼らないメッシュが何千もある場面で効きます。頂点の数に合わない長さは`ValueError`です。

`positions_as: "i16"`を付けると、`positions`を頂点ごとに4つの`i16`として読みます。x, y, zと
空きの1つで8バイト、`f32`の3つなら12バイトです。値は整数の単位で、ノードの`scale`（または
`scale3`）がノードの単位に直します。自分の中心のまわりに0.1 m単位で持つメッシュなら
`m.scale(0.1)`です。`bound_radius()`はその単位で答えます。小さなメッシュの多い場面でGPUが
持つ量の大半は位置で、これで位置が3分の1減ります。その格子に乗っている位置は、`f32`で
渡したときと同じ所に描かれます（floatの最後のビットまで。縮尺が2のべきなら完全に同じ）。
空きの`i16`は読みません。頂点を4バイトの倍数に保つためのものです（MetalとWebGPUが
バッファを読める歩幅は4バイトの倍数だけです）。`load`がすぐに送れないメッシュ（開いた
viewが無い）は、位置を同じ単位の`f32`として持ち、あとの`build()`を待ちます。ほかの
`positions_as`は`ValueError`です。

```culebra
# doctest: skip — ウィンドウを開く
let m = view.add_mesh().scale(0.1)   # 0.1 m単位
m.load(
  String.pack("i16", [-10, 0, 50, 0, 10, 0, 50, 0, 0, 15, 50, 0]),
  String.pack("u16", [0, 1, 2]),
  positions_as: "i16",
)
```

`m.load_colours(colours)`は、アップロード済みのメッシュの頂点色だけを入れ直します。
渡すのは`load`の`colours`と同じバイト列です。位置や添字などはGPUに置いたままなので、面の色を
毎フレーム付け直すメッシュ（向きに合わせてプログラムが陰影を付けるもの）が送るのは、
頂点ごとに4バイトです。色なしでアップロードしたメッシュにも色を付けられます。頂点の数に
合わない長さや、アップロードしたメッシュの無いノード（まだ何も送っていない、基本形、線の
ノード）は`ValueError`です。

線のノードは、世界の中の点と点を結ぶまっすぐな線分を描きます（灯火の列、進入経路、
デバッグ用の軸）。`l.segment(x0, y0, z0, x1, y1, z1)`が線分を1本足し、`l.color(r, g, b)`は
以降に足す線分の色を決め（メッシュと同じく、最初の呼び出しより前は白）、`l.build()`が
アップロードします。線分はどの距離でも画面での幅が同じです。`width`は、その描画が出力する
画素で数えます。`render_3d()`ならウィンドウの、`render_to`ならレンダーターゲットの
`w`×`h`の画素で、`supersample`によりません。そのため`render_target(w, h, supersample: 4)`
への1画素の線は4画素の幅で描かれ、縮めると1画素分の色になります（2つの画素の間に
かかるときは2つに分かれる）。動いても途切れず、点滅しません。線の縁はなめらかにする
（各画素が、線に覆われる割合だけ色を受ける）ので、どの角度でも、1倍でも同じです。描いて
いる描画先の1画素より細い線は、1画素の幅で、その分だけ薄く描きます。`width`が正の数で
なければ`ValueError`です。`line_scale: k`で作ったレンダーターゲットは、線の幅の1画素を
自分の`k`画素で数えます。そのため、2倍の大きさの描画先に`line_scale: 2.0`で同じ絵を描くと、
線は小さい描画先と同じ画面での幅と明るさになります。

`world: true`にすると、幅はワールド座標の単位になります（ノードのscaleは掛かりません）。
線分の各端は、その距離でその幅が覆う画素の幅になり、その間は線に沿って幅が移るので、
線や点は、同じ大きさの面と同じく遠いほど細くなります（両端が奥行きの方向に重なる点は、
近いほうの端の幅になります）。描画先の1画素より細くなった所は
1画素の幅で、その分だけ薄く描きます。点（と1画素より短い線分）は、長さの分もさらに
薄くします。そのため、点が絵に足す光は、同じ大きさの光る面と同じく距離の2乗で減り、
長い線の光は距離に比例して減ります。幅には描画先の`line_scale`は掛かりません。
`widest`が0より大きいと、幅をその画素までに抑えます（画素の幅と同じ数え方で、
`line_scale`が掛かります）。それより近くでは、点は大きくならずにその大きさのままです。
`world: true`なしの`widest`や、0より小さい`widest`は`ValueError`です。

線は照明を受けず、影も落としません。色は線分の色に材質の色（材質が無ければノードの
`tint`）を掛けたもので、材質からは不透明度、`blend`、`depth_test`、`depth_bias`、
`distance_fade`、霧を受け取ります。テクスチャなどほかの設定は効きません。霧と
`distance_fade`は、画素からその横の線分上の点までの距離で測るので、長い線は長さに沿って
消え、点はその点の距離で消えます。なめらかにした縁は後ろの物に重ねて
混ぜるので、線は透明な面と一緒に、不透明な面のあとで描き、深度を書きません
（`depth_write`は効きません）。

線が隠れるかは、線の軸より下では確かめません。線のある画素は、その横の軸の点をその画素へ
（軸より下の画素なら、その列の軸の高さへ）移したとき、それより前に描いた、深度を書く面の奥に
あれば隠れます。そのため、地面のすぐ上の灯火の列を浅い角度から見ても、下の手前の地面に
かかる分を失わず、幅のまま見えます。一方、灯火を横切る縁は、軸を過ぎたときに幅ごと一度に
隠すのではなく、上半分を1行ずつ（縦の線なら1列ずつ）隠します。`depth_bias`は面を
動かすのと同じように軸を動かし、傾きの項には線の下の面の傾きを使います。`depth_bias`を
付けた面の上の線にはその面と同じ以上のbiasを、面に載せる標示にはそれより強いbiasを
付けます（`(-1.0, -4.0)`の滑走路に`(-1.0, -16.0)`）。カメラの後ろへ伸びる線分は近くの
クリップ面で切られます。両端は点から幅の半分だけ先まで伸びるので、つなげた線分は継ぎ目が
欠けず、両端が同じ点の線分は四角い点になります。線分の数に上限はありません。変わらない
線はメッシュと同じく一度だけ作ります。

`l.facing(nx, ny, nz)`は、以降に足す線分を片面にします（`color`が色を決めるのと同じ）。
線分は、その始点を通る面の、向きが指す側に目があるときだけ描きます。向きはノードの空間で、
ノードと一緒に回ります（法線の行列で）。`l.facing(0.0, 0.0, 0.0)`か`build()`で、以降は
また両面になります。向きの長さは問いません。壁の灯はその壁の外を向くので、壁の裏からは見えません。壁から少し外に置いて、裏から
壁の縁の外にはみ出して見えるような灯も消えます。向きは1頂点に8バイトで、`facing`を呼んだ
ノードだけが持ちます。

`l.segments(ends, colours = "", facings = "")`は、詰めたリトルエンディアンのバイト列
（`String.pack`）から、たくさんの線分をまとめて足します。すでに足した線分のあとに、
`segment`が1本ずつ足すのと同じに足します。1本につき、`ends`は`f32`が6つ（`x0`、`y0`、
`z0`、`x1`、`y1`、`z1`）、`colours`は`u8`が4つ（赤、緑、青、アルファ）、`facings`は`f32`が
3つです。あとの2つを空にすると、最後に決めた色と向きになります。バイト列は別のスレッド
（`Isolate`）で詰められるので、何十万もの灯を出すフレームが払うのは、1つずつの呼び出しでは
なく、写しとアップロードだけです。長さが線分の数に合わなければ`ValueError`で、1本も足しません。

```culebra
# doctest: skip — ウィンドウを開く
let row = view.add_lines()
row.segments(
  String.pack("f32", iota(100).flat_map(|i| [1.0 * i, 0.0, 0.0, 1.0 * i, 0.0, 0.0])),
  colours: String.pack("u8", iota(100).flat_map(|_| [255, 220, 160, 255])),
)
row.build()
```

線は、パスがそこまでに描いた深度を読むので、まとめて描くのがいちばん安く済みます。2本の
線のあいだに面を描くと（距離の順でそのあいだに入る透明な面や、`node.order()`でそこに置いた
面）、パスは深度をいったん面に返し、次の線のためにまた受け取ります。どちらも多いときは、
線に専用の`order`を付けるとまとめて描けますが、透明な面との前後は距離の順でなくなります。
手前のガラスより後に描いた線は、ガラスが深度を書くなら隠れ、書かないならガラスの上に
描かれます。

```culebra
# doctest: skip — opens a window
let lights = view.add_lines()
lights.color(255, 230, 160)
lights.facing(0.0, 0.0, 1.0)   # +zを向く壁の灯った窓: 壁の裏からは見えない
for i in 0..30 {
  let z = -30.0 * i
  lights.segment(-1.0, 0.3, z, 1.0, 0.3, z)
}
lights.build()
```

### マテリアル・ライティング・テクスチャ

マテリアルはviewが作るハンドルで、fluentなsetterで設定するので1式で書けます:

| メソッド | 結果 |
| --- | --- |
| `view.add_material() -> Material` | 新しいマテリアル: 白・マット・テクスチャなし |
| `mat.rgb(r, g, b) -> Material` | 基本色 |
| `mat.pbr(metallic, roughness) -> Material` | PBR応答。どちらも0–1（既定は0と0.85） |
| `mat.texture(tex) -> Material` | サンプルする`Texture`。`nil`で無し |
| `mat.uv(us, vs, uo = 0.0, vo = 0.0) -> Material` | テクスチャ座標の拡縮とオフセット（路面のタイル。`us`に`-1.0`で左右反転） |
| `mat.normal_map(tex, strength = 1.0) -> Material` | タンジェント空間の法線マップ（`Scene.Image.to_normal`が作る）。タンジェント枠はピクセルごとに導出するのでメッシュにタンジェントは不要。`nil`で外す |
| `mat.detail(tex, us, vs, strength = 1.0, masked = false, outside = 0.0) -> Material` | 細部のテクスチャ。`tex`をメッシュ自身のUVで`us` × `vs`回繰り返して貼り（`uv()`では動かない）、テクスチャの色に灰色128を中心として`strength`倍で足す。`masked`でテクスチャのαが効く所を決め、`outside`はαが0の所の強さ（下記）。`nil`で外す |
| `mat.reflect_sky(f0 = 0.02, strength = 1.0, masked = false, sun = 0.0, waves = 0.02, ripple = 0.0) -> Material` | 面が映す向きの空の色（`view.sky`のグラデーション）を、見る角度の浅さで混ぜる。Schlickのフレネルで、真上からは`f0`（既定は水の0.02）、すれすれでは全部、それに`strength`を掛ける。`masked`でテクスチャのαが効く所を決める（下記）。`strength`が0で切る。`sun`は、傾きの分散が`waves`の波に散った`view.sun`の照り返しを足す（下記） |
| `mat.baked_sun(floor, lo, hi, deep = 0.0) -> Material` | 色に日の光を焼き込んである`unlit()`の面だと伝える。日陰では光全体の`floor`、残りは面の法線と太陽の向きの余弦が`lo`から`hi`へ上がるにつれて加わっている。`view.sun_shadows`は、日の届かない所からこの残りを取り除く。`deep`は、影の届く範囲で代わりに与える日陰の明るさ（既定の0なら`floor`のまま） |
| `mat.shade(dx, dy, dz, lo, hi, kr, kg, kb, sr, sg, sb) -> Material` | `unlit()`の面に、`(dx, dy, dz)`へ進む光（`view.sun`と同じく、光源から場面への向き）をどれだけ正面から受けるかで明るさを付ける。面の法線と光源の向きの余弦が`lo`以下なら色に`(kr, kg, kb)`、`hi`以上なら`(sr, sg, sb)`を掛け、間は直線でつなぐ。1.0ならその成分はそのまま（下記） |
| `mat.smooth(on = true) -> Material` | `shade`、`baked_sun`、`reflect_sky`が使う面の向きを、面の平面からではなく、メッシュの法線を面の中でつないだものから取る（既定はオフ） |
| `mat.opacity(a) -> Material` | 0–255。255未満で透過面になる |
| `mat.cutout(threshold) -> Material` | 被覆（opacity × テクスチャalpha）がこれ未満のピクセルを捨てる（葉のカード）。0でoff |
| `mat.alpha_to_coverage(on = true) -> Material` | 面の画素のうち、頂点の色のalphaが言う割合を、`distance_fade`のディザで残す。三角形ごとに自分の量だけずらして読む。面は不透明のまま（下）。`false`でoff。影のパスは無視する |
| `mat.distance_fade(gone, whole) -> Material` | 目からの距離で面をディザで消す。`gone`で画素を全部捨て、`whole`で全部残し、その間は4×4の組織的ディザ。`gone`が`whole`より遠ければ、遠ざかるほど消える（下）。等しければoff（既定は`0, 0`。影パスには効かない）。線のノードの線分も同じように消える |
| `mat.edge_fade(gone, whole, alpha = false, inset = false) -> Material` | 面が目にどれだけ正面を向くか（向き`\|n · v\|`。正面で1、真横で0。メッシュの法線から）で面をディザで消す。向き`gone`で画素を全部捨て、`whole`で全部残し、ディザは`distance_fade`と同じ。`alpha`は向きをテクスチャのαから取り、そのときαが0より大きいテクセルは全部覆う（下）。`inset`は縁の立つ向きをテクスチャのαから取り（下）、どのテクセルも全部覆う。両方は指定できない。`0 <= gone <= whole <= 1`。等しければフェードはoff（既定は`0, 0`。`alpha: true`ならαは向きのまま）。影パスと線のノードには効かない |
| `mat.rim(dx, dy, dz, r, g, b, k = 1.0) -> Material` | 画素のうち`k × (1 − 向き)² × 光の方を見る度合い⁴`の割合に、同じディザで色を足す。面を真横から見るほど、目が光の方を見るほど多い。光は`(dx, dy, dz)`の向きに進む（光から景色へ。`view.sun`と同じ）。向きは`edge_fade`のもの。lit・unlitのどちらでも。`k`が0ならoffで、一度も与えない材質には無い。線のノードには効かない |
| `mat.blend(name) -> Material` | 透過面が背後と混ざる方法: `"over"`（既定）、`"add"`（ランプ、光）、`"multiply"`、`"screen"` |
| `mat.emissive(r, g, b, k = 1.0) -> Material` | 面が発する光。ライティングの後に加算される（bloomに乗る） |
| `mat.unlit(on = true) -> Material` | 基本色をそのまま — 光も影も反射も無し（ミラー像、デカール）。`shade`、`baked_sun`、`reflect_sky`で頼んだものだけが付く |
| `mat.double_sided(on = true) -> Material` | 両面を描く（旗、フェンス） |
| `mat.depth_write(on)` / `mat.depth_test(on) -> Material` | デプスバッファに書くか / それに隠されるか（既定は両方on） |
| `mat.depth_bias(slope, units) -> Material` | 面が深度の比較と書き込みに使う値を、`slope` × その面の深度の傾き + `units` × デプスバッファの最小の刻みだけずらす（`glPolygonOffset(factor, units)`と同じ）。負の値でカメラへ寄るので、地面と同じ平面に置いたデカールや滑走路の標示が、どの距離・角度でも地面の前に出る。クリップ面が1 mと200 kmなら、`(-1.0, -4.0)`で目の高さ2 mから40 km先まで保つ。これは標示の頂点が地面と同じ変換を通る場合の話。GLが2つの深度を等しく保つのは同じ計算をしたときだけで、ノードごとの回転で置いた50 km先の頂点は、どの偏りでも埋まらないほど地面と丸めがずれることがあり、ずれ方はGPUごとに違う（既定は`0, 0`。影パスには効かない） |
| `mat.casts_shadow(on) -> Material` | 影パスに参加するか（既定on。ブロブシャドウやミラー板はoff） |
| `mat.fog(on) -> Material` | 距離フォグが届くか（既定on。スカイドームはoff） |

```culebra
# doctest: skip
let gold = view.add_material().rgb(230, 180, 60).pbr(0.9, 0.3)
view.add_box(2.0, 2.0, 2.0).material(gold)
let glass = view.add_material().rgb(200, 220, 255).opacity(90).depth_write(false).casts_shadow(false)
let shadow = view.add_material().rgb(0, 0, 0).opacity(110).unlit().depth_write(false).casts_shadow(false)
```

細部のテクスチャは、テクスチャ自身の画素では大きすぎて描けない細かい模様を足します。
1画素が数メートルの地面の画像に描かれた水面のさざ波などです。各チャンネルは、128より
上なら色を上げ、下なら下げ、その量は128からの差 × `strength`です。灰色128は色を変えません。
ほかの何かが読む前にテクスチャの色に混ぜるので、`unlit()`の面にも効きます。
細部のテクスチャは別の`Texture`なので、`filter`（`"point_coverage"`と`"point_majority"`も）もミップマップもそれ自身のものです。平均が
128の模様をミップマップ付きにすれば、遠くでは遠いレベルの灰色に溶け、遠くから見た色の
平均を変えません。`masked`のときは、テクスチャのαが、その画素が細部をどれだけ受けるか
（255で全部、0で`outside`の強さ（既定は受けない）。地面の画像の水と陸）になり、被覆では
なくなります。面の不透明さは不透明度だけで決まり、`cutout`もそれだけを読みます。

`reflect_sky`は、光を受ける面にも`unlit()`の面にも、映す空を与えます。空は`view.sky`の
グラデーション（`backdrop: false`なら景色の後ろには描かない）で、Schlickの近似のフレネルで
混ぜるので、真下に見る水は自分の色のまま、地平線へ向かうほど空の色になります。面の向きは
画素の隣との差から求めるので、メッシュに法線は要りません。丸い面では、`smooth()`で
代わりに法線を使えます。`masked`のときは、
`masked`の細部のテクスチャと同じく、テクスチャのαがその画素の受ける量（地面の画像の水）になり、
被覆ではなくなります。`strength`と`sun`がどちらも0なら映さず、αも被覆のままです。光を受ける面は
`pbr`でも同じ空を映すので、それに重なります。霞より先に混ぜます。

`sun`で太陽が入ります。水の上で太陽の方へ伸びる光の道を、描くには小さすぎる波で散らしたものです。
`waves`は波の傾きの分散で、開けた水面では0.003 + 0.005 × 風速（m/s）。大きいほど広く淡くなります。
面は`view.sun`の色（強さを掛けたもの）へ寄り、それより明るくならないので、`sun`を1より大きくしても、
白く飛ばずに道が広がります。`ripple`は、細部のテクスチャで道を割ります（細部の強さにはよりません）。
テクスチャの灰色128からの差（−0.5〜0.5）に`ripple`を掛けたものが、光に掛ける倍率の指数です。12なら、
0.1明るい模様で3倍になります。太陽に背を向けた面には無く、`render_3d()`の影では消えません（`view.sun_shadows`の影では消えます）。

```culebra
# doctest: skip
let ripples = view.texture(Scene.Image.new(64, 64).fill(128, 128, 128).noise(1, 4.0, 60))
let ground = view.add_material().unlit()
  .texture(tile)                                # 水の所はα 255
  .detail(ripples, 50.0, 50.0, strength: 0.4, masked: true, outside: 0.2)
  .reflect_sky(strength: 0.8, masked: true, sun: 0.4, ripple: 12.0)  # 水が空と太陽を映す
```

`shade`は、動く面の色を計算し直さずに明るさを付けます。光の向きと両端の明るさは材質が
持つので、ノードを回すだけで済みます。`lo`と`hi`は、日陰が終わる所と、光をいっぱいに
受け始める所です。`lo`を0より小さくすると、少し背を向けた面にも光が届きます。下に広がる
地面の光は、真上へ進む光として`-1.0`から`1.0`で書きます。下を向いた面は全部、立った面は
半分を受けます。`baked_sun`と一緒に使うと、先に`shade`が明るさを付け、そのあと
`view.sun_shadows`が太陽の分を取り除きます。どちらも面を平らとみなします。`smooth()`で
丸く見せるには、法線のあるメッシュが要ります（無ければ上を向いた面になります）。面の少ない
メッシュ（筒の1周が8面など）に`smooth()`を使い、`view.sun_shadows`へ影も落とさせると、日の当たる側が
終わる所の面に自分の影が出ます。1周が16面あるか、`casts_shadow(false)`なら出ません。

```culebra
# doctest: skip
let paint = view.add_material().unlit().smooth().reflect_sky(f0: 0.05)
paint.shade(0.3, -0.8, 0.5, 0.2, 1.0, 0.6, 0.65, 0.75, 1.0, 1.0, 1.0)   # 太陽。日陰は青みがかる
paint.shade(0.0, 1.0, 0.0, -1.0, 1.0, 0.1, 0.1, 0.2, 0.3, 0.25, 0.2)   # 夜、下の街の明かり
```

距離のフェードは、1つの物の2つの細かさの段を、線で切り替えずに帯の中で混ぜます。
近い段に`distance_fade(5000.0, 4500.0)`、遠い段に`distance_fade(4500.0, 5000.0)`を与え、
帯にかかり得る所では両方を描きます。遠ざかるほど消える面はディザの閾値を裏返して読むので、
2つの距離を入れ替えた組は、どの画素もちょうど1回だけ残し、遠い段の割合が距離とともに
増えます。どちらも不透明な面のまま（深度を書き、ほかの面と同じに並ぶ）で、これは
`opacity`ではできません。模様は描画先の画素に固定なので、目が動いても這い回らず、
スーパーサンプル4なら出力の1画素が16の閾値をすべて平均します（2なら4つ）。

```culebra
# doctest: skip
let near = view.add_material().unlit().distance_fade(5000.0, 4500.0)   # 輪郭。5 kmの先で消える
let far = view.add_material().unlit().distance_fade(4500.0, 5000.0)    # 箱。5 kmから全部
```

縁のフェードも、同じやり方で輪郭をやわらげます。面の画素の残る割合が、目にどれだけ正面を
向くかに従うので、丸い物（雲、茂み）は、真横から見える輪郭へ向かって点々に薄れます。
向きはメッシュの法線から取ります（法線の無いメッシュは、光の当たり方と同じく上向き）。
`alpha: true`なら、テクスチャのαから取ります。丸い物の代わりに立てる板は、写す物の向きを
テクセルごとに持つので、板と、その板が代わるメッシュは同じように薄れます。このαはもう
被覆ではなく、0より大きいαはそのテクセルを全部覆います（板を読むときの`point`のフィルタで。
フィルタを掛けたテクスチャでは広がる）。同じくαを読む、maskedの`detail`と`reflect_sky`は、
一緒に使うと断ります。1つの画素を量る割合（距離のフェード、縁のフェード、rim）は、どれも
ディザの同じ閾値を読むので、掛け合わさらずに重なります。遠ざかるほど現れる距離のフェード
（`gone`が`whole`より近い）と縁のフェードは、2つの割合の小さい方を残し、縁のフェードの下のクロスフェードの組は、どちらの
段が画素を持っていても縁のフェードの割合を残します。遠ざかるほど消える距離のフェードは
閾値を裏返して読むので、縁のフェードと合わせると、2つの割合の和から1を引いた分（0未満なら
なし）を残し、縁から先に消えます。`rim`は、目がその後ろの光の方を見るとき、同じ縁を同じ
ディザで照らすので、足す色はなめらかな光ではなく、点のまとまりで入ります。

`alpha_to_coverage`は、面を不透明のまま薄く描きます。alphaが`a`の頂点は、その
まわりの画素の`a / 255`を残します。途切れないように本当より太く描く細い物（遠くの
ケーブルを3倍の太さとalpha 85で描く）が、本物より多く絵を覆わず、4倍のsupersampleが
それを出力の画素ごとの色に平均します。不透明な面と同じく深度を書いて並ぶので、画素を
残した所では後ろを隠し、透過面の間の順番も要りません。閾値は16 × 16画素ごとの256段で、
その中の4 × 4画素ごとに`distance_fade`の16段を持つので、16分の1より小さい割合も、
そのまとまりの割合として残ります。三角形ごとに閾値を自分の量だけずらすので、1つの
メッシュの2つの三角形が重なる所は、同じ画素を2度残さず別々の画素を残し、平均して
半透明の2枚を重ねたのと同じだけ覆います（半分どうしで4分の3）。頂点の
alphaはほかに何も読まない（メッシュの色はマテリアルの色に掛かり、alphaは使わない）ので、
この設定の無い面はそれを無視します。

```culebra
# doctest: skip
let sun = (0.3, -0.5, 0.8)                                    # 光の進む向き
let body = view.add_material().unlit().edge_fade(0.1, 0.4)    # 法線のあるメッシュ
  .rim(sun[0], sun[1], sun[2], 60, 55, 40, 0.8)
let card = view.add_material().unlit().cutout(0.5).edge_fade(0.1, 0.4, alpha: true)
  .rim(sun[0], sun[1], sun[2], 60, 55, 40, 0.8)
```

`edge_fade`の`inset`は、丸いメッシュに、どこから見ても自分の輪郭の内側に立つ好きな形の
縁を付けます。テクスチャのα（0〜255が0〜1）が、そこで縁の立つ向きです。それより目を
向いていない所は消え、残りは`√((向き² − α²) / (1 − α²))`で薄れます。半径`R`の球では、
縁を輪郭に持つ小さい球の向きになり、中心から`d`の縁なら、αは`√(1 − (d / R)²)`です。雲の球を、
こぶが届く一番外の大きさで描いてαにノイズを入れると、頂点を動かさずに、どの向きからも
ぎざぎざの輪郭になります。αは、テクスチャのフィルタによらず、テクセルの中心の間を
なめらかに読むので、色を`"point"`で読んでいても縁は滑らかです。

面は、そのマテリアルが求めるものだけを持つシェーダーで描かれます。`unlit()`の
マテリアルのシェーダーには光も影も反射も無いので、色を焼き込んだシーンはそれらを
計算しません。画素を捨てられるシェーダーで描かれるのは、`cutout`か`distance_fade`か
`edge_fade`か`alpha_to_coverage`を付けたマテリアルだけです。GPUは、そのシェーダーが覆う画素を、隠れていても全部計算
します。ほかの面の隠れた画素は、計算の前に捨てます。これらは要る面にだけ付けて
ください（フェードの帯が届くメッシュにだけ付け、2つの段の全部のメッシュには付けない）。
残りのシーンの費用は、見えている分だけになります。

面は、不透明度（node × material）が255未満か、blendが`"over"`以外なら透過面です。
litパスは不透明な面を手前から奥へ先に描き、次に透過面を奥から手前へ描きます。
`node.order()`はその両方より優先されるので、何より上に載る板（リアビューミラーの
枠と像、そのLED帯）は大きなorderを持てば距離に関わらず最後に描かれます。透過面は
色だけを混ぜ、フレームの深度は不透明パスが書いたまま残すので、アンビエント
オクルージョンと被写界深度はガラスを透かして背後の実体を見ます。これはブロブシャドウや
ウィンドスクリーンが望む読み方そのものです。透過面は影を落としませんが、cutoutは形が
実体なので落とします。

透過面の覆う割合（不透明度×テクスチャのアルファ。`masked`のdetailテクスチャか`reflect_sky`がある面は
不透明度だけ、線は不透明度×画素のうち線が占める分）は、画素がblendをどれだけ受けるか
です。0なら背後は変わらず、0.5なら変わらない状態とblendを全部受けた状態の中間になります（`"multiply"`は背後を`mix(1, 色, 覆う割合)`倍します）。
霞は透過面の色を、そのblendが背後を変えない色へ寄せます。`"over"`は霞の色（背後の遠景も
同じ色になっています）、`"add"`と`"screen"`は黒、`"multiply"`は白です。このため光や
乗算の影は、背後に霞の色を乗せることなく、霞の中で消えていきます。

### ポストプロセス

`render_3d()`はフレームをpostパスに通します。パスは被写界深度、アンビエントオクルージョン、
bloom、トーンマップ、彩度、そして求めればvignetteとカラーグレーディングです。それぞれに
つまみがあり、既定値はシェーダを調整したときの見た目そのものです。`0`でそのパスはoffになります。

| メソッド | 効果 |
| --- | --- |
| `view.post_process(on)` | パス全体（offなら、litフレームをそのまま。アンチエイリアスは残る） |
| `view.exposure(k)` | トーンマップの露出（既定1.35） |
| `view.saturation(k)` | 1でlitのまま（既定1.1） |
| `view.bloom(threshold, strength)` | `threshold`より明るい部分から滲む光（既定0.7、1.5） |
| `view.dof(strength, range)` | 画面中央の深度を基準にした被写界深度（既定0.85、3.5） |
| `view.ssao(strength, radius)` | アンビエントオクルージョン（既定0.45、3.0） |
| `view.vignette(k)` | 四隅を暗くする（既定0） |
| `view.lut(tex, amount = 1.0)` | 3D LUTでカラーグレーディング。`amount`で混ぜ、`nil`でoff |

LUTは`n`個のスライス（各`n`×`n`）を横に並べたストリップを持つ`Texture`で、`n`は
テクスチャの高さです（4096×64のストリップなら64スライス）。青がスライスを選び、赤が
横に、緑が縦に走ります。`Scene.Image`で組み、ミップマップとリピートをoffにして
アップロードします（`view.texture(img, false, false)`）。パスはセルをセルとして
サンプルします。恒等LUT（各セルが自分自身の色）はフレームを変えず、グレーディング
されたLUTはカラーツールが書き出すものそのままです。

`render_to`の絵はこのどれも通りません。`view.sprite`で描くときに、そこでグレーディング
します。同じLUT、描いた箱にかかるvignette、フィルムグレインです（下の2Dオーバーレイ）。

### 第2カメラ

`view.render_to(tex, px,py,pz, tx,ty,tz, ux,uy,uz, fov, shift_x = 0.0, shift_y = 0.0)`は別のカメラからシーンを
`render_target`テクスチャに描きます。`render_3d()`と同じlitパスで、post stackはありません。
リアビューミラーは、そのターゲットを貼った板に`uv(-1.0, 1.0, 1.0, 0.0)`で像を
左右反転したものです。毎フレーム`render_3d()`の前に呼んでください。テクスチャをサンプルする板は
`render_3d()`の中で描かれるので、後に呼ぶと前のフレームの像が出ます。影は直前の
`render_3d()`がメインカメラに合わせて張ったものをそのまま使います（同じ道を振り返る
ミラーなら共有できます）。そのため最初のフレームのミラーには影がありません。render targetは
canvasと同じく、メッシュ上でも`sprite`でも`uv()`越しでも正しい向きになります。

`shift_x`と`shift_y`は、ここでも`view.camera`でも、レンズのシフト（あおり）です。カメラの向きと
絵の倍率は変えずに、視線からその分だけ外れた所を写します。`shift_x`は絵の幅を1として右へ、
`shift_y`は高さを1として上へ数えます。0.5なら注視点が絵の左端か下端に来ます。塔を見上げるカメラでは壁が
上へすぼまって写ります。カメラを水平に向け、`Math.tan(pitch) / (2.0 * Math.tan(fov / 2.0))`
（角度はラジアン）だけ上へシフトすると、見上げていた所は絵の同じ位置のままで、壁は平行に写ります。

`view.render_target(w, h, supersample: n)`（`n`は1から4、既定は1）にすると、
`render_to`は縦横`n`倍の描画先に描き、`n`×`n`の箱ごとに平均して`w`×`h`に縮めます。
画素の途中にある縁、細い標示、遠くのスカイラインが、2つの画素の間で跳ばずに
灰色の中間値になります。ウィンドウの`view.supersample(n)`は`render_3d()`に対して
同じことを、箱全体ではなくbilinearの1回のサンプルで行います。
`tex.width()`と`tex.height()`は`w`と`h`のままで、大きい描画先はメモリが`n²`倍、
`render_to`ごとにパスが1つ増えます。模様（ミップマップ）の段は出力の解像度で
選ばれるので、ミップマップのある模様はどの`n`でも同じに見え、縁だけがなめらかに
なります。`line_scale`（既定は1.0）は、そこへ描く線のノードの幅に掛ける倍率です（上記）。
`supersample`が1から4の外、`line_scale`が正の数でない、または確保できない大きさなら
`ValueError`です。
ウィンドウの描画先（`view.supersample(n)`の倍率）と2048×2048の影の描画先2枚は、
最初の`render_3d()`が作ります。`render_to`だけで描くビューは、どれも持ちません。

`view.sun_shadows`は、そのようなビューで、色に日の光を焼き込んだ、広くてほとんど動かない景色に
影を付けます。4枚の地図が`reach`の5、16、45、100%までを受け持ち、5枚目は描き直しに使います。
1フレームに約25万三角形ずつ描き、描き終わると古い1枚と入れ替わります。1テクセル4バイトで、
`size`が2048なら84 MBです。目が、描いた場所から届く距離の4分の1の内にいて、中のメッシュが
変わらない間は、地図をそのまま使うので、動かない景色では追加の描画がありません。動いた物や
現れたメッシュの影は数フレーム遅れて付き、動き続ける物があると、地図を描き直し続けます。
マテリアルのある面は、透過面と`casts_shadow(false)`を除いて影を落とし、`distance_fade`の面は
半分より多く描かれる所で落とします。影を落とす物は、地図の範囲から高さ700 mまで、太陽が低いときは太陽の方へ6 kmまでを探します。
影は`reach`の4分の3から薄れます。`deep`で暗くした日陰は、遠くの小さな面をちらつかせるので、`reach`の0.3倍から薄れ始めます。どちらも端の手前でなくなり、それより遠い面は元の色のまま描かれます。
影の縁は約4テクセルの幅でなだらかに変わるので、テクセルの階段は見えません。影は、落とす物の足元から約2テクセル離れて始まります。
`baked_sun`の面では、`reflect_sky`が映す太陽も、この影の中で消えます。
`render_3d()`は、直前の`render_to`が残した地図をそのまま使います。

```culebra
# doctest: skip
let mirror = view.render_target(512, 256)
let mirror_mat = view.add_material().texture(mirror).unlit().uv(-1.0, 1.0, 1.0, 0.0)
view.add_box(1.2, 0.4, 0.02).move(0.0, 1.6, 2.0).material(mirror_mat).order(10000)
while !view.closing() {
  view.camera(0.0, 1.5, 6.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 55.0)
  view.render_to(mirror, 0.0, 1.5, 1.0, 0.0, 1.5, 20.0, 0.0, 1.0, 0.0, 120.0)
  view.render_3d()
  view.present()
}
```

テクスチャもハンドルです。2つのハンドル型が契約そのものです。マテリアルの位置に
テクスチャ（やその逆）を渡せば呼び出し時点で`TypeError`、drop済みのハンドルは
`ClosedError`になります。`sprite`や`text`は、`present()`の前にスクリプトが
ハンドルを手放しても、渡されたものを描きます。

| メソッド | 結果 |
| --- | --- |
| `view.texture(img, mipmaps = true, repeat = true) -> Texture` | `Scene.Image`（下記）をアップロード。タイル用マテリアルならミップマップ＋リピート、スプライトやLUTなら両方off |
| `view.texture_mips(levels, repeat = true) -> Texture` | 自分で作ったミップマップの段をアップロード。`levels[0]`が元の大きさで、続く`Scene.Image`は前の段の縦横半分（端数は切り捨て、最小1）を1×1まで並べる（64×64なら7枚）。`texture`が平均で作るのに対し、GPUは渡した段をそのまま使う。段の数や大きさが合わなければ`ValueError`。`filter("point_mipmap")`や`filter("trilinear")`も渡した段をそのまま読む |
| `view.texture_png(bytes) -> Texture` | PNGのバイト列（`FS.read`や`Dir.embedded`の資産）を直接テクスチャに |
| `view.checker(px, checks, r1,g1,b1, r2,g2,b2) -> Texture` | 市松 |
| `view.grain(px, r, g, b, amt) -> Texture` | 単色＋ノイズの粒 |
| `view.canvas(w, h) -> Texture` / `view.canvas_end()` | 2D呼び出しで塗るrender-to-textureを開く / 閉じる |
| `view.render_target(w, h, supersample = 1, line_scale = 1.0) -> Texture` | 第2カメラからシーンを描き込むテクスチャ（下記） |
| `tex.width()` / `tex.height() -> Float` | ピクセル寸法 |
| `tex.filter(name) -> Texture` | サンプリング: `"point"`（ピクセルアート、LUTのセルそのまま）、`"bilinear"`、`"trilinear"`（ミップマップ）、`"point_mipmap"`（ミップマップを使うが、拡大されたテクセルは鋭い四角のまま。近くはドット、遠くは平均の色）、`"point_coverage"`（`"point_mipmap"`と同じだが、テクセルの境目にかかる画素は、両側をその画素に占める割合で混ぜる。カメラが動くと境目が画素の上をなめらかに動き、1画素跳んで戻ることがない）、`"point_majority"`（`"point_coverage"`と同じだが、2画素より大きく拡大されたテクセルは、バイリニアが混ぜる4テクセルのうち重みを一番多く持つ色を選ぶ。どの画素もいずれかのテクセルの色のままで、同じ色の領域の輪郭はテクセルの四角の辺ではなく角を通る曲線になり、パレットの画像の元の形に近づく。この輪郭はメッシュの縁と同じく、描画のスーパーサンプルでなめらかになる。1〜2画素の間は`"point_coverage"`へ混ざる）。知らない名前はログに出して、フィルタは変えない |
| `tex.wrap(name) -> Texture` | 端の外側: `"repeat"`、`"clamp"`、`"mirror"` |
| `tex.mip_bias(levels) -> Texture` | 画面の大きさで選ばれる段より`levels`段だけ粗いミップマップの段を読む（負なら細かい段。既定は0）。`GL_TEXTURE_LOD_BIAS`と同じで、ミップマップの段を読むどのフィルタにも効く。画面で約1画素の細部は、1段上で周りと平均され、カメラが動くたびに1画素を埋めたり2画素にまたがったりしなくなる。メッシュがテクスチャを読むところ（マテリアルのテクスチャとディテール）に効き、スプライトはそのまま描く |
| `tex.anisotropy(n) -> Texture` | 一方に長い画素の足跡（斜めに見る壁や地面）を、長い軸に沿って最大`n`か所で読む。`GL_TEXTURE_MAX_ANISOTROPY`と同じで、縮んでいない向きの模様は、長い軸で選ぶミップマップの段に溶けずに残る。`point_coverage`と`point_majority`では、段は短い軸が選ぶ段より細かくしない（画素より細いテクセルは、カメラが動くと見えたり消えたりする）。縦横の比が1.5までの足跡は1回で読むときの段のままで、比2までに短い軸の段へ移る。`point_majority`がいちばん多い色を取るのは、長い軸でもテクセルが2画素以上に広がるところだけ。ほかのフィルタでは、GPUの異方性（`GL_TEXTURE_MAX_ANISOTROPY`。フィルタによらず渡す）で読む。`n`は1（既定。1回読む）から16で、ほかは`ValueError`。1回ごとの手間は変わらないので、斜めの画素は最大`n`倍かかる。メッシュがテクスチャを読むところ（マテリアルのテクスチャとディテール）に効く |

`checker`・`grain`・`canvas`・`render_target`に渡す大きさも、下の画像の規則に従います。
負の辺と、`w * h * 4`バイトが2 GiB以上になる大きさは`ValueError`です。

canvasはGPUでテクスチャを描く方法（`canvas()`と`canvas_end()`の間の
`rect` / `text` …）で、レーシングデモがリバリーや看板を塗るやり方です。同時に使えるのは1枚だけです。
閉じる前の2枚目の`canvas()`は`RuntimeError`になり、開いたままフレームを開くと先に
閉じられます。テクスチャはUVの向きに関わらずメッシュ上で正しい向きになります。
テクスチャやマテリアルは作ったviewより長生きしてよいのですが、その後のviewでは
不活性なハンドルになります。白としてサンプルされ、nodeのメッシュが何も描かないのと
同じ扱いです。

### 画像

`Scene.Image`はCPU上の画像です。シーンを飾る手続きテクスチャ（リバリー、路面の粒、
ランプの光、カラーグレーディングのLUT）のベイカーであり、PNGのピクセルの入り口です。
ウィンドウを必要としません。`View`が1つも無い段階で画像を組み、ピクセル単位で
読み戻し、書き出せます。`Scene`のうちディスプレイ無しでテストが回る唯一の部分で
ある理由がこれです。常にRGBAで、座標はピクセル、色はそれぞれ自分のalpha（既定255）を持ちます。
`Scene.Image.new(w, h)`と`img.resize(w, h)`は、負の辺と、画像に収まらない大きさ
（`w * h * 4`バイトが2 GiB以上）を`ValueError`にします
（`Scene.Image.new: 24000x24000 is too large`）。回転後の画像がこの大きさを超える
`img.rotate(degrees)`と、`size`で描いた文字列がこの大きさを超える`img.text`も`ValueError`です。

| メソッド | 結果 |
| --- | --- |
| `Scene.Image.new(w, h) -> Image` | 透明な画像 |
| `Scene.Image.from_png(bytes) -> Image` | PNGをデコード（PNGでなければ`RuntimeError`） |
| `img.width()` / `img.height() -> Float` | 寸法 |
| `img.get(x, y) -> Long` | 1ピクセル。`0xRRGGBBAA`に詰めた値 |
| `img.copy() -> Image` / `img.save_png(path) -> Bool` / `img.to_png() -> String` | コピー / PNGに書く / PNGのバイト列 |
| `img.fill(r, g, b, a = 255)` | 全ピクセル |
| `img.pixel(x, y, r, g, b, a = 255)` | 1ピクセル |
| `img.rect(x, y, w, h, r, g, b, a = 255)` / `img.rect_line(x, y, w, h, r, g, b, a = 255)` | 塗り / 枠線の矩形 |
| `img.circle(x, y, radius, r, g, b, a = 255)` / `img.circle_line(x, y, radius, r, g, b, a = 255)` | 塗り / 枠線の円 |
| `img.line(x0, y0, x1, y1, thick, r, g, b, a = 255)` | 線 |
| `img.triangle(x0, y0, x1, y1, x2, y2, r, g, b, a = 255)` | 塗り三角形 |
| `img.text(s, x, y, size, r, g, b, a = 255, font = nil, spacing = 0.0)` | `Font`でテキスト。組み込みフォント（`nil`）はウィンドウがあってはじめて存在する |
| `img.gradient(r1,g1,b1, r2,g2,b2, direction = 0)` | 画像全体の線形グラデーション。`direction`は度で、0が上 → 下、90が左 → 右 |
| `img.gradient_radial(density, r1,g1,b1, r2,g2,b2)` | 中心 → 外周。`density`（0–1）は内側の色が届く距離 |
| `img.noise(seed, scale, amount = 255)` | Perlinノイズを`amount`（0–255）で混ぜる。`scale`は模様の大きさ |
| `img.cellular(tile, amount = 255)` | `tile`ピクセルのWorleyセルを混ぜる（砂利、石） |
| `img.blit(src, x, y, r = 255, g = 255, b = 255, a = 255)` | 別の画像を色を掛けて重ねる |
| `img.blit_rot(src, x, y, rot = 0.0, scale = 1.0)` | 同じく、中心を`(x, y)`に置いて回転・拡縮 |
| `img.blur(radius)` / `img.tint(r, g, b)` / `img.invert()` / `img.grayscale()` / `img.brightness(k)` | 画像全体のパス |
| `img.flip_v()` / `img.flip_h()` / `img.rotate(degrees: Long)` / `img.resize(w, h)` / `img.crop(x, y, w, h)` | 幾何（`rotate`は整数の度） |
| `img.to_normal(strength = 1.0)` | 高さ（赤チャンネル）をタンジェント空間の法線マップに。+Yが上、端はラップするのでタイルの法線もタイルする |

描画呼び出しはfluentなので、テクスチャ1枚が1式になる:

```culebra
# doctest: skip
let asphalt = Scene.Image.new(256, 256).fill(60, 60, 64).noise(3, 4.0, 90).cellular(24, 40)
let road = view.add_material().texture(view.texture(asphalt)).pbr(0.0, 0.9)
```

`img.get`は厳密で、CPUラスタはどのプラットフォームでも同じバイト列になります。
描画フレームはゆるく比較するしかないところを、テストはピクセルを断言できます。

ライティングはview上で設定する:

| メソッド | 効果 |
| --- | --- |
| `view.background(r, g, b)` | クリア色 |
| `view.sky(tr,tg,tb, br,bg,bb, backdrop = true)` | 天頂 → 地平のグラデーション。反射環境で、`backdrop`なら景色の後ろにも描く |
| `view.sun(dx,dy,dz, intensity, r,g,b)` | 指向性ライト（2カスケード影）。`(0, 0, 0)`は方向を指さないので拒否される |
| `view.ambient(intensity, r, g, b)` | フィルライト |
| `view.sun_shadows(reach, size, sr, sg, sb, kr, kg, kb)` | 以後の`render_to`で、`mat.baked_sun`の面に`view.sun`の影を落とす。届くのは目から`reach`メートルまで（0で切る）。`size`は影の地図の1辺のテクセル数、`(sr, sg, sb)`と`(kr, kg, kb)`は、色に焼き込んだ太陽の光と空の光（下記） |
| `view.shadow_triangles() -> Long` | ビューを開いてからその地図に描いた三角形の数 |
| `view.fog(start, end, r, g, b)` | 距離フォグ。`start`から`end`メートルにかけて色へ溶ける（`"over"`以外の`blend`は消えていく。「マテリアル・ライティング・テクスチャ」を参照）。`height_fog`も同じ |
| `view.height_fog(density, falloff, r, g, b)` | 指数の高さフォグ。世界の高さ`y`での密度は1メートルあたり`density * exp(-falloff * y)`（`y = 0`が海面）で、面は`1 - exp(-tau)`の割合で色へ寄る。`tau`はその密度を目からの直線に沿って積分した量。地表近くに溜まり、高さとともに薄くなるので、上空から真下を見ると澄み、遠い水平方向は霞む。`falloff = 0`なら一様なフォグ。`fog()`を後から呼ぶまで`fog()`の代わりに効く。負の値や有限でない値はログに出して、フォグは変えない |
| `view.screenshot(path)` | 描いている途中のフレームをPNGに保存 — `render_3d()` / `begin_2d()`の後、`present()`の前に呼ぶ。後では表示済みバッファは既に無く、1〜2フレーム古い絵になる |

### 2D オーバーレイ

`render_3d()`（または`begin_2d()`）の後、これらが上に描かれます（HUD用）。開いた
`canvas()`の中にも描け、それがテクスチャを描く方法です。座標はウィンドウ座標、
角度は度で、すべての呼び出しは共有の`alpha()`を使います。
ウィンドウに描いた図形の縁はなめらかになります（ディスプレイが対応していれば1画素に
4サンプルで、1920×1080のウィンドウでGPUのメモリを約115 MB使います）。`canvas()`の中では
なめらかになりません。

| メソッド | 効果 |
| --- | --- |
| `view.alpha(a)` | 以降の2D描画の不透明度（0–255） |
| `view.text(s, x, y, size, r, g, b, font = nil, spacing = 0.0, rot = 0.0)` | `Font`で、`font`が`nil`なら組み込みビットマップフォントでテキスト描画。`rot`は`(x, y)`まわりの回転 |
| `view.text_width(s, size, font = nil, spacing = 0.0) -> Float` / `view.text_height(s, size, font = nil, spacing = 0.0) -> Float` | `text`が占める矩形（右寄せ・中央寄せ用） |
| `view.text_baseline(size, font = nil, spacing = 0.0) -> Float` / `view.text_em(size, font = nil, spacing = 0.0) -> Float` | `size`で描いた文字の、`text`の`y`からベースラインまでの距離と、emの高さ（フォントをベースラインでそろえ、emで大きさを決める用） |
| `view.rect(x, y, w, h, r, g, b)` / `view.rect_line(x, y, w, h, thick, r, g, b)` | 塗り / 枠線の矩形 |
| `view.rect_round(x, y, w, h, roundness, r, g, b)` / `view.rect_round_line(x, y, w, h, roundness, thick, r, g, b)` | 丸角（`roundness`は0–1） |
| `view.rect_gradient(x, y, w, h, r1,g1,b1, r2,g2,b2, horizontal = false)` | 上 → 下（または左 → 右）のグラデーション |
| `view.circle(x, y, radius, r, g, b)` / `view.circle_line(x, y, radius, r, g, b)` | 塗り / 枠線の円 |
| `view.circle_gradient(x, y, radius, r1,g1,b1, r2,g2,b2)` | 中心 → 外周のグラデーション（ランプ） |
| `view.ring(x, y, r_in, r_out, a0, a1, r, g, b)` | 2つの半径の間の弧帯、`a0`から`a1`まで（ゲージ） |
| `view.line(x0, y0, x1, y1, thick, r, g, b)` | 線 |
| `view.triangle(x0, y0, x1, y1, x2, y2, r, g, b)` | 塗り三角形。巻き方向は問わない |
| `view.poly(x, y, sides, radius, rot, r, g, b)` | 正多角形 |
| `view.sprite(tex, x, y, w, h, rot = 0.0, ox = 0.0, oy = 0.0, r = 255, g = 255, b = 255, lut = nil, lut_amount = 1.0, vignette = 0.0, grain = 0.0, seed = 0)` | `Texture`を`w`×`h`の箱に描く。箱の中の点`(ox, oy)`が`(x, y)`に来るように置き（箱の左上は`(x - ox, y - oy)`）、その点のまわりに`rot`度回して、色を掛ける（白 = そのまま）。`lut`、`vignette`、`grain`でグレーディングする（下記） |
| `view.sprite_rec(tex, sx, sy, sw, sh, x, y, w, h, rot = 0.0, ox = 0.0, oy = 0.0)` | テクスチャの部分矩形（アトラス）。置き方と回し方は`sprite`と同じ |
| `view.clip(x, y, w, h)` / `view.clip_end()` | 間の描画を矩形にクリップ |

スプライトは、`render_3d()`のpostパスがフレームにするのと同じようにグレーディングできます。
postパスを通らない`render_to`の絵に見た目を付ける方法がこれです。各画素は、色を掛けたあとに

1. `lut`へ`lut_amount`だけ混ぜる（`view.lut`が受け取るのと同じLUTを、同じ読み方で）
2. `1 - vignette * smoothstep(0.35, 1.0, d)`を掛ける。`d`は描いた箱の中心からの距離で、
   対角線の半分を1とする
3. 3つのチャンネルに等しく`grain * n`を足す。`n`は-1..1で、テクスチャのテクセルと
   `seed`（整数。32ビットとして読む）のハッシュ

を通り、最後にクランプされます。k×k画素に拡大した1テクセルはグレインの値を1つだけ
持つので、グレインは絵そのものの粒になります。同じseedなら同じグレインになり、
フレームごとにseedを変えると粒が動きます。テクスチャはふつうのスプライトと同じく
自分のフィルタでサンプルされ、グレーディングされるのはこの描画だけです。後に描く
HUDは自分の色のままです。`lut`が`nil`で`vignette`と`grain`が0（既定）なら、
ふつうのスプライトです。

```culebra
# doctest: skip — opens a window
let shot = view.render_target(320, 180, supersample: 4).filter("point")
mut frame = 0
while !view.closing() {
  view.render_to(shot, 0.0, 300.0, 0.0, 0.0, 300.0, -1000.0, 0.0, 1.0, 0.0, 55.0)
  view.begin_2d()
  view.sprite(shot, 0.0, 0.0, 1280.0, 720.0, lut: kodachrome, lut_amount: 0.8,
              vignette: 0.35, grain: 0.04, seed: frame)
  view.text("ALT 1200", 16.0, 16.0, 20, 255, 255, 255)   # not graded
  view.present()
  frame += 1
}
```

パスはスカラpushで組みます。`view.path_begin()`で始め、頂点ごとに`view.path_to(x, y)`を呼び、
`view.path_close()`で始点に戻ります。そのうえで`view.path_fill(r, g, b)`（始点からの
ファン。凸形状向け）、`view.path_strip(r, g, b)`（左右ペアのリボン。ミニマップの
コース）、`view.path_stroke(thick, r, g, b)`（輪郭）、`view.path_spline(thick, r,
g, b)`（4点以上を通るCatmull-Rom曲線）のいずれかで描きます。点は次の`path_begin()`
まで残るので、塗ってから輪郭を引けます。

### フォント

`view.font(path, size, chars = "") -> Font`はTTF/OTFを1つのピクセルサイズで
グリフアトラスに焼きます。`view.font_bytes(data, size, chars = "") -> Font`は
ファイルのバイト列から同じことをします。`Dir.embedded`の資産に使えるので、One Binaryの
ゲームがフォントを自分の中に持てます。`chars`は含めるグリフです（`""`は印字可能
ASCII）。数字と数語のHUDはそれだけ列挙して小さなアトラスを得て、日本語を使うなら
使う文字を列挙します。読めないフォントは`RuntimeError`で、組み込みフォントへ
黙って落ちて計測がずれることはありません。アトラスは、各グリフを`size`四方と数えて
8192ピクセル四方に収まらなければなりません。超える場合（印字可能ASCIIなら約750、
2000文字なら約160が目安）は、グリフを焼く前に`ValueError`
（`view.font: 2000 glyphs at size 300 is too large`）になります。文字を減らすか、
大きさを下げてください。`font.size() -> Float`と
`font.glyphs() -> Long`で作った内容を読み戻せます。テクスチャと同じく、フォントは
作ったviewのものです。

`size`はフォントのアセンダーからディセンダーまでの高さ（raylibとstb_truetypeの
測り方）で、emではありません。そのため、同じ`size`の2つのフォントで文字の大きさが
違うことがあります。`view.text_baseline(size, font)`は`text`の`y`からベースライン
までの距離を、`view.text_em(size, font)`はemの高さを、どちらも`size`で描いたときの
値で返します。`font`がnilなら組み込みフォントの値で、そのemはセルの高さです。
`text`と同じく、`spacing`が0なら10より小さい`size`は10で描きます。`spacing`は
このためにあります。ピクセルフォントは、emがドット数の整数倍のピクセルになると
にじみません。一度読み込み、そのemのピクセルの高さを`em`として
`size * em / view.text_em(size, font)`で読み直します。2つのフォントの文字を1行に
並べるときは、それぞれを`text_baseline`だけ上に描けば、ベースラインがそろいます。

### 入力

入力は毎フレームviewからポーリングします。キーは名前で指します。**`Canvas.key`と
`Term.poll`と同じ語彙**で、印字可能な1文字（`"a"`、`" "`、`"-"`）か特殊キー名
（`"up"` / `"down"` / `"left"` / `"right"`、`"enter"`、`"escape"`、`"tab"`、
`"backspace"`、`"insert"`、`"delete"`、`"home"`、`"end"`、`"pageup"`、
`"pagedown"`、`"f1"`…`"f12"`。`"space"`は`" "`の読みやすい別名）。未知の名前は
押されることのないキーになります。`"shift"`、`"ctrl"`、`"alt"`、`"cmd"`はそれぞれ左右
どちらかのキーで、テンキーのキーは本体の同じキーの名前です（テンキーの0は`"0"`）。
1つの名前の2つのキーは、1つのキーとして読みます。最初の1つが押されたときに押され、最後の1つが離されたときに離されます。
英字は物理キーを指すので、Shift+Eでも`"e"`は押されたままです。Escはここでは普通のキーで、ウィンドウを閉じる
手段ではありません。ループは閉じるボタンか`view.quit()`で終わります。

入力中の1行（名前、検索）は、キーではなく文字として読みます。`view.text_input(true)`で
プラットフォームのテキスト入力を入れ、`view.typed()`がこのフレームに打たれた文字を、打った順に、
Shift、キーボードの配列、入力メソッド（IME）を通した形で返します。ウィンドウを開いたときは切で、
切の間`typed()`は空です。テキスト入力は押し続けたキーをプラットフォームの合成とIME
（macOSの長押しのアクセント選択）に通すので、操縦のために押し続けるキーには向きません。
入力欄を開いている間だけ入れ、閉じたら切ります。入れている間もキーは押されたものとして読めます。
ただしIMEが変換中の文字に取ったキーは、確定するまで押されたことにも打たれたことにもなりません。
`Canvas.typed()`が待ち行列から引き取るのに対し、`typed()`は`key_pressed`と同じくそのフレームの答えです。

ゲームパッドのボタンと軸も名前で指します。SDLのマッピングDBがどのパッドも
正規化するレイアウトに従い、フェイスボタンは`"a"` `"b"` `"x"` `"y"`
（Xboxの文字 — PlayStationパッドでは`"a"`が×）、十字キーは`"up"` `"down"`
`"left"` `"right"`、ショルダーは`"lb"` `"rb"`、トリガーは`"lt"` `"rt"`、
`"select"` `"guide"` `"start"`、スティック押し込みは`"l3"` `"r3"`です。軸は`"lx"`
`"ly"` `"rx"` `"ry"` `"lt"` `"rt"`です。`index`でパッド（0–3）を選び、既定は最初の1台です。
マウスはウィンドウ座標で報告し、ボタンは`"left"`・`"right"`・`"middle"`です。

| メソッド | 結果 |
| --- | --- |
| `view.key(name) -> Bool` | キーが押下中 |
| `view.key_pressed(name) -> Bool` / `key_released(name) -> Bool` | このフレームで押された / 離された |
| `view.text_input(on)` / `view.typed() -> String` | プラットフォームのテキスト入力の入 / 切（ウィンドウを開いたときは切） / 入の間にこのフレームで打たれた文字 |
| `view.pad_available(index = 0) -> Bool` | ゲームパッド接続あり |
| `view.pad_axis(name, index = 0) -> Float` | 軸の値。スティックは-1〜1で中央が0、トリガーは離して-1、引ききって1 |
| `view.pad(name, index = 0) -> Bool` / `pad_pressed(name, index = 0) -> Bool` | ボタン押下中 / 今押された |
| `view.rumble(left, right, sec, index = 0)` | ハプティクス（SonyパッドとXInput。Xbox × macOSは無音） |
| `view.pad_name(index = 0) -> String` / `view.gamepad_mappings(db)` | パッド識別 / SDLマッピングDB読込 |
| `view.joy_count() -> Long` / `joy_name(index = 0) -> String` / `joy_guid(index = 0) -> String` | 汎用ジョイスティック（フライトスティック、ヨーク、ペダル。ゲームパッドも）の数 / 機器の名前 / 機種のGUID |
| `view.joy_axes(index = 0) -> Long` / `joy_buttons(index = 0) -> Long` / `joy_hats(index = 0) -> Long` | 機器が持つ数 |
| `view.joy_axis(axis, index = 0) -> Float` / `joy(button, index = 0) -> Bool` / `joy_hat(hat, index = 0) -> Long` | 生の軸（-1〜1） / ボタン押下中 / ハットのビット（1上、2右、4下、8左）。機器自身の番号で。[`Canvas`のジョイスティック](#ジョイスティック)と同じ |
| `view.mouse_x()` / `mouse_y() -> Float` | ポインタ位置 |
| `view.mouse_dx()` / `mouse_dy() -> Float` | 前フレームからの移動量（capture中も） |
| `view.mouse_wheel() -> Float` | このフレームのホイール量 |
| `view.mouse(button) -> Bool` / `mouse_pressed(button) -> Bool` | マウスボタン押下中 / 今押された |

### 音声

Sceneは音声を持ちません。音は名前空間[`Audio`](#40-audio)で、Sceneのプログラムも
ほかのプログラムと同じようにそれを使います。

### 最小のシーン

```culebra
# doctest: skip — ウィンドウを開く
let view = Scene.View.new(960, 540, "spinner")
view.target_fps(60)
view.background(30, 34, 42)
view.sun(0.5, -0.8, -0.3, 1.2, 255, 245, 230)
view.ambient(0.4, 180, 200, 220)

let gold = view.add_material().rgb(230, 180, 60).pbr(0.9, 0.3)
let box = view.add_box(2.0, 2.0, 2.0).material(gold)

mut a = 0.0
while !view.closing() {
  a += view.dt()
  box.yaw(a)
  view.camera(4.0, 3.0, 5.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 55.0)
  view.render_3d()
  view.text("culebra scene", 20.0, 20.0, 28, 235, 235, 240)
  view.present()
  if view.key_pressed("escape") { view.quit() }
}
view.drop()
```

---

## 29. `Net`

生のTCP / UDPソケットと名前解決を扱います。[§15 Http](#15-http) の下位レイヤです。
ブロッキングで、タイムアウトはソケットごとに設定します。`Http`と同じく
asyncではなくスレッドのモデルです。メインスレッドを止めたくないサーバは
[`Isolate`](#12-isolate) の中で動かします。

転送の失敗（接続拒否・名前解決失敗・切断・タイムアウト）は`NetError`を
送出します。メッセージにはOSの文言をそのまま使いますが、タイムアウトだけは
常に`timed out`です。ブロック中の`read` / `accept` / `recv_from`は割り込み可能で、
Ctrl+Cを一回押せば`Interrupted`になります（ハングしません）。

ポートを受け取る入口（`connect` / `listen` / `udp` / `send_to`）はすべて
0〜65535だけを受け付けます。範囲外のポートを渡すと、ソケットを開く前に`ValueError`
（`Net.listen: port must be between 0 and 65535, got 70000`）になります。

ソケットハンドルは **Sendableではありません**。ソケットはそれを開いたスレッドに
属します。別スレッドで待ち受けるなら、そのアイソレートの中で開いてください。

### `Net.connect(host: String, port: Long, timeout: Long = 0) -> Socket`

`host:port`へ接続します。`timeout`はミリ秒（`0` = 無制限）で、接続の待ち時間を
制限し、そのままこのソケットの読み書きタイムアウトにもなります。

```culebra
# doctest: skip — ネットワークに出る
let s = Net.connect("example.com", 80, timeout: 5000)
s.write("GET / HTTP/1.0\r\nHost: example.com\r\n\r\n")
s.shutdown_write()  # リクエスト完了をサーバに伝える
inspect(s.read())   # サーバが閉じるまで読む
s.close()
```

**`Socket`ハンドル** は [§4 File](#4-file) と同じreader/writerの形なので、
読むだけのコードは両方で動きます。

| メソッド | 効果 |
| --- | --- |
| `read(n = nil)` | 最大`n`バイト（ソケットでは短い読み取りが正常）。`nil`は相手が閉じるまで読む。EOFでは`""` |
| `read_line()` | 1行（行末は除去）。ストリームが終わったら`nil` |
| `read_exact(n)` | ちょうど`n`バイト。相手が途中で閉じたら短い読み取りではなく`NetError` |
| `lines()` | 行イテレータ。相手が閉じると終了する。ファイルの`f.lines()`と違いソケットは閉じない（通常この後に返信するため） |
| `write(data)` | `data`を全バイト書く |
| `shutdown_write()` | ハーフクローズ: 返信を読みながら相手にEOFを伝える |
| `local_addr()` / `peer_addr()` | 自分側 / 相手側の`{host, port}` |
| `set_timeout(ms)` | 読み書きのタイムアウト（ms）。`0`は無制限 |
| `set_nodelay(on = true)` | Nagleアルゴリズムを無効化（小さい書き込みを即送信） |
| `is_open()` / `close()` | 生存確認 / クローズ（冪等。スコープを抜けたハンドルはGCも閉じる） |

行の終端は`\n`のみで、末尾の`\r`は除去されます。このためCRLFプロトコルが
そのまま読めます。（ファイルの`f.lines()`は単独の`\r`でも区切りますが、ソケットでは
できません。CRLFが2つのパケットに分かれて届いたときにブロックしうる1バイト先読みが
必要になるためです。）

### `Net.listen(port: Long, host: String = "0.0.0.0", backlog: Long = 0) -> Listener`

bindしてlistenします。`port: 0`を渡すとOSが空きポートを選び、`listener.port`で
読み戻せます。テストで固定ポートの衝突を避ける確実な方法です。

```culebra
# doctest: skip — ポートを listen して割り込みまで待つ
let server = Net.listen(7000)
println("listening on " + server.port.to_string())
for conn in server {
  # ループで accept
  conn.write("hello " + conn.peer_addr().host + "\n")
  conn.close()
}
```

| メンバ | 効果 |
| --- | --- |
| `port` / `host` | 実際にbindしたアドレス（エフェメラルポートもここに出る） |
| `accept()` | 接続が来るまでブロックし、`Socket`を返す |
| `for conn in listener` | ループでacceptする。止めるときは本体で`break` |
| `serve(handler, workers = 0)` | ループでacceptし、`handler(conn)`をワーカープールで実行する。中断されるまでブロック |
| `set_timeout(ms)` | `accept`が待つ上限（超えたら送出）。acceptしたソケットもこれを引き継ぐ |
| `is_open()` / `close()` | `Socket`と同じ |

`accept`と`for conn in listener`は逐次処理で、ハンドリングもacceptした
スレッドで走ります。このため遅い接続が次の接続をブロックします。

### `listener.serve(handler, workers = 0)` — 並行版

`serve`はacceptを続けながら、ハンドラをワーカースレッドのプールで実行します。
遅い接続がacceptループを止めることはありません。

```culebra
# doctest: skip — ポートを listen して割り込みまで待つ
let server = Net.listen(7000)
server.serve(fn (conn) {
  for line in conn.lines() {
    conn.write(line.upper() + "\n")
  }
}, workers: 8)  # Ctrl+C までブロック
```

- `workers: 0`（既定）はCPU数に応じたプール（最小4、最大8）になります。正の数を
  渡せば固定できます。各ワーカーが自分のランタイムを持つのでグローバルロックはなく、
  **真に並列**に処理されます。
- 各ワーカーがハンドラを自分のヒープに再構築するため、ハンドラは **Sendable**
  でなければなりません（可変変数や非Sendableな値をキャプチャできません）。非
  Sendableなハンドラを渡すと、最初の接続時ではなく`serve`自身が`SendError`を
  送出します。読み取り専用データの共有には [`Shared.new`](#12-isolate) を使い、
  接続ごとのリソースはハンドラの中で開いてください。
- ハンドラがreturnすると接続は閉じられます。ハンドラが送出した場合は **その
  接続だけ** が閉じられ、ワーカーもサーバも動き続けます（`Http.server`と違い、
  `500`に変換できるレスポンスが存在しないためです）。
- `serve`はブロックします。Ctrl+C（またはこれを動かしているアイソレートのdrop）
  でacceptループが止まり、実行中のハンドラを待ってから`Interrupted`を送出
  します。メインスレッドで別の作業を続けたいなら
  [`Isolate`](#12-isolate) の中で動かしてください。

HTTPを話すなら [`Http.server`](#httpserver---object) を使ってください。同じワーカー
モデルの上に、ルーティング・静的ファイル・ストリーミング・WebSocketを備えています。

### `Net.udp(port: Long = 0, host: String = "0.0.0.0") -> UdpSocket`

`host:port`にbindしたデータグラムソケットを開きます（`port: 0` = エフェメラル）。

```culebra
# doctest: skip
let sock = Net.udp(9000)
sock.set_timeout(2000)
let msg = sock.recv_from()  # {data, host, port}
sock.send_to("ack", msg.host, msg.port)
```

| メンバ | 効果 |
| --- | --- |
| `port` / `host` | bindしたアドレス |
| `send_to(data, host, port)` | データグラムを1つ送る（全部送るか送らないかで、部分書き込みはない） |
| `recv_from(max = 65536)` | データグラムを1つ`{data, host, port}`で受け取る。UDPの仕様どおり、`max`を超えた分は切り捨てられる |
| `set_broadcast(on = true)` | ブロードキャストアドレスへの送信を許可 |
| `set_timeout(ms)` / `is_open()` / `close()` | `Socket`と同じ |

UDPにはEOFも接続もありません。空のデータグラムもデータであり、相手がいなくなっても
エラーにはならず、単に何も届かなくなります。

### `Net.resolve(host: String) -> Array<String>`

`host`が解決する数値アドレスを、リゾルバの順序で重複を除いて返します。数値
アドレスはそれ自身に解決されます。解決できない名前は`NetError`になります。

```culebra
# doctest: skip
inspect(Net.resolve("localhost"))  # => ["127.0.0.1", "::1"]
```

### Playground では使えない

ブラウザに生のソケットはないので、WebAssemblyビルドでは`Net`のすべての
呼び出しが`NetError: networking is not available in this build`を送出する。

---

## 30. `Desktop` / `Webview`

Web技術で書くデスクトップGUI: ローカルHTTPサーバがUIを配信し、
**ネイティブWebView** ウィンドウがそれを表示し、全体が1バイナリに
なります。`Webview`はOS自身のエンジン（macOSはWKWebView、Linuxは
WebKitGTK、WindowsはWebView2）をラップするので、ブラウザは同梱しません。
どちらの名前空間もデフォルトビルドに含まれます（`-DCULEBRA_ENABLE_WEBVIEW=OFF`
で無効化。エンジンのヘッダが無ければ自動で無効化されます。必要なのは、LinuxならGTK4 /
WebKitGTKのdevパッケージ、Windowsなら`WebView2.h`です）。
`culebra build`は実際に参照しているプログラムに対してのみ
WebViewフレームワークをリンクします。

これらのヘッダが要るのはビルド時だけです。バイナリはウィンドウ生成時に
エンジンをロードします（Windowsはvendoredヘッダ自身のローダー、Linuxは
`dlopen`）。したがってエンジンの無い機械でも起動し、ウィンドウを開かない
プログラムはそこで問題なく動きます。エンジンが無いままウィンドウを要求すると
`webview: failed to create window`になります。

### 全体の構成

この機能には性質の異なる3つの要素が関わっていて、混同しやすいので
整理します。

| 要素 | 何であるか |
| --- | --- |
| `Desktop` | culebraの1呼び出しfacade — HTTPサーバを起動し、その上にウィンドウを開き、ウィンドウが閉じるまでブロックし、閉じたらサーバを止める |
| `Webview.Window` | 生のネイティブウィンドウ・バインディング — プラットフォームのWebViewエンジンに支えられた1個のOSウィンドウで、URLへのナビゲートや生HTMLの読み込みができる |
| `window` | 標準JSの**グローバルオブジェクト** — ネイティブウィンドウが表示しているWebページの内側に存在する。culebraのAPIではなく、ただのJavaScript |

`Desktop.run`は`Webview.Window`の上に組み立てられています。ローカルHTTP
サーバを起動し、そのサーバのloopback URL（`http://127.0.0.1:PORT`）へ
ウィンドウを生成してナビゲートします。そこから先、ネイティブウィンドウと
それが描画するページは、2つの独立した経路でやり取りします。

- **loopback HTTP。** ページ側のJSは`Desktop.run`が起動したサーバに対して
  `fetch('/__quit', {method: 'POST'})`を呼べます（このルートは自動登録
  済みです）。culebra側のコードなら`Desktop.quit()` /
  `Webview.Window.quit()`を直接呼べます。これは*サーバ側やページ側*から
  *ネイティブウィンドウ*に「閉じてよい」と伝える経路です。
- **ページの`window`上の2つのプロパティ。** ネイティブ側はフレーム自身の
  閉じるボタンを尊重する前に、ページの`window`が`__culebra_before_close__`
  を定義しているか確認します。定義されていれば、そのフック単独が閉じるか
  どうか・いつ閉じるかを決め、準備ができたら`window.__culebra_close__()`
  を呼びます。これは*ページ*から*ネイティブウィンドウ*へ「（確認ダイアログ
  などを経て）閉じても安全」と伝える経路です。詳細は後述の
  [ページの`window`オブジェクト](#ページのwindowオブジェクト)を参照してください。

要するに、`Desktop`が全体を統括し、`Webview.Window`はそれが操作する
ネイティブウィンドウであり、`window`はそのウィンドウがたまたま表示している
ページの内側にある、ごく普通のブラウザのグローバルオブジェクトです。
culebraはそれを生成も所有もせず、その上にある2つの決められた名前の
プロパティを読み書きするだけです。

### `Desktop.run(config: Object) -> Nil`

1呼び出しのfacade: サーバを起動し、その上にウィンドウを開き、ウィンドウが
閉じるまでブロックし、閉じたらサーバを止めます。

| キー | デフォルト | 意味 |
| --- | --- | --- |
| `title` | `'culebra'` | ウィンドウタイトル |
| `size` | ウィンドウ既定値 | `[width, height]`（ピクセル） |
| `assets` | — | `/`に配信する静的ルート。任意の`Dir`（[Dirを配信する](#dirを配信する)）。通常は`Dir.embedded('dist')` — devではディスクから読み、`culebra build`ではバイナリに焼き込まれる |
| `routes` | — | `fn (srv) { ... }`。アプリ自身のルートを`Http`サーバ（§15）に登録する |
| `port` | `8731`、だめならOS任せ | サーバがbindするloopbackポート。未指定: まず`8731`を試し、使用中なら（別のculebraデスクトップアプリなど）OSが選ぶ空きポートに切り替える — ポートが変わるとページのorigin、つまり`localStorage`も変わる点に注意。明示指定: そのポートにbindするか失敗する |
| `workers` | `4` | サーバのワーカースレッド数 |

`POST /__quit`ルートが自動登録されるので、ページ側からアプリを閉じられます
（`fetch('/__quit', {method: 'POST'})`）。culebra側からは`Desktop.quit()`。

```culebra
# doctest: skip — ウィンドウを開く
Desktop.run({title: 'culebra desktop', size: [
  720,
  560,
], assets: Dir.embedded('dist'), routes: fn (srv) {
  srv.get('/api/hello', fn (req) {
    {content_type: 'application/json', body: JSON.stringify({message: 'hello'})}
  })
}})
```

### `Webview.Window` — 生のバインディング

サーバが要らない場合（インラインHTML、あるいはリモートURL）はこちらを
直接使います。

| メソッド | 効果 |
| --- | --- |
| `Webview.Window.new()` | ウィンドウを生成 |
| `w.set_title(title)` | タイトル設定 |
| `w.set_size(width, height)` | サイズ変更 |
| `w.set_html(html)` | HTML文字列を読み込む |
| `w.navigate(url)` | URLを読み込む |
| `w.run()` | ネイティブイベントループを実行（終了までブロック） |
| `w.terminate()` | このウィンドウの`run()`を終了 |
| `Webview.Window.quit()` | いま`run()`中のウィンドウを終了 — 別スレッド（例: HTTPハンドラ）から呼べる |
| `Webview.Window.is_running()` | ウィンドウがイベントループを回している間`true`。`quit()`の前提ではない（早く届いたquitは保持される）が、別スレッドがループの起動を待てる |

```culebra
# doctest: skip — ウィンドウを開く
let w = Webview.Window.new()
w.set_title('hello')
w.set_size(480, 320)
w.set_html('<h1>hi from culebra</h1>')
w.run()
```

**ウィンドウが見えるようになるタイミング。** macOSでは、ページが最初のフレームを
画面に出すまでウィンドウを透明にしてあります。空の白い矩形が一瞬見えてから中身が
出るのではなく、最初から中身が見えます。フレームを報告しないページ（JavaScript
無効、完了しないナビゲーション）は1.5秒後に空のまま表示します。見えないままより
はましだからです。WindowsとLinuxは`set_size`の時点でウィンドウを表示するので、
空のフレームは依然として一瞬見えます。

### ページの`window`オブジェクト

ネイティブウィンドウとそれが表示するページは、「閉じてよいか」をやり取りします。
そのときに使うのは、ページ自身の`window`の上にある、名前が決められた
2つのプロパティです。`window`はculebraが定義・所有するものではなく、
ただの標準JSグローバルオブジェクトです。ページ側で何かをimportする必要はなく、culebraはページが
そこに置いたものを読んで呼び出すだけです。

フレーム自身の閉じるボタンを押しても、ウィンドウはそのままでは閉じません。

1. 閉じる前に、ネイティブ側はページが`window.__culebra_before_close__`を
   定義しているか確認します。
2. 定義されていれば、そのフック単独が閉じるかどうか・いつ閉じるかを
   判断します（confirmダイアログや未保存チェックなど）。準備ができたら
   `window.__culebra_close__()`を呼びます。これはページ内のquitボタンから
   直接呼んでもよい関数で、`Desktop.run`を使っているかどうかを問いません。
3. `__culebra_before_close__`を定義していないページは、これまで通り即座に
   閉じます。

```js
// ページ自身のJS — culebra側のコードではない
window.__culebra_before_close__ = () => {
  if (confirm('未保存の変更を破棄しますか？')) {
    window.__culebra_close__()
  }
  // __culebra_close__()を呼ばずに戻れば、閉じるのはキャンセルされる
}
```

---

## 31. `Vector2`

グラフィックス/ゲームコード向けの最小限の2D floatベクトルです。言語組み込み
ではなく普通のculebraクラスです。要素は常に`Float`です。`new`は
`Long | Float`を受け取って変換するので`Vector2.new(1, 0)`は動きますが、
`.x` / `.y`が`Long`になることはありません。

`Vector2`は「Point」の代わりも兼ねます。位置と方向を型で区別しない
設計で、これはCGAL / nalgebraの厳密な分離よりもUnity / Godot /
three.jsの流儀に合わせたものです。標準ライブラリ全体の「必要最小限の
型数で済ませる」という方針とも一致します。`SharedBuffer`の固定レイアウト
レコード(§12)に使う`@packable class`パターンとは別物です。あちらは
演算を持たない生バイトレイアウト記述子で、`Vector2`は汎用の数学型です。

```culebra
let a = Vector2.new(3, 4)
inspect(a.length())             # => 5.0
inspect(a.normalized())         # => (0.6, 0.8)
inspect(a + Vector2.new(1, 1))  # => (4.0, 5.0)
```

| メンバー | 返り値 |
|---|---|
| `Vector2.new(x, y)` | `Vector2` |
| `a + b` / `a - b` | `Vector2`（成分ごと） |
| `a * k` / `k * a` | `Vector2`（スカラー；`k: Long \| Float`） |
| `-a` | `Vector2` |
| `a == b` | `Bool` — nominal判定: `Vector2`以外(同形の`Vector3`も含む)は常に`false`、例外は投げない |
| `a.hash()` | `Long` — 等しいvectorは同じhash値になるので、`Set`の要素やObjectのキーにできる |
| `a.dot(other)` | `Float` |
| `a.length()` / `a.length_squared()` | `Float` |
| `a.normalized()` | `Vector2`（単位長；ゼロベクトルは`ZeroDivisionError`、他の`Float / 0.0`と同じ） |
| `a.distance_to(other)` | `Float` |
| `a.distance_squared_to(other)` | `Float` — 平方根を省く。距離の比較や閾値判定用 |
| `"{a}"` / `to_string(a)` | `String` — `"(x, y)"` |

`cross()`は(`Vector2`・`Vector3`(§32)いずれにも)意図的に持たせて
いません。2Dの外積はスカラー(perp dot)、3Dの外積はベクトルを返す
非対称な演算で、このリポジトリのどのexampleでも必要とされなかった
ためです。

## 32. `Vector3`

`Vector2`(§31)の3D版です。設計(Float固定、独立したPoint型を
作らない、nominalな`==`)もメンバー構成も同じで、`x` / `y` / `z`
フィールドと`Vector3.new(x, y, z)`を持ちます。

```culebra
let a = Vector3.new(1, 2, 3)
inspect(a.length())                # => 3.7416573867739413
inspect(a + Vector3.new(1, 1, 1))  # => (2.0, 3.0, 4.0)
```

| メンバー | 返り値 |
|---|---|
| `Vector3.new(x, y, z)` | `Vector3` |
| `a + b` / `a - b` | `Vector3`（成分ごと） |
| `a * k` / `k * a` | `Vector3`（スカラー；`k: Long \| Float`） |
| `-a` | `Vector3` |
| `a == b` | `Bool` — nominal判定、`Vector2`と同様 |
| `a.hash()` | `Long` — `Vector2`と同様 |
| `a.dot(other)` | `Float` |
| `a.length()` / `a.length_squared()` | `Float` |
| `a.normalized()` | `Vector3`（単位長；ゼロベクトルは`ZeroDivisionError`） |
| `a.distance_to(other)` | `Float` |
| `a.distance_squared_to(other)` | `Float` — 平方根を省く。距離の比較や閾値判定用 |
| `"{a}"` / `to_string(a)` | `String` — `"(x, y, z)"` |

## 33. `Deque`

両端キューです。言語組み込みではなく普通のculebraクラスです。
成長するリングバッファ(配列 +
先頭インデックス + 要素数)で実装しているため、どちらの端での
`push`/`pop`も償却O(1)です。`Array`(言語仕様§18)は末尾でしか
伸縮しません(`push`/`pop`)。`Array`でFIFOキューを組もうとすると
`remove_at(0)`が必要になり、残り全要素をシフトするのでdequeue
1回がO(n)になります。先頭側を操作する場面では`Deque`を使ってください。
たとえばFIFOキュー(`push_back` + `pop_front`)、スライディングウィンドウ、
「どちら側か」を明示したいスタック(`push_back` + `pop_back`、
`Array.push`/`pop`と対応)です。

```culebra
let q = Deque.new()
q.push_back(1)
q.push_back(2)
q.push_front(0)
inspect(q.pop_front())  # => 0
inspect(q.pop_front())  # => 1
inspect(q.size())       # => 1
```

| メンバー | 返り値 |
|---|---|
| `Deque.new()` | `Deque` |
| `d.push_back(x)` | `Nil` |
| `d.push_front(x)` | `Nil` |
| `d.pop_back()` | `Any` — 取り除いた要素、空なら`nil` |
| `d.pop_front()` | `Any` — 取り除いた要素、空なら`nil` |
| `d.peek_back()` | `Any` — 空なら`nil`、取り除かない |
| `d.peek_front()` | `Any` — 空なら`nil`、取り除かない |
| `d.size()` | `Long` |
| `d.empty()` | `Bool` |
| `d.to_array()` | `Array` — スナップショット、前から後ろの順 |
| `d.iter()` | `Iterator` — `for x in d { ... }`が使える、前から後ろの順 |
| `"{d}"` / `to_string(d)` | `String` |

`Array.pop()`と同様、`pop_front`/`pop_back`/`peek_front`/
`peek_back`は空の`Deque`に対して例外を投げず`nil`を返します。
これは`Array.pop()`が既に受け入れているのと同じ曖昧さです(pushした
`nil`と空であることは戻り値だけからは区別できません)。

## 34. `PriorityQueue`

`Array`上の二分ヒープです。言語組み込みではなく普通のculebraクラスです。
`push`/`pop`はO(log n)で、
素朴な代替（`Array`をソート済みに保つ、あるいはpopのたびに最小値を
線形探索する）は1回あたりO(n log n)またはO(n)になります。

順序付けは`Array.sort`/`sort_by`(言語仕様§18)と同じ規約に従い
ます: `key:`が無ければ要素は`<`で比較され(クラスの`__lt__`が
尊重されます)、`reverse: true`でmax-heapに反転します。

```culebra
let pq = PriorityQueue.new()
pq.push(5)
pq.push(1)
pq.push(3)
inspect(pq.pop())   # => 1
inspect(pq.peek())  # => 3

let jobs = PriorityQueue.new(key: |j| j[0])
jobs.push((2, 'retry'))
jobs.push((1, 'ping'))
inspect(jobs.pop())  # => (1, 'ping')
```

| メンバー | 返り値 |
|---|---|
| `PriorityQueue.new(*, key: Function \| Nil = nil, reverse: Bool = false)` | `PriorityQueue` |
| `pq.push(x)` | `Nil` |
| `pq.pop()` | `Any` — 最小値(`reverse: true`なら最大値)を取り除いて返す、空なら`nil` |
| `pq.peek()` | `Any` — `pop()`と同じだが取り除かない、空なら`nil` |
| `pq.size()` | `Long` |
| `pq.empty()` | `Bool` |
| `"{pq}"` / `to_string(pq)` | `String` — `"PriorityQueue(size=n)"`(ヒープ配列そのものではない——要素の並びは優先度順ではないため) |

`Array.pop()`や`Deque`と同様、`pop`/`peek`は空のキューに対して
例外を投げず`nil`を返します。

## 35. `PEG`

パーサジェネレータです。**PEG**（parsing expression grammar）で文法を書き、その文法でパースします。
エンジンは同梱の[cpp-peglib](https://github.com/yhirose/cpp-peglib)で、culebra自身の
フロントエンドが使っているものと同じです。`peglint`が受理する文法は、ここでも同じように動きます。
APIもcpp-peglibのものです。`PEG.parser`はその`peg::parser`にあたり、メソッドも既定値も
コールバックも同じです（[違う点](#cpp-peglibと違う点)は章の最後にまとめてあります）。

```culebra
let calc = `
  Additive       <- Multiplicative '+' Additive / Multiplicative
  Multiplicative <- Primary '*' Multiplicative / Primary
  Primary        <- '(' Additive ')' / Number
  Number         <- < [0-9]+ >
  %whitespace    <- [ \t\r\n]*
`
let parser = PEG.parser(calc)
parser.enable_ast()
let (ok, ast) = parser.parse("1 + 2")
inspect(ok)                   # => true
inspect(ast.name)             # => 'Additive'
inspect(parser.parse("1 +"))  # => (false, nil)
```

**文法はバッククォートのraw string（`` `...` ``）で書きます。** エスケープ処理も
`{...}`補間も行わないので、`\t`・`[0-9]{2}`・`'`がそのまま文法に届きます。シングル
クォートのraw stringでも書けますが、PEGは`'literal'`という引用を多用するので、通常は
バッククォートのほうが書きやすくなります。

### 文法の記法

記法の全体は[cpp-peglib側](https://github.com/yhirose/cpp-peglib#syntax)にあります。
よく使うのは次の部分です。

| 形 | 意味 |
| --- | --- |
| `Name <- e` | 規則の定義 |
| `'text'` / `"text"` | リテラル |
| `[a-z]` | 文字クラス。`.`は任意の1文字 |
| `e1 e2` | 連接 — `e1`の次に`e2` |
| `e1 / e2` | 順序付き選択 — `e1`を試し、失敗したときだけ`e2` |
| `e*` `e+` `e?` | 繰り返し（貪欲、内部への後戻りなし） |
| `&e` `!e` | 先読み。消費せずに成功/失敗する |
| `< e >` | トークン境界。ノードがマッチしたテキストを保持する |
| `%whitespace <- e` | トークン間で読み飛ばすもの |
| `~e` | この要素を木から落とす |
| `{ no_ast_opt }` | 子が1つでもこの規則のノードを残す |
| `{ ast_name: Tag }` | 規則名の代わりに`Tag`としてノードを出す |

PEGは構成上、曖昧になりません。`/`は順序付きなので最初にマッチした選択肢が勝ち、解決すべき
曖昧性が生じないからです。裏を返せば順序が意味を持ち、`'a' / 'ab'`は`ab`にマッチしません。

### パーサオブジェクト

| 作り方 | 結果 |
| --- | --- |
| `PEG.parser()` | まだ文法を持たないパーサ |
| `PEG.parser(grammar)` | `grammar`のパーサ。文法が不正なら、何もパースできないパーサ |
| `PEG.parser(grammar, start)` | 文法の最初の規則ではなく`start`から始める |
| `p.load_grammar(grammar)` | `Bool` — 文法をロードできたか。できなかった理由はロガーに渡る |
| `p.load_grammar(grammar, start)` | 同じ。start規則つき |

| メソッド | 結果 |
| --- | --- |
| `p.parse(text)` | `(ok, val)` — パースできない入力なら`(false, nil)` |
| `p.parse(text, path)` | 同じ。コールバックに渡る対象名を指定（`vs.path`、`c.path`） |
| `p.parse(text, path, dt)` | 同じ。コールバックに渡る[ユーザーデータ](#ユーザーデータ)つき |
| `p.enable_ast()` | パーサ自身。以後`val`は[木](#木)になる |
| `p.enable_ast(collapse_mode, opt_mode)` | 同じ。子が1つのノードを、木を作りながら畳む |
| `p.optimize_ast(ast)` | 子が1つのノードを畳んだ木 |
| `p.optimize_ast(ast, opt_mode)` | 同じ。`opt_mode`が`false`なら`no_ast_opt`の規則だけを畳む |
| `p.enable_packrat_parsing()` | `Nil` — [メモ化](#packratパース)を有効にする |
| `p.set_logger(f)` | エラーごとに`f(line, col, msg)`または`f(line, col, msg, rule)`が呼ばれる |
| `p[rule]` | 規則。`action`・`predicate`・`enter`・`leave`に代入できる |
| `p[rule] = f` | `p[rule].action = f` |

| 木のヘルパー | 結果 |
| --- | --- |
| `PEG.walk(node)` | `Iterator` — そのノードと子孫を深さ優先・ソース順で |
| `PEG.find(node, name)` | 名前が`name`の最初のノード、なければ`nil` |
| `PEG.find_all(node, name)` | `[Node]` — 名前が`name`のノード全部 |
| `PEG.ast_to_s(node)` | `String` — インデント付きのダンプ。`peglint --ast`と同じ形 |

`parse`は`(ok, val)`を返します。cpp-peglibの`bool parse(s, val)`のout引数を、戻り値を1つ
増やして返すようにしたものです。`val`が何になるかは、パーサに何を設定したかで決まります。

| パーサの状態 | `val` |
| --- | --- |
| どれかの規則に[action](#セマンティックアクション)がある | start規則の値 |
| `enable_ast()`を呼んであり、actionは無い | 木 |
| どちらでもない | `nil` |

同じ手順を両方で書くと次のようになります。

| culebra | cpp-peglib |
| --- | --- |
| `let p = PEG.parser(grammar)` | `peg::parser parser(grammar);` |
| `let ok = p.load_grammar(grammar)` | `bool ok = parser.load_grammar(grammar);` |
| `let (ok, val) = p.parse(s)` | `bool ok = parser.parse(s, val);` |
| `let (ok, val) = p.parse(s, dt: d)` | `bool ok = parser.parse(s, d, val);` |
| `p.enable_ast()` / `p.optimize_ast(ast)` | `parser.enable_ast()` / `parser.optimize_ast(ast)` |
| `p.enable_packrat_parsing()` | `parser.enable_packrat_parsing()` |
| `p.set_logger(f)` | `parser.set_logger(f)` |
| `p["R"] = f`（`p["R"].action = f`と同じ） | `parser["R"] = f` |
| `p["R"].predicate = f` | `parser["R"].predicate = f` |
| `p["R"].enter = f` / `.leave = f` | `parser["R"].enter = f` / `.leave = f` |
| `nil`を代入する | 空の関数を代入する |
| `PEG.ast_to_s(ast)` | `peg::ast_to_s(ast)` |

文法に対して設定したものは、その文法と一緒に消えます。`load_grammar`はパーサを新しい文法で
最初からやり直すので、コールバックも`enable_ast()`も`enable_packrat_parsing()`も無くなり、
残るのはロガーだけです。文法を持たないパーサで呼んだ2つの`enable_`メソッドは何もしません。

ロードした文法はスレッドごとに保持されるので、同じ文法の2つ目のパーサは検索1回で済みます。
パーサがisolate境界を越えるときは、文法テキストが渡され、向こう側でロードし直されます。
共有されるものは何もありません。規則に代入したコールバックは他のクロージャと同じ規則で
越えるので、`mut`束縛を捕まえたコールバックを持つパーサは越えられません（`SendError`）。

### 木

`enable_ast()`を呼んだ後のパースは木を返します。ノードはただの`Object`なので、専用APIなしで
`match`で分解できます。

```culebra
let calc = `
  Additive       <- Multiplicative '+' Additive / Multiplicative
  Multiplicative <- Primary '*' Multiplicative / Primary
  Primary        <- '(' Additive ')' / Number
  Number         <- < [0-9]+ >
  %whitespace    <- [ \t\r\n]*
`
fn eval(n) {
  match n {
    {name: "Number", token} => to_long(token),
    {name: "Additive", nodes: [a, b]} => eval(a) + eval(b),
    {name: "Multiplicative", nodes: [a, b]} => eval(a) * eval(b),
    {nodes: [only]} => eval(only),
    _ => throw "unexpected {n.name}",
  }
}
let parser = PEG.parser(calc)
parser.enable_ast()
let (ok, ast) = parser.parse("(1 + 2) * 3")
inspect(eval(ast))  # => 9
```

| フィールド | 意味 |
| --- | --- |
| `name` | そのノードを作った規則名、または`ast_name`で上書きした名前 |
| `token` | トークンノードのマッチしたテキスト。枝ノードでは`""` |
| `nodes` | 子ノード。ソース順 |
| `line` / `column` | 入力中でのノード開始位置（1始まり） |
| `position` / `length` | バイトオフセットとバイト長。`s.slice(position, position + length)`がそのノードのテキスト全体 |
| `is_token` | `< ... >`のトークン境界から来たノードかどうか |
| `choice` | 順序付き選択のどの選択肢がマッチしたか（0始まり） |

`parent`リンクは持たせていません。ただのObjectの木に親ポインタを張ると参照サイクルになるからです。
下向きに辿り、必要なものは引数で持ち回ってください。

```culebra
let g = `
  Doc  <- Item+
  Item <- < [a-z]+ > _
  _    <- [ ]*
`
let parser = PEG.parser(g)
parser.enable_ast()
let (ok, doc) = parser.parse("ab cd")
inspect(PEG.find_all(doc, "Item").map(|n| n.token))  # => ['ab', 'cd']
inspect(PEG.find(doc, "Nothing"))                    # => nil
inspect(PEG.ast_to_s(doc))
# => |
# '+ Doc
#   - Item (ab)
#   - Item (cd)
# '
```

#### 木の最適化

`enable_ast()`が作る木には、マッチした規則すべてのノードがあります。`optimize_ast`は子が
ちょうど1つのノードをその子で置き換えるので、木は文法の内部事情ではなく、構造を表すようになります。

```culebra
let g = `
  Wrap  <- Inner
  Inner <- < [0-9]+ >
`
let parser = PEG.parser(g)
parser.enable_ast()
let (ok, ast) = parser.parse("1")
inspect(PEG.walk(ast).map(|n| n.name).collect())
# => ['Wrap', 'Inner']
inspect(PEG.walk(parser.optimize_ast(ast)).map(|n| n.name).collect())
# => ['Inner']

parser.enable_ast(true)
inspect(PEG.walk(parser.parse("1")[1]).map(|n| n.name).collect())
# => ['Inner']
```

`enable_ast(true)`は、`optimize_ast`が作るのと同じ木を、消えるノードをプログラムに渡さずに
作ります。大きな入力ではこちらを使ってください。畳まない木は数倍の大きさになり、畳んだ木なら収まる入力でも
[木の深さの上限](#エラーと境界)を超える深さになります。

文法側では、`{ no_ast_opt }`でその規則のノードを残し、`{ ast_name: Tag }`で改名して2つの
生成規則を1つのタグにまとめます。`optimize_ast`と`enable_ast`の2番目の引数`opt_mode`を
`false`にすると選び方が逆になり、`no_ast_opt`の規則のノードだけが消えます。

### packratパース

メモ化は、cpp-peglibと同じく`enable_packrat_parsing()`を呼ぶまで無効です。PEGは
後戻りするので、接頭辞を共有する選択肢（`A <- B '+' A / B`という、最初に書く文法がたいてい
持つ形）は同じ接頭辞を選択肢の数だけパースし、メモ化なしでは指数時間になります。上の電卓文法での
実測では、10段のネストがメモ化ありで0.04ms、なしで2.0sでした。

```culebra
let parser = PEG.parser(`
  Additive       <- Multiplicative '+' Additive / Multiplicative
  Multiplicative <- Primary '*' Multiplicative / Primary
  Primary        <- '(' Additive ')' / Number
  Number         <- < [0-9]+ >
`)
parser.enable_packrat_parsing()
inspect(parser.parse("((((((((((((((((1))))))))))))))))"))  # => (true, nil)
```

代償は入力長×規則数に比例するテーブル（入力1バイトあたり概ね1KB）です。呼んだときだけ
有効になるのはそのためです。接頭辞を共有しない書き方をした文法（左因子化済み、あるいは
素朴な文法が再帰するところを`*`/`+`で書いたもの）には要りません。コールバックが走る回数も
変わります。以前試した位置でもう一度試される規則は、コールバックを走らせ直さずに以前の結果を使います。

### エラーと境界

文法や入力が誤っていても、エラーは送出されません。`load_grammar`と`parse`が`false`を返し、
理由はエラー1件ごとにロガーへ伝わります。

```culebra
let parser = PEG.parser()
let mut errors = []
parser.set_logger(|line, col, msg| errors.push("{line}:{col}: {msg}"))

inspect(parser.load_grammar("A <- B"))  # => false
inspect(errors)                         # => ['1:6: 'B' is not defined.']

errors = []
inspect(parser.load_grammar(`N <- < [0-9]+ >`))  # => true
inspect(parser.parse("x"))                       # => (false, nil)
inspect(errors)
# => ['1:1: syntax error, unexpected 'x', expecting <N>.']
```

位置は文法の中、または入力の中のものです。引数が4つのロガーには、エラーが属する規則の
名前も渡されます（あるとき）。ロガーが無ければ、失敗は`false`でしか分かりません。`set_logger(nil)`で
外せます。ロードできた文法にも警告が付くことがあり（どこからも参照されない規則）、それも
ロガーに伝わります。

`PEG.parser(grammar)`は、cpp-peglibのコンストラクタと同じく、ロガーを設定できるより前に
文法をロードします。文法がロードできなかった理由を知るには、文法なしでパーサを作り、ロガーを
設定してから`load_grammar`を呼んでください。

ロガーには対象名は渡されません。`path`はコールバックに渡るもので、メッセージに入れたい
場合はプログラム側で入れます。

```culebra
let parser = PEG.parser(`N <- < [0-9]+ >`)
let path = "input.txt"
parser.set_logger(|line, col, msg| println("{path}:{line}:{col}: {msg}"))
parser.parse("x", path)
# => input.txt:1:1: syntax error, unexpected 'x', expecting <N>.
```

送出されるのは次のものです。文法に無い規則へのコールバックの代入（`PEGError`）と、`Function`でない
規則メンバ（`TypeError`）（どちらも`parse`で送出）。型の違う引数（`TypeError`）。木の深さの
上限を超えた木（`ValueError`）。コールバックが投げたもの。

敵対的な入力が致命的な失敗にならないよう、境界が2つあります。

* **規則の入れ子**: 規則の一致が4000段を超えて入れ子になるパース、または4000段を超える
  木を作るパースは`nesting too deep (limit 4000)`で失敗します。これは他の失敗したパースと同じ
  扱いで、ロガーに伝わります。この上限がないと、機械生成のネストがパーサ内部でCスタックを溢れさせます。
  culebraが自分の文法にかけているのと同じ上限です。
* **木の深さ**: それより浅くても1000段を超える木は`ValueError`
  （`nesting too deep (limit 1000)`）になります。
  `JSON`や`TOML`が自分の木に適用しているのと同じ
  [値ネストの上限](language.ja.md#値ネストの上限)です。

### セマンティックアクション

actionは規則に代入する`Function`です。どれかの規則にactionがあると、パースは木を
作らずに対象を直接解釈します。各actionはその規則自身の還元結果である`SemanticValues`を
受け取り、親に渡す値を返します。cpp-peglibの
[semantic action](https://github.com/yhirose/cpp-peglib#semantic-actions)
（`parser["Rule"] = [](const SemanticValues &vs) { ... }`）と同じ形です。

```culebra
let parser = PEG.parser(`
  Additive       <- Multiplicative '+' Additive / Multiplicative
  Multiplicative <- Primary '*' Multiplicative / Primary
  Primary        <- '(' Additive ')' / Number
  Number         <- < [0-9]+ >
  %whitespace    <- [ \t\r\n]*
`)
parser["Number"] = |vs| vs.token_to_number()
parser["Additive"] = |vs| vs.size() < 2 ? vs[0] : vs[0] + vs[1]
parser["Multiplicative"] = |vs| vs.size() < 2 ? vs[0] : vs[0] * vs[1]
inspect(parser.parse("1 + 2 * 3"))  # => (true, 7)
inspect(parser.parse("1 +"))        # => (false, nil)
```

引数が2つのactionには`dt`も渡されます。そのパースの呼び出しに渡した
[ユーザーデータ](#ユーザーデータ)です。

`vs`の読み方はcpp-peglibの`SemanticValues`と同じです。

| メンバ | 結果 |
| --- | --- |
| `vs[i]` / `vs.size()` / `vs.empty()` | 規則の子の値。`vs[i]`は子`i`のactionが返したもの |
| `vs.transform(beg = 0, end = -1)` | `Array` — `beg`から`end`の手前までの値。既定では全部 |
| `vs.iter()` | 値を1つずつ（`for v in vs`） |
| `vs.token(id = 0)` | 規則の`id`番目の`< ... >`のテキスト。`< ... >`を持たない規則ではマッチ全体 |
| `vs.token_to_string(id = 0)` | 同じテキスト |
| `vs.token_to_number()` | トークンの先頭にある数。`Long`、小数部か指数部が続けば`Float`。数で始まらなければ`0` |
| `vs.tokens` | `Array` — 規則の各`< ... >`のテキスト |
| `vs.sv()` | マッチ全体。後ろで読み飛ばした空白を含む |
| `vs.name()` | 規則名 |
| `vs.line_info()` | マッチ開始位置の`(line, column)`（1始まり） |
| `vs.choice()` / `vs.choice_count()` | 順序付き選択のどの選択肢がマッチしたか（0始まり）と、選択肢の数 |
| `vs.path` | 対象名（`parse`の`path`） |

規則のトークンは、その規則自身の`< ... >`です。トークン規則を参照するだけの規則は
トークンを持たないので、`token()`はマッチ全体になり、パーサが後ろで読み飛ばした空白が付きます。
参照を`< ... >`で包めば、その規則自身のトークンになります。

```culebra
let parser = PEG.parser(`
  Pair  <- Plain Boxed
  Plain <- Word
  Boxed <- < Word >
  Word  <- < [a-z]+ >
  %whitespace <- [ ]*
`)
parser["Plain"] = |vs| vs.token()
parser["Boxed"] = |vs| vs.token()
parser["Pair"] = |vs| vs.transform()
inspect(parser.parse("ab cd "))  # => (true, ['ab ', 'cd'])
```

actionの無い規則には、cpp-peglib自身の既定が適用されます。最初の子の値になり、
子を持たない規則なら`nil`になります（actionの無いleafトークン規則は値そのものを持ちません。
cpp-peglibと同じで、テキストが要るleafには自分でactionを書きます）。
規則が返せるのはスカラーだけではありません。actionの戻り値はただのculebra値なので、
1つの文法から、評価器・整形器・独自の木構造のいずれも、各actionが何を返すか次第で作れます。

actionは文法ではなくパーサオブジェクトに属します。同じ文法の別のパーサはactionを持ちません。
`nil`を代入するとactionが外れます。どれかの規則にactionがあれば、`enable_ast()`を呼んだか
どうかに関わらずパースは還元を行います。

文法に無い規則へのactionは、`parse`を呼んだときに検出されます。typoが黙って無視される
ことはありません。

```culebra
let parser = PEG.parser(`N <- < [0-9]+ >`)
parser["Nope"] = |vs| vs
inspect(try {
  parser.parse("1")
} catch e {
  e.message
})  # => 'no such rule 'Nope''
```

actionが投げたものは何であれ（culebraの`throw`、`vs`の誤用による`TypeError`など）
そのまま伝播します。action専用のcatchで回避する必要はありません。

### ユーザーデータ

`dt`はcpp-peglibのユーザーデータです。`parse`の呼び出し1回に渡した値が、そのパースが
走らせるすべてのコールバックに渡されます。引数の位置はcpp-peglibと同じです。

| コールバック | 呼ばれ方 |
| --- | --- |
| action | `f(vs)`、`f(vs, dt)`、`f(vs, dt, predicate_data)`のいずれか |
| 述語 | `f(vs)`または`f(vs, dt)` |
| `enter` | `f(c, s, n)`または`f(c, s, n, dt)` |
| `leave` | `f(c, s, n, matchlen, value)`または`f(c, s, n, matchlen, value, dt)` |

コールバックは読む引数だけを書けばよく、書いた数だけの引数で呼ばれます。

```culebra
let p = PEG.parser(`
  List   <- NUMBER (',' NUMBER)*
  NUMBER <- < [0-9]+ >
`)
p["NUMBER"] = fn (vs, dt) {
  dt.count += 1
  vs.token_to_number()
}
p["List"] = |vs| vs.transform().sum()

let first = {mut count: 0}
let second = {mut count: 0}
inspect(p.parse("1,2,3", dt: first))  # => (true, 6)
inspect(p.parse("40", dt: second))    # => (true, 40)
inspect([first.count, second.count])  # => [3, 1]
```

コールバックが`dt`に置いたものは、そのパース1回のものです。クロージャが捕まえたものは
パーサオブジェクトのものなので、次のパースにも残り、コールバックが同じパーサで始めたパースとも
共有されます。

`dt`は値そのもので、cpp-peglibのような呼び出し側の変数への参照ではありません。コールバックは
渡されたObjectやArrayの中身を書き換えられますが、別の値に置き換えることはできません。上の例が
数をObjectに入れて渡しているのはそのためです。`dt`なしで呼んだパースでは`nil`が渡されます。

### 述語（predicate）

述語は規則がマッチしたときに走り、そのマッチを認めるかどうかを決めます。`false`を返すと規則は
そこで失敗し、パーサはマッチしなかった規則と同じように次の選択肢へ進みます。文法の記法では
書けない判断を、文法に取り込むための手段です。次の例ではCの「`T * x;`は`T`が型の名前のときだけ
ポインタの宣言」という規則を扱います。

```culebra
let p = PEG.parser(`
  Unit     <- Stmt+
  Stmt     <- Typedef / Decl / ExprStmt
  Typedef  <- 'typedef' 'int' NewType ';'
  Decl     <- TypeName '*' Ident ';'
  ExprStmt <- Ident '*' Ident ';'
  NewType  <- < Ident >
  TypeName <- < Ident >
  Ident    <- < [a-zA-Z_][a-zA-Z0-9_]* >
  %whitespace <- [ \t\r\n]*
`)
p.enable_ast()

p["NewType"].predicate = fn (vs, dt) {
  dt.typedefs[vs.token_to_string()] = true
  true
}
p["TypeName"].predicate = |vs, dt| dt.typedefs.has(vs.token_to_string())

let (ok, unit) = p.parse("typedef int T; T * x; a * b;", dt: {typedefs: {}})
inspect(unit.nodes.map(|stmt| stmt.nodes[0].name))
# => ['Typedef', 'Decl', 'ExprStmt']
```

型の名前は`dt`に置いているので、どの対象も型の名前が1つも無い状態から始まります。

cpp-peglibの述語は`bool`を返し、out引数を2つ（`msg`と`predicate_data`）持ちます。ここでは
それらも一緒に返します。

| 述語の戻り値 | 意味 |
| --- | --- |
| `true` / `false` | マッチを認める / 規則を失敗させる |
| `(ok, msg)` | 同じ。パースが結局ここで失敗に終わったとき、`msg`がそのエラーになる |
| `(ok, msg, predicate_data)` | 同じ。規則のactionが`predicate_data`を第3引数で受け取る |

これ以外は`TypeError`です。`msg`は、パーサが次に試した選択肢から報告するはずだった構文
エラーの代わりになり、規則の開始位置で報告されます。

```culebra
let p = PEG.parser(`
  NUMBER <- < [0-9]+ >
`)
p["NUMBER"].predicate = fn (vs) {
  let n = vs.token_to_number()
  n <= 100 ? (true, "", n) : (false, "number out of range")
}
p["NUMBER"] = |vs, dt, predicate_data| predicate_data

let mut errors = []
p.set_logger(|line, col, msg, rule| errors.push([line, col, msg, rule]))
inspect(p.parse("100"))  # => (true, 100)
inspect(p.parse("200"))  # => (false, nil)
inspect(errors)          # => [[1, 1, 'number out of range', 'NUMBER']]
```

木を作るパースでは、述語の`vs`は規則のテキストとトークンを持ちますが、値は持ちません
（`vs.size()`は`0`）。そこでの値は構築中の木だからです。

### `enter`と`leave`

`enter`はパーサが規則に取りかかるときに、`leave`はマッチしたかどうかに関わらず規則を
終えるときに走ります。

| コールバック | 引数 |
| --- | --- |
| `enter` | `(c, s, n, dt)` |
| `leave` | `(c, s, n, matchlen, value, dt)` |

| 引数 | 意味 |
| --- | --- |
| `c` | `{path, s, l}` — 対象名、対象、その長さ |
| `s`、`n` | 規則に入った位置から後ろの対象と、その長さ（`c.l - n`がバイトオフセット） |
| `matchlen` | 規則がマッチしたバイト数。後ろで読み飛ばした空白を含む。マッチしなければ`-1` |
| `value` | 還元を行うパースでは規則の値。それ以外と、マッチしなかったときは`nil` |
| `dt` | そのパースの[ユーザーデータ](#ユーザーデータ) |

```culebra
let p = PEG.parser(`
  Block <- '{' (Block / Word)* '}'
  Word  <- < [a-z]+ >
  %whitespace <- [ ]*
`)
let mut depth = 0
let mut deepest = 0
p["Block"].enter = fn (c, s, n) {
  depth += 1
  deepest = Math.max(deepest, depth)
}
p["Block"].leave = fn (c, s, n, matchlen, value) {
  depth -= 1
}
inspect(p.parse('{ a { b { c } } d }'))  # => (true, nil)
inspect(deepest)                         # => 3
```

`leave`の`value`は値そのもので、cpp-peglibのような値への参照ではありません。ハンドラが規則の値を
別の値に差し替えることはできません。

パーサが後で捨てる試行の中でコールバックが走るかどうか、何回走るかは決まっていません
（[cpp-peglib](https://github.com/yhirose/cpp-peglib#semantic-actions)と同じです）。次の1バイトで
始まり得ない選択肢は規則に入らずに飛ばされますし、packratパースは同じ位置での規則の以前の
結果を使い回して、規則を試し直しません。したがって、コールバックの処理は、繰り返されても
飛ばされても困らないようにしておくか（上のように`enter`でしたことを`leave`で戻す）、
`parse`が返す値から状態を組み立ててください。コールバックが投げたものがパーサを抜けるとき、途中の
規則の`leave`ハンドラは走りません。

### cpp-peglibと違う点

C++のシグネチャをそのまま持ち込めないものは次のとおりです。

* out引数は戻り値を1つ増やして返します。`parse`は`(ok, val)`を、述語は`ok`・`(ok, msg)`・
  `(ok, msg, predicate_data)`のいずれかを返します。
* `dt`と`leave`の`value`は参照ではなく値です。ObjectやArrayの中身は書き換えられますが、
  値そのものは差し替えられません。
* `token_to_number()`と`transform()`は型を取りません。`Long`か`Float`かはトークンの
  テキストが決め、値はactionが返したものがそのまま入ります。

機能が狭くなっているものは次のとおりです。

* 木のノードは[上](#木)のフィールドを持つただの`Object`です。`parent`・`tag`・
  `original_name`・`original_choice`・`choice_count`・`path`はありません。
* 木を作るパースでは、述語の`vs`は値を持たず、`leave`の`value`は`nil`です。
* どれかの規則にactionがあるとパースは還元を行い、`enable_ast()`は効きません。
* `enable_ast`は3番目の引数（規則のリスト）を取りません。
* ユーザー定義の規則、文法のシリアライズ、`set_error_reporter`、`enable_trace`、
  `disable_eoi_check`、`enable_left_recursion`はありません。左再帰は有効です。

厳しくなっているものは次のとおりです。

* 規則の入れ子は、どのパースでも4000段が上限です。`set_max_depth`はありません。
* 文法に無い規則へのコールバックの代入は、`parse`で`PEGError`になります。

入力の構文エラーの文面は、culebra自身の診断と同じ形でここで組み立てています。文法のエラーの
文面はcpp-peglibのものです。

## 36. `CodeGen`

閉じた中間表現(IR)と、それを実行するレジスタ方式のbytecodeコンパイラ・実行器です。
[cpp-vmlib](https://github.com/yhirose/cpp-vmlib)を、`PEG`がcpp-peglibを取り込むのと
同じ形でvendorしています。`PEG`が構文木を返すのに対して、`CodeGen`はその構文木を
使って何をするかを書く場所を提供します。`parser.parse`が返した木を`match`で辿りながら、
小さな言語のIRを手で組み立てて実行します。

```culebra
let m = CodeGen.Module.new()
let forty_two = m.binary(op: 'add', lhs: m.literal(v: 40, line: 1, col: 1),
                         rhs: m.literal(v: 2, line: 1, col: 1), line: 1, col: 1)

let args = m.list_new()
m.list_push(args, forty_two)
let print_stmt = m.intrinsic(name: 'print', args: args, line: 1, col: 1)

let stmts = m.list_new()
m.list_push(stmts, print_stmt)
let body = m.block(stmts: stmts, line: 1, col: 1)

m.add_func(name: 'main', num_locals: 0, num_captures: 0, num_cells: 0, num_params: 0, body: body)
m.verify()
m.run()  # => 42
```

### IRノードはオブジェクトでなく`Long`

`Module`のbuilderメソッドはどれも、モジュール自身のノード表に対する素の`Long`
(index)を返します。handleではありません。小さな式木を組み立てるには、その数値を繋いでいきます。

```culebra
let m = CodeGen.Module.new()
let a = m.literal(v: 3, line: 1, col: 1)
let b = m.literal(v: 4, line: 1, col: 1)
let sum = m.binary(op: 'add', lhs: a, rhs: b, line: 1, col: 1)  # sumはLong
```

`Block`の文並び・`Call`の引数・`Object`のキーと値は、**ノードidの配列**で渡します。

```culebra
let m = CodeGen.Module.new()
let a = m.literal(v: 3, line: 1, col: 1)
let b = m.literal(v: 4, line: 1, col: 1)
let args = [m.binary(op: 'add', lhs: a, rhs: b, line: 1, col: 1)]
let body = m.block(stmts: [m.intrinsic(name: 'print', args: args, line: 1, col: 1)],
                   line: 1, col: 1)
```

`list_new()`と`list_push(list, value)`は同じものを1要素ずつ組み立てる形で、
配列を取るメソッドはそのlist idも受け付けます。ただしこちらは古い形です。要素ごとに
1回の呼び出しが必要で、配列をそのまま渡せる今は必要がありません。

### 位置は`line:`/`col:`でなく`at:`

builderの呼び出しはどれも、そのノードがどこから来たかを記録します。`line`と
`column`を持つObjectなら何でも`at:`に渡せます。`parser.parse`のノードでも、
フロントエンドが自分で作ったコードのために用意したものでも構いません。2つの数値を
自分で取り出す必要はありません。

```culebra
let m = CodeGen.Module.new()
let node = {line: 7, column: 3}
let sum = m.binary(op: 'add', lhs: m.literal(v: 40, at: node),
                   rhs: m.literal(v: 2, at: node), at: node)
inspect([m.node_line(sum), m.node_col(sum)])  # => [7, 3]
```

`at`は`line`/`col`より前、「そのノードが何であるか」を表す引数の直後にあります。
そのため、ノードを手に持っているフロントエンドは位置引数で書けます。

```culebra
let m = CodeGen.Module.new()
let node = {line: 7, column: 3}
let a = m.literal(1, node)
let sum = m.binary('add', a, m.literal(2, node), node)
inspect(m.node_col(sum))  # => 3
```

`line:`/`col:`も従来どおり使えます。両方渡した場合は`at`が優先されます。**`at`を
勧めます。** フロントエンドはbuilderを呼ぶほぼ全箇所でノードを手に持っており、
2つの数値は行ごとの雑音になります。速いのも`at`のほうです。境界を渡る引数が2個から
1個になり、フィールドの読み出しが向こう側で済みます。

3つとも省略できます。何も渡さずに作ったノードは1:1になります。ソース行から
生まれたわけではないコードに、フロントエンドが付けたい位置はこれです。

### プログラムを組み立てる

| 呼び出し | 組み立てるもの |
| --- | --- |
| `CodeGen.Module.new()` | 空のmodule |
| `m.literal(v:, at:)` | 整数定数 |
| `m.bool_literal(v:, at:)` / `m.double_literal(v:, at:)` / `m.nil_literal(at:)` / `m.void_literal(at:)` / `m.str_literal(s:, at:)` | 残りのスカラー定数。`void`はnilに似た2つ目の値(JavaScriptの`null`、Schemeの未規定値)で、明示的な`void_literal`だけが作る。条件では偽になる |
| `m.var_ref(kind:, index:, at:)` | local/captureスロット`index`の読み |
| `m.unary(op:, operand:, at:)` | `op`は`'neg'`/`'bitnot'`/`'not'`/`'truth'` ——`truth`と`not`は条件が見る真偽判定とその反転をBoolで返すので、Bool以外の値にも答える —— または`wrapi8 wrapi16 wrapi32 wrapu8 wrapu16 wrapu32`のいずれか —— Longをその幅に切り詰め、符号拡張(`wrapi*`)またはゼロ拡張(`wrapu*`)して戻す。固定幅の`int`/`uint`(C#/Java/Goのサブセットなど)を下ろすフロントエンド向け。オペランドは既にLongでなければならず、これらはどれも`lt`/`le`/`gt`/`ge`/`div`/`mod`/`shr`が自前のwrapなしに前提とする正規化済みの形にスロットの値を保つ |
| `m.binary(op:, lhs:, rhs:, at:)` | `op`は`add sub mul div mod floordiv floormod eq ne lt le gt ge bitand bitor bitxor shl shr`のいずれか(`floordiv`は負の無限大へ丸め、`floormod`は除数の符号に従う。PythonとLuaの`//`と`%`で、`div`と`mod`は0方向へ切り捨てる。doubleの`mod`はIEEE fmod。整数同士で除数が0なら失敗する。ビット演算はLong専用。シフト量は下位6ビットでマスクされ、`shr`は算術シフト)、または`udiv umod ushr ult ule ugt uge`のいずれか —— `uint64`に必要な符号なし版。そのビットパターンは、幅の狭い符号なし値が正規化済みで既にそうであるのとは違い、符号付きLongの大小順に乗らないため |
| `m.assign(kind:, index:, value:, at:)` | local/captureスロット`index`への書き |
| `m.make_if(cond:, then_branch:, at:)` | `else`の無い`if` |
| `m.make_if_else(cond:, then_branch:, else_branch:, at:)` | `if`/`else` |
| `m.make_switch(subject:, arms:, at:)` / `m.make_switch_default(subject:, arms:, default_body:, at:)` | `subject`を`arms`(key, body, key, body, …。各keyはLongかStringのリテラルノードで、全部同じ種類・重複なし —— どちらも`verify()`が検査する)で分岐する。`make_switch_default`は何も一致しなかったときの腕を足す。一致がなくdefaultも無ければ`nil`(`else`の無い`if`と同じ)。keyの種類とsubjectの型が食い違えば失敗する。腕の中の`break`は最内の`while`を捕まえたままで、switch自体は`break`を捕まえない(`if`と同じ) |
| `m.make_while(cond:, body:, at:)` | ループ |
| `m.block(stmts:, at:)` | 文の並び。ステージング用listを消費する |
| `m.call(func:, cmap:, at:)` | 関数index `func`の呼び出し。captureはcapture-map `cmap`経由で転送 |
| `m.make_closure(func:, cmap:, at:)` | 関数`func`のクロージャ**値** —— 保持・受け渡しでき、後から呼べる |
| `m.call_value(callee:, args:, at:)` | `callee`の評価結果が何であれ呼ぶ。引数はステージング用listを消費 |
| `m.declare_native(name:)` | このモジュールが`name`というホスト関数を呼ぶことを宣言し、そのindexを答える。モジュールが持つのは名前だけで、何に解決されるかは実行ごとに`Program.run`の`natives:`が渡す。だから同じモジュールがその時々の実装に対して走り、1つも宣言しなければ何も要らない |
| `m.native_ref(index:, at:)` | 宣言済みnative `index`を指す値。呼ぶときは通常の`call_value`。`declare_native`が配っていないindexは`verify()`が弾く |
| `m.intrinsic(name:, args:, at:)` | `name`は`'print'`/`'len'`/`'tostr'`/`'typeof'`/`'toint'`/`'todouble'`/`'tofloat32'`(各引数1個)・`'readint'`(引数0個)・`'pow'`(引数2個)。`'printraw'`は改行なしの`'print'`。コンテナのprimitiveは`'arraypush'`/`'objecthas'`/`'objectremove'`(引数2個)と`'arraypop'`/`'objectkeys'`(引数1個)。空配列のpopは失敗、keysは挿入順。`'len'`はmapの要素数も、文字列や配列の長さと同じように答える。`'arrayconcat'`(引数2個)は2つ目の配列の要素を1つ目へその場で追加して値を返さず、`'arrayfill'`(引数2個: 個数と値)はその個数だけその値が入った新しい配列を作る —— どちらも`arraypush`のループで書くしかなかった形。`'mapnew'`(引数0個)はmapを作る —— キーが名前でなく値そのものである2つ目のキー付きコンテナで、nil・bool・int・double・文字列は値で、それ以外は同一性で比較する。読み書きはobjectと同じ`index`/`set_index`、問い合わせも同じ`'len'`/`'objecthas'`/`'objectkeys'`/`'objectremove'`が答える。`'strslice'`/`'arrayslice'`(引数3個: 文字列または配列と、開始・終了index)は半開区間をコピーして取り出し、`'strbyte'`(引数2個)/`'strfrombyte'`(引数1個)は文字列から1バイト読む・1バイトの文字列を作る。`'strupper'`/`'strlower'`(引数1個)はASCIIのA-Zとa-zだけを移し、他のバイトはそのまま残すので、複数バイトの文字はまるごと通り、ASCIIより上で大文字小文字が何を意味するかはfront end自身の判断のまま。コードポイントでなくバイトなので、独自のテキストモデルを持つfront end自身がデコードする。`'same'`(引数2個)は参照の同一性 —— 同じヒープオブジェクトか、スカラーなら同じタグと中身か —— を答える(`eq`はオブジェクト同士を拒む)。`'argcount'`(引数0個)は実行中の関数が呼ばれたときの実引数の個数(`set_lenient_arity`を参照)。`'genresume'`/`'genreturn'`/`'genthrow'`(引数2個)はgeneratorの活性化を駆動する(`set_generator`を参照)。`'enqueue'`(引数1個、引数0個のクロージャ)はそれを実行のジョブキューに積む —— エントリ関数が戻ったあとにFIFO順で消化され、各ジョブは次に移る前に最後まで走るので、ジョブ自身が積んだものは待っている全ジョブの後ろに並ぶ —— 値は`nil`。`'fnarity'`(引数1個)はクロージャの宣言上の仮引数の個数(関数以外は失敗)。`'collect'`(引数0個)はその場で完全なtracing collectionを走らせ、解放したオブジェクト数を返す(回収対象のdrop hookを新しいものから順に先に走らせる)。`'heapstats'`(引数0個)はランタイムのヒープの`{live_objects, heap_bytes}`を返す。`tostr`は整数値のdoubleを`4.0`でなく`4`と整形するので、表示規則が異なるフロントエンドは後処理する。`typeof`はタグを文字列(`'int'`・`'double'`・`'string'`…)で返す。`toint`はゼロ方向へ切り捨て、NaN・∞・範囲外は失敗。`pow`はdouble上。`tofloat32`はDouble(整数引数は`todouble`と同様まず幅拡張される)を最も近い`float`へ丸め、その値をちょうど保持するDoubleへ戻す —— `float`と`double`の両方を持つフロントエンドが自前では作れない丸め —— `float`自身の最大/最小値へ飽和し、実際のオーバーフロー境界を超えたときだけ+-infinityになる。NaNはそのまま通る。`'integralkey'`(引数1個)は整数キー指定の`index`がキーを解釈するのと同じ変換で、整数を保持するDoubleをその整数として読む。`'metaget'`(引数1個)と`'metaset'`(引数2個: オブジェクトかmap、値)は、どのキーからも届かないオブジェクト/mapの1スロットを読み書きし、`metaget`は未設定の場合や値にスロットが無い場合にnilを返す。`'dropset'`(引数2個: オブジェクト、callableかnil)はオブジェクトが死ぬときにそれを引数に呼ばれる関数を与え、nilなら外す |
| `m.array_lit(items:, at:)` / `m.object_lit(kv:, at:)` | 要素のステージング用listから配列を、key, value, key, value, …を持つlistからオブジェクトを組み立てる |
| `m.index(recv:, key:, at:)` / `m.set_index(recv:, key:, value:, at:)` | 読みと書き。`recv`の実体でディスパッチする: 配列はLongのindex(範囲外は失敗)、オブジェクトはStringのkey(無いkeyの読みは`nil`)、文字列は1バイトを文字列として読み出す(書きは拒否) |
| `m.field_get(recv:, slot:, name:, at:)` / `m.field_set(recv:, slot:, name:, value:, at:)` | フロントエンド自身が採番した`slot`にあるstructフィールド(localスロットの番号付けと同じ契約) —— `index`/`set_index`のkey比較ではなく直接読み書きするので、`recv`はどちらかがそこに届く前に、その通りのslot順で`object_lit`によって全フィールドが組み立て済みでなければならない。`name`はトラップメッセージ("field 'next' of …")のためだけに保持され、実行には一切使われない |
| `m.scope(first_local:, end_local:, body:, at:)` | localスロット`[first_local, end_local)`を所有するレキシカル領域。どの経路で抜けても抜けた時点で解放され、中で登録されたdeferがLIFOで走る |
| `m.scope_release(first_local:, end_local:, body:, release:, at:)` | 同じ領域を、解放順を明示して作る。`release`は`var_ref`ノード(範囲内の`'local'`か`'cell'`)の並びで、どの経路で抜けてもその順に解放される。フロントエンドは宣言の逆順を、捕獲されたスロットも含めて並べる —— そうすれば捕獲された束縛もフレームごとでなく自分の番で解放される。解放されたcellは作り直されるので、それを捕獲していたクロージャは古いcellをその値ごと持ち続ける |
| `m.make_return(value:, at:)` | 実行中の関数から`value`を返す(裸の`return`は明示的な`nil_literal`で綴る) |
| `m.make_break(line:, col:, depth: 0)` / `m.make_continue(line:, col:, depth: 0)` | `while`を抜ける/再判定する。`depth`は外側のループをいくつ飛ばすかで、`0`(既定)が最も内側。自前でラベルを解決したfront endはdepthで答えればよく、IR側にラベル表は要らない。途中のスコープはどちらの場合も出る際に離れる。ループ本体の外や、実際に開いているより深いループを名指したものは`verify()`が弾く |
| `m.make_throw(value:, at:)` | 任意の値を送出する |
| `m.make_try(caught_local:, body:, handler:, at:)` | `body`を保護する。throw(またはexecutorのトラップ —— 0除算・型違いのオペランド)が運んだ値がlocalスロット`caught_local`に入り、`handler`で実行が再開する。トラップの値は`{message, line, col}`のオブジェクト。完了した側の子の値を返す |
| `m.call_spread(callee:, args:, spread:, at:)` | 最後の引数の配列を引数列へ展開する呼び出し。`args`が先頭側の引数、`spread`がその配列 |
| `m.new_temp()` / `m.make_let(temp:, init:, body:, at:)` / `m.let_ref(temp:, at:)` | 1つの式のあいだ値を保持する仕組み。`new_temp`でidを得て、`make_let`が`init`を1回だけ評価し、その上に`body`を組む。`body`内の`let_ref`はどれもその値を読む(呼ぶたびに新しいノード)。`verify()`は`make_let`の本体の外にある`let_ref`を拒否する |
| `m.make_defer(value:, at:)` | 引数0個のcallableを、囲む`scope()`の脱出時に走るよう登録する —— fall-through・`break`・`continue`・`return`・throwのunwindのいずれでも走る。scopeの外のdeferは`verify()`が拒否する |
| `m.cell_fresh(cell:, at:)` | フレームのcell 1個を新しいboxに置き換える —— 「ループの反復ごとの束縛」の正体。過去の反復で作られたクロージャは古いcellを保持し続ける |
| `m.make_yield(value:, at:)` | 実行中のgenerator関数を中断し、再開した側に`value`を渡す。ノード自身の値は次の再開で送り込まれた値。generatorの外では`verify()`が拒む |
| `m.set_generator(func:)` | 関数`func`をgeneratorにする。呼び出すと本体を走らせる代わりに中断状態の活性化を包んで返す。`'genresume'`(活性化と送る値)は次のyieldまで走らせて`{value, done}`を答え、`'genreturn'`(活性化と値)は途中で閉じる —— 止まっていた本体の未実行のdeferを内側から順に走らせてから`{value, done: true}`を答える。`'genthrow'`(活性化と値)は止まっていたyieldにその値を、yield式が投げたかのように届ける —— 本体のハンドラが先に見て、投げが越えるdeferは走り、本体が捕まえなかったものはgeneratorをdoneにして呼び出しから出てくる。捕まえて再びyieldした本体は通常のresumeと同じく`{value, done: false}`を答える。まだ始まっていない・すでに終わったgeneratorには値の落ち先となるフレームがないので、呼び出しの場でそのまま投げられる |
| coroutineのintrinsic | coroutineは専用のノード形ではなく、6つのintrinsicで駆動する通常の関数。generator(上の`set_generator`)が1つのフレームを`yield`で止めるのに対し、coroutineは呼び出しスタック全体を止めるので、`'coroyield'`は何段深い呼び出しの中にあってもよい。`'corocreate'`(引数1個、関数値)が1つ包み、`'cororesume'`(引数2個: coroutineと送る値)はyieldか終了まで走らせて`{value, done}`を答える。`'coroyield'`(引数1個)は実行中のcoroutineを中断して値を外に渡し、次のresumeが送ってきた値を答える。`'coroclose'`(引数1個)は中断中のものを早期に終わらせ、止まっていたフレームのdeferを走らせる。`'corostatus'`(引数1個)は`'start'`/`'suspended'`/`'running'`/`'done'`を答え、`'corocurrent'`(引数0個)は実行中のコードが入っているcoroutine(最上位ならnil)を答える。すでに走っているもののresumeや、nativeのコールバックの中からのyield(止められるC++フレームが無い)は、おかしな動作をせず失敗する。`'enqueue'`はclosureと同じようにcoroutineも受け取り、これがjob queueをスケジューラにしている —— yieldしたcoroutineはparkされ、キューが後で戻ってくる |
| `m.set_lenient_arity(func:)` | `func`の呼び出しが引数の個数を問わなくなる。余分は捨て、届かなかった仮引数は`nil`で始まり、本体は実際に渡された個数を`'argcount'`で読める —— フロントエンドはそれで自前の「引数が足りない」診断を出すか既定値を埋める。指定しなければ個数の不一致は実行器のトラップ |
| `m.set_tail_calls(func:)` | `func`の中の末尾位置の呼び出し —— `make_return`のオペランド、またはblock・`if`・`switch`・scopeを通した本体の最後の値 —— が`func`自身のフレームを積まずに置き換える。呼び出しの連鎖として書いたループがどれだけ長くても1フレームで走り、深さ制限が問題にならなくなる。変わるのはフレームを出る**タイミング**だけ: 呼び先が走る前に出るので、ローカルのdropフックが呼び先の出力より先に来る(通常の呼び出しでは後)。`make_try`の本体の中や、deferまたは独自のrelease順を宣言したscopeを跨ぐ呼び出しは通常の呼び出しのまま —— どれもフレームがまだ在ることを必要とするため |
| `m.set_singleton(func:)` | `func`の`make_closure`が毎回**同じ**closureオブジェクトを返す。最初に走った箇所で作り、以後の実行中はそれを使い回すので、`make_closure`+`call_value`で呼ぶヘルパー群が呼び出し箇所ごとの割り当てを払わなくなる。captureを持たない関数すべてに自動で効かせず明示的に立てるのは、共有が観測できるため: `'same'`はclosureを同一性で比べるので、同じ関数リテラルを2回評価した結果が別物から同一物に変わる。closureに固有の同一性がない関数(ランタイムのヘルパー、トップレベルの手続き)に立て、ソースが捕まえて比較できるlambdaには立てない。captureを持つ関数に立てると`verify`が拒否する。generatorは可(activationはclosureでなく呼び出しが作るため) |
| `m.set_entry_frame_drops(on:)` | プログラム終了時に、入口関数自身の束縛のdrop hookを走らせるかどうか(既定は走らせる)。トップレベルのスコープをデストラクタなしで解放する言語のフロントエンドは切る。入口関数のdeferは変わらず走り、内側のスコープも通常どおりdropする |
| `m.list_new()` | ステージング用list。`stmts:`/`args:`に渡す |
| `m.list_push(list:, value:)` | ステージング用listにノードidを追加する |
| `m.add_func(name:, num_locals:, num_captures:, num_cells:, num_params:, body:)` | 関数。indexを返す(`funcs[0]`が`run()`の開始点)。負の個数と2^31 − 1を超える個数は`ValueError` |
| `m.set_local_name(func:, index:, name:)` | localに名前を付ける(診断用のみ) |
| `m.set_capture_name(func:, index:, name:)` | captureに名前を付ける(診断用のみ) |
| `m.capture_map_new()` | ステージング用capture map |
| `m.capture_map_push(cmap:, kind:, index:)` | 転送する変数を1つ追加する |
| `m.add_capture_map(cmap:)` | 完成させる。結果を`call()`の`cmap:`に渡す |
| `m.verify()` | モジュールの構造を検査する。壊れていれば`IrError` |
| `m.run()` | verifyしてから実行する |
| `m.dump_ir()` | 木の可読なダンプ(デバッグ用) |
| `m.dump_bc()` | コンパイル済みbytecodeの可読なダンプ(デバッグ用) |

executorはdrop契約も履行します。`'dropset'` intrinsicでデストラクタを与えたオブジェクトは(デストラクタはキーとは別の専用の枠に置かれ、プログラムが書くどのキーからも届かない)、refcountが0になった瞬間・解放の前に、そのオブジェクト自身を引数としてデストラクタが呼ばれます。throwするデストラクタはstderrに報告して飲み込みます。デストラクタが引数をどこかへ保存したら復活扱いで解放はスキップされます。

`kind:`は`'local'`(その関数自身のスロット)、`'cell'`(同じくその関数自身の
スロットだが、この関数が行う呼び出しがcaptureできるようbox化したもの)、
`'capture'`(外側から借りたスロット)のいずれかです。変数参照は実行時の名前解決
ではありません。後述の「変数はcaptureであり静的リンクではない」を参照してください。

ステージング用listやcapture mapは、`block()`/`intrinsic()`/`call()`に渡した
瞬間に消費されて消えます。渡した後に同じidを使い回した場合の動作は未定義です。

### IRを読み返す

上のbuilderにはそれぞれ対応する読み出しがあります。スクリプト自身の定数畳み込みや、
`dump_ir()`の文字列マッチではなくノードの形を検査するテストが、Compilerや
Dumperと同じ経路で木を辿れます。不正なnode/func/cmap id、あるいはtagやliteralの
種類を取り違えた読み出しは`IrError`を送出します。これは`verify()`自身が報告するのと
同じ失敗の種類です。

| 呼び出し | 読むもの |
| --- | --- |
| `m.num_nodes()` | これまでに作られたノード数 |
| `m.node_tag(node:)` | タグ名 —— `'literal'`・`'varref'`… `dump_ir()`が印字するのと同じ語彙 |
| `m.node_line(node:)` | そのノード自身のソース行 |
| `m.node_col(node:)` | そのノード自身のソース列 |
| `m.num_children(node:)` | `node`の子の数 |
| `m.child(node:, index:)` | `index`番目の子。ノードidで返る |
| `m.const_kind(node:)` | `literal`ノードが持つ6種のどれか —— `'nil'`/`'int'`/`'bool'`/`'double'`/`'str'`/`'void'` |
| `m.int_const(node:)` | int literalの値。他の種類では失敗する |
| `m.bool_const(node:)` | bool literalの値。他の種類では失敗する |
| `m.double_const(node:)` | double literalの値。他の種類では失敗する |
| `m.str_const(node:)` | str literalの値。他の種類では失敗する |
| `m.node_op(node:)` | `unary`/`binary`/`intrinsic`ノードの演算子名 —— `op:`/`name:`が受け取るのと同じ語彙。`varref`/`assign`は`var_kind()`へ誘導される |
| `m.var_kind(node:)` | `varref`か`assign`ノードの`'local'`/`'capture'`/`'cell'` |
| `m.var_index(node:)` | `varref`か`assign`ノードのスロットindex |
| `m.switch_subject(node:)` | `switch`ノードのsubject(ノードid) |
| `m.switch_arm_count(node:)` | `node`が持つ`(key, body)`の腕の数 |
| `m.switch_key(node:, index:)` / `m.switch_body(node:, index:)` | `index`番目の腕のkeyかbody(ノードid) |
| `m.switch_has_default(node:)` | `node`にdefaultの腕があるか |
| `m.switch_default_body(node:)` | そのdefaultの腕(ノードid)。無ければ失敗 |
| `m.field_slot(node:)` / `m.field_name(node:)` / `m.field_receiver(node:)` | `fieldget`か`fieldset`ノードについて、そのslot・診断専用の名前・受け手(ノードid) |
| `m.field_set_value(node:)` | `fieldset`ノードの値(ノードid) |
| `m.scope_first_local(node:)` | `scope`ノードが所有する最初のlocalスロット |
| `m.scope_end_local(node:)` | `scope`ノードが所有する最後のlocalスロットの1つ先 |
| `m.let_temp(node:)` | `let`または`letref`ノードの一時値id |
| `m.try_caught_local(node:)` | `try`ノードの捕捉値localスロット |
| `m.closure_func(node:)` | `makeclosure`ノードの関数index |
| `m.closure_cmap(node:)` | `makeclosure`ノードのcapture-map index |
| `m.cell_index(node:)` | `cellfresh`ノードのcell index |
| `m.num_funcs()` | 存在する関数の数 |
| `m.func_name(func:)` | その名前 |
| `m.func_num_locals(func:)` | そのlocalスロット数 |
| `m.func_num_captures(func:)` | そのcaptureスロット数 |
| `m.func_num_cells(func:)` | そのcellスロット数 |
| `m.func_num_params(func:)` | その仮引数の数 |
| `m.func_body(func:)` | その本体。ノードidで返る |
| `m.func_is_generator(func:)` | `set_generator`が呼ばれたかどうか |
| `m.func_lenient_arity(func:)` | `set_lenient_arity`が呼ばれたかどうか |
| `m.func_singleton(func:)` | `set_singleton`が呼ばれたかどうか |
| `m.func_local_name(func:, index:)` | `set_local_name`がそのlocalに付けた名前 |
| `m.func_capture_name(func:, index:)` | `set_capture_name`がそのcaptureに付けた名前 |
| `m.num_capture_maps()` | 存在するcapture mapの数 |
| `m.num_capture_entries(cmap:)` | `cmap`が持つ要素の数 |
| `m.capture_kind(cmap:, index:)` | その要素の`kind:` |
| `m.capture_index(cmap:, index:)` | その要素のスロットindex |

`node_op`/`var_kind`/`capture_kind`/`const_kind`が返す文字列は、上のbuilderが
`op:`/`kind:`/`name:`として受け取るのと同じものです。これらで読み戻した値は、
そのまま別のbuilder呼び出しに渡せます。

### 1度コンパイルして何度も走らせる

`m.compile()`は、`m.run()`が行うことのうち実行そのものを除く全てを行い、`m`を
verifyして`CodeGen.Program`を返します。これにより、同じコンパイル済みプログラムを
2度以上走らせたり、runの合間にheapを覗いたりできます。どちらも`m.run()`
だけでは不可能でした。

| 呼び出し | すること |
| --- | --- |
| `m.compile()` | `m`をverifyする。`CodeGen.Program`を返す |
| `CodeGen.Runtime.new()` | プログラムが走れる空のheap |
| `p.run(rt: nil, max_call_depth: 10000, natives: nil)` | コンパイル済みプログラムを走らせる。`rt`は走らせる`CodeGen.Runtime`(nilなら使い捨てのヒープ)、`max_call_depth`はフレームスタックの上限。`natives`はモジュールの`declare_native`が名付けたものの実体を渡す —— 宣言済みの各名前を通常のculebraの`Function`に対応付けるObjectで、プログラムは他の値と同じように呼ぶ。モジュールが宣言した名前は全て表に無ければならない(無いものを名指しした`IrError`が、実行が始まる前に出る)。表にあってモジュールが宣言していない名前は単に使われないので、1つの表を複数のプログラムで使い回せる。境界を越える値はコピーされ、越えられるのは`nil`・`Bool`・`Long`・`Float`・`String`だけ: プログラムのヒープとculebra自身のヒープは独立に回収されるので、配列・オブジェクト・map・クロージャ・coroutineを渡すには2つのコレクタが合意する必要がある。それ以外は —— 引数でも戻り値でも —— 該当スロットを名指しした`TypeError`になり、プログラム自身の`make_try`で捕まえられる。引数の個数違い(関数自身のarityと突き合わせる)も、関数が投げたものも同じ: `nil`/`Bool`/`Long`/`Float`/`String`はそのまま届き、それ以外はculebraのエラーが持つ`{kind, message, line, col}`オブジェクトとして届く |
| `p.dump_bc()` | コンパイル済みプログラムに対する`m.dump_bc()`の出力 |
| `rt.live_objects()` | そのheapの現在のオブジェクト数 |
| `rt.heap_bytes()` | そのheapの現在のバイト数 |
| `rt.collect()` | その場で完全なcollectionを走らせる —— プログラムの中から`'collect'`intrinsicが走らせるのと同じものを外から走らせる。解放したオブジェクト数を返す |

```culebra
let m = CodeGen.Module.new()
let forty_two = m.binary(op: 'add', lhs: m.literal(v: 40, line: 1, col: 1),
                         rhs: m.literal(v: 2, line: 1, col: 1), line: 1, col: 1)
let args = m.list_new()
m.list_push(args, forty_two)
m.add_func(name: 'main', num_locals: 0, num_captures: 0, num_cells: 0, num_params: 0,
           body: m.intrinsic(name: 'print', args: args, line: 1, col: 1))
m.verify()

let p = m.compile()
let rt = CodeGen.Runtime.new()
p.run(rt: rt)  # => 42
p.run(rt: rt)  # => 42
inspect(rt.live_objects())  # => 0
```

**別の**コンパイル済みプログラムのオブジェクトをまだ保持している`Runtime`
では走らせられません。`Program`のクロージャは自分自身のchunk表を指すindexを
持つので、別プログラムのchunk表を読むと読み違えるためです。`rt.collect()`(または
単に新しい`Runtime`を使うこと)で走らせられるようになります。

`entry_frame_drops`はコンパイル済み`Program`のプロパティであって`run()`の
引数ではありません。`compile()`より前に`m.set_entry_frame_drops(on:)`を呼んで
決めます。これは`m.run()`の挙動を決めているのと同じフラグです。

### 変数はcaptureであり静的リンクではない

変数参照は、実行中の関数自身のフレームのスロット(`kind: 'local'`)か、外側の
フレームから借りたスロット(`kind: 'capture'`)のどちらかを指します。教科書的な
静的スコープVMにある「レベル」という概念はありません。静的リンクは、変数を宣言した
フレームがまだスタック上に生きていることを前提にしますが、これはクロージャで
破綻します。capture転送という形にしておけば、クロージャが後から来ても
`var_ref`の意味を変えずに済みます。

呼び出しごとの転送表は**呼び出し側**が持つものであって、呼ばれる関数側では
ありません。自己再帰するプロシージャは、自己再帰の呼び出しでは自分のcaptureを
そのまま転送し、それを最初に呼ぶ側は自分のcellを転送します。同じ呼び出し先に
対して2種類の転送表があるのは、自己再帰の呼び出しが要求するものを関数単位の
表では表現できないからです(この点の詳しい説明はcpp-vmlibのREADMEを参照)。

素の`'local'`はこの形で転送できません。それを持つフレームと運命を共にして
消えますが、組み立てている呼び出しはそのフレームより長生きするかもしれない
からです。呼び出しがcaptureするlocalは、`capture_map_push`がそれを名指す前に、
まず`'cell'`に昇格させる必要があります。cellは、フレームとそれを捕まえた
すべての呼び出しが共有するbox化スロットです。`verify()`は`kind: 'local'`の
capture map要素を、後で解放済みメモリを読みに行かせる代わりに拒否します。
どのスロットを昇格させるかは手で解析するものではなく、`CodeGen.Resolver`
(後述)の仕事です。昇格したスロットの読み書きは、capture地点だけでなく全て
`kind: 'cell'`に切り替わります。

### closure変換: `CodeGen.Resolver`

どのスロットをcellに昇格させるか、どの関数が何をcaptureするか。この解析は
どの言語でも同じ形になるので、`CodeGen.Resolver`が引き受けます。変数は
(関数, スロット)の組ではなく1つのidで、`declare`がそれを配ります。その言語が
記録したい残りの情報は、フロントエンドが別に持ちます。読みは`use`で記録します。

```culebra
let rs = CodeGen.Resolver.new()
let main = rs.new_fn()          # 親なし: mainのclosureを組む者はいない
rs.push_scope()
let x = rs.declare('x', main)
let outer = rs.new_fn(main)     # outerのclosureはmainのフレームで組まれる
let inner = rs.new_fn(outer)
rs.use(x, inner)                # innerがmainの持つ変数を読む

inspect(rs.num_captures(outer))  # => 1
```

最後の行が要点です。`outer`は`x`を一度も名指しません。それでも1になるのは、
closureのcapture mapがそれを組むフレームで書かれ、2段下のフレームは自分の
持たないcellを名指せないからです。そのため`use`は、読み手と持ち主の間にある
すべての関数に、その読みを記録します。ここを手で間違えると、実行時に別の変数を
読むプログラムができあがります。

読みを入れ終えたら、`number_captures()`が各関数のcaptureの番号と各持ち主の
cellの番号を割り当て、`access_kind`/`access_index`が`var_ref`に渡す引数を
答えます。

```culebra
let rs = CodeGen.Resolver.new()
let main = rs.new_fn()
rs.push_scope()
let x = rs.declare('x', main)
let outer = rs.new_fn(main)
rs.use(x, outer)

rs.set_func_index(main, 0)
rs.set_func_index(outer, 1)
rs.set_var_slot(x, 0)
rs.number_captures()

inspect(rs.access_kind(main, x))   # => 'cell'
inspect(rs.access_kind(outer, x))  # => 'capture'
inspect(rs.num_cells(main))        # => 1
```

個数は`add_func`へ、名前は`set_capture_name`へ渡す形にしてあり、Resolverは
モジュールに書き込みをしません。関数の本体は、そこで読むcaptureの番号が
決まるまで組めません。つまり番号付けは、それが説明する当の関数より先に
行うしかありません。

`capture_map(m, builder, target)`は、`builder`のフレームで組む`target`の
closureの転送表を書きます。closureがcaptureするものを供給できないフレームを
渡された場合は、空の表を書く代わりに拒否します。closureはその関数が書かれた
フレームで組むか、そのフレームに先にcaptureを記録してください。

| 呼び出し | 答えるもの |
| --- | --- |
| `CodeGen.Resolver.new()` | 空のresolver |
| `rs.new_fn(parent:)` | 関数id。`parent`はそのclosureを組むフレーム。参照地点でしかclosureを組まない言語では`-1` |
| `rs.set_func_index(fn:, index:)` / `rs.func_index(fn:)` | この関数の本体がモジュールのfuncsのどこに入るか |
| `rs.push_scope()` / `rs.pop_scope()` / `rs.depth()` | 開いているブロック |
| `rs.declare(name:, owner:)` | 最内スコープの新しい束縛。持ち主は`owner` |
| `rs.declare_in(scope:, name:, owner:)` | 同じものを最内でないスコープへ——`global`や、関数の最外ブロックへの巻き上げ |
| `rs.alias(name:, v:)` | すでにある束縛への2つ目の名前。宣言ではないので宣言順の表には入らない |
| `rs.declared_here(name:)` / `rs.declared_at(scope:, name:)` | そのスコープ1つがその名前を何に束縛しているか。なければ`-1` |
| `rs.declared_count(scope:)` / `rs.declared_index(scope:, i:)` | そのスコープが宣言したものを宣言順に。`declare`1回につき1件 |
| `rs.lookup(name:)` / `rs.lookup_from(name:, from_scope:)` | それを束縛する最内のスコープ。なければ`-1` |
| `rs.use(v:, fn:)` | `fn`が`v`を読むことを記録する |
| `rs.var_name(v:)` / `rs.var_owner(v:)` / `rs.var_slot(v:)` / `rs.set_var_slot(v:, slot:)` | 変数idが指すもの |
| `rs.number_captures()` | captureとcellの番号を割り当てる。読みを入れ終えてから1度だけ |
| `rs.read(m:, fn:, v:, at:)` / `rs.write(m:, fn:, v:, value:, at:)` | その読み書きをIRノードとして。これが無ければどのフロントエンドも手で組む2つ |
| `rs.name_captures(m:, func:, fn:)` | `func`のcaptureに番号順で名前を付ける |
| `rs.access_kind(fn:, v:)` / `rs.access_index(fn:, v:)` | `fn`が`v`に届く経路——`'local'`／`'cell'`／`'capture'`——とその番号。上の2つで足りない読み書き用 |
| `rs.num_captures(fn:)` / `rs.num_cells(fn:)` / `rs.cell_of(fn:, v:)` | `add_func`が要る数と、どのcellがその変数を持つか(無ければ`-1`) |
| `rs.closure(m:, builder:, target:, at:)` | `builder`のフレームで組む`target`のclosureを1ノードとして |
| `rs.capture_map(m:, builder:, target:)` | その転送表だけ。ノードを自分で組み立てるフロントエンド用 |
| `rs.reaches(fn:, v:)` | `fn`がそもそも`v`を名指せるか |
| `rs.mark()` | 今この時点でresolverが持っている全てを1つのトークンとして |
| `rs.rollback(mark:)` | それ以降に増えた関数・変数・自由変数の項を戻す |
| `rs.reset_fn(fn:, parent:)` | 残した関数を1つ、最初からやり直す |

見つからなかった検索は`nil`ではなく`-1`を答えます。ここのidはすべて非負の
添字だからです。

#### preludeを1度だけ束縛する

ランタイムの一部を自分の言語で書くフロントエンドは、それを1度束縛してから、
プログラムを次々とその上でコンパイルします。preludeの後に`mark()`を取り、各
プログラムの前に`rollback(mark)`すると、直前のプログラムが増やした関数・変数と、
それらを名指す自由変数の項が戻り、preludeがcaptureした分は残ります。
`reset_fn`はエントリ関数用です。rollbackはこれを残しますが、次のプログラムが
どのみち作り直します。

#### 1回歩くだけでは足りないとき

`use`は1回の走査で自由変数の集合を閉じます。関数値が式から生まれる言語では
これで正しく動きます。closureはその関数が書かれた場所で組まれるので、伝播は入れ子を
たどるだけだからです。関数が**静的な実体**で、参照するたびにそのclosureを組み直す言語
(PL/0のprocedure、多重定義の族になりうる巻き上げられた`fn`)では事情が違います。
参照する側すべてが、参照される側のcaptureを運ばなければならず、再帰があるので
走査ではなく不動点の計算になります。

その立場のフロントエンドは、呼び出しの辺を申告して閉包を頼みます。読みを入れ
終えてから`number_captures`の前に行います。

```culebra
# doctest: skip
rs.note_call(caller, callee)   # 束縛中、参照するたびに
rs.close_over_calls()          # そのあと、number_capturesの前に
```

`use`が自動で行うのではなく、頼まれたときだけ行う形にしてあり、違いはそこに尽きます。`use`が既に行う
伝播には代金が要りません。closureはそれが書かれた場所で組まれるので、入れ子を
たどるだけで済むからです。呼び出しの辺で持ち上げるほうは、参照側と持ち主の間の
フレーム全部に使いもしないcaptureを抱えさせます。さらに肝心なのは、
**closureを間違ったフレームで組む降ろし方まで動かしてしまう**ことです。辺を申告しない
フロントエンドは、その代金を1つも払いません。

### エラー・割り込み・再帰

0除算・未初期化の読み・型違いのオペランド・暴走する再帰といった実行時の失敗は、
まず**組み立てたプログラムの内側で**捕捉できます。それを`body`に含む
`make_try`領域は、`{message, line, col}`のオブジェクトを受け取って`handler`で
再開します。どの`make_try`にも保護されない失敗(と`verify()`の構造エラー全て)
だけがculebra側へ届き、`kind: 'IrError'`の`CulebraError`として送出されます。

```culebra
let m = CodeGen.Module.new()  # funcsが1つも無い -- verify()が検知する
inspect(try {
  m.run()
} catch e {
  e.kind
})  # => 'IrError'
```

`CodeGen`で組み立てたプログラムは、他の実行中のculebraコードと同じように
割り込み可能(Ctrl+C、isolate自身のcancel)です。暴走する再帰呼び出しは
プロセス自身のスタックを溢れさせるのではなく、`IrError`(`"recursion limit
exceeded"`)を送出します。

### 対象範囲

値は`nil`・真偽値・整数・浮動小数点・文字列・配列・オブジェクト・クロージャ・
generatorの活性化(`set_generator`を参照)です。変数のcaptureはフロントエンドがIRを
組み立てる時点で一度だけ解決され、実行時には解決されません。`make_closure`で
組み立てたクロージャは第一級値で、変数に保持でき、`call_value`の引数として
渡せ、関数の結果として返せます。`CodeGen.Module`・`CodeGen.Program`・
`CodeGen.Runtime`のいずれもisolateの境界を越えられません
(`Isolate.spawn`/`Parallel.map`のworkerはそれぞれ自分自身のModuleを組み立てます)。

## 37. `StateMachine`

入れ子にできる状態機械です。言語の組み込みではなく、素のculebraクラスです。
いま居る状態が受け取らなかったイベントは親へ渡されます。入れ子の外へ出る遷移は、
その親の`exit`を通って出ていきます。

作り方は2通りありますが、出来上がる機械は同じです。`StateMachine.new`には
記述用の`Object`を渡すので、guardやactionはその場に普通の関数として書けます。
`StateMachine.parse`には下記のテキストを渡し、guardとactionは`guards:` /
`actions:`の表から名前で引きます。これは§35のsemantic actionsと同じ「名前→関数」の表です。

```culebra
let vending = `
  Vending {
    idle initial {
      coin: add_coin -> ready
    }
    ready {
      coin: add_coin -> ready
      select[enough]:  dispense -> idle
      select[!enough]: reject   -> ready
    }
  }
`
let m = StateMachine.parse(vending,
  guards: {enough: fn (ctx, ev) { ctx.balance >= 100 }},
  actions: {
    add_coin: fn (ctx, ev) { ctx.balance += ev.payload },
    dispense: fn (ctx, ev) { ctx.balance -= 100; ctx.log.push('dispensed') },
    reject: fn (ctx, ev) { ctx.log.push("only {ctx.balance}") },
  },
  context: {mut balance: 0, log: []})
m.fire('coin', 60)
inspect(m.state())      # => 'ready'
m.fire('select')
m.fire('coin', 60)
m.fire('select')
inspect(m.state())      # => 'idle'
inspect(m.context.log)  # => ['only 60', 'dispensed']
```

機械のテキストは**そのまま文字列**（バッククォートか単一引用符）で書きます。
`"..."`だと波括弧が変数の埋め込みとして読まれてしまいます。

### テキストの書き方

本文の1行は`event ['[' guard ']'] [':' action] ['->' target]`、状態の見出しは
`name [initial] [entry: action] [exit: action]`です。本文側に予約語はありません。
`entry`・`exit`・`initial`が意味を持つのは見出しの位置だけなので、`entry`という
名前のイベントも書けます。`#`から行末まではコメントです。改行は普通の空白なので、
`a { x -> b }`と1行に詰めても同じ機械になります。

| 書き方 | 意味 |
| --- | --- |
| `name { ... }` | 状態。ブロックの中に状態を書けば入れ子になる |
| `name initial { ... }` | 親に入ったとき既定で入る状態 |
| `name entry: f exit: g { ... }` | その状態に入るとき`f`、出るとき`g`を呼ぶ |
| `e -> s` | `e`が来たら`s`へ移る |
| `e: f -> s` | 出る処理と入る処理の間で`f`を呼ぶ |
| `e: f` | 内部遷移。`f`だけ呼び、どの状態も出入りしない |
| `e -> 自分の名前` | 外部遷移。`exit`と`entry`が実際に走る |
| `e[g] -> s` | guard `g`が通ったときだけ |
| `e[!g] -> s` | 通らなかったときだけ |

状態名は1つの機械の中で重複しないので、`-> normal`のように経路を書かずに
名指しできます。同じイベントの行が複数あるときは書いた順に試し、guardが最初に
通った1本を採ります。どれも通らなければ、そのイベントは親へ渡って探索が続きます。

### 入れ子

遷移で出入りするのは、**その遷移の範囲**より内側の状態だけです。範囲とは、遷移を
書いた状態と行き先の両方について、自分自身を含めない祖先のうち最も深いものです。
そのため、入れ子の中での兄弟どうしの移動では親は出入りせず、外へ出る移動では親の
`exit`が走ります。入れ子の状態へ入るときは`initial`をたどって葉まで降り、途中の
`entry`を順に呼びます。

```culebra
let player = StateMachine.parse(`
  Player {
    stopped initial { play -> normal }
    playing entry: start_clock exit: stop_clock {
      stop -> stopped
      normal initial { seek -> seeking }
      seeking { done -> normal }
    }
  }
`, actions: {
  start_clock: fn (ctx, ev) { ctx.log.push('start') },
  stop_clock: fn (ctx, ev) { ctx.log.push('stop') },
}, context: {log: []})
inspect(player.state())                    # => 'stopped'
player.fire('play')                        # 初期状態をたどって葉まで降りる
inspect(player.state())                    # => 'normal'
inspect(player.in_state('playing'))        # => true
player.fire('seek')                        # `playing`の中に留まる
inspect(player.context.log)                # => ['start']
player.fire('stop')                        # `playing`に書いた遷移が効く
inspect((player.state(), player.context.log))  # => ('stopped', ['start', 'stop'])
```

### 記述用の`Object`

同じ機械を`Object`で書くと、状態名から`{initial, entry, exit, on, states}`への対応になります。
`on`はイベント名から1件または`Array`への対応で、各件は
`{guard, negate, action, target}`です。どのキーも省略できます。ここでのguardと
actionは関数そのものを書くのが普通ですが、`String`を書けばテキスト版と同じく
`guards:` / `actions:`から引かれます。

```culebra
let bump = fn (ctx, ev) { ctx.n += 1 }
let m = StateMachine.new({
  off: {initial: true, on: {flip: {action: bump, target: 'on'}}},
  on: {on: {flip: {target: 'off'}}},
}, context: {mut n: 0})
m.fire('flip')
m.fire('flip')
inspect((m.state(), m.context.n))  # => ('off', 1)
```

### 一覧

| メンバ | 返り値 |
|---|---|
| `StateMachine.new(desc: Object, *, name: String = "", guards: Object = {}, actions: Object = {}, context = nil)` | `StateMachine` |
| `StateMachine.parse(text: String, *, guards: Object = {}, actions: Object = {}, context = nil, path: String = "")` | `StateMachine` — テキストから作る。`path`は`PEGError`に出す対象名 |
| `m.context` | 渡した`context:`そのもの。guardとactionが受け取る |
| `m.state()` | `String` — いま居る葉の状態 |
| `m.in_state(name: String)` | `Bool` — いま居る葉と、それを含むすべての状態について真 |
| `m.fire(event: String, payload = nil)` | `Bool` — 遷移したかどうか。どの状態も受け取らないイベントは無視され、誤りにはならない |
| `m.can_fire(event: String, payload = nil)` | `Bool` — `fire`が遷移するかどうか（guardは実際に呼ばれるので、副作用があってはいけない） |
| `m.reset()` | `Nil` — いまの状態から出て、初期状態に入り直す。contextは呼び手のものなので触らない |
| `"{m}"` / `to_string(m)` | `String` — `"StateMachine(Name, state=s)"` |

guardとactionは`fn (ctx, ev)`の形です。`ctx`は渡した`context:`、`ev`は
`{name, payload}`という`Object`です。後から項目が増えても、既にある関数が
受け取れなくなることはありません。機械が初期状態に入る2つの場面(組み立てた
直後と`reset()`)にはきっかけとなるイベントが無いので、そこで走る`entry`
では`ev.name`が`nil`になります。状態名・guard名・action名は機械を組み立てる
時点で全て解決されるので、綴り違いはそこで`StateMachineError`になります（その
イベントが実際に来るまで黙っている、ということはありません）。初期状態が無い機械、
初期状態を持たない入れ子、初期状態が2つある兄弟も、同じ時点で弾かれます。

扱わないものは、並行領域と履歴状態（SCXMLの`<parallel>`と`<history>`）です。
機械が同時に居る葉の状態は常に1つです。

## 38. `FST`

**書き換えない辞書を圧縮して持つ**ための名前空間です。鍵の集合、または鍵から値への対応を、一度だけ小さなバイト列に組み上げ、あとは引くだけにします（エンジンは同梱の[cpp-fstlib](https://github.com/yhirose/cpp-fstlib)で、有限状態トランスデューサです）。鍵どうしで前も後ろも共有するので大きな語彙がよく縮み、しかも展開せずそのまま引けます。引き換えに、組み上げたあとは足すことも消すこともできません。

鍵が多く、かつ「あるかどうか」以上のことを知りたいときに向いています。たとえば入力補完（`predictive_search`）、最長一致での切り出し（`longest_common_prefix_search`）、綴りの直し（`edit_distance_search`、`suggest`）です。実行中に中身が変わる集合の在不在を見るだけなら、言語側の`Set`や`Object`のほうが適しています。

組み上げと問い合わせが別の手順なのは、この構造が「一度組んで何度も引く」ためのものだからです。多くの場合、引くのは別の実行、別のプロセスになります。

```culebra
let words = ["hello", "hell", "help", "world"]
let bytes = FST.compile_set(words)     # String。そのままファイルに書ける
let dict = FST.Set.new(bytes)          # 引くために開く
inspect(dict.contains("hell"))         # => true
inspect(dict.predictive_search("hel"))  # => ['hell', 'hello', 'help']
```

バイト列は普通の`String`で（`Compress`の出力と同じくバイト列をそのまま持てます）、専用のファイルAPIは要りません。長さとチェックサムを自分で持っているので、途中で切れたり壊れたりしたファイルは、読まれる前に開く時点で弾かれます（v0.7.0より前に書き出したバイト列はどちらも持たないので、同じく弾かれます。元の語彙から`FST.compile_*`で作り直してください）。

```culebra
# doctest: skip
FS.write("words.fst", FST.compile_set(words))
let dict = FST.Set.new(FS.read("words.fst"))
```

### 組み上げる

どれもバイト列を`String`で返します。`sorted: true`は「渡す鍵はもう並べ替えてある」という申告で、内部の並べ替えを省きます。大きな整列済みの一覧では速くなります。申告が事実と違う場合は`FSTError`になります。

| 組み上げ | 結果 |
| --- | --- |
| `FST.compile_set(keys: [String], sorted: Bool = false)` | 鍵だけ → `FST.Set`で開く |
| `FST.compile_map(entries: Object, sorted: Bool = false)` | `{鍵: String}` → `FST.Map`で開く |
| `FST.compile_index_map(entries: Object, sorted: Bool = false)` | `{鍵: Long}` → `FST.IndexMap`で開く |
| `FST.compile_auto_index(keys: [String], sorted: Bool = false)` | 鍵だけ。値は並べ替えた順の位置 → `FST.IndexMap`で開く |

`compile_index_map`の値は`0..4294967295`の整数です。範囲外の値はその場で`ValueError`になります。空の鍵、重なった鍵、`sorted: true`の申告に反する並びは、何番目かを添えて`FSTError`になります。

`compile_auto_index`は語彙に番号を振る小さな形です。各鍵の値は「鍵を並べ替えたときの0始まりの位置」なので、別に配列を持たなくても辞書自身が番号表になります。

```culebra
let ranked = FST.IndexMap.new(FST.compile_auto_index(["cherry", "apple", "fig"]))
inspect(ranked.get("apple"))   # => 0
inspect(ranked.get("cherry"))  # => 1
inspect(ranked.get("fig"))     # => 2
```

### 引く

組み上げ方に応じて3つのクラスがあります。どれもバイト列を受け取り、壊れていれば`FSTError`になります。**3種のうち別の種類として組まれたバイト列も弾く**ので、`Set`のバイト列を`Map`として開いてしまい、意味のない答えが返る、ということは起きません。

| 開き方 | 結果 |
| --- | --- |
| `FST.Set.new(bytes)` | `Set` — 鍵だけ |
| `FST.Map.new(bytes)` | `Map` — 鍵ごとに`String`を持つ |
| `FST.IndexMap.new(bytes)` | `IndexMap` — 鍵ごとに`Long`を持つ |

メソッドは3つのクラスで共通で、違うのは結果に値が付くかどうかだけです。`Set`は鍵と長さだけを返し、`Map`／`IndexMap`はそれぞれに`value`が付きます。

| メソッド | `Set` | `Map`／`IndexMap` |
| --- | --- | --- |
| `contains(key)` | `Bool` | — |
| `get(key)` | — | 値。鍵が無ければ`nil` |
| `common_prefix_search(text)` | `[Long]` — `text`の先頭に一致した鍵それぞれの長さ | `[{length, value}]` |
| `longest_common_prefix_search(text)` | `Long`または`nil` | `{length, value}`または`nil` |
| `predictive_search(prefix)` | `[String]` — `prefix`で始まる鍵すべて | `[{key, value}]` |
| `edit_distance_search(word, max_edits, insert_cost = 1, delete_cost = 1, replace_cost = 1)` | `[String]` | `[{key, value}]` |
| `suggest(word)` | `[{ratio, key}]` | `[{ratio, key, value}]` |

長さは`Regex`の位置と同じく**バイト**単位です。見つからなければ`nil`（`get`、`longest_common_prefix_search`）か空の配列になるので、`??`や`?.`とそのままつながります。

`common_prefix_search`は「与えた文字列の先頭部分になっている鍵」をたどります。文章を辞書で切り出すときの「ここで何に一致するか」という問いに使います。`predictive_search`は逆に「与えた文字列で始まる鍵」をたどります。こちらは入力補完の問いに使います。

```culebra
let d = FST.Set.new(FST.compile_set(["hell", "hello", "help", "world"]))
inspect(d.common_prefix_search("helpless"))         # => [4]
inspect(d.longest_common_prefix_search("helpless"))  # => 4
inspect(d.longest_common_prefix_search("zebra"))     # => nil
inspect(d.predictive_search("hel"))  # => ['hell', 'hello', 'help']
```

`Map`は同じ形の答えに、格納してある値を添えて返します。

```culebra
let m = FST.Map.new(FST.compile_map({hello: "こんにちは", world: "世界"}))
inspect(m.get("hello"))    # => 'こんにちは'
inspect(m.get("missing"))  # => nil
inspect(m.predictive_search("w"))  # => [{key: 'world', value: '世界'}]
inspect(m.longest_common_prefix_search("worldly"))  # => {length: 5, value: '世界'}
```

### あいまいに引く

`edit_distance_search`は、`max_edits`の範囲で届く鍵をすべて返します。3つの代価は直し方ごとの重みで、名前は**探す語の側から**見て付いています。`delete`は鍵にあって探す語に無いバイトを落とすこと、`insert`は探す語にあって鍵に無いバイトを足すこと、`replace`は1バイトを別のバイトに変えることです。代価を上げると、その直し方で届く鍵は、同じ予算では届かなくなります。

```culebra
let d = FST.Set.new(FST.compile_set(["hell", "hello", "help"]))
inspect(d.edit_distance_search("helo", 1))  # => ['hell', 'hello', 'help']
# "helo"から"hello"へは、鍵側の2つめの"l"を落として届く:
inspect(d.edit_distance_search("helo", 1, 1, 2))  # => ['hell', 'help']
# 置き換えの代価を払うのは同じ長さの鍵だけ:
inspect(d.edit_distance_search("helo", 1, 1, 1, 2))  # => ['hello']
```

`suggest`は綴りを直すときに使います。近さの順に並べて返すので、呼ぶ側は距離をあらかじめ決めずに上位いくつかを取れます。`ratio`はエンジンが出す`0..1`の近さです。

```culebra
let d = FST.Set.new(FST.compile_set(["their", "there", "third", "tier"]))
inspect(d.suggest("thier")[0].key)  # => 'their'
```

鍵は**バイト列として**比べます。大文字小文字もUnicodeの正規化形も区別しますし、編集距離が数えるのは文字ではなくバイトなので、複数バイトの文字を1文字書き換えると2つ以上の直しとして数えられます。これが問題になる場面では、組み上げる前と引く前に`.lower()`やNFCへの正規化をかけておいてください。

## 39. `Search`

自分で決めた鍵のもとに文書を登録しておき、問い合わせ言語で検索して、順位のついた
結果を受け取る**全文検索**です（エンジンは同梱の
[cpp-searchlib](https://github.com/yhirose/cpp-searchlib)で、転置索引とBM25の
順位付けを使います）。ここに出しているのはエンジンができることのごく一部で、今後増える予定です。

部分一致の走査では足りないとき、たとえば文書が多い、複数の語を組み合わせて絞りたい、
結果に順位が要る、といった場合に使います。1つの文字列から1つのパターンを探すなら`Regex`、
変わらない語彙への前方一致なら`FST`のほうが向いています。

```culebra
let idx = Search.Index.new()
idx.add("doc-1", "The quick brown fox jumps over the lazy dog.")
idx.add("doc-2", "A quick brown dog outpaces a lazy fox.")

for hit in idx.search("quick -dog") {
  inspect(hit.key)
}
```

索引は文書をメモリに持つ生きたハンドルで、ファイルと同じくスコープを抜けるときに
閉じられます。`close()`で明示的に閉じることもできます。表示は`[Search.Index]`
（`close()`後は`[closed Search.Index]`）で、フィールドを持たず、Sendableではありません。

### 鍵は呼び出す側のもの

`add`には文書を識別するための鍵を渡し、`search`はその鍵をそのまま返します。鍵は
`String`で、`Long`は文字列化せずに拒否します。出てくる鍵が入れた鍵と同じもので
あるようにするためです。すでにある鍵で`add`すると、その文書を置き換えます。

```culebra
let idx = Search.Index.new()
idx.add("a", "first")
idx.add("a", "second")            # 置き換わる
inspect(idx.search("first"))      # => []
inspect(idx.search("second").size())  # => 1
```

`remove(key)`は文書を消します。知らない鍵なら何もしません。削除は論理削除で、領域は
索引を作り直すまで戻りません。

### 問い合わせ言語

| 書き方 | 意味 |
|---|---|
| `apple banana` | AND。すべての語を含む文書 |
| `apple \| banana` | OR |
| `apple -banana` | NOT。その語を含む文書を除く |
| `"apple tree"` | フレーズ。語が隣り合っていること |
| `apple ~ tree` | NEAR。4語の範囲内 |
| `app*` | 前方一致。`app`で始まる索引済みの語すべて |
| `a*e`、`*ana` | ワイルドカード。`*`は語のどこにでも置ける |
| `apple~2` | あいまい一致。2編集までの語 |
| `( ... )` | まとめる |

`NOT`には肯定の語が1つ以上必要です。索引は全文書を列挙できないためです。壊れた問い合わせは
何にも一致しないのではなく、`SearchError`になります。

文書も問い合わせも同じ規則で語に切ります。Unicodeの語境界
（[UAX #29](https://unicode.org/reports/tr29/)）で区切り、文字か数字を含む区間だけを
語として小文字に揃えます。したがって`version 2.0`は`version`と`2.0`、`don't`や
`1,234.56`はそれぞれ1語で、語のあいだの空白と句読点は語にならず、大文字と小文字は
区別されません。空白で語を分ける文字体系は語ごとに切れます。分けない文字体系（漢字・
ひらがな・タイ文字など）は1文字ずつになり、カタカナの連なりだけは1語になります。これは
UAX #29自身が辞書に委ねると定めている箇所で、辞書なしの土台にあたります。`東京タワー`は
`東` `京` `タワー`として索引に入り、`東京`の問い合わせは`東`+`京`の句になるので
見つかります。`東京`を1語にするのは、辞書に基づくsplitter（下）の仕事です。

### 解析器

索引には、文章を語に切る手順を自分で持たせられます。`add`のときと`search`のときで
同じものが走ります。索引を作ったときと違う切り方で問い合わせると何も見つからないため、
2つを別々に設定することはできません。

```culebra
let stop_words = fn (t) {
  if ["the", "a", "of"].contains(t) { nil } else { t }
}

let idx = Search.Index.new(analyzer: { filters: [stop_words] })
idx.add("doc-1", "The quick brown fox")
inspect(idx.search("quick").size())  # => 1
inspect(idx.search("the"))           # => []
```

| 欄 | | |
|---|---|---|
| `splitter` | `fn (text: String) -> Array` | 文章を語に切る。要素は`{term, position, length}`で、語の文字列と、それが切り出されたバイト範囲。省くと上に書いた組み込みの切り方になる。`Search.segmenter`（下）が返す`Segmenter`や、C++で書いたsplitter（次の段落）も渡せる |
| `normalizer` | `fn (term: String) -> String` | 語ごとに、filtersより先に走る。省くと組み込みの小文字化 |
| `filters` | `fn (term: String) -> String \| Nil`のArray | normalizerのあとに順に適用する。置き換えた語を返すか、`nil`を返して捨てる |

出す語は、範囲が指すバイト列と一致していなくても構いません。形態素解析器が原形を索引に入れ
つつ、ハイライトは書かれたとおりの文字列に当てる、という形にできるのはこのためです。
範囲の開始位置は戻ってはいけません。同じバイトから始まる2つの語は、1つの語位置に重ねた
候補になります。複合語とその構成語を並べて出せば、どちらで検索しても文書が見つかり、句検索
もどちらを通っても続きます。どの候補でヒットしても、ハイライトの範囲はその位置に最初に
出した語のものになります。あとから始まる語は、範囲が重なっていても次の位置になります。問い合わせ側も
同じsplitterが走るので、こう割れた語は各位置に候補を持つ句として検索されます。

1つの語を複数に増やすfilterは書けません。複数の出力は「どれか」を意味するので
問い合わせ側の仕事であり、語を**並び**に割るのはsplitterの仕事だからです。

**これらは語ごとに呼ばれます。** Culebraで書いた`normalizer`は全文書の全語に対して
走ります。既定がネイティブなのはそのためです。`splitter`は1文書につき1回、問い合わせの
1語につき1回呼ばれます。手軽な経路であって速い経路ではありません。千語の文書では、
千回プログラムへ戻ってきます。

これらの関数が投げたものは、投げられたままの形で`add`や`search`から出てきます。エラーは
そのkindのまま、`throw`した値はその値のままプログラムの`catch`に届きます。

フックは、自分を走らせている`add`や`search`の索引を閉じられません。そこでの`close()`は
`ValueError`になり、索引は開いたまま残ります。`add`のフックは索引が半分変わった状態で
走るので、その索引をまったく使えません。そこでの`add`、`remove`、`search`、`save`も
`ValueError`になります。`search`のフックは索引を読む前に走るので、自由に使えます。

C++で書いたsplitterはネイティブに走ります。`ISplitter`を継承して`wrap<T>`で宣言した
クラスのハンドルは、そのまま`splitter`に渡せます。契約とハンドルの寿命は
[Searchにsplitterを挿す](deployment.ja.md#searchにsplitterを挿す)にあります。

`Search.Index.load(path, analyzer)`も解析器を取ります。渡すのは索引を作ったものと同じ形の
解析器でなければなりません。splitterが索引に入る語を決めるので、違う切り方をした問い合わせは
何も見つけられないからです。ファイルはその形を記録していて、`load`は食い違いを断ります
（[保存と読み込み](#保存と読み込み)を参照）。

### 日本語: モデルによる分かち書き

組み込みの切り方では漢字とひらがなは1文字ずつになります（上）。`Search.segmenter(model)`は
分かち書きのモデル（エンジンはcpp-searchlibに同梱の
[cpp-segmentlib](https://github.com/yhirose/cpp-segmentlib)）を読み込み、日本語の
文字が続く区間を語に切り、それ以外は組み込みの規則に任せるsplitterを返します。
`iPhone 15を買った`は`iphone` `15` `を` `買っ` `た`、`東京タワー`は`東京` `タワー`として
索引に入ります。解析器の`splitter`に渡して使います。ネイティブに走るので、文書ごとに
プログラムへ戻ることはありません。

```culebra
# doctest: skip
let seg = Search.segmenter("ja-ud-gsd")
let idx = Search.Index.new(analyzer: { splitter: seg })
idx.add("doc-1", "私は東京タワーに行った")
inspect(idx.search("東京タワー").size())  # => 1
inspect(idx.search("京"))                # => []   東京 が1語になった
```

`model`は下の表にある名前か、cpp-segmentlibが読める形式のモデルファイルのパスです。
読み込めないファイルは`SearchError`になります。segmenterは索引と同じくハンドルで、
スコープを抜けるか`close()`で解放します。索引は作られるときにsplitterを写し取るので、
あとでハンドルを閉じても索引には影響せず、そのハンドルで新しい索引を作れなくなるだけです。
モデルは上に書いた意味で解析器の一部です。登録と検索の両側で同じものを使い、変えたら索引を作り直します。

| 名前 | モデル | 大きさ | ライセンス |
|---|---|---|---|
| `ja-ud-gsd` | cpp-segmentlibの参照モデルv0.3.0。UD Japanese-GSDで訓練 | 2.1 MB | CC BY-SA 4.0 |

名前は`Sys.data_dir("culebra")/models`に置かれた写しに解決されます。初回はculebraが
端末で確認してから取得します。stdinかstderrが端末でないプログラム（スクリプト、CI、
パイプ）には確認せず、URLと写しを置くべきパスと、取得を避ける2つの方法（自分でその
パスに置く、パスを渡す）を添えた`SearchError`になります。ダウンロードはこのリリースに
固定されたダイジェストと照合してから書き、モデルのNOTICEを隣に置きます。`CULEBRA_OFFLINE`が
`0`以外に設定されていれば何も取得しません。`Http`を名指さないAOTバイナリも取得できませんが、
キャッシュは共有なので、同じマシンで`culebra`を一度走らせれば両方がそれを使います。

写しのファイル名にはバージョンが入る（`ja-ud-gsd-v0.3.0.mod`）ので、上流がモデルを
更新しても、索引を作ったときのモデルが差し替わることはありません。語の境界が変われば索引は
作り直しになりますが、いつ変えるかを決めるのはネットワークではなくculebraのリリースです。

### 言語は索引のもの

索引がどのモデルを使うか（使わないか）は解析器の設定で、つまり索引のものです。すべての
文書とすべてのクエリが同じものを通ります。文書ごとの言語指定も、テキストからの推測もありません。
クエリは数文字で文書は1ページなので、それぞれから推測すると両側で食い違うからです。`東京都庁`は
仮名に囲まれた文書の中では`東京` `都庁`に切れますが、クエリとして単独では推測の手がかりに
なる仮名がなく、丸ごと1語のままで何にも一致しません。文字体系の混在は、言語ではなく文字体系で
扱います。モデルが日本語の文字が続く区間を引き受け、残りは組み込みの規則が切ります。これは両側とも
同じです。別々のモデルが必要な複数の言語のコーパスは、複数の索引にしてください。

### 検索結果

`search(query, limit = 10)`はObjectのArrayを、スコアの高い順に返します。

| 欄 | |
|---|---|
| `key` | 登録したときの鍵 |
| `score` | BM25の関連度。1回の結果の中では比べられるが、別の検索とは比べられない |
| `ranges` | 一致した語の位置。登録した文字列へのバイト単位の`{position, length}` |

`ranges`は該当箇所を目立たせるためのものです。

```culebra
let text = "A quick brown dog outpaces a lazy fox."
let idx = Search.Index.new()
idx.add("doc", text)
let r = idx.search("outpaces")[0].ranges[0]
inspect(text.slice(r.position, r.position + r.length))  # => 'outpaces'
```

### 保存と読み込み

```culebra
# doctest: skip
idx.save("notes.idx")
let reopened = Search.Index.load("notes.idx")
```

保存されるのは索引であって文書そのものではありません。`search`が返すのは変わらず鍵と
バイト位置なので、それを解決するための元の文字列は呼び出す側が持っておいてください。ファイル
形式はculebra自身のもの（中にエンジンの形式を包んでいます）です。版数を持っているので、
別の版を書くculebraが作った索引は、誤読されずに、そのとおり報告されます。索引は文書そのものを
持たないので、その場合は元の文書から作り直します。

ファイルは、それを作った解析器がどういう形だったかを記録しています。`load`は形の違う
解析器を断ります。

```culebra
# doctest: skip
let idx = Search.Index.new(analyzer: { splitter: Search.segmenter("ja-ud-gsd") })
idx.add("doc-1", "東京タワーに行った")
idx.save("notes.idx")

Search.Index.load("notes.idx")  # !! SearchError: 別の解析器で作られている
```

記録される形は粗いものです。ファイルが正直に書けるのはそこまでだからです。内訳は、どの種類の
splitterが語を切ったか（組み込みの規則か、モデルか(ファイル名と大きさで名指します)、
wrapしたC++のクラスか、culebraのclosureか）、normalizerが組み込みのままか、filterが
何本走ったかです。culebraの関数には処理をまたいで残る同一性がないので、closureはどれも
同じに見えます。停止語の一覧を同じ長さの別のものに差し替えた場合は捕まりません。捕まるのは
名前のある食い違い、たとえばモデルで作った索引をモデルなしで開いた、filterが1本消えている、
といったもので、この種の間違いはたいていその形をしています。

ファイルには書いたときの形式が記録されていて、`load`は形式の違うファイルを誤読せず
`SearchError`で弾きます。v0.7.0より前に保存した索引は、`Search.Index.new`で作り直す必要があります。

ファイルはElias-Fanoで圧縮された転置リストとして書かれます。`load`はそれを`new`が
作るのと同じ形に展開し直すので、開いた索引は全速で引け、そのまま文書を足せます。
`readonly: true`は展開を省き、圧縮された構造のまま引きます。

```culebra
# doctest: skip
let idx = Search.Index.load("notes.idx", readonly: true)
```

こうして開いた索引は、開くのが桁違いに速く、メモリも大幅に少なくて済みます。かわりに`add`・
`remove`・`save`は`SearchError`になり、検索は遅くなります。とくに句が遅くなります。311,030文書
（KJVを10部、索引は36 MB）での実測で、5回の最良値は次のとおりです。

| | `load` | メモリ | 頻出語1語 | 2語 | 句 |
|---|---|---|---|---|---|
| 既定 | 1,592 ms | 376 MB | 35 µs | 23 µs | 205 µs |
| `readonly: true` | 83 ms | 102 MB | 122 µs | 83 µs | 1,346 µs |

一度作って、短命なプロセスから何度も引く索引に向いています。呼ばれるたびにファイルを開くCLIなら
1.6秒ではなく83ミリ秒で済みます。逆に、長く生きるプロセスが同じ索引を何度も引く場合や、
文書を足し続ける場合は、既定のほうが適しています。

### 一覧

| | |
|---|---|
| `Search.Index.new(analyzer: Object = nil) -> Index` | 空の索引 |
| `Search.Index.load(path: String, analyzer: Object = nil, readonly: Bool = false) -> Index` | 保存した索引を開く。`readonly`は圧縮したまま引く（上） |
| `idx.add(key: String, text: String) -> Nil` | 文書を登録する。同じ鍵があれば置き換える |
| `idx.remove(key: String) -> Nil` | 文書を消す。知らない鍵は無視する |
| `idx.search(query: String, limit: Long = 10) -> Array` | 順位つきの結果 |
| `idx.save(path: String) -> Nil` | 索引を書き出す |
| `idx.close() -> Nil` | 解放する。何度呼んでもよい |
| `Search.segmenter(model: String) -> Segmenter` | `analyzer.splitter`に渡す、モデルによる日本語のsplitter。`model`は目録の名前かファイルのパス |
| `seg.close() -> Nil` | 解放する。それで作った索引はそのまま使える |

索引は`Sendable`ではありません。結果が索引を参照しているので、作ったスレッドから出せません。
isolateごとに別の索引を持たせてください。

## 40. `Audio`

どのプログラムでも使える音を扱います。WASM-4流のtone、ワンショットのサンプル、ストリーム
再生の音楽、スクリプトが合成するPCMとそれを組み立てるネイティブの部品、部品をつないで鳴らしながら計算するグラフ、マイクです。Kauaiで書いた曲は
[`Kauai`](#45-kauai)がこの上で演奏します。`Audio`は音声デバイスを単独で持ち、
ウィンドウを必要としないので、`Canvas`で描くプログラムでも、`Scene`で描く
プログラムでも、何も描かないプログラムでも同じように動きます。デバイスは初回使用時に
開き、何も鳴らさないプログラムはデバイスを開きません。

デバイスが無いことはエラーではありません。デバイスの無いマシン（サーバ、CI）や、
`CULEBRA_AUDIO`を`off`か`0`にした実行（`just`の全レシピがそう設定します）では、
`Audio.available()`は`false`になり、何も鳴りませんが、どの呼び出しもこの節のとおりに
答えます。ハンドルは作られ、操作は何もせず、`playing()`は`false`、`PCM`は
渡されたものを数えます。デバイスを求めた最初の呼び出しが、デバイスが無いことを警告として
1度だけ表示します。

| 関数 | 効果 |
| --- | --- |
| `Audio.available() -> Bool` | 音声デバイスが開いているか（まだ誰も開いていなければ開く） |
| `Audio.latency(seconds)` | デバイスが一度に埋めるバッファの長さ（周期）を、デバイスが開く前に頼む。音はその分早く鳴り始め、ミキサーが1回分を埋める時間はその分短くなる。デバイスは自分が使える長さに丸める。`0`より大きく`0.5`以下。デバイスが開いた後は`ValueError` |
| `Audio.latency() -> Float?` | 開いているデバイスが使っている周期（秒）。頼まなければ約`0.01`。開いていなければ`nil` |

数ミリ秒の周期は、MIDIコントローラで演奏する楽器のように、演奏にすぐ付いてくる必要がある
音のためのものです。自分では音の処理をしない出口（ヘッドホン端子など。ノートPCの内蔵
スピーカーは、それだけで10ミリ秒以上かかります）を通せば、周期より数ミリ秒長いだけで
音が鳴り始めます。ただ、周期が短いほどミキサーの余裕はなくなり、多くのグラフを一度に鳴らすと
間に合わずに音が途切れることがあります。

音量は`0.0..1.0`で、`1.0`が元の音量です。pitchは再生速度で、`1.0`が元のままです。panは
`-1.0`（左）から`0.0`を経て`1.0`（右）です。WASM-4の単位を保つのは下の`tone`だけです。

### tone

`Audio.tone(freq, dur, vol = 100, wave = 0, end_freq = nil, attack = 0,
decay = 0, release = 0, peak = nil, duty = 2)`はWASM-4流の小さなAPUで音を
鳴らします。単位はWASM-4自身のものなので、WASM-4のプログラムの呼び出しは
そのまま使えます。最も簡単な形`Audio.tone(freq, dur)`は、`freq` Hzの音を`dur`ティック
（1ティックは1/60秒）鳴らします。オプション引数でエンベロープ全体を扱えます。音程は
`freq → end_freq`にスライドし、ADSRエンベロープ（`attack`/`decay`/`release`は
ティック数、`dur`はサステイン長）が音量を0 → `peak` → サステインの`vol`
（どちらも`0..100`）→ 0と整形します。`wave`はチャンネルを選びます。選択肢は`Audio.PULSE` /
`PULSE2`（`duty`サイクル付き: `Audio.DUTY_EIGHTH` / `DUTY_QUARTER` /
`DUTY_HALF` / `DUTY_THREE_QUARTER`）、`Audio.TRIANGLE`、`Audio.NOISE`、
またはculebra拡張の`Audio.SAWTOOTH`です。各チャンネルはモノフォニック（新しい音が
前の音を止める）です。合成波形は加工されていない生の波形で、4チャンネルが同時に鳴りうるので、`tone`は
`0..100`をフルスケールよりかなり低くミックスします。

`tone`はオーディオスレッドで混ぜる小さなソフトウェアシンセで鳴ります（帯域制限
していない素朴なオシレータで、noiseはフィルタ済みPRNG）。ネイティブではデバイスの、
ブラウザではページのオーディオスレッドで、同じミキサーを1秒44100サンプルで動かす
ので、どちらも同じサンプルを鳴らします。ノートは、デバイスが埋めていたバッファの
境界ではなく、オーディオストリーム自身のサンプルクロック上に置かれるので、
デバイスが選んだバッファ長によらずシーケンサの音符間隔は保たれます。

```culebra
Audio.tone(440, 8)
Audio.tone(700, 0, 10, Audio.PULSE, 870, 10, 5, 3, 20, Audio.DUTY_QUARTER)
```

### Sound

`Audio.Sound.new(data)`はワンショットのサンプルをバイト列（WAV / MP3 /
Ogg Vorbisの`String`。`FS.read`や`Dir`から、あるいはプログラムが組み立てた
もの）からデコードし、呼び出しごとに再生します。`tone`の合成に対する、録音サンプル
側の対応物です。`Audio.Sound.new(samples, rate = 44100)`は、代わりにプログラムが
計算したサンプルから作ります。サンプルは-1.0から1.0の数の配列で、モノラル、1秒に
`rate`個です。WAVファイルと同じく16ビットで持ちます（-1.0..1.0を超えるサンプルはその端に
とどめ、NaNは無音になります）。数の配列を1つか2つ、同じ長さで並べた配列は、チャンネルごとの
サンプルです。`[左, 右]`はステレオの音で、`Audio.decode`の`channels`や
`render(..., channels: 2)`の結果と同じ形です（2チャンネルの`rate`は2^30未満）。Kauaiの曲は、
ステレオのWAVファイルと同じく、ステレオの音を左右の平均の1チャンネルで鳴らします。

| メソッド | 効果 |
| --- | --- |
| `sound.play()` | 先頭から再生（再生中なら先頭からやり直し） |
| `sound.stop()` | 停止 |
| `sound.playing() -> Bool` | まだ鳴っているか |
| `sound.volume(v)` / `sound.pitch(p)` / `sound.pan(p)` | 上記の単位。次の`play`から、および鳴っている音にも効く |
| `sound.data() -> String` | 作った元のバイト列。渡されたWAV・MP3・Oggそのもの、サンプルから作ったものはその16ビットWAV（ステレオなら両チャンネル）。`Audio.Sound.new(s.data())`で同じ音がもう1つ作れ、`FS.write("note.wav", s.data())`でプログラムが作った音を保存できる |

各`Sound`は1ボイスで、デコード済みサンプルは最後の参照とともに解放され、
そのとき音も止まります。鳴らしたい間はハンドルを持ち続けてください。3形式のどれでもない
バイト列は、どのbackendでも`ValueError: not a valid WAV, MP3 or Ogg audio stream`を
投げます。検査を通ったのにデコードできないストリームは無音のままです。数でない
サンプルを含む配列は`TypeError`、1以上2^31未満でない`rate`は`ValueError`になります。
ブラウザではバイト列のデコードをWebAudioが裏で行うので、`Sound`を作った直後の
`play()`は、デコードが終わった時点で、わずかに遅れて鳴り始めます。ネイティブでは
`Sound`を作った時点でデコードが済んでいます。

```culebra
let WAV = Encoding.hex.decode("524946462800000057415645666d7420100000000100010040" +
  "1f0000401f000001000800646174610400000080c8803c")
let blip = Audio.Sound.new(WAV)
blip.volume(0.5)
blip.play()

# A tenth of a second of A, worked out by the program.
let beep = Audio.Sound.new(iota(4410).map(|i| 0.3 * Math.sin(2.0 * Math.pi * 440.0 * i / 44100)))
beep.play()
```

### Music

`Audio.Music.new(data, loop = true)`はMP3 / Ogg Vorbisのファイルをバイト列から
ストリーム再生します。複数を同時に鳴らせます（ループの上に短いジングルなど）。
runtimeが専用のスレッドから供給し続けるので、長引いたフレームの間も、
ロード画面の間も、フレームループの無いプログラムでも音楽は止まりません。

| メソッド | 効果 |
| --- | --- |
| `music.play()` | 再生を始める |
| `music.stop()` | 停止して先頭に戻す |
| `music.pause()` / `music.resume()` | 一時停止 / 停止位置から再開 |
| `music.seek(seconds)` | 位置ジャンプ（負の値とNaNは先頭） |
| `music.playing() -> Bool` | いま鳴っているか |
| `music.volume(v)` / `music.pitch(p)` / `music.pan(p)` | 上記の単位 |

`Sound`と同じく、`Music`も最後の参照が消えると止まります。MP3でもOggでもない
バイト列は、どのbackendでも`ValueError: not a valid MP3 or Ogg audio stream`を
投げ、この検査を通ったのにデコードに失敗したストリームは無音のままです。ブラウザでは
ファイルのデコードはWebAudioが行い、Ogg対応はブラウザ依存（Safariは歴史的に
MP3のみ）である点に注意してください。ネイティブは両フォーマットとも常に再生できます。

```culebra
# doctest: skip
let bgm = Audio.Music.new(FS.read("music.ogg"))
bgm.volume(0.6)
bgm.play()
```

### PCM

`tone`・`Sound`・`Music`はどれも、音符・サンプル・ファイルとしてすでに形のある
音を鳴らします。`Audio.PCM`は4つ目の種類で、PCM（パルス符号変調。波の高さを1秒に
`rate`回測って並べた数の列としての音）を、スクリプトがブロック単位で自分で作って
鳴らします。エミュレータのAPUのミキサ、元のサンプルレートから変換したチップチューン
など、プログラム自身が組み立てる信号に使います。
`Audio.PCM.new(rate, channels, buffer)`は、`rate` Hz、1または2チャンネルで、
`buffer`フレームずつ供給するストリームを開きます（1024が目安、約512未満は非対応）。
2^31 − 1を超える`rate`・`buffer`と、確保できないほど大きい`buffer`は`ValueError`
（`Audio.PCM: buffer is too large`）になります。

| メソッド | 効果 |
| --- | --- |
| `pcm.ready() -> Bool` | 音声デバイスが無ければ`false`: 何も鳴らないが、以下のメソッドは書かれたとおりに答える |
| `pcm.needed() -> Long` | いま受け取れるフレーム数: ブロックが1つ空けば`buffer`、2つとも埋まっている間は`0`。デバイスが無ければ常に`0` |
| `pcm.push(samples: Array) -> Long` | `samples`のフレームを保留中のブロックに入れる（各値は`-1.0..1.0`、範囲外はclamp）。モノラルは1フレーム1値、ステレオはL,Rの組を交互に並べる。受け取ったフレーム数を返す — ブロックがほぼ満杯なら`samples`にあるより少なくなるので、`needed()`より多く作った呼び出し側は残りを捨てずに次の呼び出しへ持ち越す。`Long`でも`Float`でもない要素は`TypeError` |
| `pcm.submit() -> Long` | 保留中のブロックをストリームに渡し、渡したフレーム数を返す。保留が無いか、ストリームがまだ次のブロックを受け取れないときは`0`。デバイスが無ければブロックを空にして`0` |
| `pcm.latency() -> Float` | `submit`からスピーカーまでの秒数: その前にある2ブロック分 |
| `pcm.play()` / `stop()` / `pause()` / `resume()` / `playing() -> Bool` | 再生の操作と状態 |
| `pcm.volume(v)` / `pcm.pitch(p)` / `pcm.pan(p)` | 上記の単位 |

```culebra
let pcm = Audio.PCM.new(44100, 1, 1024)
pcm.play()
mut phase = 0.0
Canvas.run(160, 160, fn () {
  while pcm.needed() > 0 {
    let block = iota(pcm.needed()).map(fn (_) {
      phase += 440.0 / 44100.0
      phase -= Math.floor(phase)
      phase < 0.5 ? 0.2 : -0.2
    })
    pcm.push(block)
    pcm.submit()
  }
  # … 描画 …
  true
})
```

60fpsでは、44.1kHzのストリームは描画1フレームあたり735フレーム分のサンプルを
必要とします。サンプルごとに呼ぶのでなく、ブロック全体をまとめて作って渡すことが、
スクリプトの1フレームの予算に収めるための要点になります。`PCM`はブラウザでは
鳴らず、音声デバイスの無いマシンと同じように答えます。

### 音を組み立てる部品

自分で音を作るプログラム（`Kauai`の楽器や、`PCM`のブロックを埋める
ループ）は、音を1サンプルずつ計算し、そのループに時間のほとんどを使います。ここに
挙げる関数は、そうした音を組み立てる部品です。どれもサンプル（1秒に`rate`個
並んだ数）の配列全体をネイティブで処理し、`Float`の配列を返します。返した配列は
`Audio.Sound.new(samples, rate)`で鳴らせます。

| 関数 | 効果 |
| --- | --- |
| `Audio.resonate(samples: Array, modes: Array, dry = 0.0, rate = 44100) -> Array` | ギターの胴が弦と一緒に鳴るように、`samples`を共鳴の集まりに通す。モード`{freq, width, gain}`はそれぞれ2極の共鳴器で、`freq` Hzで鳴り、極の幅は`width` Hz、ピークはおよそ`gain`になる。`samples`そのものを`dry`倍して足す。返す配列の長さは`samples`と同じ |
| `Audio.pluck(seconds, tunings: Array, strikes: Array = [], rate = 44100) -> Array` | `seconds`秒の、はじいた弦（Karplus-Strong）。チューニング`{at, freq, ring}`は、`at`秒から弦を`freq` Hzに合わせ、`ring`秒で60 dB減衰させる。最初のものは始めから効き、来る順に並べる。ストローク`{at, samples}`は、`at`秒から弦に足し込む。チューニングが変わっても弦は振動を続けるので、指のハンマリングや弦を止める動きになる。弦が返す音に直流成分は含まれない |
| `Audio.partials(seconds, freq: Array, spectrum: Array, gain: Array = [], noise = nil, rate = 44100) -> Array` | `seconds`秒の倍音でできた音。どんな変化の間も位相は途切れない。`freq`と`gain`はエンベロープ（`(at, value)`の列）、`spectrum`は`(at, amps)`の列で、k番目のampはfreqのk倍の倍音（`rate`の0.45倍を超えるものは除く）。`noise` `{low, high, seed, steady, pulsed}`は`low`から`high` Hzの帯域の雑音を足す。雑音は同じ`seed`（整数、省略すると`1`）なら同じになり、2つのエンベロープの音量で鳴る。`steady`はそのまま、`pulsed`は音の波が上がるのに合わせて脈打つ（リードを通る息のように） |
| `Audio.filter(samples: Array, kind: String, cutoff, q = 0.707, rate = 44100) -> Array` | `samples`を2次のフィルタに通す。`"low"`は`cutoff` Hzより低い音を、`"high"`は高い音を、`"band"`はその周りの音を通す（`"band"`の山は0 dB）。`cutoff`は数か、`(at, value)`のエンベロープで、フィルタを開いていくような動きも書ける。1サンプルごとに動かしても発散しない（ZavalishinとSimperの書く、台形積分の状態変数フィルタ）。`q`は共鳴の強さで、`0.707`が最も平らで、大きいほど`cutoff`のところに山ができる（`"band"`では、`cutoff`を帯域の幅で割ったもの）。答えの長さは`samples`と同じ |
| `Audio.envelope(samples: Array, gain: Array, rate = 44100) -> Array` | `samples`に、`(at, value)`のエンベロープ`gain`を掛ける。音をだんだん大きくする、形を付ける、止めるのに使う。答えの長さは`samples`と同じ |
| `Audio.mix(parts: Array, rate = 44100) -> Array` | `parts`を足し合わせる。それぞれはサンプルの配列か`{samples, at, gain}`で、`at`秒から（省略すると`0`）、`gain`倍（`1`）で足す。答えは、一番遅く終わるものの終わりまで |

3つの数を持つオブジェクトでないモードや、`Long`でも`Float`でもないサンプルは
`TypeError`になります。`freq`が0より大きく`rate`の半分より小さい範囲にない場合、
`width`が0以下の場合、`rate`が0以下の場合は`ValueError`になります。共鳴は打たれた後も鳴り続けるので、
最後のサンプルの先まで消えていく音を聞くには、`samples`の終わりに無音を足してください。

`pluck`の時刻は最も近いサンプルに置かれ、ちょうど中間なら`Math.round`と同じく偶数の
サンプルになります。そのため、自分でサンプルを数えるスクリプトとも一致します。終わりを越える
ストロークは、終わりで切られます。数を持つオブジェクトでないチューニングやストロークは
`TypeError`です。チューニングが無い、チューニングの順が逆、`at`や`seconds`が0未満、
`freq`が0より大きく`rate`の半分より小さい範囲にない、`ring`が0以下、のいずれも`ValueError`です。

`partials`は、それぞれの制御を点から次の点へ直線で動かし、最初の点より前は最初の値、最後の点より後は
最後の値を保ちます。同じ時刻の2点は段差になります。そのため楽器は、制御をサンプルごとでなく、1ミリ秒ほどの間隔と、
制御が折れる角と、跳ぶところの前後で計算すれば足ります。`(at, value)`の数の列でないエンベロープ、`(at, amps)`の列で
ないspectrum、オブジェクトでない`noise`は`TypeError`になります。次はどれも`ValueError`になります。freqやspectrumが無い。
freqが0以下。時刻が0未満か、順が逆。雑音の`low`と`high`が、0より大きく、この順に並び、`rate`の
半分より小さい、という条件を満たさない。seedが0以上2^31未満の整数でない。

`filter`と`envelope`も、エンベロープを`partials`と同じく点から次の点への直線で読みます。減衰のような曲線は、
点を細かく並べて表します（耳には10ミリ秒ごとで十分です）。次はどれも`ValueError`になります。`kind`が3つのどれでもない。
cutoffが0より大きく`rate`の半分より小さい、という条件を満たさない。`q`が0以下。cutoffが無い。時刻が0未満か、
順が逆。数（cutoffの場合）でも`(at, value)`の列でもないcutoffやgainは`TypeError`になります。`mix`の時刻は`pluck`と
同じく最も近いサンプルに置かれます。サンプルの配列でも`samples`を持つオブジェクトでもない要素は`TypeError`、
0未満の`at`は`ValueError`になります。

```culebra
let impulse = [1.0, ...repeat(44099, 0.0)]
let ping = Audio.resonate(impulse, [{freq: 440.0, width: 20.0, gain: 1.0}])
let loudest = |xs| xs.map(|s| Math.abs(s)).max()
println(ping.size())                                                     # => 44100
println(loudest(ping.slice(0, 441)) > 100 * loudest(ping.slice(43659, 44100)))  # => true

# A string plucked at G, and hammered on to A half a second in.
let shape = [0.0, 0.3, 0.6, 0.3, 0.0, -0.3, -0.6, -0.3]
let string = Audio.pluck(
  1.0,
  [{at: 0.0, freq: 196.0, ring: 2.0}, {at: 0.5, freq: 220.0, ring: 2.0}],
  [{at: 0.0, samples: shape}, {at: 0.5, samples: shape.map(|x| 0.2 * x)}],
)
println(string.size())                                                   # => 44100

# A tone that slides from A to E over its first tenth of a second, its upper
# partials fading in, with a little breath.
let tone = Audio.partials(
  0.5,
  [(0.0, 220.0), (0.1, 330.0)],
  [(0.0, [0.5]), (0.2, [0.5, 0.25, 0.12])],
  gain: [(0.0, 0.0), (0.02, 1.0), (0.45, 1.0), (0.5, 0.0)],
  noise: {low: 300.0, high: 2500.0, steady: [(0.0, 0.01)]},
)
println(tone.size())                                                     # => 22050

# The tone through a low-pass that opens over its first half, faded out over
# its last tenth of a second, and the string under it from 0.1 s on.
let opened = Audio.filter(tone, "low", [(0.0, 400.0), (0.25, 4000.0)], q: 2.0)
let faded = Audio.envelope(opened, [(0.4, 1.0), (0.5, 0.0)])
let both = Audio.mix([faded, {samples: string, at: 0.1, gain: 0.5}])
println(both.size())                                                     # => 48510
```

### 音を測る

ここに挙げる関数は、音を作るのではなく調べます。録音のサンプル、そこに含まれる
周波数、音の高さと倍音、別の速さで取り直したサンプル、音の大きさを返します。

| 関数 | 答え |
| --- | --- |
| `Audio.decode(data: String) -> Object` | 録音のバイト列（WAV、MP3、Ogg）を、そのままの形で返す。`{rate, channels}`の`rate`は録音された1秒あたりのサンプル数、`channels`はチャンネルごとのサンプル（-1.0〜1.0）の配列。録音されたときの精度のまま読む（24ビットのWAVは24ビットのまま） |
| `Audio.spectrum(samples: Array, size = 2048, hop = 512) -> Array` | 区間ごとの周波数の強さ。区間`t`は`t * hop`番目から`size`個のサンプル（終わりより先は0）に周期的なHann窓を掛けたもので、`frames[t][k]`はその`k`番目（`0`から`size / 2`まで）の大きさ。numpyの`rfft`と同じ尺度。`k`番目は`k * rate / size` Hzにあたる。区間の数は`ceil(samples.size() / hop)` |
| `Audio.stft(samples: Array, size = 2048, hop = 512) -> Object` | 同じ区間の値そのもの。`{re, im}`で、`re[t][k]`と`im[t][k]`は`k`番目の実部と虚部（numpyの`rfft`と同じ）。区間ごと・周波数ごとに手を加えて`istft`で音に戻すためのもの |
| `Audio.istft(re: Array, im: Array, size = 2048, hop = 512) -> Array` | `stft`の形の区間の値が表す音。区間ごとに逆変換し（numpyの`irfft`と同じく、0番目と最後の虚部は読まない）、もう一度窓を掛けて足し合わせ、そこでの窓の2乗の和で割る。音の区間の値からは元の音に戻る。長さは`(区間の数 - 1) * hop + size`で、どの窓も届かない所（先頭の1つ）は`0.0` |
| `Audio.pitch(samples: Array, low, high, rate = 44100) -> Object` | 10ミリ秒ごとの音の高さ。`low`から`high` Hzの間で探す（楽器のいちばん低い音と高い音に少し余裕を持たせた範囲。狭いほど1オクターブずれた読み違いが減る）。`{hz, clarity}`を返し、`hz[t]`は`t * 0.01`秒あたりのサンプルの高さ（Hz）で、高さが無ければ`nil`。`clarity[t]`はそこがどれだけ周期的かを`0.0`〜`1.0`で表す（YINが見つけた周期での正規化した差を1から引いたもの）。clarityが`0.7`未満なら`hz[t]`は`nil`で、無音のclarityは`0.0`。区間の数は`ceil(秒数 * 100)`で、各区間は`low`の周期が3つ入る最小の2のべき乗個のサンプルを読む（44100で200 Hzなら1024個）。区間ごとに候補（YINの周期、その2・3・4倍と2・3・4分の1、YINの他の谷）を挙げ、それぞれの1番目と素数番目の倍音がスペクトルにどれだけ合うかで採点し（SWIPE'の採点のしかた）、続いた区間の並びの中でpYINと同じように選ぶ。そのため弱い区間をまたいで伸ばした音は高さを保つ。選んだ候補は、最後に倍音の山の位置から細かく読み直す |
| `Audio.harmonics(samples: Array, f0: Array, count = 40, rate = 44100) -> Object` | 10ミリ秒ごとの音の高さに沿って`samples`の倍音を測り、倍音を除いた残りと一緒に返す（SMSが音を倍音と残りに分けるのと同じ分け方）。`{harmonics, rest}`を返す。`f0[t]`は`t * 0.01`秒あたりの高さ（Hz）で、高さが無ければ`nil`（`Audio.pitch`の`hz`と同じ形）。`harmonics[t]`は、`f0[t]`が`nil`なら`nil`、それ以外は`count`個の振幅で、k番目は高さのk倍にある倍音の山の高さ（`Audio.partials`が受け取るのと同じ尺度。速さの0.45倍を超える倍音は`0.0`）。`rest`は`samples`から倍音を除いたもので、長さは同じ。区間`t`は、その高さの周期の整数倍の長さのHann窓（20ミリ秒に収まるだけの周期、ただし2周期以上。55 Hzなら36ミリ秒）を通して読むので、どの高さでも倍音が別の倍音に混ざらない。窓の中では、高さが隣の区間の中心で隣の高さに着くまで直線で動き、その先は隣の高さを保つとみなすので、ビブラートやスラーでも倍音が残りにほとんど漏れない。倍音は、区間の中心から次の区間の中心へなだらかに移しながら組み直す（最後の区間の倍音は、その中心より後ろでも保つ）。区間の数は`f0`と同じ |
| `Audio.resample(samples: Array, from, to) -> Array` | 1秒に`from`個取った`samples`を、1秒に`to`個取ったものに直す。数は`ceil(n * to / from)`。帯域を制限する（窓を掛けたsinc、零点64個分）ので、低いほうの速さの半分より上の音は折り返さない。速さが同じなら同じサンプルを返す |
| `Audio.loudness(samples: Array, rate = 44100) -> Float?` | `samples`の最も大きいところの音量（LUFS）。K特性を掛けた400ミリ秒のうち最も大きいもの（ITU-R BS.1770のmomentary loudness）で、Kauaiが楽器の音量をそろえるのと同じ物差し。無音なら`nil` |
| `Audio.integrated_loudness(samples: Array, rate = 44100) -> Float?` | `samples`全体の音量（LUFS）。K特性を掛けた400ミリ秒の区間を100ミリ秒ずつずらして取り、-70 LUFSに満たない区間と、残りの平均より10 LU以上小さい区間を除いて、残りの平均を取る（ITU-R BS.1770のintegrated loudness、EBU R128の番組の音量と同じ）。曲の一部の静かな端や途切れは数に入らない。400ミリ秒より短い音は1つの区間として測る。無音なら`nil` |

次の場合は`ValueError`になります。録音でないバイト列。2から2^24までの2のべき乗でない`size`。1より小さい`hop`。
1以上2^31未満でない速さ。20 Hz未満か`high`以上の`low`。速さの半分以上の`high`。
`f0`の中の、`nil`でも20 Hz以上で速さの半分未満でもない高さ。1から2^16まででない`count`。
`istft`に渡した区間で、値が`size / 2 + 1`個でないもの。`re`と`im`で区間の数が違うとき。
`f0`に数と`nil`以外が入っていれば`TypeError`、数の配列でない区間も`TypeError`です。ブラウザでは`decode`は`ValueError`に
なります（ページは音を鳴らすためにしか復号しないためです）。残りはネイティブと同じく動きます。

```culebra
# A second of A at 48000, as a recording would hand it over.
let a = iota(48000).map(|i| 0.5 * Math.sin(2.0 * Math.pi * 440.0 * i / 48000))
let made = Audio.decode(Audio.Sound(a, rate: 48000).data())
println(made.rate)                                                       # => 48000
println(made.channels.size())                                            # => 1

let xs = Audio.resample(made.channels[0], 48000, 44100)
println(xs.size())                                                       # => 44100

# The strongest bin of the middle frame, and the frequency it stands for.
let frames = Audio.spectrum(xs, size: 4096, hop: 1024)
let mid = frames[frames.size() / 2]
let peak = mid.index_of(mid.max())
println(Math.round(peak * 44100 / 4096))                                 # => 441
println(Math.round(Audio.loudness(xs)))                                  # => -10

# Its pitch every 10 ms, searched from 200 to 1400 Hz.
let p = Audio.pitch(xs, low: 200, high: 1400)
println(p.hz.size())                                                     # => 100
println(Math.round(p.hz[50]))                                            # => 440
println(p.clarity[50] > 0.99)                                            # => true

# Its harmonics along that pitch: the sine's own at its amplitude and no
# other, and next to nothing left without it.
let h = Audio.harmonics(xs, p.hz, count: 3)
println(h.harmonics[50].map(|a| Math.round(a * 100) / 100.0))           # => [0.5, 0.0, 0.0]
println(h.rest.slice(4410, 39690).all(|v| Math.abs(v) < 0.001))         # => true

# The second again at half the amplitude: as loud at its loudest, and over
# the whole the mean of a power and its quarter, 2 dB down.
let both = xs + xs.map(|v| v / 2)
println(Math.round(Audio.loudness(both)))                                # => -10
println(Math.round(Audio.integrated_loudness(both)))                     # => -12
```

### グラフ

上の関数は、鳴らす前に音を全部計算します。`Audio.Graph`は部品をつないでおき、
鳴っている間にruntimeが音声スレッドでブロックごとに計算します。そのため、音は
どれだけ長くてもすぐに鳴り始め、鳴っている間に値を変えると、デバイスのバッファ
の分だけ遅れて聞こえます。部品は上の関数と同じもので、サンプルまで同じ音になります。
`render(seconds)`は`play()`が鳴らす音を返します。

グラフの下のメソッドは、それぞれ部品を1つ足し、それを`AudioGraphPart`として返します。
部品は、渡された部品を足し合わせたものを受け取ります。グラフが鳴らす部品は
`output(part)`で決め、`output(left, right)`でステレオにします。グラフは、グラフ自身とその部品・値への最後の参照が
なくなったときに止まり、解放されます。

| 関数・メソッド | 効果 |
| --- | --- |
| `Audio.Graph.new(rate = 44100)` | 空のグラフ |
| `g.wave(kind = "sine", freq = 440.0, feedback = 0.0, phase = 0.0)` | `freq` Hzの-1から1の波で、`phase`ラジアン進めた位置で鳴る。`"sine"`、`"saw"`、`"square"`（この2つは段差をなめらかにして、`rate`の半分より上からの折り返しを抑えてある）、`"triangle"`。自分の直近2サンプルの平均に`feedback`を掛けたものも位相を動かす。sineなら、`phase`に部品をつなぐとDX7のFMになり、間に置く`gain`が変調の深さ（index）になる |
| `g.noise(seed = 1)` | -1から1の白色雑音。同じ`seed`なら同じになる |
| `g.filter(kind, input, cutoff = 1000.0, q = 0.707)` | `input`を`Audio.filter`と同じフィルタに通す |
| `g.gain(input, gain = 1.0)` | `input`を`gain`倍する。`gain`は0をまたいでもよい。`gain`に遅い波をつなぐとトレモロになる |
| `g.mix(inputs: Array, gain = 1.0)` | `inputs`を足し合わせて`gain`倍する |
| `g.resonate(input, modes: Array, dry = 0.0)` | `input`を`Audio.resonate`と同じ共鳴の集まりに通す |
| `g.pluck(input, freq = 220.0, ring = 2.0)` | `Audio.pluck`と同じ弦。`input`をストロークと同じように弦に足し込む。弦はチューニングが動いても鳴り続けるので、指で弦を押し上げたのと同じになる。`freq`に遅い波をつなぐとビブラートになる |
| `g.delay(input = nil, time = 0.0)` | `time`秒前の`input`。2つのサンプルの間は直線で読む（始まりより前は無音）。`time`に遅い波をつなぐとコーラスになる。`input`は省いて後から`connect`してもよい。ループはこうして作る（下記） |
| `g.drive(input, gain = 1.0)` | `input`を`gain`倍してtanhに通したもの。オーバードライブが大きな信号を曲げるのと同じで、小さいうちはほぼそのまま、大きいほど丸められ、±1は超えない。各サンプルは、1つ前のサンプルからの直線の上でtanhを平均した値にする（1次の原始関数によるエイリアシング低減）。これで、曲げて足された成分のうち`rate`の半分を超えるものがほとんど折り返さず、その代わり半サンプル遅れる |
| `g.limit(input, ceiling = 0.9, release = 0.2)` | `ceiling`以下に収めた`input`。出力段が音の割れを防ぐのと同じで、超えそうなサンプルでその分だけ音量を下げ、`release`秒で1までの残りが1/eになる速さで指数的に1へ戻す。先読みしないので遅れは足さない |
| `g.impulse(freq = 1.0, phase = 0.0)` | `freq` Hzの周期ごとに、最初のサンプルだけ1、ほかは0。`phase`（0以上1未満）は、始まりの時点で過ぎている周期の割合で、0なら最初のサンプルで1になる。`freq`が0なら、`phase`が0のときに始まりで1回だけ（ほかは鳴らない） |
| `g.dust(density = 1.0, seed = 1)` | ランダムなサンプルに出る、1秒あたり平均`density`個のインパルス。大きさは0から1。同じ`seed`なら同じになる |
| `g.lfnoise(kind = "step", freq = 1.0, seed = 1)` | 1秒に`freq`回、-1から1の新しい数を選ぶ。`"step"`は次まで保ち、`"linear"`は次へ直線で、`"cubic"`は前後4つを通る曲線で進む（数は引いた値の0.8倍で、±1を超えない）。`freq`を動かすとすぐに効く。同じ`seed`なら同じになる |
| `g.lag(input, time = 0.1)` | `input`を1極のフィルタでなめらかに追わせる。段差の60 dBを`time`秒で詰め、`input`の最初のサンプルから始まる（0からではない）。跳ぶコントロールをなめらかにする。`time`が0なら`input`のまま |
| `g.decay(input, time = 1.0)` | `input`に、1サンプル前の出力の、`time`秒で60 dB下がる分を足す（0から始まる）。インパルスを入れると、減衰して鳴り終わる。2つの差を取ると、立ち上がりのあるエンベロープになる |
| `g.abs(input)` | `input`の大きさ |
| `g.clip(input, lo = -1.0, hi = 1.0)` | `lo`から`hi`の間に収めた`input` |
| `g.exp(input)` | eの`input`乗 |
| `g.log(input)` | `input`の自然対数。1e-12より小さいところ（0以下も含む）は1e-12とみなすので、無限大やNaNは出ない |
| `g.divide(input, by = 1.0)` | `input`を`by`で割ったもの。それが有限の数でないところ（`by`が0か、商があふれるほど0に近いところ）は0なので、無限大やNaNは出ない |
| `g.above(input, than = 0.0)` / `g.below(input, than = 0.0)` | `input`が`than`より大きい（小さい）ところで1、そうでないところで0 |
| `g.select(input, a = 1.0, b = 0.0)` | `input`が0より大きいところで`a`、そうでないところで`b` |
| `g.round(input, step)` | `input`を、`step`（0より大きい数）の倍数のうち最も近いものに丸める（半分は切り上げ。`floor(x / step + 0.5) * step`） |
| `g.latch(input, trigger = 0.0)` | `trigger`が0以下から正に変わった最後のサンプルの`input`を、次にそうなるまで保つ（サンプル＆ホールド）。最初に変わるまでは0。最初のサンプルで`trigger`が正なら、そのサンプルを取る。取るサンプルではその場の入力を返すので、これを通るループにも遅延が要る。`trigger`は値（下記）なので、つないだ部品がトリガーになる（`g.impulse(4000.0).connect(l.trigger)`） |
| `g.room(input, size = 0.5, damp = 0.5, side = 0)` | 部屋の片側（Freeverb。減衰つきの櫛形フィルタ8本と全域通過4本）。`input`の響きだけを返す。`side`は0が左、1が右で、右は遅延が23サンプル長いので、同じ入力の左右が別々に響く。遅延の長さはグラフのレートに比例する。`size`（0から1）は響きの長さ（60 dBまで、0で約0.7秒、0.5で1.5秒、1で12秒）、`damp`（0から1）は高い音が消える速さ。鳴っている間はずっと計算する |
| `g.input(bus, channel = 0)` | `bus`（`Audio.Bus`）に鳴らしたグラフの和の、`channel`のチャンネル。ストリームの同じ区間を読む（下記） |
| `part.connect(target) -> target` | `part`の出力を`target`に足す。`target`が部品ならその入力に（音源、つまりwave、noise、impulse、dust、lfnoise、inputは入力を取らない）、値（下記）ならその値に足す。どの部品からでもつなげるが、ループは遅延を通らなければならない（下記） |
| `g.output(left, right = nil)` | グラフが鳴らす部品（決めるまでは無音）。`right`を渡すと左右それぞれの部品で、グラフはステレオになる。出力が1つのグラフは、それを左右の両方で鳴らす |
| `g.render(seconds, channels = 1) -> Array` | グラフの最初の`seconds`秒を、始まりから今計算する。`channels: 2`なら、サンプルの配列の組`[左, 右]`（出力が1つのグラフは両方に同じもの）。ステレオのグラフはこの形でだけ描ける（1なら`ValueError`） |
| `g.play(to = nil)` | グラフを始まりから鳴らす（鳴っていれば始まりからやり直す）。デバイスへ、または`to`（`Audio.Bus`）へ |
| `g.stop()` | 止める |
| `g.now() -> Float` | 今行った変更が、グラフの時計のどこに入るか。鳴っていなければ`0.0` |

部品の中で動かせるものを値と呼びます。波の`freq`、`feedback`、`phase`、フィルタの`cutoff`、
gainの`gain`、弦の`freq`と`ring`、遅延の`time`、driveの`gain`、impulseとlfnoiseの`freq`、
dustの`density`、roomの`size`と`damp`、latchの`trigger`、divideの`by`、aboveとbelowの`than`、
selectの`a`と`b`が、それぞれ部品のフィールドになっています。
値は、予約した値に、つないだ部品の出力の和をサンプルごとに足したものです。Web Audioの`AudioParam`と同じです。
`lfo.connect(w.freq)`はlfoを波のfreqにHzとして足し、`lfo.connect(d.time)`は遅延のtimeに秒として足します。
つないだ部品が動かした値は、部品が壊れない範囲に収めます。波とimpulseとlfnoiseのfreqとcutoffは0から`rate`の半分、
dustのdensityは0から`rate`、弦のfreqは20 Hzから`rate`の半分、遅延のtimeとroomのsizeとdampは0から1、feedbackとringとdriveのgainは0以上です。
予約した値は最初の変更まで部品を作ったときの値のままで、変更はグラフの時計（始まりからの秒）の上に予約します。

| メソッド | 効果 |
| --- | --- |
| `value.set(at, v)` | `at`から値を`v`にする |
| `value.ramp(at, v)` | 1つ前の変更（無ければ始まり）から直線で動かし、`at`で`v`にする |
| `value.cancel(at)` | `at`より後の予約を取り消し、`at`の時点の値を保つ。直線で動いている途中なら、`at`までその直線のまま動く |

どれも値を返すので、変更はつなげて書けます。予約する順番は自由で、それぞれの
時刻に効きます。`cancel`は、鍵盤を離すときのように前もって分からないことに使います。
押している間のために予約した変更を取り消し、そこからの変更は保った値から始まります。
鳴っているグラフで過ぎた時刻を`cancel`すると、グラフの今の時刻で取り消します。もう聞こえた
部分は変わりません。グラフは予約をすべて覚えていて、`render`するときも鳴らすときも
始まりから計算します。鳴っている間の予約は鳴っているグラフにも届き、過ぎた時刻の
予約はすぐに効きます。鳴っているグラフのつなぎ方は`play()`の時点のままで、鳴っている
間に足した部品やつないだ部品、`output`の変更は、その部品の値の予約も含めて、次の`play()`から
聞こえます。予約は、その時刻と同じかそれより後の最初のサンプルから効きます。
これは`Audio.filter`や`Audio.envelope`のエンベロープの点と同じ扱いです。`Audio.pluck`は
チューニングを最も近いサンプルに置くので、2つのサンプルの間の時刻で調律を変えた
弦は、グラフでは1サンプル遅れて変わることがあります。Web Audioの`setValueAtTime`、
`linearRampToValueAtTime`、`cancelAndHoldAtTime`にあたるので、曲の音符は`Kauai`がしているように
前もって予約できます。

どの部品からでも、後に作った部品からでもつなげるので、グラフは自分に戻せます。エコー、コムフィルタ、遅延でできた弦などです。
ループは、それより前に入った音だけを答える遅延を通らなければなりません。遅延を通らないループを閉じる線（遅延が
自分の答えを自分の`time`につなぐ線も、答えるのに`time`が要るので同じです）は、つないだ場所で`ValueError`になり、
何もつながりません。ループの中の遅延は、早くても1サンプル前の音を答え、数でない値や無限大、聞こえないほど小さい状態は
取り込まずに0にします（どの部品の状態もそうです）。そのため、ループは鳴り続けます。ループは1サンプルずつ、
それ以外のグラフは1ブロックずつ計算しますが、その違いは聞こえません。

```culebra
# エコー: クリック（最初の1サンプルだけ1）に、自分の和を100サンプル遅らせて半分にして戻す。
# エコーは1つ前の半分の大きさで続く。
let g = Audio.Graph.new(rate: 1000)
let click = g.gain(g.wave("square", freq: 0.0), 0.0)
click.gain.set(0.0, 1.0).set(0.0005, 0.0)
let both = g.mix([click])
let line = g.delay(both, 0.1)
g.gain(line, 0.5).connect(both)
g.output(both)
let heard = g.render(0.3)
println([heard[0], heard[100], heard[200]])  # => [1.0, 0.5, 0.25]
```

次はどれも`ValueError`になります。名前の挙がっていない種類。別のグラフの部品。
範囲外の値（波のfreqが0未満か`rate`の半分以上、feedbackが0未満か有限の数でない、
cutoffが0以下か`rate`の半分以上、
gainが有限の数でない、弦のfreqが20 Hz未満か`rate`の半分以上、ringが0以下、遅延のtimeが0未満か1より大きい、driveのgainが0未満か有限の数でない、
impulseやlfnoiseのfreqが0未満か`rate`の半分以上、dustのdensityが0未満か`rate`より大きい）。
有限の数でない波のphase。0以上1未満でないimpulseのphase。0未満か有限の数でないlagやdecayのtime。
`lo`が`hi`より大きいか、どちらかが有限の数でないclip。0以上2^31未満の整数でないseed。0未満の時刻。0以下の`q`。`Audio.resonate`が受け付けないモード。
遅延を通らないループと、音源へのつなぎ。グラフの部品でない入力、部品でも値でもない
つなぎ先、3つの数を持つオブジェクトでないモードは`TypeError`です。グラフは`rate`が44100のときだけ鳴らせ、
同時に鳴らせるのは64個まで（超えると`ValueError`）です。デバイスが無いときは何も
鳴らず、`now()`は`play()`からの時間を返します。ブラウザでは、グラフはページの
同じミキサーで鳴ります。

```culebra
# A saw through a low-pass that closes over its first 0.3 s, faded in and out.
let g = Audio.Graph.new()
let lp = g.filter("low", g.wave("saw", freq: 110.0), cutoff: 3000.0, q: 2.0)
let amp = g.gain(lp, 0.0)
g.output(amp)
lp.cutoff.ramp(0.3, 500.0)
amp.gain.ramp(0.01, 0.5).ramp(0.4, 0.4).ramp(0.5, 0.0)
let sound = g.render(0.5)
println(sound.size())  # => 22050
g.play()

# The saw alone, through Audio.filter: the same samples.
let saw = Audio.Graph.new()
saw.output(saw.wave("saw", freq: 110.0))
let swept = Audio.filter(saw.render(0.5), "low", [(0.0, 3000.0), (0.3, 500.0)], q: 2.0)
let faded = Audio.envelope(swept, [(0.0, 0.0), (0.01, 0.5), (0.4, 0.4), (0.5, 0.0)])
println(iota(22050).all(|i| Math.abs(sound[i] - faded[i]) < 1e-9))  # => true

# Two sines, the first moving the second's phase: FM. The gain between them
# is the index, in radians, and the first one feeds itself a little.
let fm = Audio.Graph.new()
let op1 = fm.wave("sine", freq: 220.0, feedback: 0.5)
let index = fm.gain(op1, 2.0)
let op2 = fm.wave("sine", freq: 220.0)
index.connect(op2.phase)
fm.output(fm.gain(op2, 0.5))
println(fm.render(0.1).size())  # => 4410

# A chorus: three copies of a saw, each delayed 15 ms give or take 3 ms by a
# slow sine of its own, the three sines a third of a turn apart.
let ch = Audio.Graph.new()
let saw2 = ch.wave("saw", freq: 220.0)
let copies = iota(3).map(fn (k) {
  let lfo = ch.gain(ch.wave("sine", freq: 0.6, phase: 2.0 * Math.pi * k / 3.0), 0.003)
  let copy = ch.delay(saw2, 0.015)
  lfo.connect(copy.time)
  copy
})
ch.output(ch.mix([saw2, ...copies], gain: 0.25))
println(ch.render(0.1).size())  # => 4410
```

`Audio.Bus(channels = 2)`（1か2）は、鳴っているグラフどうしをつなぎます。
`g.play(to: bus)`はグラフをデバイスではなくバスへ鳴らし、別のグラフの入力の部品
`h.input(bus, channel = 0)`がそれを読みます。ミキサーは、バスへ鳴らすグラフを、
それを読むグラフより先に計算するので、読む側は、書いた側が鳴らしたストリームの
同じ区間を、遅れなく聞きます（バッファの区切りによらない）。どのグラフも鳴らして
いないバスは無音です。出力が1つのグラフは2チャンネルのバスの両方へ鳴り、
ステレオのグラフを1チャンネルのバスへ鳴らすと`ValueError`です。互いのバスへ
ループして鳴るグラフ（自分の鳴らしたものを巡り巡って読むグラフ）は、ループを閉じる
`play`が拒み（`ValueError`）、その`play`は何も変えません。バスを読むグラフは、
鳴らしてはじめて聞こえるもので、`render`は`ValueError`です。バスへ鳴らすグラフも、
同時に鳴らせる64個に数えます。バスは、それを読むグラフか、それへ鳴らすグラフが
ある間は残ります。`bus.channels`はチャンネル数です。

```culebra
# バスへ鳴らすのこぎり波と、それを読んで部屋に置くグラフ。
let bus = Audio.Bus(1)
let src = Audio.Graph.new()
src.output(src.gain(src.wave("saw", freq: 110.0), 0.2))
let hall = Audio.Graph.new()
let dry = hall.input(bus)
hall.output(hall.mix([dry, hall.room(dry, side: 0)]), hall.mix([dry, hall.room(dry, side: 1)]))
src.play(to: bus)
hall.play()
hall.stop()
src.stop()
```

### Capture

`Audio.Capture`はマイクで、`PCM`と対になる入力側です。ランタイムが直近1秒分を保持する
リングに録音し、スクリプトがブロック単位で取り出します。出力デバイスもウィンドウも
必要としません。`Audio.Capture.new(rate = 44100, channels = 1)`は既定の入力を
`rate` Hz、1または2チャンネルで開きます（`rate`は要求で、プラットフォームが
リサンプルして満たします）。`rate`と`channels`の扱いは`PCM`と同じで、1未満の`rate`は1になり、2^31 − 1を
超える`rate`は`ValueError`（`Audio.Capture: rate is too large`）になります。作った直後は停止していて、
`start()`から録音が始まります。スクリプトが間に合わず読まなかったフレームは、
新しい側から捨てられます。

マイクの無いマシンや、プログラムに使わせないマシン（macOSとWindowsでは
OSがユーザーに許可を求めます）もあります。どちらもエラーではありません。`ready()`は`false`で、
何も届かず、最初の試行が警告を1度だけ表示します。`CULEBRA_AUDIO`を`off`か`0`にした
実行と、まだキャプチャを持たないブラウザでも同じです。

| 関数 / メソッド | 効果 |
| --- | --- |
| `Audio.capture_available() -> Bool` | プラットフォームが入力デバイスを報告するか（`CULEBRA_AUDIO`が`off`なら`false`） |
| `mic.ready() -> Bool` | 入力デバイスを開けなければ`false`: 以下のメソッドは書かれたとおりに答える |
| `mic.start()` / `stop()` / `running() -> Bool` | 録音の操作と状態。`stop()`はリングに入っているぶんを残す |
| `mic.waiting() -> Long` | リングにあって読めるフレーム数 |
| `mic.read(frames = nil) -> Array` | リングから最大`frames`フレームを取り出す（省略時は待っているぶん全部）。値は`-1.0..1.0`の`Float`で、ステレオはL,Rを交互に並べるので最大`frames * channels`個。何も待っていなければ空。`Long`でない`frames`は`TypeError` |

```culebra
# doctest: skip
let mic = Audio.Capture.new(44100)
mic.start()
loop {
  let block = mic.read()
  if !block.empty() {
    let peak = block.map(|x| Math.abs(x)).max()
    println("#".repeat(Math.round(peak * 60)))
  }
  Time.sleep(0.02)
}
```

## 41. `MIDI`

MIDIコントローラ（鍵盤、ウインドコントローラ、パッドなど）からの入力と、それへの出力です。
入力は演奏に合わせて音を鳴らすプログラムのため、出力はデバイスの設定を変えるときなどのための
ものです。入力を開くと、届いたメッセージは読まれるまで、届いた順に、届いた時刻とともに待ちます。
`MIDI`は`Audio`のネイティブのバックエンドの上で動きます。macOSはCoreMIDI、WindowsはWinMM、
LinuxはALSAのシーケンサで、LinuxではALSAを最初に必要になったときに読み込みます。ブラウザでは
ページのWeb MIDI（Chrome、Edge、Firefox）を使います。プログラムが最初にポートを求めたときに
許可を求め、答えが出るまで待ちます（初回はブラウザが利用者に確認します。sysexを受ける入力を開くときと、
sysexを送るときはもう一度確認し、ブラウザが許さないsysexの`send`は`ValueError`です）。メッセージは、`wait`か`Time.sleep`で待っている間に届きます。デバイスが
無いとき、`CULEBRA_AUDIO`が`off`のとき、Web MIDIの無いブラウザ（Safari）やJSPIの無いブラウザでは、
`MIDI.inputs()`も`MIDI.outputs()`も`[]`です。

| 関数・メソッド | 効果 |
| --- | --- |
| `MIDI.inputs() -> Array` | ある入力の一覧。それぞれ`{id, name}`。`id`はデバイスがつながっている間は変わらない |
| `MIDI.Input.new(id, sysex: false)` | 入力`id`を開く。そのidの入力が無ければ、ある入力の名前を挙げて`ValueError`。`sysex: true`ならSysExも1つのメッセージとして届く |
| `input.read() -> Array` | 前に読んでから届いたメッセージを、届いた順にすべて。無ければ`[]` |
| `input.wait(seconds = nil) -> Bool` | メッセージが届くまで、最長`seconds`秒（省くといつまでも）待つ。届いたかどうか |
| `input.messages()` | 届いたメッセージを1つずつ、次が届くのを待ちながら返す。`for`で回すと演奏になる |
| `input.control(cc, channel = 0) -> Float` | それまでに読んだメッセージが決めた、コントローラ`cc`の値。`0.0`〜`1.0`。コントローラが14ビットで送れば14ビット（0〜31番と32〜63番の組。ウインドコントローラの息など）、そうでなければ7ビット |
| `input.dropped() -> Long` | 読むより速く届いたために捨てたメッセージの数（待てるのは最大4096個）と、途中で切れたSysExや64KiBより長いSysExの数 |
| `MIDI.outputs() -> Array` | ある出力の一覧。それぞれ`{id, name}`。デバイスの出力には、入力とは別の`id`がある |
| `MIDI.Output.new(id)` | 出力`id`を開く。そのidの出力が無ければ、ある出力の名前を挙げて`ValueError` |
| `out.send(bytes: Array)` | `bytes`（0〜255の`Long`）を送る。チャンネルメッセージとSysExを、それぞれ欠けずに続けて並べたもの（ランニングステータスは使わない）。バイトでない要素があれば`TypeError`。それ以外の並びは、どこがおかしいかを挙げて`ValueError`で、そのときは何も送らない |

メッセージは、`kind`、`channel`（0〜15）、`at`（届いた時刻。`Time.monotonic()`と同じ時計）、
届いたままの`bytes`を持つオブジェクトです。種類ごとに次のフィールドも持ちます。

| `kind` | フィールド |
| --- | --- |
| `"note_on"` | `note`（0〜127。60が真ん中のド）、`velocity`（`0.0`〜`1.0`。High Resolution Velocity Prefix（CC88）があれば14ビット） |
| `"note_off"` | `note`、`velocity`。ベロシティ0のノートオンは、MIDI 1.0の決まりどおりノートオフ |
| `"cc"` | `cc`、`value`（`0.0`〜`1.0`） |
| `"bend"` | `bend`。`-1.0`〜`1.0`で、何もしていないとき`0.0` |
| `"pressure"` | `value`。チャンネルのプレッシャー（アフタータッチ） |
| `"poly_pressure"` | `note`、`value` |
| `"program"` | `program`。0〜127 |
| `"sysex"` | （`sysex: true`で開いた入力だけ）`bytes`。240（F0）から247（F7）までのSysEx全体。`channel`は無い |

システムメッセージは渡しません。SysExも、入力が頼んだときだけ渡します。一緒に届いたメッセージは、
その順番のままです。ウインドコントローラでレガートに吹くと、新しい音のノートオン、古い音の
ノートオフの順に届きます。SysExは、いくつに分かれて届いても1つにまとめて渡し、時刻は最初の
断片が届いた時刻です。

```culebra
println(MIDI.inputs() is Array)  # => true
```

```culebra
# doctest: skip — MIDIデバイスが必要
let port = MIDI.inputs().find(|p| p.name.contains("EWI"))
let ewi = MIDI.Input.new(port.id)
for m in ewi.messages() {
  cond {
    m.kind == "note_on" => println("on {m.note} at {m.velocity}, breath {ewi.control(2)}"),
    m.kind == "note_off" => println("off {m.note}"),
    _ => {},
  }
}
```

デバイスの設定を、それを頼むSysExで読み（ここではAkai EWI USBの設定の最初のまとまり）、
チャンネルメッセージで変える例です。

```culebra
# doctest: skip — MIDIデバイスが必要
let named = |ps| ps.find(|p| p.name.contains("EWI"))
let ewi = MIDI.Input.new(named(MIDI.inputs()).id, sysex: true)
let out = MIDI.Output.new(named(MIDI.outputs()).id)
out.send([0xF0, 0x47, 0x7F, 0x6D, 0x40, 0x00, 0x00, 0xF7])
while ewi.wait(1.0) {
  for m in ewi.read() {
    println(m.bytes) if m.kind == "sysex"
  }
}
out.send([0xB0, 0x63, 0x02, 0xB0, 0x62, 0x01, 0xB0, 0x06, 0x01])  # NRPN 2/1 = 1
```

## 42. `Dir`

**読み出し専用のファイルの集まり**を、どこにあっても同じ読み方で扱います。
ディスク上のディレクトリでも、メモリ上のファイルでも、実行ファイルに焼き込んだ
アセットでも、ZIPアーカイブのエントリでもかまいません。`Dir`を相手に書いた関数は、どれに対しても動きます。

```culebra
let d = Dir.memory({'readme.md': '# hi', 'img/logo.png': 'PNG', 'img/bg.png': 'PNG'})
inspect(d.files())            # => ['img/bg.png', 'img/logo.png', 'readme.md']
inspect(d.read('readme.md'))  # => '# hi'
inspect(d.list_dir('img'))    # => ['bg.png', 'logo.png']
inspect(d.glob('**/*.png'))   # => ['img/bg.png', 'img/logo.png']
inspect(d.is_dir('img'))      # => true
```

### 作り方

| 作る関数 | 対象 |
| --- | --- |
| `Dir.disk(path: String \| Path) -> Dir` | ディスク上のディレクトリ`path`。その都度ディスクから読む。ディレクトリでなければ`IOError` |
| `Dir.memory(files: Object) -> Dir` | `files`のファイル。キーは1ファイルにつき1つ（`"sub/name.txt"`）、値は中身（`String`、バイナリセーフ） |
| `Dir.embedded(name: String) -> Dir` | 呼んだファイルの隣のディレクトリ`name`。`culebra build`が実行ファイルに焼き込む（[後述](#埋め込みアセット)） |
| `Dir.zip(path: String \| Path = nil, *, bytes: String = nil) -> Dir` | ZIPアーカイブのエントリ。ファイル`path`にあるもの、または`bytes`が持つもので、どちらか1つを渡す（[後述](#zipアーカイブ)） |

`Dir.memory`に渡すObjectは平らにします。サブディレクトリのファイルは`/`を含む
キーで書き、Objectを入れ子にはしません。入れ子のObjectや`String`でない値は
`TypeError`です。ディレクトリの外を指すキー（`../x`、`/x`）、同じファイルを
指す2つのキー（`a/b`と`a//b`）、ファイルでありディレクトリでもあるもの
（`a`と`a/b`）は`ValueError`です。キーは作るときに正規化されます。

`type_of`は種類を名乗ります（`DiskDir`、`MemoryDir`、`EmbedDir`、`ZipArchive`）。どれでも
受け取る引数には`Dir`と注釈します。

### 読み方

どの`Dir`も同じ10のメソッドに答えます:

| メソッド | 返り値 | |
| --- | --- | --- |
| `d.read(path)` | `String` | ファイルのバイト列 |
| `d.list_dir(path)` | `Array<String>` | ディレクトリ`path`の直下にある名前（パスなし）、ソート済み |
| `d.exists(path)` | `Bool` | `path`がファイルかディレクトリか |
| `d.is_file(path)` | `Bool` | |
| `d.is_dir(path)` | `Bool` | |
| `d.size(path)` | `Long` | ファイルのバイト数 |
| `d.read_at(path, at, size)` | `String` | ファイルの`at`バイト目から`size`バイト。残りは読まない |
| `d.files()` | `Array<String>` | すべてのファイルのパス、ソート済み |
| `d.glob(pattern)` | `Array<String>` | パスが`pattern`に合うファイル、ソート済み |
| `d.copy_to(dest)` | `Nil` | すべてのファイルをディスク上のディレクトリ`dest`の下に書き出す |

パスは`Dir`の根からの相対で、区切りは`/`です。`""`と`"."`は根そのものを
指します。`.`と空の区切りは取り除かれるので、`./a`、`a//b`、`a/./b`、末尾の`/`は
`a`や`a/b`と同じものを指します。`/`か`\`で始まるパスと、`..`で上に出るパスは
「無い」ものとして扱います。`exists`は`false`を返し、`read`は他の無いファイルと
同じ`IOError`を投げるので、`Dir`の外が読まれることはありません。`Dir.disk`は
シンボリックリンクを根の内側を指す限り辿り、外を指す（またはどこも指さない）
リンクも「無い」ものとして扱います。`files()`は元に戻るリンクを1回だけ歩きます。
`Dir.embedded`は、ソースから実行しても`culebra build`が焼き込むものと同じ中身です。
ディレクトリの下の通常ファイルだけを持ち、シンボリックリンクは含まず、
ディレクトリはその下にファイルがあるときだけ存在します。それ以外の名前は
書いたとおりに扱います。`foo..txt`は普通のファイル名で、`\`は区切りではありません。
一覧はバイト順にソートします。名前の比較は、`Dir.memory`・`Dir.zip`・焼き込んだ
`Dir.embedded`では書いたとおりです。`Dir.disk`と、ソースから実行した`Dir.embedded`は
OSに従います（macOSとWindowsの既定では大文字小文字を区別しません）。

ファイルでないパスへの`read`、`read_at`、`size`、ディレクトリでないパスへの`list_dir`は
`IOError`です。文面はどの種類の`Dir`でも同じです:

```culebra
let d = Dir.memory({'a.txt': 'alpha', 'img/x.png': 'x'})
println(try { d.read('b.txt') } catch e { e.message })      # => Dir.read: no such file 'b.txt'
println(try { d.read('img') } catch e { e.message })        # => Dir.read: 'img' is a directory
println(try { d.list_dir('a.txt') } catch e { e.message })  # => Dir.list_dir: 'a.txt' is a file
inspect(d.exists('../a.txt'))                               # => false
```

`read_at(path, at, size)`はファイルの一部、`at`バイト目から`size`バイトを読みます。
ディスク上のディレクトリと埋め込んだディレクトリはそのバイトだけを読むので、
レコードを並べた大きなファイル（先頭に索引、その後ろにレコード）にかかるのは
読んだ分だけで、ファイルの大きさではありません。ほかの種類はファイルを読んでから
その部分を切り出します。バイトは全部ファイルの中になければなりません。0より小さい
`at`や`size`、末尾を越える範囲は`IndexError`です。

```culebra
let d = Dir.memory({'tiles.bin': 'aaaabbbbcccc'})
inspect(d.read_at('tiles.bin', 4, 4))  # => 'bbbb'
println(try { d.read_at('tiles.bin', 8, 8) } catch e { e.message })  # => Dir.read_at: 8 bytes from 8 are not all in 'tiles.bin' (12 bytes)
```

`glob`はファイルのパスを`/`で区切った1つずつと照合します。`*`は任意の文字の並び、
`?`は1文字、`[abc]`・`[a-z]`・`[!a]`は集合の1文字です（1文字はコードポイント）。
ちょうど`**`だけの区切りは
任意の個数（0個を含む）の区切りに合うので、`img/**`は`img`の下の全ファイルです。
一覧に入るのはファイルだけで、ディレクトリは入りません（`FS.glob`は両方を返し、
その`**`はディレクトリだけを表します）。

```culebra
let d = Dir.memory({'a.txt': '', 'b.md': '', 'img/x.png': '', 'img/sub/y.png': ''})
inspect(d.glob('*.txt'))     # => ['a.txt']
inspect(d.glob('img/*'))     # => ['img/x.png']
inspect(d.glob('**/*.png'))  # => ['img/sub/y.png', 'img/x.png']
inspect(d.glob('[ab].*'))    # => ['a.txt', 'b.md']
```

`copy_to(dest)`は`Dir`をディスクに書き出します。各ファイルは`dest`の下の同じパスに
置かれ、必要なディレクトリは作られ、同名のファイルは上書きされます。アーカイブの
展開は`Dir.zip(path).copy_to(dir)`、ビルドしたバイナリに焼き込んだアセットの
書き出しは`Dir.embedded('assets').copy_to(dir)`です。
`dest`の外に出るパス（自作の`Dir`でなければ一覧に現れません）は、書く前に
`ValueError`になります。

### `Dir` trait

`Dir`は組み込みtraitの1つでもあります（[language.ja.md](language.ja.md)の
組み込みtrait）。`read`、`list_dir`、`exists`、`is_file`、`is_dir`が必須で、
`files`、`glob`、`size`、`read_at`、`copy_to`はそれらの上に書かれた既定メソッドです。
ですから5つに答える自作のクラスは`Dir`です。`Dir`の注釈を通り、残りの5つが
付いてきます。

```culebra
class Greetings {
  read(path) { "hello from {path}" }
  list_dir(path) { path == '' ? ['a.txt', 'b.txt'] : [] }
  exists(path) { self.is_file(path) || self.is_dir(path) }
  is_file(path) { path == 'a.txt' || path == 'b.txt' }
  is_dir(path) { path == '' }
}
fn count(d: Dir) {
  d.files().size()
}
inspect(count(Greetings()))      # => 2
inspect(Greetings().glob('b*'))  # => ['b.txt']
```

このtraitは、その値を作りうるプログラムでだけ宣言されます。`Dir`を
名指すか、上のクラスのように5つのメソッドをすべて名指せば足ります（規則の
全体はlanguage.ja.mdの組み込みtraitにあります）。

trait注釈が受け付けるのはクラスのインスタンスで、Objectリテラルは含みません。
とはいえライブラリの多くは`Dir`ほどを求めません。名前でファイルを引くだけの
読み手（`Kauai.load(dir:)`）は、`exists(path)`と`read(path)`を持つもの
なら何でも受け取ります（Objectリテラルを含む）。リテラルで書いたファイルを
完全な`Dir`にするには`Dir.memory`に渡します。

どの種類もSendableです。isolateに送ると、`Dir.disk`は同じディレクトリを、
`Dir.memory`は中身の自分用のコピーを、`Dir.embedded`は同じアセットを読みます。
`Dir.zip`は送り先で最初に使われたときに、パスかバイト列からアーカイブを開き
直します。そのときまでにファイルが消えていれば`IOError`になり、閉じた
アーカイブは閉じたまま届きます。

### Dirを配信する

`srv.static(mount, dir)`（[§15](#15-http)）と`Desktop.run(assets: dir)`は、
どの`Dir`でも配信します。Content-Typeは各ファイルの拡張子から決まり、
末尾にスラッシュのあるディレクトリ（やマウント位置そのもの）へのリクエストにはその
`index.html`を返し（スラッシュ無しだとDirのマウントは`404`）、
ファイルでないパスは登録ルートにフォールスルーします（APIルートが常に優先）。

```culebra
# doctest: skip — ポートを listen して割り込みまで待つ
let srv = Http.server()
srv.static("/", Dir.zip("site.zip"))         # サイト全体を1つのアーカイブで
srv.static("/files", Dir.disk("shared"))
srv.listen(8080)
```

サーバは自分のスレッドで応答し、そのスレッドはプログラムのオブジェクトを
共有しません。そのため、サーバが何を読むかは種類によって決まります。

| Dir | サーバが読むもの |
| --- | --- |
| `Dir.disk` | そのディレクトリをライブに。後から書いたファイルも配信される |
| `Dir.embedded` | 同じアセット。ソース実行ではディスクから、ビルドしたバイナリでは焼き込んだもの |
| `Dir.memory` | `static`を呼んだ時点の中身のコピー |
| `Dir.zip` | 開き直したアーカイブ（ファイルのとき）か、`static`を呼んだ時点のバイト列のコピー。その後プログラム側のアーカイブを閉じても配信は止まらない |
| 自作のクラス | サーバの各ワーカーに、ルートのハンドラと同じように送ったコピー。Sendableでなければならず（サーバ開始時に`SendError`）、リクエストごとにその`is_file`と`read`がワーカーで走り、そこで投げられた例外は500になる |

### 埋め込みアセット

`Dir.embedded(name)`は**バックエンドごとに**（コード変更なしで）解決されます:

- **ソース実行**（VM / JIT）: `name`のディスク上のディレクトリをその都度
  読みます（`Dir.embedded`を呼んだファイルからの相対パスで解決します。エントリスクリプトでも、
  それがimportするモジュールでも、`import`がパスを解決するのと同じです）。ファイルを
  編集して実行し直せばすぐ反映されるので、開発ループが回ります。
- **`culebra build`**（AOT）: ビルド時にディレクトリを走査してバイト列をバイナリ
  に焼き込み、外部ファイル無しで読みます。焼き込んだ内容はビルドが表示します
  （`embedded N file(s) (… bytes) from '…'`）。

```culebra
# doctest: skip
let art = Dir.embedded("assets")
let sheet = Canvas.Sprite.from_png(art.read("sprites.png"))
let music = art.exists("music.ogg") ? Audio.Music.new(art.read("music.ogg")) : nil
music?.play()
```

同じ`Dir`でディレクトリ全体をHTTP配信できます。

```culebra
# doctest: skip — ポートを listen して割り込みまで待つ
let srv = Http.server()
srv.static("/", Dir.embedded("dist"))  # フロントエンド全体を1行で
srv.get("/api/ping", fn (req) {
  '{"ok":true}'
})
srv.listen(8080)
```

モジュールも同じやり方で、自分の隣のファイルを読めます。どのプログラムがimportしても、
そのプログラムがどこにあっても変わりません。フォルダにまとめた楽器なら、演奏する
データの隣にある`main.cul`が`Dir.embedded("data")`を読み、それを使うプログラムを
ビルドすれば、そのフォルダも焼き込まれます。

`name`は、AOTビルドが探して焼き込めるよう**文字列リテラル**にしてください（計算した
名前はソース実行では動きますが、焼き込まれません）。`srv.static`での配信のされ方は
[前述](#dirを配信する)のとおりです。`Dir.embedded`自体は`Http`に依存しないので、
アセットを読むだけのプログラムにサーバは要りません。

`culebra build`は、焼き込むアセットを、プログラムをコンパイルするのと同じLLVMで、
プログラムのターゲット向けの1つのオブジェクトファイルにします。そのためにソース
チェックアウトもC++コンパイラも要らず、`--target`ではそのターゲット向けに焼き込みます。
ファイルのバイト列はバイナリの読み取り専用のデータで、プログラムが読んだ部分だけを
OSがメモリに読み込むので、大きなアセットも読んだ分のメモリしか使いません。

### ZIPアーカイブ

`Dir.zip(path)`はファイルにあるアーカイブを開き、セントラルディレクトリだけを
読みます。エントリのバイト列は、そのエントリを読むときに読みます。
`Dir.zip(bytes: data)`はメモリ上にあるアーカイブ（ダウンロードしたものや、
別の`Dir`のファイル）を読みます。逆向きの「詰める」は
[`Compress.zip`](#17-compress)です。

```culebra
let z = Dir.zip(bytes: Compress.zip({'score.xml': '<score/>', 'META-INF/container.xml': '<c/>'}))
inspect(z.files())                # => ['META-INF/container.xml', 'score.xml']
inspect(z.list_dir(''))           # => ['META-INF', 'score.xml']
inspect(z.read('score.xml'))      # => '<score/>'
inspect(z.size('score.xml'))      # => 8
```

```culebra
# doctest: skip — ファイルを読み書きする
let archive = Dir.zip("download.zip")
for path in archive.glob("**/*.json") {
  inspect(JSON.parse(archive.read(path)))
}
archive.copy_to("extracted")      # すべて展開する
archive.close()
```

アーカイブが持つ名前は、開くときにパスにします。`\`（Windowsのツールが書くことが
あります）はそこでは区切りとして読みます。`/`やドライブ（`C:`）で始まる名前、
`..`で上に出る名前のエントリは除くので、アーカイブの外に読まれたり展開されたり
するエントリはありません。2つのエントリが同じファイルを指すときは、先にある方を
読みます。

読めないものは理由付きの`ValueError`です。アーカイブでない（または壊れた）
バイト列は開くとき、暗号化されたエントリ、stored・deflate以外の方式で圧縮された
エントリ、データがCRCと合わないエントリは、そのエントリを読むときです。無い
ファイルは、他のファイル読み出しと同じく`IOError`です。

バイト列から開いたアーカイブは、それをその場で読みます。コピーはせず、`bytes`として
持ちます（StringViewなら、それが指すString全体が残ります）。読むたびにそのとき
`bytes`にあるものを読むので、同じ中身のコピーなら同じように読めます。それ以外は
`read`にとってアーカイブではなく、壊れたアーカイブの`ValueError`になります。
`files`・`is_file`・`size`・`list_dir`は開いたときの内容で答え続けます。
アーカイブを表示すると、Stringを表示したときと同じく`bytes`が表示されます。

開いたアーカイブは、`close()`するか最後の参照が無くなるまでファイル（または
`bytes`）を持ちます。`close()`（`bytes`を`nil`にします）の後はどのメソッドも
`ClosedError`です。
Windowsでは開いているファイルを削除も置き換えもできないので、先にアーカイブを
閉じてください。それを配信しているサーバ（[Dirを配信する](#dirを配信する)）も
ファイルを開き直しているので、閉じておきます。別のisolateに送ると、アーカイブは
送り先で開き直されます（[前述](#dir-trait)）。WASMのPlaygroundはZIPに対応して
いないので、`Dir.zip`と`Compress.zip`はそこでは例外を投げます。

---

## 43. `LLM`

大規模言語モデルのクライアントです。Culebraで書かれていて、[`Http`](#15-http)と
[`JSON`](#9-json)の上に作られています。尋ねる相手は*提供元*で、今あるのは
`LLM.anthropic()`（Messages API、AnthropicのClaude API）と`LLM.openai_compatible()`
（Chat Completions。`LLM.openai`、`LLM.openrouter`、`LLM.ollama`はそのサービス向けの設定）、
そして`LLM.local()`（このプロセスの中で動かすモデル。[`Llama`](#44-llama)を参照）です。
提供元はプログラムの中で書くこともできます（`LLM.turn`を参照）。使い方は4つあります。1回の質問、履歴を持ち
モデルが求めるツールを実行する会話、提供元への1ステップ（自前のループの部品）、
そしてリクエスト本文をそのまま送る素通しです。

```culebra
# doctest: skip
let claude = LLM.anthropic()
IO.println(LLM.ask("Name three prime numbers.", provider: claude, model: "claude-haiku-5-5"))
```

どの呼び出しでも提供元を指定し、提供元が自分のモデルを持たなければモデルも指定します。
モデルIDは入れ替わり、価格も違うので、`LLM.anthropic`に既定値はありません。キーも接続先も
タイムアウトも提供元が持ちます（`LLM.anthropic`を参照）。`Http`を含めずに構成した
ビルドには、`Http`と同じく`LLM`もありません。

### `LLM.ask(prompt, provider:, model=nil, system=nil, max_tokens=nil, on_text=nil) -> String`

1回の質問に1回答え、その本文を返します。`system`はシステムプロンプトです。
`on_text`を渡すと回答をストリーミングで受け取れます。本文が書かれるそばから
断片ごとに呼ばれ、戻り値は変わらず本文全体です。

```culebra
# doctest: skip
LLM.ask("Write a haiku about rain.", provider: LLM.anthropic(), model: "claude-haiku-5-5",
        on_text: |t| IO.print(t))
```

`max_tokens`で途中で切れた本文は、切れたところまでを返します。会話なら
`last.stop`が`"length"`になります。ストリーミングを求めたのに提供元が
まとめて返した場合はそのまま読み、`on_text`は本文全体で1回呼ばれます。

### `LLM.chat(provider:, model=nil, system=nil, tools=[], max_tokens=nil, max_turns=10, approve=nil) -> LLMChat`

会話です。`chat.ask(prompt, on_text=nil)`はターンを1つ足し、回答の本文を返します。
`chat.messages`には履歴がメッセージの形（[Messages](#messages)を参照）で入っていて、
二度の`ask`の間に、削るなどのために入れ替えられます。`chat.last`は最後の応答です
（`LLM.turn`を参照。`text`、`stop`、`usage`など）。

モデルがツールを求めると、`ask`はそれを実行し、結果を`tool`メッセージとして足して、
もう一度尋ねます。これを最大`max_turns`往復まで繰り返し、最後のターンの本文を回答として
返します。一時停止した応答（`stop`が`"pause"`）の後には、もう一度リクエストを送ります。

```culebra
# doctest: skip
fn weather(city: String) {
  "{city}: sunny, 18°C"
}
let chat = LLM.chat(
  provider: LLM.anthropic(),
  model: "claude-haiku-5-5",
  tools: [LLM.tool(weather, "Current weather in a city", city: "a city name")],
)
IO.println(chat.ask("What is the weather in Tokyo?"))
IO.println(chat.ask("And in Osaka?"))
```

ツールが投げた例外は、エラーの結果（`is_error: true`）としてモデルに返します。
モデルはそれを見て直したり説明したりできます。Ctrl+C（`Interrupted`）は捕まえません。
モデルが存在しないツールを名指した場合も同じように答えます。ツール呼び出しが
`max_tokens`で切れたときは`LLMError`で、ツールは実行しません。`approve`は、各呼び出しの
ツールを実行する前に呼ばれます（`LLM.run_tools`を参照）。

`ask`の間、履歴は増えるだけです。アシスタントのメッセージは提供元が返したとおりに
残します。考えるモデルにはこれが必要です（思考ブロックは返すときに検査されます）。
失敗した`ask`は自分が足したものを取り消すので、会話は提供元が受け付ける形のままです。

### `LLM.tool(f, description, **params) -> LLMTool`

`fn name(...)`で宣言した関数からツールを作ります。関数名がツール名になります。
モデルに見せるスキーマは、引数の型注釈から作ります:

| 型注釈 | スキーマ |
|---|---|
| `String` / `Long` / `Float` / `Bool` / `Object` | `string` / `integer` / `number` / `boolean` / `object` |
| `Array`、`Array<T>` | 配列（要素は`T`） |
| `A \| B` | いずれかのメンバー |
| なし | 任意の値 |

既定値を持つ引数と、型が`Nil`を許す（`T?`）引数は省略可能で、残りは必須です。
引数の説明は、上の例（`city: "a city name"`）のように引数名で渡します。引数に
無い名前は`ValueError`です。モデルの引数はキーワード引数として届くので、関数は
`weather(city: "Tokyo")`の形で呼ばれます。戻り値はモデルに返され、`String`は
そのまま、それ以外はJSONになります。

`tool.name`、`tool.description`、`tool.input_schema`を読めます。リクエストで
送られるのは`tool.spec()`です。

`f`や`description`という名前の引数には、名前で説明を付けられません。この2つは
`LLM.tool`自身の引数だからです（`TypeError`になります）。そうした関数には
`LLM.tool_from_schema`を使ってください。

### `LLM.tool_from_schema(name, description, schema, f) -> LLMTool`

関数の引数から読むのではなく、スキーマを渡して作るツールです。データとして届くもの
（ツールサーバーや、ファイルのもの）や、注釈がなく`**args`を取る関数のために使います。
`schema`は引数のJSON SchemaをObjectで渡し、そのまま送られます。モデルの引数は
`LLM.tool`と同じくキーワードで届き、`f`の戻り値の扱いも同じです。

```culebra
let search = LLM.tool_from_schema("search", "Search the notes", {
  type: "object",
  properties: {query: {type: "string"}},
  required: ["query"],
}, fn (**args) { "found: {args.query}" })
inspect(search.name)  # => 'search'
let call = {id: "c1", name: "search", args: {query: "tea"}}
inspect(LLM.run_tools([search], [call]).content[0].content)  # => 'found: tea'
```

### `LLM.run_tools(tools, calls, approve=nil) -> Object`

`calls`、つまり応答が求めたツール（`reply.tool_calls`、各要素は`{id:, name:, args:}`）に
答える`tool`メッセージを、履歴にそのまま足せる形で返します。各呼び出しは、その名前のツールを
引数をキーワードにして実行し、戻り値が結果になります（`String`はそのまま、ほかはJSON）。
ツールが投げた例外は、モデルが対処できるエラーの結果（`is_error: true`）になります。存在しない
ツールも同じです。`error`（`String`。引数が読めなかった理由。`LLM.openai_compatible`を参照）を持つ
呼び出しは実行せず、`approve`にも聞きません。モデルには`the call was not run: `と理由が返り、
書き直せます。Ctrl+C（`Interrupted`）は捕まえません。`LLM.chat`がしていることを、自前の
ループのために取り出したものです。

```culebra
fn weather(city: String) {
  "{city}: sunny"
}
let tools = [LLM.tool(weather, "the weather in a city")]
let answer = LLM.run_tools(tools, [{id: "c1", name: "weather", args: {city: "Tokyo"}}])
inspect(answer.content[0].content)  # => 'Tokyo: sunny'
```

`approve`は、その名前のツールを実行する前に、各呼び出し`{id:, name:, args:}`を渡される関数で、
実行してよいなら`true`を返します。`false`か、理由を述べる`String`なら実行せず、モデルには
エラーの結果（`"the call was not approved"`か、その`String`）で伝えます。それ以外を返すと
`TypeError`です。`approve`が投げた例外はそのまま上へ出るので、尋ねられない状況（端末が無い）では、
断られたとモデルに告げずに、ループが止まります。存在しないツールについては尋ねません。
`reply.stop`が`"length"`で切れた呼び出しは、そもそも実行すべきではありません。

### `LLM.request(body, provider:, headers=nil) -> Object`

リクエスト本文をそのまま提供元へ送り、応答をそのまま（JSONを読んだObjectで）返します。
`ask`、`chat`、`turn`が設定しないものを使うためのものです。`headers`には、ベータ機能の
`anthropic-beta`のように本文に書けないものを渡します。本文に書くのは提供元の形式の
ことなので、届く範囲は提供元しだいです。`LLM.anthropic`は`/v1/messages`へ送り、提供元が
素のリクエストを受けるのは、`request(body, headers)`メソッドを持つときだけです。

```culebra
# doctest: skip
let res = LLM.request({
  model: "claude-haiku-5-5",
  max_tokens: 1000,
  messages: [{role: "user", content: "Hello"}],
}, provider: LLM.anthropic())
IO.println(res.content[0].text)
```

### `LLM.repair(messages) -> Array`

ツールの呼び出しと結果のうち、相手のないものを取り除いた履歴です。履歴を削ったり
要約したりして途中で切れ、そのままでは提供元に拒否される履歴のために使います。
メッセージは`{role, content}`で、`content`は`String`か、部品の`Array`です。
アシスタントのメッセージの`tool_call`部品（`{type: "tool_call", id:, name:,
args:}`）には、そのすぐ後ろに続く`tool`メッセージの並びにある`tool_result`部品
（`{type: "tool_result", id:, content:, is_error:}`）が答えます。結果は1つの
メッセージに入っていても、複数に分かれていても構いません。

結果のない呼び出し、呼び出しのない結果、呼び出しのすぐ後ろに続いていない結果、
同じidの2つ目の呼び出しや結果は取り除かれます。部品が残らなくなったメッセージも
取り除かれます。何も足さないので、取り除いた結果が空になっても空のままです。それ以外
（テキスト、`system`と`user`のメッセージ、ほかの種類の部品）はそのまま返します。
渡した履歴は変更されません。

```culebra
let history = [
  {role: "user", content: "weather?"},
  {role: "assistant", content: [
    {type: "text", text: "checking"},
    {type: "tool_call", id: "c1", name: "weather", args: {city: "Tokyo"}},
  ]},
  {role: "user", content: "never mind"},
]
let repaired = LLM.repair(history)
inspect(repaired.map(|m| m.role))  # => ['user', 'assistant', 'user']
inspect(repaired[1].content.size())  # => 1
```

### `LLM.turn(provider, messages:, model=nil, system=nil, tools=[], max_tokens=nil, stop=nil, temperature=nil, extra=nil, on_text=nil) -> Object`

提供元に1回だけ尋ねる1ステップです。提供元が呼ぶよう求めたツールは実行しません。
`LLM.turn`は渡されたものを先に検査するので、提供元は常に欠けのないリクエストだけを
受け取り、返すのは提供元の応答そのままです。

提供元とは、`turn(request, on_text)`メソッドを持つものなら何でも構いません。クラスでも、
`turn`が関数であるObjectでも使えます。`name`はメッセージに使われ、`capabilities`
（Objectで、`{tools: true, extra: true, count_tokens: true}`のように）は受け付けるものを
表し、`default_model`があれば`model:`を省いたときのモデルになります。`default_model`の
ない提供元には`model:`が必要です。`request(body, headers)`メソッド（`LLM.request`を参照）と
`count_tokens(request)`メソッド（`LLM.count_tokens`を参照）を持つこともできます。`request`は`{model, system, messages, tools,
max_tokens, stop, temperature, extra}`で、応答はObjectです。

| フィールド | 意味 |
|---|---|
| `message` | アシスタントのメッセージ`{role: "assistant", content: [...]}`。そのまま履歴に足せる |
| `text` | 話した内容（`String`） |
| `tool_calls` | 求められたツール`[{id:, name:, args:}]`。引数が読めなかったものは`error:`も持つ |
| `reasoning` | 思考（`String`） |
| `stop` | `"end"`、`"tool_calls"`、`"length"`、`"refusal"`、`"pause"`のどれか。提供元が言わないときは`nil` |
| `usage` | `{input_tokens:, output_tokens:}`。提供元が言わないときは`nil` |
| `raw` | 提供元自身の応答 |

```culebra
let echo = {
  name: "echo",
  capabilities: {},
  default_model: "echo-1",
  turn: fn (request, on_text) {
    let last = request.messages[request.messages.size() - 1].content
    {message: {role: "assistant", content: [{type: "text", text: last}]}, text: last,
     tool_calls: [], reasoning: "", stop: "end", usage: nil, raw: nil}
  },
}
let reply = LLM.turn(echo, messages: [{role: "user", content: "hi"}])
inspect(reply.text)  # => 'hi'
```

システムプロンプトは`system:`か、役割`system`の最初のメッセージのどちらかです。両方に
置くことも、最初以外の場所に`system`のメッセージを置くこともできません。提供元の
`capabilities`にないもの（`tools`と`extra`）を求めるリクエストと、ツールの呼び出しと結果が
対応しない履歴（`LLM.repair`を参照）は、提供元に尋ねる前に断られます。

| 状況 | エラー |
|---|---|
| メッセージ、部品、引数の型が違う | `TypeError` |
| 未知の役割や部品の種類、役割に合わない部品（アシスタントのメッセージの`tool_result`など） | `ValueError` |
| `model:`がなく提供元にも既定がない、メッセージがない、`system`が2回指定されたか最初以外にある、呼び出しと結果が対応しない、提供元が受け付けないものを求めた、応答がObjectでない | `LLMError` |

### `LLM.count_tokens(provider, messages:, model=nil, system=nil, tools=[]) -> Long`

1ステップの入力が、提供元の数え方でいくつのトークンになるかを返します。対象はメッセージ、
システムプロンプト、ツールです。履歴がまだ収まるか、どこを削るかを、送る前に決めるために
使います。リクエストは`LLM.turn`と同じ検査を受け、数えられない提供元（`capabilities`に
`count_tokens`がない）では、0を返さずに`LLMError`になります。数えるのは、そのたびに提供元への
リクエストで、結果は見積もりなので、課金される値とは少しずれることがあります。呼び出しが
実際に使った量は、応答の`usage`にあります。

```culebra
# doctest: skip
let claude = LLM.anthropic()
let history = [{role: "user", content: "Name three prime numbers."}]
IO.println(LLM.count_tokens(claude, model: "claude-haiku-5-5", messages: history))
```

### Messages

メッセージは`{role, content}`です。役割は`system`、`user`、`assistant`、`tool`のどれかです。
内容は`String`（1つのテキスト）か、部品の`Array`で、部品は`type`を持つObjectです。

| `type` | 入れられるメッセージの役割 | フィールド |
|---|---|---|
| `text` | `system`、`user`、`assistant` | `text` |
| `tool_call` | `assistant` | `id`、`name`、`args`。引数が読めなかった呼び出しは`error`と`raw`も |
| `tool_result` | `tool` | `id`、`content`、`is_error` |
| `reasoning` | `assistant` | `text` |
| `other` | `assistant` | 固有のものはなし |

部品には`format`と`opaque`を持たせられます。`opaque`はその部品を作った提供元が書いた
とおりの部品で、`format`はその提供元の名前です（Messages APIなら`"anthropic"`）。同じ提供元は
`opaque`をそのまま送り返すので、署名つきの思考ブロック、引用、提供元自身が実行したツールの
ブロックなど、提供元が返すよう求めるものが手を加えずに戻ります。そうした部品の内容を
変えたいときは、`opaque`を外してください。その部品を作っていない提供元は、`text`の部品は
そのテキストとして送り、`reasoning`と`other`の部品は送りません。

### `LLM.anthropic(api_key=nil, base_url=nil, timeout=120) -> LLMAnthropic`

`LLM.turn`の提供元としてのMessages API（AnthropicのClaude API）です。キーは
`ANTHROPIC_API_KEY`から、接続先は`ANTHROPIC_BASE_URL`（既定は
`https://api.anthropic.com`）から読み、`api_key:`と`base_url:`があればそちらを使います。
`timeout`は秒です。モデルは呼び出しごとに指定します。モデルIDは入れ替わり、価格も違うので、
既定値はありません。

```culebra
# doctest: skip
let claude = LLM.anthropic()
let history = [{role: "user", content: "Name three prime numbers."}]
let reply = LLM.turn(claude, model: "claude-haiku-5-5", messages: history)
IO.println(reply.text)
history.push(reply.message)
```

`LLM.count_tokens`は`/v1/messages/count_tokens`に尋ねます。`max_tokens`を省くと16000です。`stop`は`stop_sequences`として、`temperature`はそのまま送られます。
`extra`は最後にリクエスト本文へ足されるので、`thinking`のように`LLM.turn`に引数のないものも
届けられます。`on_text`を渡すと回答はストリーミングで受け取られ、テキストは断片ごとに渡されます。
応答は渡さないときと同じです。`tool`メッセージは`tool_result`ブロックを持つ1つのuser
メッセージとして送られ、続けて並んだものは1つにまとまります。応答の`stop`は、`end_turn`と
`stop_sequence`が`"end"`、`tool_use`が`"tool_calls"`、`max_tokens`が`"length"`、`refusal`が
`"refusal"`、`pause_turn`が`"pause"`になり、知らない値は`nil`です。`raw`はAPIの応答そのものです。

### `LLM.openai_compatible(base_url:, api_key=nil, name="openai_compatible", max_tokens_field="max_tokens", timeout=120) -> LLMChatCompletions`

Chat Completions（`POST {base_url}/chat/completions`）を話すサーバーを、`LLM.turn`の提供元として使います。
OpenAI、OpenRouter、Ollama、llama-serverなどが相手です。`base_url`にはバージョンのパスまで含めます
（`https://api.openai.com/v1`）。キーがあれば`Authorization: Bearer ...`で送り、無ければヘッダーは送りません。
`name`はエラーでこの提供元を呼ぶときの名前です。`max_tokens_field`は、そのサーバーが出力の上限を
何という名前で受け取るかです（OpenAI本家は`max_completion_tokens`）。`max_tokens`は呼び出しが指定した
ときだけ送られます。`LLM.anthropic`と同じく、モデルは呼び出しごとに指定します。

```culebra
# doctest: skip
let server = LLM.openai_compatible(base_url: "http://localhost:8080/v1")
let reply = LLM.turn(server, model: "any", messages: [{role: "user", content: "Hi"}])
IO.println(reply.text)
```

システムプロンプトは先頭のメッセージとして、ツールの結果は1件ごとの`tool`メッセージとして送られます
（この形式にはエラーのフラグがないので、`is_error`は送られません）。呼び出しの引数はJSON文字列として
送り、JSON文字列から読み戻します。JSONのObjectでない引数は応答を失敗させず、その呼び出しは`args: {}`、`error:`
（`"the arguments are not JSON"`か`"the arguments are not a JSON Object"`）、`raw:`（モデルが書いた
文字列で、サーバーにはそのまま送り返されます）を持ちます。`LLM.run_tools`と`LLM.chat`は実行せず、
モデルに伝えます。空文字列は`{}`です。
idなしで来た呼び出しには、モデルの順に`call_1`、`call_2`、…が付きます。思考は、サーバーが送るのが
`reasoning_content`でも`reasoning`でも、`reasoning`の部品に読みます。送り返さず、`on_text`にも渡しません。
`on_text`を渡すと、リクエストはストリームのusageも求め（`stream_options`）、応答は渡さないときと同じです。
応答の`stop`は、`stop`が`"end"`、`tool_calls`が`"tool_calls"`、`length`が`"length"`、`content_filter`が
`"refusal"`で、知らない値は`nil`です。`usage`は`{input_tokens, output_tokens}`で、サーバーが送らなければ
`nil`です。`raw`はサーバーの応答そのものです。200の中のエラー（本文でもストリームのフレームでも）は
`LLMError`です。この形式にはカウンターがないので、`LLM.count_tokens`は`LLMError`です。

### `LLM.openai(api_key=nil, base_url=nil, timeout=120)`、`LLM.openrouter(...)`、`LLM.ollama(base_url=nil, timeout=120)`

`LLM.openai_compatible`を各サービス向けに設定したものです。3つとも`LLMChatCompletions`を返し、
`name`はサービスの名前、`base_url`は接続先です。

| | キー | 接続先（`base_url:`があればそちら） | 上限の送り名 |
|---|---|---|---|
| `LLM.openai` | `OPENAI_API_KEY` | `OPENAI_BASE_URL`、無ければ`https://api.openai.com/v1` | `max_completion_tokens` |
| `LLM.openrouter` | `OPENROUTER_API_KEY` | `OPENROUTER_BASE_URL`、無ければ`https://openrouter.ai/api/v1` | `max_tokens` |
| `LLM.ollama` | なし | `http://localhost:11434/v1` | `max_tokens` |

`api_key:`は環境変数より優先されます。キーが無いと、`LLM.openai`と`LLM.openrouter`は作るときに、
リクエストの前に`LLMError`になります。モデルは、そのサービスの名前（`gpt-...`、
`anthropic/claude-...`、`llama3.2`など）で呼び出しごとに指定します。

```culebra
# doctest: skip — 動いているOllamaサーバーが要る
let local = LLM.ollama()
IO.println(LLM.ask("Name three prime numbers.", provider: local, model: "llama3.2"))
```

### `LLM.local(engine) -> LLMLocal`

このプロセスの中で動かすモデルの提供元です。`engine`は読み込んだモデル、つまり
[`Llama.load`](#44-llama)が返すものか、モデルと同じ動きをする`chat`、`format_chat`、
`count_tokens`のメソッドを持つ何かです。それ以外は`TypeError`になります。提供元は
エンジンを閉じません。エンジンは作ったisolateのものなので、提供元も使うisolateの中で作ってください。

```culebra
# doctest: skip — GGUFのモデルファイルとLlama入りのビルドが要る
let model = Llama.load("gemma-3-4b-it-Q4_K_M.gguf")
let provider = LLM.local(model)
IO.println(LLM.ask("Translate into Japanese: Good morning.", provider: provider))
```

提供元は自分のモデル（読み込んだもの）を持つので、`model:`は省けます。渡しても読みません。
ツール、`extra:`、`LLM.request`は受け付けず、どれもモデルに尋ねる前に`LLMError`になります。
履歴にツール呼び出しや結果があるときも`LLMError`です。モデルに届くのはメッセージの
テキストだけで、reasoningのpartや別の提供元の形式のブロックは、チャットテンプレートに
置き場が無いので除かれます。モデル自身のチャットテンプレートが使われるので（`model.chat`を
参照）、テンプレートの無いモデルは`LlamaError`です。

`stop`は、モデルが終えたか`stop`の文字列が現れたとき`"end"`、`max_tokens`かコンテキストが
尽きたとき`"length"`です。`usage`はプロンプトと生成のトークン数です。キャッシュはターンを
またいで残るので、履歴が伸びていく会話では新しい分だけがデコードされます。
`LLM.count_tokens`は、システムプロンプトを含めてチャットテンプレートが作るプロンプトで数えた正確な値です。

### エラー

| 状況 | エラー |
|---|---|
| `LLM.anthropic`、`LLM.openai`、`LLM.openrouter`のキーが無い（作るときに、リクエストの前に確かめる） | `LLMError` |
| `model:`が無く、提供元にも既定がない | `LLMError` |
| 数えられない提供元に`LLM.count_tokens` | `LLMError` |
| エンジンでないものを`LLM.local`に渡した | `TypeError` |
| `LLM.local`にツール、`extra:`、`LLM.request`。履歴にツール呼び出しや結果 | `LLMError` |
| APIが2xx以外のステータスで答えた | `LLMError`: `LLM: 429 rate_limit_error: ...`（ステータス、エラーの種類と説明） |
| Chat Completions: 200の中のエラー、choicesが空 | `LLMError` |
| モデルが回答を断った（`stop`が`"refusal"`） | `LLMError` |
| ツール呼び出しが`max_tokens`で切れた（ツールは実行しない） | `LLMError` |
| `max_turns`以内に回答が無い | `LLMError` |
| 通信の失敗（名前解決、接続拒否、TLS） | `Http`と同じく`HttpError` |
| 引数の型の誤り | `TypeError` |

## 44. `Llama`

このプロセスの中で動く言語モデルです。GGUFファイルを読み込んで、問い合わせます。中身はllama.cppで、
サーバーも、キーも、ネットワークも要りません。全部入り版のダウンロードには入っています（GPUの
バックエンドつき。LinuxとWindowsはVulkan、macOSはMetalです）。スリム版には入っていません。ソースからのビルドでは、
`-DCULEBRA_ENABLE_LLAMA=ON`でconfigureしたときだけ入ります（既定はOFF。最初のビルドで、llama.cppの
リリースをダウンロードしてコンパイルします）。入っていないビルドでは、`Llama`は未定義の名前です。
モデルは、読み込んだisolateに属するハンドルで、別の
isolateには送れません。

```culebra
# doctest: skip — GGUFのモデルファイルと、Llama入りのビルドが要る
let m = Llama.load("gemma-3-4b-it-Q4_K_M.gguf")
let r = m.chat([{role: "user", content: "Translate into Japanese: Good morning."}])
IO.println(r.text)
```

動く環境は、AVX2、BMI2、FMA、F16Cを持つx86-64のCPU（2013年ごろ以降のもの）か、Apple Siliconです。
それ以外のCPUでは、`Llama.load`が足りないものを挙げた`LlamaError`で答えます。

LinuxとWindowsでは、ビルドがVulkanのバックエンドを持ち（`-DCULEBRA_LLAMA_VULKAN`。Vulkanのヘッダー、`glslc`、
SPIR-Vのヘッダーが見つかれば既定で入ります）、機械にVulkanのドライバとGPUがあれば、モデルはVulkanを通してGPUで動きます。
NVIDIA、AMD、IntelのどのGPUでも同じです。ドライバは最初のモデルを読み込むときに探すので、バックエンドを
持つバイナリも、ドライバのない機械で起動して、モデルをCPUで動かします。どちらで動いているか、GPUでない
ならなぜかは、`model.device()`でわかります。その機械で最初に動かすときは、GPUのドライバがバックエンドの
シェーダーをコンパイルするので数秒かかります。ドライバはそれを保存するので、2回目からはかかりません。

macOSでは、モデルはMetalを通してGPUに載ります（`-DCULEBRA_LLAMA_METAL`。既定でON）。Metalはシステムの一部なので、
入れるものはありません。仮想マシンのように、MetalがGPUを使えないMacでは、モデルはCPUで動きます。

`culebra build`でも使えます。`Llama`を名指しするプログラムにはllama.cppが静的にリンクされ、ビルドする
culebraがGPUのバックエンドを持っていれば、それも入ります（LinuxのVulkanで全部で約49MB）。`culebra build --llama-cpu`は
バックエンドを外し（約6.5MB）、バイナリはモデルをCPUだけで動かします。名指ししないプログラムには何も
入りません。モデルのファイルはバイナリの外に置きます。

### `Llama.load(path, n_ctx=2048, gpu=true, n_batch=0, n_slots=1) -> LlamaModel`

`path`のGGUFモデルを読み込みます。`n_ctx`はコンテキストのトークン数です（llama.cppが切り上げることが
あります。`n_ctx()`を参照）。`gpu: false`はモデルをCPUに留めます。`n_batch`は一度にデコードするトークン数で
（0はllama.cppの既定。これより長いプロンプトは、この大きさに分けてデコードされます）、`n_slots`はモデルが
同時に走らせられる呼び出しの数です。モデルは自分のスレッドから出ないので、同時の呼び出しとは
`generate`や`chat`と、その`on_text`が出す呼び出しのことです。`n_slots`を超える1つは、空くはずのない
スロットを待たずに`ValueError`になります。

### `model.generate(prompt, max_tokens=nil, stop=nil, temperature=nil, seed=nil, grammar=nil, cache=false, on_text=nil) -> Object`

`prompt`を、チャットテンプレートを通さずに、そのまま続けます。結果は`Object`です。

| フィールド | |
|---|---|
| `text` | 生成されたテキスト（`String`） |
| `finish` | 終わった理由。`"end"`（モデルが終えた）、`"length"`（`max_tokens`かコンテキストが尽きた）、`"stop"`（`stop`の文字列が現れた。`text`には入らない） |
| `prompt_tokens` | プロンプトのトークン数 |
| `completion_tokens` | 生成したトークン数（生成の終端は数えない） |

`max_tokens`の既定は、コンテキストに余裕がある分です。`stop`は`String`の`Array`です。`temperature`と
`seed`はその呼び出しだけに効きます。どちらかがあると、その呼び出しは自前のサンプラー（温度をかけて、
`seed`で種を決めた抽選）で選びます。`temperature: 0`は、常に最も確からしいトークンを取ります。`grammar`は
出力が従うべきGBNF文法で、小さなモデルでも、結果を形（リストからの選択、JSONなど）に収めるために使います。

`on_text`は、テキストが生成されるたびに、その断片を渡されて呼ばれます。これが投げたものは、生成を止めて、
そのまま上に伝わります。Ctrl+Cも生成を止め、`Interrupted`になります。

```culebra
# doctest: skip — GGUFのモデルファイルと、Llama入りのビルドが要る
let m = Llama.load("model.gguf")
let pieces = []
let r = m.generate("The capital of France is", max_tokens: 8, on_text: |t| pieces.push(t))
IO.println(r.text == pieces.join(""))  # => true
let verdict = m.generate("Is the sky blue? ", grammar: 'root ::= "yes" | "no"').text
```

`cache`の既定はfalseで、呼び出しごとに空のキャッシュから始めます。同じプロンプトと設定なら、それまでに何回
呼んでいても同じテキストになります（同じ機械の、同じバックエンドで）。キャッシュがすでに持っているプロンプトは、
最後の1トークンだけを再デコードするため、全体を一度にデコードした場合と末尾の桁で違い、プロンプトによっては
貪欲な答えまで変わります。`cache: true`は前の呼び出しのキャッシュを使い、履歴が伸びていく会話では速くなります。

### `model.chat(messages, max_tokens=nil, stop=nil, temperature=nil, seed=nil, grammar=nil, cache=false, on_text=nil) -> Object`

`generate`と同じで、`messages`（`{role:, content:}`の`Array`。`role`は`"system"`、`"user"`、`"assistant"`）を、
先にモデル自身のチャットテンプレートに通します。llama.cppが適用できるテンプレートは約50種の固定の
一覧だけで、テンプレートを持たないモデルや、一覧にないテンプレートのモデルは、その旨の`LlamaError`になります
（メッセージを連結してそのまま送ることはしません）。そのようなモデルでは、プロンプトを自分で組み立てて
`generate`を呼んでください。

### `model.format_chat(messages) -> String`

チャットテンプレートが`messages`から作るプロンプトです。`generate`や`count_tokens`に渡せます。

### `model.count_tokens(text) -> Long`

`text`が、このモデルの数え方で何トークンかを返します。

### `model.n_ctx() -> Long`

モデルが得たコンテキストの大きさです。頼んだ`n_ctx`より大きいことがあります。閉じたモデルでは0です。

### `model.device() -> Object`

モデルがどこで動いているかです。読み込んだときに決まります。

| フィールド | |
|---|---|
| `backend` | `"vulkan"`、`"metal"`、`"cpu"`のどれか |
| `name` | GPUの名前（`"NVIDIA GeForce RTX 3090"`）。モデルを複数のGPUに分けて載せたときは、名前を`", "`でつないだもの。CPUなら`"CPU"` |
| `reason` | モデルがGPUにあれば`nil`。そうでなければ理由で、`"gpu: false"`、`"built without GPU support"`、`"no Vulkan driver"`（この機械にVulkanのローダーがない）、`"no Vulkan device"`（ローダーはあるが、使えるGPUがない）、`"no Metal device"`（macOSで、Metalが使えるGPUがない）のどれか |

```culebra
# doctest: skip — GGUFのモデルファイルと、Llama入りのビルドが要る
let m = Llama.load("model.gguf")
let d = m.device()
if d.reason != nil {
  IO.println("running on the CPU: {d.reason}")
}
```

VulkanはGPUのドライバに含まれています。Windowsではどのメーカーのドライバも一緒に入れ、Linuxでは
NVIDIAのドライバと、AMDとIntelのGPU向けのMesaが持っています。サーバーやコンテナには、どれも入っていない
ことがよくあります。`reason`ごとに入れるものは次のとおりです（LinuxのコマンドはDebianとUbuntuの場合）。

| `reason` | 入れるもの |
|---|---|
| `"no Vulkan driver"` | Windows：GPUメーカーのドライバ。Linux：Vulkanのローダー（`sudo apt install libvulkan1`。たいていのデスクトップには入っています） |
| `"no Vulkan device"` | GPUメーカーのドライバ。LinuxのAMDかIntelのGPUなら`sudo apt install mesa-vulkan-drivers` |
| `"no Metal device"` | 入れられるものはありません。MetalがGPUを使えないMacです（仮想マシンなど） |
| `"built without GPU support"` | 機械に入れるものはありません。このculebraがGPUのバックエンドなしでビルドされています |

### `model.close()`

モデルを解放します。ハンドルがスコープを抜けたときも解放されます。2回閉じても構いません。閉じたモデルへの
呼び出しは`LlamaError`です。`on_text`のコールバックは生成中のモデルを閉じられず、そこでの
`close()`は`ValueError`になり、生成もそこで終わります。

### エラー

| 状況 | エラー |
|---|---|
| モデルを読み込めない（ファイルがない、GGUFでない、メモリ不足）、CPUにAVX2がない | `LlamaError`（理由つき） |
| モデルが閉じている | `LlamaError` |
| コールバック`on_text`の中での`close()`、または`n_slots`を超える呼び出し | `ValueError` |
| プロンプトと`max_tokens`がコンテキストに収まらない | `LlamaError` |
| 使えるチャットテンプレートがない | `LlamaError` |
| 型の違う引数 | `TypeError` |
| 範囲外の値（`n_ctx`、`max_tokens`、`temperature`、`seed`、role） | `ValueError` |
| 生成中のCtrl+C | `Interrupted` |

含まないもの: ツール呼び出し（形の決まった結果には`grammar:`を使います）、画像と音声、埋め込み。

## 45. `Kauai`

> **Status: Draft.** リリースまでに、言語とAPIが変わることがある。

`Kauai`は、Kauaiで書いた曲を演奏します。Kauaiはバンドの演奏をそのまま
書き表すための言語で、コードとメロディに加えて、バンドがそれにどう伴奏を
付けるかをgrooveとして書きます（[Kauai言語仕様](kauai/language.ja.md)）。曲は
まず全体を読み込んで検査し、それから`Audio`のruntimeに渡します。runtimeは、音声ストリーム
自身のクロックに合わせて各音を`tone`のチャンネルで鳴らし、外部の楽器の音は、
プログラムが用意した音声をサンプルとして重ねます。
Kauaiのコマンドライン`kauai song.kau`は、プログラムを書かずに曲のファイルを
再生します（リポジトリの`kauai/README.md`）。

| 関数 | 動作 |
| --- | --- |
| `Kauai.new(text: String, voices = nil, drums = nil)` | 文字列から曲を作る。ほかのファイルは取り込めない |
| `Kauai.load(path: String, voices = nil, drums = nil, dir = nil)` | 曲のファイルと、そこから`use`しているファイルを読み込む。読み込み元はディスクか、`dir`（任意の`Dir`、または`exists(name)`と`read(name)`を持つオブジェクト） |
| `Kauai.parse(text: String)` | 書いたとおりの曲の楽譜と、バンドが小節ごとに弾く音を素のデータで返す。`new`と同じように読んで検査し、音声は作らない（[楽譜をデータとして読む](kauai/language.ja.md#楽譜をデータとして読む)） |
| `Kauai.parse_file(path: String, dir = nil)` | 同じことを、曲のファイルと、そこから`use`しているファイルについて行う。読み方は`load`と同じ |
| `Kauai.instrument(entry, drum: Bool = false, name: String = "instrument")` | `voices:`（`drum: true`なら`drums:`）の項目をKauaiと同じように読み、`{call, make, hears, knobs, weigh}`を返す。楽器を包んだり中継したりするプログラム向け（[つまみと重み付け](kauai/language.ja.md#つまみと重み付け)） |

曲に誤りがあると`KauaiError`になり、メッセージにはファイル名と行番号が付きます。
曲のオブジェクトには`play()`、`stop()`、`volume(v)`、`playing()`、
`reached(mark)`、`prepare()`、`length()`、`about()`、`events()`があり、音声デバイスで
実際に鳴っているかどうかに関係なく、自分で経過時間を管理します。詳しくは仕様の
[10章](kauai/language.ja.md#10-culebra-から再生する)を参照してください。

```culebra
let song = Kauai.new(`
band Solo {
  voice Lead  pulse  plays melody  vol 20
}
song Tune {
  tempo 120
  band Solo
  melody in C5..B5
  Theme
}
section Theme {
  C  e4 g c'2
}
`)
println(song.length())  # => 2.0
song.play()
```

## 46. `Synth`

> **Status: Draft.** リリースまでに、APIが変わることがある。

`Synth`は、音を式として書きます。`Synth.sine(440.0) * 0.2`は部品の式で、
グラフを持たない値です。`render`が式をたどって、それが表す`Audio.Graph`を
組み立て、計算します。部品は作ったあと変わらないので、式を取っておいたり、
使い回したり、組み合わせたりできます。メソッドの受け手が、その入力です
（`saw(110.0).lowpass(800.0)`は、ノコギリ波をフィルタに通す）。分割代入の
`let`で取り込めば、`Synth.`を書かずに済みます。

```culebra
let {sine, saw, line, env, render} = Synth
let sweep = sine(line(980.0, 20.0, 1.0, curve: -4.0)) * env([0.0, 0.2, 0.0], [0.01, 1.0])
let samples = render(sweep, 1.01)
println(samples.size())  # => 44541
let pad = saw(110.0).lowpass(800.0, q: 2.0) * 0.2
println(render(pad, 0.5).size())  # => 22050
```

部品が読む値（波の`freq`、`feedback`、`phase`、フィルタの`cutoff`、遅延の
`time`、弦の`freq`と`ring`、`drive`の`gain`、`impulse`と`lfnoise`の`freq`、
`dust`の`density`、`latch`の`trigger`、音量）は、数、部品、
エンベロープ、またはそれらの配列（要素ごとに1チャンネル。下の説明）を受け取ります。数はそのまま値に、エンベロープは時刻0からの
値の変化になります。部品を渡すと、信号そのものが値になります。グラフの
`connect`のように基準値へ足すのではないので、`sine(330.0) * (0.5 + 0.5 *
sine(5.0))`は、0から1の間で揺れるトレモロです。同じ値を2回使うと、
グラフの部品と同じく1つの部品になります。`let a = sine(440.0)`のあとの
`a + a`は1つの波を2回足したもので、`sine(440.0) + sine(440.0)`は波を2つ
作ります。数が部品の範囲を外れているかは、`render`がそのサンプルレートで
グラフを組み立てるときに、グラフ自身が検査し、グラフの`ValueError`になります。

| 関数 | 動作 |
| --- | --- |
| `Synth.wave(kind = "sine", freq = 440.0, feedback = 0.0, phase = 0.0)` | -1から1の波。`Audio.Graph`の`wave`と同じで、`"sine"`、`"saw"`、`"square"`、`"triangle"` |
| `Synth.sine(freq = 440.0, phase = 0.0, feedback = 0.0)` | `wave("sine", ...)`。`phase`に部品を渡すとFM、`feedback`は自分自身への帰還 |
| `Synth.saw(freq = 440.0, phase = 0.0)` / `square` / `triangle` | その種類の`wave` |
| `Synth.noise(seed = 1)` | -1から1のホワイトノイズ。同じ`seed`からは同じノイズ |
| `Synth.pulse(freq = 440.0, width = 0.5)` | -1から1のパルス波。各周期の`width`（0より大きく1より小さい。エンベロープでなく部品で動かせる）の間だけ高く、跳びは`square`と同じくなめらかにする。`width`が0.5なら`square` |
| `Synth.impulse(freq = 1.0, phase = 0.0)` | `Audio.Graph`の`impulse`。周期ごとに最初のサンプルだけ1。`phase`は始まりの時点で過ぎている周期の割合（0以上1未満。ラジアンではない）。`freq`が0なら、`phase`が0のときに始まりで1回だけ |
| `Synth.dust(density, seed = 1)` | `Audio.Graph`の`dust`。ランダムなサンプルに出る、0から1のインパルス。1秒あたり平均`density`個 |
| `Synth.lfnoise(freq, kind = "step", seed = 1)` | `Audio.Graph`の`lfnoise`。1秒に`freq`回、-1から1の新しい数を選び、保つ（`"step"`）、直線で進む（`"linear"`）、曲線で進む（`"cubic"`） |
| `Synth.mix(parts: Array)` | 部品を足し合わせる（数とエンベロープは、その値の信号。束はチャンネルごと）。`mix`を取り込めば`[a, b].mix()`とも書ける |
| `Synth.feedback(f)` | ループ。`f(x)`が式を返し、`x`はその式の出力を表す。式は`x`を遅延を通して聞く（`x.delay(t)`は`t`秒前の出力）。ループごとに自分の`x`を持つので、入れ子にできる。`x`から出力まで遅延を通らない道があれば、ここで`ValueError`。`x`を式の外で使うと、`render`のときに`ValueError` |
| `Synth.env(levels: Array, times: Array, curve = 0.0)` | エンベロープ。`levels`を、長さ`times`秒の区間でつなぎ、最後の値を保つ。`curve`は0（直線）、曲げる数`c`（区間の`x`の位置で`l0 + (l1 - l0) * (1 - exp(c * x)) / (1 - exp(c))`。負なら初めに速く、正なら初めにゆっくり動く）、`"exp"`、または区間ごとのそれらの配列 |
| `Synth.line(lo, hi, dur, curve = 0.0)` | `env([lo, hi], [dur], curve)` |
| `Synth.xline(lo, hi, dur)` | `env([lo, hi], [dur], "exp")`。値は`lo * (hi / lo) ^ (t / dur)`で、2つは同じ符号で0でない |
| `Synth.perc(attack, release, peak = 1.0, curve = -4.0)` | `env([0, peak, 0], [attack, release], curve)`。打つ音のエンベロープ |
| `Synth.adsr(attack, decay, sustain, release, peak = 1.0, curve = -4.0)` | ゲートつきのエンベロープ。`peak`まで上がり、`sustain * peak`まで下がり、離すまでそこに留まり、`release`秒で0まで下がる。`e.hold(secs)`は、始まりから`secs`秒で離す（その時点の値から下がる）。離す時刻がないままでは、ノートオフが離す`Voices`か`Mono`の中でだけ使え、それ以外では`ValueError` |
| `Synth.control(name, init, lo = nil, hi = nil)` | `name`という名前の値。`play`が返すハンドルで設定するまでは`init`（`lo`と`hi`があれば、その範囲に収め、`init`もその中）。1つの式の中の同じ名前の`control`は同じ値で、同じ引数で作る |
| `Synth.velocity()` | `Voices`のビルダーの中で、声のノートのベロシティ（0〜1）。ノートオンのたびに設定される（下記） |
| `Synth.play(expr, wait = true, secs = nil) -> SynthHandle` | 式（または下の`Voices`）を、`secs`まで、なければ自然な終わり（下の説明）まで鳴らす。`wait`なら終わってから戻り、`wait: false`ならすぐ戻って、終わるか止めるまで鳴り続ける（`Voices`は、ノートが来うるので止めるまで）。自然に終わらない音（発振器、ループ、押さえたままのノート）は`secs`か`wait: false`が要り、なければ`ValueError`。2チャンネルの束は左右で鳴る（下の説明）。デバイスがなければ、鳴らさずにすぐ戻る |
| `Synth.lowpass(x, cutoff = 1000.0, q = 0.707, rate = nil)` / `highpass` / `bandpass` | 部品には、その名前のメソッド。サンプル（数の配列）には`Audio.filter(x, kind, cutoff, q, rate)`（`rate`が`nil`なら44100）。部品のサンプルレートは`render`か`play`が決めるので、部品に`rate`を渡すと`ValueError`（下の2つも同じ） |
| `Synth.resonate(x, modes: Array, dry = 0.0, rate = nil)` | 部品には`x.resonate(modes, dry)`、サンプルには`Audio.resonate(x, modes, dry, rate)` |
| `Synth.envelope(x, gain, rate = nil)` | 部品には`x * gain`、サンプルには`Audio.envelope(x, gain, rate)`（`gain`は`(at, value)`のエンベロープ） |
| `Synth.hz(note) -> Float \| SynthPart` | ノート番号の周波数。69が440 Hzで、半音は1オクターブの12分の1。部品かエンベロープを渡すと、Hzの信号を返す（`sine(hz(60.0 + sine(5.0) * 0.3))`は0.3半音のビブラート） |
| `Synth.db(x) -> Float \| SynthPart` | デシベルを音量の倍率にする。0が1.0、-6がおよそ0.5。部品かエンベロープを渡すと、信号を返す |
| `Synth.select(cond, a, b)` | `cond`が0より大きいところで`a`、そうでないところで`b`。`Audio.Graph`の`select`と同じ。どれも数、部品、エンベロープ、配列のいずれか |
| `Synth.render(expr, seconds = nil, rate = 44100, channels = 1) -> Array` | 式（部品、エンベロープ、`Voices`）の最初の`seconds`秒。`Audio.Graph`の`render`と同じに計算する。`seconds`を省くと自然な終わり（下の説明）まで描き、自然に終わらない式は`ValueError`。`channels: 2`なら`[左, 右]`（下の説明） |

| 部品のメソッド | 動作 |
| --- | --- |
| `p.lowpass(cutoff = 1000.0, q = 0.707)` / `highpass` / `bandpass` | `p`を、その種類の`Audio.filter`のフィルタに通す |
| `p.filter(kind, cutoff = 1000.0, q = 0.707)` | 同じことを、種類（`"low"`、`"high"`、`"band"`）を渡して行う |
| `p.delay(time = 0.0)` | `time`秒（0から1）前の`p` |
| `p.pluck(freq = 220.0, ring = 2.0)` | `p`で弾いた`Audio.pluck`の弦 |
| `p.resonate(modes: Array, dry = 0.0)` | `p`を、`Audio.resonate`の共鳴の束に通す |
| `p.drive(gain = 1.0)` | `p`に`gain`を掛けてtanhに通す。`Audio.Graph`の`drive`と同じ |
| `p.limit(ceiling = 0.9, release = 0.2)` | `p`を`ceiling`以下に保つ。`Audio.Graph`の`limit`と同じ |
| `p.range(lo, hi)` | -1から1の信号を、`lo`から`hi`へ直線で写す。`lo + (hi - lo) * (p + 1) / 2` |
| `p.exprange(lo, hi)` | -1から1の信号を、`lo`から`hi`へ、一歩ごとに同じ比で増える曲線で写す（音の高さやcutoffの聞こえ方に合う）。`lo * (hi / lo) ^ ((p + 1) / 2)`。2つは有限で、同じ符号で、0でない |
| `p.lag(time)` | `Audio.Graph`の`lag`のように、`p`をなめらかに追わせる。段差の60 dBを`time`秒で詰め、`p`の始まりの値から始まる。0なら`p`そのもの |
| `p.decay2(attack, decay)` | `p`のインパルスを、約`attack`秒で立ち上がり`decay`秒で60 dB下がるエンベロープにする（0 < `attack` < `decay`）。`decay`秒の`Audio.Graph`の`decay`から、`attack`秒のものを引いたもの。山は1より低く、2つが離れるほど1に近い |
| `p.clip(lo, hi)` | `lo`から`hi`の間に収めた`p` |
| `p.abs()` | `p`の大きさ |
| `p.exp()` | eの`p`乗 |
| `p.log()` | `p`の自然対数。`p`が1e-12より小さいところ（0以下も含む）は1e-12とみなす。`Audio.Graph`の`log`と同じ。`p.abs().log() * (20.0 / Math.log(10.0))`は、`p`の大きさをデシベルで表したもの |
| `p.gt(x)` / `p.lt(x)` | `p`が`x`（数、部品、エンベロープ、配列）より大きい（小さい）ところで1、そうでないところで0。`Audio.Graph`の`above`と`below`と同じ。`select`、`latch`（0より大きくなるとトリガーになる）、`*`と組み合わせると、音を切り替えられる |
| `p.round(step)` | `p`を`step`（0より大きい数）の倍数に丸める。`Audio.Graph`の`round`と同じ。`p.round(0.25)`は、-1から1を9段階にする |
| `p.latch(trigger)` | `trigger`が0以下から正に変わった最後の時点の`p`を、次にそうなるまで保つ。`Audio.Graph`の`latch`と同じで、最初に変わるまでは0。`p.latch(impulse(4000.0))`は、各サンプルを4分の1ミリ秒ずつ保つ |
| `p.mix()` | 束のチャンネルを足して1つの部品にする。部品はそのまま |
| `p.pan(pos)` | `p`を、-1（左）から1（右）の`pos`に等パワーで置いたステレオ。左はsin((1 - pos)π/4)倍、右はsin((1 + pos)π/4)倍で、0なら左右とも約0.707倍。2チャンネルの束は、各チャンネルを自分の側で絞る。`pos`は-1から1の数（範囲の外は`ValueError`）、または部品かエンベロープで、-1..1に収める |
| `p.reverb(mix = 0.33, room = 0.5, damp = 0.5)` | `p`を部屋に置いたステレオ。チャンネルの和を左右それぞれの部屋（`Audio.Graph`の`room`）に入れ、各側は乾いた音（1チャンネルなら左右とも）の`1 - mix`と、自分の部屋の`mix`の和。`room`（0から1）は響きの長さ、`damp`（0から1）は高い音が消える速さで、部品かエンベロープで動かすと0..1に収める。`mix`は0から1の数で、0なら部屋を作らない。3チャンネル以上の束は`ValueError` |
| `p + x`、`p - x`、`p * x`、`p / x`、`-p` | 部品の和、差、積（音量）、商。右は数、部品、エンベロープ、配列。`+`、`-`、`*`、`/`は、数、エンベロープ、配列が左でもよい（`2.0 - p`）。部品かエンベロープで割ると、それが0か、商があふれるほど0に近いところは0（`Audio.Graph`の`divide`と同じ）。数で割ると、その逆数を掛ける音量になり、0なら`ValueError` |
| `n ** p` | 数`n`（0より大きい有限の数。それ以外は`ValueError`）の`p`乗。`2.0 ** (p / 12.0)`は、`p`半音分の周波数の比 |

値や部品の場所に配列を渡すと、要素ごとに1チャンネルになり、作られるものは束
（チャンネルごとの部品）です。1チャンネルのものは、各チャンネルに渡ります。
`sine([440.0, 660.0]) * [0.2, 0.1]`は、それぞれの音量の2つのサイン波で、
`saw([110.0, 110.77]).mix()`は2つのノコギリ波の和です。要素が1つの配列は、
その1つの部品です。束は、部品が持つ
メソッドを、チャンネルごとにすべて持ちます。チャンネルの数が違うものを同時に
渡すと（`sine([440.0, 660.0]) * [0.2]`）`ValueError`で、3チャンネル以上の束は`.mix()`で
1チャンネルにしてから、鳴らしたり`render`したりします。部品を作るときの、
値でない数（時間、`lo`と`hi`、種類、seed）は全チャンネルで同じです。乱数を引く部品
（`dust`、`lfnoise`）は、チャンネルごとに`seed`にチャンネルの番号を足した種から
引くので、`dust([5.0, 5.0])`の2つは同じ時刻に鳴りません。

```culebra
let {saw, sine, line, feedback, render} = Synth
let detuned = saw([110.0, 110.77, 109.4]).mix() * 0.1
println(render(detuned, 0.5).size())  # => 22050
let blip = sine(800.0) * line(1.0, 0.0, 0.05)
let echo = feedback(|x| blip + x.delay(0.3) * 0.6)
println(render(echo, 1.0).slice(13230, 15435).map(|v| Math.abs(v)).max() > 0.5)  # => true
```

2チャンネルの束はステレオです。`play`は左と右で鳴らし、
`render(expr, seconds, channels: 2)`（ハンドルの`render`も）は`[左, 右]`を返します。
`Audio.decode`が返し、`Audio.Sound.new`が受け取るのと同じ形です。
`sine([440.0, 660.0])`は左が440 Hz、右が660 Hzで、1チャンネルを2チャンネルに足すと
両方へ入ります。1チャンネルを`channels: 2`で描くと左右に同じサンプルが入り、
2チャンネルは`channels: 2`でだけ描けます（`channels: 1`なら`ValueError`）。
`p.pan(pos)`は1チャンネルから等パワーで左右の組を作るので、`p.pan(0)`は、左右とも
全音量で鳴る`p`だけのときより3 dB小さくなります。デバイスはストリームの中央を左右とも
全音量の0.6875倍で鳴らすので、`p.pan(-1)`は左で0.6875、`Audio.Sound`の`pan(-1)`は1.0で、
約3.3 dBの差があります。ステレオをモノにする方法は2つあり、`.mix()`はチャンネルを足し
（`pan(0)`の音は元の部品の1.414倍に戻る）、Kauaiの曲はステレオの`Audio.Sound`を左右の平均
で鳴らします。`Voices`の`builder`は2チャンネルを返してよく、声のゲートは左右で1つです。
ループ（`feedback`）は1チャンネルです。

```culebra
let {saw, sine, mix, render} = Synth
let wide = mix([saw(110.0).pan(-0.5), saw(110.77).pan(0.5)]) * 0.1
let sides = render(wide, 0.5, channels: 2)
println((sides.size(), sides[0].size()))  # => (2, 22050)
println(render(sine(440.0).pan(-1.0), 0.01, channels: 2)[1].all(|v| v == 0.0))  # => true
let sound = Audio.Sound.new(sides)  # ステレオのSound
```

音の自然な終わりは、出力がそれ以降ずっと0になる時刻です。積は、因子のうち最初に
終わるもので終わり（0で終わるエンベロープはそこで、0はすぐに）、和は最後に
終わるもので終わります。遅延は最も長い遅れの分、弦は`ring`の分、共鳴は最も
狭いモードが60 dB減衰する分だけ、余韻が続きます（フィルタは、最も低い`cutoff`での
幅`cutoff / q`のモードとして数え、それが0ならその時の値を保つので終わりません。信号で動く`cutoff`は余韻を足しません）。
lagとdecayはその時間の分、roomは最も大きいsizeでの響きが60 dB下がる分（最も長い櫛形フィルタが1周ごとに帰す分で減り、続いて最も長い全域通過が鳴る分。0.5で1.6秒）だけ続き、大きさ（`abs`）と丸め（`round`）と、0を含む範囲の`clip`は
入力と一緒に終わります。商も入力と一緒に終わり（0を何で割っても0）、比較と`select`は2つのうち遅く終わる方で終わり、
`exp`、`log`、数の部品乗は終わりません。latchは最後に取った値を保つので、トリガーが一定の`freq`の
`impulse`なら、入力が終わってからその2周期後（それまでに0を取る）に終わり、ほかのトリガーでは
終わりません（後ろに`* perc(...)`を掛ければ、そこで終わります）。impulseとdustは、`freq`や`density`が0なら終わり、
lfnoiseは終わりません。ループは、終わりを決められないまま鳴り続けます。`play`は、待たずに鳴らした
音を、ハンドルを誰も持たなくても鳴らし続け、終わったあとの次の`play`で手放します。
`secs`を渡すと、その時刻からはGraph自身の時計で無音になります。
`render`も、`seconds`を省くと同じ終わりまで描くので、`perc`や`pluck`で
減衰する音は、長さを書かずに`Audio.Sound`にできます。Kauaiの外部の楽器は、音の
高さごとに音を1つ作り、音符の長さを受け取らないので、この形で書けます
（[Kauai言語仕様の10章](kauai/language.ja.md#10-culebra-から再生する)）。

```culebra
let {noise, perc, hz, render} = Synth
let plucked = {
  note: |pitch, params| Audio.Sound(render(noise() * perc(0.001, 0.01) |> pluck(hz(pitch), ring: params.ring))),
  knobs: {ring: {default: 0.5, min: 0.1, max: 2.0}},
}
println(render(noise() * perc(0.001, 0.01) |> pluck(220.0, ring: 0.5)).size())  # => 22535
```

| ハンドルのメソッド | 動作 |
| --- | --- |
| `h.stop()` | 止める |
| `h.playing() -> Bool` | 止めておらず、まだ終わっていない |
| `h.ends()` | 自然に（または`secs`で）終わる時刻。始まりからの秒数で、終わらなければ`nil` |
| `h.now() -> Float` | いま行う変更が、その時計のどこに入るか |
| `h.set(name, v, secs = 0.0, at = nil)` | `control`の`name`を、`at`（`nil`ならいま）から`v`にする。`secs`が0より大きければ、その秒数をかけて直線で動かす。過ぎた時刻は、`Audio.Graph`の値と同じく、いまになる |
| `h.render(seconds, channels = 1) -> Array` | 最初の`seconds`秒。それまでに行った変更を含む。`channels: 2`なら`[左, 右]` |

```culebra
{
  let {*} = Synth
  let h = sine(control("freq", 440.0)) * perc(0.01, 1.0) |> play(wait: false)
  println(h.ends())  # => 1.01
  h.set("freq", 660.0, at: 0.5)
  h.stop()
}
```

`Synth.Voices(count, builder)`はノートを鳴らします。`builder(freq)`は、声の
`freq`（ノートごとに設定されるHzの信号）に対する式を返し、`Voices`を作る
ときに声の数だけ呼ばれます。ノートオンは、声のエンベロープを最初の値
から始め、ゲートつきのもの（`adsr`）はノートオフまで保ってから、その時点の値
から下がります。ノートは、鳴っている間ずっと空いている声に入り、なければ、
始まる時点で無音の声に入ってその声の次のノートまで鳴り（その前の5 msで
フェードアウトする）、それもなければ、鳴っているノートがいちばん早く始まった
声を5 msでフェードアウトさせて、そこに入ります。声は最初のノートまで無音で、
すべての声が共有する部品（ビブラートのように`builder`の外で作ったもの）は、
エンベロープも含めて先頭から動きます。`control`はどこで作っても全部の声で1つの値なので、
1回の`set`で全部の声が動きます。声のグラフはノートごとではなく1度だけ作るので、
状態を持つ部品は、その状態をノートからノートへ引き継ぎます。`freq.lag(t)`は
その声の前のノートから滑り（ポルタメント）、最初は声の最初のノートの高さから
始まります。`freq`がそこから始まるためです（グラフを作る時点でノートのない声は440 Hz）。
`Voices`は、作った順にかかわらず
ノートを時刻の順に持っているので（同じ時刻から始まる2つの`sequence`は声を
分け合う）、`render`と`play`はそのノートつきでグラフを作り、鳴らしている間に
作ったノートは、そのグラフの時計に合わせて、鳴っている音にも入ります。

`Synth.velocity()`をビルダーの中で呼ぶと、その声が鳴らすノートのベロシティ
（0〜1）になります。ノートオンのたびに`freq`と同じく設定される信号で、
ベロシティを渡さないノートでは1です。キャリアに掛ければ強く弾くほど大きく、
モジュレーターに掛ければ明るくなります。呼ぶたびに別の部品になり、声の
ビルダーが作ったものはすべて、その声のノートで設定されます。ビルダーの外で
作ったものや、`Voices`と`Mono`の外で鳴らすものは、`render`や`play`の時点で
`ValueError`です。

| `Voices`のメソッド | 動作 |
| --- | --- |
| `v.note_on(note, at = nil, velocity = 1.0)` | `note`（ノート番号。`hz(note)` Hz）を`at`秒から鳴らす。`nil`ならいま（鳴らしている`play`の時計、鳴らす前は0）。`velocity`（0〜1。それ以外は`ValueError`）は、声の`velocity()`が読む |
| `v.note_off(note, at = nil)` | `note`をいちばん長く鳴らしている声を、`at`から離す |
| `v.sequence(notes: Array, step, len = nil, at = nil)` | `at`から`step`秒おきに`notes`を鳴らし、それぞれ`len`秒（`nil`なら`step`）で離す。`nil`のノートは休符 |
| `v.ends()` | それまでに作ったノートが、余韻を含めて終わる時刻。押さえたままのノートがあれば`Math.inf` |
| `v.now() -> Float` | いま作るノートが始まる時刻 |

```culebra
let {sine, adsr, Voices, render} = Synth
let lead = Voices(4, |f| sine(f) * adsr(0.01, 0.1, 0.6, 0.2) * 0.2)
lead.sequence([60, 64, 67, nil, 72], step: 0.25, len: 0.2)
println(lead.ends())  # => 1.4
println(render(lead, 1.4).size())  # => 61740
```

```culebra
let {sine, adsr, Voices, velocity, render} = Synth
# 強く弾くほど大きく明るい：ベロシティをキャリアとモジュレーターに掛ける
let piano = Voices(4, |f| sine(f, phase: sine(f * 2.0) * velocity() * 2.0) * adsr(0.002, 1.0, 0.0, 0.2) * velocity() * 0.3)
piano.note_on(60, at: 0.0, velocity: 0.3)
piano.note_on(64, at: 0.5, velocity: 0.9)
println(render(piano, 1.0).size())  # => 44100
```

`Synth.Mono(builder, legato = true)`は、リードやウインドコントローラーのように、
1つの声を旋律として鳴らします。`builder(freq)`は`Voices`と同じく呼ばれ（1度だけ）、
`velocity()`はノートのベロシティを読みます。押さえている音を押した順に持ち、
最後の音が鳴ります。押さえたまま次のノートオンが来ると、声はその音へ移ります。
`legato`ならエンベロープはそのまま続き、ベロシティも最初の音のままです。
`legato: false`なら、声を5 msでフェードアウトしてからエンベロープを始め直します。
鳴っている音を離すと、同じやり方で、まだ押さえている最後の音へ戻り、最後の音を
離すと、ゲートつきのエンベロープを離します。ひとりでに終わった音（`perc`）は、
どちらでも次のノートで始め直します。`freq.lag(t)`は音から音へ滑ります。
`Voices`と同じく、作った順にかかわらずノートを時刻の順に持ち、`render`、`play`、
箱で鳴らせます。

| `Mono`のメソッド | 動作 |
| --- | --- |
| `m.note_on(note, at = nil, velocity = 1.0)` | `note`を`at`秒から押さえて鳴らす（`nil`なら`Voices`と同じくいま）。`velocity`は0〜1、それ以外は`ValueError` |
| `m.note_off(note, at = nil)` | `note`を`at`から離す。鳴っている音なら、まだ押さえている最後の音へ戻る |
| `m.held() -> Array` | 時刻がいちばん遅いノートの後に押さえている音を、押した順に。最後に押した音が鳴るので、最後の要素が声の受け持つ音。音が消えても（`perc`）、押さえているあいだは残る |
| `m.sequence(notes: Array, step, len = nil, at = nil)` | `Voices`と同じ。`len`が`step`より長ければ音がつながる（レガート） |
| `m.ends()` | それまでに作ったノートが、余韻を含めて終わる時刻。押さえたままの音があれば`Math.inf` |
| `m.now() -> Float` | いま作るノートが始まる時刻 |

```culebra
let {sine, adsr, Mono, render} = Synth
let lead = Mono(|f| sine(f.lag(0.03)) * adsr(0.01, 0.1, 0.6, 0.2) * 0.2)
lead.note_on(60, at: 0.0)
lead.note_on(67, at: 0.5)  # 60を押さえたまま：音高が滑って移る（レガート）
println(lead.held())  # => [60, 67]
lead.note_off(67, at: 1.0)  # 60へ戻る
lead.note_off(60, at: 1.5)
println(lead.ends())  # => 1.7
println(render(lead, 1.7).size())  # => 74970
```

`Synth.Proxy(fade = 0.05)`は、鳴らしたまま音を入れ替える箱で、ほかの式が読む
信号でもあります。`box.set(expr)`は箱が鳴らすもの（部品、エンベロープ、
`Voices`）を決めます。`expr`は箱のバスへ鳴り、箱がそれまで鳴らしていた音は
`fade`秒の直線でフェードアウトし、`expr`は同じ秒数でフェードインします。自分で
終わる音は全音量で始まるので、打つ音の立ち上がりは鈍りません。`box.play()`は
箱をデバイスで聞き（最初の`set`より前なら、その`set`から）、`box.stop()`は
鳴っている音をフェードアウトさせ、聞くのをやめて、次の`set`まで箱を空にします
（また聞くには`play()`）。最初の`set`が箱のチャンネル数を決めます。
ステレオの箱は1チャンネルの音を左右に鳴らし、1チャンネルの箱に2チャンネルの
音は`ValueError`です。`box.control(name, v)`は、箱が鳴らしている音のコントロール
`name`を今`v`にし（その音にあれば）、値を覚えます。後の`set`の同じ名前の
コントロールは`v`から始まります。鳴っている音にない名前も覚えます。

ほかの式の中の箱は、箱が鳴らしているものを、鳴らしながらバスから読みます
（`pad.set(saw(110.0 + lfo * 5.0))`の`lfo`が箱）。箱の中身を入れ替えると、
読む側にはそのフェードがそのまま聞こえ、読む側のグラフは作り直しません。箱は
部品のメソッドと演算子を持ち（`lfo.range(200.0, 800.0)`、`0.5 * lfo`）、最初の
`set`より前に読むと`ValueError`です。箱を読む式は自分では終わらない音として
鳴り、その`render`（ハンドルのものも）は`ValueError`です。鳴らしてはじめて
聞こえます。互いを読み合ってループになる箱は、ループを閉じる`set`が拒みます。
入れ替えられた音は、そのときから箱を読まないので、その間に読んでいた箱を
`set`できます。

失敗した`set`（組み立てられない音、1チャンネルの箱に2チャンネル、箱を通る
ループ、同時に鳴らせる数を1つ越えるグラフ）は、箱をそのままにします。聞いている
箱は、音と、それを聞くグラフの2つを鳴らし、フェードアウトの間はもう1つ鳴らします。
フェードアウトし終えた音は、次の`play`か`set`が手放すまで、無音のままグラフを
持ちます。どれも同時に鳴る64のグラフに数えます。鳴っている箱を捨てても、
`wait`なしで鳴らした音と同じく鳴り続けます。もう一度`set`した`Voices`は、
2回目の`play`と同じくグラフを作り直し、ノートを新しいグラフの先頭から組みます。
`fade`が0以上の有限の数でなければ`ValueError`です。

| `Proxy`のメソッド | 動作 |
| --- | --- |
| `box.set(expr)` | `expr`を箱へ鳴らし、前の音を`fade`秒でフェードアウトさせ、`expr`はフェードインする（自分で終わる音はすぐ全音量） |
| `box.play()` | 箱をデバイスで聞く。今から、または最初の`set`から |
| `box.stop()` | 鳴っている音を`fade`秒でフェードアウトさせ、聞くのをやめて箱を空にする。空の箱では何もしない |
| `box.control(name, v)` | 鳴っている音のコントロール`name`を`v`にし、後の`set`の音でも最初から`v`にする |

```culebra
{
  let {*} = Synth
  let lfo = Proxy()
  lfo.set(sine(5.0))
  let box = Proxy(fade: 0.05)
  box.set(saw(110.0 + lfo * 3.0).lowpass(800.0) * 0.2)
  box.play()
  lfo.set(sine(7.0))  # boxが読むビブラートが速くなる
  box.set(saw([110.0, 110.77]).mix().lowpass(1200.0) * 0.1)  # クロスフェード
  box.stop()
  lfo.stop()
}
```

`Synth`に名前のない処理は、これらの部品で書けば、部品と同じくオーディオスレッドで、
どのバックエンドでも同じに動きます。ループのない式は、グラフの部品と同じく
サンプルのブロックごとに計算します。`feedback`のループは1サンプルずつで、
`y.delay(0.0)`が1サンプル前の出力です。部品1つあたりの費用は、ブロックの数倍になります。
ループの外で1サンプル前を読むには、描くレート（`play`は44100）で`x.delay(1.0 / rate)`と書きます。

```culebra
let {saw, impulse, feedback, render} = Synth
let x = saw(220.0) * 0.8
let lowpassed = feedback(|y| x * 0.05 + y.delay(0.0) * 0.95)  # y = 0.05 x + 0.95 y[-1]
let slewed = feedback(|y| y.delay(0.0) + (x - y.delay(0.0)).clip(-0.01, 0.01))
let shaped = x - x * x * x / 3.0
let coarse = x.round(0.25).latch(impulse(4000.0))  # 9段階、1秒に4000サンプル
println(render(coarse, 0.01).size())  # => 441
```

ダイナミクス系の処理は、デシベルで表した音量と、そこから作る倍率で書きます。
コンプレッサは音量を追い、しきい値を超えた分を比率で下げます。ゲートは、音量が
しきい値より小さい間は音を閉じ、クリックしないように切り替えをなめらかにします。

```culebra
let {saw, sine, db, render} = Synth
let x = saw(110.0) * sine(0.5).abs()
let level = x.abs().lag(0.01).log() * (20.0 / Math.log(10.0))  # デシベル
let over = (level + 18.0).clip(0.0, 120.0)  # -18 dBを超えた分
let compressed = x * db(over * -0.75)  # 4:1
let gated = x * x.abs().lag(0.01).gt(0.1).lag(0.005)
println(render(compressed, 1.0).map(|v| Math.abs(v)).max() < render(x, 1.0).map(|v| Math.abs(v)).max())  # => true
println(render(gated, 0.01).all(|v| v == 0.0))  # => true
```

部品とサンプルの両方を受ける5つの関数は、名前を取り込めば、サンプルを部品と
同じようにつなげます。`samples.lowpass(800.0)`は
`Audio.filter(samples, "low", 800.0)`で、部品の`.lowpass`は部品自身のメソッドです。
それ以外を渡すと`TypeError`です。配列の組み込みの`filter`が先に呼ばれるので、
`filter`は含めていません。

```culebra
let {lowpass, envelope} = Synth
let tone = Audio.partials(0.5, [(0.0, 220.0)], [(0.0, [1.0, 0.5, 0.25])])
let shaped = tone.lowpass(800.0, q: 2.0).envelope([(0.0, 0.0), (0.01, 1.0), (0.5, 0.0)])
println(shaped.size())  # => 22050
```

エンベロープは、`t`秒の値を返す`e.at(t)`と、全体の長さを返す`e.duration()`を
持ちます。グラフの値は直線でしか動かないので、曲がった区間は20本の直線になり、
curve -4で振れ幅の0.5%以内に収まります。エンベロープの誤り（値が2つ未満、
`times`の長さが合わない、負の時間、0をまたぐ`"exp"`の区間）は、作るときに
`ValueError`になります。

```culebra
let {sine, xline, hz, render} = Synth
println(hz(69))  # => 440.0
println(xline(4000.0, 300.0, 3.0).at(3.0))  # => 300.0
let a = sine(220.0)
println(render(a + a, 0.001) == render(a * 2.0, 0.001))  # => true
```

## 47. `Page`

プログラムを動かしているページ。Playgroundのように、ブラウザのページがプログラムを動かしているときにある。`Page.socket()`はそのページへの接続を開き、[`Http.ws`](#httpwsurl---object)と同じ形のハンドルを返す: `send(msg)`、`receive()`、`try_receive()`、`set_timeout(ms)`、`for msg in socket`、`close()`、`is_open()`。[`Desktop.run`](#30-desktop--webview)のアプリのようにWebSocketでページに応えるプログラムは、同じコードで自分を動かしているページに応えられる。名前空間はどのビルドにもあり、プログラムを動かすページが無いところ（ネイティブ、JSPIの無いブラウザ）では`Page.socket()`が`IOError`を投げる。

| 関数 | 効果 |
| --- | --- |
| `Page.socket()` | ページのソケットを開いて返す。ページが無いとき、この実行のソケットが既に開いているときは`IOError` |

ソケットを開く前にページが送ったものは残らない。ページを待つ間（`receive()`、またはタイムアウト付きの`try_receive()`）はブラウザに制御を返し、ページからのメッセージで待ちが終わる。開いている[`MIDI`](#41-midi)の入力のメッセージでも終わり、そのとき`try_receive()`はタイムアウトの前に`Empty`を返すので、ページとMIDIの両方を読むループはどちらが来ても起きる。ページが去るとソケットは閉じたものとして読め（`receive()`は`nil`、`try_receive()`は`Closed`）、実行が終わるとページの側も閉じる。

```culebra
assert_throws("IOError", || Page.socket())
```

```culebra
# doctest: skip — needs a page in a browser
let page = Page.socket()
for msg in page {
  page.send("heard {msg}")
}
```

## 48. 設計上の注記

### 名前空間ファースト、グローバルは出力の3つだけ

ライブラリが追加する**グローバル名は、matcher一族と出力用の3つだけ**
です。それ以外の関数は`Math`, `IO`, `Random`, `Sys`のいずれかに属し
ます。名前空間にまとめてあるおかげで、ホストアプリケーションに埋め込ん
でも、スクリプトのグローバルスコープに名前が大量に現れることはありま
せん。

例外が`inspect` / `print` / `println`です。毎回`IO.inspect`と書くのは
負担が大きいので、この3つはグローバルにも束縛されます。指す関数値は
`IO`配下と同一なので重複はありません。matcher一族と違ってサブコマンド
単位ではなく、どのレーンでも束縛されるので、埋め込みで動かすプログラム
とスクリプトとで`println`の意味が食い違うことはありません。V8は同じ線を
別の位置に引いていて、エンジン自体は`print`を提供せず、`d8`シェルが
後付けで導入しています。

### 名前空間はファーストクラス値

すべてのstdlib名前空間（`Math`, `IO`, `FS`, `Random`, `Sys`,
`Tensor`, `JSON`）は`Object`です。変数に束縛したり、関数引数
として渡したり、コレクションに格納でき、そのバインディング経由
のメソッド呼出は直接呼出と同じ意味論を保ちます:

```culebra
let io = IO
io.inspect("hello")  # IO.inspect("hello") と同じ

fn run_with(ns, x) {
  ns.inspect(x)
}
run_with(IO, "via parameter")
```

両backendがこれを保証します。JIT/AOTのスローパスはruntime
ディスパッチャ（`stdlib_rt.h::kNsRows_*`）を経由し、構文的
ファストパス（`IO.inspect(x)`直接呼出）は従来のinline IR生成を
保ちます。

### 自由関数 vs メソッド

自由関数（名前空間内）は、無から値を構築する場合（`iota`,
`IO.input`）、複数の型に等しく適用される場合（`type_of`,
`to_string`）に使います。特定の型に関する操作はメソッド構文を
用いますが、その設計方針は言語仕様 §18（String/Array/Object
メソッド）を参照してください。

### エラー送出 vs `nil` 戻り値

回復不能な型エラー（`to_long('abc')`、存在しないファイルへの
`FS.read(...)`など）は例外送出を優先し、「見つかるかどうか」の
述語はセンチネルを返す方針です（`IO.input()`はEOFで`''`）。
`try`/`catch`なしでホットパスを簡潔に保つためです。

---

## 49. 未収録（将来検討）

### 重量級データ構造

`Set`と`Tuple`は言語組込みです（[`docs/language.ja.md`](language.ja.md)
参照）。`Deque`（§33）と`PriorityQueue`（§34）でキュー・ヒープの形は
カバーし、書き換えない辞書は`FST`（§38）が受け持ちます。ソート済み
map/treeはありません。順序が必要なら`Object`に`.sort()`/`.sorted()`
（言語仕様§18）を組み合わせてください。

### OS 拡張

生ソケットのTLSはありません（`Net`は平文で、TLSは [§15 Http](#15-http) が
自前で持ちます）。必要なら [§11 Proc](#11-proc) でサブプロセスに委譲して
ください。

---

関連: 言語仕様は [`docs/language.ja.md`](language.ja.md) にあります。
