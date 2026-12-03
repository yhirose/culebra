# 2026-12-03 #33：呼び出しをまたぐ`@value`の計測と、小さい2つ（メソッドの結果を`let`で、境界で箱に入れ直す）

- 規模：大（計測→計画→設計のレビュー→範囲を絞る→実装2コミット）。直列。担当は設計のレビュー1人と/simplifyの3人。
- 計測1（段の分解）：`value_rigid_body`に中間の段を足して測った。最初の表は`q.row0()`（Quatのメソッドが V3 を返す）の遅さを呼び出しの遅さと取り違えていた。行を手で書き直して測り直し、呼び出し（+900 ns）、入れ子の`Mat3`（+1000）、`row0`（+530）に分けた。手で書き分けた呼び出しで、引数を箱のまま渡すのが一番重いと分かった（Floatで渡すと885→190〜290）。
- 外れ1：手で書いた比較の形が、別の理由（`let r = a.over(i)`、末尾の`a.over(i)`）で全部箱に戻っていた。`--vm-dump`で`Call`／`CallM`を数えて気づいた。手で書いた対照は、測る前にバイトコードで狙った形になっているかを見る。
- 設計のレビュー（担当1人、8分）：原因3（unboxした値を受ける版の関数）は、宣言し直しで消える道に平らなFloatが渡る穴（`revoke_known`は`call_targets`を-1にするだけ）、クラスの取り込み、`call_target_holds`、ゲートの直しが要る大きな変更だと分かった。原因1の別クラス（`row0`）は自由変数の規則で断られ、フィールドの`let`は§5.3.6では扱えない。主張はコードの行で確かめてから採った。
- コーパス：`examples/`と`kauai/`で`@value`、`Vector2`、`Vector3`を使うファイルは0本。userが「小さい2つだけ」を選んだ。
- 実装：a0b07b5e（`consumer_step_ok`が`name.m(...)`でrunに終わる連鎖を受ける）、d694713d（`value_boundary_ok`をfold・否定・連鎖に広げ、文と`return`を境界にする。spliceされるメンバ本体の歩きでは文を境界にしない`ValueWalk::rebox_statements`）。
- 効果（リリース、5回交互の最小）：値を作って返す関数を呼ぶ形が、`--jit` 785→146 ns/step、実行器 3299→1477。既存のベンチ（vector_loop、value_inline、value_physics、value_rigid_body）は±3%の内。
- テスト：`resolve_shape_test.sh`に4つのcheck、`test_value_steps.cul`と`test_value_materialize.cul`に値とエラーの一致。新しいcheckは修正前のバイナリで落ちることを確かめた。時間は揺れの内。
- /simplifyで直したもの：古くなったコメント5か所（境界の一覧、stale markが無害な理由）、`rebox_statements`の判定の重複。
- 守備範囲の外で回したもの：なし。
