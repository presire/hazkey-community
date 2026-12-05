/**
 * @file hazkey_frontend_async_test.cpp
 * @brief 非同期転送基盤の単体検証をまとめる
 *
 * 単一ワーカースレッドの先入先出順序と遅延処理と取消と排出と停止と
 * 主循環配送子の即時実行と遅延配送を検証する
 * フレームワーク非依存の部品だけを使い実サーバは起動しない
 */

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include "hazkey_frontend_hooks.h"
#include "serial_task_executor.h"

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "CHECK failed at line " << __LINE__ << ": " #cond   \
                      << std::endl;                                          \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

namespace {

using hazkey::frontend::SerialTaskExecutor;

/// 期限まで待つ短い間隔
constexpr auto kPoll = std::chrono::milliseconds(1);

/**
 * @brief 単一ワーカースレッドで先入先出順序が守られることを検証する
 *
 * 多数の処理を投入して同一ワーカースレッドで順序どおりに実行されることと
 * 保留数が排出後に零になることを確認する
 */
void testFifoOnSingleThread() {
    SerialTaskExecutor executor;
    std::mutex orderMutex;
    std::vector<int> order;
    std::atomic<int> distinctThreads{0};
    std::thread::id seen{};
    std::atomic<bool> sawOtherThread{false};

    constexpr int kCount = 50;
    for (int i = 0; i < kCount; ++i) {
        executor.submit([&, i] {
            if (distinctThreads.fetch_add(1) == 0) {
                seen = std::this_thread::get_id();
            } else if (std::this_thread::get_id() != seen) {
                sawOtherThread = true;
            }
            std::lock_guard<std::mutex> lock(orderMutex);
            order.push_back(i);
        });
    }
    CHECK(executor.pendingCount() >= 1);
    executor.drainAndWait();

    CHECK(!sawOtherThread);
    CHECK(order.size() == static_cast<size_t>(kCount));
    for (int i = 0; i < kCount; ++i) {
        CHECK(order[static_cast<size_t>(i)] == i);  // 厳密なFIFO順序
    }
    CHECK(!executor.onWorkerThread());
    CHECK(executor.pendingCount() == 0);
    std::cout << "[PASS] FIFO order on a single worker thread\n";
}

/**
 * @brief 遅延処理が即時処理を阻まないことを検証する
 *
 * 遅延期限前に即時処理が先に実行されることと
 * 期限後に遅延処理が実行されることを確認する
 */
void testDelayedTasksDoNotBlockReadyOnes() {
    SerialTaskExecutor executor;
    std::mutex mutex;
    std::vector<std::string> order;

    const auto start = std::chrono::steady_clock::now();
    executor.submitDelayed(
        [&] {
            std::lock_guard<std::mutex> lock(mutex);
            order.push_back("delayed");
        },
        60'000);  // 60[ms]
    executor.submit([&] {
        std::lock_guard<std::mutex> lock(mutex);
        order.push_back("immediate");
    });
    while (true) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!order.empty()) break;
        }
        std::this_thread::sleep_for(kPoll);
    }
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count();
    CHECK(elapsedMs < 50);
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(order[0] == "immediate");
    }
    // drainAndWait()は期限前の遅延処理を待たないため、期限到達は明示的に待つ
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (order.size() == 2) break;
        }
        std::this_thread::sleep_for(kPoll);
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(order.size() == 2);
        CHECK(order[1] == "delayed");
    }
    std::cout << "[PASS] delayed task does not block an earlier-ready task\n";
}

/// 取消済み遅延処理が実行されないことを検証する
void testCancelPreventsRun() {
    SerialTaskExecutor executor;
    std::atomic<bool> ran{false};
    const auto token = executor.submitDelayed([&] { ran = true; }, 60'000);
    executor.cancel(token);
    executor.drainAndWait();
    CHECK(!ran);
    std::cout << "[PASS] cancelled delayed task never runs\n";
}

/// タスクが例外を投げてもワーカーが止まらないことを検証する
void testThrowingTaskDoesNotStopWorker() {
    SerialTaskExecutor executor;
    std::atomic<bool> ranAfter{false};
    executor.submit([] { throw std::bad_alloc(); });
    executor.submit([] { throw 42; });
    executor.submit([&] { ranAfter = true; });
    executor.drainAndWait();
    CHECK(ranAfter);
    std::cout << "[PASS] throwing task does not stop the worker\n";
}

/**
 * @brief 有限排出の時間切れと後刻の完了を検証する
 *
 * 作業中の排出待ちは時間切れで偽を返し、解放後は排出待ちが真となり
 * 滞留していた処理が完了することを確認する
 */
void testBoundedDrainTimesOutAndSucceedsWhenIdle() {
    SerialTaskExecutor executor;
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    std::atomic<bool> finished{false};
    executor.submit([&] {
        started = true;
        while (!release.load()) {
            std::this_thread::sleep_for(kPoll);
        }
        finished = true;
    });
    while (!started.load()) {
        std::this_thread::sleep_for(kPoll);
    }

    constexpr auto kTimeout = std::chrono::milliseconds(10);
    CHECK(!executor.drainAndWaitFor(kTimeout));
    release = true;
    executor.drainAndWait();
    CHECK(finished);
    CHECK(executor.drainAndWaitFor(kTimeout));
    std::cout << "[PASS] bounded drain times out and succeeds when idle\n";
}

/// ワーカースレッド内からの排出待ちが自己停止せず即時復帰することを検証する
void testWorkerDrainReturnsPromptly() {
    SerialTaskExecutor executor;
    std::atomic<bool> returned{false};
    executor.submit([&] {
        executor.drainAndWait();
        returned = true;
    });

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (!returned.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(kPoll);
    }
    CHECK(returned);
    executor.drainAndWait();
    std::cout << "[PASS] worker drain returns without self-deadlock\n";
}

/// 停止が保留処理を破棄し新規投入を拒否することを検証する
void testShutdownDropsPending() {
    SerialTaskExecutor executor;
    std::atomic<bool> ran{false};
    executor.submitDelayed([&] { ran = true; }, 60'000);
    executor.shutdown();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(!ran);
    CHECK(executor.submit([] {}) == SerialTaskExecutor::kInvalidToken);
    std::cout << "[PASS] shutdown drops pending and rejects new tasks\n";
}

/**
 * @brief 主循環配送子の即時実行と遅延配送を表で検証する
 *
 * 配送子未設定では呼出元で実行され、設定済みではワーカーから配送した処理が
 * 配送子に保持されて主循環相当の取出しでだけ実行されることを確認する
 */
void testMainLoopPosterModes() {
    // 配送子未設定のfcitx5とテストではpostToMainLoopが呼出元で実行する
    hazkey::frontend::setMainLoopPoster(nullptr);
    bool ranInlineOnDefault = false;
    hazkey::frontend::postToMainLoop([&] { ranInlineOnDefault = true; });
    CHECK(ranInlineOnDefault);

    std::mutex mutex;
    std::vector<std::function<void()>> queued;
    hazkey::frontend::setMainLoopPoster([&](std::function<void()> task) {
        std::lock_guard<std::mutex> lock(mutex);
        queued.push_back(std::move(task));
    });

    std::atomic<bool> ranInline{false};
    SerialTaskExecutor executor;
    executor.submit([&] {
        hazkey::frontend::postToMainLoop([&] { ranInline = true; });
    });
    executor.drainAndWait();
    CHECK(!ranInline);  // 配送子が保持し呼出元では実行しない
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(queued.size() == 1);
    }
    queued[0]();
    CHECK(ranInline);

    hazkey::frontend::setMainLoopPoster(nullptr);
    std::cout << "[PASS] poster runs inline by default and defers when installed\n";
}

}  // namespace

/**
 * @brief 非同期基盤の全検証を順に実行する
 *
 * 先入先出と遅延非阻止と取消と例外と有限排出と自己排出と停止破棄と配送子を呼び出して成功を報告する
 */
int main() {
    testFifoOnSingleThread();
    testDelayedTasksDoNotBlockReadyOnes();
    testCancelPreventsRun();
    testThrowingTaskDoesNotStopWorker();
    testBoundedDrainTimesOutAndSucceedsWhenIdle();
    testWorkerDrainReturnsPromptly();
    testShutdownDropsPending();
    testMainLoopPosterModes();
    std::cout << "\nAll frontend async foundation tests passed.\n";
    return 0;
}
