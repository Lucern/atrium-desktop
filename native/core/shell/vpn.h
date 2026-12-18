// The system's VPN connections: the phonebook Windows' own VPN settings keeps (rasphone.pbk), read,
// dialed and hung up with RAS (rasapi32) for the control centre's VPN page. The same source
// Get-VpnConnection reads; a dial uses the entry's saved credentials, as rasdial does. Every call may
// block (a dial waits tens of seconds): run it on a worker thread (MTA), never on the UI thread.
#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace atrium {

// One connection in the phonebook, marked whether it is up now.
struct VpnEntry {
    std::wstring name;
    bool connected = false;
};

// The phonebook's entries with the ones up now marked; empty when it cannot be read.
std::vector<VpnEntry> ListVpns();

// How a dial ended.
enum class VpnDial { Connected, Failed, Canceled };
// Dials `name`, waiting for `stop` and at most 45 seconds; Canceled: the stop was set and the
// connection was hung up again, Failed: an error, a disconnect, or the time ran out.
VpnDial DialVpn(const std::wstring& name, HANDLE stop);
// Takes the entry's connection down (RasHangUp, whoever dialed it); false when it was not up.
bool HangupVpn(const std::wstring& name);

} // namespace atrium
