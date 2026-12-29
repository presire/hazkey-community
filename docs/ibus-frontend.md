> Hazkey CommunityのIBusフロントエンド (ibus-hazkey-community) の詳細ドキュメントです。  

# IBusフロントエンド

Fcitx 5と同じhazkey-community-serverを利用するIBusフロントエンド (ibus-hazkey-community) です。  
GitHub Releasesのibus-hazkey-communityパッケージ (DEB / RPM) で導入するのが手軽です。  

([READMEクイックスタート](../README.md#クイックスタート-github-releasesからインストール)参照)  

ソースコードからビルドする場合は、CMakeで`-DENABLE_IBUS=ON`オプションを指定します。  
(デフォルトは**OFF**、**pkg-config ibus-1.0**が必要)  

```sh
cmake -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=/usr \
      -DENABLE_IBUS=ON \
      ..
ninja -j $(nproc)
sudo ninja install
```

インストール後はibus-daemonを再起動して、ibus list-engineに**Hazkey Community**が表示されることを確認してください。  

エンジンは、`${CMAKE_INSTALL_LIBEXECDIR}/ibus-hazkey-community/ibus-engine-hazkey-community`、  
component XMLは、`${CMAKE_INSTALL_DATADIR}/ibus/component/ibus-hazkey-community.xml`に配置されます。  

トランスポートはFcitx 5版と共通 (`hazkey-frontend-common/`) で、候補リフレッシュの間引きポリシーも共通です。  
(`hazkey-frontend-common/candidate_refresh_coalescer.h - hazkey::frontend::CandidateRefreshCoalescer`、先頭は即時実行し、後続は最初の保留から30[ms]後に1回へまとめるスロットリング)  

IBus版も連続キー入力時の表示専用リフレッシュを同じポリシーで間引き、タイマのみワーカースレッドの期限付きタスク (`hazkey::frontend::SerialTaskExecutor`) で駆動します。  

> スロットリングとは、連続して発生するイベントの実行頻度を一定以下に抑える (間引く) 手法のことです。  
> イベントが続いている間も一定間隔で実行するため、キーを長押ししている間も表示が更新され続けます。  
>  
> 連続キー入力中に候補表示の更新要求が連発しても、先頭の1件はすぐ反映し、後続の要求は最新の内容で1回にまとめることにより、  
> 入力応答性を落とさず描画負荷だけを抑えています。  
> 間引いている間も、入力した文字はプリエディットへすぐ表示します。  
> 
> `[BackSpace]`と`[Delete]`による削除も同じ扱いです。
> 押下し続けている間は、数文字分がまとめて消えて見える場合があります。  

## IBusフロントエンドの既知の制約

- **Fcitx 5とIBusの同時有効化による入力に対応しています。**  
  hazkey-community-serverは、接続ごとに独立した入力セッション (`hazkey-server/Sources/hazkey-server/state.swift - HazkeyServerState`) を持ち、  
  変換エンジン・ユーザ辞書・学習メモリ・Zenzaiモデルは全接続で共有します。  
  (`hazkey-server/Sources/hazkey-server/state.swift - HazkeySharedResources`)  
  
  接続を奪い合いません。  
- **hazkey-community-settingsを起動しても、IME側の入力接続は切断されません。**  
- **同時接続の上限は8です**  
  (`hazkey-server/Sources/hazkey-server/socketManager.swift - SocketManager.maxClientCount`)  
  超過した新規接続は、accept直後にサーバが閉じ、既存セッションは保護されます。  
- **停滞したクライアントが他方を巻き込みません。**  
  ソケットI/Oは期限付きpollで待機 (デフォルト：10秒) するため、  
  (`hazkey-server/Sources/hazkey-server/socketUtils.swift - readData(from:count:timeoutMs:)` / `writeData(to:data:timeoutMs:)`)、  
  応答を返さない/読み取らないクライアントは`hazkey-server/Sources/hazkey-server/socketUtils.swift - SocketError.ioTimeout`で切断され、  
  他のクライアントの処理が再開します。  
- **hazkey-community-settingsで設定を変更しても、他方の入力中テキストは失われません。**  
  設定変更時の再初期化は要求元の接続だけが自分の組成をリセットし、他の接続は組成を保持します。  
  入力テーブルは名前ごとにレジストリへ追加登録されるため (`InputStyleManager.registerInputStyle`)、  
  変更前に挿入済みの要素は旧テーブル名のまま解決できます。  
  
  残差:  
  組成の途中で設定を変更した場合、変更前に入力したキーは旧マッピング、変更後のキーは新マッピングになります。(同一組成内での混在)  
- **残差リスク**:  
  サーバは単一スレッドでリクエストを直列処理するため、片方のZenzai推論中はもう片方の同期RPC応答が遅延し得ます。  
  (クライアントのread timeoutは最大10秒以内、機能的な破綻はありません)  
- **Fcitx 5版の主要な入力操作は、IBus版も対応しています。**  
  ライブ変換トグル、文節境界調整 (`[Shift] + [Left]` / `[Shift] + [Right]`)、候補の固定 / 解除、学習データの個別削除、Zenzaiトグル、  
  `[F6]`〜`[F10]`と`[Ctrl] + [U]` / `[Ctrl] + [I]` / `[Ctrl] + [O]` / `[Ctrl] + [P]` / `[Ctrl] + [T]`の直接変換、  
  `[Ctrl] + [H]` / `[Ctrl] + [BackSpace]`での削除 (入力中と候補の選択中は`[BackSpace]`と同じ動作)、  
  `[Alt]` +数字での候補選択、生ひらがな+カーソル位置の補助表示 (FcitxのAuxUp / AuxDown) を含みます。  
  カナ種切替 (デフォルト：`[無変換]`キー) もFcitx 5版と同様に動作し、組成中または候補の選択中に押下するたび、  
  入力中の文字列全体を`[全角カタカナ]`→`[半角カタカナ]`→`[ひらがな]`の順に変換します。  
  
  (詳細は、[コミュニティ版の主な機能](./features.md#カナ種切替)を参照すること)  
  
  カナ種切替を別のキーへ割り当てた場合や無効にした場合も、`[無変換]`キーは組成中と候補の選択中に消費され、アプリケーションへは渡りません。  
  (未入力時は従来どおりアプリケーションへ渡ります)  
  
  全角の直接入力 (デフォルト：`[Shift] + [無変換]`キー) もFcitx 5版と同様に動作し、  
  未入力時・組成中・候補の選択中に押下すると、英数字・記号を全角で入力する状態へ切り替えられます。  
  `[Shift]`キーを単独で押下した時と同じく、全体を確定した時や入力を取り消した時は、かなに戻ります。  
  
  (詳細は、[コミュニティ版の主な機能](./features.md#全角の直接入力)を参照すること)  
  
  確定取消 (デフォルト：`[Ctrl] + [Alt] + [U]`) にも対応しており、`[Enter]`または候補選択による直前の全確定1回分を`delete_surrounding_text`で取り消して、  
  学習せずに確定前の入力状態へ復元します。  
  
  ただし、ターミナルやChromium系ブラウザ (Edge・Vivaldi等) では使用できません。  
  これらのアプリケーションはIBusへ周辺テキストを渡さず (ログに`has no capability of surrounding-text feature`と記録されます)、  
  `delete_surrounding_text`による削除も処理しないため、確定した文字列を照合・削除できないからです。  
  (詳細は、[コミュニティ版の主な機能](./features.md#確定取消)を参照すること)  
  
  IBusフロントエンド固有の安全動作として、確定直後の周辺テキスト通知が未着の場合は最大50[ms]待機して照合し、  
  削除送出の直前にもメインループ上で最新の周辺テキスト・フォーカス境界・ケーパビリティを再照合します。  
  非BMP文字を含む場合や、待機中・RPC応答待ち中にカーソル移動 (元位置復帰を含む) やフォーカス移動が起きた場合は削除・復元表示・再確定を行いません。  
  周辺テキスト非対応・不一致・タイムアウト時は何も削除せず、キーをそのままアプリケーションへ転送します。  
  また、入力欄へフォーカスを移した後の最初の入力では、周辺テキストを最大50[ms]待つことがあります。  
- **パネルの入力モード表示 (IBusProperty) に対応しています。**  
  パネルに「あ」 (通常入力) /「A」 (半角の直接入力) /「Ａ」 (全角の直接入力) と、Zenzaiの状態を表示します。  
  言語バーの「あ/ A」をクリックすると、直接入力をトグルできます。  
  ([Shift]キー単体押下と同じRPC経路を利用)  
- **Zenzaiのトグル (ホットキー/パネルのプロパティ) とライブ変換トグル (ホットキー) は、補助テキストに一時的なヒントを約1秒表示します。**  
  IBusにはGNOME Shellを含む全パネルが描画する一時ポップアップAPIが無い ([ibus-rime](https://github.com/rime/ibus-rime)の`status_hint.c`と同じく  
  補助テキストの一時表示で代替。  
  IBus 1.5.33以降の`ibus_engine_send_message()`は、UnstableでGNOME Shell非対応のため採用していません)  
- **候補リストに数字ラベル (1〜9, 0) と縦向き表示を設定しています。**  
- **未確定のまま別の入力欄やウィンドウへ移ると、表示中の文字列を元の入力欄に確定します。**  
  同じ入力欄の中をクリックした場合や、別のインプットメソッドへ切り替えた場合も同様です。  
  この確定は、IBusまたはアプリケーションが行うため、学習と確定取消の対象にはなりません。  
  
  次の場合は、未確定の文字列が残らずに消えます。(IBusフロントエンド側では対処できません)  
  - GNOMEのWaylandセッションで、別のウィンドウへ切り替えた場合  
    ([GNOME側の不具合](https://gitlab.gnome.org/GNOME/mutter/-/issues/4293))  
  - Qt 6のアプリケーションで、別のウィンドウへ切り替えた場合  
- **クライアントのcapability (`set_capabilities`) を反映します。**  
  surrounding text非対応のクライアントでは、surrounding textの取得・送信を行いません。  
  capabilityを申告しないクライアントでは従来どおり動作します。  
- **IBusに固有の未対応項目 (見送り)**:  
  - Fcitx 5版の[Tabキーで選択]表示可否設定 (`showTabToSelect`) に相当するIBus側の設定経路はありません。  
    Fcitx 5版のデフォルト値は[表示]であり、IBusは組成中に常時表示するため実質同挙動です。  
- **RPCは非同期化されており、`process_key_event`はサーバ応答でブロックしません。**  
  IBus側の入力状態機械 (`hazkey::ibus::HazkeyState`) は専用ワーカースレッドで逐次実行され、  
  preedit・候補リスト・IBusProperty・補助テキストの更新はGLibメインループへ配送されて適用されます。  
  
  サーバが遅い間もキー入力処理は即座に戻り、応答到着後に表示へ反映されます。  
  既存のread timeout (最大10秒)・response上限2[MB]・再接続・read-throughキャッシュ無効化・RPC順序は維持しています。  
  
  応答到着前に次のキーが入力された場合、consume / forwardの判定は直前の確定済み状態に基づくため、稀にサーバレイテンシ分だけ順序がずれることがあります。  
  (未処理と判明したキーは、`ibus_engine_forward_key_event`でアプリへ転送されるため、キーが失われることはありません)  
  
  なお、Fcitx 5フロントエンドは従来どおり同期のままです。  
