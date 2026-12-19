# 2026-12-19 just landがrebaseのあとworktreeのsubmoduleを揃える（flight-break #578）

- 規模：小。担当はflight-breakのセッション1人。#573の取り込みで、足したsubmoduleがrebaseのあと空になり、test-devがCMakeで止まったことから。
- 確かめたこと：使い捨てのリポジトリで、submodule.recurseありでは、masterが上げたsubmoduleの新しいコミットがworktreeの写し（`.git/worktrees/<名前>/modules/`、本体と共有しない）に無く、rebaseが「failed to unpack tree object」で止まり、land.shは「rebase conflict」と伝える。recurseなしでは通るが、古いvendorのまま残る。
- 直し：rebaseを`misc/rebase_onto_master.sh`に出し、recurseを切ってgitlinkだけを動かし、そのあと`git submodule update --init --recursive`。land.shは自分と同じ場所から呼ぶ（rebaseの前のworktreeにはまだ無いことがあるため）。確かめ`tools/checks/check_land_rebase_test.sh`（足した、上げた、衝突の3つ、0.3秒）をcheck-generatedに入れた。足したと上げたは、今までのrebaseで落ちることを、衝突は戻さない代わりで落ちることを確かめた。
- 見積もりと実績：見積もりは立てていない。待ちは取り込みのtest-devだけ。
