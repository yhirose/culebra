# 2026-11-29 Sceneのシェーダー4本・写さないnode.load・node.bound_radius（flight-break #271のculebra側）と、test-macosの赤

- 規模：大（着地の前にci/を待った）。`src/runtime/culebra_rt_scene.cc`（面のシェーダーをLIT×DISCARDの4本に、uniformは変わったものだけ、`node.load`は写さない、`node.bound_radius()`）、docs（en/ja）、`tests/scene_api_test.sh`。着地074f05f5。続けてjustfileの直しaeae9c63。
- 見込みと実績：実装とci/までは前のセッション。このセッションは「CIの結果を見て着地」で10分の見込みが、test-macosの赤の切り分けと直しで約50分（CIの再実行の待ち約27分、原因の再現と直し約10分、着地、push、build）。
- **test-macosは「時々落ちる」ではなかった**：cc17995aで入れたjustfileの確認`"${out//"$PWD/"/}"`が、macOSの標準のbash 3.2では引用符の中のスラッシュでパターンが切れて、masterのtest-macosが3回のpush（cc17995a、14cd60e1、06aeab72）で同じ所で落ち続けていた。手元はHomebrewのbash 5.3なので`just land`のゲートを通る。前のセッションは、scopeがnoneの1524341eのrunが緑だったのを見て「時々」と見誤り、失敗したジョブを再実行して27分待った。
  - 学び：赤いジョブを再実行する前に、`gh run list --workflow CI`でmasterの直近のrunを並べ、同じ所で続けて落ちていないかを見る（1分）。scopeがnoneのrunは何も回していないので、緑の証拠にならない。
  - 切り分け：確認の該当部分をファイルに抜き出して`/bin/bash file`と`bash file`で比べる（メモリのreference_ops_measured_notesに書いた）。
  - 直し：置き換えをやめ、欲しい文字列の方に`$PWD`を入れた。3.2と5.3の両方で通り、別の終わり方は弾くことを確かめた。masterのCIは全ジョブ緑に戻った。
- 守備範囲の外で回した後処理：なし。Sceneの変更の事前の検証（ci/scene-lean）は、test-macosの確認より後ろの段を回せていなかった（赤で止まるため）。手元の`just land`のtest-devが同じ段をMacで回している。
- 残した提案（userに諮る）：macOSのCIと手元でbashの版が違うので、3.2だけの挙動はゲートを通る（知られているものだけで4件目）。手元のゲートを`/bin/bash`で回す、またはCIにbash 5を入れて揃える、のどちらかで構造的に閉じられる。今回は害の出た1か所だけを直した。
- ほかのセッションとの重なり：flight-breakの計測の途中に、別のセッションがculebraを着地してPATHのculebraを入れ替えた（0.8.0-624 → 625）。fpsと絵の比較が1回分無効になり、撮り直した。計測のスクリプトは、始めと終わりに`culebra --version`を出して、途中で変わったら分かるようにしておく。
