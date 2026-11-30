# 2026-11-30 Dir.embeddedをculebraのLLVMで焼く（flight-break #294のculebra側）

- 規模：中。`include/jit/lowering.h`（`build_assets_object`、`write_object_file`）、`include/stdlib/vfs.h`（並んだ表の二分探索、登録の関数）、`src/main.cc`（C++の生成と`c++`を外した）、`justfile`（`run_aot_hygiene`がチェックアウトなしで`test_dir`を焼き、別の場所で走らせる）、`tests/test_dir.cul`と`tests/dir_fixture/`の2ファイル、docs（en/ja）。
- 実績：ci/が全28ジョブ緑、着地の`test-dev`が96秒。
- 先に測った：前の焼き方（全バイトを10進数で並べたC++を`c++`で）は20 MBで18秒・3.3 GB、ゲームの990 MBはこの機械（19 GB）では作れない。LLVMの定数で直接オブジェクトにすると、20 MBで0.66秒・139 MB、990 MBで8.4秒・2.06 GB（資産の約2倍が山）。
- 検査で直したもの：登録の関数を`aot/bootstrap.h`に置いて`check_layering`（aot → stdlib）に落ち、`stdlib/vfs.h`の末尾へ移した。`#include`のコメントにマクロの名前を書いて`check_rt_keep_scope`に落ちた。
- レビューで直したもの（どれも手元で確かめた）：ELFで登録が`.ctors`に出ていた（ld.lldは走らせない。`UseInitArray`で`.init_array`へ、`readelf`で確かめた）。x86-64で資産が2 GBを越えるとリンクが失敗する（`CodeModel::Large`で`.lrodata`へ）。表の並びの確かめが`assert`で、`-DNDEBUG`の配るアーカイブでは効かない（登録のたびに確かめて`abort`）。オブジェクトの書き込みの失敗を見ていなかった（`has_error`）。
- **失敗：ゲームの作り直しを`build-dev`のculebraで回し、翻訳の7分のあとリンクで「runtime archive not found」で止まった。** devのビルドはランタイムのアーカイブを埋め込まない。
  - 学び：**AOTの通しのビルドは`build-gate`かインストールしたReleaseで回す。**
- 守備範囲の外で回した後処理：flight-breakでゲーム全体（1.03 GB）をAOTで作り、リポジトリの外から起動した。
- ほかのセッションとの重なり：origin/masterが1回進んだ（orchestrateの記録だけ）。その上に載せ直してからci/へpushした。
