## 概要

このディレクトリは、ビルド時にコンバータ (AzooKeyKanaKanjiConverter) のチェックアウトへ当てるパッチと、その履歴を管理します。  
現役のパッチは0003の1つだけです。  
0001と0004〜0007はコンバータフォークの、0002はllama.cppフォークの通常のコミットへ移し、パッチファイルを廃止しました。  

## 現在のピン

| 依存 | リポジトリ・ブランチ | commit | 備考 |
|---|---|---|---|
| llama.cpp (サブモジュール`hazkey-server/llama.cpp`) | presire/llama.cpp、ブランチhazkey | e5fd9d0 | 2026-12に上流94c8dd33をマージ (297f5c1) し、VulkanのGPUのスリープ防止を実行時に切り替える変更を追加。共有ライブラリのsonameは.so.1 (`libllama.so.1`など) |
| コンバータ | presire/AzooKeyKanaKanjiConverter、ブランチhazkey | 5e126ad | 同梱の`llama.h`を再同期し、VulkanのGPUのスリープ防止の切替setGGMLVulkanKeepalive(device:seconds:)を追加。固定先は`hazkey-server/Package.resolved` |

- コンバータフォークの公開先は<https://github.com/presire/AzooKeyKanaKanjiConverter>です。  
- `hazkey-server/Package.swift`がこのURLのブランチhazkeyを直接解決します。ローカルの`/tmp`クローンはビルドにも解決にも不要です。  
- 常駐の非スピンCPU ggmlスレッドプールは、パッチではなくフォークのコミット (07eb1bc、71181e8、39854fe) と上流ad714feのマージで実装済みです。  
- コンバータはCPUコンテキストでだけプールを取得し、互換性のあるコンテキスト間で再利用し、コンテキストの破棄時に最後のリースを解放します。  

## パッチ一覧

| 番号 | ファイル | 状態 | 内容 | 移行先・理由 |
|---|---|---|---|---|
| 0001 | `0001-zenzai-pin-vulkan-icd.patch` | 廃止 | マルチGPU環境のSIGILLを緩和するため、ggml_backend_load_all()の前に単一のVulkan ICDを固定する (hazkey issue #29: <https://github.com/7ka-Hiira/hazkey/issues/29>) | コンバータフォークの723e43d。`ZenzContext.swift`内のpinVulkanICDIfNeeded()を、ZenzBackend.initializeIfNeeded()からllama_backend_init()の前に呼ぶ |
| 0002 | 記録なし | 廃止 (以前に廃止) | GGML_VULKAN_SHADER_MAX_PARALLEL環境変数への対応 | llama.cppフォークのコミット「hazkey: restore GGML_VULKAN_SHADER_MAX_PARALLEL env-var support」。パッチファイルはコミットc352b6fで削除 |
| 0003 | `0003-fix-standalone-unit-japanese-number.patch` | 現役 | 単独の数詞単位の読み (じゅう・ひゃく・せんなど) が、暗黙の「1」処理の前に拒否されず、parseTokens()に届くようにする。対象は`Sources/KanaKanjiConverterModule/DictionaryManagement/JapaneseNumber.swift` | ビルド時に適用する (後述)。対象ファイルが安定していてクリーンに適用でき、フォークへ折り込む必然性がまだないため残している |
| 0004 | `0004-zenzai-inference-timer.patch` | 廃止 | get_logitsの周囲に、環境変数でゲートされるZenzInferencePerfアキュムレータを追加する | 0001と同じ723e43d |
| 0005 | `0005-zenzai-llama-memory-api.patch` | 廃止 | 削除されたKVキャッシュAPIからllama.cppのllama_memory_\*APIへ移行し、ベンダリング済みヘッダ6件をリフレッシュする | 2つに分割。903cf04 (ヘッダ・modulemap部分) と5c2ad77 (`ZenzContext.swift`と`llama-mock.swift`の呼び出しサイト移行) |
| 0006 | `0006-zenzai-preserve-user-dictionary.patch` | 廃止 (2026-09-08) | review()が同じfixRequiredまたはwholeResult制約を2回受けたとき、ignoreMemoryAndUserDictionaryを有効にせず既存のギブアップ経路をたどり、.isFromUserDictionaryを含む候補を保持する (.isLearnedだけの候補は既存のリトライのまま) | コンバータフォークの2cef753。上流ad714fe (#357、accepted-prediction prefix constraint) が`zenzai.swift`のnormalizedZenzConstraint()の呼び出しサイトを変え、適用コンテキストが壊れたため廃止。cfebb64でad714feをマージする際に焼き込み済み |
| 0007 | `0007-jinen-qwen3-support.patch` | 廃止 | karukanのjinen-v2 GGUF (`togatogah/jinen-v2-small.gguf`、`jinen-v2-xsmall.gguf`、arch qwen3) をZenzai経路で動かす最小修正。general.architectureがqwen3のときだけ、NFKC正規化・BOS無効化・条件/右文脈/alignmentフィールドの抑止・NFKC空間での候補比較を有効にする。既存のzenz (GPT-2系) の前処理・BOS・条件トークンの動作は変えない | コンバータフォークの2cb1bad |

廃止したパッチの適用ブロックは、`hazkey-server/build_swift.cmake`と`.github/workflows/test.yml`から削除済みです。  
どのワークフローファイルも、0001・0004・0005・0006をもう参照していません。  

## フォークへ移した理由

- 0001・0004・0005は、上流が既に2度リファクタリングしていたコンバータのファイル (`ZenzContext.swift`、ベンダリング済みのllama.cppヘッダ) に触れていました。適用サイトの前提が壊れ、繰り返しのメンテナンスが必要になりました。  
- 0006は、2026-09-08に上流ad714feがnormalizedZenzConstraint()の呼び出しサイトをリファクタリングし、コンテキストが壊れたため移しました。  
- 移した修正はすべて、presire/AzooKeyKanaKanjiConverterのブランチhazkey上の通常のコミットです。`hazkey-server/Package.swift`が直接依存するので、ビルド時に適用するものは残っていません。  
- 0003だけは、対象ファイルが安定していてパッチが今もクリーンに適用できるため、ビルド時適用パッチとして残しています。フォークに同等の修正が入ったら0003を廃止し、このファイルへ記録します。  

### 主なフォークコミット

hazkey-converter-fork-update計画で、0001・0004・0005を上流93766c4の上へ通常のコミットとして移しました。  
次の表は概ね新しい順です。  

| commit | 題名 | 備考 |
|---|---|---|
| 2cb1bad | hazkey: support Qwen3 (jinen-v2) models in the Zenz conversion path | 0007の焼き込み |
| 2cef753 | hazkey: preserve explicitly registered user-dictionary candidates across constraint retries | 0006の焼き込み |
| cfebb64 | Merge commit 'ad714fe' into hazkey | 上流ad714fe (#357) の取り込み |
| 20dc65d | feat: add learning memory enumeration API | |
| 38ef2fa | hazkey: treat GGML integrated-GPU devices as GPU-capable in device selection | |
| 59b529b | hazkey: remove unconditional candidate dump from predictive input path | |
| 9064a9b | hazkey: propagate Zenzai device config through model construction | |
| 39854fe | hazkey: store CPU threadpool state safely | CPUスレッドプール |
| 71181e8 | hazkey: make CPU threadpool storage concurrency-safe | CPUスレッドプール |
| 07eb1bc | hazkey: reuse a non-spinning CPU ggml threadpool | CPUスレッドプール。ピン27d0baccのヘルパーを公開 |
| e4fba90 | hazkey: minimal compile fixes for llama.cpp pin 00842b94 | 2bd54a6の最小コンパイル修正 |
| 2bd54a6 | hazkey: refresh vendored llama.cpp headers to hazkey pin 00842b94 | ヘッダのリフレッシュ |
| 723e43d | hazkey: pin Vulkan ICD before backend init and add inference timing seam | 0001と0004 |
| 53128a2 | hazkey: port device config API for GPU/CPU selection | 新機能 (GPU/CPUデバイス選択)。廃止パッチの移植ではないが、同じブランチ上にあるため記載 |
| 5c2ad77 | hazkey: migrate to llama_memory_* API | 0005の呼び出しサイト移行 |
| 903cf04 | hazkey: refresh vendored llama.cpp headers to hazkey pin 9d4f2c3f5 | 0005のヘッダ・modulemap部分 |

## ビルド時の適用 (0003)

`hazkey-server/build_swift.cmake`は次の順に処理します。  

1. `swift package resolve --scratch-path=${CMAKE_CURRENT_BINARY_DIR}/swift-build`でコンバータのチェックアウトを用意します。失敗するとFATAL_ERRORで止まります。  
2. チェックアウト`${CMAKE_CURRENT_BINARY_DIR}/swift-build/checkouts/AzooKeyKanaKanjiConverter`へ0003を無条件に適用します。`JapaneseNumber.swift`はコアのKanaKanjiConverterModuleに含まれるので、HAZKEY_SERVER_ZENZAI_TRAITによるゲートはありません。  
3. 実際の`swift build`を実行します。  

適用の判定は次のとおりです (冪等でフェイルクローズ)。  

| 状況 | 動作 |
|---|---|
| `grep -q "hazkey-community patch"`が対象ファイルで成功する (アンカー文字列がある) | 適用済みとしてスキップ。パッチ適用済みのチェックアウトで再ビルドしても何も起きない |
| 上記以外で`git apply --check`が通る | `git apply`で適用 |
| `git apply --check`は失敗するが、`git apply --reverse --check`が通る (変更内容がすでに含まれている) | 適用済みとしてスキップ |
| 順方向にも逆方向にも適用できない (フォーク側の変更でパッチが古くなった場合など)、または対象ファイルが存在しない | FATAL_ERRORでビルドを中止。修正を欠いたサーバを配布しないため |

CIの`.github/workflows/test.yml`も同じ規則 (アンカーガード・逆適用検査・適用不能時の失敗) で適用します。  

- 通常の`swift package resolve` (スクラッチパスは指定しない) で、チェックアウト`.build/checkouts/AzooKeyKanaKanjiConverter`を作ります。  
- 0003を適用してから、`swift test --traits ZenzaiSupport`を実行します。  

`packaging/opensuse/make-swiftpm-vendor.sh`は同梱するチェックアウトから`.git`を除きますが、`git apply`はリポジトリが無くても動きます。  

## llama.cppの依存サーフェス

### CMakeの設定

`hazkey-server/CMakeLists.txt`は、llama.cppへ次の設定を渡します。  

- 共通: BUILD_SHARED_LIBS=ON、LLAMA_STANDALONE=OFF、GGML_NATIVE=OFF、GGML_BACKEND_DL=ON、GGML_CPU_ALL_VARIANTS=ON、GGML_CPU=ON、GGML_CUDA=OFF、GGML_HIP=OFF  
- GGML_VULKAN: optionで既定はON (CPU専用ビルドは-DGGML_VULKAN=OFF)  
- GGML_LTO=ON (Releaseビルドのみ)  
- インストールRPATH: $ORIGIN;$ORIGIN/.. (バックエンドのDSOは、主要なllama.cppライブラリの1つ下のディレクトリへインストールする)  

### 公開ヘッダ

C APIはヘッダのABIの境界でもあります。  
コンバータフォークは`Sources/llama.cpp/module.modulemap`を同梱し、次の7ヘッダを公開してllama・ggml・ggml-baseをリンクします。  

- `llama.h`、`ggml.h`、`ggml-alloc.h`、`ggml-backend.h`、`ggml-cpu.h`、`ggml-opt.h`、`gguf.h` (`gguf.h`はピン00842b94で新規追加)  
- `ggml-cpp.h`と`ggml-metal.h`も同梱しますが、modulemapには載せません。  

ヘッダの再同期の履歴は次のとおりです。  

| フォークcommit | llama.cppのピン | 内容 |
|---|---|---|
| 903cf04 | 9d4f2c3f5 | ヘッダとmodulemapをリフレッシュ |
| 2bd54a6 | 00842b94 | ヘッダをリフレッシュ (gguf.hを追加)。e4fba90で最小のコンパイル修正 |
| 07eb1bc | 27d0bacc | CPUスレッドプールのヘルパーを公開するために拡張 |
| b603d7f | 297f5c1 | 2026-12の再同期。上の7ヘッダに加え、`ggml-cpp.h`と`ggml-metal.h`も新しい版へそろえた (`module.modulemap`は変更なし) |
| 32a6501 | 28dad9a | `llama.h`に`llama_vulkan_set_keepalive`を追加 (GPUのスリープ防止。`ZenzContext.swift`のトップレベル関数`setGGMLVulkanKeepalive(device:seconds:)`が呼ぶ) |

注意点は次のとおりです。  

- llama_context_paramsは値渡しです。ヘッダを再同期しないと、構造体の並びの変更 (このときはdefrag_tholdの削除) が、警告もエラーも無いまま別の値を渡します。互換性はCMakeのコンパイルが通っただけでは判断できません。  
- ヘッダのリフレッシュは今はパッチではなくフォークのコミットです。llama.cppを更新するときは、フォークの同梱ヘッダを直接更新します (更新手順を参照)。  
- モデルフォーマットの軸は独立していますが、更新の判断とは結合しています。インストールされる`zenzai.gguf`は、そのライブラリでロードできる必要があります。  

### Zenzaiが使うAPI

- llama_backend_init、ggml_backend_load_all、llama_model_load\*、llama_init_from_model、llama_get_memory  
- llama_memory_seq_pos_max、llama_memory_seq_rm、llama_memory_seq_cp  
- llama_batch_init、llama_batch_add、llama_batch_free  
- llama_decode、llama_get_logits、llama_n_ctx、llama_vocab_n_tokens  

llama_memory_\*ファミリは歴史的に変更が激しいので、更新時はセマンティクスとシグネチャを最初に確認します。  

### Vulkanビルドの前提 (SPIRV-Headers)

- 上流の`ggml/src/ggml-vulkan/CMakeLists.txt`がfind_package(SPIRV-Headers CONFIG REQUIRED)を実行します。  
- ggml-vulkanターゲットは、見つけたパッケージのインクルードディレクトリをコンパイラへ伝播しません。ローカルに用意したSPIRV-Headersのプレフィックスを、CMakeとコンパイラの両方へ渡す必要があります。  

2026-09-01の同期で使った手順です (sudoなし、すべて`/tmp/opencode`配下)。  

```
git clone --depth 1 https://github.com/KhronosGroup/SPIRV-Headers.git /tmp/opencode/spirv-headers-src
cmake -S /tmp/opencode/spirv-headers-src -B /tmp/opencode/spirv-headers-build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/tmp/opencode/spirv-headers-prefix && cmake --build /tmp/opencode/spirv-headers-build -j$(nproc) && cmake --install /tmp/opencode/spirv-headers-build
```

- 2つ目のコマンドで、プレフィックスに`share/cmake/SPIRV-Headers/SPIRV-HeadersConfig.cmake`と`include/spirv/unified1/spirv.hpp`がインストールされます。  
- hazkeyのビルドは、次の3つを指定してconfigureします。  
  - VULKAN_SDK=/tmp/opencode/spirv-headers-prefix  
  - SPIRV-Headers_DIR=/tmp/opencode/spirv-headers-prefix/share/cmake/SPIRV-Headers (変数名にハイフンが含まれるので、`env 'SPIRV-Headers_DIR=...' cmake ...`のように渡す)  
  - CXXFLAGS=-I/tmp/opencode/spirv-headers-prefix/include (CMAKE_CXX_FLAGSに入る。無いと`ggml-vulkan.cpp`が`spirv/unified1/spirv.hpp`を見つけられず失敗する)  
- ディストリビューションのspirv-headers-develパッケージが`spirv/unified1/spirv.hpp`をコンパイラの既定のインクルードパスへ置くようになれば、ローカルのプレフィックスとCXXFLAGSは不要になります。  

## 更新手順

フォークへ移した後の更新は、presire/llama.cppフォークと同じ運用に従います。  

1. 上流azooKey/AzooKeyKanaKanjiConverterの変更を取り込みます。  
   - ローカルクローンで、フォークのブランチhazkeyへ`git merge azooKey/main` (または同等の上流リモート) を実行します。  
   - `ZenzContext.swift`、`ConvertRequestOptions.swift`、`llama-mock.swift`、`Sources/llama.cpp/*`で競合したときも、rebaseやforce-pushはせず、マージコミットの中で解消します。`hazkey-server/Package.resolved`が固定したrevisionを失わないためです。  
2. `hazkey-server/llama.cpp` (サブモジュール) を新しいピンへ更新したら、フォークの同梱ヘッダを再同期します。  
   - 新しいピンから、7つの公開ヘッダ (`Sources/llama.cpp/llama.h`など) と`ggml-cpp.h`・`ggml-metal.h`、`module.modulemap`をリフレッシュします。過去の再同期 (上の履歴の表) を踏襲し、新しいコミットを追加します。コミット題名はhazkey:で始めます。  
   - 再同期の後は、同梱ヘッダと新しいピンのヘッダを`diff`で比べ、差分が無いことを確かめます。  
   - llama.cppの版が上がってsonameが変わったら (2026-12の297f5c1で.so.0から.so.1)、`.github/workflows/build.yml`のRPMの自己依存の検査 (`for _soname in ...`) と`hazkey-server/CMakeLists.txt`のコメントを合わせます。展開したパッケージのSONAME・NEEDED・シンボリックリンクの連鎖も確かめます。  
   - ggml-vulkanがfind_package(SPIRV-Headers)を要求するピン (27d0baccなど) では、configureの前に、前節の手順でローカルのSPIRV-Headersプレフィックスとビルド時の環境を用意します。  
3. 0003を、新しいフォークtipに対して再検証します。`hazkey-server/build_swift.cmake`の冪等性チェックは、`JapaneseNumber.swift`内の汎用文字列hazkey-community patchに頼っているので、信頼する前に確かめます。  
   - 廃止したパッチ (0001・0004・0005・0006・0007) は、フォークのコミットとして存在します。それらの対象ファイルに触れる上流マージでは、パッチの再検証ではなく、焼き込み済みの挙動がコンパイルでき動作することを確認します。  
4. 次の確認を再実行します。  
   - フォーク側のtraited (`swift build --traits Zenzai`) とuntraited (`swift build`) のコンパイル  
   - hazkey-serverの全スイート (`swift test --traits ZenzaiSupport`)  
   - 実モデルのオプトイン試験 (ZenzaiAlignmentCharacterizationTests、ZenzaiRichLogitsReuseParityTests、ZenzaiRichLogitsReuseVulkanParityTests)  
   - 実環境のチェックアウトへは、直接変更を適用しません。  
5. フォークのブランチhazkeyの更新は、すべて<https://github.com/presire/AzooKeyKanaKanjiConverter>へプッシュします。`hazkey-server/Package.swift`の依存を変えたときは、結果のtip SHAも記録します。  

### 受け入れゲート

この依存に触れる更新では、llama.cpp更新手順の従来の受け入れゲートが、すべて引き続き適用されます。  

| ゲート | 条件 |
|---|---|
| OutputParityスイート | パスする |
| 実モデル | 上記のオプトイン試験が、実モデルでパスする |
| マルチICDのSIGILLリグレッション | ICDが2つ以上インストールされた状態で、issue #29の起動時リグレッションが起きない。現在の主対策は`hazkey-server/Sources/hazkey-server/backendProbe.swift`の隔離バックエンドプローブで、RealServerBackendFallbackTestsが検証する。pinVulkanICDIfNeeded() (フォークコミット723e43d) は主対策ではない |
| CPUフォールバック | GGML_VULKAN=OFFのビルドがパスする |
| サブモジュールポインタ・依存ピン | 記録したサブモジュールポインタとコンバータフォークのtip SHAが、レビュー済みの意図したrevisionで、作業ツリーがクリーンである |
