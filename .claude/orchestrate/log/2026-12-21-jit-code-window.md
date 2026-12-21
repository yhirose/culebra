# 2026-12-21 `--jit`の「out of range of Delta32 fixup」

- 規模：小さい仕事（ヘッダ1本、ctest 1本）。担当はなし。依頼はflight-breakのセッションから（5回に1回、`just retime`で出た）。
- 原因：ELFの`.eh_frame`は、weakな`DW.ref.__gxx_personality_v0`を32ビット相対で指し、JITDylibの中では最初のgraphの定義を全graphで共有する。JITLinkの既定のメモリ管理はgraphごとにmmapするので、プログラムが何GBも取った後のgraph（裏の-O2の最適化し直し）が2GBより遠くに置かれた。落ちるのはそのgraphだけで、元のコードで走り続けたので結果は正しかった。
- 効いたこと：エラーの2行が同じ番地の記号を指していることから、graphどうしでの共有だと分かった。flight-breakを回さずに、LLVMだけの最小の再現（graph 2つの間に3GBを`PROT_NONE`でmmapし、上にある穴をページ単位で埋める）で、同じ文面のエラーが毎回出た。穴を埋めないと、次のmmapが近くの小さな穴に入って再現しない。
- 直し方：1つのLLJITのコードを全部、1 GiBの予約領域にまとめる（`MapperJITLinkMemoryManager`。2つ目の予約は、分かる文面のエラーで断る）。EPCを自分で渡すと、LLJITの並行コンパイルの既定がオンになるので、オフに戻す。
- /simplify：4人とも、`jit.h`とテストで設定が重複している点を挙げた。テストは`jit.h`の設定ではなく、その写しを見ていた。`code_window::use(lb)`にまとめた。
- 確認：手元（Linux）で`just check`、JITのシェルのテスト4本、`run_diff_vm_jit`。macOS（LLVM 23、Mach-O）とWindowsのコンパイルは、ci/jit-code-windowで確かめた。
