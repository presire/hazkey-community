> Hazkey Communityの設定・環境のリファレンスです。  

# 設定・環境のリファレンス

Hazkey Communityが使用するファイルの場所と、サーバ起動時に効果がある環境変数を記載します。  

<br>

## ファイルの場所 (XDGベースディレクトリ準拠)

| 用途 | パス |
|:---|:---|
| **設定本体** | `$XDG_CONFIG_HOME/hazkey-community/config.json`<br>(デフォルト：`~/.config/hazkey-community/config.json`) |
| **環境変数ファイル** | `$XDG_CONFIG_HOME/hazkey-community/env`<br>(デフォルト：`~/.config/hazkey-community/env`) |
| **ユーザ辞書** | `$XDG_CONFIG_HOME/hazkey-community/user_dictionary.tsv` |
| **ニューラル変換モデル** | `$XDG_DATA_HOME/hazkey-community/zenzai/`<br>(デフォルト：`~/.local/share/hazkey-community/zenzai/`) |
| **学習データ (入力履歴)** | `$XDG_STATE_HOME/hazkey-community/`配下<br>(デフォルト：`~/.local/state/hazkey-community/`) |
| **Nagamochiの訂正履歴** | 学習データ (入力履歴) と同じディレクトリの`nagamochi-history-v2/`<br>(通常は、`~/.local/state/hazkey-community/memory/nagamochi-history-v2/`) |
| **サーバソケット** | `$XDG_RUNTIME_DIR/hazkey-community-server.<uid>.sock` |

<br>

## 環境変数ファイル (~/.config/hazkey-community/env)

hazkey-community-serverの起動時、ラッパースクリプトがこのファイルを読み込んでサーバプロセスに引き継ぎます。  
<ins>1行1変数の`KEY=value`形式 (`export`不要)</ins>  

このファイルはシェルスクリプトとして実行せず、データとして読み込みます。  
読み込んだ変数はラッパースクリプト自身のシェルには代入せず、サーバプロセスの環境にのみ設定します。  

そのため、シェルの特殊変数 (`RANDOM`、`OPTIND`等) と同じ名前を指定しても、ラッパースクリプトの動作は変わりません。  

- 空行と、`#`で始まる行は無視します。  
  値の後ろには、空白を挟んで`#`で始まるコメントを記述できます。  
  
  空白を挟まない`#`は値の一部です。(例: `KEY=abc#def`の値は`abc#def`)  
- 引用符なしの値と`"..."`で囲んだ値は、`$NAME`と`${NAME}`を展開します。  
  (例: `$HOME/.cache/...`)  
  
  このファイルの前の行で設定した変数も展開できます。  
  引用符なしの値の先頭の`~/`は、`$HOME`に展開します。  
- `'...'`で囲んだ値は展開せず、`$`、`` ` ``、`\`も含めて文字通りに使用します。  
  空白を含む値は、`"..."`または`'...'`で囲みます。  
- 引用符なしの値と`"..."`で囲んだ値で、コマンド置換 (`$(...)`、`` `...` ``)、`${NAME:-x}`等の展開、  
  バックスラッシュを含む行は、警告を出して読み飛ばします。  
- 同じ変数を複数回設定した場合は、最後の行の値を使用します。  
- `LD_PRELOAD`等の`LD_*`とGLIBCがsetuidコマンドで取り除く変数は、設定できません。  
  (`GCONV_PATH`、`GLIBC_TUNABLES`、`TMPDIR`等)

ファイルが存在しない場合は何も行われません。  

<br>

| 変数名 | 用途 | 設定値 |
|:---|:---|:---|
| **`VK_DRIVER_FILES`** | 使用するVulkan ICDの明示指定<br>(設定するとhazkey-community-serverはバックエンド安全確認プローブを省略してこの指定をそのまま使用する。<br>マルチGPU環境のSIGILL回避にもなる) | ICDのJSONパス<br>(例: `/usr/share/vulkan/icd.d/nvidia_icd.json`)<br><br>実在名は、`ls /usr/share/vulkan/icd.d/`コマンドで確認 |
| **`VK_ICD_FILENAMES`** | 同上 (Vulkan loader向けの別名)<br>`VK_DRIVER_FILES`と同じ値を指定する | 同上 |
| **`HAZKEY_ZENZAI_CPU_THREADS`** | ニューラル変換 CPU推論のスレッド数<br>(GPU / iGPUで推論するときは、この指定に関わらず1スレッドで動作する) | `1`〜`8`<br>未設定・無効値時はデフォルト動作 |
| **`HAZKEY_ZENZAI_DEADLINE_MS`** | ニューラル変換 CPU推論1回の上限時間 (ミリ秒) | `0`〜`2000`<br>`0`は期限なし<br><br>超過時はニューラル変換なしにフォールバック |
| **`GOMP_SPINCOUNT`** | ニューラル変換のCPU推論で、待機中のスレッドが眠る前に空回りする回数 (上級者向け)<br>他の処理でCPUが混んでいる時に変換が止まるのを防ぐ。 | `0`以上の整数<br>未設定時は`100`<br>`OMP_WAIT_POLICY`か`OMP_WAIT_POLICY_ALL`を設定した場合は、この既定値を渡さない |
| **`HAZKEY_ZENZAI_MODEL`** | ニューラル変換モデルファイル (`zenzai.gguf`) の明示指定 (上級者向け) | 実在する通常ファイルのパス |
| **`HAZKEY_DICTIONARY`** | 辞書ディレクトリの明示指定 (上級者向け) | 実在するディレクトリのパス |
| **`HAZKEY_ADDRESS_DICTIONARY`** | 住所辞書 (`AddressDictionary`) ディレクトリの明示指定 (上級者向け)<br>設定するとその値のみを用いて、実在するディレクトリでなければ住所辞書を無効にする (システム配備へは切り替えない)<br>未設定時は、`/usr/share/hazkey-community/AddressDictionary`を使用 | ディレクトリのパス |
| **`HAZKEY_ENGINEERING_DICTIONARY`** | 工学用語辞書 (`EngineeringDictionary`) ディレクトリの明示指定 (上級者向け)<br>`HAZKEY_ADDRESS_DICTIONARY`と同じ規則<br>未設定時は、`/usr/share/hazkey-community/EngineeringDictionary`を使用 | ディレクトリのパス |
| **`HAZKEY_POSTAL_CODE_DICTIONARY`** | 郵便番号辞書 (`postal_codes.tsv`) ファイルの明示指定 (上級者向け)<br>設定するとその値のみを用いて、読み込めなければ郵便番号変換は住所を表示しない<br>(システム配備へは切り替えない)<br><br>未設定時は、`/usr/share/hazkey-community/PostalCode/postal_codes.tsv`を使用 | ファイルのパス |
| **`HAZKEY_SYMBOL_DICTIONARY`** | 補助記号辞書 (`symbol_dictionary.tsv`) ファイルの明示指定 (上級者向け)<br>設定するとその値のみを用いて、読み込めなければ記号変換は補助記号辞書の記号を表示しない<br>(システム配備へは切り替えない。変換エンジンの記号候補の繰り上げは動作する)<br><br>未設定時は、`/usr/share/hazkey-community/SymbolDictionary/symbol_dictionary.tsv`を使用 | ファイルのパス |
| **`HAZKEY_ROMAN_NAMES`** | ローマ字の名前の変換の名前の一覧 (`names.tsv`) ファイルの明示指定 (上級者向け)<br>設定するとその値のみを用いて、読み込めなければ一覧の名前は変換しない<br>(システム配備へは切り替えない)<br><br>未設定時は、`/usr/share/hazkey-community/NameDictionary/names.tsv`を使用 | ファイルのパス |
| **`GGML_BACKEND_DIR`** | llama.cppバックエンド (`.so`) の探索ディレクトリ (上級者向け) | ディレクトリのパス (末尾`/`は自動補完) |
| **`HAZKEY_PERF_EVIDENCE`** | 変換の所要時間の計測の記録 (1要求1行のJSON) の出力先<br>詳細は、[ニューラル変換のドキュメント](./neural-conversion.md#変換時間に占めるニューラル推論の割合)を参照 (上級者向け) | ファイルのパス<br>未設定時は記録しない。<br><br>自分が所有する通常ファイル (存在しなければ新規作成される)<br>パーミッションは0600<br>シンボリックリンク、他のユーザが所有するファイル、ハードリンクは拒否され無効<br><br>書き込みに失敗した場合は、サーバを再起動するまで記録を停止 (変換は継続) |

<br>

**設定例**:  

```sh
mkdir -p ~/.config/hazkey-community
cat > ~/.config/hazkey-community/env <<'EOF'

# NVIDIA GPUのみに固定する例
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/nvidia_icd.json
VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/nvidia_icd.json
HAZKEY_ZENZAI_CPU_THREADS=4
HAZKEY_ZENZAI_DEADLINE_MS=0
EOF

# 次回サーバ起動時に反映 (即時反映したい場合はサーバを終了)
pkill -u $USER -f '^([^ ]*/)?hazkey-community-server( |$)'
```

<br>

> [!NOTE]
> Systemdのドロップイン (`fcitx5.service.d/*.conf`の`Environment=`) でも環境変数は設定できますが、  
> ラッパースクリプトがenvファイルを読み込んでからサーバを起動するため、  
> 両方に同じ変数を指定した場合は**`~/.config/hazkey-community/env`側が優先**されます。  
> 
> そのため、混在させずにどちらか一方を使用してください。  
