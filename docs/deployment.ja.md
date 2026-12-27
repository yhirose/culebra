# デプロイ: バイナリ・埋め込み・ラッピング

素の`culebra`実行以外でCulebraコードを動かす方法は3つあります。standalone AOTバイナリ（`culebra build`）、
C++ ホスト内へのVM/JITの埋め込み、自分のC++ クラスをビルトインとして公開する拡張`culebra`バイナリ
（`culebra wrap`）です。3つは1つのruntime archiveレイアウトを共有します。そのレイアウトは
[§4](#4-共有-runtime-archive-レイアウト)にまとめて記述し、各章から参照します。

目次
----

1. [Standalone バイナリビルド（`culebra build`）](#1-standalone-バイナリビルドculebra-build)
2. [C++ ホストへの Culebra 埋め込み](#2-c-ホストへの-culebra-埋め込み)
3. [C++ ライブラリのラッピング（`culebra wrap`）](#3-c-ライブラリのラッピングculebra-wrap)
4. [共有 runtime archive レイアウト](#4-共有-runtime-archive-レイアウト)

開発用サブコマンドの`test`・`lint`・`fmt`・`dap`は[`tooling.ja.md`](tooling.ja.md)が扱います。

## 1. Standalone バイナリビルド（`culebra build`）

`culebra build`は`.cul`ソースを **LLVM AOT codegen + システム
`cc`** によって単体実行ファイルにコンパイルします。生成バイナリに
LLVMランタイムは含まれず、依存表面は`libc++` / `libSystem`
（macOS）または`libstdc++` / `libc`（Linux）、それと`Tensor`を
参照するときに限り`Accelerate` / BLASが加わるだけです。

```sh
culebra build path/to/program.cul -o ./program
./program [args...]
```

デフォルトはホストプラットフォーム向けです。

### ホスト側に必要なもの

スクリプトの実行に`culebra`バイナリ以外は要りません。`--jit`も同じで、コンパイルに使うLLVMはバイナリの中にあります。
外部のものが要るのは`culebra build`だけです。codegenはプロセス内で完結しますが、リンクにはプラットフォーム側の
オブジェクトファイル周りが要り、一度も何もビルドしたことのないマシンにはそれがありません。`build`は
コンパイルを始める前にこれを確認し、端末上ならば、足りないものの名前を挙げるだけでなく、
インストールするか尋ねます。

| ホスト | リンク段が必要とするもの | 入手方法 |
|---|---|---|
| macOS | Xcode Command Line Tools（`/usr/bin`の`cc`はその実体ではなくシムで、Mach-Oが`libSystem`をリンクする先のSDKスタブもこれが持ち込む） | `culebra toolchain install`（Appleのインストーラを起動）または`xcode-select --install` |
| Linux | `cc`・libstdc++・Cランタイムのスタートアップファイル | `sudo apt install g++`（Debian / Ubuntu）、`sudo dnf install gcc-c++`（Fedora） |
| Windows | mingwのCRTオブジェクトと静的ライブラリ（**コンパイラもリンカも不要**） | `culebra toolchain install`（約8MB） |

他には何も要りません。AOTのリンクが必要とするアーカイブは、
サードパーティの静的ライブラリも含めて`culebra`バイナリ自身から
出てきます（[§4](#4-共有-runtime-archive-レイアウト)）。
システムからリンクされるライブラリとして残るのはzlibだけで、
`Http`・`Compress`・`to_png`を使うプログラムが`-lz`で引きます。
macOSとWindowsのkitには既にありますが、Linuxではリンカが見る
`libz.so`のシンボリックリンクがdevパッケージ側にあります
（`sudo apt install zlib1g-dev`、`sudo dnf install zlib-devel`）。

culebraが自分でインストールしない唯一のホストがLinuxです。そこでの
C++ツールチェーンはディストリビューションのパッケージマネージャの
持ち物でrootが要り、ユーザーの代わりに`sudo`を叩くのはコンパイラの
仕事ではありません。`culebra toolchain install`はそのディストリビュー
ション向けのコマンドを1つ表示して終わります。

### `culebra toolchain`

```sh
culebra toolchain status                  # 今あるものと、リンクできるかどうか
culebra toolchain install                 # 足りないものを入れる
culebra toolchain install --from <zip>    # リリース版でなく手元でビルドしたkitから
culebra toolchain uninstall               # culebraが入れたものを削除する
```

Windowsでは`install`が、このバイナリが名乗るバージョンのリリースに
添付されたkitを取得し、隣に公開されたダイジェストと突き合わせてから
展開します。展開先は

```
%LOCALAPPDATA%\culebra\toolchain\<version>\
```

権限昇格も`PATH`の書き換えもレジストリへの書き込みもありません。
`uninstall`はこのディレクトリの削除で、手で消しても同じことです。
kitがバージョンごとに分かれているのは、kitのlibstdc++がこのバイナリに
埋め込まれたランタイムアーカイブをコンパイルしたものと同一でなければ
ならないからです。`install`はマニフェストが別バージョンを名乗るkitを
拒否しますし、culebraを上げたら付属のkitを入れ直すことになります。

他のプラットフォームでの`install`は薄いものです。macOSではAppleの
Command Line Toolsインストーラを起動し（このプロセスが待てないGUIの
流れなので、起動したことを伝えてbuildの再実行を促します）、Linuxでは
パッケージコマンドを表示します。`uninstall`はどちらでも「culebraが
入れたものは無い」と報告します。

### Windowsにコンパイラが要らない理由

Windowsはツールチェーンを一切同梱していませんが、そこでAOTのリンクに
足りないのはリンカであってコンパイラではありません。`culebra build`は
オブジェクトをプロセス内で自分で吐くからです。そこでリンカをバイナリの中に
置きました。JITのために既に載せているLLVMの上に、culebraがlldを
リンクしています。kitが供給するのはリンクのmingw側の半分だけで、
CRTオブジェクト、libstdc++ / libgcc、そしてWin32のインポートライブラリです。

そのLLVMを共有できることが安く済む理由で、代替案は推測でなく実測して
比べました。MSYS2の`ld.lld.exe`は5.7MBのプログラムですが147MBの
`libLLVM` DLLにリンクされているため、それを同梱するkitは圧縮後55MB。
同じ静的アーカイブから自前でビルドしたlldはDLLを必要としませんが、
隣のバイナリと何も共有できず圧縮後41MBでした。lldを`culebra`に
リンクする形はダウンロードを23MB増やし（lldのアーカイブ自体は4MBですが、
lldのCOFFドライバが全LLVMバックエンドを参照するため芋づる式に入る）、
kitは8MBに収まります。結果として`culebra build`を使う人の合計は
84MBでなく約60MB、その代わり一度も使わない人が23MBを負担します。

kitはリリース時に、バイナリの中のランタイムアーカイブをコンパイルしたのと
同じMSYS2 UCRT64ツリーから梱包されます（`misc/windows_toolchain/pack_windows_toolchain.sh`）。
両者のlibstdc++が一致することが、誰かが正しく突き合わせた結果ではなく
構成上の帰結になるのはこのためです。kitはそのツールチェーンのC++ドライバが
組み立てるリンカコマンドライン（`link-recipe.txt`）を記録しており、
culebraは自分のオブジェクトとfeature側のライブラリをその中間に差し込みます。
つまりculebraが行うリンクは、ドライバ抜きで、ドライバが行ったはずの
リンクそのものです。

他のMSYS2環境でなくUCRT64なのは、同じlibstdc++ ABI（UCRT64のclangはGCCの
libstdc++の上にあり、CLANG64のlibc++は別ABI）と同じCランタイムだからです。
GNU ldでなくlldなのは、PEをELFやMach-Oのリンカと同じようにdead-stripできるのが
lldだけだからです。GNU ldは全関数のunwind情報を残し、その情報が関数を残すので、
`--gc-sections`を付けてもランタイムアーカイブ全体が全プログラムに残ります。

WindowsでCulebra自体をソースからビルドするのは別の話で、そちらは完全な
MSYS2ツールチェーンを必要とします。[`CONTRIBUTING.md`](../CONTRIBUTING.md)が
扱います。

### オプション

| フラグ | 説明 |
|---|---|
| `-o <path>` | 出力実行ファイルのパス（必須） |
| `-O<level>` | 最適化レベル0–3（デフォルト2） |
| `--emit-llvm` | プログラムのLLVM IRも書き出す（デバッグ用） |
| `--keep-symbols` | デバッグ用にシンボルテーブルを出力に残す（詳細は後述の[シンボルの除去](#シンボルの除去)を参照） |
| `--error-trace` | エラーに至った呼び出しを、エラーの報告と`e.trace`に並べる（後述の[エラーのtrace](#エラーのtrace)を参照） |
| `--licenses <file>` | 出力に入る第三者のコードのライセンスも書き出す（後述の[ライセンス](#ライセンス)を参照） |
| `--no-tls` | `Http`をOpenSSL抜きでリンクする。約3.9 MB小さくなるが、`https://`と`wss://`は`HttpError`になる（後述の[TLS抜きでHttpをビルドする](#tls抜きでhttpをビルドする)を参照） |
| `--llama-cpu` | `Llama`をGPUのバックエンドなしでリンクする。約42MB小さくなるが、モデルはCPUだけで動く（後述の[モデルを動かすバイナリ](#モデルを動かすバイナリ)を参照） |
| `--icon <file.ico>` | 実行ファイルのアイコン。ウィンドウのアイコンにもなる。Windowsだけで効き、ほかでは何もしない（macOSのアプリのアイコンはバンドルのもの） |
| `--no-console` | ダブルクリックで起動したとき、コンソールのウィンドウを開かない（後述の[コンソールを開かないウィンドウ](#コンソールを開かないウィンドウ)を参照）。Windowsだけで効き、ほかでは何もしない |
| `--with <ns,...>` | 標準ライブラリの名前空間を、プログラムが名指ししたものとしてリンクする。[`Isolate.spawn_source`](stdlib.ja.md#isolatespawn_sourcesource-args-name--source---handle)で実行するソースは、バイナリが持つものしか使えないため（`--with Synth,Audio`） |
| `--target=<triple>` | 指定LLVM triple向けにクロスコンパイル |
| `--sysroot=<path>` | `cc`の`--sysroot=`にそのまま渡す |
| `--rt-lib=<path>` | ランタイムアーカイブのパスを上書き（cross-compileでは必須） |

### ライセンス

ビルドしたプログラムには、Culebraのランタイムと、使った名前空間のライブラリが
入ります。その多くは、バイナリと一緒に著作権表示を渡すことを求めています。
`--licenses`は、そのプログラムに入った分だけをファイルに書き出すので、
プログラムの隣に置いて配れます（`--target`と`--rt-lib`では、渡したアーカイブの
中身が分からないため使えません）。

```sh
culebra build game.cul -o game --licenses game-licenses.txt
```

`culebra licenses`は、`culebra`のバイナリ自身に入っているもの全部（LLVMも含む）を
表示します。どちらも、プログラムが自分で持ち込むもの（フォント、画像、
`culebra wrap`や`--rt-lib`で足したライブラリ）は知りません。パブリックドメインの
ものや、表示を求めない条件のものは載りません。

### コンソールを開かないウィンドウ

`culebra build`が作るWindowsの実行ファイルはコンソールのプログラムなので、エクスプローラーで
ダブルクリックすると、プログラムのウィンドウのほかにコンソールのウィンドウも開きます。
`--no-console`はそれだけを止めます。PowerShellや`cmd`から起動したときは、今までどおり
そこに出力し、シェルは終了を待って終了ステータスを読みます。

Windows 11 24H2以降では、コンソールは一切開きません（実行ファイルのマニフェストで指定します）。
それより古いWindowsでは、プログラムが起動した直後にコンソールを手放すので、一瞬見えることが
あります。この形で起動したときの出力は、捕まえられなかったエラーの報告も含めて、どこにも
出ません。ユーザーに知らせることは、プログラムのウィンドウに表示してください。
ログを残すプログラムは、エラーの報告を[`Sys.on_uncaught`](stdlib.ja.md#syson_uncaughtf-function---nil)で
受け取れます。

### 環境変数オーバーライド

| 変数 | 効果 |
|---|---|
| `CULEBRA_VERBOSE=1` | 中間オブジェクトのパスと完全なリンクコマンドを表示 |
| `TMPDIR` | 中間オブジェクトファイル置き場（デフォルト`/tmp`） |

### Tensor-free / Http-free バイナリ

各機能軸は独立にforce-loadされます（仕組みは[§4](#4-共有-runtime-archive-レイアウト)を参照）。そのため、
`Tensor`も`Http`も使わないプログラムはbaseのarchiveだけをリンクします。OpenSSLを落とすだけで約4.7 MB減ります
（OpenSSLは静的リンクなので、非Httpバイナリが約0.3 MBなのに対し、Http版は約5.1 MBです）。同じ仕組みは、
外部ライブラリを引かないが自前のコードを抱える2つのサブシステムにも使われています。

1つめは正規表現エンジン（`Regex`、`re'...'`リテラルを含む）です。この軸のコストは約0.9 MBで、
cpp-regexlibとこのnamespace自身のgroupの合計です。実測の内訳はコード約0.55 MBとテーブル約0.24 MBです。
外部依存が無くても弱/強の切り分けが要るのは、エンジン内部の`__builtin_cpu_supports`によるランタイム分岐チェックのせいで、
コンパイラがそのエンジンをコンパイルする翻訳単位ごとに、起動時のCPUIDコンストラクタを生成するからです。
これを無条件にすると、自前のコード以外にもこのコンストラクタが全バイナリに入ってしまいます。

2つめはTensorのelementwiseカーネルです。これがこの軸に乗るのは、バックエンドのchokeではカバーできない理由があるからです。
`culebra::tensor_eval_node`が切り替えるのはBLASとMetalですが、cpp-tensorlibの`map_binary`実体化は純粋なC++なので、
外部依存では締め出せません。しかも汎用の算術ヘルパは、どちらかの被演算子が`Tensor`でありうる限りそこへ到達します。
つまり、算術を含む全バイナリが該当します。そこで`culebra::tensor_binop`と`culebra::tensor_inplace_binop`
（遅延の`+`とin-placeの`+=`の経路）に、同じ弱/強の切り分けを掛けています。効果は約115 KBで、helloの4分の1に当たります。

3つめは`culebra::tensor_backward`で、その理由はサイズではありません。cpp-tensorlibは確保とグラフ評価を
tensor archiveが仕込むhook経由にしているので、グラフを組むだけの翻訳単位はバックエンドを名指ししません。
しかしeagerに走るカーネルは直接デバイスを掴みにいき、VJPの1つがそれを呼びます（`array::xent_bwd`、融合損失のpullback）。
Tensorを使わないバイナリにそこを呼ぶ経路はありません。渡せる`Tensor`値が存在しないからです。ところがリンカはそれを問いません。
`-framework Metal`がリンク行に載るのはASTスキャンが`Tensor`を報告したときだけですが、参照を置いているのはそのスキャンではありません。
LLVM変換（lowering）がメソッド"名"`clone`・`backward`・`detach`をこれらのruntime helperへ対応付けるので、
自分で定義したクラスに同名のメソッドがあるだけで、そこにTensorの腕が生成されます。実際、そのようなプログラムの
`culebra build`がmacOSで`_MTLCreateSystemDefaultDevice`未定義で落ちていました。
（`array::clone()`のデバイスコピーは1つ下の層の同じ穴で、chokeではなくruntime hookにしました。
tlは`reshape`や`logsumexp`の内部から`clone`を呼ぶので、culebra側の境界では塞ぎようがないからです。）
`tools/checks/check_rt_archive_backend_free.sh`がこの線を守ります。base archive単体のdead-stripリンクで
全runtime helperを強制的に生かし、未定義のまま残るものを読みます。

`Proc`のfork/exec層、`Canvas.Sprite.from_png` / `Canvas.Font`の背後のPNG/TTFデコーダ、そして`PEG`（cpp-peglib）も
外部ライブラリを引きませんが、それぞれ専用のchokeは要りません。自身のnamespaceのdispatch tableを通じてのみ到達する
プレーンなコードとしてコンパイルされるので、名指ししないプログラムにはリンクされません
（仕組みは[§4](#4-共有-runtime-archive-レイアウト)を参照）。`PEG`ではもう1つ手当てが要ります。GCCのSLPベクトル化は
2つの関数ポインタを16バイトの定数からまとめて書き込み、翻訳単位のそうした定数をすべて1つのプールに置きます。
このプールは`-fdata-sections`でも分割されないので、到達する書き込みが1つあるだけで、peglibのvtableやactionが
すべてのバイナリに残ってしまいます。base archiveはSLPベクトル化なしでコンパイルしており（AOTのベンチマークで
速度の差は測れませんでした）、`PEG`を名指ししないバイナリにはpeglibのシンボルが1つも残りません
（`--keep-symbols`ビルドの`nm -C --defined-only`で確認できます）。

`otool -L`（macOS）や`ldd`（Linux）で確認できます:

```sh
$ culebra build my-program.cul -o /tmp/my-program     # Tensor 未使用
$ otool -L /tmp/my-program
/tmp/my-program:
        /usr/lib/libc++.1.dylib
        /System/Library/Frameworks/CoreServices.framework/.../CoreServices
        /usr/lib/libSystem.B.dylib
        /System/Library/Frameworks/CoreFoundation.framework/.../CoreFoundation
```

Tensorを使うプログラムでは全部入りアーカイブとフレームワーク
両方がリンクされます:

```sh
$ otool -L /tmp/microgpt_tensor
/tmp/microgpt_tensor:
        /usr/lib/libc++.1.dylib
        /System/Library/Frameworks/Accelerate.framework/.../Accelerate
        /usr/lib/libSystem.B.dylib
```

### モデルを動かすバイナリ

`Llama`（プロセスの中で言語モデルを動かす名前空間。[`Llama`](stdlib.ja.md#44-llama)を参照）は
もう1つの軸です。全部入り版のダウンロードには入っていて、ソースからのビルドでは`-DCULEBRA_ENABLE_LLAMA=ON`で
構成したときだけ入ります。そのドライバはllama.cppの静的ライブラリ4つを抱え、`Llama`を名指しするプログラムがそれをリンクします。
名指ししないプログラムには何も入らず、`ldd`は`print("hello")`のバイナリと同じライブラリ
（libc、libm、libgcc_s、libstdc++）を示します。llama.cppはOpenMPなしでビルドしているので、libgompは要りません。
CIがビルドしたLinux x86-64のCPUのみで、`Llama.load`を呼ぶプログラムについて測りました。

| プログラム | サイズ |
|---|---|
| `print("hello")` | 0.34 MB |
| `Llama`を名指し | 6.47 MB（+6.13 MB） |
| `LLM`を名指し | 7.72 MB（+7.38 MB） |
| `Llama`を名指しして`LLM.local`を呼ぶ | 13.62 MB |
| 同じものを`--no-tls`で | 8.89 MB |

`LLM`は`Http`の上に書かれているので、名指しするとOpenSSLも入ります。`--no-tls`が外すのはそれで
（後述）、ローカルのモデルだけを動かすプログラムなら使えます。モデルのファイルはバイナリに入りません。
プログラムにはそのパスを渡します。

ドライバは、Vulkanを通してモデルをGPUで動かすこともできます（`-DCULEBRA_LLAMA_VULKAN`。Vulkanのヘッダー、
`glslc`、SPIR-Vのヘッダーが見つかれば入ります）。Vulkanのローダーはリンクせず、最初のモデルを読み込む
ときに開くので、`ldd`には現れません。バックエンドを持つバイナリも、GPUのドライバがない機械で起動し、
モデルをCPUで動かします。macOSのバックエンドはMetalで（`-DCULEBRA_LLAMA_METAL`。既定でON）、システムが
持っています。窓と同じく、Metalのフレームワークをリンクします。GPUを使うために機械に要るものは
[`model.device()`](stdlib.ja.md#modeldevice---object)にあります。

モデルはGPUがないと遅いので、このドライバがビルドするプログラムにもバックエンドが入ります。上の`Llama`を
名指しするプログラムは、6.5MBではなく48.9MBになります。CPUだけのものは`--llama-cpu`で作れます。
Linuxのリリース構成（`-O3`、LTO）で測った値です。

| ドライバ | サイズ | 起動時間（`print("hello")`） |
|---|---|---|
| Llamaなし | 111.9 MB | 5.6 ms |
| Llama入り（CPU） | 122.0 MB | 5.9 ms |
| LlamaとVulkanのバックエンド入り | 177.9 MB | 6.2 ms |

`Llama`を名指ししないプログラムの大きさは、3つとも同じです。

### TLS抜きでHttpをビルドする

`Http`がバイナリに足すもののうち82%はOpenSSLで、`http://`しか喋らない
プログラムもそれを丸ごと払っています。`--no-tls`はHttp軸のもう半分
（TLS無しでビルドしたcpp-httplib）をリンクし、OpenSSLのアーカイブを
一切追加しません:

```sh
$ culebra build fetch.cul -o fetch            # 5.07 MB
$ culebra build fetch.cul -o fetch --no-tls   # 1.22 MB
```

macOS arm64で1行の`Http.get`を実測した値です。差の3.9 MBはコード
2.1 MB・テーブル1.6 MB・文字列0.2 MB。テーブルが効かない理由でもあり、
楕円曲線の事前計算値は圧縮できません（deflateしてもこのセクションは
87%にしかなりません）。

これを走査で自動判定することはできません。どのアーカイブが要るかは
プログラムが名指しする名前から決まりますが、`Http.get(url)`を見ても
`url`が`https://`かどうかは分かりません。それは実行時の値で、設定
ファイルからURLを組み立てるプログラムはコンパイルが通って現場で失敗
します。だからこれはビルド時に人が決めるものにしてあり、この形で
ビルドしたバイナリはTLSのURLを平文にフォールバックさせず拒否します:

```
HttpError: this binary was built with --no-tls, so https URLs are
not supported: https://example.com/
  at 1:9
```

`wss://`も同じです。それ以外は変わりません。`http://`・`ws://`・
サーバ・gzipの透過展開はそのまま動き、zlibもリンクされたままです。

AOTバイナリが他の2レーンと食い違うことを許しているのは、ここと、
`--error-trace`を付けてビルドしたときだけ並ぶエラーのtrace
（[エラーのtrace](#エラーのtrace)）だけです。
VMと`--jit`は常にTLSを持ちます（どちらもOpenSSLを積んだ`culebra`の中で
走るため）。食い違いは自分で渡したフラグの範囲に限られ、黙ってではなく
明示的に失敗し、既定は変わりません。`--no-tls`を付けずにビルドすれば
3レーンは従来どおり一致します。

### シンボルの除去

出力バイナリは自分のシンボルテーブルを読まない（ランタイムは名前でシンボルを解決しない）ので、
ビルドは2段階でこれを取り除きます。まずリンクがローカルシンボルを破棄します（`-Wl,-x`。ld64・GNU ld・lldのいずれも
解釈します。埋め込みランタイムアーカイブには`GCC_except_table*`、テンプレートや文字列の実体化が数千個あります）。
次にプラットフォームの`strip`ツールが、リンカの残したグローバルシンボルテーブルを除去します
（リリースパッケージが`culebra`本体に掛けているのと同じ処理）。この2つで`print("hello")`のバイナリは
Linux x86-64で0.41 MBから0.34 MBになります。ローダが必要とする動的シンボルは、どちらの段階でも残ります。
デバッグ用に両方を飛ばすには`--keep-symbols`を渡します。クロスコンパイル（`--target`）の出力はリンク段階で止まります
（ホストの`strip`は他形式のオブジェクトを読めないため）。`PATH`に`strip`が無い場合も同様で、エラーにはなりません。

### エラーのtrace

ビルドしたバイナリは、既定では、捕まらなかったエラーをメッセージと位置
（`Kind: message`と、その下の`  at LINE:COL`）だけで報告し、捕まえたエラーの
`e.trace`は`nil`です。行、列、メッセージはどちらでも同じです。

`--error-trace`を付けると、そこに至った呼び出しが、報告と`e.trace`に
`culebra`や`culebra --jit`と同じ形で並びます。ただしソースの行は、バイナリが
持たないので出ません
（[language.ja.md §15](language.ja.md#15-エラー処理)）:

```sh
culebra build app.cul -o app --error-trace
```

呼び出しは、このときバイナリが持つ表から読みます。表の大きさは
コンパイルされたコードの量とともに増えます（Linux x86-64で、`print("a")`なら
8 KB、`kauai`コマンドなら約1 MB）。`e.trace`を読むプログラムを、このフラグなしでもビルドするなら、`nil`を
受けられるようにします（`e.trace ?? []`）。

### クロスコンパイル

`--target=<triple>`でLLVMターゲットを指定します。よく使うtriple:

- `x86_64-unknown-linux-gnu`
- `aarch64-unknown-linux-gnu`
- `x86_64-apple-macosx`

クロスコンパイルにはユーザ側で以下を用意する必要があります:

1. **ターゲット用sysroot**（ターゲットのC++ ヘッダ、`libc`、
   CRTファイルを含むディレクトリ）。`--sysroot=<path>`で渡します。
2. **ターゲット向けにビルドしたランタイムアーカイブ**。
   `--rt-lib=<path>`で渡します。ホスト用`libculebra_rt.a`は
   ホストtriple向けにビルドされているので使えません。

ターゲット向けランタイムをビルドするには、CMakeにターゲット
ツールチェーン（同じソースツリーを、ターゲットsysrootと`cc`
で設定）を向けてください。

現状の制約は2つあります。1つは、各ターゲット向けランタイムが同梱されないことです。ユーザが自前のCMake / ツールチェーンで
生成する必要があります（下の例を参照）。もう1つは、`--target=<triple>`と`Tensor`の併用が拒否されることです。
ホストのBLASリンクフラグはターゲットでは正しくないためです。`Tensor`参照を外すか、将来のフェーズを待ってください。

#### 例: macOS ホストから Linux x86_64 向け

```sh
# 1. ターゲット向けランタイムをビルド（ターゲットごと 1 回）
#    Linux sysroot が $LINUX_SYSROOT、cross 用 cc が用意済みとする
cmake -B build-linux-x86_64 \
      -DCMAKE_C_COMPILER=clang \
      -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_C_FLAGS="--target=x86_64-unknown-linux-gnu --sysroot=$LINUX_SYSROOT" \
      -DCMAKE_CXX_FLAGS="--target=x86_64-unknown-linux-gnu --sysroot=$LINUX_SYSROOT" \
      -DCULEBRA_ENABLE_JIT=ON
# base アーカイブは元々 Tensor-free（弱スタブ）で、cross は Tensor 非対応
# （上の制限参照）なので base をビルドする。
cmake --build build-linux-x86_64 --target culebra_rt

# 2. プログラムをクロスコンパイル
culebra build my-program.cul \
  --target=x86_64-unknown-linux-gnu \
  --sysroot=$LINUX_SYSROOT \
  --rt-lib=$PWD/build-linux-x86_64/libculebra_rt.a \
  -o ./my-program-linux

# 3. 確認（Linux ホスト上、またはエミュレータ経由）
file ./my-program-linux
# ELF 64-bit LSB executable, x86-64, ...
```

## 2. C++ ホストへの Culebra 埋め込み

ホストはチェックアウトからculebraを自分の中にビルドします。ヘッダに加えて、
いくつかのCファイル（`Math`が計算に使う正しく丸める関数。
[下](#ホストプログラムのビルド)）を一緒にコンパイルします。JITを使う場合は
LLVMをリンクすれば、C++ からbytecode VMやJITを駆動できます。

### 最小例

```cpp
#include <culebra.h>

int main() {
  culebra::Runtime rt;
  culebra::RuntimeScope scope(rt);
  culebra::vm::Embed embed;   // stdlib install 済み・trait 登録済み

  culebra::vm::Value val;
  std::vector<std::string> msgs;
  embed.run_source("<inline>", "1 + 2", val, msgs);
  // val.to_long() == 3
}
```

includeは`<culebra.h>`の1つで足ります。パーサ・stdlibのバインディング・
module loader・`CULEBRA_VERSION`・下のセッション、そして
`CULEBRA_JIT_ENABLED`のもとではJITの入口まで、これが引き込みます。
セッション自体は`<vm/embed.h>`にあり、それだけをincludeすることもできます。

`Embed`の前の2行は省けます。書かなければ、エンジンを最初に使った
時点で**スレッドローカルの既定Runtime**が作られ、以下はそのまま動きます
（READMEの例が3行短いのはこのためです）。書くのは、既定では足りない
ものが要るときです。具体的には、1つのスレッドに独立したエンジンを複数持つ場合
（[後述](#同一スレッドで複数スクリプトを動かす)）や、このエンジンにだけ
絞った標準ライブラリを渡す場合（[後述](#runtime-ごとの拡張フック)）です。
どちらも要らないホストは、2本目のスレッドを立てるまで`Runtime`の存在を
忘れていて構いません（[スレッディング](#スレッディング)）。

`run_source`は失敗をテキストで返します（CLIが表示するのと同じ
行）。表示先のコンソールを持たないホストにはもう一方の入口が
あります。値が戻り値で、失敗は`call`と同じ例外です:

```cpp
auto n = embed.eval("1 + 2").as<int64_t>();   // 3
```

`eval`は`culebra::CulebraError`を投げます。種別・メッセージ・
位置はそのまま残ります。parse失敗の種別は`SyntaxError`、実行中
の失敗はその種別です。捕まらなかったスクリプトの`throw`だけは
種別`RuntimeError`になり、どのレーンも表示する`uncaught: ...`の
行を持ちます。これは、投げられたオブジェクトがエンジンの境界で1行の
テキストに畳まれるためです。

`vm::Embed`はセッションです。各実行はそれまでの実行が
作ったトップレベル束縛を見ることができ、ホストは実行後にそれを
読み戻したり（`embed.global("x")`）、呼び出したり（後述の
`embed.call`）できます。独立したエンジンインスタンスごとに1つの
`Embed`を使ってください。`run_source`はソースをコピーして保持
します（parseのASTはそのコピーをstring_viewで参照し、
参照するプログラムが生きている間セッションが所有します）。
ホスト側でparse済みの入力には低レベルの
`run(ast, source, ...)`を使い、ASTのトークンが参照するバッファを
渡してください。

CLIと同じようにプログラム全体（import解決・stdlib preambleの
splice込み）を動かすには、loaderで読み込んでmodule listを
渡します:

```cpp
culebra::ModuleLoader loader;
auto modules = loader.load_program(path, entry_source, msgs);
culebra::splice_stdlib_preamble(modules);
culebra::vm::Value val;
embed.run(modules, val, msgs);
```

LLVMレーンを使う場合は、起動時に`culebra::install_jit_stdlib()`を1回
呼んで`culebra::JIT::run(ast)`を使います。どちらも`<culebra.h>`が宣言し、
`CULEBRA_JIT_ENABLED`のもとにあるのは`JIT::run`だけです（`Embed`は
JITの有無に関わらず自分でstdlibをinstallします）。どちらも、stdlib preambleを
持たない入力には自分でspliceするので、ASTを1つ渡しただけでも、それが名指す
stdlibモジュールと組み込みtraitに届きます。

### ホストプログラムのビルド

インストール手順も、ビルドすべきライブラリもありません。ホストは
culebraのチェックアウトに対して直接コンパイルします。ヘッダがvendor配下の
ライブラリを参照するのでそれらのディレクトリもinclude pathに入り、stdlibは
スクリプトが使うかどうかに関わらずzlibと（macOSでは）3つのシステム
フレームワークに届き、いくつかのCファイルをホストに組み込みます。
`culebra embed-flags`は、スクリプトを実行するそのバイナリ自身から、
この一式を出力します:

```sh
cc -O2 -ffp-contract=off -w -c $(culebra embed-flags --sources)
c++ $(culebra embed-flags --cflags) host.cpp *.o \
    $(culebra embed-flags --libs) -o host
```

`--sources`は、ホストがコンパイルするculebra側の`.c` / `.cc`を出力します。
CORE-MATHのファイル（`src/runtime/core_math/`。`vendor/core-math`のファイルを1つずつ、プラットフォームに無いものを補って読むもの。MIT）はいつも含まれます。
`Math`と`Float`の`**`がどのエンジンでも計算に使う、正しく丸める`log`・
`exp`・三角関数で（[stdlib §1](stdlib.ja.md#math-correctly-rounded)）、
ホストの結果はCLIとビット単位で一致します。これらはCで、FMAの縮約を
切って（`-ffp-contract=off`）コンパイルします。CORE-MATHがそう求めて
いるためです（GCCの既定は、式によって縮約したりしなかったりします）。
これらを入れ忘れたホストはリンクで止まり、`cr_sin`などが未定義と
報告されます。プラットフォームの数学ライブラリに黙って切り替わることは
ありません。

機能はフラグで足します（`--http`・`--tls`・`--sqlite`・`--codegen`・
`--jit`）。`--sources`は、その構成が求めるファイルを加えて出力します:

```sh
flags="--http --tls --sqlite"
cc -O2 -ffp-contract=off -w -c $(culebra embed-flags --sources $flags)
c++ $(culebra embed-flags --cflags $flags) $(pkg-config --cflags openssl) \
    host.cpp *.o \
    $(culebra embed-flags --libs $flags) $(pkg-config --libs openssl) -o host
```

`--sources`が出すファイルは、それぞれの言語のドライバでコンパイルします。
SQLiteのamalgamationはCで、C++コンパイラは最初に現れる`new`という名前で
弾きます。

OpenSSLとLLVMはホスト側のものです。prefixはculebraが決める話ではないので、
`--tls`と`--jit`はculebra側だけを設定し、あちらの指定は
`pkg-config` / `llvm-config`に任せます。JITなら`--cflags`の横に
`-I "$(llvm-config --includedir)"`です。`--cxxflags`は使いません。
使うと、それ自身の`-std=c++17 -fno-exceptions`がculebra側の指定の上に乗ってしまうからです。

フラグが指すのはチェックアウト（そのバイナリのビルド元か`$CULEBRA_HOME`）
です。ダウンロードしたバイナリはその版のソースをcloneするまでどちらも
持たないので、ビルドされたマシンのパスを出す代わりにその旨を伝えます。

この節の残りは同じ一式をこのページに書き下したものです。中身を見たい
読者と、シェルを介したくないビルドシステムのために残しています。ただし
ページに書けるリンク行は1つのプラットフォームのもので、コマンドが出すのは
ホストのものです。VMレーンにLLVMは要りません:

```sh
cc -O2 -ffp-contract=off -w -c culebra/src/runtime/core_math/*.c
c++ -std=c++23 \
    -I culebra/include \
    -I culebra/vendor/cpp-peglib \
    -I culebra/vendor/cpp-unicodelib \
    -I culebra/vendor/cpp-tensorlib/include \
    -I culebra/vendor/stb \
    -I culebra/vendor/cpp-regexlib \
    -I culebra/vendor/cpp-fstlib \
    -I culebra/vendor/cpp-searchlib/include \
    -isystem culebra/vendor/cpp-searchlib/third_party \
    host.cpp *.o -lz -o host
```

どれも省けません。`vendor/stb`が無いと`font_ttf.h`で、
`vendor/cpp-regexlib`が無いと`regex.h`で、`vendor/cpp-fstlib`が無いと
`fst.h`で、`vendor/cpp-searchlib/include`が無いと`search.h`で、
`vendor/cpp-searchlib/third_party`が無いと`searchlib_segment.h`
（`Search.segmenter`の日本語分かち書き）でビルドが止まります。
これは、stdlibがどれも無条件に参照するためです。`-lz`はAOTのリンクが
必要とするzlibと同じもので（[§1](#ホスト側に必要なもの)）、
`Compress`とPNGライタが参照するため、スクリプトが使うかどうかに
関わらずホスト側でリンクします。`*.o`は1行目がコンパイルするCORE-MATHの
オブジェクトで、どのホストもリンクします。

macOSでは、stdlibが無条件に参照するシステムフレームワークもリンクに
加えます。`FS.watch`（FSEvents）の`CoreServices`と、`Tensor`
バックエンドの`Accelerate`・`Metal`です:

```sh
c++ -std=c++23 ...上の-Iリスト... \
    host.cpp *.o -lz -framework CoreServices -framework Accelerate \
    -framework Metal -o host
```

LLVMレーン（`JIT::run`・`JIT::build_object`）では、該当ヘッダを
有効にするdefineとLLVM本体が加わります:

```sh
c++ -std=c++23 -DCULEBRA_JIT_ENABLED \
    -I "$(llvm-config --includedir)" \
    ...上の-Iリスト... \
    host.cpp *.o $(llvm-config --ldflags --libs --system-libs) -lz -o host
```

LLVMは20以降が要ります（`CMakeLists.txt`がculebra自身のビルドに課している
下限と同じです）。複数のLLVMが入ったマシンでは、素の`llvm-config`は
`PATH`の先頭にあるものであって、目的のバージョンとは限りません。
`llvm-config-20`のようにバージョン付きの名前か、culebraをビルドした
prefix配下のものを名指ししてください。

`-DCULEBRA_JIT_ENABLED`が無ければ`jit.h`と`jit/lowering.h`は
プリプロセスの結果が空になります。`culebra.h`はそのままコンパイルでき、
VMも動き、ホストのどこもLLVMを参照しません。culebra自身のno-JITビルドが
使っているのと同じスイッチです。

`Http`と`SQLite`は`CULEBRA_HTTP_ENABLED` / `CULEBRA_SQLITE_ENABLED`を
定義しない限り入りません（`culebra`のビルドでCMakeが設定するのと同じ
名前です）。定義しなければ、この2つの名前はどちらのレーンにも存在
しません。culebraのヘッダをインクルードするTUは、すべて同じdefineで
コンパイルしてください。

`Http`はヘッダオンリーです（`vendor/cpp-httplib`）。httpsにはシステムの
OpenSSLを使います。`CPPHTTPLIB_OPENSSL_SUPPORT`なしでもhttpの送受信は
でき、httpsのURLは`HttpError`になります:

```sh
c++ -std=c++23 ...上の-Iリスト... \
    -DCULEBRA_HTTP_ENABLED \
    -DCPPHTTPLIB_OPENSSL_SUPPORT $(pkg-config --cflags openssl) \
    -I culebra/vendor/cpp-httplib \
    host.cpp *.o $(pkg-config --libs openssl) -lz -o host
# macOS ではさらに: -framework CoreFoundation -framework Security
```

`SQLite`は同梱のamalgamationをホストに組み込みます。
`src/runtime/culebra_sqlite3.c`は、`culebra`本体と同じオプション
（外部キー制約が既定で有効、FTS5、R-Treeなど）を付けたamalgamationです。
これを使えば、リンク時にたまたま見つかるシステムのライブラリではなく、
CLIと同じ動作のSQLiteになります。Cとして一度だけコンパイルします:

```sh
cc -O2 -w -c culebra/src/runtime/culebra_sqlite3.c -o culebra_sqlite3.o
c++ -std=c++23 ...上の-Iリスト... \
    -DCULEBRA_SQLITE_ENABLED -I culebra/vendor/sqlite \
    host.cpp *.o -lz -o host
```

`CodeGen`はヘッダではなくドライバが登録します。wrapのレジストラが
静的初期化子だからです（理由は`src/runtime/culebra_rt_codegen.cc`）。
使いたいホストは、バインディングをTU側で足し、cpp-vmlibのランタイム契約を
一緒にコンパイルし、`vendor/cpp-vmlib`をinclude pathに入れます。
バインディングは`culebra.h`より前にインクルードしてください。macOSでは
`FS.watch`が要るCoreServicesのヘッダが`nil`をマクロにし、cpp-vmlibは
その名前のローカル変数を持っています。

```cpp
#include <stdlib/codegen_binding.h>  // culebra.h より前に
#include <culebra.h>

namespace {
const bool codegen_registered = culebra::register_codegen_binding();
}
```

```sh
c++ -std=c++23 ...上の-Iリスト... -I culebra/vendor/cpp-vmlib \
    host.cpp culebra/src/runtime/codegen_rt.cc *.o -lz -o host
```

残るのは、ウィンドウシステムか専用のビルドが要るものです。`Scene`・
`Webview`・`Desktop`は存在せず（それら無しでビルドした`culebra`と同じく
`NameError`）、`Canvas`はオフスクリーン描画のみで
`Canvas.window_available()`はありません。これらはヘッダではなく、
あなたのコードを組み込んでドライバを作り直す`culebra wrap`
（[§3](#3-c-ライブラリのラッピングculebra-wrap)）で入ります。

スクリプトが`Sys.argv`として見る値はプロセス全体のホルダです。
起動時に1回入れてください:

```cpp
culebra::sys_argv() = {"--verbose", "input.txt"};
```

### スレッディング

ランタイムは **Runtimeごと**に単一スレッドで動きます。複数の
ホストスレッドからCulebraを使うには、各スレッドが独立した処理
を持つ形にします:

```cpp
std::thread([&]{
  culebra::Runtime rt;
  culebra::RuntimeScope scope(rt);
  culebra::vm::Embed embed;
  // ... メインスレッドとは独立 ...
}).detach();
```

スレッドごとの状態（GC・例外キャリア・PRNG・defer stack・shape
registry）は、初回アクセス時に遅延生成されるthread-localの
default `Runtime`に格納されます。異なるスレッドの状態は完全に
分離されています。

PEGパーサもthread-localなので、別スレッドでの並列`parse()`も
安全です。

### 同一スレッドで複数スクリプトを動かす

`culebra::Runtime`はVMコンテキスト1個分を所有します。プラグイン
分離、サンドボックスDSL、ドキュメント毎の状態など、同一スレッド
内で複数のVMが必要なときはRuntimeを明示的に作ります:

```cpp
culebra::Runtime rt_a, rt_b;

{
  culebra::RuntimeScope scope(rt_a);
  // ... rt_a のコンテキストでコンパイル・実行 ...
}
{
  culebra::RuntimeScope scope(rt_b);
  // ... 別の状態、別の GC、別の例外キャリア ...
}
```

`RuntimeScope`はRAIIで、デストラクタで以前のアクティブRuntime
を復元します。後で`rt_a`に戻ったときは、出ていったときの状態が
そのまま残っています。

あるRuntimeで作ったValueを別のRuntimeに渡してはいけません。
GCトラッカー、shape registry、例外キャリアは、その値を作った
Runtimeに紐付いています。

### Runtime ごとの拡張フック

`culebra::install_extension()`（およびそのラッパー
`culebra::install_jit_stdlib()`）は、現在アクティブなRuntimeを
ターゲットにします。これにより、Runtimeごとに異なるホストAPIを
公開できます:

```cpp
culebra::Runtime trusted, sandbox;

{
  culebra::RuntimeScope s(trusted);
  culebra::install_jit_stdlib();      // フル stdlib（IO, Sys, Math, ...）
}
{
  culebra::RuntimeScope s(sandbox);
  install_jit_stdlib_restricted();    // 制限されたサブセット
}

// 各 Runtime は自分のフックセットに対して Math/IO/Sys を解決する。
```

`RuntimeScope`がアクティブで無い状態で`install_jit_stdlib()`を
呼ぶと、プロセス共通のデフォルトに書き込まれ、overrideを設定していない
すべてのRuntimeがそこにフォールバックします。これが従来の
単一VMとマルチスレッドembeddingのパスです。

### スクリプトの値を読む・書く

`vm::Value`はホストがスクリプトの値を持つためのハンドルです。
読み出しには強さの違う2通りがあります。`to_*`系は寛容で、型が
違えば`0`/`false`/`""`を返します（形を確認済みのホストは何も
払いません）。`as<T>()`は同じ食い違いに対してスクリプト自身の
アクセサが出すのと同じ`TypeError`を投げます:

```cpp
auto port = cfg["port"].as<int64_t>();   // Longでなければ TypeError
auto n    = cfg["port"].to_long();       // Longでなければ 0
cfg["port"].type_name();                 // "Long" — type_of と同じ
```

ObjectとArrayは容器として読めます。意味はスクリプト側と同じで、
Objectの鍵が無ければ`KeyError`、範囲外の添字は`IndexError`、
どちらでもない受け手は`TypeError`です。

```cpp
Value cfg = embed.global("config");

cfg.size();                    // エントリ数（Array/Tupleなら長さ）
cfg.has("port");               // 参照の可否。クラスのメソッドも答える
cfg["db"]["host"].as<std::string>();
cfg["hosts"][0].as<std::string>();
cfg["hosts"][-1];              // 負の添字は末尾から
cfg.at(key);                   // 任意のhashableな鍵（Long・Tupleなど）

for (const auto& h : cfg["hosts"]) connect(h.as<std::string>());
for (const auto& [k, v] : cfg["limits"].items())
  set_limit(k.as<std::string>(), v.as<int64_t>());
```

ObjectとArrayは参照です。`operator[]`が返すのはコピーではなく
スクリプトが持っているその値なので、そこへ書けば親に届きます。
何段深くても同じです。

```cpp
cfg.set("port", 8080);               // cfg[k] = v
cfg["db"].set("host", "localhost");  // 2段下
cfg["db"]["opts"].set("tls", true);  // 3段下
cfg["hosts"].push("b.example");      // Arrayへの追加
cfg["hosts"].set(int64_t{0}, "a2.example");
```

値の引数は`Value`のコンストラクタが受ける型すべて（に加えて
`std::vector`・`std::map<std::string, T>`・`std::optional`）から
変換されるので、数値や文字列をそのまま書けます。逆に、数値や
文字列そのものは値です。Objectから読んだ`Long`はコピーなので、
それに書いても何も変わりません。上のように、それを持っている
Object側に書いてください。

ホストからの書き込みにもスクリプト側の規則がそのまま効きます。
`mut`なしで宣言されたプロパティは`ImmutableError`になり、Arrayの
末尾より後ろへの添字書き込みは配列を伸ばさずに`IndexError`に
なります（伸ばすのは`push`です）。

スクリプトが作った値に手を入れるのではなく、ホスト側で新しい値を
組むには:

```cpp
auto opts = Value::object({{"port", 8080},
                           {"tags", Value::array({"x", "y"})}});
embed.call("connect", opts);
```

ビルダが作るエントリは`mut`付き（`{k: v}`ではなく`{mut k: v}`）
です。ホストが組んだものはホスト自身のデータだからです。

`Value`は、ホストが持っている間、中身を生かし続けます。置き場所は
問いません（ローカル変数、ホスト自身のオブジェクトのメンバ、
`std::vector`の要素）。持つのも手放すのも、その値が来たRuntimeの下で
行ってください。

### C++ からスクリプト関数を呼ぶ

実行後、トップレベルの`fn`や`let f = fn ...`はセッションに
残っています。`Embed::call`でC++ から呼べます:

```cpp
// スクリプト: fn update(x, y) { x + y * 2 }
std::vector<culebra::vm::Value> args;
args.emplace_back(int64_t{1});
args.emplace_back(int64_t{2});
auto v = embed.call("update", std::move(args));
// v.to_long() == 5
```

`call`は位置引数を位置パラメータにバインドします。`vm::Value`の
引数は呼び出しが消費します（新しいvectorを渡す）。結果は
返されたハンドルが所有します。

ホストがその場に書く引数ならvectorは要りません。変換は`set`の
値と同じです:

```cpp
auto v = embed.call("update", 1, 2);          // v.as<int64_t>() == 5
embed.call("connect", "api", opts);           // Valueはそのまま通る
```

### スクリプトエラーの扱い

スクリプト内で発生した失敗は`culebra::CulebraError`（`<base/shared.h>`
で定義、`std::runtime_error`のサブクラス）として送出されます。
スクリプト側`try`/`catch`で見える構造化フィールドをそのまま保
持します:

```cpp
class CulebraError : public std::runtime_error {
public:
  std::string kind;   // 例: "TypeError"、"ArityError"、ユーザ throw した kind
  long line = 0, col = 0;
};
```

`Embed::call` / `culebra::JIT::run`などユーザコードを駆動する
経路の呼び出しを囲んでcatchします（`Embed::run*`は例外でなく`msgs`で
報告します。内容はCLIが印字するのと同じテキストです）:

```cpp
try {
  std::vector<culebra::vm::Value> args;
  args.emplace_back(int64_t{1});
  args.emplace_back(std::string_view("oops"));
  embed.call("update", std::move(args));
} catch (const culebra::CulebraError& e) {
  std::println(stderr, "{}: {} at {}:{}",
               e.kind, e.what(), e.line, e.col);
} catch (const std::exception& e) {
  // culebra 由来でない例外（ホスト側のバグ、std 失敗など）
  std::println(stderr, "host: {}", e.what());
}
```

スクリプト側ではこれと同じ値が`catch e { ... }`の`e`としてバインドされ、
`e.kind` / `e.message` / `e.line` / `e.col`プロパティでアクセスできます。
ユーザ側仕様と標準kind一覧（`TypeError`, `ArityError`, `IOError`, `ValueError`, `NameError`,
`IndexError`, `KeyError`, `AssertionError`, `InternalError`）は
[言語仕様 §15](language.ja.md)を参照してください。

`Embed::call`に届いたスクリプト側`throw expr`はホスト向けに変換されます。投げられたオブジェクトの`kind`/`message`が
そのまま`CulebraError`のフィールドになり、それ以外は未catchの`throw`が表示するのと同じ形で届きます。
そのため「catch CulebraError」の契約はuser throwにも通用します。classの`__index__`や`__setindex__`を走らせる
`Value`の読み書きでも同じです。`items()`と`display()`はスクリプトのコードを走らせません。
（`Embed::run*`は例外でなく`msgs`で報告します。内容はCLIが印字するのと同じテキストです。）

### interruptはエラーではない

Ctrl+Cやisolateのcancelはスクリプトの失敗ではなく停止の要求なので、
**`CulebraError`ではありません**:

```cpp
class Interrupted {          // 基底なし。std::exception ですらない
public:
  const char* what() const noexcept;   // "interrupted" / "isolate cancelled"
};
```

上のどちらのハンドラもこれを捕まえません。意図的です。スクリプトエラーを報告するために書かれたハンドラがこれを捕まえると、
押されたCtrl+Cが診断メッセージになって実行が続いてしまい、フラグはone-shotなので何も止まらなくなります。
interruptに答えてよいのは、ループをhostするコンポーネントだけです。そのコンポーネントは、この型を名指しでcatchすることで答えます:

```cpp
try {
  embed.call("update", std::move(args));
} catch (const culebra::Interrupted&) {
  // この実行を止める。失敗として報告しない
  return;
} catch (const culebra::CulebraError& e) {
  ...
}
```

Ctrl+Cで何も止めたくない埋め込み側は、単にハンドラを設置しなければよいです
（`culebra::install_sigint_handler()`はopt-inでCLI専用です）。スクリプト側の見え方は変わりません。
`catch e`は今までどおり`e.kind == "Interrupted"`のエラーオブジェクトをバインドして再開でき、
押下はそのthrow時に消費されるので、catchしたinterruptが二度発火することはありません。

プロセスのロケールもホストのものです。スクリプトが扱うパスはUTF-8ですが、
WindowsのCランタイムはロケールがUTF-8でない限りパスをANSIコードページで
読むので、ASCII外の名前（`é.txt`）は別の名前で作られ、別の名前で探されます。
CLIとAOTのバイナリは起動時に`culebra::install_utf8_locale()`を呼びます
（Windows 10 1803以降。ほかのOSでは何もしません）。そうしたパスに触れる
スクリプトを動かすホストも、これを呼んでください。

プロセスの終わり方もホストと共有します。スクリプトの`Sys.exit`はホストごと
終わります。スクリプトが開いたままのもの（端末のrawモード、ウィンドウ、
オーディオデバイス）を片づけ、標準ストリームをflushしてから`std::_Exit`を
呼ぶので、ホスト自身の`atexit`ハンドラと静的変数のデストラクタは走らず、
まだスクリプトを動かしている別のスレッドの足元が壊されることもありません。
ホストが自分でプロセスを終えるときは、CLIが`main`の終わりでするように、
先に`culebra::run_exit_hooks()`を呼んでください。

### ホスト関数の定義

`Embed::define`でC++ のcallableをスクリプトから見える関数として
登録します。引数の型と戻り値の型はcallableのシグネチャから
自動推論されます。

```cpp
embed.define("log", [](std::string msg) {
  std::cout << msg << "\n";
}, {"msg"});

embed.define("host_add",
             [](int64_t a, int64_t b) { return a + b; }, {"a", "b"});
```

**引数名は省略できます。効くのはエラーに出る名前だけ**で、束縛は
どちらでも位置です。C++23からはラムダが引数を何と名付けたかを見る手段が
ありません。`std::source_location`にも`__PRETTY_FUNCTION__`にも名前は
乗りません（引数名は関数の型の一部ではないからです）。つまりホストが
書かなかった名前はどこからも復元できず、メッセージは位置に落ちます:

```
host_add() argument 'a': expected a Long     // {"a", "b"} 付きで定義
host_add() argument '_arg0': expected a Long // 名前なしで定義
```

呼ぶ側が見て分かる名前だけを渡し、位置で自明なもの（`host_neg(x)`）は
省いて構いません。一部だけ名付けることもでき、`{"", "b"}`なら
2番目だけに付きます。（名前が**省略できない**のは`culebra wrap`（§3）の
ほうです。ラップしたメソッドはキーワード引数をこの名前で束縛するので、
あちらの名前は診断ではなく意味を持ちます。）

サポートする引数・戻り値の型: `int64_t`, `long`, `long long`, `int`,
`double`, `float`, `bool`, `std::string`, `std::string_view`,
`culebra::vm::Value`（透過）。さらに、これらを容れる
`std::vector<T>`（Array）・`std::map<std::string, T>`（Object）・
`std::optional<T>`（空なら`nil`）も使えます。入れ子も可です:

```cpp
embed.define("total", [](std::vector<int64_t> xs) -> int64_t {
  return std::accumulate(xs.begin(), xs.end(), int64_t{0});
}, {"xs"});

embed.define("resolve", [](std::string host) -> std::optional<std::string> {
  return lookup(host);          // 空のoptionalはスクリプトにnilで届く
}, {"host"});
```

ホストの状態には、ラムダのキャプチャで届きます。レジストリは
callableをプロセスが終わるまで保持するので、キャプチャが指す先は
その関数を呼びうるスクリプトより長く生きている必要があります
（値でキャプチャするか、それだけの期間ホストが所有するものを参照で
キャプチャしてください）。

容器の引数は要素ごとに変換されるので、要素が1つでも合わなければその要素単体で出るはずの`TypeError`になります。
同じ変換は`Value`からの読み出し（`v.as<std::vector<std::string>>()`）にも効きます。誤った型の引数は
callableに入る前に呼び出し側でcatch可能な`TypeError`として弾かれ、引数の個数違いは`ArityError`になります。
バインドは位置引数のみです（ホスト関数はキーワード引数を取りません）。メソッド・ハンドル・キーワード束縛などの
より豊かな表面が要る場合は、`culebra wrap`（§3）でクラスを宣言してください。宣言したクラスはAOTを含む全レーンに効きます。

### 自分の embedder から AOT 経路を組み込む

通常のembedderに`libculebra_rt.a`は関係ありません。サポートされる経路はヘッダのinclude（と上のCファイルのコンパイル）で、
スクリプトをin-processで走らせるだけならarchiveは要りません。archiveが必要になるのは1つの場合だけで、
`culebra build`と同じく`culebra::JIT::build_object`を駆動して**standaloneバイナリを出力したい**ときです
（[§1](#1-standalone-バイナリビルドculebra-build)）。archiveは`culebra_aot_bootstrap`と、
生成オブジェクトが呼ぶランタイムヘルパを供給します。レイアウトは[§4](#4-共有-runtime-archive-レイアウト)にあります。

**入手先。** `-DCULEBRA_ENABLE_JIT=ON`でconfigureしたCMakeビルドは、`libculebra_rt.a`（と機能別archive）を
ビルドディレクトリに出力します。配布される`culebra`ドライバは同じarchiveを埋め込んで持っていて、
最初の`culebra build`で`$HOME/.cache/culebra/<fingerprint>/`に展開します。自前のlink手順からそのパスを指してもかまいません。

**オブジェクトの生成。** プログラムは`ModuleLoader`経由で読み込み、モジュールを`build_object`に渡します。
一覧がstdlib preambleを持っていなければ、`build_object`が`JIT::run`と同じく自分でspliceするので、
プログラムが名指すstdlibモジュールと組み込みtraitはそれと一緒に入ります。

```cpp
#include <culebra.h>
#include <frontend/module_loader.h>
#include <stdlib/bindings.h>

int main() {
  std::string src = "1 + 2";                  // 実際のホストではファイルから読む
  std::vector<std::string> msgs;
  culebra::ModuleLoader loader;
  auto modules = loader.load_program("prog.cul", src, msgs);

  culebra::install_jit_stdlib();
  return culebra::JIT::build_object(modules, "prog.o", /*opt_level=*/2);
}
```

**リンク。** 生成オブジェクトに必要なのは、archiveとdead-stripとC++ ランタイムだけです（重い機能を使わないプログラムの場合）:

```bash
# macOS
cc prog.o libculebra_rt.a -Wl,-dead_strip -Wl,-x -lc++ -o prog

# Linux (オブジェクトは非 PIC なので PIE 既定のディストロでは -no-pie が要る)
cc prog.o libculebra_rt.a -Wl,--gc-sections -Wl,-x -no-pie -lstdc++ -lm -o prog

# どちらも: 残ったシンボルテーブルを落とす (`culebra build` の既定動作)
strip prog
```

機能のnamespace（`Tensor` / `Http` / `Compress` / `SQLite` / `Regex` / `Canvas` / …、
[§4](#4-共有-runtime-archive-レイアウト)の表）を参照するプログラムは、その機能のarchiveを**force-load**する必要があります。
Mach-Oなら`-Wl,-force_load,<archive>`、ELFなら`-Wl,--whole-archive <archive>
-Wl,--no-whole-archive`を使い、さらにその機能の外部ライブラリも要ります。
単にappendしても効きません。base archiveの弱シンボルスタブが既にシンボルを満たしてしまい、
メンバがloadされないためです（この条件は[§4](#4-共有-runtime-archive-レイアウト)にあります）。

未捕捉のエラーの報告がそこに至った呼び出し（`  at`の行と`e.trace`）を
並べるのは、それを読む表をバイナリが持っているときだけです。`build_object`に
6番目の引数として、その表のオブジェクトを書く先のパスを渡し
（`build_object(modules, "prog.o", 2, false, "", "prog.trace.o")`）、
そのオブジェクトを`prog.o`の隣にリンクします。`culebra build --error-trace`は
どちらも行います。それなしで作ったバイナリは、各エラーを最初の1行だけで
報告し、`e.trace`は`nil`です。

これらの規則を書き写すより、ドライバを一度`CULEBRA_VERBOSE=1 culebra build prog.cul -o prog`で走らせるほうが早いです。
実際に使った`link:`コマンドラインが機能archive込みでそのまま表示され、embedderに必要なのも同じ形です。
（`--rt-lib=<path>`はCLI側の上書き用オプションで、crossビルドしたarchiveなどを指すのに使います。）

`CULEBRA_RT_DEFINE_RUNTIME`マクロは、`CULEBRA_RT_INLINE`タグ付きヘルパを`inline`から`extern "C"`に切り替えて、
archive側のTUがそれらのシンボルを唯一定義する場所になるようにします。ヘッダをincludeするembedderは**絶対に定義してはいけません**。
このマクロを定義してよいのは、AOT archiveの生成元TU（`src/runtime/culebra_rt.cc`）だけです。

### スモークテスト

リポジトリには契約を検証する小さなサンプルが含まれます:

* [`tests/embedding/mt_smoke.cc`](../tests/embedding/mt_smoke.cc)は、
  4つのホストスレッドがそれぞれtry/catch付きスクリプトをparseし、Embedセッションを実行します。
  JITパスでもさらに4スレッドが走ります。合計240並行実行です。
* [`tests/embedding/mi_smoke.cc`](../tests/embedding/mi_smoke.cc)は、
  1スレッド内で2つのRuntime（それぞれ自分のEmbedを持つ）を交互に切り替え、
  独立したPRNG状態と独立したJITフックセットを検証します。
* [`tests/embedding/define_smoke.cc`](../tests/embedding/define_smoke.cc)は、
  `Embed::define`を経由してスクリプトと`Embed::call`の両方からC++ 関数を呼び、
  推論型による誤引数の拒否も確認します。

## 3. C++ ライブラリのラッピング（`culebra wrap`）

`culebra wrap`は、あなたのC++ クラスをビルトインとして組み込んだ**拡張culebraバイナリ**を作ります。
ランタイムのforkもplugin ABIも不要です。短い宣言TUを書くとC++ コンパイラがglueを実体化し（pybind11流）、
結果は`--vm`・`--jit`・拡張バイナリの`culebra build`が作るAOTバイナリのすべてで同一に動きます。

### 宣言する

手元のheader-onlyクラスに対して:

```cpp
// vec2.hpp — culebra を一切知らない素の C++
namespace demo {
class Vec2 {
 public:
  Vec2(double x, double y);
  double len() const;
  void scale(double k);
  std::string show() const;
  Vec2 unit() const;          // 値返し
  static long dims();
};
}
```

宣言TUを1つ書きます:

```cpp
// vec2_binding.cpp
#include <interop/wrap.h>
#include "vec2.hpp"

namespace {
const bool registered = [] {
  culebra::wrap<demo::Vec2>("Geo", "Vec2")
      .ctor<double, double>({"x", "y"})
      .method<&demo::Vec2::len>("len")
      .method<&demo::Vec2::scale>("scale", {"k"})
      .method<&demo::Vec2::show>("show")
      .method<&demo::Vec2::unit>("unit")
      .static_method<&demo::Vec2::dims>("dims");
  return true;
}();
}
```

メンバ関数は*テンプレート*引数（`method<&T::m>`）なので、メソッドごとに
専用のthunkがコンパイルされます。引数名は省略可能で、エラーメッセージと
実行時のキーワード束縛に使われます。

宣言するのは構築（`ctor`）だけで、破棄は宣言しません（`.dtor`ビルダーはありません）。ラップした型の`~T()`は、
ハンドルが継承する確定drop機構（下記参照）が自動的に呼び出すので、書くのはC++ のデストラクタだけです。

### ビルドする

```sh
culebra wrap vec2_binding.cpp -o ext-culebra
# ビルド済みライブラリにリンクする場合:
culebra wrap mylib_binding.cpp --link "-L/opt/mylib/lib -lmylib" -o ext-culebra
```

`culebra wrap`はculebraのソースツリー（このバイナリのビルド元、または
`$CULEBRA_HOME`）にあなたのTUを加えて再ビルドし、`~/.cache/culebra-wrap/`
にキャッシュします。ccacheがあれば実質「宣言のコンパイル + relink」で
済みます。`--lto`を付けると最適化されたバイナリになります（ビルドは遅くなります）。
`--build-dir <dir>`を渡すと`<dir>`でビルドします。ccacheは
`CCACHE_BASEDIR`からの相対パスでキャッシュを引くので、同じチェックアウトの
既存ビルドと同じ深さのディレクトリを選び、`--lto`の有無も揃えれば、
そのビルドのオブジェクトを再利用できます。

### 使う — 全 backend で

```culebra
# doctest: skip
let v = Geo.Vec2(3.0, 4.0)  # `Geo.Vec2.new(3.0, 4.0)`と同じ呼び出し
inspect(v.len())  # => 5
v.scale(2.0)
let u = v.unit()  # 値返し -> 新しい所有インスタンス
v.drop()          # ~Vec2 が「いま」走る（確定的）
v.len()           # !! ClosedError
```

`ctor`を宣言すると束縛された名前が呼び出し可能になるので、`class`と
同じ書き方で構築でき、`type_of(Geo.Vec2)`は`'Class'`を返します。
`ctor`を宣言せずにbindした型（ファクトリ経由でしか得られないハンドル）
は呼び出し不可で、通常の`Object`のままです。

ラップされたインスタンスは完全なlifetimeモデルを持つリソースです:
scope終端の確定drop（循環込み）、冪等な明示`drop()`、use-after-dropの
`ClosedError`。呼び出しが使っているインスタンス（そのメソッドが走っている、または
ネイティブが引数として持っている）は、その呼び出しの下では解放されません。呼び出しが走らせた
プログラムのコードからの`drop()`は断られ、dropのエラーと同じく報告され
（[言語仕様 §17](language.ja.md)）、インスタンスは使えるまま残ります。
`ext-culebra build script.cul`のAOTバイナリにもバインディングが載ります。

ラップされたインスタンスは、他のインスタンスと同じようにクラスを名乗ります。
`type_of(v)`は宣言した名前（`'Vec2'`）で、`v: Vec2`の引数にそのまま渡せます。
名前は値を作ったクラスから来るので、フィールドを書いて名乗ることはできません。
メソッドもクラスの側にあるので、traitが問い合わせる内容は宣言が実際に持つ
メソッドと一致します。

状態はC++側にあり、フィールドを1つも持ちません。`keys()`は空、`size()`は0、
フィールドへの書き込みと削除・spread・`JSON.stringify`は`TypeError`、表示は
クラス名と空の中身です。それ以上を言いたいときは`__str__`という名前で
メソッドを宣言してください。同じ名前の別のクラスのインスタンスはこれでは
なく、メソッドに渡すと`TypeError`を送出します。isolateを越えることは
できません（`SendError`）。送り元のスレッドが所有するオブジェクトを指して
いるためです。

ラップしたC++ボディ（ctor・メソッド・staticのいずれも）が例外を投げても
プロセスの外には出ません。`std::exception`は`what()`を持つcatch可能な
`RuntimeError`になり、位置は他のエラーと同じく呼び出し箇所です。ボディが
`culebra::CulebraError`を投げた場合はkindとメッセージがそのまま通ります。

バインディングとラップ対象ライブラリ（`--link`）がAOTバイナリに載るのは、
スクリプトがラップ名前空間を参照したときだけです。`ext-culebra`でビルドしても
ラップクラスを一切使わないプログラムは、ラップ対象ライブラリを一切リンクせず、
素の`culebra build`と同じサイズになります。判定は保守的な識別子マッチ
（`Geo`等）なので、過剰リンクはあっても不足リンクはありません。これは
[§4](#4-共有-runtime-archive-レイアウト)で説明する`Tensor` / `Http`と
同様に、使われたときだけリンクする仕組みを`libculebra_rt_wrap.a`に適用したものです。

### マーシャリング

| C++ | Culebra |
|---|---|
| `long` / `int` | `Long` |
| `double` / `float` | `Float` |
| `bool` | `Bool` |
| `std::string` / `std::string_view` / `const char*` | `String` |
| 値返しの`T`・`std::unique_ptr<T>` | ラップ済み`T`の所有インスタンス |
| `std::shared_ptr<T>` | shareを1つ保持するインスタンス |
| `U&` / `const U&` / `U*` / `const U*`（ラップ済み`U`、methodの引数のみ） | `U`のハンドル（後述） |

ラップ済みクラスの`T&` / `const T&`返しは、`.method`では**コンパイルエラー**です。参照は所有の形ではないためです。
`.borrowed_method`で宣言してください:

```cpp
.borrowed_method<&Box::inner>("inner")     // Counter& inner()
```

結果は**借用ハンドル**です。所有せず（dropはno-op）、存在する間は親を生かし、アクセスごとに検証されます。
親が明示dropされた場合と、借用を取得したあとに非constメソッドで変更された場合は、解放または再配置済みのメモリに
触れる代わりに`ClosedError`になります（各インスタンスはgenerationカウンタを持ち、非const dispatchが自動でbumpします）:

```culebra
let b = __Foreign.Box.new(3)
let c = b.inner()
b.reset(9)  # 非 const -> generation bump
c.value()   # !! ClosedError
```

借用を無効化しないことが確実な非constメソッドは、bumpの対象から外せます:
`.method<&T::touch>("touch", {}, culebra::wrap_policy::preserves_borrows)`。
const性やこのフラグの誤宣言は著者の契約違反（sol2/pybind11と同じ建付け）ですが、起きるのは
「staleエラーの過剰または欠落」であり、culebra側のメモリ安全性が損なわれることは決してありません。

methodの引数はラップ済みクラスを直接名指せます。**引数はその呼び出しの間だけ呼び出し元のハンドルを借用し、
所有権を移すのは戻り値だけ**です（上の値返し/`unique_ptr`/`shared_ptr`の行の鏡像）。`U&`/`const U&`は
`U`の生きたハンドルを要求し、`U*`/`const U*`はそれに加えて`nil`も受け付けます。非constの`U&`/`U*`は、
非constのreceiverが自分自身のgenerationを進めるのとまったく同じ形で、その引数自身のgenerationを進めます。
ラップ済みクラスの値渡し・`U&&`・スマートポインタ引数には委譲すべき所有権が無いのでサポート対象外です
（`.method`宣言はコンパイルエラーになります）:

```cpp
void merge(const Counter& o) { value_ += o.value_; }  // 借用のみ、bumpしない
void steal(Counter& o) { value_ += o.value_; o.value_ = 0; }  // oをbump
void add_maybe(Counter* o) { if (o) value_ += o->value_; }  // nil可
```
```culebra
let c = __Foreign.Counter.new(1)
let o = __Foreign.Counter.new(2)
c.merge(o)      # oは変化しない
c.add_maybe(nil)
```

末尾の引数にはデフォルト値を持たせることができ、呼び出し側は省略できます。宣言するエントリは素の名前でなく
`{"name", value}`にします。valueにできるのはbool・整数・float/double・文字列と、`U*`/`const U*`引数の`nullptr`です
（ここには式評価器が無いので、デフォルト値は常にC++側のリテラルです）:

```cpp
.method<&Counter::bump_by>("bump_by", {{"n", 1L}})
.method<&Counter::scale>("scale", {"k", {"off", 0L}})
```
```culebra
let c = __Foreign.Counter.new(1)
c.bump_by()          # nは既定で1
c.bump_by(n: 5)
c.scale(2)           # offは既定で0
c.scale(2, off: 1)
```

optional引数は末尾に連続していなければならず、この2つの拡張はどちらも`.method`/`.borrowed_method`限定です。
`.ctor`/`.static_method`の引数は常に必須で、ラップ済みクラスをまだ名指せません。

コンテナ（`std::vector`/`std::map`）とコールバックは自動ではマーシャルされません。それらが要るメソッド
（呼び返す`Function`や、読み取る任意の`Object`を取るもの）は、`.raw_method<&thunk>(name, params)`で宣言し、
thunkを手で書きます。宣言的な部分はそのまま効くので、パラメータ名・キーワード引数・既定値は変わりません。
引き換えに、deducedな側がただで得ている次のことを、thunkが自分で行います:

- selfと引数は借りるだけにします。メソッドはselfと引数を持つ入口の後ろで動き、thunkが戻るか投げたときに入口が解放するので、thunkは解放しません。呼び出しの後も持ち続ける値には、retainを呼びます。
- 引数を使う前に型検査します。`jit_check_args`はdeducedな経路にしかなく、`jit_handle_self`は渡されたものをそのまま解釈するので、ハンドルのスロットに未検査のスカラーが入ると`TypeError`ではなく野良ポインタになります。
- レシーバを`wrap_detail::jit_handle_self<T>`で解決し、引数を読み（`TAG_UNFILLED`のスロットは呼び出し側が省略したもの）、結果は`surface_native_error_at_call_site`を通して`__ret`へ書きます。こうすると本体からのC++例外がプロセスを抜けず、呼び出し位置で捕まえられるエラーになります。

`CodeGen.Program.run`の`natives:`表がこのリポジトリ内の実例です。

このワークフローのend-to-end検証は`tests/wrap_test.sh`が行います。

### Searchにsplitterを挿す

`Search`は解析器からsplitterを受け取りますが（[stdlib.ja.md §39](stdlib.ja.md#39-search)）、
そのsplitterは自分のクラスでもかまいません。`<interop/search_splitter.h>`（culebraの他のヘッダを何もincludeしないヘッダ）の
`culebra::search::ISplitter`を継承し、上と同じように`wrap<T>`で宣言します。それ以外に宣言するものはありません。
契約を継承していることで、そのハンドルは解析器の`splitter`に渡せるようになり、索引は`split`をネイティブに呼びます。
文書ごとにプログラムへ戻ることはありません。

```cpp
// stemmer_binding.cpp
#include <interop/search_splitter.h>
#include <interop/wrap.h>

class Stemmer : public culebra::search::ISplitter {
 public:
  // `text`を`offset`から末尾まで切る: 語ごとに emit(term, position, length) を
  // 開始位置が戻らない順で呼び、消費したバイト数を返す。
  size_t split(std::string_view text, size_t offset,
               const culebra::search::SplitEmit& emit) const override {
    // ... 解析器のループ ...
    return text.size() - offset;
  }
};

namespace {
const bool registered = [] {
  culebra::wrap<Stemmer>("Text", "Stemmer").ctor();
  return true;
}();
}
```

```culebra
# doctest: skip
let idx = Search.Index.new(analyzer: { splitter: Text.Stemmer.new() })
```

契約はヘッダのコメントにあります。同じsplitterが、文書を足すときと問い合わせを解析するときの両方で走るので、
決定的で、複数スレッドから呼べる必要があります。範囲は`text`へのUTF-8バイトオフセットで、UTF-16で話す解析器は
出口で変換します。語は、範囲が指すバイト列と同じでなくてもかまいません。形態素解析器は原形を索引に入れ、
範囲は表層のままにするので、原形で検索すると書かれたとおりの文字列がハイライトされます。ただし、範囲の開始位置は
戻ってはいけません。直前の語と同じバイトから始まる語は同じ語位置の候補になり（複合語とその構成語。
Luceneの`positionIncrement == 0`）、あとから始まる語は範囲が重なっていても次の位置になります。
それ以外をエンジンは信用しません。開始位置が戻る語や、書記素クラスタの境界で切れていない語は索引に入れず捨て、
追加する側と問い合わせる側で同じように扱います。実体はあなたのものです。ハンドルをdropすると、
それで作った索引の次の`add`か`search`は`ClosedError`になります。

## 4. 共有 runtime archive レイアウト

上記3つのワークフローはすべて、生成バイナリや埋め込みバイナリがLLVM依存を持たずに済むよう、
static **runtime archive**を出荷します。CMakeは`-DCULEBRA_ENABLE_JIT=ON`で、base archive 1つと、
重い機能ごとに1つ（2^Nの組合せでなくN+1）を出力します:

| Archive | 内容 |
|---|---|
| `libculebra_rt.a` | base。全部入りだが、各機能のchokeは**弱シンボルのスタブ**（ここから呼べるコードはBLAS・OpenSSL・zlib・sqlite3・正規表現エンジンに到達しない）。サブプロセス層、画像デコーダ（stb_image / stb_truetype）、cpp-peglibパーサジェネレータ（`PEG`）は外部ライブラリを引かないのでこのarchiveに直接コンパイルされ、chokeではなく下のnamespace-group単位のdead-strippingに委ねられる |
| `libculebra_rt_tensor.a` | 強いtensor choke 3種: バックエンド側（BLAS / Accelerateを引く）、汎用の算術経路が到達してしまうelementwiseカーネル、そしてVJPがtlのeagerなデバイスカーネルを呼ぶ`backward`（[§1](#tensor-free--http-free-バイナリ)参照） |
| `libculebra_rt_http.a` | 強いhttp choke（OpenSSL + zlibを引く） |
| `libculebra_rt_http_notls.a` | 同じchokeをcpp-httplibのTLS無しでビルドしたもの。`--no-tls`のときこちらが代わりにforce-loadされる（[§1](#tls抜きでhttpをビルドする)参照）。アーカイブが2本ある唯一の軸で、1回のリンクは必ず片方だけを取り、baseはどちらも持たない |
| `libculebra_rt_compress.a` | 強いcompress choke（zlibを引く。`to_png`もこれに乗る） |
| `libculebra_rt_sqlite.a` | 強いsqlite choke＋sqlite3 amalgamation |
| `libculebra_rt_regex.a` | 強いregex choke（cpp-regexlibエンジン、約320 KB） |
| `libculebra_rt_search.a` | 強いsearch choke（cpp-searchlibエンジン。転置索引・簡潔データ構造・問い合わせ文法）。下のモデル読み込みは、ここでは弱いスタブ |
| `libculebra_rt_search_segmenter.a` | 強いsegmenter choke（`Search.segmenter`の背後にあるcpp-segmentlibのモデルバックエンド、約140 KB）。プログラムが`segmenter`を名指したときだけforce-loadされるので、モデルを読まない検索プログラムはこれを運ばない |
| `libculebra_rt_foreign.a` | foreign objectのテストが書かれている`__Foreign` wrapフィクスチャ（静的な`wrap<T>`レジストラなので専用archiveが要る） |
| `libculebra_rt_canvas.a` | raylibのwindowバックエンド（windowビルドのみ。baseはheadlessスタブを持つ） |
| `libculebra_rt_audio.a` | Audioのバックエンド: raylibの音声モジュールを単独でビルドしたもの。windowのコードもSDLも引かない（baseは無音のスタブを持つ） |
| `libculebra_rt_scene.a` | Sceneのwrap registrar（raylibを引く。baseには一切入っていない） |
| `libculebra_rt_webview.a` | Webviewのwrap registrar（OSのWebViewフレームワーク。baseには一切入っていない） |
| `libculebra_rt_wrap.a` | `culebra wrap`のバインディング |

`culebra build`（および拡張された`ext-culebra build`バイナリ）は常にbaseをlinkします。機能archiveを**force-load**するのは、
ソースASTがそのnamespace（`Tensor` / `Http` / `Compress` / `SQLite` / `Regex` / `Canvas` / `Audio` / `Scene` /
`Webview`、あるいはラップされたnamespace）を参照するときだけで、同じ条件でその外部ライブラリ（BLAS /
OpenSSL / zlib / …）も付けます。強いchokeがbaseの弱スタブを上書きするので、これらの機能をどれも使わないプログラムは、
どのarchiveもlinkしません。

標準ライブラリ自身のdispatch表も、namespace単位で同じようにlinkされ
ます。各namespaceの行（`Math.abs`や`Isolate.spawn`が実行時に解決する
adapter）とその正準シグネチャは、baseアーカイブが定義はするが自分では
参照しない*group*を成し、プログラムのオブジェクトがgroupの一覧（全stdlib
namespace分。ソースが名指ししないものはnullエントリ）を運びます。名指し
されたgroupの行だけがdead-strippingを生き残り、それらだけが到達していた
ものも一緒に落ちます。走査はプログラムとspliceされたpreambleに対する字句
単位なので、`let m = Math; m.abs(x)`は`Math`を名指ししたと数え、lazy
モジュール内の`_Canvas`は`Canvas`がそのモジュールを引き込んだ時点で数え
ます。isolate間の値転送コード（値のシリアライズ、channelのendpoint、
`Shared`のview）も同じ仕組みに乗ります: 汎用のプロパティ／添字読み取り
経路は`Shared` viewの読み手にviewのコンストラクタが設定するフック経由で
届き、シンボルでは参照しないので、そのコードを参照するのは`Shared` /
`Isolate` / `Parallel` / `Net`のadapterだけになり、それらのgroupと一緒に
落ちます。ランタイム自身のメッセージは`std::format`ではなくculebraの小さな
フォーマッタ（`include/base/format.h`）で組み立てます。`std::format`の実装は
1つの引数visitorが整数・浮動小数・文字列のformatterをまとめて名指しするので
リンク単位が1ブロックになり、到達する呼び出しが1つあるだけでhelloが15%
太るためです。補間の書式指定（`"{x:.2f}"`）を書いたプログラムは今も
`std::format`をリンクします。その書式こそ`std::format`のミニ言語だからです。
機能軸と合わせて、これが`print("hello")`のバイナリをLinux x86-64で0.34 MB前後
に保っています。走査が見落としたnamespaceは黙って`nil`に読めたりはせず、
到達した時点でそのnamespace名を含む`InternalError`になります。

これらのアーカイブはcpp-embedlibによって **`culebra`ドライバに
直接埋め込まれています**。ドライバは単体で完結する1バイナリで、
サイドカーの`.a`ファイルを別途インストールする必要はありません。
deflate圧縮して格納しており、ドライバ内で37.4 MBのところ11.9 MB
です。`culebra build`の初回呼び出し時に必要なアーカイブを
`$HOME/.cache/culebra/<fingerprint>/lib*.a`へ展開し、2回目以降は
キャッシュを再利用します。fingerprintは埋め込みアーカイブのコンテ
ンツハッシュなので、`culebra`を再ビルドすると自動的に旧版のキャッ
シュと分離されます。

機能軸が**丸ごと**リンクするサードパーティ製の静的ライブラリも、
同じ置き場に自分の名前で同居します: `Http`のOpenSSL（`libssl.a` /
`libcrypto.a`）、`Canvas`のウィンドウバックエンドと`Scene`が使う
vendored SDL3 / raylib（`libSDL3.a` / `libraylib.a`）。これらは
ランタイムアーカイブの一部ではありません（`-l`で渡すと参照された
分しか引かれず、それでは目的を果たさないため）。かといってパスで
名指すこともできません: それぞれが置かれていたディレクトリは
ドライバをビルドしたマシンのもの（ディストリのディレクトリ、
Homebrewのprefix、MSYS2のツリー、CIランナーの依存キャッシュ）で、
リンクが走るのはユーザーのマシンだからです。そこで各機能軸のリンク
断片はこれらを名前で書き（`@libssl.a@`）、`culebra build`が`cc`へ
コマンドを渡す前に同じキャッシュへ解決します。素の`-l`のまま残すのは
どのマシンにもあるもの（`-lz`・`-lstdc++`・`-lpthread`・OSの
フレームワーク）だけです。断片にパスを焼き込むことはCMakeがconfigure
時に拒否し、`tools/checks/check_aot_link_portability.sh`が実際のリンク行を
読み返して1本も無いことを証明します。他のAOTテストはすべてビルド
ツリーの中で走るので、焼き込まれたパスがたまたま存在してしまうためです。

`culebra build --target=<triple>`は現状ホストアーカイブのみです。埋め込み/キャッシュされたアーカイブはホスト向けに
ビルドされているためです。クロスターゲットには`--rt-lib=<path>`で対応するarchiveを指定してください
（ターゲットごとのauto-buildはroadmap。手動クロスビルドの手順は[§1](#1-standalone-バイナリビルドculebra-build)を参照）。
