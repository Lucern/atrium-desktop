#include "shell/shell_launch.h"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <vector>

using namespace atrium;

namespace {

void ExpectSubsumesRejectedWithDisabledSid(HANDLE selfToken, HANDLE baselineTarget, SID_AND_ATTRIBUTES sid, const char* label)
{
    sid.Attributes = 0;
    HANDLE denyToken = nullptr;
    ASSERT_TRUE(CreateRestrictedToken(selfToken, 0, 1, &sid, 0, nullptr, 0, nullptr, &denyToken) != FALSE) << label;
    EXPECT_FALSE(CallerTokenSubsumesTarget(denyToken, baselineTarget)) << label;
    CloseHandle(denyToken);
}

LaunchRoute ExpectedRoute(PrivilegeMode mode, LaunchPrivilege privilege, const std::wstring& verb, bool selfElevated)
{
    if (privilege == LaunchPrivilege::RequestElevation || _wcsicmp(verb.c_str(), L"runas") == 0)
        return LaunchRoute::DirectRunAs;
    if (privilege == LaunchPrivilege::Inherit)
        return LaunchRoute::DirectCurrentToken;
    switch (mode) {
    case PrivilegeMode::ElevatedSplit: return LaunchRoute::ExplorerComMedium;
    case PrivilegeMode::Standard: return LaunchRoute::DirectCurrentToken;
    case PrivilegeMode::ElevatedUnified:
    case PrivilegeMode::CrossAccountElevated:
        return privilege == LaunchPrivilege::RequireMedium ? LaunchRoute::BlockedMismatch : LaunchRoute::DirectCurrentToken;
    case PrivilegeMode::Unknown:
        if (selfElevated && (privilege == LaunchPrivilege::ShellDefault || privilege == LaunchPrivilege::RequireMedium))
            return LaunchRoute::BlockedMismatch;
        return LaunchRoute::DirectCurrentToken;
    }
    return LaunchRoute::BlockedMismatch;
}

TEST(ShellLaunchTest, ExhaustiveRoutingMatrix)
{
    constexpr std::array<PrivilegeMode, 5> kModes{
        PrivilegeMode::Standard, PrivilegeMode::ElevatedSplit, PrivilegeMode::ElevatedUnified, PrivilegeMode::CrossAccountElevated, PrivilegeMode::Unknown,
    };
    constexpr std::array<LaunchPrivilege, 4> kPrivileges{
        LaunchPrivilege::ShellDefault,
        LaunchPrivilege::RequireMedium,
        LaunchPrivilege::RequestElevation,
        LaunchPrivilege::Inherit,
    };
    constexpr std::array<LaunchTargetKind, 6> kKinds{
        LaunchTargetKind::Executable, LaunchTargetKind::Shortcut, LaunchTargetKind::Document,
        LaunchTargetKind::Folder,     LaunchTargetKind::Uri,      LaunchTargetKind::AppUserModelId,
    };
    const std::array<std::wstring, 5> verbs{L"", L"open", L"properties", L"runas", L"RunAs"};

    for (bool selfElevated : {false, true}) {
        for (PrivilegeMode mode : kModes) {
            for (LaunchPrivilege priv : kPrivileges) {
                for (LaunchTargetKind kind : kKinds) {
                    for (const std::wstring& verb : verbs) {
                        const LaunchRoute actual = ResolveLaunchRoute(mode, priv, kind, verb, selfElevated);
                        const LaunchRoute expected = ExpectedRoute(mode, priv, verb, selfElevated);
                        ASSERT_EQ(actual, expected) << "Route mismatch: selfElevated=" << selfElevated << " mode=" << int(mode) << " priv=" << int(priv)
                                                    << " kind=" << int(kind);
                    }
                }
            }
        }
    }
}

TEST(ShellLaunchTest, KeySecurityInvariants)
{
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::ElevatedSplit, LaunchPrivilege::ShellDefault, LaunchTargetKind::Executable, {}, true),
              LaunchRoute::ExplorerComMedium)
        << "ElevatedSplit + ShellDefault routes through ExplorerComMedium";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::ElevatedSplit, LaunchPrivilege::RequireMedium, LaunchTargetKind::AppUserModelId, {}, true),
              LaunchRoute::ExplorerComMedium)
        << "ElevatedSplit + RequireMedium + AppUserModelId routes through ExplorerComMedium";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::ElevatedUnified, LaunchPrivilege::RequireMedium, LaunchTargetKind::Executable, {}, true),
              LaunchRoute::BlockedMismatch)
        << "ElevatedUnified + RequireMedium fails closed as BlockedMismatch";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::CrossAccountElevated, LaunchPrivilege::RequireMedium, LaunchTargetKind::Uri, {}, true),
              LaunchRoute::BlockedMismatch)
        << "CrossAccountElevated + RequireMedium fails closed as BlockedMismatch";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::Unknown, LaunchPrivilege::RequireMedium, LaunchTargetKind::Document, {}, true), LaunchRoute::BlockedMismatch)
        << "Unknown + RequireMedium + selfElevated fails closed as BlockedMismatch";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::Unknown, LaunchPrivilege::ShellDefault, LaunchTargetKind::Executable, {}, true), LaunchRoute::BlockedMismatch)
        << "Unknown + ShellDefault + selfElevated fails closed as BlockedMismatch";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::Unknown, LaunchPrivilege::ShellDefault, LaunchTargetKind::Executable, {}, false),
              LaunchRoute::DirectCurrentToken)
        << "Unknown + ShellDefault + !selfElevated launches with DirectCurrentToken";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::Unknown, LaunchPrivilege::RequireMedium, LaunchTargetKind::Document, {}, false),
              LaunchRoute::DirectCurrentToken)
        << "Unknown + RequireMedium + !selfElevated launches with DirectCurrentToken";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::Unknown, LaunchPrivilege::Inherit, LaunchTargetKind::Executable, {}, true), LaunchRoute::DirectCurrentToken)
        << "Unknown + Inherit + selfElevated stays on DirectCurrentToken";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::Unknown, LaunchPrivilege::RequestElevation, LaunchTargetKind::Executable, {}, true), LaunchRoute::DirectRunAs)
        << "Unknown + RequestElevation + selfElevated routes to DirectRunAs";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::Unknown, LaunchPrivilege::ShellDefault, LaunchTargetKind::Executable, L"runas", true), LaunchRoute::DirectRunAs)
        << "Unknown + runas + selfElevated routes to DirectRunAs";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::Standard, LaunchPrivilege::RequireMedium, LaunchTargetKind::Shortcut, {}, false),
              LaunchRoute::DirectCurrentToken)
        << "Standard + RequireMedium launches with DirectCurrentToken";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::ElevatedSplit, LaunchPrivilege::Inherit, LaunchTargetKind::Executable, {}, true),
              LaunchRoute::DirectCurrentToken)
        << "Inherit explicitly stays on DirectCurrentToken";
    EXPECT_EQ(ResolveLaunchRoute(PrivilegeMode::ElevatedSplit, LaunchPrivilege::ShellDefault, LaunchTargetKind::Executable, L"runas", true),
              LaunchRoute::DirectRunAs)
        << "Explicit runas verb routes to DirectRunAs";
}

TEST(ShellLaunchTest, ServiceLifecycle)
{
    StartShellLaunch();
    StartShellLaunch();
    const LaunchResult emptyResult = ShellLaunch(LaunchRequest{});
    EXPECT_EQ(emptyResult.outcome, LaunchOutcome::Failed) << "Empty target fails fast with ERROR_INVALID_PARAMETER";
    EXPECT_EQ(emptyResult.error, static_cast<DWORD>(ERROR_INVALID_PARAMETER)) << "Empty target fails fast with ERROR_INVALID_PARAMETER";
    StopShellLaunch();
    StopShellLaunch();
}

TEST(ShellLaunchTest, ExplorerShellPreferenceMatrix)
{
    LaunchRequest req;
    req.target = L"C:\\Tools\\360se.exe";
    req.kind = LaunchTargetKind::Executable;
    req.privilege = LaunchPrivilege::ShellDefault;
    req.preferExplorerShell = true;

    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req), ExplorerShellMode::PreferMediumShellWithFallback);
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::ElevatedUnified, req), ExplorerShellMode::PreferSameElevationShellWithFallback);
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::CrossAccountElevated, req), ExplorerShellMode::DirectOnly);
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Unknown, req), ExplorerShellMode::DirectOnly);
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::ElevatedSplit, req), ExplorerShellMode::DirectOnly);

    req.verb = L"open";
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req), ExplorerShellMode::PreferMediumShellWithFallback);
    req.verb = L"properties";
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req), ExplorerShellMode::DirectOnly);
    req.verb = L"runas";
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req), ExplorerShellMode::DirectOnly);

    req.verb.clear();
    req.captureProcess = true;
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req), ExplorerShellMode::DirectOnly);
    req.captureProcess = false;
    req.privilege = LaunchPrivilege::RequireMedium;
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req), ExplorerShellMode::DirectOnly);

    LaunchRequest aumidWithArgs;
    aumidWithArgs.target = L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel";
    aumidWithArgs.parameters = L"page=SettingsPageNetworkWiFi";
    aumidWithArgs.kind = LaunchTargetKind::AppUserModelId;
    aumidWithArgs.preferExplorerShell = false;
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, aumidWithArgs), ExplorerShellMode::DirectOnly)
        << "AUMID with sub-page arguments stays DirectOnly so IApplicationActivationManager preserves parameters";

    req.privilege = LaunchPrivilege::ShellDefault;
    ProcessSecurityContext unrestrictedMedium{};
    unrestrictedMedium.valid = true;
    unrestrictedMedium.integrityRid = SECURITY_MANDATORY_MEDIUM_RID;
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req, &unrestrictedMedium), ExplorerShellMode::PreferMediumShellWithFallback);

    ProcessSecurityContext uacLimitedMedium = unrestrictedMedium;
    uacLimitedMedium.isUacLimitedFiltered = true;
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req, &uacLimitedMedium), ExplorerShellMode::PreferMediumShellWithFallback)
        << "ordinary unelevated UAC split-token session must keep Explorer launch routing";

    ProcessSecurityContext restrictedMedium = unrestrictedMedium;
    restrictedMedium.isRestricted = true;
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req, &restrictedMedium), ExplorerShellMode::DirectOnly)
        << "restricted callers must never cross authority boundary via Explorer COM preference";

    EXPECT_TRUE(IsDefiniteNonExecutionHr(RPC_E_CALL_REJECTED));
    EXPECT_TRUE(IsDefiniteNonExecutionHr(RPC_E_SERVERCALL_REJECTED));
    EXPECT_TRUE(IsDefiniteNonExecutionHr(RPC_E_SERVERCALL_RETRYLATER));
    EXPECT_TRUE(IsDefiniteNonExecutionHr(RPC_E_RETRY));
    EXPECT_TRUE(IsDefiniteNonExecutionHr(RPC_E_CANTTRANSMIT_CALL));
    EXPECT_TRUE(IsDefiniteNonExecutionHr(RPC_E_SERVER_DIED_DNE));
    EXPECT_TRUE(IsDefiniteNonExecutionHr(RPC_E_SERVER_CANTUNMARSHAL_DATA));
    EXPECT_FALSE(IsDefiniteNonExecutionHr(RPC_E_INVALID_HEADER));
    EXPECT_FALSE(IsDefiniteNonExecutionHr(RPC_E_SERVERFAULT));
    EXPECT_FALSE(IsDefiniteNonExecutionHr(S_FALSE));

    ProcessSecurityContext appContainer = unrestrictedMedium;
    appContainer.isAppContainer = true;
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req, &appContainer), ExplorerShellMode::DirectOnly)
        << "AppContainer callers must stay on their own token";

    ProcessSecurityContext lowIntegrity = unrestrictedMedium;
    lowIntegrity.integrityRid = SECURITY_MANDATORY_LOW_RID;
    EXPECT_EQ(ResolveExplorerShellPreference(PrivilegeMode::Standard, req, &lowIntegrity), ExplorerShellMode::DirectOnly)
        << "low-integrity callers must not escalate to medium Explorer";

    // Privilege-stripped filtered token via CreateRestrictedToken(DISABLE_MAX_PRIVILEGE):
    // Win32 IsTokenRestricted returns FALSE, so IsTokenRestrictedOrFiltered & CallerTokenSubsumesTarget must catch it.
    HANDLE rawSelfToken = nullptr;
    ASSERT_TRUE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &rawSelfToken));
    HANDLE rawFilteredToken = nullptr;
    const BOOL restrictedOk = CreateRestrictedToken(rawSelfToken, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, &rawFilteredToken);
    ASSERT_TRUE(restrictedOk != FALSE);
    EXPECT_TRUE(IsTokenRestrictedOrFiltered(rawFilteredToken)) << "privilege-stripped restricted token must be detected even when IsTokenRestricted is false";
    const bool selfHasRestrictingSids = IsTokenRestricted(rawSelfToken) != FALSE;
    DWORD selfHasRestrictionsVal = 0;
    DWORD selfHasRestrictionsLen = sizeof(selfHasRestrictionsVal);
    const bool gotSelfRestrictions =
        GetTokenInformation(rawSelfToken, TokenHasRestrictions, &selfHasRestrictionsVal, selfHasRestrictionsLen, &selfHasRestrictionsLen) != FALSE;
    const bool selfHasRestrictions = gotSelfRestrictions && ((selfHasRestrictionsLen == 1 ? (selfHasRestrictionsVal & 0xFFu) : selfHasRestrictionsVal) != 0);
    LUID changeNotifyLuid{};
    ASSERT_TRUE(LookupPrivilegeValueW(nullptr, SE_CHANGE_NOTIFY_NAME, &changeNotifyLuid) != FALSE);
    DWORD privLen = 0;
    GetTokenInformation(rawSelfToken, TokenPrivileges, nullptr, 0, &privLen);
    ASSERT_GT(privLen, 0u);
    std::vector<BYTE> privBuf(privLen);
    ASSERT_TRUE(GetTokenInformation(rawSelfToken, TokenPrivileges, privBuf.data(), privLen, &privLen) != FALSE);
    const auto* privs = reinterpret_cast<const TOKEN_PRIVILEGES*>(privBuf.data());
    bool hasOtherPrivilege = false;
    for (DWORD i = 0; i < privs->PrivilegeCount; ++i) {
        const LUID& l = privs->Privileges[i].Luid;
        if (l.LowPart != changeNotifyLuid.LowPart || l.HighPart != changeNotifyLuid.HighPart) {
            hasOtherPrivilege = true;
            break;
        }
    }
    const bool expectDisableMaxSubsumesSelf = !selfHasRestrictingSids && selfHasRestrictions && !hasOtherPrivilege;
    EXPECT_EQ(CallerTokenSubsumesTarget(rawFilteredToken, rawSelfToken), expectDisableMaxSubsumesSelf)
        << "DISABLE_MAX_PRIVILEGE subsumes target only when runner already has TokenHasRestrictions==1, no restricting SIDs, and nothing beyond SeChangeNotify";
    EXPECT_EQ(CallerTokenSubsumesTarget(rawSelfToken, rawSelfToken), !selfHasRestrictingSids);

    // Matched filtered baseline (TokenHasRestrictions==1) ensures privilege and SID checks run instead of failing early on TokenHasRestrictions.
    HANDLE baselineFiltered = nullptr;
    ASSERT_TRUE(CreateRestrictedToken(rawSelfToken, 0, 0, nullptr, 0, nullptr, 0, nullptr, &baselineFiltered) != FALSE);
    EXPECT_EQ(CallerTokenSubsumesTarget(baselineFiltered, baselineFiltered), !selfHasRestrictingSids) << "matched baseline positive control failed";
    if (privs->PrivilegeCount > 0) {
        LUID_AND_ATTRIBUTES delPriv = privs->Privileges[0];
        delPriv.Attributes = 0;
        HANDLE lessPrivToken = nullptr;
        ASSERT_TRUE(CreateRestrictedToken(rawSelfToken, 0, 0, nullptr, 1, &delPriv, 0, nullptr, &lessPrivToken) != FALSE);
        EXPECT_FALSE(CallerTokenSubsumesTarget(lessPrivToken, baselineFiltered))
            << "explicitly removing any privilege against matched baseline must fail CallerTokenSubsumesTarget";
        CloseHandle(lessPrivToken);
    }

    // Deny-only user SID or deny-only logon SID via CreateRestrictedToken(SidsToDisable) must fail CallerTokenSubsumesTarget.
    DWORD userLen = 0;
    GetTokenInformation(rawSelfToken, TokenUser, nullptr, 0, &userLen);
    ASSERT_GT(userLen, 0u);
    std::vector<BYTE> userBuf(userLen);
    ASSERT_TRUE(GetTokenInformation(rawSelfToken, TokenUser, userBuf.data(), userLen, &userLen) != FALSE);
    ExpectSubsumesRejectedWithDisabledSid(rawSelfToken, baselineFiltered, reinterpret_cast<const TOKEN_USER*>(userBuf.data())->User,
                                          "deny-only user SID caller must not subsume target");

    DWORD grpLen = 0;
    GetTokenInformation(rawSelfToken, TokenGroups, nullptr, 0, &grpLen);
    ASSERT_GT(grpLen, 0u);
    std::vector<BYTE> grpBuf(grpLen);
    ASSERT_TRUE(GetTokenInformation(rawSelfToken, TokenGroups, grpBuf.data(), grpLen, &grpLen) != FALSE);
    const auto* grps = reinterpret_cast<const TOKEN_GROUPS*>(grpBuf.data());
    for (DWORD i = 0; i < grps->GroupCount; ++i) {
        if ((grps->Groups[i].Attributes & SE_GROUP_LOGON_ID) != 0) {
            ExpectSubsumesRejectedWithDisabledSid(rawSelfToken, baselineFiltered, grps->Groups[i], "deny-only logon SID caller must not subsume target");
            break;
        }
    }
    CloseHandle(baselineFiltered);

    const ProcessSecurityContext selfSec = QueryProcessSecurityContext(GetCurrentProcess());
    EXPECT_TRUE(selfSec.valid);
    TOKEN_ELEVATION_TYPE rawElevType = TokenElevationTypeDefault;
    DWORD rawLen = sizeof(rawElevType);
    const bool gotElev = GetTokenInformation(rawSelfToken, TokenElevationType, &rawElevType, sizeof(rawElevType), &rawLen) != FALSE;
    const bool uacSplitSelf = gotElev && rawElevType == TokenElevationTypeLimited && !selfSec.isElevated;
    if (!IsTokenRestrictedOrFiltered(rawSelfToken) || (IsTokenRestricted(rawSelfToken) == FALSE && uacSplitSelf))
        EXPECT_FALSE(selfSec.isRestricted) << "ordinary standard, UAC-limited, or elevated process must not be marked restricted";
    else if (!selfSec.isAppContainer)
        EXPECT_TRUE(selfSec.isRestricted) << "filtered default/full-elevation runner must be marked restricted";
    CloseHandle(rawFilteredToken);
    CloseHandle(rawSelfToken);
}

TEST(ShellLaunchTest, ForegroundPermissionForShowModes)
{
    EXPECT_TRUE(ShouldGrantLaunchForeground(SW_SHOWNORMAL)) << "SW_SHOWNORMAL grants foreground activation";
    EXPECT_TRUE(ShouldGrantLaunchForeground(SW_SHOW)) << "SW_SHOW grants foreground activation";
    EXPECT_TRUE(ShouldGrantLaunchForeground(SW_SHOWDEFAULT)) << "SW_SHOWDEFAULT grants foreground activation";
    EXPECT_TRUE(ShouldGrantLaunchForeground(SW_SHOWMAXIMIZED)) << "SW_SHOWMAXIMIZED grants foreground activation";
    EXPECT_TRUE(ShouldGrantLaunchForeground(SW_RESTORE)) << "SW_RESTORE grants foreground activation";

    EXPECT_FALSE(ShouldGrantLaunchForeground(SW_HIDE)) << "SW_HIDE does not grant foreground activation";
    EXPECT_FALSE(ShouldGrantLaunchForeground(SW_SHOWNOACTIVATE)) << "SW_SHOWNOACTIVATE does not grant foreground activation";
    EXPECT_FALSE(ShouldGrantLaunchForeground(SW_SHOWNA)) << "SW_SHOWNA does not grant foreground activation";
    EXPECT_FALSE(ShouldGrantLaunchForeground(SW_SHOWMINNOACTIVE)) << "SW_SHOWMINNOACTIVE does not grant foreground activation";
    EXPECT_FALSE(ShouldGrantLaunchForeground(SW_MINIMIZE)) << "SW_MINIMIZE does not grant foreground activation";
    EXPECT_FALSE(ShouldGrantLaunchForeground(SW_SHOWMINIMIZED)) << "SW_SHOWMINIMIZED does not grant foreground activation";
    EXPECT_FALSE(ShouldGrantLaunchForeground(SW_FORCEMINIMIZE)) << "SW_FORCEMINIMIZE does not grant foreground activation";

    // Route blocked/invalid requests cleanly even when foreground-granting show mode is requested.
    LaunchRequest emptyReq;
    emptyReq.show = SW_SHOWNORMAL;
    const LaunchResult emptyRes = ShellLaunch(emptyReq);
    EXPECT_EQ(emptyRes.outcome, LaunchOutcome::Failed);
    EXPECT_EQ(emptyRes.error, static_cast<DWORD>(ERROR_INVALID_PARAMETER));
}

} // namespace
