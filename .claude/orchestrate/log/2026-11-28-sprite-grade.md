# 2026-11-28 グレーディングしたスプライト（flight-break #259のフィルムの見た目）

- 規模：小〜中（`culebra_rt_scene.cc`のシェーダ1本と`view.sprite`のキーワード5つ、`scene_api_test.sh`に1節、docsのen/ja）。`render_to`の絵はpostパスを通らないので、`view.sprite(..., lut:, lut_amount:, vignette:, grain:, seed:)`でその1回の描画だけをグレーディングする。LUTの読み方はpostパスと同じGLSL（`kGLSL_LUT`の`graded()`）を両方のシェーダが読む形に括り出した。
- 見込みと実績：見込み1.5時間、dev 3回。実績はdev 6回（基準1、本体1、テストの効き目を確かめる変異2、戻し1、docs後1）。この機械（WSL2）ではworktreeの初回devが約6分、`culebra_rt_scene.cc`だけの作り直しが約2分。
- テストの効き目：修正前のバイナリでは新しいプログラムが未知のキーワードで落ちる。それに加えて、シェーダとC++を2通りに壊したビルドで、11個の確認がそれぞれ少なくとも一方で`false`になることを確かめた（グレインを窓の画素で取る、seedを捨てる、描くたびにseedをずらす、`lut_amount`を無視、vignetteの形を変える／消す、チャンネル1つにだけ足す、`EndShaderMode`を抜く、LUTの+0.5を抜く、LUTのチャンネルを入れ替える、グレインを定数に）。
- 詰まったところ：`tests/scene_api_test.sh`の`depth_bias`の節（"biased: the marking only"）が、この機械では修正前のバイナリでも落ちる（WSLgのGL）。それより後の節は、その確認だけを外した写しで回して全部通った。
- 回したもの：`bash tests/scene_api_test.sh build-dev/culebra`（上の既存の失敗を除いて緑）、`just check`、`just doctest`、`just check-quick-guide`（`api_surface.txt`を再生成）、`just check-generated`（`gate_budget.txt`のdocs.blocksを1272に）。
