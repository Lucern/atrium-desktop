// The system's VPN connections (shell/vpn.h): the default phonebook's entries with the connections
// up now marked (RasEnumEntries, RasEnumConnections), a dial with the entry's saved credentials
// (RasDial on a callback, waited out against the stop event and 45 seconds, hung up again on the way
// out) and a hang-up (RasHangUp, whoever dialed it).
#include "shell/vpn.h"

#include "log.h"

#include <ras.h>
#include <raserror.h> // ERROR_BUFFER_TOO_SMALL, ERROR_NO_CONNECTION: RAS's own codes, not winerror.h's

#include <algorithm>
#include <mutex>

namespace atrium {

namespace {

constexpr DWORD kDialMs = 45000; // a dial's longest wait

// The phonebook's entries (the default one, where Windows' own VPN settings writes what it adds).
std::vector<RASENTRYNAMEW> Entries()
{
    std::vector<RASENTRYNAMEW> out;
    DWORD bytes = 0, count = 0;
    DWORD err = RasEnumEntriesW(nullptr, nullptr, nullptr, &bytes, &count);
    if (err != ERROR_BUFFER_TOO_SMALL || bytes < sizeof(RASENTRYNAMEW))
        return out;
    out.assign(bytes / sizeof(RASENTRYNAMEW) + 1, {});
    for (RASENTRYNAMEW& e : out)
        e.dwSize = sizeof(RASENTRYNAMEW);
    bytes = DWORD(out.size() * sizeof(RASENTRYNAMEW));
    if (RasEnumEntriesW(nullptr, nullptr, out.data(), &bytes, &count) != 0)
        out.clear();
    else
        out.resize(std::min<size_t>(count, out.size()));
    return out;
}

// The connections up now, whoever dialed them.
std::vector<RASCONNW> ActiveConnections()
{
    std::vector<RASCONNW> out;
    DWORD bytes = 0, count = 0;
    DWORD err = RasEnumConnectionsW(nullptr, &bytes, &count);
    if (err != ERROR_BUFFER_TOO_SMALL || bytes < sizeof(RASCONNW))
        return out;
    out.assign(bytes / sizeof(RASCONNW) + 1, {});
    for (RASCONNW& c : out)
        c.dwSize = sizeof(RASCONNW);
    bytes = DWORD(out.size() * sizeof(RASCONNW));
    if (RasEnumConnectionsW(out.data(), &bytes, &count) != 0)
        out.clear();
    else
        out.resize(std::min<size_t>(count, out.size()));
    return out;
}

// The one dial under way (the control centre dials on its own worker, one at a time): the callback
// comes from RAS's own thread, so it finishes under the lock and wakes the waiter; once the waiter
// has looked, the record is disarmed and a late notification does nothing.
struct DialRecord {
    std::mutex lock;
    HANDLE done = nullptr;
    bool armed = false, finished = false, up = false;
    DWORD error = 0;
};
DialRecord g_dial;

void CALLBACK DialNotify(UINT, RASCONNSTATE state, DWORD dwError)
{
    std::lock_guard lk(g_dial.lock);
    if (!g_dial.armed || g_dial.finished)
        return;
    if (dwError == 0 && state != RASCS_Connected && state != RASCS_Disconnected)
        return; // on its way
    g_dial.finished = true;
    g_dial.up = dwError == 0 && state == RASCS_Connected;
    g_dial.error = dwError;
    SetEvent(g_dial.done);
}

} // namespace

std::vector<VpnEntry> ListVpns()
{
    std::vector<VpnEntry> out;
    for (const RASENTRYNAMEW& e : Entries())
        out.push_back({e.szEntryName, false});
    for (const RASCONNW& c : ActiveConnections()) {
        const auto it = std::ranges::find_if(out, [&](const VpnEntry& v) { return _wcsicmp(v.name.c_str(), c.szEntryName) == 0; });
        if (it != out.end())
            it->connected = true;
        else if (c.szEntryName[0]) // up but not in the phonebook: still a connection to show
            out.push_back({c.szEntryName, true});
    }
    return out;
}

VpnDial DialVpn(const std::wstring& name, HANDLE stop)
{
    if (name.empty() || name.size() > RAS_MaxEntryName)
        return VpnDial::Failed;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!done)
        return VpnDial::Failed;
    {
        std::lock_guard lk(g_dial.lock);
        g_dial.done = done;
        g_dial.armed = true;
        g_dial.finished = g_dial.up = false;
        g_dial.error = 0;
    }
    RASDIALPARAMSW params{};
    params.dwSize = sizeof(params);
    wcsncpy_s(params.szEntryName, name.c_str(), _TRUNCATE);
    // The entry's stored user name and password, read the way a dial with saved credentials gets
    // them (RasGetEntryDialParams); empty afterwards means the phonebook holds none for this entry.
    // The password never goes into the log — only whether one came back.
    BOOL passwordDeleted = FALSE;
    const DWORD got = RasGetEntryDialParamsW(nullptr, &params, &passwordDeleted);
    Log(L"vpn: dial of %s reads stored credentials (result %lu, user %d, password %d)", name.c_str(), got,
        int(params.szUserName[0] != L'\0'), int(params.szPassword[0] != L'\0'));
    const ULONGLONG began = GetTickCount64();
    HRASCONN conn = nullptr;
    const DWORD started = RasDialW(nullptr, nullptr, &params, 0, reinterpret_cast<LPVOID>(&DialNotify), &conn);
    VpnDial result = VpnDial::Failed;
    if (started == 0 && conn) {
        DWORD which;
        if (stop) {
            HANDLE waits[2] = {stop, done};
            which = WaitForMultipleObjects(2, waits, FALSE, kDialMs);
        } else {
            which = WaitForSingleObject(done, kDialMs);
        }
        bool up = false;
        DWORD code = 0;
        {
            std::lock_guard lk(g_dial.lock);
            g_dial.armed = false;
            g_dial.finished = true; // a late notification does nothing now
            up = g_dial.up;
            code = g_dial.error;
            g_dial.done = nullptr;
        }
        const DWORD ms = DWORD(GetTickCount64() - began);
        if (which == WAIT_OBJECT_0 && stop) {
            RasHangUpW(conn);
            result = VpnDial::Canceled;
            Log(L"vpn: dial of %s canceled after %lu ms", name.c_str(), ms);
        } else if (which == (stop ? WAIT_OBJECT_0 + 1 : WAIT_OBJECT_0) && up) {
            result = VpnDial::Connected;
            Log(L"vpn: dial of %s connected after %lu ms", name.c_str(), ms);
        } else { // an error, a disconnect, or the time ran out: down again if it got up at all
            RasHangUpW(conn);
            Log(L"vpn: dial of %s failed after %lu ms (wait 0x%lX, callback error %lu)", name.c_str(), ms, which, code);
        }
    } else {
        {
            std::lock_guard lk(g_dial.lock);
            g_dial.armed = false;
            g_dial.finished = true;
            g_dial.done = nullptr;
        }
        Log(L"vpn: dial of %s could not start (%lu)", name.c_str(), started);
    }
    CloseHandle(done);
    return result;
}

bool HangupVpn(const std::wstring& name)
{
    for (const RASCONNW& c : ActiveConnections())
        if (_wcsicmp(name.c_str(), c.szEntryName) == 0) {
            const DWORD err = RasHangUpW(c.hrasconn);
            return err == 0 || err == ERROR_NO_CONNECTION;
        }
    return false;
}

} // namespace atrium
