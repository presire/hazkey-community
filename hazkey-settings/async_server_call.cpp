/**
 * @file async_server_call.cpp
 * @brief サーバRPCをGUIスレッド外で実行する共通ヘルパーの実装
 */

#include "async_server_call.h"
#include <QApplication>
#include <QCoreApplication>
#include <QEventLoop>
#include <QProgressDialog>
#include <QScopedValueRollback>
#include <QThread>
#include <QTimer>
#include <QWidget>

namespace {

bool inFlight = false;  ///< runBlockingOnWorker()の実行中か (GUIスレッドからのみ参照するため、排他は不要)

/**
 * @class DeferredWaitCursor
 * @brief 待機中の砂時計カーソルを、設定した場合に限り確実に元へ戻すRAII
 *
 * 待機ダイアログと同じ猶予の後で設定するため、設定済みかどうかを保持する
 */
class DeferredWaitCursor {
   public:
    /** @brief 砂時計カーソルが未設定の状態で作成する */
    DeferredWaitCursor() = default;
    /** @brief コピーを禁止する */
    DeferredWaitCursor(const DeferredWaitCursor&) = delete;
    /** @brief コピー代入を禁止する */
    DeferredWaitCursor& operator=(const DeferredWaitCursor&) = delete;
    /** @brief 設定済みなら砂時計カーソルを元へ戻す */
    ~DeferredWaitCursor() { release(); }

    /** @brief 未設定なら砂時計カーソルを設定する */
    void acquire() {
        if (acquired_) return;
        QApplication::setOverrideCursor(Qt::WaitCursor);
        acquired_ = true;
    }

    /** @brief 設定済みなら砂時計カーソルを元へ戻す */
    void release() {
        if (!acquired_) return;
        QApplication::restoreOverrideCursor();
        acquired_ = false;
    }

   private:
    bool acquired_ = false;  ///< 砂時計カーソルを設定済みか
};

}  // namespace

bool isServerCallInFlight() { return inFlight; }

/**
 * @brief 作業スレッドでworkを実行し、完了までGUIスレッドのイベントループを実行して待機する
 *
 * 引数と戻り値の詳細はヘッダの宣言に記載している
 */
ServerCallStatus runBlockingOnWorker(QWidget* parent, const QString& label,
                                     const std::function<void()>& work,
                                     int dialogDelayMs) {
    if (inFlight) {
        return ServerCallStatus::Busy;
    }
    if (QCoreApplication::closingDown()) {
        return ServerCallStatus::Aborted;
    }
    QScopedValueRollback<bool> inFlightGuard(inFlight, true);

    // QProgressDialogの自動表示はsetValue()の呼び出しに依存するため、表示は猶予の満了後に明示的に行う
    QProgressDialog waitDialog(label, QString(), 0, 0, parent);
    waitDialog.setWindowModality(Qt::WindowModal);
    waitDialog.setMinimumDuration(0);
    waitDialog.setCancelButton(nullptr);
    waitDialog.setAutoReset(false);
    waitDialog.setAutoClose(false);

    DeferredWaitCursor waitCursor;
    bool workerFinished = false;
    QEventLoop loop;
    QThread* worker = QThread::create(work);
    // finishedシグナルは作業スレッドから発行されるが、受信側のloopはGUIスレッドにあるためキュー接続になる
    QObject::connect(worker, &QThread::finished, &loop, [&workerFinished, &loop]() {
        workerFinished = true;
        loop.quit();
    });
    worker->start();

    bool graceExpired = dialogDelayMs <= 0;
    if (!graceExpired) {
        QTimer graceTimer;
        graceTimer.setSingleShot(true);
        QObject::connect(&graceTimer, &QTimer::timeout, &loop, [&graceExpired, &loop]() {
            graceExpired = true;
            loop.quit();
        });
        graceTimer.start(dialogDelayMs);
        loop.exec();
    }
    // QCoreApplication::exit()後のQEventLoop::exec()は、キュー済みのfinishedシグナルを配送せずに即座に戻る
    // ビジーループを避けるため、猶予の満了時を除いて再実行しない
    if (graceExpired && !workerFinished) {
        waitDialog.show();
        waitCursor.acquire();
        loop.exec();
    }
    // 作業スレッドが参照するGUI側の状態を破棄する前に、必ず終了を待機する
    // 結果は作業スレッドが終了前に書き込み、wait()の後にのみ読み込まれる
    worker->wait();
    delete worker;
    waitCursor.release();
    waitDialog.close();
    // 完了通知を受け取れずに戻った場合は、終了処理中として中断を返す
    // 未配送のキュー済みスロットは、loopの破棄で取り除かれる
    if (!workerFinished || QCoreApplication::closingDown()) {
        return ServerCallStatus::Aborted;
    }
    return ServerCallStatus::Completed;
}
