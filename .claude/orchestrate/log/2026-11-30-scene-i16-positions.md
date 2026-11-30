# 2026-11-30 node.loadのi16の位置（flight-break #280のculebra側）

- 規模：中。`src/runtime/culebra_rt_scene.cc`（`load`の`positions_as`、`upload_short`、`radius_of`と`adopt`の引数）、`tests/scene_api_test.sh`（mload）、docs（en/ja）、`gate_budget.txt`。
- 見込みと実績：1.5〜2時間の見込みで、実績は約1時間（devのビルド1〜2分×3、ci/が約25分、リリースビルド8分、着地のゲート3分×2）。
- 先に小さな再現で測った：300メッシュ×65,535頂点で、macOSのGLのバッファは341 MBから266 MB（位置の3分の1）、1フレームは同じ。Appleのドライバがi16×4（歩幅8バイト）をそのまま持つことを、作り込む前に確かめた。
- **失敗：`docs/stdlib.md`の`# doctest: skip`を101行書き換えて着地し、pushした**（`003edff2`）。自分の例の1行を「— opens a window」にするつもりの`sed -i 's/^# doctest: skip$/…/'`がファイル全体に掛かった。理由が偽になり、`check_doctest_skips.sh`（理由の無いskipを走らせてみる検査）からも101個が外れた。CIは通る（理由の付いたskipは走らないため）。読むだけのレビューの担当が、「20行の変更に224行の差分」から見つけた。元の版から意図した追記だけを当て直して直した（`61c42739`）。
  - 学び：**コミットの前に`git diff --stat`を見る。** 置き換えは行番号か、その場所だけの文脈で掛ける。**レビューは着地の前に回す**（今回はci/が緑になった時点で着地し、レビューが後になった）。
- レビューで足したもの：空きの`i16`を0でない値にしたテスト（読まれないこと）、断られたi16のloadをあとで`build()`したときの境界（f32への直しが正しいこと）、`upload_short`の`vaoId`のassert、docsの言い回し（2のべきでない縮尺では、絵は「floatの最後のビットまで」同じ）。
- 守備範囲の外で回した後処理：なし。
- ほかのセッションとの重なり：origin/masterが1回進んだ（`Sys.memory_footprint`）。早送りで合わせてから始めた。
