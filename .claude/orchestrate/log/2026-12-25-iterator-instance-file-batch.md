# 2026-12-25 Issueの束：#45、#51、#47、#53と小物の#38、#39、#42、#43、#44

- 規模：中くらいの束（11コミット、ランタイム・コンパイラ・テスト・道具）。実装は1人で、レビューだけ/simplifyの担当4つを、変更のまとまりごとに回した。
- 効いたこと：同じ種類のずれを窓口1つにまとめた（組み込みIteratorはハンドル、宣言つきフィールドは`FieldsInit`、書き換えたドライバ呼び出しは`driver_call`）。`handle`を直したところでVMと`--jit`の食い違いがもう1つ見え、traceの一番内側の決め方を1か所で直した。
- つまずき：文言を変えたのに固定した出力（`tools/bench/vm_cases/expected`）と`release_diff_allow.txt`を見ておらず、CIで8ジョブが赤になった。文言を変えたら、`compare.sh`（数十秒）と`release_diff.sh`（16秒）をdevバイナリで先に回す。
- つまずき：追記モードで開いたファイルの`truncate`は、Windowsだけ権限が足りずに失敗した。
- 確かめ方：`just test-dev`、`just doctest`、`tests/mini_culebra_test.sh`、`compare.sh`、前のリリースとの`release_diff.sh`。WindowsとmacOS、AOTの全掃きはCI。
- 残り：#47はObjectリテラルの速さには届かない（確保とコンストラクタの二重の呼び出し）。`--jit`で残るStringは#37の範囲。
