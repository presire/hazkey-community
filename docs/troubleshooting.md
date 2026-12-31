# トラブルシューティング

## マルチGPU環境でhazkey-community-serverがSIGILLでクラッシュする

NVIDIA GPUとAMD/Intel iGPUが同居する環境 (両方のVulkan ICDがインストール済み) において、  
`hazkey-community-server`が起動直後にSIGILL (signal 4) でクラッシュする現象があります。  

([上流Issue #29](https://github.com/7ka-Hiira/hazkey/issues/29))  

**原因**:  
ニューラル変換初期化時にVulkan loaderがシステム内の全ICDをロードし、  
ベンダー混在の競合状態でSwiftランタイムのprecondition failure (`ud2`命令、SIGILL) が発生します。  

SIGILLはtrap命令のため`do/catch`で捕捉できません。  

**コミュニティ版の自動回避 (隔離プローブ方式)**:  

`hazkey-community-server`は起動のたびに、  
GPUバックエンド (Vulkan) のロードをまず**隔離した子プロセス** (自分自身を`--probe-backends`で再実行) で試します。  

この子プロセスがクラッシュ・タイムアウト (デフォルト：5秒)・異常終了した場合、実サーバ本体を巻き込まずに危険なドライバ組み合わせを検出し、  
そのセッションはVulkanを含まないバックエンドディレクトリから読み込み直して、**CPU専用のニューラル変換に自動フォールバック**します。  

GPUアクセラレーションが無言で無効化されないよう、フォールバックが発生した場合は設定UI ([AI]タブ) に警告バナーが表示され、  
`~/.config/hazkey-community/env`で単一ICDを固定してから使用中のフレームワークを再起動するよう案内します。  

下記のいずれかが設定されている場合、  
その明示指定を信頼してこの安全確認プローブ自体を省略します。(ユーザの明示指定が最優先)  

- `VK_DRIVER_FILES`
- `VK_ICD_FILENAMES`
- `VK_ADD_DRIVER_FILES`
- `VK_LOADER_DRIVERS_SELECT`
- `VK_LOADER_DRIVERS_DISABLE`

<br>

> [!NOTE]
> **旧方式との違い**:  
> 以前は、`hazkey-server.sh` (ラッパースクリプト) が、`VK_DRIVER_FILES` / `VK_ICD_FILENAMES`未設定時に  
> 「最初に検出したベンダーのICDへ固定する」ヒューリスティックを実装していましたが、  
> 最初に列挙されたマニフェストが未認識ドライバやアーキテクチャ不一致のドライバだった場合、動作するGPUが無言で不可視になる問題がありました。  
> ([Issue #2](https://github.com/presire/hazkey-community/issues/2))  
> 
> 現在のラッパースクリプトは、Vulkan ICDの選択に一切関与せず、Vulkan Loaderの標準探索にそのまま委ねます。  
> (Vulkan Loader >= 1.3.219とMesa >= 25.2.1の組み合わせでは、loaderがアーキテクチャ不一致のマニフェストを自動的に除外)  
> 
> マルチベンダー構成のクラッシュ対策は、上記の隔離バックエンドプローブに一本化されています。  

それでも症状が出る・特定のGPUに固定したい場合は、  
`~/.config/hazkey-community/env`ファイルで`VK_DRIVER_FILES` / `VK_ICD_FILENAMES`を設定してください。  

(書式・設定例は、[設定・環境のリファレンス](./configuration.md)を参照)  

Vulkanを完全に無効化したい場合は、`-DGGML_VULKAN=OFF`の[CPU専用ビルド](./build.md#ビルドオプション)も可能です。  

ICDのファイル名はドライバにより異なります。  
- NVIDIA:  
  `nvidia_icd.json`  
- AMD Mesa:  
  `radeon_icd.json`  
- AMD公式:  
  `amd_icd.x86_64.json`  
- Intel Mesa:  
  `intel_icd.x86_64.json`  

実際のファイル名は、`ls /usr/share/vulkan/icd.d/`コマンドで確認してください。  

<br>

## Fcitx 5が新しいバージョンを認識しない

```sh
fcitx5-remote -r                          # 設定リロード
rm -rf ~/.cache/fcitx5/hazkey-community/  # キャッシュクリア
systemctl --user restart fcitx5.service   # 完全再起動
```

学習データは、`~/.local/state/hazkey-community/`ディレクトリ内に保持されるため失われません。  

<br>

## XIMを使用するアプリケーションで読みと変換結果が重複表示される

X11環境でXIMを使用するアプリケーションに入力した時、入力中の読みと変換結果が同じ行に連結されて表示される場合があります。  
これは、Fcitx 5のXIMフロントエンドでOn The Spotスタイルが無効になり、入力パネル側の表示にフォールバックしている時に発生します。  

<br>

**対処方法**:  

1. Fcitx 5の設定ツール (`fcitx5-configtool`) またはデスクトップ環境の入力メソッド設定を開きます。  
2. [X Input Methodフロントエンド]の設定で、[XIMでOn The Spotスタイルを使う]チェックボックスを有効にします。  
3. 設定ファイルで指定する場合は、次のように記述します。  

   ```ini
   # ~/.config/fcitx5/conf/xim.conf
   
   UseOnTheSpot=True
   ```

   `XDG_CONFIG_HOME`を設定している場合は、`$XDG_CONFIG_HOME/fcitx5/conf/xim.conf`を使用します。  
   `[General]`などのセクションを付けると、Fcitx 5では設定が読み込まれません。  
4. Fcitx 5を完全に再起動し、対象アプリケーションも再起動します。  
   
   ```sh
   fcitx5 -r
   # または
   systemctl --user restart fcitx5.service
   ```
   
   `fcitx5-remote -r`だけでは、既存のXIMサーバに設定が反映されない場合があります。  

<br>

## マクロキーや外付けキーボードの入力時だけ別のキーボード配列になる

X11環境で、US配列に設定しているにもかかわらず、マクロキーや後から接続したキーボードで入力した時のみ、  
日本語配列 (`jp`) として入力される場合があります。  
(例: `[Shift] + [2]`で、`@`ではなく`"`が入力される)  

**原因**:  
X11では、キーボードのデバイスごとに配列を保持しており、最後に入力したデバイスの配列が全体に適用されます。  
後から接続・再認識されたデバイスには、システムのデフォルトの配列が設定されるため、  
システムのデフォルトが`jp`の場合は、そのデバイスで入力した時に全体が日本語配列に切り替わることがあります。  

マクロキーは、同じキーボードでも別のデバイスとして認識される場合があります。  
なお、Hazkey Communityはキーボード配列を変更しません。  

**確認方法**:  
症状が出た後、入力メソッドを再起動・操作する前に、ターミナルで次のコマンドを実行し、5秒以内にマクロキーを押下します。  

```sh
sleep 5; xkbcomp -w0 "$DISPLAY" - | grep xkb_symbols
```

例えば、US配列に設定しているにもかかわらず、`"pc+jp+inet(evdev)"`のように`jp`が表示された場合は、この現象が起きています。  
ただし、USと日本語の両方の配列を登録している場合は、`"pc+us+jp:2+inet(evdev)"`のように常に両方が表示されるため、この方法では判別できません。  

`setxkbmap -query`は、最後に設定された配列の名前を表示するだけで、実際の配列と異なる場合があるため、この確認には使用できません。  

**対処方法**:  

1. 次のコマンドで、接続中の全てのキーボードをUS配列に戻します。  
   (キーボードを接続し直した場合やログインし直した場合は、再発することがあります)  
   
   ```sh
   setxkbmap us
   ```
   
2. 再発を防ぐ場合は、システムのデフォルトの配列をUS配列に変更して、PCを再起動します。  
   - Debian等:  
     `/etc/default/keyboard`の`XKBLAYOUT`を`"us"`に変更します。  
     `XKBVARIANT`に日本語配列用の値 (`kana`等) がある場合は、`""`に変更します。  
     (デスクトップ環境を使用しないコンソール画面の配列も変わります)  
   - Fedora・openSUSE等:  
     `sudo localectl --no-convert set-x11-keymap us`コマンドを実行します。  
     (キーボードのモデルやオプションを設定している場合は、同じコマンドの引数で指定し直してください)  

<br>

## IBusが新しいバージョンを認識しない

```sh
ibus restart                              # デーモン再起動
ibus list-engine | grep hazkey-community  # Hazkey-Community が出なければ component 登録を確認
```

component XML (`${CMAKE_INSTALL_DATADIR}/ibus/component/ibus-hazkey-community.xml`) が配置されているかも確認してください。  

<br>

## サーバに接続できない

```sh
pgrep -af hazkey-community-server                         # 起動確認
ls -la "$XDG_RUNTIME_DIR"/hazkey-community-server.*.sock  # ソケット確認
```

サーバプロセスが終わっている場合は、使用中のフレームワーク (Fcitx 5 / IBusデーモン) を再起動すると再度起動します。  

手動起動での切り分けは、インストール先の`hazkey-community-server` (ラッパースクリプト) を実行して確認できます。  

<br>

## SELinuxの拒否でサーバが起動しない・GPUが使用されない

`/usr`以外 (`/usr/local`、`/opt`、ホームディレクトリ) にインストールした場合に、  
SELinuxの拒否により、サーバが起動しない、あるいは、GPUが使用されないことがあります。  

まず、SELinuxの拒否が原因かを確認してください。  

```sh
getenforce                                                # Enforcingなら、SELinuxが有効
sudo ausearch -m AVC,USER_AVC -ts recent | grep hazkey    # 拒否ログの確認
```

拒否が記録されている場合は、Hazkey Community専用のSELinuxポリシーモジュールを導入してください。  
CMakeで`-DENABLE_SELINUX=ON`を指定してビルドし、インストールします。  

手順と、ラベルの付け直し・Booleanの設定・一時的な回避方法は、[selinux/README.md](../selinux/README.md)を参照してください。  

原因の切り分けだけを行う場合は、変換サーバのドメインだけをpermissiveにできます。  
(モジュールの導入後に限る。切り分けが終わったら、必ず元に戻してください)  

```sh
sudo semanage permissive -a hazkey_community_server_t
sudo semanage permissive -d hazkey_community_server_t
```

<br>

## ユーザ辞書が反映されない

- `~/.config/hazkey-community/user_dictionary.tsv`の書式 (`読み<TAB>単語<TAB>コメント[<TAB>品詞[<TAB>exact]]`) を確認してください。  
- サーバはファイルの更新日時を監視して自動再読込しますが、  
  反映されない場合は、`pkill -u $USER -f '^([^ ]*/)?hazkey-community-server( |$)'`コマンドを実行してサーバを再起動してください。  

<br>

## ニューラル変換のGPUデバイスが選択肢に出ない

- `vulkaninfo --summary`コマンドでGPUが列挙されるか確認してください。  
- Vulkanドライバ導入後は、使用中のフレームワーク (およびサーバ) の再起動が必要です。  
- CPUでもニューラル変換は使用可能です。  
  バックエンドデバイスに[CPU]を選択してください。  

<br>

## GPUでの変換中にhazkey-community-serverが異常終了する

旧世代のGPU (Radeon HD 7000 / HD 8000 / R7 200シリーズ等のGCN 1.0) では、  
バックエンドデバイスにGPUを選択すると、Vulkanドライバがニューラル変換の推論中にクラッシュする場合があります。  

起動時の隔離プローブはバックエンドの読み込みだけを確認するため、推論中のクラッシュは防げません。  

**コミュニティ版の自動回避 (クラッシュ記録方式)**:  

`hazkey-community-server`は、GPUで推論している間にクラッシュした場合、  
終了の直前に`~/.local/state/hazkey-community/zenzai_gpu_crash`へデバイス名を保存します。  

次の起動時にこのファイルがある場合、  
そのデバイスを選択したプロファイルのバックエンドデバイスを[CPU]へ書き換えて保存し、ファイルを削除します。  

現在のプロファイルを切り替えた場合は、設定画面 ([AI]タブ) に、CPUへ切り替えたことを伝える警告バナーが表示されます。  

- 自動ではGPUへ戻りません。  
  ユーザが手動で[AI]タブでGPUを選択し直して保存すると、再びGPUを使用します。  
- 最初の1回のクラッシュは防げないため、その時に入力中だった文字は失われます。  
- メモリ不足等でOSに強制終了された場合、推論の処理がスタックを使い切って異常終了した場合、  
  GPUのハングで画面全体が固まった場合は、記録されないことがあります。  
- GPUの選択中に、GPUと無関係な不具合で変換中にクラッシュした場合も、CPUへ切り替わります。  

<br>

## 変換の遅れや異常終了の原因を調べる

CPU / GPU / iGPUで、変換の遅れ・カクつき、`hazkey-community-server`の異常終了、GPUからCPUへの切り替え、  
GPUとCPUで変換結果が異なる等の不具合が起きた場合は、  
ソースツリーの`hazkey-server/benchmark/neural_diagnose.py`で原因の候補を調べることができます。  

設定とデータを隔離した別のサーバを起動して計測するため、稼働中のサーバ・設定・学習データは変更しません。  
計測するサーバは、デフォルトではインストール済みのものです。  

インストールしたバージョンと同じタグのソースツリーで実行してください。  
(ビルドツリーのサーバを計測する場合は、`--build-dir`を指定します)  

```sh
python3 hazkey-server/benchmark/neural_diagnose.py run
```

- ダウンロード済みの全てのモデルを、CPUと全てのGPU / iGPUで、同じ内容で計測します。  
- 起動直後の変換、しばらく操作を止めた後の1打鍵目、2番目の候補で確定した直後の打鍵の所要時間と、  
  その時のGPUの電源の状態・クロック・シェーダーのコンパイル数・CPUのクロック等を記録します。  
- サーバの異常終了 (シグナル)・GPUからCPUへの切替・カーネルのログに出たGPUのリセット・GPUとCPUの変換結果の違いも記録します。  
  (カーネルのログは、読む権限が無い場合は記録されません)  
- 1打鍵の所要時間を、通信・Hazkey Community本体・変換エンジン・llama.cppランタイム・GPUの待機等の層に分けて記録します。  
  (下記の「レポートの読み方」を参照)  
- 他のアプリがCPUを使い切っている時の変換の遅れ (`contention`) も計測します。  
  モデルとデバイスの組ごとに約10秒間 (`--quick`の場合)、使用できるCPUの全てのコアを使用するため、計測中はPCの操作が重くなります。  
- 変換サーバがCPUの割り当てを待機した時間・推論中のGPUのクロック・モデルの量子化の種類・GPUへ載せた層の数・GPUのタイムスタンプへの対応も記録します。  
- 結果は、`~/hazkey-neural-diagnose.md`と`~/hazkey-neural-diagnose.json.gz`に出力されます。  
  GitHub Issueに両方を添付してください。  

  (ホームディレクトリのパス・ユーザ名・ホスト名は置き換えて出力します)  
- 所要時間はモデルとデバイスの数で変わります。  
  (例: 6つのモデルをCPU・iGPU・単体GPUで計測した場合、`--quick`で約25〜35分。このうち`contention`は約3分)  

  開始時に見込みの時間を、計測中に進捗を標準エラーへ表示します。  
  計測中にPCがスリープしないよう、自動スリープと画面のロックを無効にしてください。  
- 途中で[Ctrl] + [C]キーを押下した場合は、計測を終えた構成が1つ以上あれば、終わった所までの結果を出力します。  
- Pythonのprotobufパッケージと`protoc`コマンドが必要です。  
  (インストール方法は、「[変換時間に占めるニューラル推論の割合](./neural-conversion.md#変換時間に占めるニューラル推論の割合)」を参照)  

<br>

| オプション | 内容 |
|:---|:---|
| `--quick` | 短時間版 (読み・止める時間・回数を減らす。`contention`も実行) |
| `--model <モデルファイルのパス>` | 計測するモデル (複数指定可)<br>(省略時はダウンロード済みの全てのモデル) |
| `--devices CPU,Vulkan0` | 計測するデバイス (カンマ区切り)<br>(省略時はCPUと全てのGPU / iGPU) |
| `--only startup` | 計測する試験 (`startup`・`idle`・`commit`・`contention`、複数指定可)<br>(省略時は全て実行。`contention`単独では`idle`との比は`-`) |
| `--output <保存するレポートファイルのパス>` | レポートの保存先<br>(デフォルト：`~/hazkey-neural-diagnose.md`) |
| `--prefix <インストール先>` | `/usr`・`/usr/local`以外へインストールしたHazkey Communityを計測 |
| `--build-dir <ビルドディレクトリ>` | ビルドツリーのサーバを計測 |
| `--keep` | 計測に使用した一時ディレクトリ (サーバのログ等) を残す |

普段の使用中に起きるカクつきは、`follow`で記録できます。  
手順は、`python3 hazkey-server/benchmark/neural_diagnose.py follow --setup`コマンドで表示されます。  

<br>

### レポートの読み方

レポートの先頭の「最適化の手掛かり」に、モデルとデバイスごとに、所要時間が最も長い層とその割合、および条件に該当する手掛かりを表示します。  
「層ごとの時間[ms]」の表は、1打鍵 (文字の入力と候補の取得) の所要時間を、重ならない6つの層に分けて、層ごとの中央値を表示したものです。  
1回の打鍵では6つの層の合計が所要時間と一致しますが、中央値の合計は所要時間の中央値と一致するとは限りません。  
(通常変換の行は、文字の入力を伴わない`getCandidates`のみです)  

| 層 | 内容 |
|:---|:---|
| 通信・起床 | 診断スクリプトと変換サーバの間の通信と、変換サーバの起床<br>(往復の時間から変換サーバ内の時間を引いたもの。Nagamochiの先読み等、要求の合間の処理の完了を待った時間を含みます) |
| 本体 | 変換エンジンを呼び出す以外の変換サーバの処理<br>(特殊な候補・誤字訂正の後処理・学習の注釈等) |
| AKKC非ニューラル | 変換エンジン (AzooKeyKanaKanjiConverter) の辞書の検索・候補の構築 |
| AKKCニューラル制御 | ニューラル変換の候補の評価等、変換エンジンがllama.cppを呼び出す以外の処理<br>(ニューラル変換がOFFの場合は、同じ列に「AKKCその他」の値を表示) |
| llama.cppのCPU側 | llama.cppの処理から待機を除いたもの<br>(CPUで推論する場合は、計算そのものを含みます) |
| 計測済みのホスト待機 | llama.cppがGPUの計算の完了を待機した時間<br>(GPUの計算・起床・低いクロックを含みます) |

- 「GPU区間 (参考)」の列は、GPUのタイムスタンプで計測した参考値です。  
  他の層と重なるため、合計には含めません。  
  (タイムスタンプ非対応・欠測・CPUの場合は`-`と表示します)  
- `-`の欄は、計測できなかったことを表します。  
  (0とは異なります)  
- 「不正」と表示された層は、計測の誤りを表します。  
  変換の遅れの原因ではないため、そのままGitHub Issueに添付してください。  
- 「層ごとの時間[ms]」の表の下に、層ごとの内訳と「実効帯域 (参考値)」の表を出力します。  
- 「CPU競合」の表は、`idle`との所要時間の比・CPUの割り当てを待機した時間・変換サーバのCPUの使用時間の比を表示します。  
  (カーネルが対応していない場合は、待機した時間を`-`と表示します)  
- 「環境」の表は、GPUへ載せた層の数・GPUのタイムスタンプへの対応・モデルの量子化の種類を表示します。  
- 推論中のGPUのクロックは、取得できた場合のみ記録します。  
  計測済みのホスト待機が所要時間の半分以上を占め、クロックが低い等の場合は、「最適化の手掛かり」に表示します。  
  (各打鍵の値と、量子化の型ごとの内訳は`.json.gz`に保存されます)  
- `follow`のレポート (`~/hazkey-neural-follow.md`、「層ごとの時間 (サーバ内) [ms]」) は、通信・起床を除いた5つの層を表示します。  
  また、「読みの長さごとの候補生成 (サーバ内) [ms]」の表は、確定前の読みが長くなるにつれて、候補の生成がどの程度遅くなるかを表示します。  
- 計測のための処理は、環境変数`HAZKEY_PERF_EVIDENCE`を設定した変換サーバのみで動作します。  
  (`run`は計測用に起動した別の変換サーバに設定します)  
