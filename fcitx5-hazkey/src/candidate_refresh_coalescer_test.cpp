/**
 * @file candidate_refresh_coalescer_test.cpp
 * @brief 候補更新の先頭即時実行と末尾デバウンスの判定を検証する
 *
 * 時刻は呼び出し側から渡し、時計やスレッドを使わずに判定だけを確認する
 */

#include <cassert>
#include <iostream>
#include "candidate_refresh_coalescer.h"

using hazkey::frontend::CandidateRefreshCoalescer;

namespace {

/// 既定の最小間隔[us] (30ms相当)
constexpr uint64_t kInterval = 30000;

/**
 * @brief 判定クラスと実行・保留の定型操作をまとめる補助
 */
struct Harness {
    CandidateRefreshCoalescer coalescer;  ///< 検証対象

    /// 即時実行できることを確認して実行開始を記録する
    void runImmediately(uint64_t nowUsec) {
        assert(coalescer.shouldRunImmediately(nowUsec, kInterval));
        coalescer.onRun(nowUsec);
    }

    /// 即時実行できず保留へ回ることを確認する
    void defer(uint64_t nowUsec) {
        assert(!coalescer.shouldRunImmediately(nowUsec, kInterval));
        assert(coalescer.shouldSchedule(nowUsec, kInterval));
    }
};

/// 初回は遅延せず、待機期間内の要求は保留されて即時実行を阻む
void testLeadingEdgeAndPendingBlock() {
    Harness harness;
    harness.runImmediately(0);
    assert(!harness.coalescer.hasPending());
    assert(harness.coalescer.hasRun());
    assert(harness.coalescer.lastRunUsec() == 0);

    harness.defer(29999);
    assert(harness.coalescer.hasPending());
    assert(harness.coalescer.pendingDeadlineUsec() == 59999);
    // 待機期間を過ぎても保留要求があれば二重実行しない
    assert(!harness.coalescer.shouldRunImmediately(999999, kInterval));

    harness.coalescer.onCancel();
    assert(!harness.coalescer.shouldFire(30000));
    assert(!harness.coalescer.shouldFire(1000000));
    std::cout << "[PASS] leading edge and pending block\n";
}

/// 待機期間の経過後は再び即時実行できる
void testImmediateAfterQuietPeriod() {
    Harness harness;
    harness.runImmediately(0);
    assert(harness.coalescer.shouldRunImmediately(30000, kInterval));
    assert(harness.coalescer.shouldRunImmediately(150000, kInterval));
    std::cout << "[PASS] immediate after the quiet period\n";
}

/// 連続要求は最新の期限へ付け替えられ、期限到達の境界でだけ発火する
void testRearmAndFireBoundary() {
    Harness harness;
    harness.runImmediately(0);
    harness.defer(1000);
    assert(harness.coalescer.pendingDeadlineUsec() == 31000);
    harness.defer(5000);
    assert(harness.coalescer.pendingDeadlineUsec() == 35000);
    assert(harness.coalescer.lastRequestUsec() == 5000);

    assert(!harness.coalescer.shouldFire(34999));
    assert(harness.coalescer.shouldFire(35000));
    assert(harness.coalescer.shouldFire(35001));

    // 保留を消費した実行時刻が次の待機期間の基準になる
    harness.coalescer.onRun(35000);
    assert(!harness.coalescer.hasPending());
    assert(!harness.coalescer.shouldFire(35000));
    assert(!harness.coalescer.shouldFire(1000000));
    assert(harness.coalescer.lastRunUsec() == 35000);
    assert(!harness.coalescer.shouldRunImmediately(64999, kInterval));
    assert(harness.coalescer.shouldRunImmediately(65000, kInterval));
    std::cout << "[PASS] re-arm and fire boundary\n";
}

/// 取消は保留だけを消し、初期化は実行履歴まで消して先頭即時実行を復活させる
void testCancelAndReset() {
    Harness harness;
    harness.runImmediately(0);
    harness.defer(0);
    assert(harness.coalescer.hasPending());
    harness.coalescer.onCancel();
    assert(!harness.coalescer.hasPending());
    assert(harness.coalescer.hasRun());

    harness.defer(0);
    harness.coalescer.resetPolicy();
    assert(!harness.coalescer.hasPending());
    assert(harness.coalescer.pendingDeadlineUsec() == 0);
    assert(harness.coalescer.lastRequestUsec() == 0);
    assert(!harness.coalescer.hasRun());
    assert(harness.coalescer.lastRunUsec() == 0);
    harness.runImmediately(0);
    harness.defer(0);

    // スケジュール後の取消は期限後も発火させない
    CandidateRefreshCoalescer scheduled;
    scheduled.onRun(0);
    assert(scheduled.shouldSchedule(0, kInterval));
    scheduled.onCancel();
    assert(!scheduled.shouldFire(30000));
    std::cout << "[PASS] cancel and reset policy\n";
}

/// 完了時刻が待機期間より遅い場合はその時刻を基準にし、初期化後は完了通知を無視する
void testCompletionRebaseAndResetMonotonicity() {
    Harness harness;
    harness.runImmediately(0);
    harness.coalescer.onRunFinished(250000);
    assert(harness.coalescer.lastRunUsec() == 250000);
    assert(!harness.coalescer.shouldRunImmediately(250001, kInterval));
    harness.defer(250001);
    harness.defer(250002);
    assert(harness.coalescer.pendingDeadlineUsec() == 280002);
    assert(!harness.coalescer.shouldFire(280001));
    assert(harness.coalescer.shouldFire(280002));

    CandidateRefreshCoalescer slow;
    slow.onRun(0);
    slow.onRunFinished(250000);
    assert(slow.shouldRunImmediately(280000, kInterval));

    CandidateRefreshCoalescer reset;
    reset.onRun(0);
    reset.resetPolicy();
    reset.onRunFinished(250000);
    assert(!reset.hasRun());
    assert(reset.lastRunUsec() == 0);
    assert(reset.shouldRunImmediately(250001, kInterval));

    // 実行時刻が逆行する完了通知では基準を戻さない
    CandidateRefreshCoalescer monotonic;
    monotonic.onRun(100000);
    monotonic.onRunFinished(50000);
    assert(monotonic.lastRunUsec() == 100000);
    std::cout << "[PASS] completion rebase and reset monotonicity\n";
}

}  // namespace

/**
 * @brief 候補更新のまとめ判定の単体テストを実行する
 * @return 常に零
 */
int main() {
    testLeadingEdgeAndPendingBlock();
    testImmediateAfterQuietPeriod();
    testRearmAndFireBoundary();
    testCancelAndReset();
    testCompletionRebaseAndResetMonotonicity();
    return 0;
}
