# Hazkey Community

<p align="center">
  <img src="./hazkey-server/icons/hazkey-community_256x256.png" alt="Hazkey Communityのロゴ" width="200" valign="middle">
  <img src="./media/InputSample.gif" alt="Hazkey Communityの入力デモ" width="400" valign="middle">
</p>

[![based on 7ka-Hiira/hazkey](https://img.shields.io/badge/based%20on-7ka--Hiira%2Fhazkey-blue)](https://github.com/7ka-Hiira/hazkey)
[![Fcitx 5](https://img.shields.io/badge/Fcitx%205-support-blue)](https://fcitx-im.org/)
[![IBus](https://img.shields.io/badge/IBus-support-orange)](https://github.com/ibus/ibus)

<br>

Hazkey Communityは、  
Linuxデスクトップ向けのインプットメソッドフレームワーク[Fcitx 5](https://fcitx-im.org/)と[IBus](https://github.com/ibus/ibus)で動作する日本語インプットメソッドです。  

変換エンジンには、[AzooKeyKanaKanjiConverter](https://github.com/azooKey/AzooKeyKanaKanjiConverter)の[カスタマイズ版](https://github.com/presire/AzooKeyKanaKanjiConverter) (hazkeyブランチ) を採用しています。  
また、[llama.cpp](https://github.com/ggml-org/llama.cpp)の[カスタマイズ版](https://github.com/presire/llama.cpp) (hazkeyブランチ) を使用したニューラル変換を利用できます。  

ニューラル変換は、GPU (Vulkan) とCPUのどちらでも動作します。  

Hazkey Communityでは、標準のZenz系列に加えて、  
Qwen3ベースの**Jinen v2**モデルおよびRWKV-7ベースの**Nagamochi**モデル (実験的) に対応しています。  

Fcitx 5フロントエンド (fcitx5-hazkey-community) およびIBusフロントエンド (ibus-hazkey-community) を同梱します。  

本リポジトリは、[7ka-Hiira/hazkey](https://github.com/7ka-Hiira/hazkey)をベースにしたものであり、現在のバージョンは**v0.2.55**です。  

> [!NOTE]  
> **上流版 (Hazkey公式) の情報**  
> - ホームページ: [https://hazkey.hiira.dev](https://hazkey.hiira.dev)  
> - ドキュメント: [https://hazkey.hiira.dev/docs](https://hazkey.hiira.dev/docs)  

<br>

> [!IMPORTANT]  
> **ソフトウェア設計書**  
> 
> - [機能概要書](./specifications/Functional_Overview/):  
>   - [日本語入力・変換](./specifications/Functional_Overview/%5B機能概要書%5D日本語入力・変換.xlsx):  
>     - 機能概要  
>     - 画面遷移  
>     - DFD  
>   - [設定](./specifications/Functional_Overview/%5B機能概要書%5D設定.xlsx):  
>     - 機能概要  
>     - 画面遷移  
>     - DFD  
>     - 設定画面のレイアウト・画面処理記述・項目一覧  
>   - [導入・運用](./specifications/Functional_Overview/%5B機能概要書%5D導入・運用.xlsx):  
>     - 機能概要  
>     - 画面遷移  
>     - DFD  
> - [通信I/F定義書](./specifications/Communication_Interface/%5B通信IF定義書%5DHazkey_Community.xlsx):  
>   - IPC (Unixドメインソケット) の接続仕様  
>   - 要求/応答電文・シーケンス  
>   - ニューラル変換モデルの取得 (HTTPS)  
>   - Fcitx 5アドオンAPI  
>   - IBusエンジン接続 (D-Bus)  
>   - プロセス起動の仕様  
> - [ファイルフォーマット定義書](./specifications/File_Format_Definition/%5Bファイルフォーマット定義書%5DHazkey_Community.xlsx):  
>   - 設定ファイル  
>   - ユーザ辞書  
>   - 入力表 / キーマップ  
>   - IPC電文  
>   - 辞書  
>   - 学習データ  
>   - 訂正履歴  
>   - ニューラル変換モデル  
>   - Fcitx 5 / IBus連携ファイルの形式  
> - [変換フロー設計書](./specifications/Conversion_Flow/%5B変換フロー設計書%5DHazkey_Community.xlsx):   
>   - サーバの要求処理  
>   - 変換候補の生成  
>   - 変換エンジン (AzooKeyKanaKanjiConverterカスタマイズ版) の内部処理  
>   - ニューラル変換の評価  
>   - 推論ランタイム (llama.cppカスタマイズ版) によるニューラル推論  
>   - 候補の確定  
>   - 学習までの処理の流れ  

<br>

## 対応環境

| ディストリビューション | 動作確認・サポート | CIビルド・パッケージ頒布 |
|:---|:---:|:---:|
| **Fedora 44** | **対象**<br>2027年6月2日まで | **対象**<br>2027年6月2日まで |
| **Fedora 45** | **対象** | **対象** |
| **openSUSE Leap 16.0** | **対象**<br>2027年10月31日まで | **対象**<br>2027年10月31日まで |
| **openSUSE Leap 16.1** | **対象** | **対象** |
| **openSUSE Tumbleweed** | **対象** | **対象** |
| **SUSE Linux Enterprise 16** | **対象** | 対象外 |
| **Debian 13 (Trixie) x64** | **対象** | **対象** |
| **Debian 13 (Trixie) AArch64** | 対象外 | **対象** |
| **Ubuntu 26.04** | 対象外 | **対象** |

- パッケージの頒布は、その環境での動作保証を意味しません。  
- その他のディストリビューションでの動作は保証しません。  
- 上流版の対応環境・インストール方法については、[上流ドキュメント](https://hazkey.hiira.dev/docs)を参照してください。  

<br>

## Hazkey Community独自の機能

Hazkey Communityで追加された独自の機能・改善の概要です。  

各機能の詳細は、[docs/features.md](./docs/features.md)を参照してください。  

### 入力・変換

| 機能 | 操作 (デフォルト値) | 初期状態 | 概要 |
|:---|:---|:---:|:---|
| **文節境界調整** | `[Shift] + [Left]` / `[Shift] + [Right]` | - | 変換中に文節の境界を調整 |
| **入力中のカーソル移動** | `[Left]` / `[Right]` | - | ライブ変換中は変換表示を一時停止して、読み (ひらがな) の任意の位置で挿入・削除<br>末尾へ戻ると、変換表示に復帰 |
| **ライブ変換トグル** | `[Ctrl] + [Shift] + [L]` | - | ライブ変換のON / OFFを即座に切替 |
| **候補の固定 / 解除** | `[F5]` / `[Shift] + [F5]` | - | 表示中の変換結果または選択中の候補を、先頭に固定して続きを入力<br>`[F5]`を押下するたびに固定の範囲を後ろへ延長<br>`[Shift] + [F5]`で最後に固定した段から1段ずつ解除<br>ニューラル変換が有効な時のみ使用可能<br><br>(詳細は、[docs/features.md](./docs/features.md#候補の固定--解除)を参照) |
| **カナ種切替** | `[無変換]` | - | 入力中の文字列全体を、全角カタカナ→半角カタカナ→ひらがなの順に切替 |
| **全角の直接入力** | `[Shift] + [無変換]` | - | 英数字・記号を全角で直接入力<br>設定画面の[UI]タブの[全角の直接入力ホットキー]で変更・無効化可能<br><br>(詳細は、[docs/features.md](./docs/features.md#全角の直接入力)を参照) |
| **ローマ字の名前の変換** | - | `ON` | ローマ字入力で小文字で入力した名前 (GitHub・YouTube等) を英字の表記へ変換<br>ニューラル変換が有効な時のみ使用可能<br>設定画面の[変換]タブで無効化<br><br>(詳細は、[docs/features.md](./docs/features.md#ローマ字の名前の変換)を参照) |
| **確定取消** | `[Ctrl] + [Alt] + [U]` | - | `[Enter]`または候補選択による直前の全確定1回分を取り消し、学習せずに確定前の入力状態へ復元<br>(Fcitx 5・IBus対応、周辺テキストの取得・削除および照合が成立するアプリケーションのみ)<br>ターミナルやChromium系ブラウザ (Edge・Vivaldi等) では使用できません<br><br>(詳細は、[docs/features.md](./docs/features.md#確定取消)を参照) |
| **誤字の訂正候補** | - | `OFF` | 打ち間違いを訂正した読みの変換候補を提示 |
| **候補ウィンドウのマウス選択** | マウスクリック | - | 変換候補をマウスクリックで選択<br>確定は`[Enter]`、または、続きの入力で行う |
| **かな入力** | - | `OFF` | キーボードの刻印どおりに、かなを直接入力<br>設定画面の[入力スタイル]タブの[入力方式]で[JISかな]を選択<br><br>(詳細は、[docs/features.md](./docs/features.md#かな入力)を参照) |
| **テンキー入力設定** | - | `半角` | テンキーの数字・記号を半角 (デフォルト) または全角でIME入力するか、直接入力にするかを切替<br>設定画面の[UI]タブの[テンキー]で設定<br><br>(詳細は、[docs/features.md](./docs/features.md#テンキー入力設定)を参照) |

### 辞書

| 機能 | 初期状態 | 概要 |
|:---|:---:|:---|
| **ユーザ辞書 (品詞・動詞活用対応)** | - | TSV形式で単語を登録<br>品詞 (固有名詞・人名・地名・動詞) 指定に対応し、設定画面から編集・インポート・エクスポートが可能<br><br>読み全体が一致した場合のみ表示する[完全一致]を単語ごとに指定可能 (デフォルト：OFF) |
| **動詞活用エンジン** | - | ユーザ辞書の動詞から、五段活用・一段活用・サ行変格の全活用形を自動生成 |
| **Emoji 17直接変換** | `ON` | Emoji 17.0辞書による絵文字の直接変換候補 |
| **日本全国の地名辞書** | `OFF` | 難読地名48,012件を組み込み辞書として収録 |
| **工学用語辞書** | `OFF` | 専門用語・名称1,733件を組み込み辞書として収録 |
| **郵便番号変換** | `OFF` | 7桁の郵便番号 (ハイフンあり・なし) を入力して、`[Space]`で住所の候補を最大10件表示<br>設定画面の[変換]タブで有効化 (詳細は[docs/features.md](./docs/features.md#郵便番号変換)を参照)<br>予測候補・ライブ変換中には表示せず、確定しても学習しない |
| **記号変換** | `OFF` | `やじるし`・`かぎかっこ`・`さんてん`等の読みを`[Space]`で変換した時、<br>記号 (→、「」、…等) を候補の上位に繰り上げ、<br>設定画面の[変換]タブの[記号]で有効化<br>(詳細は、[docs/features.md](./docs/features.md#記号変換)を参照)<br><br>先頭3件とライブ変換の結果は変えず、補助記号辞書の記号を確定しても学習しない |

### 学習・履歴

| 機能 | 操作 (変更可) | 概要 |
|:---|:---|:---|
| **学習データの削除・履歴管理** | `[Ctrl] + [D]` | 候補の学習データを削除<br>設定画面から入力履歴の管理も可能 |
| **プロファイルごとの履歴分離** | - | プロファイルごとに学習データを分離して保存可能 |

### ニューラル変換 (Zenzai / Jinen)

| 機能 | 概要 |
|:---|:---|
| **ニューラル変換設定の拡充** | プロファイル指定、カスタムGGUFモデル、モデル管理GUI、右文脈、アラインメント区切り、Nagamochiの訂正履歴等 |
| **複数モデルに対応 (zenz / Nagamochi / jinen-v2)** | 標準のzenz系列に加え、Qwen3ベースのjinen-v2 (small / xsmall) とRWKV-7ベースのNagamochi (Stage2) に対応 |
| **事前ウォームアップ** | サーバ起動時・設定適用後にモデルを事前ロードし、初回入力の待ち時間を解消 |
| **GPUのスリープ防止** | スリープするGPUを一定間隔で起こし、打鍵し始めの最初の変換のカクつきを防ぐ<br>(デフォルトはOFF) |

### 安定性

| 機能 | 概要 |
|:---|:---|
| **サーバ管理の安定化** | クライアント更新時のサーバ自動再起動、不正設定ファイルの安全なパース等 |
| **マルチGPU環境のSIGILL回避** | 起動前のバックエンド安全確認とCPU専用への自動フォールバックで起動時クラッシュを解消<br>([トラブルシューティング](./docs/troubleshooting.md)参照) |
| **GPU推論中のクラッシュからCPUへの切替** | GPUでの推論中に異常終了した場合、次の起動時にバックエンドデバイスをCPUへ自動で切り替え<br>([トラブルシューティング](./docs/troubleshooting.md)参照) |

<br>

## クイックスタート (GitHub Releasesからインストール)

[対応環境](#対応環境)では、GitHub Releasesで頒布しているパッケージをインストールするだけで使用できます。  
ソースコードのビルドは不要です。  

> [!NOTE]  
> パッケージはSwift標準ライブラリを静的リンクしているため、Swift (ツールチェーン・ランタイム) のインストールは不要です。  
> openSUSE / SUSE Linux Enterpriseで必要とされる`libxml2.so.2`の導入やシンボリックリンクの作成も不要です。  
> これらは[ソースコードからビルド](#ソースコードからのビルド)する場合にのみ必要です。  

> [!IMPORTANT]  
> v0.2.30-communityより前のバージョンを使用している場合は、  
> 先に「[以前のバージョンからのアップグレード](#以前のバージョンからのアップグレード)」を確認してください。  

### 手順1. パッケージを選ぶ

パッケージは「使用するフレームワーク」と「ディストリビューション」の組み合わせで選びます。  

| フレームワーク | パッケージ名 | 備考 |
|:---|:---|:---|
| **Fcitx 5** | `fcitx5-hazkey-community` | |
| **IBus** | `ibus-hazkey-community` | |

| ディストリビューション | パッケージ形式 |
|:---|:---:|
| Fedora 44<br>Fedora 45<br>openSUSE Leap 16.0<br>openSUSE Leap 16.1<br>openSUSE Tumbleweed<br>SUSE Linux Enterprise 16 | `.rpm` |
| Debian 13 / Ubuntu 26.04 | `.deb` |

> [!TIP]  
> Fcitx 5用とIBus用は、両方をインストールして同時に使用することもできます。  
> その場合は、「[Fcitx 5とIBusを両方インストールする場合](#fcitx-5とibusを両方インストールする場合)」の注意点を確認してください。  

### 手順2. ダウンロードする

[Releasesページ](https://github.com/presire/hazkey-community/releases)から、最新版のパッケージをダウンロードします。  

ダウンロードしたファイルの破損・改竄を確認する場合は、「[ダウンロードの検証](#ダウンロードの検証-sha-256gpg署名)」を参照してください。(任意)  

### 手順3. インストールする

ダウンロードしたディレクトリで、使用するディストリビューション・フレームワークに該当するコマンドを1つ実行します。  

**Fedora**  

```sh
sudo dnf install ./fcitx5-hazkey-community-*.rpm     # Fcitx 5用
sudo dnf install ./ibus-hazkey-community-*.rpm       # IBus用
```

**openSUSE / SUSE Linux Enterprise**  

```sh
sudo zypper install ./fcitx5-hazkey-community-*.rpm  # Fcitx 5用
sudo zypper install ./ibus-hazkey-community-*.rpm    # IBus用
```

**Debian / Ubuntu**  

```sh
sudo apt install ./fcitx5-hazkey-community_*.deb     # Fcitx 5用
sudo apt install ./ibus-hazkey-community_*.deb       # IBus用
```

### 手順4. 入力メソッドを登録する

インストール後、「[初回の有効化](#初回の有効化)」の手順に従ってフレームワークを再起動し、入力メソッド**Hazkey Community**を登録します。  

> [!NOTE]  
> 設定画面 (hazkey-community-settings) とサーバ (hazkey-community-server) は同じパッケージに含まれるため、常に同じバージョンになります。  
> Fcitx 5版は、アップデートでバージョン番号が変わると、hazkey-community-serverを自動的に再起動します。  
>  
> IBus版と、同じバージョン番号のまま再ビルドしてインストールした場合は、起動中のサーバが入れ替わりません。  
> この場合は、`pkill -u $USER -f '^([^ ]*/)?hazkey-community-server( |$)'`コマンドでサーバを終了してから、  
> フレームワークを再起動してください。  

### Fcitx 5とIBusを両方インストールする場合

Fcitx 5とIBusは同時に有効化して使用できます。  
(詳細は、[docs/ibus-frontend.md](./docs/ibus-frontend.md)を参照)  

両方のパッケージをインストールする場合は、次の点に注意してください。  

- **バージョンを揃える**  
  異なるバージョンの混在はサポート対象外です。  
- **Fedora / openSUSE / SUSE Linux Enterprise (`.rpm`)**  
  そのまま共存できます。片方を削除しても、もう片方が必要とする共有ファイルは残ります。  
- **Debian / Ubuntu (`.deb`)**  
  両パッケージは`/usr/bin/hazkey-community-server`等の共有ファイルを含みますが、どちらの順にインストールしても共存できます。  

> [!WARNING]  
> **`.deb`で片方だけを削除する場合**  
> dpkgは共有ファイルを「最後にインストールしたパッケージ」の所有として扱います。  
>
> そのため、後からインストールした側を`apt remove` / `dpkg -r`で削除すると、残した側が使う共有ファイルも削除されます。  
> この場合は、残す側のパッケージを再インストールすると復旧します。  
>
> ```sh
> # 例: IBus用を削除してFcitx 5用を残した場合
> sudo apt install --reinstall ./fcitx5-hazkey-community_*.deb
> ```

### ダウンロードの検証 (SHA-256・GPG署名)

ダウンロードしたパッケージが破損・改竄されていないかを確認する手順です。(任意)  
必要なファイルは、全て[Releasesページ](https://github.com/presire/hazkey-community/releases)から取得できます。  

| ファイル | 内容 |
|:---|:---|
| `SHA256SUMS` | 全パッケージのSHA-256チェックサム一覧 |
| `SHA256SUMS.asc` | `SHA256SUMS`のGPG署名 |
| `RPM-GPG-KEY-hazkey` | 署名検証用の公開鍵 (RPM署名と共通) |

#### `.deb`の場合

`.deb`パッケージ自体には署名がないため、署名付きの`SHA256SUMS`を使って検証します。  

```sh
# 1. 公開鍵を取り込み、SHA256SUMSが正規のものであることを確認
gpg --import RPM-GPG-KEY-hazkey
gpg --verify SHA256SUMS.asc SHA256SUMS

# 2. パッケージのチェックサムを照合 (パッケージと同じディレクトリで実行)
sha256sum -c --ignore-missing SHA256SUMS
```

#### `.rpm`の場合

`.rpm`パッケージ自体にGPG署名が付いています。  
公開鍵を一度登録すれば、以降はdnf / zypperがインストール時に署名を自動で検証します。(署名警告も表示されなくなります)  

```sh
# 公開鍵の登録 (初回のみ)
sudo rpm --import RPM-GPG-KEY-hazkey

# 署名の確認 (任意)
rpm -K ./*-hazkey-community-*.rpm
```

`SHA256SUMS`によるチェックサムの照合 (`sha256sum -c --ignore-missing SHA256SUMS`) も利用できます。  

#### ビルドの来歴証明 (Artifact Attestation)

パッケージには、本リポジトリのCIでビルドされたことを示す来歴証明 (Artifact Attestation) が付与されています。  
[GitHub CLI](https://cli.github.com/) (`gh`コマンド) が実行可能な環境では、次のコマンドで検証できます。(任意)  

```sh
gh attestation verify ./fcitx5-hazkey-community-*.rpm --owner presire
```

(ファイル名は、ダウンロードしたパッケージに合わせてください)  

<br>

## 以前のバージョンからのアップグレード

v0.2.30-community以降において、  
インストール先・実行ファイル名・ユーザデータの保存先・サーバソケット名が上流版Hazkeyから分離され、  
名称が**Hazkey Community**に統一されました。  

v0.2.30-communityより前のバージョンからアップグレードする場合は、パッケージの入れ替えとデータの移行が必要です。  

- パッケージ名が変更されたため、旧パッケージからの上書き更新はできません。  
  旧パッケージを削除してから、新しいパッケージをインストールしてください。  
- 既存の設定・ユーザ辞書・ニューラル変換モデル・学習データは自動では引き継がれません。  
  引き継ぐ場合は、下記「既存データの移行 (手動)」の手順で1回だけ手動移行してください。  
- 入力メソッドの登録名も変更されるため、インストール後にFcitx 5 / IBusを再起動して、  
  改めて、**Hazkey Community**を追加し直してください。  
  (下記、「初回の有効化」参照)  

### 既存データの移行 (手動)

名称変更前のHazkey Community、または上流版Hazkeyで使用していた設定、ユーザ辞書、Zenzaiモデル、学習データは、自動では引き継がれません。  
引き継ぐ場合は、同梱の移行スクリプトを手動で1回実行します。  

(旧ディレクトリはコピーするだけで、変更しません)  

```sh
# 実行内容の確認のみ (何も変更しない)
/usr/share/hazkey-community/hazkey-community-migrate.sh --dry-run

# 移行を実行する
/usr/share/hazkey-community/hazkey-community-migrate.sh
```

移行対象・スクリプトの動作・オプション (`--force`等) の詳細は、[docs/migration.md](./docs/migration.md)を参照してください。  
移行後は、Fcitx 5 / IBusを再起動して、入力メソッド**Hazkey Community**を追加してください。  

<br>

## 初回の有効化

### Fcitx 5に登録

1. Fcitx 5を再起動します。  
   
   ```sh
   systemctl --user restart fcitx5.service
   # または、Fcitx 5を終了してから再度起動
   ```
   
2. Fcitx 5の設定ツール (タスクトレイアイコンから[設定]、または`fcitx5-configtool`) を開き、入力メソッドの追加から**Hazkey Community**を登録します。  
3. 入力メソッドの切替 (デフォルトでは、`[Super] + [Space]`等、Fcitx 5側の設定に依存) でHazkey Communityに切り替え、ローマ字入力してかなが変換できることを確認します。  
4. 設定を変更する場合は、アプリケーションメニューまたはターミナルから**hazkey-community-settings**を起動します。  
   
   ```sh
   hazkey-community-settings
   ```

### IBusに登録

1. ibus-daemonを再起動します。  
   
   ```sh
   ibus restart
   # またはログアウト / ログイン
   ```
   
2. ibus list-engineに**Hazkey Community**が表示されることを確認します。  
   
   ```sh
   ibus list-engine | grep hazkey-community
   ```
   
3. デスクトップ環境の入力ソース設定 (GNOMEの[設定]→[キーボード]→[入力ソース]等) または`ibus-setup`から**Hazkey Community**を追加します。  
4. 入力メソッドの切替 (デフォルトでは、`[Super] + [Space]`等、環境の設定に依存) でHazkey Communityに切り替え、  
   ローマ字入力して、かなが変換できることを確認します。  
5. 設定を変更する場合は、アプリケーションメニューまたはターミナルから**hazkey-community-settings**を起動します。  
   
   ```sh
   hazkey-community-settings
   ```

<br>

## 上流版Hazkeyとの併存

Hazkey Communityは、インストール先、実行ファイル名、ユーザデータのディレクトリ、ソケット名を上流版Hazkeyと分けているため、  
上流版Hazkey (fcitx5-hazkey) と同時にインストールできます。  

入力メソッド名も別 (Fcitx 5 / IBus: **Hazkey Community**) で、互いのサーバや設定には干渉しません。  

| 用途 | 上流版Hazkey | Hazkey Community |
|:---|:---|:---|
| **サーバ/設定画面** | `/usr/bin/hazkey-server`<br>`/usr/bin/hazkey-settings` | `/usr/bin/hazkey-community-server`<br>`/usr/bin/hazkey-community-settings` |
| **プログラム/データ** | `/usr/lib*/hazkey/`<br>`/usr/share/hazkey/` | `/usr/lib*/hazkey-community/`<br>`/usr/share/hazkey-community/` |
| **Fcitx 5アドオン** | `fcitx5-hazkey.so`<br>`addon/hazkey.conf`・`inputmethod/hazkey.conf` | `fcitx5-hazkey-community.so`<br>`addon/hazkey-community.conf`・`inputmethod/hazkey-community.conf` |
| **IBusエンジン** | `ibus-hazkey.xml`<br>`libexec/ibus-hazkey/ibus-engine-hazkey` | `ibus-hazkey-community.xml`<br>`libexec/ibus-hazkey-community/ibus-engine-hazkey-community` |
| **ユーザデータ** | `~/.config/hazkey/`<br>`~/.local/share/hazkey/`<br>`~/.local/state/hazkey/` | `~/.config/hazkey-community/`<br>`~/.local/share/hazkey-community/`<br>`~/.local/state/hazkey-community/` |
| **サーバソケット** | `$XDG_RUNTIME_DIR/hazkey-server.<uid>.sock` | `$XDG_RUNTIME_DIR/hazkey-community-server.<uid>.sock` |

> 実行ファイル名"hazkey-community-server"は15文字を超えるため、`pgrep -x` / `pkill -x` (プロセス名の完全一致) では一致しません。  
> サーバを終了する場合は、次のようにコマンドライン照合 (`-f`) を使用してください。  
>
> ```sh
> pkill -u $USER -f '^([^ ]*/)?hazkey-community-server( |$)'
> ```

上流版Hazkeyまたは旧バージョンで使用していた設定、ユーザ辞書、ニューラル変換モデル、学習データをHazkey Communityへ引き継ぐ場合は、  
上記「以前のバージョンからのアップグレード」内の「既存データの移行 (手動)」を参照してください。  

<br>

## IBusフロントエンド

Fcitx 5と同じhazkey-community-serverを利用するIBusフロントエンド (ibus-hazkey-community) です。  
GitHub Releasesのibus-hazkey-communityパッケージ (RPM / DEB) で導入できます。(上記「クイックスタート」参照)  

Fcitx 5とIBusは同時に有効化して使用できます。  

ソースコードからビルドする場合は、CMakeで`-DENABLE_IBUS=ON`オプションを指定します。  
(デフォルトは**OFF**。詳細は[docs/build.md](./docs/build.md)を参照)  

アーキテクチャ・同時接続の扱い・Fcitx 5版との差異・既知の制約は、[docs/ibus-frontend.md](./docs/ibus-frontend.md)を参照してください。  

<br>

## ニューラル変換 (Zenzai / Jinen v2 / Nagamochi) のセットアップ

Zenzai / jinen-v2 / Nagamochiのモデル選択・有効化手順・Vulkanドライバの導入・GPU/iGPU要件・モデルの保存場所は、  
[docs/neural-conversion.md](./docs/neural-conversion.md)を参照してください。  

古い世代のCPU (Nehalem等) での推論時間の目安と、古いGPU / iGPUの対応状況は、  
[docs/neural-conversion.md](./docs/neural-conversion.md#古い世代のcpugpu--igpuでの動作)を参照してください。  

### Nagamochiモデル

Nagamochiは、[Miwa-Keita](https://huggingface.co/Miwa-Keita)氏が公開する**RWKV-7**ベースの日本語変換モデルです。  
設定画面の[AI]タブにある[ニューラル変換モデルの管理]から、Stage2 (約79[MB]) をダウンロードして使用できます。  

- **使い方はzenzと同じ**  
  入力形式はzenz-v3と同様に、話題・文体・好みの条件付け、右文脈、アラインメント区切りに対応します。  
- **訂正履歴を使用する**  
  学習が有効な時は、変換候補を選び直して確定した内容を記録し、同じ読みの語を含む変換の時に使用します。  
  [AI]タブの[Nagamochiの訂正履歴を使用]と[Nagamochiでユーザ辞書の語を履歴に加える]で切り替えられます。どちらもデフォルトはONです。  
  保存量はモデルごとに最大256件 (1件あたり約0.34[MB]) で、[すべての入力履歴を削除]で消去できます。  
- **選び方**  
  モデルの一覧から選べるNagamochiは、**nagamochi-v1-stage2**のみです。  
  全体の推奨は、精度と速度の両面から**zenz-v3.2-small**のままです。  
  (Nagamochiはライブ変換での1文字ごとの変換に約2倍の時間が掛かります)  

評価結果と詳しい仕様は、[docs/neural-conversion.md](./docs/neural-conversion.md#nagamochi-rwkv-7ベース)を参照してください。  

<br>

## 設定・環境のリファレンス

設定ファイル・ユーザ辞書・モデル・学習データ・ソケットの場所 (XDGベースディレクトリ準拠) と、  
サーバ起動時に効く環境変数 (`~/.config/hazkey-community/env`) は、[docs/configuration.md](./docs/configuration.md)を参照してください。  

<br>

## SELinuxポリシー (任意)

SELinuxが有効な環境で、Hazkey Communityを`/usr`以外 (`/usr/local`、`/opt`、ホームディレクトリ等) にインストールする場合は、　　
同梱のSELinuxポリシーモジュールを利用できます。  

RPM / DEBパッケージで`/usr`にインストールした場合は、通常は不要です。  

概要・必要なパッケージ・ビルド手順は、[docs/selinux.md](./docs/selinux.md)を参照してください。  

<br>

## ソースコードからのビルド

ソースコードからビルドするための依存関係・Swiftのインストール・ビルド手順・ビルドオプションは、[docs/build.md](./docs/build.md)を参照してください。  

<br>

> [!TIP]  
> IBus版をソースコードからビルドする場合は、CMakeで`-DENABLE_IBUS=ON`オプションが必要です。(デフォルト：OFF)  
> RPM / DEBパッケージは両フロントエンド向けを頒布しています。  

<br>

## トラブルシューティング

既知の問題と対処 (マルチGPU環境でのSIGILLクラッシュ、使用中のフレームワークが新しいバージョンを認識しない、サーバに接続できない等) は、  
[docs/troubleshooting.md](./docs/troubleshooting.md)を参照してください。  

<br>

## ベンチマーク

ソースツリーの`hazkey-server/benchmark/neural_benchmark.py`で、ニューラル変換の速度を自分の環境で計測できます。  
稼働中のサーバ・設定・学習データには触れません。  

<br>

| サブコマンド | 計測する内容 |
|:---|:---|
| `latency` | 候補生成1回あたりの平均所要時間とニューラル推論が占める割合 |
| `long-reading` | 長い読み (30〜75文字) を一括入力した後の変換1回の所要時間 |
| `cpu-decode` | CPUの命令セット (SSE4.2・AVX・AVX2・AVX-512) ごとの1回の復号の時間 |
| `report` | インストール済みのパッケージで環境情報と`latency`を計測して、<br>GitHub issueへ添付可能なMarkdownを出力する。<br>(開発へのフィードバック用) |

<br>

- `latency`と`long-reading`は、CPUと利用できるVulkanのデバイス (GPU / iGPU) ごとに計測します。  
  Pythonのprotobufパッケージと`protoc`コマンドが必要です。  
  (インストール方法は、下記を参照)  
- `cpu-decode`は、先にビルドした`hazkey-decode-bench`を使用します。  
- 変換の遅れ (通信・本体・変換エンジン・llama.cpp・待機等の層ごとの切り分けを含む) や異常終了の原因を調べる場合は、  
  `hazkey-server/benchmark/neural_diagnose.py`を使用します。  
  (詳細は、[トラブルシューティング](./docs/troubleshooting.md#変換の遅れや異常終了の原因を調べる)を参照)  

<br>

Pythonのprotobufパッケージと`protoc`コマンドは、以下のコマンドでインストールします。  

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

```sh
# パッケージ (/usr) へインストールした場合 (/usr/localの場合は--prefix /usr/local)
python3 hazkey-server/benchmark/neural_benchmark.py latency --prefix /usr
python3 hazkey-server/benchmark/neural_benchmark.py long-reading --prefix /usr

# /opt等へインストールした場合 (CMAKE_INSTALL_PREFIXに指定した値)
python3 hazkey-server/benchmark/neural_benchmark.py latency --prefix /opt/hazkey-community

# ビルドツリーのサーバを使用する場合
python3 hazkey-server/benchmark/neural_benchmark.py latency --build-dir build

ninja -C build hazkey-decode-bench
python3 hazkey-server/benchmark/neural_benchmark.py cpu-decode --bench build/bin/hazkey-decode-bench
```

インストール済みのパッケージで計測し、結果を開発者へ送信する場合は、`report`を使用します。  
使用方法は、[計測結果の報告 (report)](./docs/neural-conversion.md#計測結果の報告-report)を参照してください。  

計測条件・オプション・計測結果は、`docs/neural-conversion.md`の次の節を参照してください。  

- [変換時間に占めるニューラル推論の割合](./docs/neural-conversion.md#変換時間に占めるニューラル推論の割合)  
- [長い読みの変換時間 (azooKeyとの比較)](./docs/neural-conversion.md#長い読みの変換時間-azookeyとの比較)  
- [CPU: 1回の復号の目安](./docs/neural-conversion.md#cpu-1回の復号の目安)  

<br>

## 上流・関連プロジェクト

| プロジェクト | 用途 |
|:---|:---|
| [7ka-Hiira/hazkey](https://github.com/7ka-Hiira/hazkey) | 本プロジェクトの上流<br>ドキュメント: [https://hazkey.hiira.dev/docs](https://hazkey.hiira.dev/docs) |
| [azooKey/AzooKeyKanaKanjiConverter](https://github.com/azooKey/AzooKeyKanaKanjiConverter) | 変換エンジン (本プロジェクトは、フォークのhazkeyブランチを使用) |
| [ensan-hcl/azooKey](https://github.com/ensan-hcl/azooKey) | 動詞活用エンジンの移植元 |
| [Miwa-Keita/zenz-v3.2-small-gguf](https://huggingface.co/Miwa-Keita/zenz-v3.2-small-gguf) / [zenz-v3.2-xsmall-gguf](https://huggingface.co/Miwa-Keita/zenz-v3.2-xsmall-gguf) / [zenz-v3.1-small-gguf](https://huggingface.co/Miwa-Keita/zenz-v3.1-small-gguf) / [zenz-v3.5-xsmall-gguf](https://huggingface.co/Miwa-Keita/zenz-v3.5-xsmall-gguf) | ニューラル変換モデル (GGUF、zenz系) |
| [togatogah/jinen-v2-small.gguf](https://huggingface.co/togatogah/jinen-v2-small.gguf) / [jinen-v2-xsmall.gguf](https://huggingface.co/togatogah/jinen-v2-xsmall.gguf) | ニューラル変換モデル (GGUF、Qwen3ベース、CC-BY-SA-4.0) |
| [Miwa-Keita/nagamochi-v1-stage2-gguf](https://huggingface.co/Miwa-Keita/nagamochi-v1-stage2-gguf) | ニューラル変換モデル (GGUF、RWKV-7ベース、Apache-2.0。トークナイザはCC-BY-SA-4.0) |
| [ggml-org/llama.cpp](https://github.com/ggml-org/llama.cpp) | Zenzaiの推論バックエンド |
| [fcitx/fcitx5](https://github.com/fcitx/fcitx5) | インプットメソッドフレームワーク (Fcitx 5フロントエンド) |
| [ibus/ibus](https://github.com/ibus/ibus) | インプットメソッドフレームワーク (IBusフロントエンド) |

## ライセンス

[MIT License](./LICENSE)  

本プロジェクトは、[7ka-Hiira/hazkey](https://github.com/7ka-Hiira/hazkey) (MIT License) をベースにしています。  
Zenzaiモデルのライセンスは上記のモデル一覧を参照してください。  

パッケージには、静的にリンクされるSwiftパッケージや同梱のllama.cppランタイム、各種辞書データ等、  
サードパーティ製コンポーネントのライセンス表示を[ThirdPartyLicenses/](ThirdPartyLicenses)に同梱しています。  

インストール後は、`/usr/share/hazkey-community/ThirdPartyLicenses/`に配置されます。  
(動的にリンクされるQt 6 / Fcitx 5 / IBus / libprotobuf-lite / Vulkan等はパッケージ依存として供給されるため、同梱しません)  
