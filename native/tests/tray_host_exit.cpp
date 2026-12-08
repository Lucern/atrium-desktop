#include "shell/tray_host.h"
#include "shell/tray_host_wire.h"

#include <gtest/gtest.h>

#include <chrono>

using namespace atrium;

namespace {

TEST(TrayHostExitTest, StartAllBackYieldPolicy)
{
    EXPECT_FALSE(ShouldYieldToStartAllBack(false, false)) << "ShouldYieldToStartAllBack truth table mismatch";
    EXPECT_FALSE(ShouldYieldToStartAllBack(false, true)) << "ShouldYieldToStartAllBack truth table mismatch";
    EXPECT_FALSE(ShouldYieldToStartAllBack(true, true)) << "ShouldYieldToStartAllBack truth table mismatch";
    EXPECT_TRUE(ShouldYieldToStartAllBack(true, false)) << "ShouldYieldToStartAllBack truth table mismatch";

    TrayHostYieldPolicy policy;
    EXPECT_FALSE(policy.OnShellPid(100, true, true)) << "OnShellPid(100, true, true) should not yield when disabled for current user";
    EXPECT_TRUE(policy.hasStartAllBackModule) << "OnShellPid(100, true, true) should not yield when disabled for current user";
    EXPECT_FALSE(policy.hasStartAllBack) << "OnShellPid(100, true, true) should not yield when disabled for current user";
    EXPECT_FALSE(policy.Yielded()) << "OnShellPid(100, true, true) should not yield when disabled for current user";
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::None) << "OnShellPid(100, true, true) should not yield when disabled for current user";

    EXPECT_FALSE(policy.OnStartAllBackActive(false)) << "OnStartAllBackActive(false) should be a no-op when already inactive";

    EXPECT_FALSE(policy.OnStartAllBackActive(true)) << "OnStartAllBackActive(true) should yield without changing shellPid";
    EXPECT_EQ(policy.shellPid, 100u) << "OnStartAllBackActive(true) should yield without changing shellPid";
    EXPECT_TRUE(policy.hasStartAllBack) << "OnStartAllBackActive(true) should yield without changing shellPid";
    EXPECT_TRUE(policy.Yielded()) << "OnStartAllBackActive(true) should yield without changing shellPid";
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::StartAllBack) << "OnStartAllBackActive(true) should yield without changing shellPid";

    EXPECT_FALSE(policy.OnStartAllBackActive(true)) << "OnStartAllBackActive(true) should be a no-op when already active";

    EXPECT_TRUE(policy.OnStartAllBackActive(false)) << "OnStartAllBackActive(false) should clear StartAllBack yield without changing shellPid";
    EXPECT_EQ(policy.shellPid, 100u) << "OnStartAllBackActive(false) should clear StartAllBack yield without changing shellPid";
    EXPECT_FALSE(policy.hasStartAllBack) << "OnStartAllBackActive(false) should clear StartAllBack yield without changing shellPid";
    EXPECT_FALSE(policy.Yielded()) << "OnStartAllBackActive(false) should clear StartAllBack yield without changing shellPid";
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::None) << "OnStartAllBackActive(false) should clear StartAllBack yield without changing shellPid";

    EXPECT_FALSE(policy.OnShellPid(200, true)) << "2-arg OnShellPid(200, true) should yield";
    EXPECT_TRUE(policy.hasStartAllBackModule) << "2-arg OnShellPid(200, true) should yield";
    EXPECT_TRUE(policy.hasStartAllBack) << "2-arg OnShellPid(200, true) should yield";
    EXPECT_TRUE(policy.Yielded()) << "2-arg OnShellPid(200, true) should yield";
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::StartAllBack) << "2-arg OnShellPid(200, true) should yield";

    EXPECT_TRUE(policy.OnShellPid(300, true, true)) << "OnShellPid(300, true, true) should resume when disabled for current user";
    EXPECT_TRUE(policy.hasStartAllBackModule) << "OnShellPid(300, true, true) should resume when disabled for current user";
    EXPECT_FALSE(policy.hasStartAllBack) << "OnShellPid(300, true, true) should resume when disabled for current user";
    EXPECT_FALSE(policy.Yielded()) << "OnShellPid(300, true, true) should resume when disabled for current user";
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::None) << "OnShellPid(300, true, true) should resume when disabled for current user";
}

TEST(TrayHostExitTest, RapidLossYieldPolicy)
{
    TrayHostYieldPolicy policy;
    bool newlyYielded = false;

    // 100ms bursts within kLossSampleMs (400ms) must not increment rapidLosses.
    EXPECT_TRUE(policy.OnExplorerFirst(1000, newlyYielded)) << "first loss should record rapidLosses=1";
    EXPECT_FALSE(newlyYielded) << "first loss should record rapidLosses=1";
    EXPECT_EQ(policy.rapidLosses, 1) << "first loss should record rapidLosses=1";
    EXPECT_EQ(policy.lastLossAt, 1000ULL) << "first loss should record rapidLosses=1";
    for (ULONGLONG t : {1100ULL, 1200ULL, 1399ULL}) {
        EXPECT_TRUE(policy.OnExplorerFirst(t, newlyYielded)) << "sub-sample burst at " << t << " should be debounced";
        EXPECT_FALSE(newlyYielded) << "sub-sample burst at " << t << " should be debounced";
        EXPECT_EQ(policy.rapidLosses, 1) << "sub-sample burst at " << t << " should be debounced";
        EXPECT_EQ(policy.lastLossAt, 1000ULL) << "sub-sample burst at " << t << " should be debounced";
    }

    // Samples >= 400ms apart accumulate to kRapidLossLimit (6) -> 10s backoff (step 0 -> 1).
    ULONGLONG t = 1400;
    for (int i = 2; i < TrayHostYieldPolicy::kRapidLossLimit; ++i, t += 400) {
        EXPECT_TRUE(policy.OnExplorerFirst(t, newlyYielded)) << "expected rapidLosses=" << i << " at " << t;
        EXPECT_FALSE(newlyYielded) << "expected rapidLosses=" << i << " at " << t;
        EXPECT_EQ(policy.rapidLosses, i) << "expected rapidLosses=" << i << " at " << t;
    }
    EXPECT_FALSE(policy.OnExplorerFirst(t, newlyYielded)) << "6th sampled loss should trigger 10s RapidLoss backoff";
    EXPECT_TRUE(newlyYielded) << "6th sampled loss should trigger 10s RapidLoss backoff";
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::RapidLoss) << "6th sampled loss should trigger 10s RapidLoss backoff";
    EXPECT_EQ(policy.retryAt, t + 10000) << "6th sampled loss should trigger 10s RapidLoss backoff";
    EXPECT_EQ(policy.backoffStep, 1) << "6th sampled loss should trigger 10s RapidLoss backoff";
    EXPECT_FALSE(policy.OnExplorerFirst(t + 9999, newlyYielded)) << "should stay yielded during 10s backoff";
    EXPECT_FALSE(newlyYielded) << "should stay yielded during 10s backoff";

    // Cycle 2 after 10s expiry without OnFirst(): escalates to 30s backoff (step 1 -> 2).
    t += 10000;
    EXPECT_TRUE(policy.OnExplorerFirst(t, newlyYielded)) << "post-10s recovery should keep backoffStep=1";
    EXPECT_FALSE(newlyYielded) << "post-10s recovery should keep backoffStep=1";
    EXPECT_EQ(policy.rapidLosses, 1) << "post-10s recovery should keep backoffStep=1";
    EXPECT_EQ(policy.backoffStep, 1) << "post-10s recovery should keep backoffStep=1";
    for (int i = 2; i < TrayHostYieldPolicy::kRapidLossLimit; ++i) {
        t += 400;
        EXPECT_TRUE(policy.OnExplorerFirst(t, newlyYielded)) << "cycle 2 sample " << i << " failed";
        EXPECT_FALSE(newlyYielded) << "cycle 2 sample " << i << " failed";
    }
    t += 400;
    EXPECT_FALSE(policy.OnExplorerFirst(t, newlyYielded)) << "cycle 2 should escalate to 30s backoff";
    EXPECT_TRUE(newlyYielded) << "cycle 2 should escalate to 30s backoff";
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::RapidLoss) << "cycle 2 should escalate to 30s backoff";
    EXPECT_EQ(policy.retryAt, t + 30000) << "cycle 2 should escalate to 30s backoff";
    EXPECT_EQ(policy.backoffStep, 2) << "cycle 2 should escalate to 30s backoff";

    // Cycle 3 after 30s expiry without OnFirst(): escalates to 60s backoff (capped at step 2).
    t += 30000;
    EXPECT_TRUE(policy.OnExplorerFirst(t, newlyYielded)) << "post-30s recovery failed";
    EXPECT_FALSE(newlyYielded) << "post-30s recovery failed";
    EXPECT_EQ(policy.rapidLosses, 1) << "post-30s recovery failed";
    for (int i = 2; i < TrayHostYieldPolicy::kRapidLossLimit; ++i) {
        t += 400;
        EXPECT_TRUE(policy.OnExplorerFirst(t, newlyYielded)) << "cycle 3 sample " << i << " failed";
        EXPECT_FALSE(newlyYielded) << "cycle 3 sample " << i << " failed";
    }
    t += 400;
    EXPECT_FALSE(policy.OnExplorerFirst(t, newlyYielded)) << "cycle 3 should escalate to 60s backoff";
    EXPECT_TRUE(newlyYielded) << "cycle 3 should escalate to 60s backoff";
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::RapidLoss) << "cycle 3 should escalate to 60s backoff";
    EXPECT_EQ(policy.retryAt, t + TrayHostYieldPolicy::kRapidBackoffMs) << "cycle 3 should escalate to 60s backoff";
    EXPECT_EQ(policy.backoffStep, 2) << "cycle 3 should escalate to 60s backoff";

    // OnFirst() resets backoffStep and rapid-loss state back to 10s on future cycles.
    EXPECT_TRUE(policy.OnFirst()) << "OnFirst() should reset RapidLoss backoff state";
    EXPECT_FALSE(policy.Yielded()) << "OnFirst() should reset RapidLoss backoff state";
    EXPECT_EQ(policy.backoffStep, 0) << "OnFirst() should reset RapidLoss backoff state";
    EXPECT_EQ(policy.lastLossAt, 0ULL) << "OnFirst() should reset RapidLoss backoff state";
    EXPECT_EQ(policy.rapidLosses, 0) << "OnFirst() should reset RapidLoss backoff state";
    t += 70000;
    for (int i = 1; i < TrayHostYieldPolicy::kRapidLossLimit; ++i, t += 400) {
        EXPECT_TRUE(policy.OnExplorerFirst(t, newlyYielded)) << "post-OnFirst sample " << i << " failed";
        EXPECT_FALSE(newlyYielded) << "post-OnFirst sample " << i << " failed";
    }
    EXPECT_FALSE(policy.OnExplorerFirst(t, newlyYielded)) << "after OnFirst() reset, backoff should start at 10s again";
    EXPECT_TRUE(newlyYielded) << "after OnFirst() reset, backoff should start at 10s again";
    EXPECT_EQ(policy.retryAt, t + 10000) << "after OnFirst() reset, backoff should start at 10s again";
    EXPECT_EQ(policy.backoffStep, 1) << "after OnFirst() reset, backoff should start at 10s again";
}

TEST(TrayHostExitTest, DelayedStartStopCyclesExitQuickly)
{
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) {
        TrayHost host(nullptr, WM_APP, 0, 60000);
        EXPECT_FALSE(host.Running()) << "host reported Running() before delayed start finished";
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    EXPECT_LE(elapsed, 5000) << "start/stop loop took too long (" << elapsed << " ms)";
}

TEST(TrayHostYieldPolicyTest, RapidShellPidChurnAcrossZeroGapEntersCooldown)
{
    TrayHostYieldPolicy policy;
    ULONGLONG t = 1000;
    EXPECT_FALSE(policy.OnShellPid(100, false, false, t));
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::None);

    // Explorer exits -> shellPid=0 -> restarts as new PID within 15 s (first churn does not trip cooldown yet).
    t += 500;
    EXPECT_FALSE(policy.OnShellPid(0, false, false, t));
    t += 500;
    EXPECT_FALSE(policy.OnShellPid(200, false, false, t));
    EXPECT_EQ(policy.pidChurns, 1);
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::None);

    // Second rapid crash/restart across a zero-PID gap enters RapidLoss cooldown.
    t += 1000;
    EXPECT_FALSE(policy.OnShellPid(0, false, false, t));
    t += 500;
    EXPECT_FALSE(policy.OnShellPid(300, false, false, t));
    EXPECT_EQ(policy.pidChurns, 2);
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::RapidLoss);
    EXPECT_EQ(policy.retryAt, t + 10000);

    // While in cooldown, Explorer disappearing preserves RapidLoss cooldown.
    EXPECT_FALSE(policy.OnShellPid(0, false, false, t + 100));
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::RapidLoss);

    // Nonzero PID arriving 20s later (neither <15s rapid churn nor >=30s stable) while 30s cooldown active still preserves it.
    t += 500;
    EXPECT_FALSE(policy.OnShellPid(0, false, false, t));
    t += 500;
    EXPECT_FALSE(policy.OnShellPid(350, false, false, t));
    EXPECT_EQ(policy.pidChurns, 3);
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::RapidLoss);
    const ULONGLONG thirtySecDeadline = t + 30000;
    EXPECT_EQ(policy.retryAt, thirtySecDeadline);
    EXPECT_FALSE(policy.OnShellPid(0, false, false, t + 10000));
    EXPECT_FALSE(policy.OnShellPid(360, false, false, t + 20000));
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::RapidLoss) << "unexpired 30s RapidLoss cooldown survives 20s nonzero PID transition";
    EXPECT_EQ(policy.retryAt, thirtySecDeadline);

    // Ordinary rapid z-order loss arms RapidLoss; a subsequent first rapid PID change (pidChurns == 1)
    // must keep the unexpired RapidLoss cooldown active rather than clearing retryAt.
    TrayHostYieldPolicy zOrderThenRestart;
    ULONGLONG zt = 1000;
    EXPECT_FALSE(zOrderThenRestart.OnShellPid(500, false, false, zt));
    bool zNewly = false;
    for (int i = 0; i < TrayHostYieldPolicy::kRapidLossLimit - 1; ++i, zt += TrayHostYieldPolicy::kLossSampleMs)
        EXPECT_TRUE(zOrderThenRestart.OnExplorerFirst(zt, zNewly));
    EXPECT_FALSE(zOrderThenRestart.OnExplorerFirst(zt, zNewly));
    EXPECT_EQ(zOrderThenRestart.Reason(), TrayHostYieldReason::RapidLoss);
    const ULONGLONG zDeadline = zt + 10000;
    EXPECT_EQ(zOrderThenRestart.retryAt, zDeadline);
    EXPECT_FALSE(zOrderThenRestart.OnShellPid(0, false, false, zt + 500));
    EXPECT_FALSE(zOrderThenRestart.OnShellPid(501, false, false, zt + 1000));
    EXPECT_EQ(zOrderThenRestart.pidChurns, 1);
    EXPECT_EQ(zOrderThenRestart.Reason(), TrayHostYieldReason::RapidLoss) << "first rapid PID churn keeps existing z-order RapidLoss cooldown";
    EXPECT_EQ(zOrderThenRestart.retryAt, zDeadline);

    // Older long-running Explorer PID (>30 s -> stablePeriod==true) restarting right after a fresh z-order RapidLoss
    // must reset pidChurns cleanly WITHOUT canceling the unexpired z-order cooldown.
    TrayHostYieldPolicy stalePidThenLoss;
    ULONGLONG st = 1000;
    EXPECT_FALSE(stalePidThenLoss.OnShellPid(600, false, false, st));
    st += 60000;
    for (int i = 0; i < TrayHostYieldPolicy::kRapidLossLimit - 1; ++i, st += TrayHostYieldPolicy::kLossSampleMs)
        EXPECT_TRUE(stalePidThenLoss.OnExplorerFirst(st, zNewly));
    EXPECT_FALSE(stalePidThenLoss.OnExplorerFirst(st, zNewly));
    ASSERT_EQ(stalePidThenLoss.Reason(), TrayHostYieldReason::RapidLoss);
    const ULONGLONG staleDeadline = st + 10000;
    EXPECT_EQ(stalePidThenLoss.retryAt, staleDeadline);
    EXPECT_FALSE(stalePidThenLoss.OnShellPid(0, false, false, st + 500));
    EXPECT_FALSE(stalePidThenLoss.OnShellPid(601, false, false, st + 1000));
    EXPECT_EQ(stalePidThenLoss.pidChurns, 0);
    EXPECT_EQ(stalePidThenLoss.Reason(), TrayHostYieldReason::RapidLoss) << "stablePeriod since old PID must not cancel unexpired z-order RapidLoss";
    EXPECT_EQ(stalePidThenLoss.retryAt, staleDeadline);

    // After >= 30 s stability, rapid churn counter resets cleanly.
    t += 55000;
    EXPECT_TRUE(policy.OnShellPid(400, false, false, t));
    EXPECT_EQ(policy.pidChurns, 0);
    EXPECT_EQ(policy.Reason(), TrayHostYieldReason::None);
}

TEST(TrayHostExitTest, QueryShellIconRectWireFormat)
{
    RECT empty{};
    EXPECT_FALSE(tray_wire::QueryShellIconRect(nullptr, nullptr, 0, nullptr, empty));

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
        if (m == WM_COPYDATA) {
            const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(l);
            if (cds && cds->dwData == 3 && cds->cbData >= sizeof(tray_wire::NotifyIconIdentifier32)) {
                const auto* id = static_cast<const tray_wire::NotifyIconIdentifier32*>(cds->lpData);
                if (w == tray_wire::kBypassHostQueryWParam && id->signature == tray_wire::kSignature && id->uID == 77) {
                    if (id->message == 1)
                        return MAKELONG(100, 200);
                    if (id->message == 2)
                        return MAKELONG(24, 24);
                }
                if (w == tray_wire::kBypassHostQueryWParam && id->signature == tray_wire::kSignature && id->uID == 78) {
                    if (id->message == 1)
                        return MAKELONG(static_cast<WORD>(static_cast<SHORT>(-100)), static_cast<WORD>(static_cast<SHORT>(-50)));
                    if (id->message == 2)
                        return MAKELONG(24, 32);
                }
            }
            return 0;
        }
        return DefWindowProcW(h, m, w, l);
    };
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AtriumWireIconRectTest";
    RegisterClassExW(&wc);
    HWND mockShell = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    ASSERT_NE(mockShell, nullptr);

    RECT got{};
    EXPECT_TRUE(tray_wire::QueryShellIconRect(mockShell, mockShell, 77, nullptr, got));
    EXPECT_TRUE(got.left == 100 && got.top == 200 && got.right == 124 && got.bottom == 224);

    RECT neg{};
    EXPECT_TRUE(tray_wire::QueryShellIconRect(mockShell, mockShell, 78, nullptr, neg));
    EXPECT_TRUE(neg.left == -100 && neg.top == -50 && neg.right == -76 && neg.bottom == -18);

    RECT missing{};
    EXPECT_FALSE(tray_wire::QueryShellIconRect(mockShell, mockShell, 88, nullptr, missing));
    DestroyWindow(mockShell);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
}

} // namespace
