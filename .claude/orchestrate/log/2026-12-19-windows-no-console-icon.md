# 2026-12-19 Windowsの実行ファイルのコンソールとアイコン、画面の拡大率（flight-break #574、#575）

- 規模：小。flight-breakのセッション1人と、差分を読むだけのレビュー1本。
- 中身：`culebra build --no-console`と`--icon`（自分で書く`.res`をlldに渡す）、`Scene.View.screen_scale` / `screen_width` / `screen_height`（窓を開く前に読む）。
- コンソール：コンソールのプログラムのまま、Windows 11 24H2からはマニフェストの`consoleAllocationPolicy`が`detached`、それより前は起動の直後に`FreeConsole`。GUIのプログラムにすると、シェルが終了を待たず、出力も出ないため。
- 確かめ：Macにはlldが無く、リンクと動きはCIの`windows-aot-build`（build 26100）で見た（`misc/windows_toolchain/verify_no_console.sh`）。2つの仕組みは片方が壊れてももう片方が隠すので、資源を1つずつ外した実行ファイルでも確かめる。24H2より前の実機では見ていない。
- 外れ：CIが2回落ちた。1回目は、CanvasとSceneのファイルが`NOUSER`付きで`windows.h`を読むので`MAKEINTRESOURCEW`が無かった。Windowsだけのコードは、pushの前に手元のMinGW（`x86_64-w64-mingw32-g++`）に通せば分かる。2回目は、CIで動かすスクリプトが`--vm`を付けていなかった（`CULEBRA_REQUIRE_EXPLICIT_ENGINE`）。
- 直しの確かめのCIは別のci/ブランチに出し、進んでいた1回目の残りのジョブを止めなかった。
