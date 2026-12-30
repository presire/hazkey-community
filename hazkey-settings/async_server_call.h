/**
 * @file async_server_call.h
 * @brief サーバRPCをGUIスレッド外で実行する共通ヘルパーの宣言
 *
 * ServerConnectorのRPCは接続再試行 (サーバ起動を含め最大約2秒)、読み込みタイムアウト (10秒)、
 * モデル再読み込み (120秒) の間、呼び出しスレッドをブロックする
 * そのためGUIスレッドから直接呼び出すと、サーバが応答しない間は画面が再描画されなくなる
 *
 * runServerCallAsync()は呼び出しを作業スレッドへ移し、UIスレッドではQEventLoopを実行して再描画を保ったまま完了を待機する
 * 呼び出し側からは従来どおり同期的な関数に見える
 */

#ifndef ASYNC_SERVER_CALL_H
#define ASYNC_SERVER_CALL_H

#include <QString>
#include <exception>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>

class QWidget;

/**
 * @enum ServerCallStatus
 * @brief runServerCallAsync()の実行結果の種別
 *
 * Abortedの場合、結果は無効で、呼び出し側は破棄済みの状態に触れてはならない
 */
enum class ServerCallStatus {
    Completed,  ///< 作業スレッドが終了し、結果 (または例外) が有効である
    Busy,       ///< 別のサーバ呼び出しが実行中のため、何も実行しなかった
    Aborted,    ///< アプリケーション終了中のため中断した
};

/**
 * @struct ServerCallResult
 * @brief runServerCallAsync()の戻り値
 *
 * @tparam T 呼び出しの戻り値型
 *
 * statusがCompletedの場合のみvalueを持つ
 */
template <typename T>
struct ServerCallResult {
    ServerCallStatus status = ServerCallStatus::Aborted;  ///< 実行結果の種別
    std::optional<T> value;                               ///< statusがCompletedの場合の呼び出しの戻り値

    /** @brief 呼び出しが完了し、valueが有効であるか */
    bool completed() const { return status == ServerCallStatus::Completed; }
    /** @brief アプリケーション終了中に中断されたか */
    bool aborted() const { return status == ServerCallStatus::Aborted; }
};

/**
 * @brief 待機ダイアログを表示するまでの既定の猶予 (ミリ秒)
 *
 * 短いRPCでダイアログがちらつくのを避ける
 */
constexpr int kServerCallDialogDelayMs = 400;

/**
 * @brief 作業スレッドでworkを実行し、完了までGUIスレッドのイベントループを実行して待機する
 *
 * @details 型に依存しない実体
 *          通常は直接ではなく、runServerCallAsync()から呼び出す
 *
 *          保証:
 *          - イベントループのexec()は、猶予中と待機ダイアログの表示中の最大2回のみ
 *            QCoreApplication::exit()後のexec()はキュー済みの完了通知を配送せず即座に戻るため、完了を待機する再実行のループにはしない
 *          - 戻る前に必ず作業スレッドをwait()する
 *            workがキャプチャしたGUI側の状態 (this、スタック上の結果領域等) は、作業スレッドの終了後にのみ破棄される
 *          - 実行中に別の呼び出しが来た場合はBusyを返し、何も実行しない (再入防止)
 *          - アプリケーション終了中はAbortedを返す
 *
 *          待機ダイアログ (ウィンドウモーダル、キャンセル不可) はdialogDelayMs経過後にのみ表示する
 *
 * @param parent 待機ダイアログの親 (nullptr可)
 * @param label 待機ダイアログに表示する (翻訳済みの) 文言
 * @param work 作業スレッドで実行する関数
 *             例外を投げてはならない (runServerCallAsync()が捕捉する)
 * @param dialogDelayMs 待機ダイアログを表示するまでの猶予 (ミリ秒)
 * @return 実行結果の種別
 */
ServerCallStatus runBlockingOnWorker(QWidget* parent, const QString& label,
                                     const std::function<void()>& work,
                                     int dialogDelayMs);

/**
 * @brief runBlockingOnWorker()の実行中かを返す
 *
 * GUIスレッドから呼び出すこと
 */
bool isServerCallInFlight();

/**
 * @brief サーバ呼び出しfnを作業スレッドで実行し、結果を同期的に返す
 *
 * @details fnが例外を投げた場合は作業スレッドで捕捉してGUIスレッドへ運び、statusがCompletedの場合は呼び出し元で再送出する
 *          従来GUIスレッドで直接呼び出していた場合と同じtry/catchをそのまま使用できる
 *          AbortedまたはBusyの場合は例外を再送出しない
 *
 *          fnは作業スレッドで実行されるため、GUIウィジェットに触れてはならない
 *          共有状態 (currentConfig_等) は、必要な場合はコピーをキャプチャすること
 *
 * @tparam Fn 引数なしで呼び出し可能なオブジェクト
 *            戻り値はvoid以外
 * @param parent 待機ダイアログの親 (nullptr可)
 * @param label 待機ダイアログに表示する (翻訳済みの) 文言
 * @param fn 作業スレッドで実行する呼び出し
 * @param dialogDelayMs 待機ダイアログを表示するまでの猶予 (ミリ秒)
 * @return 実行結果
 *         Completedの場合のみvalueを持つ
 */
template <typename Fn>
auto runServerCallAsync(QWidget* parent, const QString& label, Fn&& fn,
                        int dialogDelayMs = kServerCallDialogDelayMs)
    -> ServerCallResult<std::invoke_result_t<Fn&>> {
    using T = std::invoke_result_t<Fn&>;
    static_assert(!std::is_void_v<T>,
                  "runServerCallAsync: fn must return a value (return true for void calls)");

    ServerCallResult<T> result;
    std::exception_ptr error;
    // 作業スレッドが書き込み、runBlockingOnWorker()がwait()で終了を確認した後にのみ読む
    const std::function<void()> work = [&fn, &result, &error]() {
        try {
            result.value.emplace(fn());
        } catch (...) {
            error = std::current_exception();
        }
    };

    result.status = runBlockingOnWorker(parent, label, work, dialogDelayMs);
    if (result.status != ServerCallStatus::Completed) {
        result.value.reset();
        return result;
    }
    if (error) {
        std::rethrow_exception(error);
    }
    return result;
}

#endif  // ASYNC_SERVER_CALL_H
