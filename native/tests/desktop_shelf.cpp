#include "shell/desktop_shelf.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace atrium {

namespace {

struct TempShelfDir {
    std::filesystem::path root;

    explicit TempShelfDir(const wchar_t* tag)
    {
        root = std::filesystem::temp_directory_path() / (std::wstring(L"atrium-shelf-test-") + tag + L"-" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(root, ec);
    }

    ~TempShelfDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    TempShelfDir(const TempShelfDir&) = delete;
    TempShelfDir& operator=(const TempShelfDir&) = delete;
};

struct ShelfNotifyWindow {
    HWND hwnd = nullptr;
    ATOM atom = 0;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    static constexpr UINT kMsg = WM_APP + 50;
    std::atomic<int> notifications{0};

    ShelfNotifyWindow()
    {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = &Proc;
        wc.hInstance = instance;
        wc.lpszClassName = L"AtriumShelfNotifyTest";
        atom = RegisterClassExW(&wc);
        hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, this);
    }

    ~ShelfNotifyWindow()
    {
        if (hwnd)
            DestroyWindow(hwnd);
        if (atom)
            UnregisterClassW(reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(atom)), instance);
    }

    ShelfNotifyWindow(const ShelfNotifyWindow&) = delete;
    ShelfNotifyWindow& operator=(const ShelfNotifyWindow&) = delete;

    void PumpFor(DWORD ms) const
    {
        const ULONGLONG deadline = GetTickCount64() + ms;
        for (;;) {
            MSG msg{};
            while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline)
                break;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(std::min<ULONGLONG>(25, deadline - now)), QS_ALLINPUT);
        }
    }

private:
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        if (m == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(l);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<ShelfNotifyWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (self && m == kMsg) {
            self->notifications.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        return DefWindowProcW(h, m, w, l);
    }
};

void WriteEmptyFile(const std::filesystem::path& p)
{
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << "x";
}

} // namespace

TEST(DesktopShelfTest, SyncWatchesRetriesMissingDirectoryAndPrunesRemoved)
{
    TempShelfDir tmp(L"sync");
    const std::filesystem::path dir1 = tmp.root / L"d1";
    const std::filesystem::path dir2 = tmp.root / L"d2";
    std::filesystem::create_directories(dir1);

    std::map<std::wstring, HANDLE> watches;
    EXPECT_FALSE(SyncShelfDirWatches(watches, {dir1.wstring(), dir2.wstring()}));
    ASSERT_EQ(watches.size(), 1u);
    const HANDLE firstHandle = watches[dir1.wstring()];
    EXPECT_EQ(ShelfWaitTimeoutMs(false, false, watches.size()), 3000u);

    std::filesystem::create_directories(dir2);
    EXPECT_TRUE(SyncShelfDirWatches(watches, {dir1.wstring(), dir2.wstring()}));
    ASSERT_EQ(watches.size(), 2u);
    EXPECT_EQ(watches[dir1.wstring()], firstHandle);
    EXPECT_EQ(ShelfWaitTimeoutMs(true, false, watches.size()), INFINITE);
    EXPECT_EQ(ShelfWaitTimeoutMs(true, true, watches.size()), 3000u);

    // Empty desktop lookup forces fallback polling even if the remaining directory is watched.
    EXPECT_FALSE(SyncShelfDirWatches(watches, {dir1.wstring(), L""}));
    ASSERT_EQ(watches.size(), 1u);
    EXPECT_TRUE(watches.contains(dir1.wstring()));

    CloseShelfDirWatches(watches);
    EXPECT_TRUE(watches.empty());
}

TEST(DesktopShelfTest, RearmFailureOnFirstWatchDoesNotStarveSecondWatch)
{
    TempShelfDir tmp(L"drain");
    const std::filesystem::path dir1 = tmp.root / L"d1";
    const std::filesystem::path dir2 = tmp.root / L"d2";
    std::filesystem::create_directories(dir1);
    std::filesystem::create_directories(dir2);

    std::map<std::wstring, HANDLE> watches;
    ASSERT_TRUE(SyncShelfDirWatches(watches, {dir1.wstring(), dir2.wstring()}));
    const HANDLE h1 = watches[dir1.wstring()];
    const HANDLE h2 = watches[dir2.wstring()];

    WriteEmptyFile(dir1 / L"a.txt");
    WriteEmptyFile(dir2 / L"b.txt");
    ASSERT_EQ(WaitForSingleObject(h1, 2000), WAIT_OBJECT_0);
    ASSERT_EQ(WaitForSingleObject(h2, 2000), WAIT_OBJECT_0);

    bool closedH1 = false;
    ShelfWatchOps ops;
    ops.rearm = [&](HANDLE h) -> BOOL {
        if (h == h1)
            return FALSE;
        return FindNextChangeNotification(h);
    };
    ops.close = [&](HANDLE h) -> BOOL {
        if (h == h1)
            closedH1 = true;
        return FindCloseChangeNotification(h);
    };

    DrainShelfDirWatches(watches, [] { return false; }, ops);
    EXPECT_TRUE(closedH1);
    EXPECT_FALSE(watches.contains(dir1.wstring()));
    ASSERT_TRUE(watches.contains(dir2.wstring()));
    EXPECT_EQ(watches[dir2.wstring()], h2);
    EXPECT_EQ(WaitForSingleObject(h2, 0), WAIT_TIMEOUT);

    // Missing watch is cleanly re-acquired on the next sync pass.
    EXPECT_TRUE(SyncShelfDirWatches(watches, {dir1.wstring(), dir2.wstring()}));
    EXPECT_EQ(watches.size(), 2u);
    CloseShelfDirWatches(watches);
}

TEST(DesktopShelfTest, WorkerObservesTempDirectoryAndStopsCleanly)
{
    TempShelfDir tmp(L"worker");
    const std::filesystem::path dir1 = tmp.root / L"desk";
    std::filesystem::create_directories(dir1);
    WriteEmptyFile(dir1 / L"initial.txt");

    ShelfNotifyWindow win;
    ASSERT_NE(win.hwnd, nullptr);
    {
        DesktopShelf shelf(win.hwnd, ShelfNotifyWindow::kMsg, [p = dir1.wstring()] { return std::vector<std::wstring>{p}; });
        shelf.SetActive(true, 32);

        const ULONGLONG readyDeadline = GetTickCount64() + 4000;
        while (!shelf.Read() && GetTickCount64() < readyDeadline)
            win.PumpFor(20);
        ASSERT_TRUE(shelf.Read());
        win.PumpFor(30);

        const int beforeNotes = win.notifications.load(std::memory_order_relaxed);
        WriteEmptyFile(dir1 / L"added.txt");
        const ULONGLONG changeDeadline = GetTickCount64() + 4000;
        bool foundAdded = false;
        while (GetTickCount64() < changeDeadline) {
            win.PumpFor(25);
            const std::vector<ShelfItem> items = shelf.Latest();
            if (std::ranges::any_of(items, [](const ShelfItem& it) { return it.name == L"added.txt"; })) {
                foundAdded = true;
                break;
            }
        }
        EXPECT_TRUE(foundAdded);
        EXPECT_GT(win.notifications.load(std::memory_order_relaxed), beforeNotes);
        shelf.SetActive(false, 32);
    }
}

} // namespace atrium
