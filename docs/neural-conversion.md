# ニューラル変換 (Zenzai / Jinen v2 / Nagamochi) のセットアップ

Zenzaiは、llama.cppをバックエンドとするオプションのニューラル変換機能です。  
**GPU (Vulkan) がなくてもCPUだけで使用できます**。  

設定画面 ([AI]タブ) では、zenz系・jinen系等モデルの種類に依存しない表記として**「ニューラル変換」**を使用しています。  

> タブ見出し・有効化チェックボックス・カスタム重み・トグルホットキー・モデル管理ダイアログ等  
> protobufのフィールド名やウィジェットのオブジェクト名、ファイル名・環境変数名は引き続き`zenzai`を使用します。  

ローエンドGPUよりCPUの方が速い・安定な場合もあるため、必ずしもGPUが必要ではありません。  

<br>

## モデルの選択

Zenzaiモデルは、設定画面の[AI]タブにある[ニューラル変換モデルの管理]からダウンロード・有効化・削除できます。  
ダウンロード時は、受信バイト数とSHA-256の両方が照合されます。  

転送が30秒間停止した場合はタイムアウトし、再試行またはキャンセルを選択できます。  

現在提供されているモデルは以下の通りです。  

| モデル | サイズ | 特徴 | ライセンス |
|:---|:---:|:---|:---:|
| **zenz-v3.2-small** | 約74[MB] | 推奨<br>変換精度を重視した標準モデル | Apache-2.0 |
| **zenz-v3.5-xsmall** | 約58[MB] | 小型<br>右文脈・アラインメント区切りに対応 | CC-BY-SA-4.0 |
| **zenz-v3.2-xsmall** | 約21[MB] | 軽量<br>CPUで高速、精度はやや低め | Apache-2.0 |
| **zenz-v3.1-small** | 約74[MB] | 旧世代<br>既存環境との互換維持用 | CC-BY-SA-4.0 |
| **jinen-v2-small** | 約69〜210[MB]<br>(量子化により変動) | Qwen3ベース<br>量子化を選択可能 | CC-BY-SA-4.0 |
| **jinen-v2-xsmall** | 約25〜69[MB]<br>(量子化により変動) | Qwen3ベース<br>量子化を選択可能 | CC-BY-SA-4.0 |
| **nagamochi-v1-stage2** | 約79[MB] | RWKV-7ベース<br>入力履歴・訂正を使用する追加学習<br>訂正履歴を記録して使用 | Apache-2.0<br>(トークナイザはCC-BY-SA-4.0) |

新規利用は**zenz-v3.2-small**を推奨します。  
CPU中心で使用する・軽量重視の場合は**zenz-v3.5-xsmall**が適しています。  

v3.1はv3.2の後継に置き換えられているため、既存環境の再現用途以外での新規利用は推奨しません。  

<br>

### zenz-v3.5-xsmall (zenz-hc4ベース)

zenz-v3.5-xsmallは、[Miwa-Keita](https://huggingface.co/Miwa-Keita)氏が公開する**zenz-hc4**アーキテクチャの小型日本語変換モデルです。  
重みは、[CC-BY-SA-4.0](https://creativecommons.org/licenses/by-sa/4.0/)で配布されています。  

| モデル | 配布元 | 量子化 | サイズ |
|:---|:---|:---:|:---:|
| **zenz-v3.5-xsmall** | [Miwa-Keita/zenz-v3.5-xsmall-gguf](https://huggingface.co/Miwa-Keita/zenz-v3.5-xsmall-gguf) | `Q8_0` | 約58[MB] |

<br>

- **位置付け**:  
  zenz-v3.2-xsmallより正確な傾向で、zenz-v3.2-smallより軽いモデルです。  
  zenz-v3.2-smallの置き換えではありません。  
- **重みは非同梱・無改変**:  
  モデルの重みはHazkey-Communityのソース、インストール先、RPM/DEBパッケージ、ソースアーカイブのいずれにも同梱されず、改変もされません。  
  上記の配布元から利用者が取得した場合のみ使用されます。  
- **入力形式**:  
  zenz-v3と同じプロンプト形式で、話題・文体・好みの条件付け、右文脈、アラインメント区切りに対応します。  
  対応の有無はファイル名で判定するため、配布元のファイルをカスタム重みに指定する場合は、ファイル名を`zenz-v3.5-xsmall.gguf`に変更してください。  
  (配布元のファイル名`ggml-model-Q8_0.gguf`のままでは、アラインメント区切りが使用されません)  
- **精度**:  
  AJIMEE-Benchの200件での1位の完全一致は次の通りです。  
  
  | 条件 | zenz-v3.5-xsmall | zenz-v3.2-xsmall (Q5_K_M) | zenz-v3.2-small |
  |:---|---:|---:|---:|
  | llama.cpp単体CPU・貪欲生成 | 151 | 136 | 169 |
  | 実サーバCPU一括入力 | 149 | 140 | 171 |
  | 実サーバCPU1字ずつ | 151 | 141 | 171 |
  | 実サーバCPU1字ずつの最後のライブ変換 | 151 | 141 | 170 |
  | 実サーバiGPU一括入力/1字ずつ | 151/150 | 146/146 | 171/172 |
  | 実サーバRX 550一括入力/1字ずつ | 149/150 | 144/145 | 171/172 |
  
- **速度**:  
  実サーバで1文字ずつ入力した時の、ライブ変換の候補要求の往復時間は次の通りです。  
  値は、中央値/95パーセンタイルで、単位は[ms]です。  
  
  | デバイス | zenz-v3.5-xsmall | zenz-v3.2-xsmall (Q5_K_M) | zenz-v3.2-small |
  |:---|---:|---:|---:|
  | CPU | 2.8/8.3 | 3.1/10.0 | 6.6/19.6 |
  | Radeon iGPU | 7.0/16.2 | 8.9/20.6 | 24.8/47.7 |
  | RX 550 | 8.5/17.5 | 9.0/20.0 | 20.9/41.1 |
  
  計測条件は以下の通りです。  
  
  | 項目 | 内容 |
  |:---|:---|
  | CPU | AMD Ryzen 9 9900X |
  | iGPU | Ryzen 9 9900Xの内蔵GPU (AMD Radeon Graphics、Vulkan) |
  | GPU | AMD Radeon RX 550 (Vulkan) |
  | 入力 | 1文字ずつ入力した時のライブ変換の候補要求 (5820打鍵) |
  | 推論回数 | 1回の要求あたり約1.3回 |
  | 計測範囲 | 候補要求の往復時間<br>文字入力のRPC、[Space]による変換、画面の描画は含まない |

- **古い外付けGPUでの速度**:  
  llama.cpp単体の貪欲生成のように1トークンずつ推論する用途では、zenz-v3.5-xsmallがzenz-v3.2-xsmallより遅い場合があります。  
  (HC4の細かい演算が多く、GPUへの命令発行回数が増えるためと推定しています)  

  実サーバのライブ変換では複数トークンをまとめて評価するため、例えば、Radeon RX 550ではzenz-v3.2-xsmallと同等以上です。  

<br>

### Nagamochi (RWKV-7ベース)

Nagamochiは、[Miwa-Keita](https://huggingface.co/Miwa-Keita)氏が公開する**RWKV-7**ベースの日本語変換モデルです。  
重みは[Apache-2.0](https://www.apache.org/licenses/LICENSE-2.0)、トークナイザは[CC-BY-SA-4.0](https://creativecommons.org/licenses/by-sa/4.0/)で配布されています。  

| モデル | 配布元 | 量子化 | サイズ |
|:---|:---|:---:|:---:|
| **nagamochi-v1-stage2** | [Miwa-Keita/nagamochi-v1-stage2-gguf](https://huggingface.co/Miwa-Keita/nagamochi-v1-stage2-gguf) | `Q5_K_M` | 約79[MB] |

<br>

**Stage1について:**  

NagamochiはStage2を使用します。  
Stage1はモデルの一覧から外しました。  
理由は、訂正履歴がStage2向けであり、文脈なしの変換ではzenz-v3.2-smallの方が速いためです。  

- すでにStage1を選択している場合は、そのまま動作します。  
  モデル管理の画面には表示されません。  
- Stage2へ切り替えるには、[ニューラル変換モデルの管理]でStage2をダウンロードして選択します。  
- 残ったStage1のファイル (約79[MB]) は、先に別のモデルへ切り替えてから、`~/.local/share/hazkey-community/zenzai/models/nagamochi-v1-stage1-Q5_K_M.gguf`を手で削除します。  
- Stage1のファイルを直接指定して使うこともできます。  

<br>

- **zenz-v3と同じ入力形式**:  
  プロンプトの形式はzenz-v3と同様、話題・文体・好みの条件付け、右文脈、アラインメント区切りに対応します。  
- **モデルの判別**:  
  サーバと設定画面は、モデルファイル (GGUF) のアーキテクチャ名 (`rwkv7`) でNagamochiを判別します。  
  ファイル名を変えたカスタム重みでも、右文脈・アラインメント区切りは対応モデルとして扱われます。  
- **訂正履歴**:  
  学習が有効な時は、変換候補を選び直して確定した内容だけを記録し、訂正した読みの語を含む変換の時に使用します。  
  前後の文脈は、同じ読みの訂正が複数ある時に、どれを使用するかを選ぶために使用します。  
  先頭候補のままの確定、変換しない確定、英数字のみの入力、日付などの特殊変換は記録しません。  
  確定を取り消した場合も記録しません。  
  訂正した読みの語を含まない変換では、訂正履歴がない時と同じ結果になります。  
  訂正した読みは、別の文脈でも訂正した語が先頭になることがあります。  
  入力履歴の設定が[入力履歴に基づいて変換を調整]の時は記録と使用を行い、[新しい入力履歴の保存を停止]の時は使用のみ行います。  
- **訂正履歴の設定**:  
  [AI]タブで設定できます。デフォルトはどちらもONで、Nagamochiを選んだ時だけ表示されます。  
  - **[Nagamochiの訂正履歴を使用]**:  
    OFFでは、記録も使用も行いません。保存済みの履歴は消えません。  
  - **[Nagamochiでユーザ辞書の語を履歴に加える]**:  
    入力に含まれるユーザ辞書の語を、モデルへ履歴として渡して評価します。  
    OFFでは、ユーザ辞書の語と同じ読みの別の語へ訂正しても、訂正した語が先頭になりにくくなります。  
  
  保存先は学習データと同じディレクトリ (通常は、`~/.local/state/hazkey-community/memory/`) の`nagamochi-history-v2/`です。  
  モデルごとに最大256件で、1件あたり約0.34[MB]です。以前は1件あたり約2.4[MB]でした。  
  最新の状態の分として約2.4[MB]の保存量が加わります。  
  以前の`nagamochi-corrections-v1/`は引き継がず、新しいバージョンの起動時に削除します。  
  [すべての入力履歴を削除]で全て削除されます。  
  候補で`[Ctrl] + [D]`を押すか学習履歴の画面から語を削除すると、その語を含む訂正だけが消えます。  
  残りの訂正は、入力していない間に古い順に作り直されます。  
  作り直しが終わるまでの間、まだ作り直していない訂正は変換に使用されません。  
- **速度**:  
  ライブ変換で1文字入力するごとの変換時間は、zenz-v3.2-smallの約2倍です。  
  (CPUの中央値でzenz-v3.2-smallが約5[ms]、Nagamochiが約11[ms])  
  
  話題・文体・好みの条件付けを使用する時は、同じ文脈で入力を続ける間、プロンプトの先頭部分の計算結果を再利用します。  
  
  Vulkanでも動作しますが、小さなGPUではCPUより遅いことがあります。  
- **評価**:  
  同音異義語50件の訂正 (CPU) では、訂正履歴を使うと、訂正した語が先頭になった件数は50件中48件でした。  
  訂正履歴なしでは50件中21件でした。  
  一方、訂正した読みを別の語が正しい文脈で変換すると、正解は50件中37件でした。(訂正履歴なしでは49件)  
  文脈なしの変換でStage2の先頭候補の正解率は87.7[%]、前の文 (左文脈) がある変換では91.1[%]、右文脈の変換では48.0[%]でした。  
  全体の推奨は引き続き、**zenz-v3.2-small**です。  
  (同じ評価で文脈なし92.3[%]、左文脈91.1[%]、右文脈72.0[%]。推論時間もNagamochiより短い)  

<br>

### karukan jinen-v2 (Qwen3ベース)

jinen-v2は、[togatogah](https://huggingface.co/togatogah)氏が公開する**Qwen3**ベースの日本語変換モデルで、[CC-BY-SA-4.0](https://creativecommons.org/licenses/by-sa/4.0/)のもとで配布されています。  
[ニューラル変換モデルの管理]では系列ごとに量子化 (`f16` / `Q8_0` / `Q5_K_M` / `Q4_K_M`) を選択でき、選択したアーティファクトだけがダウンロードされます。  

| 系列 | 配布リポジトリ | 量子化 | サイズ |
|:---|:---|:---|:---:|
| **jinen-v2-small** | [togatogah/jinen-v2-small.gguf](https://huggingface.co/togatogah/jinen-v2-small.gguf) | `f16`<br>`Q8_0`<br>`Q5_K_M`<br>`Q4_K_M` | 約69〜210 [MB] |
| **jinen-v2-xsmall** | [togatogah/jinen-v2-xsmall.gguf](https://huggingface.co/togatogah/jinen-v2-xsmall.gguf) | `f16`<br>`Q8_0`<br>`Q5_K_M`<br>`Q4_K_M` | 約25〜69 [MB] |

<br>

- **帰属**:  
  本モデルは、togatogah氏の成果物です。(ライセンスは、CC-BY-SA-4.0)  
  設定画面の[ニューラル変換モデルの管理]にも、著作者・ライセンス・配布元へのリンクを表示します。  
- **重みは非同梱**:  
  モデルの重みはHazkey-Communityのソース、インストール先、DEB/RPMパッケージ、ソースアーカイブのいずれにも同梱されません。  
  上記の配布元から、利用者が明示的にダウンロードした場合のみ取得されます。  
- **完全性検証**:  
  ダウンロードしたGGUFは、固定カタログに記録した期待バイト数とSHA-256の両方に照合され、  
  一致したアーティファクトだけが選択・削除の対象になります。  
- **Qwen3前提**:  
  jinen-v2はQwen3アーキテクチャのため、  
  コンバータ依存 (`presire/AzooKeyKanaKanjiConverter`の`hazkey`ブランチ) にQwen3対応が焼き込み済みである必要があります。  
  (`Package.resolved`が指すリビジョン以降)  
  
  この対応は、GGUFの`general.architecture == "qwen3"`を検出した場合にのみ、  
  NFKC正規化・BOS付与の無効化・条件トークン類の抑止を有効化し、  
  既存のzenz (GPT-2系) の前処理・BOS・条件トークンの動作は変更しません。  
- **トークナイザ**:  
  追加の`tokenizer.json`は不要です。  
  (llama.cpp内蔵トークナイザのみを使用します)  
- **zenzのデフォルトは不変**:  
  推奨モデルは従来通り、**zenz-v3.2-small**で、  
  zenz側のラベル・推奨表示・デフォルトの有効化状態・旧世代警告 (`zenz-v3.1-small`) は変更ありません。  

  jinen-v2は推奨にもデフォルトにもせず、旧世代扱いもしません。  
- **条件付けフィールド**:  
  jinen-v2は条件トークン (U+EE03〜EE06) による条件付けに対応していません。  
  ただし、[ユーザープロファイル]はjinen系でも入力でき、サーバ側で左文脈の先頭に区切り (句点「。」) を挟んで反映します。  
  (プロファイルをNFKC正規化して、末尾25文字にしたものを左文脈の先頭へ付加。文脈変換がOFFでも有効で、左文脈の40文字枠とは別枠)  

  プロファイルの末尾が既に文末記号 (。. ! ?) の時は、句点を付けません。  
  
  トピック・文体・好みの3項目とラベルは、jinen系モデルが有効な間は自動的にグレーアウトされ、  
  ツールチップで理由 (「有効なモデルでは対応していません。」) を表示します。  
  
  カスタム重み指定時はファイル名からjinenモデルかどうかを推定して、判別できない場合はデフォルトで有効のままにします。  

<br>

### プロファイル (ペルソナ) による候補の変化 (実モデル)

jinen-v2で「ユーザープロファイル」を変えると、先頭候補が変わることがあります。  
実モデル (jinen-v2-small、CPU、学習を無効にした条件) での一例を次に示します。  

| 読み | プロファイル空 | 医師 | 新聞記者 |
|:---|:---:|:---:|:---:|
| **こうせい** | 江青 | 構成 | 厚生 |
| **きかん** | 季刊 | 気管 | 季刊 |

<br>

- ペルソナは文脈変換がOFFでも送られます。  
- ペルソナの有無で変換品質が向上することは保証しません。(結果は文や環境に依存します)  
- zenz系と、プロファイルが空のjinenの評価プロンプトは、この機能の前後で変わりません。(実測)  

<br>

## 有効化の手順

1. 設定画面 (`hazkey-community-settings`) を起動して、[AI]タブを開きます。  
2. [ニューラル変換モデルの管理]から利用したいモデルをダウンロードします。  
3. [ニューラル変換を有効化]にチェックを入力して、バックエンドデバイス (CPUまたはVulkan GPU) を選択し、[適用]または[OK]を押下します。  
   有効化には数秒掛かる場合があり、進行中は待機ダイアログが表示されます。  
   
   反映後はサーバが起動時 (設定リロード時) にモデルを事前ウォームアップするため、  
   切替直後の初回変換が極端に遅くなることはありません。  
4. GPUバックエンドの選択肢に表示されない場合は、Vulkanドライバの導入状態を確認した上で、使用中のフレームワークを再起動します。  
   
   ```sh
   # Fcitx 5
   systemctl --user restart fcitx5.service
   
   # IBus
   ibus restart
   ```

Vulkanを使用したGPU変換には、各ディストリビューションのVulkanドライバ (NVIDIA公式ドライバ、MesaのRADV/ANV等) が必要です。  
`vulkaninfo --summary`コマンド (パッケージ名: vulkan-tools) でGPUが列挙されれば利用可能です。  

<br>

### Vulkanドライバのインストール例

使用するGPUとディストリビューションに応じて、以下を参考にインストールしてください。  
vulkan-toolsパッケージは、デバイスの確認に使用する`vulkaninfo`コマンドを含みます。  

**openSUSE Leap 16.0 / 16.1 / SUSE Linux Enterprise 16**  

```sh
# Intel GPU/iGPU
sudo zypper install libvulkan_intel vulkan-tools

# AMD GPU/iGPU
sudo zypper install libvulkan_radeon vulkan-tools

# NVIDIA GPU (NVIDIAリポジトリの登録と再起動が必要)
sudo zypper addrepo 'https://download.nvidia.com/opensuse/leap/$releasever/' nvidia
sudo zypper --gpg-auto-import-keys refresh
sudo zypper install nvidia-open-driver-G06-signed-kmp-default nvidia-video-G06 nvidia-gl-G06 vulkan-tools
```

**Fedora 44 / Fedora 45**  

```sh
# Intel GPU/iGPU / AMD GPU/iGPU (Mesa ANV / RADV)
sudo dnf install mesa-vulkan-drivers vulkan-tools

# NVIDIA GPU (RPM Fusionの登録と再起動が必要)
sudo dnf install https://mirrors.rpmfusion.org/free/fedora/rpmfusion-free-release-$(rpm -E %fedora).noarch.rpm \
                 https://mirrors.rpmfusion.org/nonfree/fedora/rpmfusion-nonfree-release-$(rpm -E %fedora).noarch.rpm
sudo dnf install akmod-nvidia vulkan-tools
```

**Debian 13 (Trixie)**  

```sh
# Intel GPU/iGPU / AMD GPU/iGPU (Mesa ANV / RADV)
sudo apt install mesa-vulkan-drivers vulkan-tools

# NVIDIA GPU (non-freeコンポーネントの有効化と再起動が必要)
sudo apt install nvidia-kernel-dkms nvidia-driver nvidia-vulkan-icd vulkan-tools
```

NVIDIAドライバは、GPU世代によって必要なパッケージや対応状況が異なります。  
詳細は各ディストリビューションのドキュメントを参照してください。  
- [Fedora](https://rpmfusion.org/Howto/NVIDIA)  
- [openSUSE](https://en.opensuse.org/SDB:NVIDIA_drivers)  
- [Debian](https://wiki.debian.org/NvidiaGraphicsDrivers))  

<br>

## GPU / iGPUの最低要件と性能の目安

GPU/iGPUを使用するための最低ラインは、Vulkan 1.2以上に対応し、システムとHazkey-Communityから認識できることです。  

<br>

### 動作上の最低条件

GPU/iGPUでZenzaiを使用する場合、次の条件をすべて満たす必要があります。  

- Vulkan 1.2以上に対応したGPUまたはiGPUと、対応するVulkanドライバがインストールされていること  
- hazkey-community-serverが`GGML_VULKAN=ON`でビルドされていること  
- `vulkaninfo --summary`コマンドで対象デバイスが列挙されること  
- フレームワーク再起動後、[Hazkey Community設定]画面の[AI]タブで対象デバイスがVulkanバックエンドとして表示され、選択できること  

これらはVulkanバックエンドを利用できるかの確認条件であり、変換速度や安定性を保証するものではありません。  

<br>

### 一般的なVulkan対応例

以下は、Vulkan 1.2以上に対応する構成の代表例です。  
***Hazkey CommunityでZenzaiの動作を確認・認定した機種一覧ではなく、最低要件や推奨機種を示すものでもありません。***  

| 区分 | 型番・製品系列の例 |
|:---|:---|
| **NVIDIA GeForce (dGPU)** | GeForce GTX 1050<br>GTX 1650<br>GTX 1660 SUPER<br>RTX 3060<br>RTX 4060 |
| **AMD Radeon (dGPU)** | Radeon RX 560<br>RX 6400<br>RX 6600<br>RX 7600 |
| **Intel iGPU** | Intel UHD Graphics 630<br>UHD Graphics 730<br>UHD Graphics 770<br>Iris Xe Graphics |
| **AMD iGPU** | Radeon Vega 8<br>Radeon 680M<br>Radeon 760M<br>Radeon 780M |

<br>

Vulkan対応状況の確認には、下記のページを参照してください。  
- [NVIDIA Vulkan Driver Support](https://developer.nvidia.com/vulkan-driver)  
- [Mesa RADV](https://docs.mesa3d.org/drivers/radv.html)  
- [Intel Supported APIs](https://www.intel.com/content/www/us/en/support/articles/000005524/graphics.html)  
- [Khronosの適合製品一覧](https://www.khronos.org/conformance/adopters/conformant-products)  

同じ型番でも、OS、Vulkanドライバの種類とバージョン、デスクトップ版・モバイル版・OEM版によって結果が異なります。  
llama.cppの実行時のデバイス機能検査により、Vulkan 1.2対応のデバイスでも利用できない場合があります。  

上記はVulkan API対応の目安であり、Hazkey-Communityでの変換速度や安定性を示すものではありません。  
iGPUはシステムメモリを共有するため、専用VRAMのGPUとは利用可能なメモリ容量や帯域が異なります。  

<br>

### 性能について

本リポジトリでは、特定のGPU型番・世代、GPU/iGPUの最低性能、VRAM容量、最低処理速度を定めていません。  
モデルファイルのサイズ（約21[MB]/約58[MB]/約74[MB]）は、実行時に必要なVRAM容量を示すものではありません。  

GPU/iGPUの性能、専用メモリまたは共有メモリの空き容量、Vulkanドライバ、CPU、システムの負荷によって、変換速度や安定性は変わります。  
ローエンドのGPU/iGPUではCPUより遅くなる場合もあるため、実際の環境でCPUバックエンドとVulkanバックエンドを比較し、  
より速く安定して動作するバックエンドを選択してください。  

GPU/iGPUが条件を満たさない場合や、GPU/iGPUよりCPUの方が適している場合でも、CPUバックエンドでZenzaiを使用できます。  

CPUバックエンドでは、AVX2以降のCPUで複数トークンを復号する時、Q5_K・Q6_Kで量子化した重みの行列積を高速化しています。  
主に効果があるモデルは、zenz-v3.2-small、jinen-v2-small (Q5_K_M)、Nagamochiです。  
変換結果は変わりません。  
1トークンだけの復号と、Q5_K・Q6_Kの重みが少ないモデル (Q8_0・f16等) は、ほとんど速くなりません。  

<br>

#### まとめて復号する時の行列積 (tiled) を使用する

CPUバックエンドには、多数のトークンをまとめて復号する時、  
Q5_K・Q6_K等で量子化した重みの行列積を、llama.cppのtiledという計算方法で行う機能があります。  

デフォルトはOFFです。  

[AI]タブの[CPUの一括行列積 (tiled) を使う]にチェックを入れると有効になり、サーバを再起動せずに反映されます。  

- 速くなるのは、長い読みをまとめて推論する時だけです。  
  打鍵ごとの変換は速くならず、CPUによっては遅くなります。  
  (AVX2のCPU・8スレッドでは、17〜26トークンの復号が最大約40[%]遅くなりました)  
- そのため、AVX-512 VNNIの無いAVX2のCPUでは32トークン以上、それ以外のCPUでは16トークン以上を復号する時だけtiledを使用します。  
- tiledは1トークンずつ復号する時と計算の順序が異なるため、モデルの出力値がごくわずかに変化します。  
  同じ読みでも、前回の推論結果を再利用したかどうかによって、評価がほぼ同じ候補同士の順位がまれに入れ替わります。  
- GPU (Vulkan) で推論する場合と、ARM64のCPU、AVXの無いCPUでは効果がありません。  

<br>

#### GPUのスリープを防ぐ

ディスプレイを接続していない単体GPUやノートPCのdGPUは、無操作が数秒続くとスリープ (ランタイムPMのD3cold) します。  
スリープ後に打鍵し始めると、最初のニューラル変換でGPUの復帰を待つため、約0.5〜1秒程度カクつきます。  

この機能は、設定した間隔ごとにGPUへ小さな書き込みを行い、GPUをスリープさせません。  
スーパーユーザ権限もサーバの再起動も不要です。  

デフォルトはOFFです。  

[AI]タブの[GPUのスリープを防ぐ]にチェックを入力して、[適用]または[OK]を押下すると有効になり、サーバを再起動せずに反映されます。  
[スリープ防止の間隔 (秒)]プルダウンは1〜60の範囲で、デフォルトは3です。  

- 間隔は、GPUがスリープするまでの時間より短くしてください。  
  Linuxカーネルのドライバの既定値は、amdgpu・radeon・nouveauが5秒、i915が10秒 (iGPUのみ)、xeが1秒です。  
  NVIDIAの独自ドライバは、公開されている値がありません。  
  
  xeの1秒は、最小の間隔1秒でも防げない可能性があります。  
- 効果があるのは、スリープするGPU (ディスプレイ未接続のGPU、ノートPCのdGPU) です。  
  iGPUとディスプレイを接続したGPUは、もともとスリープしないため変化しません。  
  
  システムメモリを共有するiGPUでは、GPUへの書き込み自体を行いません。  
- ニューラル変換のデバイスがCPUの時やニューラル変換が使えない時、GPUが使用できずにCPU専用に切り替わった時は、  
  チェックと間隔の両方がグレーアウトされます。  
  
  チェックがOFFの時は、間隔だけがグレーアウトされます。  
  グレーアウト中も、設定した値は保持・保存されます。  
- 環境変数`GGML_VK_KEEPALIVE`に正の数 (秒) を指定している場合は、従来通り、全てのVulkanデバイスで常に有効です。  
  
  <ins>設定画面のチェックをOFFにしても止まらず、間隔も環境変数が優先されます。</ins>  
  (`~/.config/hazkey-community/env`に`export GGML_VK_KEEPALIVE=3`と記述して、サーバを再起動します)  

計測条件は以下の通りです。  

| 項目 | 内容 |
|:---|:---|
| GPU | AMD Radeon RX 550、Vulkan、ディスプレイ未接続 |
| モデル | jinen-v2-small (Q8_0) |
| 入力 | 隔離した設定で実サーバを起動し、一定の間隔を空けて入力した時の最初のニューラル推論の所要時間 |
| スリープ防止 | 環境変数`GGML_VK_KEEPALIVE=3` (設定画面でチェックを入力した時と同じ動作) |

**最初のニューラル推論の所要時間**

| 打鍵の間隔 | スリープ防止OFF | スリープ防止ON (3秒) |
|:---|---:|---:|
| 0.3秒・3秒 (GPUはスリープしない) | 1〜12[ms] | 計測なし |
| 8秒・20秒 (GPUがスリープ済み) | 606〜613[ms] | 1〜12[ms] |

<br>

> [!NOTE]
> GPUを起動し続ける分、待機中の電力が増えます。  
> 
> 電気代は、以下の単価で計算した目安です。  
> - 東京電力エナジーパートナーの従量電灯B (2026年12月時点、税込) の第2段階料金36.45円/kWhから、燃料費調整額 (2026年11月分) 5.33円/kWhを引き、  
>   再生可能エネルギー発電促進賦課金4.18円/kWhを足した、約35.30円/kWhです。  
> - 年額は、増える電力[W]×309円 (24時間使用)、または×103円 (1日8時間使用) で求めています。  
>   月額は年額の12分の1です。基本料金は含みません。  
> 
> **RX 550 (実測の増加分)**  
> 
> スリープ中はほぼ0[W]のRX 550が、起動し続けると約7.1[W] (hwmonの実測) になります。  
> 
> | 使用時間 | 電力量 (年) | 電気代 (年) |
> |:---|---:|---:|
> | 24時間 | 約62[kWh] | 約2,200円 (月約183円) |
> | 1日8時間 | 約21[kWh] | 約730円 (月約61円) |
>
> **他のGPU (参考値)**  
>
> 以下は、公開されているアイドル時の消費電力 (モニタ接続時) から計算した参考値で、スリープさせた場合との差の実測ではありません。  
> 実際に増える電力は、GPU・ドライバ・環境により異なります。  
>
> | GPU | アイドル時の消費電力 | 電気代 (年、24時間使用) | 電気代 (年、1日8時間使用) |
> |:---|---:|---:|---:|
> | GeForce RTX 3050 8GB (デスクトップ) | 10〜11[W] | 約3,100〜3,400円 (月約258〜283円) | 約1,030〜1,130円 (月約86〜94円) |
> | GeForce RTX 3060 | 11.5[W] | 約3,560円 (月約296円) | 約1,190円 (月約99円) |
> | Radeon RX 6500 XT | 11[W] | 約3,400円 (月約283円) | 約1,130円 (月約94円) |
> | Radeon RX 6600 | 6[W] | 約1,860円 (月約155円) | 約620円 (月約52円) |

<br>

#### 変換時間に占めるニューラル推論の割合

変換 (候補の生成) にかかる時間のうち、ニューラル推論が占める割合は、モデルと実行環境によって異なります。  
割合は環境により大きく変わるため、固定の数値は示しません。  

以下は、計測例です。  

**候補生成1回あたりの平均所要時間 (括弧内はニューラル推論が占める割合)**  

| 構成 | zenz-v3.2-small | zenz-v3.2-xsmall | jinen-v2-small (Q5_K_M) | jinen-v2-xsmall (Q5_K_M) | Nagamochi Stage2 (Q5_K_M) |
|:---|---:|---:|---:|---:|---:|
| CPU | 約4.9[ms]<br>(約58[%]) | 約2.9[ms]<br>(約33[%]) | 約4.5[ms]<br>(約56[%]) | 約2.7[ms]<br>(約35[%]) | 約8.8[ms]<br>(約80[%]) |
| Vulkan (iGPU) | 約16.0[ms]<br>(約91[%]) | 約7.0[ms]<br>(約79[%]) | 約11.7[ms]<br>(約83[%]) | 約7.9[ms]<br>(約73[%]) | 約31.2[ms]<br>(約95[%]) |
| Vulkan (GPU) | 約16.0[ms]<br>(約87[%]) | 約8.2[ms]<br>(約74[%]) | 約12.5[ms]<br>(約87[%]) | 約8.2[ms]<br>(約80[%]) | 約31.5[ms]<br>(約95[%]) |

- 参考として、ニューラル変換 OFFでは、同じ条件で約1.1[ms]です。  
- xsmallモデルは推論が短いため、CPUでは推論の割合が約33〜35[%]に下がります。  
  Vulkanでは、smallより所要時間は短くなりますが、この計測環境ではxsmallモデル同士で比べるとCPUの約2.4〜3.0倍かかります。  

計測条件は以下の通りです。  

| 項目 | 内容 |
|:---|:---|
| バージョン | v0.2.54 プレリリース |
| 右文脈 | ON |
| リッチ候補 | OFF |
| 誤字訂正 | ON |
| 条件付け | [話題]、[文体]、[好み]を設定 |
| 推論回数の上限 | 8 |
| 学習 | なし |
| CPU | AMD Ryzen 9 9900X<br>(12コア/24スレッド、推論スレッド数はデフォルトの8) |
| iGPU | Ryzen 9 9900Xの内蔵GPU<br>(AMD Radeon Graphics、Vulkan) |
| GPU | 低性能の単体GPU<br>(AMD Radeon RX 550、Vulkan) |
| 入力 | 自然な日本語の読み135種を60[ms]間隔で1文字ずつ入力した候補生成 (ライブ変換、753回)<br>および<br>各読みの最後のスペースキー相当の通常変換 (135回) の計888回の平均 |

- 「推論が占める割合」は、候補生成の所要時間の合計に対する、ニューラル推論 (llama.cppのデコードとその前後の処理を含むロジットの取得) の合計の比です。  
  ドラフト生成 (ラティスの構築) を推論側に含めると、CPUで約40〜83[%]、Vulkanで約77〜96[%]になります。  
- 残りの時間は、ラティスと予測候補の構築、ユーザ辞書の注入、絵文字・日付・数字の候補生成、学習履歴の注釈、誤字訂正の再評価等のニューラル推論以外の処理です。  
- モデルの読み込みとウォームアップの時間は含みません。  
- 高性能なGPUでは推論が短くなるため、推論の割合は更に下がる場合があります。  
  この計測環境ではCPUの方がVulkanより速いため、割合だけでなく所要時間自体も比較してください。  

<br>

上の表と同じ条件で計測するには、ソースツリーの`hazkey-server/benchmark/neural_benchmark.py`の`latency`サブコマンドを使用します。  
インストールしたサーバ、またはビルドしたサーバを、利用者の設定と学習データから隔離した一時ディレクトリで起動して計測します。(稼働中のサーバには触れません)  

Pythonのprotobufパッケージと`protoc`コマンドが必要です。  
以下のコマンドでインストールします。  

**Fedora**  

```sh
sudo dnf install protobuf-compiler python3-protobuf
```

**openSUSE / SUSE Linux Enterprise**  

```sh
sudo zypper install protobuf-devel python3-protobuf
```

**Debian / Ubuntu**  

```sh
sudo apt install protobuf-compiler python3-protobuf
```

計測は以下のコマンドで実行します。  
計測に使用するHazkey Communityは、インストール先に応じて指定します。  

```sh
# パッケージ (/usr) へインストールした場合 (/usr/localの場合は--prefix /usr/local)
python3 hazkey-server/benchmark/neural_benchmark.py latency --prefix /usr

# /opt等へインストールした場合 (CMAKE_INSTALL_PREFIXに指定した値)
python3 hazkey-server/benchmark/neural_benchmark.py latency --prefix /opt/hazkey-community

# ビルドツリーのサーバを使用する場合
python3 hazkey-server/benchmark/neural_benchmark.py latency --build-dir build
```

- `--prefix`と`--build-dir`を省略すると、ソースツリーの`build/`、`/usr`、`/usr/local`の順に探します。  
  
  `--prefix`または`--build-dir`を指定した場合は、指定した場所のみを探します。  
- 例えば、サーバは、インストール先の以下のディレクトリから探します。  
  - `lib64/hazkey-community/`  
  - `lib/hazkey-community/`  
  - `lib/<アーキテクチャ>/hazkey-community/` (Debian / Ubuntu)  
  
  変換辞書は、サーバと同じインストール先の`share/hazkey-community/Dictionary`を使用します。  
  (別の変換辞書は`--dictionary`で指定した場合だけ使用します)  
  
  ビルドツリーのサーバは、ソースツリーの変換辞書と`<ビルドディレクトリ>/bin`の共有ライブラリを使用します。  
- 見つからない場合は、探した場所を表示します。  
  `--server`・`--lib-dir`・`--dictionary`で、サーバ・共有ライブラリ・変換辞書を個別に指定することもできます。  
- 計測ではソースツリーの`protocol/`を使用してサーバと通信するため、インストールしたバージョンと同じタグのソースツリーで実行してください。  
- 計測するデバイスは、サーバが利用できるもの (CPUとVulkanのデバイス) から自動で選択します。  
  GPU / iGPUが無い環境やVulkanバックエンドを使用できない環境では、CPUのみを計測します。  
- モデルは`~/.local/share/hazkey-community/zenzai/models`から探し、存在しないモデルの列は省略します。  
- [話題]・[文体]・[好み]の条件付けは、デフォルト値 (`--topic`・`--style`・`--preference`で変更可能) を使用します。  

サーバの通常の動作中に計測するには、サーバの環境変数`HAZKEY_PERF_EVIDENCE`に出力先のファイルを指定します。  

要求ごとに1行のJSONを記録し、候補生成の要求 (`getCandidates`) には、  
候補生成の所要時間 (`candidate_generation_ms`) とニューラル推論の所要時間 (`zenzai_inference_ms`) が含まれます。  

また、変換エンジンとllama.cppランタイムの段階ごとの所要時間と回数 (`stages`・`counters`) も記録します。  
Vulkanで推論する場合は、GPUがタイムスタンプに対応していればGPU区間も記録します。  

診断スクリプトは、これらを`run`では6つの層に、`follow`では変換サーバ内の5つの層にまとめて表示します。  
([トラブルシューティングの「レポートの読み方」](./troubleshooting.md#レポートの読み方)を参照)  

計測は、変換の処理を変更しませんが、時計の読み取りとGPUのタイムスタンプの記録の処理が加わります。  
このため、誤字訂正のように時間の上限がある処理は、打ち切られるかどうかが変わる場合があります。  
(`~/.config/hazkey-community/env`に`export HAZKEY_PERF_EVIDENCE=<ファイルのパス>`と記述して、サーバを再起動します)  

- 出力先は、自分が所有する通常ファイル (存在しなければ新規作成される) にしてください。  
  パーミッションは、0600に設定されます。  
  
  シンボリックリンク、他のユーザが所有するファイル、ハードリンクされたファイルは拒否され、計測は無効になります。  
- 記録は要求のたびに追記され続けるため、計測が済んだら設定を外してください。  
- 容量不足等で記録の書き込みに失敗した場合は、変換サーバのログに1回記録し、以後の記録を停止します。変換は継続します。  
  記録を再開するには、空き容量を確保し、出力先に新しいファイルを指定して、サーバを再起動してください。  
  (失敗した時の行が途中で切れて残ることがあり、同じファイルへ追記すると診断スクリプトで読み込めない場合があります)  
  
  ただし、プロセスのファイルサイズの上限 (`ulimit -f`等) を超えた場合は、`SIGXFSZ`シグナルを無視する設定で起動していない限り、変換サーバが終了します。  

<br>

#### 長い読みの変換時間 (azooKeyとの比較)

長い読みを一括入力した後、スペースキーで1回変換するまでの時間を、azooKeyと比較しています。  
辞書で作成した候補をモデルでまとめて評価し、食い違った箇所だけを直します。  

**スペースキー1回の変換にかかる時間 (CPU)**  

| 読みの文字数 | Hazkey Community<br>(Zenz v3.2 small) | Hazkey Community<br>(Jinen v2 (Q5_K_M)) | azooKey<br>(Zenz v3.2 small) |
|---:|---:|---:|---:|
| 30 | 約18.3[ms] | 約15.4[ms] | 約27.9[ms] |
| 35 | 約20.1[ms] | 約17.5[ms] | 約29.5[ms] |
| 40 | 約27.6[ms] | 約33.0[ms] | 約44.3[ms] |
| 45 | 約33.3[ms] | 約33.5[ms] | 約52.7[ms] |
| 50 | 約29.0[ms] | 約21.7[ms] | 約42.9[ms] |
| 55 | 約41.9[ms] | 約54.0[ms] | 約72.0[ms] |
| 60 | 約35.9[ms] | 約37.5[ms] | 約50.8[ms] |
| 65 | 約36.2[ms] | 約28.9[ms] | 約54.3[ms] |
| 70 | 約40.7[ms] | 約33.3[ms] | 約62.2[ms] |
| 75 | 約64.8[ms] | 約57.5[ms] | 約105.7[ms] |

- 一括入力は、最も重い場合です。  
  1文字ずつ入力する通常の操作では、辞書の探索結果を再利用するため、これより短くなります。  
- Zenz v3.2 smallでは、Hazkey CommunityはazooKeyの約1.4〜1.7倍速く、変換結果は全て同じです。  
  ニューラル変換が無効な場合での差は、約0.4〜2[ms]です。  
- 推論は1〜4回です。  
  1回目の評価で食い違いが見つかった読み (40文字・55文字・75文字等) は、評価し直す分だけ長くなります。  

<br>

計測条件は以下の通りです。  

| 項目 | 内容 |
|:---|:---|
| バージョン | Hazkey Community v0.2.54 プレリリース |
| モデル | zenz-v3.2-small (Q5_K_M)<br>jinen-v2-small (Q5_K_M) |
| CPU | AMD Ryzen 9 9900X (推論スレッド数：8) |
| 入力 | 30〜75文字の自然な日本語の読み10種 |
| 推論回数の上限 | 100 (長い読みの計測の既定値) |
| 辞書 | システム辞書のみ |
| その他の設定 | 文脈・条件付け・学習・デフォルトでOFFの機能は全てOFF |
| 計測方法 | Hazkey Community：サーバの候補生成の所要時間 (`candidate_generation_ms`)<br>azooKey：変換エンジンのCLIツール (`anco evaluate`) で計測した変換1回の所要時間 |
| 集計 | プロセスを3回起動し直して計測した中央値<br>(同じプロセスで同じ読みを再び変換すると、前回の結果が再利用されるため) |

<br>

Hazkey Communityの値は、`neural_benchmark.py`の`long-reading`サブコマンドで計測できます。  
Pythonのprotobufパッケージと`protoc`コマンドが必要です。  
(インストール方法は、「[変換時間に占めるニューラル推論の割合](#変換時間に占めるニューラル推論の割合)」を参照)  

```sh
python3 hazkey-server/benchmark/neural_benchmark.py long-reading
```

- 計測するHazkey Communityの指定 (`--prefix`・`--build-dir`) は、`latency`と同じです。  
- 読みは`hazkey-server/benchmark/long_readings.tsv`を使用します。  
- CPUに加えて、利用できるVulkanのデバイス (GPU / iGPU) ごとに表を出力します。  
  (`--devices`オプションで計測するデバイスを指定できます)  
- モデルは`~/.local/share/hazkey-community/zenzai/models`から探し、存在しないモデルは省略します。  

<br>

## 古い世代のCPU・GPU / iGPUでの動作

### CPU: 1回の復号の目安

CPUバックエンドは、起動時にCPUの命令セットに合う実装 (SSE4.2・AVX・AVX2・AVX-512等) を自動的に選択します。  
第1世代Core i (Nehalem) でも動作しますが、新しい命令セットを使用できないため遅くなります。  

| モデル (1トークン / 6トークン) | SSE4.2 (Nehalem相当) | AVX (Sandy Bridge相当) | AVX2 (Haswell相当) | AVX-512 (Zen 4相当) |
|:---|---:|---:|---:|---:|
| zenz-v3.2-small | 2.3 / 11.9[ms] | 1.1 / 3.9[ms] | 0.9 / 2.0[ms] | 0.8 / 1.8[ms] |
| jinen-v2-small (Q5_K_M) | 2.8 / 14.7[ms] | 1.3 / 4.7[ms] | 1.1 / 2.5[ms] | 1.1 / 2.3[ms] |
| Nagamochi Stage2 (Q5_K_M) | 3.2 / 13.3[ms] | 1.8 / 4.9[ms] | 1.6 / 3.1[ms] | 1.7 / 3.0[ms] |

> [!NOTE]
> - SSE4.2までのCPUは、AVX2のCPUより約2〜6倍遅くなります。  
> - 実用の目安はSandy Bridge (2011年) 以降、快適に使用できる目安はHaswell (2013年) 以降です。  
> - 打鍵ごとの変換では、上記の復号が1〜数回行われます。  
> - 命令セットの違いのみを比較した値のため、実際の古いCPUでは、クロック周波数・コア数・キャッシュの差により、更に遅くなります。  
> - 1トークンは打鍵ごとの追加入力、6トークンは数文字分をまとめて入力した場合に相当します。  
>
> 自分の環境で計測するには、`ninja hazkey-decode-bench`コマンドを実行し、計測ツールをビルドしてから、  
> ソースツリーの`hazkey-server/benchmark/neural_benchmark.py cpu-decode`を実行します。  
> 
> 実行中のCPUが対応しない命令セットの列は計測せず、`-`になります。  
> GPU / iGPUは使用しないため、GPU / iGPUが無い環境でも計測できます。  

<br>

### 計測結果の報告 (report)

インストールしたHazkey Communityで計測して、結果を開発者へ報告するためのサブコマンドです。  
環境情報 (CPU・GPU・Mesaのバージョン・電力の状態) の取得と、CPUと全てのVulkanデバイスでの`latency`の計測を1回で行い、Markdownのレポートを出力します。  

報告いただいたCPU・GPU / iGPUの世代を基に、その世代と周辺の世代に向けて、AzooKeyKanaKanjiConverterとllama.cppの変換処理のスループットの最適化を検討します。  
古い世代に限らず、新しいCPU・GPU / iGPUでも使用できます。  

```sh
python3 hazkey-server/benchmark/neural_benchmark.py report --quick
```

計測が完了したら、「[GitHub Issueへの報告](#github-issueへの報告)」の手順で報告してください。  

| オプション | 内容 |
|:---|:---|
| `--quick` | 短時間版<br>(先頭40読み・最大3モデル・融合OFFの計測を省略)<br><br>`--model`を指定した場合は、指定したモデルを全て計測 |
| `--output <保存するレポートファイルのパス>` | レポートの保存先<br>(デフォルト：`~/hazkey-benchmark-report.md`) |
| `--json <保存する計測値ファイルのパス>` | 生の計測値を保存 |
| `--model <計測するモデルファイルのパス>` | 計測するモデル (複数指定可)<br><br>省略時は下記の候補のうち、<br>`~/.local/share/hazkey-community/zenzai/models`にあるもの |
| `--devices CPU,Vulkan0` | 計測するデバイス<br>(カンマ区切り。省略時はCPUと全てのVulkanデバイス)<br><br>デバイス名は、計測の開始時に標準エラーへ表示される「利用できるデバイス」で確認 |
| `--limit-readings <読みの数>` | 使用する読みの数 (動作確認用)<br>(先頭の2件は慣らしとして集計から除くため、3以上を指定) |
| `--prefix <インストール先>` | `/usr`・`/usr/local`以外へインストールしたHazkey Communityを計測<br>(`CMAKE_INSTALL_PREFIX`オプションに指定した値) |
| `--build-dir <ビルドディレクトリ>` | ビルドツリーのサーバを計測 |
| `--keep` | 計測に使用した一時ディレクトリ (サーバのログと証跡) を残す |

<br>

#### 計測の準備

- ソースツリー (`hazkey-server/benchmark/`と`protocol/`)・Pythonのprotobufパッケージ・`protoc`コマンドが必要です。  
  コマンドは、ソースツリーのルートディレクトリで実行します。  
  
  インストール方法と、サーバ・ライブラリ・辞書の検出方法は、「[変換時間に占めるニューラル推論の割合](#変換時間に占めるニューラル推論の割合)」の`latency`と同じです。  
  (`report`は、`--build-dir`を指定しない限り、ソースツリーの`build/`を探しません)  
- 設定画面の[AI]タブで、モデルを1つ以上ダウンロードしてください。  
  `--model`を省略すると、下記のモデルのうち、ダウンロード済みのモデルを計測します。  
  
  - `zenz-v3.2-small` / `zenz-v3.2-xsmall` / `zenz-v3.5-xsmall`  
  - `jinen-v2-small` / `jinen-v2-xsmall` (Q4_K_M・Q5_K_M・Q8_0・f16)  
  - `Nagamochi Stage2 (Q5_K_M)`  
- AC電源に接続し、電力プロファイルを`balanced`または`performance`にして、他の重い処理を止めてから実行してください。  
  バッテリー駆動・`power-saver`・高負荷・CPUのみへの縮退のいずれかの場合は、レポートの冒頭に警告が出ます。  
- 所要時間は、`--quick`で約4分、`--quick`なしで約20分です。  
  (Ryzen 9 9900X・Core i7-8550Uでの実測)  
  
  `--quick`なしは、全てのモデルを135読みずつ計測し、Vulkanは融合OFF (`GGML_VK_DISABLE_FUSION=1`) も計測するため、  
  モデルが多い環境や遅いGPUでは30分を超える場合があります。  
  進捗 (`[3/9]`等) は標準エラーに表示されます。  

#### レポートの内容

- 環境の各項目は、次の判断に使用します。  

  | 項目 | 用途 |
  |:---|:---|
  | CPUの型番・GPUの名称とdeviceID | 最適化の対象とする世代の判定<br>(Intel Gen9の行数調整等は、deviceIDで判定) |
  | Mesaのバージョン | ドライバの違いによる差の切り分け |
  | 電力プロファイル・ガバナー・AC電源・計測前後のクロック | 性能を出せる状態で計測できたかの確認 |
  | 機種 | 結果が極端に遅い時に、電力設計・冷却・メモリの実装を仕様から調べる |

- GPUのdeviceIDとMesaのバージョンは、`vulkaninfo`コマンド (`vulkan-tools`パッケージ) で取得します。  
  無くても計測できますが、該当の項目は「vulkaninfo なし」または「不明」になります。  
- 計測条件には、実行したコマンド・入力の間隔・推論回数の上限・条件付けと、  
  値を設定した環境変数 (`GGML_`・`HAZKEY_ZENZAI_`・`RADV_`・`ANV_`・`MESA_`で始まるものと、Vulkan Loaderの`VK_DRIVER_FILES`等) を記録します。  
  環境変数を変えて計測した複数のレポートは、この項目で見分けます。  
- 結果の各セルには、推論1回あたりの時間と、モデルへ送ったトークン1個あたりの時間も載せます。  
  推論1回あたりの時間は、GPU / iGPUへの命令の発行と同期の固定費、トークン1個あたりの時間は、演算とメモリ帯域の目安です。  
  (どちらも推論の合計時間を割った値のため、トークン1個あたりの時間にも固定費が含まれます)  
- 計測前後のクロックの表は、計測中にCPU / GPUのクロックが上がっていたかを確認するためのものです。  
  `scaling_cur_freq`等は瞬時値のため、計測の前後に待機状態へ戻っていると低い値になります。  
  電力プロファイルとガバナーの設定と合わせて読んでください。  
- 失敗した組み合わせは、原因とサーバのログの末尾20行をレポートに載せます。  
  失敗した時と`--keep`を指定した時は、一時ディレクトリ (`/tmp/hzrep-*`) を残し、そのパスを標準エラーに表示します。  
- ホームディレクトリのパス・ユーザ名・ホスト名は、`<HOME>`・`<USER>`・`<HOST>`へ置き換えます。  
  機種は、`/sys/class/dmi/id/`の`sys_vendor`と`product_name`のみを読み、シリアル番号等は読みません。  

<br>

レポートの例を次に示します。  

> [!NOTE]
> `--devices CPU --limit-readings 5 --model ~/.local/share/hazkey-community/zenzai/models/zenz-v3.2-small.gguf`で計測した例です。  
> 通常は、モデル名に`.gguf`が付かず、読みは`--quick`で40件になります。  
> Vulkanのデバイスとモデルごとの列・行も増えます。  

<br>

````markdown
# hazkey Zenzai 計測レポート

- 計測日時 : 2026-12-21 07:44
- スクリプト : neural_benchmark.py (commit XXXXXXX)
- 読み : 5件

## 環境

| 項目 | 値 |
|:---|:---|
| Hazkey Communityのバージョン | 不明 |
| OS | SUSE Linux Enterprise Server 16.0 |
| 機種 | Micro-Star International Co., Ltd. MS-7E51 |
| カーネル | 6.12.0-160000.42-default |
| CPU | AMD Ryzen 9 9900X 12-Core Processor (24論理コア) |
| メモリ | 60.2 GiB |
| Vulkan GPU1 | AMD Radeon RX 550 Series (RADV POLARIS11) (deviceID 0x67ff, radv, Mesa 24.3.3, api 1.3.296) |
| Vulkan GPU0 | AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO) (deviceID 0x13c0, radv, Mesa 24.3.3, api 1.3.296) |
| Python | 3.13.16 |
| Mesa | Mesa 24.3.3 |
| 電力プロファイル | performance |
| AC電源 | 不明 (ACの情報なし) |
| CPUのガバナー | performance |
| 負荷平均 (1分) | 0.97 |
| 利用できるデバイス | Vulkan0 (AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO)), Vulkan1 (AMD Radeon RX 550 Series (RADV POLARIS11)), CPU (AMD Ryzen 9 9900X 12-Core Processor) |
| GPUプローブのフォールバック | なし |

## 計測条件

| 項目 | 値 |
|:---|:---|
| コマンド | `neural_benchmark.py report --devices CPU --limit-readings 5 --model <HOME>/.local/share/hazkey-community/zenzai/models/zenz-v3.2-small.gguf` |
| 環境変数 | なし |
| 入力の間隔 | 60[ms] |
| 推論回数の上限 | 8 |
| 慣らしの読み | 2件 |
| 条件付け | 話題 : 日常の話題、文体 : です・ます調、好み : 一般的な表記 |

## 結果

各セルは、p50 / 平均 / p90 [ms]と候補生成の時間に占める推論の割合です。  
推論がある場合は、推論1回あたりとモデルへ送ったトークン1個あたりの推論の時間も載せます。  

| 構成 | zenz-v3.2-small.gguf |
|:---|---:|
| CPU | 3.0 / 3.3 / 7.6[ms]<br>(推論 43[%])<br>(推論1回 1.85[ms]、1トークン 0.524[ms]) |

### 計測前後のクロック

| 計測 | CPU最大 [MHz] | CPU平均 [MHz] | card1 (pp_dpm_sclk) [MHz] | card2 (pp_dpm_sclk) [MHz] |
|:---|---:|---:|---:|---:|
| CPU / zenz-v3.2-small.gguf | 5571 → 5595 | 3410 → 3595 | 214 → 214 | 600 → 600 |

## サーバログの抜粋

```
ggml_vulkan: 0 = AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO) (radv) | uma: 1 | rebar: 1 | fp16: 1 | bf16: 0 | fp4: 0 | warp size: 32 | shared memory: 65536 | int dot: 1 | matrix cores: none
ggml_vulkan: 1 = AMD Radeon RX 550 Series (RADV POLARIS11) (radv) | uma: 0 | rebar: 1 | fp16: 0 | bf16: 0 | fp4: 0 | warp size: 64 | shared memory: 65536 | int dot: 0 | matrix cores: none
load_backend: loaded CPU backend from /tmp/hzrep-XXXXXXXX/lib/libggml-cpu-zen4.so
load_tensors:   CPU_Mapped model buffer size =    70.26 MiB
```
````

<br>

#### 目的別の計測例

GPU / iGPUの型番によって変換が遅い場合に、遅い箇所を開発者が特定するための計測例です。  
結果は、「[GitHub Issueへの報告](#github-issueへの報告)」の手順で報告してください。  

- 計測条件を変える環境変数は、コマンドを実行するシェルで指定します。  
  (`~/.config/hazkey-community/env`の設定は、計測では読まれません)  
- `export`した環境変数は、同じシェルで以降に実行する計測にも引き継がれます。  
  別の条件で計測する前に、`unset`で外してください。  

**1. GPU / iGPUを1台に絞った標準の報告**  

```sh
python3 hazkey-server/benchmark/neural_benchmark.py report \
        --devices CPU,Vulkan0 \
        --output ~/hazkey-report-vulkan0.md
```

- 同じPCのCPUの結果が比較の基準になります。  
  GPU / iGPUがCPUより遅い場合も、その結果自体が最適化の手掛かりになります。  
- `--quick`を付けないため、融合OFFの行も計測します。  
  融合OFFの方が速い場合は、その型番で要素演算の融合が合っていません。  

**2. 量子化の種類ごとの差**  

量子化の種類 (Q4_K_M・Q5_K_M・Q8_0・f16) によって、GPU / iGPU上で使用される計算処理が異なります。  
特定の種類だけが遅い場合は、その種類の計算処理を最適化の対象にします。  

(計測する量子化のモデルは、事前に設定画面の[AI]タブでダウンロードしてください)  

```sh
export MODEL=$HOME/.local/share/hazkey-community/zenzai/models

python3 hazkey-server/benchmark/neural_benchmark.py report \
        --quick             \
        --devices Vulkan0   \
        --model $MODEL/jinen-v2-small-Q4_K_M.gguf \
        --model $MODEL/jinen-v2-small-Q5_K_M.gguf \
        --model $MODEL/jinen-v2-small-Q8_0.gguf   \
        --model $MODEL/jinen-v2-small-f16.gguf    \
        --output ~/hazkey-report-quant.md
```

- `--model`には、モデルのフルパスを指定します。  
  (相対パスは、モデルのディレクトリではなく、コマンドを実行したディレクトリが基準になります)  

**3. 計算処理の切り替えによる比較**  

環境変数でllama.cppのVulkanバックエンドの計算処理を切り替えて、何も付けない場合と比較します。  
速くなる組み合わせがあれば、その型番ではデフォルトの計算処理が合っていません。  

```sh
python3 hazkey-server/benchmark/neural_benchmark.py report \
        --quick           \
        --devices Vulkan0 \
        --output ~/hazkey-report-base.md

export GGML_VK_DISABLE_MMVQ=1

python3 hazkey-server/benchmark/neural_benchmark.py report \
        --quick           \
        --devices Vulkan0 \
        --output ~/hazkey-report-no-mmvq.md
```

| 環境変数 | 切り替える内容 |
|:---|:---|
| `GGML_VK_DISABLE_MMVQ=1` | 量子化した行列とベクトルの積で、整数の内積 (MMVQ) を使用しない |
| `GGML_VK_FORCE_MMVQ=1` | 同じ積で、整数の内積 (MMVQ) を常に使用する |
| `GGML_VK_DISABLE_INTEGER_DOT_PRODUCT=1` | 整数の内積の命令を使用しない |
| `GGML_VK_DISABLE_F16=1` | 16ビット浮動小数点数の演算を使用しない |
| `GGML_VK_DISABLE_FUSION=1` | 要素演算の融合を使用しない<br>(`--quick`なしの`report`は、この行を自動で計測します) |

- 比較するレポートは、同じオプション (`--quick`・`--devices`・`--model`) で計測してください。  
- 保存先のファイル名にも環境変数名を入れると、複数のレポートを区別しやすくなります。  

**4. CPUの推論スレッド数を変えた比較**  

コア数の少ないCPUでは、CPUとGPU / iGPUのどちらが速いかがスレッド数によって変わります。  

```sh
export HAZKEY_ZENZAI_CPU_THREADS=4

python3 hazkey-server/benchmark/neural_benchmark.py report \
        --quick               \
        --devices CPU,Vulkan0 \
        --output ~/hazkey-report-cpu4.md
```

- 環境変数`HAZKEY_ZENZAI_CPU_THREADS`は、`1〜8`を指定します。  
- CPUの命令セットごとの比較は、「[CPU: 1回の復号の目安](#cpu-1回の復号の目安)」の`cpu-decode`を使用します。  

**5. 長い読みの一括変換**  

打鍵ごとの変換と、長い読みの一括変換では、GPU / iGPU上で使用される計算処理が異なります。  

```sh
python3 hazkey-server/benchmark/neural_benchmark.py long-reading \
        --devices CPU,Vulkan0 \
        --json ~/hazkey-long-vulkan0.json

export GGML_VK_DISABLE_COOPMAT=1

python3 hazkey-server/benchmark/neural_benchmark.py long-reading \
        --devices Vulkan0
```

- `GGML_VK_DISABLE_COOPMAT=1`は、行列演算ユニット (cooperative matrix) を使用しません。  
  対応するGPU (Radeon RX 7000シリーズ・Intel Arc・GeForce RTX等) でのみ違いが出ます。  
- `long-reading`の出力は標準出力の表で、計測条件は記録されません。  

**計測時の注意**  

- 同じコマンドを2回実行して、p90の差が大きい場合は、負荷や電源の状態を見直してから計測し直してください。  
- 計測では読みを続けて入力するため、しばらく操作しなかった後の最初の変換の遅れ (GPUの省電力状態からの復帰) は結果に現れません。  
  この遅れは、[GPUのスリープを防ぐ](#gpuのスリープを防ぐ)で解消できる場合があります。  
  遅れの原因は、[診断スクリプト](./troubleshooting.md#変換の遅れや異常終了の原因を調べる)で調べることができます。  

<br>

#### 開発者から依頼された場合: 演算ごとの内訳

開発者から依頼された場合のみ、演算ごとの所要時間を計測して、GitHub Issueへ記載してください。  
演算ごとに時刻を取得するため、所要時間は通常の計測より長くなり、他のレポートとは比較できません。  

[診断スクリプト](./troubleshooting.md#変換の遅れや異常終了の原因を調べる)の`run`は、GPU / iGPUごとに演算ごとの内訳の上位10件をレポートへ自動で載せます。  
以下の手順は、特定のモデル・デバイスの内訳の全体が必要な場合に使用してください。  

```sh
export MODEL=$HOME/.local/share/hazkey-community/zenzai/models
export GGML_VK_PERF_LOGGER=1
export GGML_VK_PERF_LOGGER_FREQUENCY=10

python3 hazkey-server/benchmark/neural_benchmark.py report \
        --quick             \
        --limit-readings 10 \
        --devices Vulkan0   \
        --model $MODEL/zenz-v3.2-small.gguf \
        --keep              \
        --output ~/hazkey-report-perf-logger.md
```

計測が完了すると、残した一時ディレクトリのパスが標準エラーに表示されます。  
そのディレクトリのサーバログから、最後の内訳を取り出します。  

```sh
awk '/^Vulkan Timings:/{b="";f=1} f{b=b $0 "\n"} /^Total time:/{f=0;last=b} END{printf "%s",last}' \
    /tmp/hzrep-XXXXXXXX/run1/server.log
```

- 内訳は、モデルの計算を10回行うごとに1つ出力されます。  
  上記のコマンドは、最後の1つ (数十行) だけを取り出します。  
- 出力の各行は、`演算名 (行列の大きさ): 回数 x 1回の平均[us] = 合計[us] (GFLOPS/s)`の形式です。  
  同じ演算でも、行列の大きさ (`n=1`は打鍵ごとの1トークン、`n=33`等はまとめて送ったトークン数) ごとに分かれるため、遅い組み合わせを特定できます。  

<br>

#### GitHub Issueへの報告

計測の方法に応じて、以下をGitHub Issueへ添付または貼り付けてください。  

| 計測の方法 | 添付・貼り付けるもの |
|:---|:---|
| `report`<br>(目的別の計測例の1〜4を含む) | 出力されたレポートのファイル |
| `long-reading`<br>(目的別の計測例の5) | 出力された表と、実行したコマンド (環境変数を含む)<br>(計測条件が記録されないため) |
| 演算ごとの内訳 | `awk`で取り出した内訳の部分のみ<br>(サーバログの全体は大きいため不要) |
| 診断スクリプト (`neural_diagnose.py run`) | 出力されたレポートのファイルと`.json.gz`のファイル<br>(レポートに無い打鍵ごとの値は`.json.gz`に含まれます) |
| 診断スクリプト (`neural_diagnose.py follow`) | 出力されたレポートのファイル (`~/hazkey-neural-follow.md`) |

<ins>`report`のレポートでは、ホームディレクトリのパス・ユーザ名・ホスト名を置き換えて出力しています。</ins>  
ただし、全ての個人情報を取り除くものではありません。  

レポート・JSON・ログの抜粋・コマンドを貼り付ける前に、ログの末尾やパスに公開したくない情報が無いか確認してください。  

以下は自動で取得できないため、分かる範囲でGitHub Issueに書き添えていただければ幸いです。  

- メモリの種類・速度・チャネル数 (例: DDR4-2400デュアルチャネル、LPDDR4x-4266オンボード)  
  iGPUはメモリ帯域の影響を強く受けます。  
- ノートPCの場合は、内蔵GPUと単体GPU (dGPU) を切り替える構成 (ハイブリッドグラフィックス) か否か  
- Hazkey Communityのバージョン (パッケージ以外でインストールしたため、レポートで「不明」になった場合)  

<br>

### GPU / iGPUの対応状況

llama.cppランタイムのVulkanバックエンドは、Vulkan 1.2に加えて、16ビットストレージ (`storageBuffer16BitAccess`) を必要とします。  
<ins>条件を満たさないデバイスは起動時に除外され、CPUバックエンドで動作します。</ins>  

| 種類 | 使用できる見込み | 使用不可 |
|:---|:---|:---|
| Intel iGPU | Broadwell (第5世代Core、2014年) 以降<br>(BroadwellはMesa hasvk、Skylake以降はMesa ANV) | 第1世代Core i (Nehalem) とSandy Bridge (Vulkanドライバなし)<br>Ivy Bridge・Haswell (Mesa hasvkが16ビットストレージに非対応) |
| AMD | GCN 1.0 (Radeon HD 7000) 以降 (Mesa RADV)<br>GCN 1.0 / 1.1は、amdgpuカーネルドライバで動かす必要があります | TeraScale (Radeon HD 6000以前) |
| NVIDIA | Maxwell (GTX 900) 以降<br>Kepler (GTX 600 / 700) は、レガシードライバ470系 | Fermi以前 |

- この表は、公開情報に基づく目安です。  
  Ivy Bridge・Haswellの不可は、Mesa hasvkのソースコード (16ビットストレージをGen8以降に限定) と、  
  llama.cppの報告 ([#14805](https://github.com/ggml-org/llama.cpp/issues/14805)) で確認しています。  
- 対象のデバイスが使用できるか否かは、`vulkaninfo`コマンドの`storageBuffer16BitAccess`が`true`かどうかで確認できます。  
- 古いGPU / iGPUは、CPUより遅くなる場合が多いです。  
  [性能について](#性能について)の通り、CPUバックエンドと比較して選択してください。  
- GCN 1.0 (Radeon HD 7000 / HD 8000 / R7 200シリーズの一部) は、Vulkanドライバが推論中にクラッシュする報告があります。  
  GPUでの推論中にサーバが異常終了した場合、次の起動時にバックエンドデバイスを[CPU]へ自動で切り替えます。  
  (詳細は、[トラブルシューティング](./troubleshooting.md#gpuでの変換中にhazkey-community-serverが異常終了する)を参照)  

<br>

## 条件付け (ユーザープロファイル・話題・文体・好み)

[AI]タブの[ユーザープロファイル]・[話題]・[文体]・[好み]において、  
いずれかを入力すると、短い読みでひらがなの候補が1位になることがあります。  

例: [話題]に「電子回路」と入力すると、「しかい」の1位が「司会」から「しかい」に変わる。  

これはモデルの性質によるもので、期待した候補が出ない場合は、4項目を空にしてください。  

<br>

## 右文脈 (カーソルより後ろのテキスト)

カーソルより後ろにある周辺テキストをZenzaiへ渡し、文の途中で入力した時の変換精度を高める設定です。  
[AI]タブの[右文脈を使用]にチェックを入れると有効になります。  

デフォルトは、OFFです。  

- 対応モデルは、zenz-v3.2以降とNagamochiです。  
  zenz-v3.1以前とjinen-v2は非対応で、設定画面ではグレーアウトされ、サーバも右文脈を送りません。  
- [文脈変換を使用]がONの時のみ働きます。  
  OFFのままでは右文脈は使われません。  
- 渡すのはカーソル直後から最大40文字までです。  
- 選択範囲のテキストは除かれます。  
  確定直後の文字は、カーソル位置へ挿入した形で扱います。  
- モデル名からバージョンを判別できないカスタムモデルは、設定に従って右文脈を送ります。  
- バージョンの判定は、サーバが解決後の実ファイル名で行います。  

**既知の制約:**  

- IBusでは、確定した直後の最初の打鍵で周辺テキストが古いままになることがあります。  
- 設定画面のグレーアウトは、アクティブなモデルのキーまたはカスタム重みのファイル名で判定します。  
  
  `HAZKEY_ZENZAI_MODEL`で強制指定したモデルや、シンボリックリンクのカスタム重みでは、サーバ側の判定と食い違うことがあります。  
  この場合もサーバは非対応モデルへ右文脈を送りません。  

<br>

## アラインメント区切り

文節の区切りを移動してカーソルより前だけを変換する時 (`[Shift] + [Left]` / `[Shift] + [Right]`の後等)、  
そのカーソル位置と後ろの読みをニューラル変換に伝えて、全文で評価させる設定です。  

[AI]タブの[アラインメント区切りを使用]にチェックを入力すると有効になります。  
デフォルトはOFFです。  

- 効くのは、カーソルが読みの途中にある通常変換 (文節境界の調整後等) だけです。  
  ライブ変換 (サジェスト) には使用しません。  
- 対応モデルはzenz-v3.2以降とNagamochiです。  
  zenz-v3.1以前とjinen-v2は非対応であり、設定画面ではグレーアウトされて、サーバも区切りを送りません。  
- [文脈変換を使用]とは独立に働きます。  
  ONでもOFFでも、区切りは区切りだけで有効です。  
- 区切りが有効な変換では、カーソルより後ろの読みを踏まえた上位候補が出ますが、確定するのはカーソルより前だけです。  
  後ろの読みは組成に残ります。  

<br>

### 対応モデルの判定は厳格です

右文脈では、モデル名からバージョンを判別できないカスタム重みは「設定に従って送る」扱いになります。  

アラインメント区切りはこれと逆で、**名前からバージョンを判別できないモデル (カスタム重み等) は非対応**です。  
区切りは全文を評価へ回す仕組みのため、モデルが区切り文字を理解しないと変換候補と評価結果の対応が壊れます。  
サーバはこのようなモデルへ区切りも全文も送らず、従来どおりカーソルより前だけを変換します。設定画面のグレーアウトも同じ規則です。  

右文脈と同じく、`HAZKEY_ZENZAI_MODEL`での強制指定やシンボリックリンクのカスタム重みでは、設定画面の判定とサーバの判定が食い違うことがあります。  
その場合も、サーバは送らない側が優先されます。(サーバは常に実ファイル名で判定し、判別できないモデルへは区切りも全文も送りません)  

<br>

### 遅延 (zenz-v3.2-small)

- 語の途中で区切った2例では1位が変わります。
  「にほ|んご」はOFFが「にほ」、ONが「日ホ」、「きょうはいいて|んき」はOFFが「今日は好いて」、ONが「今日はいい天」です。
  ON側の候補は不自然に感じる場合もあります。  
- ONにする時、推論時間はOFFの時よりも約1.4〜2.5倍に増加します。  
  (CPU・zenz-v3.2-smallでの9例の測定。値はZenzaiの推論時間で、RPC全体の遅延ではありません)  

品質の良し悪しは環境や文に依存するため、デフォルトはOFFのままにして、ONにするかどうかはユーザ側の判断に委ねています。  

<br>

## モデルの保存場所とアクティブモデル

- ダウンロードしたモデル本体:  
  `~/.local/share/hazkey-community/zenzai/models/<モデルキー名>.gguf`  
- アクティブなモデル:  
  `~/.local/share/hazkey-community/zenzai/zenzai.gguf`  
  (上記models配下へのシンボリックリンク。[ニューラル変換モデルの管理]のアクティブ化/無効化でこのリンクが切り替わります)  
- サーバは、環境変数`HAZKEY_ZENZAI_MODEL` (任意) > ユーザディレクトリのzenzai.gguf > システム配備のモデルの順に探索します。  
