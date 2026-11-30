# 2026-11-29 GCの登録表を縮める、Dir.read_at（flight-break #280のculebra側）

- 規模：大（2件を1本のci/に重ねた）。`include/rt/gc.h`（`GcRegistry::shrink`、収集の終わりに表と作業用の表を生き残りの数に合わせる）、`Dir.read_at(path, at, size)`（`include/stdlib/vfs.h`、`bindings.h`、traitの既定、`src/preambles/dir.cul`、docsのen/ja、クイックガイド）。
- 見込みと実績：GCが1.5時間、`read_at`が2時間の見込みで、実績は合わせて約3時間半（flight-break側の作業と並行）。devのビルド約5分×3、ci/が2回で各約30分、着地のゲート約3分。
- **レビュー（読むだけの担当1人）で直したもの**：
  - `read_at`の範囲の検査が`at + size > len`で、Longの和があふれると検査を通り、`Dir.memory`は`''`を返し`Dir.disk`は`IOError`になっていた。和を取らない形（`at > len || size > len - at`）にし、文面も和を出さない形にした。**種類の間で同じ答えになるかは、端の値（Longの最大）でも確かめる。**
  - 作業用の表（`refs_residue_`）を縮めるのが次のrefcountの収集の頭だったので、`GC.stat`を1回呼んだだけのヒープでは山の大きさのまま残った。縮めた収集の終わりで手放す形にした。
  - docsの「既定は4つ」が2か所に残っていた（traitの表は直っていた）。**既定を足したら、`git grep`で数を書いた文を探す。**
- 縮める費用は表だけの小さなベンチで測った（scratchの`churn.cc`）：5千〜13万を持って10万〜100万が生まれて消える回は、縮めたほうが6〜25%速い（小さい表を埋め直すほうが、大きい表を歩くより安い）。100個だけ持つ回は1つあたり22 ns遅い。flight-breakのfpsは634と639で同じ。
- 守備範囲の外で回した後処理：なし。
- **ci/で緑のコミットを早送りで入れると、masterのrunは何もビルドせず、`culebra-ubuntu`の成果物ができない。** flight-breakのCIは「masterのrunが上げた最新の実行ファイル」を取っていたので、着地したばかりの`read_at`が無い版を拾うところだった。flight-break側を「masterの先頭のコミットから作られた実行ファイル（どのブランチのrunでも）」を取る形に直した。成果物は1日で消えるので、ci/のrunから1日以上あけて着地すると、古い版に落ちる。
- `/usr/local/bin`がroot所有の機械では、`just install`にパスワードが要る。計測は`build/`をPATHの先頭に置いて回し、インストールはuserに頼む。
- ほかのセッションとの重なり：origin/masterが作業中に1回進んだ（rebaseしてからci/へ出した）。
