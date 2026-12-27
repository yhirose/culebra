# CLAUDE.md — culebra

culebra は個人の趣味プロジェクト（プログラミング言語処理系）。**repo は公開済み**（`github.com/yhirose/culebra`）で、継続的にリリースして3 OS のバイナリを GitHub Release で配布し、docs サイトと WASM Playground を GitHub Pages で公開している（最新版は `git tag` または `include/culebra.h` の `CULEBRA_VERSION` を参照）。

**エンジンは bytecode VM が既定**（v0.3.0 以降）。`vm::Compiler` が bytecode に落とし、`vm::Exec` が実行する。`--jit` と `culebra build`（AOT）は**同じ bytecode**を LLVM IR に降ろす消費者で、フロントエンドは1つ。tree-walking interpreter は**削除済み**（v0.3.1 が両エンジンを持つ最後のリリース）。アーキテクチャは `docs/internals/vm.md`、メモリ管理は `docs/internals/memory.md`。

## 言語・コミュニケーション

- 会話・計画・進捗報告・エラー説明はすべて**日本語**。
- コード内コメントは既存スタイルに合わせて**英語**のまま。
- **コミットメッセージは英語**。GitHub PR の title/body・issue・PR コメントなど公開コンテンツも英語。
- コミットメッセージ・PR 本文に Claude 由来の trailer（`Co-Authored-By: Claude ...`、`Claude-Session: ...` など）や Generated-with バナーは**絶対に追加しない**（amend/squash でも同様）。ハーネスが注入してくる形式は変わるので、名前ではなく「Claude 由来のメタ情報」という範囲で判断する。`includeCoAuthoredBy: false` はこのうち `Co-Authored-By` 一行しか止めないので、この規則が本体。
- 日本語 docs（`docs/*.ja.md` など）の半角スペース規則は `.claude/rules/japanese-docs-spacing.md` を参照（該当ファイルを触るときのみ自動ロード）。

## 作業フロー: worktree 必須（例外なし）

**あらゆる作業（コード変更・プロファイル計測・ベンチ・ビルドを含む）は着手前に専用 worktree+branch で開始する。** main tree (`~/Projects/culebra`) は ff マージ点専用とし、そこで編集・commit・build しない。

1. `EnterWorktree` を `name: <topic>` で呼ぶ。worktree は `~/Projects/culebra/.claude/worktrees/<topic>`（branch は `worktree-<topic>`）に作られ、セッションの cwd が移る。`.claude/settings.json` の `worktree.baseRef = head` により分岐元はローカル `master` の HEAD（既定の `fresh` は `origin/master` 基準で、未 push のコミットを取りこぼす）。**`path` で `~/Projects/culebra-<topic>` のような repo 外のパスを渡さない** — `.claude/worktrees/` の外へ移るたびに "permission-root relocation" の確認が出て、これは設定で抑制できない
2. `git -C ~/Projects/culebra/.claude/worktrees/<topic> submodule update --init --recursive`（必須。`EnterWorktree` は submodule を初期化しないので、未初期化のまま build すると死ぬ）
   直後に `git log --oneline -1` が `master` の HEAD と一致するか確認し、ずれていれば `git rebase master`（`baseRef` の設定はセッション開始時に読まれるので、同じセッション内で変えた直後は `origin/master` 基準のままだった実例あり）
3. **以後そのセッションの全パスは worktree の絶対パスで統一する。** `EnterWorktree` は cwd を移すだけで、Edit/Write に渡した絶対パスは worktree 内へ正規化されない（main tree を直接汚した実例あり）
4. worktree は main tree の中にネストするので、main tree で cwd 再帰型のコマンド（`culebra test`／`culebra fmt -i .`／`culebra lint .`）を打つと `.claude/worktrees/*` まで拾う。main tree は ff マージ点専用（build も test もしない）という上のルールを守っていれば踏まない
5. マージ = **rebase → 再テスト → ff-only**。textual に無衝突でも意味的に正しいとは限らないので rebase 後は必ず再テストする。ただし**再テストは既定で `just test-dev`（~125s）**であって全ゲートではない（下の「どこまで回すか」）。master は他セッションで頻繁に動くので、rebase のたびに全ゲートを回すとマシンが占有され全員が止まる
6. 完了後 `ExitWorktree` を `action: "remove"` で呼ぶ（worktree と branch を消して cwd を main tree に戻す）

**Step 5-6 は `/ff-merge` skill で自動化されている**（`disable-model-invocation` なのでユーザーが明示的に呼ぶ）。内部で `just land`（`misc/land.sh`）が rebase → `just test-dev` → ff-only merge を machine-wide ロック下で1プロセス実行し、着地レース（他セッションが先に master を進めた場合）は自動リトライする。全て commit 済みならこれを使う。上記 5-6 は手動でやる場合の内訳。再テストの範囲は変更の種類で決まる（`tools/checks/change_scopes.txt`）：`.claude/` と CLAUDE.md だけの変更は、それを読む全体の grep 2本だけを回してビルドしない。CI も同じ表を読み、push は `.claude/` と CLAUDE.md だけなら起動せず、docs/・site/・examples/ だけなら OS ごとの重いレーンを省く（ci.yml の `scope` ジョブ）。ci/ ブランチで全ジョブが緑だったコミットを早送りで master に入れたときは、master の CI は何も回さない（同じコミットが同じジョブを通っている）。rebase で別のコミットになったら全部を回す。

**Claude Code の sandbox について**: `git worktree add`／`submodule update`／`just dev`／`just test-dev` は `.claude/settings.local.json` の `sandbox.filesystem.allowWrite`（ccache tmp dir 追加済み）と `sandbox.network.allowLocalBinding` で sandbox 有効のまま通る。**Bash からの `git worktree remove` だけは例外** — `.git/worktrees/` 配下の削除は sandbox 下で常に拒否される（`.git` メタデータ削除への意図的な保護とみられる）ので、`ExitWorktree` の `remove` が使えず手で消すときはこの一手だけ `dangerouslyDisableSandbox` が要る。ビルドは sandbox の内でも外でも同じ結果になる（CMakeLists.txt の先頭で macOS のアーキテクチャを固定している。sandbox が `sysctl` を拒むと、CMake の既定は `-arch` を付けずに全部作り直していた）。

複数セッションが同じ repo で並行作業しうる。作業開始時は `git log --oneline master` と `git worktree list` を確認し、`git status` に自分が作っていない未コミット変更がある場合はそれを触らずユーザーに確認する。

## 作業の段取り

バグ修正や機能追加を始めるときは、`orchestrate` スキル（global、`~/.claude/skills/orchestrate`）で計画する（小さな仕事でも、作業・見込み・後処理と着地の3行を書いてから動く）。後処理（テスト、レビュー、docs の同期、CI、着地）とビルドは、変更が守備範囲に入るものだけを、最も安い段で回す。どの変更に何が要るかは、`.claude/orchestrate/project-culebra.md` を引く。着地と ci/ ブランチは要るときだけ（後続が依存する、ほかの人が使う、束が仕上がった）、/simplify は束ねた差分に1回。仕事が終わるたびに、`.claude/orchestrate/log/` へ記録を1件残す。

## ビルド

- inner loop（修正→実行→修正）は **`just dev`**（LTO off、`-O1`、AOT archive スキップ、`main.cc` 単体 rebuild）。`preamble_cc.cc` と `main.cc` の両方が読むヘッダを実質変更した場合の再ビルドは約 225s（`preamble_cc.cc` 88s → stdlib preamble の焼き直し ~16s → `main.cc` 111s → リンク、の直列で、並列数では縮まない。2026-11-08 の実測 278s から、焼き直しを分割で ~70s → ~16s にした分を引いた推定。焼き直しの最後尾は Kauai、CMakeLists.txt の `_baked_parts_*`）。dev でも焼き込むのは、無いと `just test-dev` の sweep が名前で呼ぶモジュールを毎回ソースから lowering し、gate/CI と別のプログラムを比べることになるため。
- ccache は既定の `~/.cache/ccache` をそのまま使う（`CCACHE_DIR` を設定しない）。justfile が `CCACHE_BASEDIR` を worktree root に export するので、同じ commit なら別 worktree の初回ビルドがキャッシュに当たる（実測 90s → 32s）。**絶対パスを焼き込む define を `main.cc` 側に足さないこと** — worktree 間共有が壊れる（`src/source_dir.cc` に隔離してある）。
- ゲートの JIT はコンパイル結果を `~/.cache/culebra/gate-jit`（macOS は `~/Library/Caches/culebra/gate-jit`）に残し、全 worktree で共有する。鍵は最適化後の IR とバックエンドなので、ビルドし直しても IR が同じファイルはコード生成を飛ばす（コーパスで JIT の CPU 882s → 413s）。CI でも ci-gc レーンだけは `actions/cache` でこのディレクトリを実行の間に運ぶ（`.gate-jit`、300 MB 上限。ホスト CPU がキーに入るので、キャッシュはランナーの CPU 機種ごとに1つ。機種が合うと全掃きが約 400 s → 188 s）。`CULEBRA_GATE_JIT_CACHE=<絶対パス>` で場所を変え、`off` で実行ごとのディレクトリに戻す。書き込めない場合（sandbox）は `jit cache: cannot write …` と 1 行出して実行ごとに落ちる。**やり直しても説明のつかない JIT の失敗は、まず `CULEBRA_GATE_JIT_CACHE=off` で回し直す**（オブジェクトが作った実行より長く残るため）。
- **JIT がリンクする LLVM は、成果物のある環境では `yhirose/culebra-llvm` の最適化済み静的 LLVM が既定**（`just dev`/`build`/`build-gate`、CI、リリース。Homebrew の `llvm` の静的ライブラリは `-O0` で、JIT の翻訳が約 1.6 倍遅い。`look.cul --jit` で 98 秒→約 62 秒）。対応環境と版は `misc/prebuilt_llvm.env` が1か所で持ち（今は macOS arm64 だけ。足すときは `<OS>_<arch>` の3行）、`misc/prebuilt_llvm.sh` が SHA256 を検証して全 worktree 共有のキャッシュ（macOS は `~/Library/Caches/culebra/llvm`）に取る。成果物のない環境は従来どおり cmake が見つける LLVM を使う。`CULEBRA_SYSTEM_LLVM=1` で従来の LLVM を明示的に選べる。include と lib のパスが変わるので、同じ build ディレクトリで切り替えると JIT の翻訳単位を全部作り直す。`llvm-config` や clang のライブラリを読む検査ツール（`check_docs_cpp.sh`、`tools/gc_hazard`）は culebra 本体のリンクとは別で、従来どおり Homebrew の `llvm` を使う。
- **`just build`** は性能計測とリリースバイナリが要るときだけ。**性能計測は必ず `just build`（`-O3` + LTO）で**。`build-dev/` は `-O1` なので数字が出ない。コミット前の確認や AOT runtime archive の確認は CI に任せる（下記「どこまで回すか」）。
- このマシンは 20 スレッド / 15.9 GB。ビルドの並列数は既定で物理メモリ 2 GB あたり 1 本（`misc/jobs_within.sh`、ここでは 8）で、`CULEBRA_BUILD_JOBS` で上書きできる。所要時間は直列の鎖（preamble ツール → 焼き込み → runtime archive → driver → リンク）で決まり、一からのリリースビルドは 8 本でも 20 本でも約 400s。メモリを食うのはテストではなくビルド: 1 本 4〜7 GB の翻訳単位（`main.cc`、`preamble_cc.cc`、`culebra_rt.cc`、`smoke_suite.cc`）があり、全ツリーのビルドは約 11 GB、`just dev` は 6.9 GB（`main.cc`）、`just test-dev` のテスト部分は 1.3 GB。全ツリーのビルドは `misc/one_at_a_time.sh` のロックで直列化済み（下記「並走時のマシン占有」）。
- `build`/`dev`/`build-gate`/`build-no-jit`/`build-slim` の make、および `_run-tests`（`test`/`test-dev` 共通）の culebra 実行・ctest はデフォルトで `nice -n 10` 経由。複数 worktree セッション並走時の CPU 専有で通常の Mac 操作が詰まる問題への対処（単独実行時は速度低下なし、競合時のみ譲る）。`CULEBRA_NICE=0` で無効化可。

## テスト（速い順に段階的に）

1. 単発確認: `./build-dev/culebra <file>.cul`（+ `--jit`）
2. 触った領域だけ: **`just phase <語>…`** — ゲート表の行を関数名かラベルの部分一致で選んで `build-dev/` に対して回す（`just phase scope`、`just phase vm_cases sweep`）。書いている最中の反復はこれと単発実行で足りる
3. 編集ごとの確認: **`just check`**（実測 20s）— 開発中はここまで。source/IR の ratchet と `tests/*.cul` 全体の assertion（executor、20 ファイルごとに 1 プロセス。全ファイルを 1 セッションで通すのは `just test-dev` から）と examples
4. 着地ゲート **`just test-dev`**（実測 ~125s、no-LTO）— `just land`（`/ff-merge`）が回すので、開発中に自分で回さない。JIT 対称（op 被覆の部分集合）・codegen 軸・ctest の CLI 半分・isolate など。生成物ゲート `check-generated`（grammar sync / preamble / blob / site version）を前段で回すので、生成物のずれは着地前にここで落ちる
5. フルゲート **`just test`**（実測 450〜880s、うち 95% は difftest + leak 系 + AOT）— ローカルでは回さない（下記）
6. **docs を触ったら必ず `just doctest`**（`just test` には含まれない別ステップ）。dev 用バイナリで 743 件×2 レーン、7s・2 GB 未満。C++ の埋め込み例のコンパイル（`check-docs-cpp`）は CI の doctest-ubuntu / docs-cpp-macos が回す

`tests/*.cul` は全レーンが回すので、**CMake オプションで消える namespace（`Scene` / `Webview` /
`Desktop`）を名指ししない**。ローカルはその軸を build しているので緑になり、軸の無いレーンだけが
`NameError` で落ちる（実例2回）。その軸が要るテストは `tests/gui/` か専用の `*_test.sh` に置く。
`tools/checks/check_tests_optional_ns.sh` が `tests/*.cul` については機械的に見るが、`docs/` や
`examples/` は見ないので、そちらは `# doctest: skip` を忘れないこと。

### どこまで回すか（変更内容に比例させる）

**全ツリーのビルドを伴う重い手順はローカルで回さない。** 複数のセッションが同じマシンで同時に
作業できることを優先する。重い手順は CI が同じものを回している: Ubuntu の `just test`（skip なし。
difftest・AOT・leak 系・wrap）、`linux-assert` の `test-assert`、doctest-ubuntu / docs-cpp-macos の
C++ 埋め込み例、各 OS のリリース構成。ローカルで回す価値は「先に結果が分かる」ことだけで、
それは `ci/<topic>` ブランチの push で得られる（master に触れずに CI の全ジョブが走る）:

| 変更 / 状況 | 回すもの |
|---|---|
| 通常のコード変更（開発中） | `just check` + 触った箇所の単発実行（`--jit` も）、`just phase <語>` |
| 着地・rebase 後の再検証 | `just test-dev`（`just land` が回す） |
| docs | `just doctest`（dev 用バイナリ） |
| **Canvas/Scene の window backend、AOT gating、runtime archive、CMakeLists/wrap** | **CI**（push 前に知りたければ `ci/<topic>` ブランチ） |
| **`Runtime` の teardown、GC heap、slab allocator** | **CI の `linux-assert`**（全レーンが `Release`（`-DNDEBUG`）で、`NDEBUG` なしでビルドして同じスイープを回すのはここだけ）。assert で落ちる形を見つけたら `tests/` に足して CI に見せる。解放後の使用は **`asan.yml` の `linux-asan`**（`just asan`：ASan+UBSan、slab を malloc に回して smoke・vm/jit・gc-stress。冷えて60〜80分かかるので `ci.yml` から外してあり、master への push ごとに誰も待たずに回る。赤なら `just land` が警告する）。ランタイムのメモリを触る変更も、着地の前に ASan を待たない（ci/ の CI と `just land` で着地する）。master の ASan が赤なら、原因の commit を戻して master を緑にしてから調べる |
| push 後 | **CI の両 OS を確認**（toolchain 差異はここでしか出ない） |

ローカルで重い手順を回すのは、下の「CI の穴」（どれも macOS）に触ったときだけで、それは Mac で、
ロックの下で 1 本ずつ回す。

**CI の穴（ローカルでしか塞げない点）**:
- macOS CI は `CULEBRA_TEST_SKIP_HEAVY=1`。**macOS の difftest は走らない**（Ubuntu で代替）。
  AOT リンクは `test-macos` が1本（dead-strip 越し）、`macos-canvas-window` が1本
  （`culebra_rt_canvas` の force-load）を見る。**per-test の AOT スイープは走らない**ので、
  「macOS だけで壊れる AOT リンク」（実例あり）のうちこの2軸以外はローカルだけ
- 同じ理由で **macOS の vm/jit symmetry は op 被覆の部分集合**（`jit_shape_set.txt`、`just test-dev` と
  同じ）だけを掃く。全 `tests/*.cul` の `--jit` と per-test の AOT は Linux の x86-64（`test-ubuntu`）と
  arm64（`test-linux-arm64`）で走るので、残るのは **macOS に固有で（ABI、リンカ）、被覆外のファイルでしか
  踏まない JIT の不具合**で、これは Mac で `just test` を回すまで見えない
- **実際にウィンドウが開くこと**の macOS 側。Linux は Xvfb 下で実窓生成まで見るが、
  macOS ランナーにディスプレイサーバが無いので raylib の window path に入るのはローカルだけ

`test` マトリクスは今も全ジョブ `CULEBRA_CANVAS_WINDOW_DEFAULT=OFF` だが、**`linux-canvas-window`
と `macos-canvas-window` が window ON をビルドする**（CMake 既定に任せる。Linux は SDL3 の
build deps を入れる）。**両ジョブとも LTO ON ＝ 配布バイナリと同じ構成**で、window ON ビルドでの
headless 動作と AOT の `culebra_rt_canvas` force-load を見る（Linux はさらに Xvfb 下の実窓生成と
DT_NEEDED 検査）。`release.yml` も同じ構成だが `v*` tag でしか走らない — **タグでしか到達しない
構成は、そこを変更したバッチが検証できない**（v0.1.0、v0.3.0、v0.9.0 のリリースがこれで落ちた）。

**`linux-assert` ジョブ**が Ubuntu で `just test-assert` を回す（`NDEBUG` なしビルド + 同じスイープ）。
assert が本当に compile-in されたかを binary 内の assert 文字列 grep で検証してから走るので、
`NDEBUG` が戻っても緑にならない。

### 並走時のマシン占有

`dev` 以外のビルド（`build`／`build-gate`／`build-assert`／`build-scene`／`build-no-jit`／`build-slim`／
`coverage-build`／`asan`）、C++ 埋め込み例のコンパイル（`check-docs-cpp`）、`just test` は
**machine-wide ロックで直列化**される（`misc/one_at_a_time.sh`）。2 本目は "waiting: another culebra
build/gate holds this machine…" と出して待つ。重いレーンの並走は実測 2.4〜2.8 倍遅くなるので、待つほうが
速く終わる。`just dev` / `just test-dev` / `just doctest` は**このロックを取らない**（他人のゲート中でも即動く）。
`just dev` のビルドどうしだけは別のロックで直列化する（1 本で最大 6.9 GB）。
`CULEBRA_GATE_LOCK=0` で解除可。

## 最重要要件

- **全レーンの完全対称化。** 同じプログラムは executor（既定）/ `--jit` / AOT で、同じ結果・同じエラーを返す。①振る舞い ②エラーメッセージ（kind+文面+位置） ③検査/throw のタイミングと順序 — 3次元すべて一致させる。既知の差は niche でも直す（放置しない）。独立第二実装のオラクルは**前リリースのバイナリとの差分**（release-diff、`docs/internals/vm.md` §10.3）が担う。
- **JIT のメモリ管理はリークが構造的に起こり得ない形にする。** RAII/ownership 流。場当たり的な leak fix は禁止。
- 修正は手戻りがあってもきれい・エレガントに。他言語の確立した実装（V8/Ruby/Go 等）を参照して正しい抽象を選ぶ。その場しのぎのハックにしない。

## PR・リリース

- PR は **user から明示的に頼まれない限り作成しない**。commit・local master へのマージまでは依頼通り進めてよい。
- **リリースは `/release` skill を user が明示的に実行したときだけ。** tag を push して GitHub Release を公開する不可逆な操作なので、自発的に開始しないし提案もしない（docs 更新は release cadence と独立に進めて OK）。CHANGELOG は持たず、リリースノートは `/release` が都度書く。
- **版数の単一源は `include/culebra.h` の `CULEBRA_VERSION`。** site 側の表記とのずれは `just check-site-version` が検出する（`check-generated` 経由で `just test-dev` が回すので、ずれたままでは着地できない）。landing page は `just sync-site-version`、Playground は `just site-build` で追従させる。
- repo は公開済みなので、README・docs・site・commit メッセージ・issue/PR は**そのまま公開コンテンツ**として扱う（言語は上記のとおり英語）。

## コードスタイル

- コメントは既存コードの粒度に合わせる。長文の why 説明を書かない（1 行で要点、非自明な理由のみ）。
- マクロは本物のロジック共有（~5 行以上の重複）がある場合のみ。signature の繰り返し短縮目的では使わない。
- user-facing な名前（CLI フラグ等）は効果が一目でわかる語にする。曖昧なら改名する。
- `|...|` lambda の body は単一 expression のみ。block（複数 statement/中間 let）が必要なら `fn (x) {...}` を使う。
- パイプ `|>` は優先順位の低い `.`（`a |> f(b)` は `(a).f(b)`、2026-11 に導入）。受け手が1つの項なら `.`、演算子の結果に続けるときだけ `|>` を書く。

## docs・memory 同期

- 機能追加・変更は**同じサイクル内で** `docs/*.md`（en+ja 両方）とメモリ（該当 project/roadmap ファイル）を更新する。後回しにしない。
- README/docs で自画自賛的な形容詞（"powerful", "elegant" 等）を使わず、事実だけを列挙する。
- 特長の打ち出しで特定言語を物差しにした比較表現（"Python-concise" 等）を避け、性質を culebra 自身の言葉で書く。
- **`docs/essays/` は上記と別の規律。** 自画自賛的形容詞の禁止は同じだが、他言語への言及・比較はここでは歓迎する — 良いアイデアの参照元には敬意と感謝を込めて記してよい。culebra の設計判断と他言語の対比は優劣付けや批判ではなく、culebra を理解するための有益な情報として書く。位置づけは Stroustrup『C++の設計と進化』と同じ: 仕様書（`docs/*.md`）には書ききれない、言語デザイナーの気持ちや現在の仕様に至った経緯・原則を記す補足文書。
- **エッセイのファイル名は主題ベースにし、人名を入れない**（`concurrency.md`／`concurrency.ja.md` のように、他の docs と同じ単語ベースの命名）。特定のインタビュー・書籍・人物を起点に書いた文章でも、ファイル名はあくまで扱う主題で決める。

## その他の運用ルール

- 動作確認用の一時ファイルは Bash heredoc でなく Write ツールで書く。

<!-- culebra:agent:begin -->
## Culebra

Source files are `.cul`. There is no manifest and no package manager;
the whole standard library is in scope without an `import`.

```bash
culebra prog.cul          # run (the bytecode VM's executor)
culebra --jit prog.cul    # the same output, that bytecode lowered to LLVM
culebra test              # run every test_*.cul below the cwd
culebra fmt -i .          # format in place (no style options)
culebra lint .            # static checks
```

**Look an API up instead of guessing it** — especially the ones that
feel too ordinary to check. `sort`, `take`, `items`, `length`: a name
every language has is where a wrong guess is most confident and least
noticed. The whole reference is inside the binary, so it always
matches the build being run:

```bash
culebra docs -g 'Math.wrap'          # print the sections that match
culebra docs -g '<name>' >/dev/null  # exits 1 when nothing matches
culebra docs stdlib Scene            # print one namespace's chapter whole
```

Exit status is grep's: `0` printed something, `1` nothing matched. A
signature `-g` cannot find does not exist.

**Read `culebra docs quick-guide` before writing Culebra.** It is one
prompt-sized file: the syntax, the signatures a program reaches for
unprompted, and a table of the habits from other languages that do not
carry over. One row of that table, for the kind of thing it covers:

```culebra
# !! TypeError
'ab' * 3
```

The quick guide names the stateful subsystems — `Scene`, `Canvas`,
`Net`, `PEG`, `CodeGen` and the rest — rather than listing them. Print
the chapter for one before writing against it; its signatures alone do
not say in what order to call them or what owns the result.

**Run what you write.** Undefined names are rejected before the program
starts, and `culebra lint` flags a member whose receiver the text settles
(`Math.abss(1)`), but a member of a value it cannot see (`xs.len()` on a
parameter) fails only when the line runs, and a missing property is `nil`
rather than an error.
<!-- culebra:agent:end -->
