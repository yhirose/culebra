# 2026-12-22 `mat.reflect_sky`に太陽の照り返し（`sun`、`waves`）を足す（flight-break #614）

- 規模：小さな仕事（シェーダー、材質の引数2つ、英日のdocs、`scene_api_test.sh`の確認4つ）。担当なし。
- 効いたこと：先に着地させない実験のブランチで絵を決めてから、要る分だけを書き直した。向きと色は`view.sun`から取り、新しい口を増やさずに済んだ。
- 確かめ方：`xvfb-run -a bash tests/scene_api_test.sh build-dev/culebra`（57秒）、`just doctest`、`just check-generated`を並べて回した。
- 残り：macOSとWindowsの描画はCIと実機で初めて動く。
