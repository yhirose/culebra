# 2026-11-29 CIのmacOSをHomebrewのbashで回す

- 規模：小。`ci.yml`、`release.yml`、`bench.yml`の`brew install`に`bash`、`check_runner_pins.sh`に足し忘れを落とす確認、`CONTRIBUTING.md`とhandbook（en/ja）の前提。着地d074efb4（ci/mac-bashで全ジョブ緑の早送り）。userの依頼。
- 経緯：手元は5.3、CIのmacOSは3.2で、3.2だけの挙動が手元のゲートを通る（4件目がcc17995aの確認）。版を揃える側を選んだ。ソースからビルドする人は`brew install bash`が要る（`#!/bin/bash`の2本は3.2のまま）。
- 見込みと実績：CIの待ち約35分のほかは15分ほど。
