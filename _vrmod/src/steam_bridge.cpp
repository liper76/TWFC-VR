// Standalone 32-bit Steamworks Spacewar (AppID 480) Lobby & P2P/Relay UDP Tunnel Sidecar for TWFC-VR.
// Lives in BinariesVR\steam_bridge\ with a 32-bit Steam_api.dll (NO old steamclient.dll!) so Steam_api.dll
// automatically loads the user's live Steam Client without touching TWFC.exe.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#include <algorithm>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "advapi32.lib")

struct TimerResGuard {
    TimerResGuard() { timeBeginPeriod(1); }
    ~TimerResGuard() { timeEndPeriod(1); }
};

namespace steam_abi {

typedef uint32_t AppId_t;
typedef uint64_t SteamAPICall_t;
typedef int32_t  HSteamUser;
typedef int32_t  HSteamPipe;

#pragma pack(push, 8)
class CSteamID {
public:
    uint64_t m_id;
    CSteamID() : m_id(0) {}
    CSteamID(uint64_t v) : m_id(v) {}
    uint64_t ConvertToUint64() const { return m_id; }
};

struct LobbyCreated_t {
    enum { k_iCallback = 513 };
    int32_t m_eResult;
    uint64_t m_ulSteamIDLobby;
};

struct LobbyMatchList_t {
    enum { k_iCallback = 510 };
    uint32_t m_nLobbiesMatching;
};

struct LobbyEnter_t {
    enum { k_iCallback = 504 };
    uint64_t m_ulSteamIDLobby;
    uint32_t m_rgfChatPermissions;
    bool m_bLocked;
    uint32_t m_EChatRoomEnterResponse;
};

struct P2PSessionRequest_t {
    enum { k_iCallback = 1202 };
    uint64_t m_steamIDRemote;
};

struct P2PSessionConnectFail_t {
    enum { k_iCallback = 1203 };
    uint64_t m_steamIDRemote;
    uint8_t m_eP2PSessionError;
};

struct P2PSessionState_t {
    uint8_t m_bConnectionActive;
    uint8_t m_bConnecting;
    uint8_t m_eP2PSessionError;
    uint8_t m_bUsingRelay;
    int32_t m_nBytesQueuedForSend;
    int32_t m_nPacketsQueuedForSend;
    uint32_t m_nRemoteIP;
    uint16_t m_nRemotePort;
};
#pragma pack(pop)

enum EP2PSend {
    k_EP2PSendUnreliable = 0,
    k_EP2PSendUnreliableNoDelay = 1,
    k_EP2PSendReliable = 2,
    k_EP2PSendReliableWithBuffering = 3,
};

enum ELobbyType {
    k_ELobbyTypePrivate = 0,
    k_ELobbyTypeFriendsOnly = 1,
    k_ELobbyTypePublic = 2,
    k_ELobbyTypeInvisible = 3,
};

enum ELobbyComparison {
    k_ELobbyComparisonEqualToOrLessThan = -2,
    k_ELobbyComparisonLessThan = -1,
    k_ELobbyComparisonEqual = 0,
    k_ELobbyComparisonGreaterThan = 1,
    k_ELobbyComparisonEqualToOrGreaterThan = 2,
    k_ELobbyComparisonNotEqual = 3,
};

enum ELobbyDistanceFilter {
    k_ELobbyDistanceFilterClose = 0,
    k_ELobbyDistanceFilterDefault = 1,
    k_ELobbyDistanceFilterFar = 2,
    k_ELobbyDistanceFilterWorldwide = 3,
};

class CCallbackBase {
public:
    CCallbackBase() : m_nCallbackFlags(0), m_iCallback(0) {}
    virtual void Run(void* pvParam) = 0;
    virtual void Run(void* pvParam, bool bIOFailure, SteamAPICall_t hSteamAPICall) = 0;
    virtual int GetCallbackSizeBytes() = 0;
protected:
    enum { k_ECallbackFlagsRegistered = 0x01 };
    uint8_t m_nCallbackFlags;
    int m_iCallback;
};

class ISteamUtils005 {
public:
    virtual uint32_t GetSecondsSinceAppActive() = 0;
    virtual uint32_t GetSecondsSinceComputerActive() = 0;
    virtual int GetConnectedUniverse() = 0;
    virtual uint32_t GetServerRealTime() = 0;
    virtual const char* GetIPCountry() = 0;
    virtual bool GetImageSize(int iImage, uint32_t* w, uint32_t* h) = 0;
    virtual bool GetImageRGBA(int iImage, uint8_t* dest, int sz) = 0;
    virtual bool GetCSERIPPort(uint32_t* ip, uint16_t* port) = 0;
    virtual uint8_t GetCurrentBatteryPower() = 0;
    virtual uint32_t GetAppID() = 0;
    virtual void SetOverlayNotificationPosition(int pos) = 0;
    virtual bool IsAPICallCompleted(SteamAPICall_t hSteamAPICall, bool* pbFailed) = 0;
    virtual int GetAPICallFailureReason(SteamAPICall_t hSteamAPICall) = 0;
    virtual bool GetAPICallResult(SteamAPICall_t hSteamAPICall, void* pCallback, int cubCallback, int iCallbackExpected, bool* pbFailed) = 0;
    virtual void RunFrame() = 0;
    virtual uint32_t GetIPCCallCount() = 0;
};

class ISteamUser016 {
public:
    virtual HSteamUser GetHSteamUser() = 0;
    virtual bool BLoggedOn() = 0;
    virtual CSteamID GetSteamID() = 0;
};

class ISteamFriends011 {
public:
    virtual const char* GetPersonaName() = 0;
    virtual void SetPersonaName(const char*) = 0;
    virtual int GetPersonaState() = 0;
    virtual int GetFriendCount(int) = 0;
    virtual CSteamID GetFriendByIndex(int, int) = 0;
    virtual int GetFriendRelationship(CSteamID) = 0;
    virtual int GetFriendPersonaState(CSteamID) = 0;
    virtual const char* GetFriendPersonaName(CSteamID) = 0;
    virtual bool GetFriendGamePlayed(CSteamID, void*) = 0;
    virtual const char* GetFriendPersonaNameHistory(CSteamID, int) = 0;
    virtual bool HasFriend(CSteamID, int) = 0;
    virtual int GetClanCount() = 0;
    virtual CSteamID GetClanByIndex(int) = 0;
    virtual const char* GetClanName(CSteamID) = 0;
    virtual const char* GetClanTag(CSteamID) = 0;
    virtual bool GetClanActivityCounts(CSteamID, int*, int*, int*) = 0;
    virtual SteamAPICall_t DownloadClanActivityCounts(CSteamID[], int) = 0;
    virtual int GetFriendCountFromSource(CSteamID) = 0;
    virtual CSteamID GetFriendFromSourceByIndex(CSteamID, int) = 0;
    virtual bool IsUserInSource(CSteamID, CSteamID) = 0;
    virtual void SetInGameVoiceSpeaking(CSteamID, bool) = 0;
    virtual void ActivateGameOverlay(const char* pchDialog) = 0;
    virtual void ActivateGameOverlayToUser(const char*, CSteamID) = 0;
    virtual void ActivateGameOverlayToWebPage(const char*) = 0;
    virtual void ActivateGameOverlayToStore(AppId_t) = 0;
    virtual void SetPlayedWith(CSteamID) = 0;
    virtual void ActivateGameOverlayInviteDialog(CSteamID steamIDLobby) = 0;
};

class ISteamMatchmaking009 {
public:
    virtual int GetFavoriteGameCount() = 0;
    virtual bool GetFavoriteGame(int, AppId_t*, uint32_t*, uint16_t*, uint16_t*, uint32_t*, uint32_t*) = 0;
    virtual int AddFavoriteGame(AppId_t, uint32_t, uint16_t, uint16_t, uint32_t, uint32_t) = 0;
    virtual bool RemoveFavoriteGame(AppId_t, uint32_t, uint16_t, uint16_t, uint32_t) = 0;
    virtual SteamAPICall_t RequestLobbyList() = 0;
    virtual void AddRequestLobbyListStringFilter(const char* key, const char* val, ELobbyComparison cmp) = 0;
    virtual void AddRequestLobbyListNumericalFilter(const char* key, int val, ELobbyComparison cmp) = 0;
    virtual void AddRequestLobbyListNearValueFilter(const char* key, int val) = 0;
    virtual void AddRequestLobbyListFilterSlotsAvailable(int slots) = 0;
    virtual void AddRequestLobbyListDistanceFilter(ELobbyDistanceFilter dist) = 0;
    virtual void AddRequestLobbyListResultCountFilter(int cMaxResults) = 0;
    virtual void AddRequestLobbyListCompatibleMembersFilter(CSteamID) = 0;
    virtual CSteamID GetLobbyByIndex(int iLobby) = 0;
    virtual SteamAPICall_t CreateLobby(ELobbyType eLobbyType, int cMaxMembers) = 0;
    virtual SteamAPICall_t JoinLobby(CSteamID steamIDLobby) = 0;
    virtual void LeaveLobby(CSteamID steamIDLobby) = 0;
    virtual bool InviteUserToLobby(CSteamID steamIDLobby, CSteamID steamIDInvitee) = 0;
    virtual int GetNumLobbyMembers(CSteamID steamIDLobby) = 0;
    virtual CSteamID GetLobbyMemberByIndex(CSteamID steamIDLobby, int iMember) = 0;
    virtual const char* GetLobbyData(CSteamID steamIDLobby, const char* pchKey) = 0;
    virtual bool SetLobbyData(CSteamID steamIDLobby, const char* pchKey, const char* pchValue) = 0;
    virtual int GetLobbyDataCount(CSteamID steamIDLobby) = 0;
    virtual bool GetLobbyDataByIndex(CSteamID, int, char*, int, char*, int) = 0;
    virtual bool DeleteLobbyData(CSteamID, const char*) = 0;
    virtual const char* GetLobbyMemberData(CSteamID, CSteamID, const char*) = 0;
    virtual void SetLobbyMemberData(CSteamID, const char*, const char*) = 0;
    virtual bool SendLobbyChatMsg(CSteamID, const void*, int) = 0;
    virtual int GetLobbyChatEntry(CSteamID, int, CSteamID*, void*, int, int*) = 0;
    virtual bool RequestLobbyData(CSteamID steamIDLobby) = 0;
    virtual void SetLobbyGameServer(CSteamID, uint32_t, uint16_t, CSteamID) = 0;
    virtual bool GetLobbyGameServer(CSteamID, uint32_t*, uint16_t*, CSteamID*) = 0;
    virtual bool SetLobbyMemberLimit(CSteamID, int) = 0;
    virtual int GetLobbyMemberLimit(CSteamID steamIDLobby) = 0;
    virtual bool SetLobbyType(CSteamID, ELobbyType) = 0;
    virtual bool SetLobbyJoinable(CSteamID, bool) = 0;
    virtual CSteamID GetLobbyOwner(CSteamID steamIDLobby) = 0;
    virtual bool SetLobbyOwner(CSteamID, CSteamID) = 0;
    virtual bool SetLinkedLobby(CSteamID, CSteamID) = 0;
};

class ISteamNetworking005 {
public:
    virtual bool SendP2PPacket(CSteamID steamIDRemote, const void* pubData, uint32_t cubData, EP2PSend eP2PSendType, int iVirtualPort) = 0;
    virtual bool IsP2PPacketAvailable(uint32_t* pcubMsgSize, int iVirtualPort) = 0;
    virtual bool ReadP2PPacket(void* pubDest, uint32_t cubDest, uint32_t* pcubMsgSize, CSteamID* psteamIDRemote, int iVirtualPort) = 0;
    virtual bool AcceptP2PSessionWithUser(CSteamID steamIDRemote) = 0;
    virtual bool CloseP2PSessionWithUser(CSteamID steamIDRemote) = 0;
    virtual bool CloseP2PChannelWithUser(CSteamID steamIDRemote, int iVirtualPort) = 0;
    virtual bool GetP2PSessionState(CSteamID steamIDRemote, P2PSessionState_t* pConnectionState) = 0;
    virtual bool AllowP2PPacketRelay(bool bAllow) = 0;
};

#pragma pack(push, 8)
struct CallbackMsg_t {
    HSteamUser m_hSteamUser;
    int m_iCallback;
    uint8_t* m_pubParam;
    int m_cubParam;
};
#pragma pack(pop)

class ISteamClient012 {
public:
    virtual HSteamPipe CreateSteamPipe() = 0;
    virtual bool BReleaseSteamPipe(HSteamPipe hSteamPipe) = 0;
    virtual HSteamUser ConnectToGlobalUser(HSteamPipe hSteamPipe) = 0;
    virtual HSteamUser CreateLocalUser(HSteamPipe* phSteamPipe, int eAccountType) = 0;
    virtual void ReleaseUser(HSteamPipe hSteamPipe, HSteamUser hUser) = 0;
    virtual ISteamUser016* GetISteamUser(HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char* ver) = 0;
    virtual void* GetISteamGameServer(HSteamUser, HSteamPipe, const char*) = 0;
    virtual void SetLocalIPBinding(uint32_t, uint16_t) = 0;
    virtual ISteamFriends011* GetISteamFriends(HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char* ver) = 0;
    virtual ISteamUtils005* GetISteamUtils(HSteamPipe hSteamPipe, const char* ver) = 0;
    virtual ISteamMatchmaking009* GetISteamMatchmaking(HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char* ver) = 0;
    virtual void* GetISteamMatchmakingServers(HSteamUser, HSteamPipe, const char*) = 0;
    virtual void* GetISteamGenericInterface(HSteamUser, HSteamPipe, const char*) = 0;
    virtual void* GetISteamUserStats(HSteamUser, HSteamPipe, const char*) = 0;
    virtual void* GetISteamGameServerStats(HSteamUser, HSteamPipe, const char*) = 0;
    virtual void* GetISteamApps(HSteamUser, HSteamPipe, const char*) = 0;
    virtual ISteamNetworking005* GetISteamNetworking(HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char* ver) = 0;
    virtual void* GetISteamRemoteStorage(HSteamUser, HSteamPipe, const char*) = 0;
    virtual void* GetISteamScreenshots(HSteamUser, HSteamPipe, const char*) = 0;
    virtual void RunFrame() = 0;
    virtual uint32_t GetIPCCallCount() = 0;
    virtual void SetWarningMessageHook(void*) = 0;
    virtual bool BShutdownIfAllPipesClosed() = 0;
};

} // namespace steam_abi

using namespace steam_abi;

struct SteamApiDll {
    HMODULE mod = nullptr;
    bool directMode = false;
    HMODULE directMod = nullptr;
    ISteamClient012* directClient = nullptr;
    HSteamPipe directPipe = 0;
    HSteamUser directUserH = 0;
    ISteamMatchmaking009* directMM = nullptr;
    ISteamNetworking005* directNet = nullptr;
    ISteamFriends011* directFriends = nullptr;
    ISteamUser016* directUser = nullptr;
    ISteamUtils005* directUtils = nullptr;
    bool(__cdecl* fnBGetCallback)(HSteamPipe, CallbackMsg_t*) = nullptr;
    void(__cdecl* fnFreeLastCallback)(HSteamPipe) = nullptr;
    std::vector<std::pair<CCallbackBase*, int>> directCbs;

    bool Load(const wchar_t* path) {
        mod = LoadLibraryW(path);
        if (!mod) return false;
        fnInit = (decltype(fnInit))GetProcAddress(mod, "SteamAPI_Init");
        fnRunCallbacks = (decltype(fnRunCallbacks))GetProcAddress(mod, "SteamAPI_RunCallbacks");
        fnShutdown = (decltype(fnShutdown))GetProcAddress(mod, "SteamAPI_Shutdown");
        fnRegisterCallback = (decltype(fnRegisterCallback))GetProcAddress(mod, "SteamAPI_RegisterCallback");
        fnUnregisterCallback = (decltype(fnUnregisterCallback))GetProcAddress(mod, "SteamAPI_UnregisterCallback");
        fnMatchmaking = (decltype(fnMatchmaking))GetProcAddress(mod, "SteamMatchmaking");
        fnNetworking = (decltype(fnNetworking))GetProcAddress(mod, "SteamNetworking");
        fnFriends = (decltype(fnFriends))GetProcAddress(mod, "SteamFriends");
        fnUser = (decltype(fnUser))GetProcAddress(mod, "SteamUser");
        fnUtils = (decltype(fnUtils))GetProcAddress(mod, "SteamUtils");
        if (!(fnInit && fnRunCallbacks && fnShutdown && fnRegisterCallback && fnUnregisterCallback &&
              fnMatchmaking && fnNetworking && fnFriends && fnUser && fnUtils)) {
            UnloadSteamApi();
            return false;
        }
        return true;
    }

    void UnloadSteamApi() {
        if (mod) {
            FreeLibrary(mod);
            mod = nullptr;
        }
        fnInit = nullptr;
        fnRunCallbacks = nullptr;
        fnShutdown = nullptr;
        fnRegisterCallback = nullptr;
        fnUnregisterCallback = nullptr;
        fnMatchmaking = nullptr;
        fnNetworking = nullptr;
        fnFriends = nullptr;
        fnUser = nullptr;
        fnUtils = nullptr;
    }

    bool LoadDirect(const wchar_t* steamClientDllPath) {
        directMod = LoadLibraryExW(steamClientDllPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!directMod) return false;
        auto createIface = (void*(__cdecl*)(const char*, int*))GetProcAddress(directMod, "CreateInterface");
        fnBGetCallback = (decltype(fnBGetCallback))GetProcAddress(directMod, "Steam_BGetCallback");
        fnFreeLastCallback = (decltype(fnFreeLastCallback))GetProcAddress(directMod, "Steam_FreeLastCallback");
        if (!createIface || !fnBGetCallback || !fnFreeLastCallback) {
            CleanupDirect();
            return false;
        }
        int rc = 0;
        directClient = (ISteamClient012*)createIface("SteamClient012", &rc);
        if (!directClient) {
            CleanupDirect();
            return false;
        }
        directPipe = directClient->CreateSteamPipe();
        if (!directPipe) {
            CleanupDirect();
            return false;
        }
        directUserH = directClient->ConnectToGlobalUser(directPipe);
        if (!directUserH) {
            CleanupDirect();
            return false;
        }
        directUser = directClient->GetISteamUser(directUserH, directPipe, "SteamUser016");
        directFriends = directClient->GetISteamFriends(directUserH, directPipe, "SteamFriends011");
        directUtils = directClient->GetISteamUtils(directPipe, "SteamUtils005");
        directMM = directClient->GetISteamMatchmaking(directUserH, directPipe, "SteamMatchMaking009");
        directNet = directClient->GetISteamNetworking(directUserH, directPipe, "SteamNetworking005");
        if (!directUser || !directFriends || !directUtils || !directMM || !directNet ||
            directUser->GetSteamID().ConvertToUint64() == 0) {
            CleanupDirect();
            return false;
        }
        directMode = true;
        return true;
    }

    bool Init() { return fnInit ? fnInit() : false; }

    void RunCallbacks() {
        if (!directMode) {
            if (fnRunCallbacks) fnRunCallbacks();
            return;
        }
        if (!directPipe || !fnBGetCallback || !fnFreeLastCallback) return;
        CallbackMsg_t msg = {};
        for (int n = 0; n < 256 && fnBGetCallback(directPipe, &msg); ++n) {
            for (size_t i = 0; i < directCbs.size(); ++i) {
                if (directCbs[i].first && directCbs[i].second == msg.m_iCallback) {
                    directCbs[i].first->Run(msg.m_pubParam);
                }
            }
            fnFreeLastCallback(directPipe);
        }
    }

    void RegisterCallback(CCallbackBase* cb, int id) {
        if (!directMode) {
            if (fnRegisterCallback) fnRegisterCallback(cb, id);
            return;
        }
        if (!cb) return;
        for (auto& e : directCbs) {
            if (e.first == cb) { e.second = id; return; }
        }
        directCbs.emplace_back(cb, id);
    }

    void UnregisterCallback(CCallbackBase* cb) {
        if (!directMode) {
            if (fnUnregisterCallback) fnUnregisterCallback(cb);
            return;
        }
        directCbs.erase(
            std::remove_if(directCbs.begin(), directCbs.end(),
                           [cb](const std::pair<CCallbackBase*, int>& e) { return e.first == cb; }),
            directCbs.end());
    }

    void Shutdown() {
        if (!directMode) {
            if (fnShutdown) fnShutdown();
            UnloadSteamApi();
            return;
        }
        CleanupDirect();
    }

    ISteamMatchmaking009* Matchmaking() { return directMode ? directMM : (fnMatchmaking ? fnMatchmaking() : nullptr); }
    ISteamNetworking005* Networking() { return directMode ? directNet : (fnNetworking ? fnNetworking() : nullptr); }
    ISteamFriends011* Friends() { return directMode ? directFriends : (fnFriends ? fnFriends() : nullptr); }
    ISteamUser016* User() { return directMode ? directUser : (fnUser ? fnUser() : nullptr); }
    ISteamUtils005* Utils() { return directMode ? directUtils : (fnUtils ? fnUtils() : nullptr); }

private:
    bool(__cdecl* fnInit)() = nullptr;
    void(__cdecl* fnRunCallbacks)() = nullptr;
    void(__cdecl* fnShutdown)() = nullptr;
    void(__cdecl* fnRegisterCallback)(CCallbackBase*, int) = nullptr;
    void(__cdecl* fnUnregisterCallback)(CCallbackBase*) = nullptr;
    ISteamMatchmaking009*(__cdecl* fnMatchmaking)() = nullptr;
    ISteamNetworking005*(__cdecl* fnNetworking)() = nullptr;
    ISteamFriends011*(__cdecl* fnFriends)() = nullptr;
    ISteamUser016*(__cdecl* fnUser)() = nullptr;
    ISteamUtils005*(__cdecl* fnUtils)() = nullptr;

    void CleanupDirect() {
        if (directClient) {
            if (directPipe && directUserH) directClient->ReleaseUser(directPipe, directUserH);
            if (directPipe) directClient->BReleaseSteamPipe(directPipe);
            directClient->BShutdownIfAllPipesClosed();
        }
        directMode = false;
        directCbs.clear();
        directClient = nullptr;
        directPipe = 0;
        directUserH = 0;
        directMM = nullptr;
        directNet = nullptr;
        directFriends = nullptr;
        directUser = nullptr;
        directUtils = nullptr;
        fnBGetCallback = nullptr;
        fnFreeLastCallback = nullptr;
        if (directMod) {
            FreeLibrary(directMod);
            directMod = nullptr;
        }
    }
};

static SteamApiDll g_api;
static FILE* g_log = nullptr;
static int g_appId = 480;
static int g_ctrlPort = 27780;
static int g_gamePort = 7777;
static int g_tunnelPort = 27788;
static int g_posePort = 27781;
static std::string g_authToken;

static void BridgeLog(const char* fmt, ...)
{
    if (!g_log) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

enum Role { kIdle = 0, kHost = 1, kClient = 2 };

struct PeerSock {
    SOCKET sock = INVALID_SOCKET;
    DWORD lastActive = 0;
    bool established = false;
};

struct BridgeState {
    bool steamOk = false;
    uint64_t myId = 0;
    std::string myName;
    Role role = kIdle;
    uint64_t lobbyId = 0;
    uint64_t hostId = 0;
    std::string hostMode;
    std::string hostMap;
    int maxPlayers = 4;

    std::map<uint64_t, PeerSock> hostPeers;
    SOCKET clientProxy = INVALID_SOCKET;
    sockaddr_in clientGameAddr = {};
    bool clientGameAddrKnown = false;
    bool clientEstablished = false;

    SOCKET poseSock = INVALID_SOCKET;
    sockaddr_in poseClientAddr = {};
    bool poseClientKnown = false;
    uint64_t poseTx = 0;
    uint64_t poseRx = 0;

    uint64_t txPkts = 0;
    uint64_t rxPkts = 0;
} g_st;

static bool IsLobbyMember(uint64_t sid)
{
    if (!g_st.steamOk || !g_st.lobbyId || !sid || sid == g_st.myId) return false;
    ISteamMatchmaking009* mm = g_api.Matchmaking();
    int nm = mm->GetNumLobbyMembers(CSteamID(g_st.lobbyId));
    for (int i = 0; i < nm; ++i)
        if (mm->GetLobbyMemberByIndex(CSteamID(g_st.lobbyId), i).ConvertToUint64() == sid) return true;
    return false;
}

class P2PReqCb : public CCallbackBase {
public:
    void Run(void* pvParam) override {
        if (!pvParam) return;
        const P2PSessionRequest_t* r = (const P2PSessionRequest_t*)pvParam;
        bool allow = (g_st.role == kHost && IsLobbyMember(r->m_steamIDRemote)) ||
                     (g_st.role == kClient && r->m_steamIDRemote == g_st.hostId);
        if (allow) {
            g_api.Networking()->AcceptP2PSessionWithUser(CSteamID(r->m_steamIDRemote));
            BridgeLog("P2P: accepted session from %llu", (unsigned long long)r->m_steamIDRemote);
        } else {
            BridgeLog("P2P: rejected unauthorized session request from %llu", (unsigned long long)r->m_steamIDRemote);
        }
    }
    void Run(void* pvParam, bool, SteamAPICall_t) override { Run(pvParam); }
    int GetCallbackSizeBytes() override { return sizeof(P2PSessionRequest_t); }
} g_p2pReqCb;

static void CloseTunnelSockets()
{
    for (auto& kv : g_st.hostPeers) {
        if (g_st.steamOk) g_api.Networking()->CloseP2PSessionWithUser(CSteamID(kv.first));
        if (kv.second.sock != INVALID_SOCKET) closesocket(kv.second.sock);
    }
    g_st.hostPeers.clear();
    if (g_st.clientProxy != INVALID_SOCKET) {
        if (g_st.steamOk && g_st.hostId) g_api.Networking()->CloseP2PSessionWithUser(CSteamID(g_st.hostId));
        closesocket(g_st.clientProxy);
        g_st.clientProxy = INVALID_SOCKET;
    }
    g_st.clientGameAddrKnown = false;
    g_st.clientEstablished = false;
}

static void LeaveCurrentLobby()
{
    CloseTunnelSockets();
    if (g_st.steamOk && g_st.lobbyId) {
        g_api.Matchmaking()->LeaveLobby(CSteamID(g_st.lobbyId));
        BridgeLog("Lobby: left %llu", (unsigned long long)g_st.lobbyId);
    }
    g_st.lobbyId = 0;
    g_st.hostId = 0;
    g_st.role = kIdle;
}

static SOCKET MakeNonBlockUdp(uint16_t bindPort)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL connReset = FALSE;
    DWORD bytesRet = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &connReset, sizeof(connReset), nullptr, 0, &bytesRet, nullptr, nullptr);
    int rcvBuf = 256 * 1024, sndBuf = 256 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&rcvBuf, sizeof(rcvBuf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char*)&sndBuf, sizeof(sndBuf));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(bindPort);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (bind(s, (const sockaddr*)&a, sizeof(a)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

template <typename T>
static bool WaitApiCall(SteamAPICall_t call, T& outResult, int timeoutMs = 6000)
{
    if (!call) return false;
    ISteamUtils005* u = g_api.Utils();
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < (DWORD)timeoutMs) {
        g_api.RunCallbacks();
        bool failed = false;
        if (u->IsAPICallCompleted(call, &failed)) {
            if (failed) return false;
            bool fail2 = false;
            if (u->GetAPICallResult(call, &outResult, sizeof(T), T::k_iCallback, &fail2) && !fail2)
                return true;
            return false;
        }
        Sleep(10);
    }
    return false;
}

static std::string SanitizeToken(const char* s)
{
    std::string out;
    if (!s) return "";
    for (; *s; s++) {
        char c = *s;
        if (c == '"' || c == '\r' || c == '\n') out += '_';
        else out += c;
    }
    return out;
}

static std::string BuildStatusLine(const char* prefix = "OK")
{
    ISteamMatchmaking009* mm = g_st.steamOk ? g_api.Matchmaking() : nullptr;
    int mem = (mm && g_st.lobbyId) ? mm->GetNumLobbyMembers(CSteamID(g_st.lobbyId)) : 0;
    int maxM = (mm && g_st.lobbyId) ? mm->GetLobbyMemberLimit(CSteamID(g_st.lobbyId)) : g_st.maxPlayers;
    if (maxM <= 0) maxM = g_st.maxPlayers;
    const char* rStr = g_st.role == kHost ? "HOST" : g_st.role == kClient ? "CLIENT" : "IDLE";
    char buf[512];
    _snprintf_s(buf, _TRUNCATE,
        "%s online=%d appid=%d name=\"%s\" steamid=%llu role=%s lobby=%llu members=%d/%d peers=%d tx=%llu rx=%llu ptx=%llu prx=%llu",
        prefix, g_st.steamOk ? 1 : 0, g_appId, SanitizeToken(g_st.myName.c_str()).c_str(),
        (unsigned long long)g_st.myId, rStr, (unsigned long long)g_st.lobbyId, mem, maxM,
        g_st.role == kHost ? (int)g_st.hostPeers.size() : (g_st.clientGameAddrKnown ? 1 : 0),
        (unsigned long long)g_st.txPkts, (unsigned long long)g_st.rxPkts,
        (unsigned long long)g_st.poseTx, (unsigned long long)g_st.poseRx);
    return buf;
}

static void RelayCh2ToLobbyMembers(ISteamNetworking005* net, const void* data, uint32_t sz, EP2PSend how, uint64_t skipSid)
{
    if (!g_st.lobbyId) return;
    ISteamMatchmaking009* mm = g_api.Matchmaking();
    int nm = mm->GetNumLobbyMembers(CSteamID(g_st.lobbyId));
    for (int i = 0; i < nm; ++i) {
        CSteamID m = mm->GetLobbyMemberByIndex(CSteamID(g_st.lobbyId), i);
        uint64_t mid = m.ConvertToUint64();
        if (mid && mid != g_st.myId && mid != skipSid) {
            net->SendP2PPacket(m, data, sz, how, 2);
            g_st.poseTx++;
        }
    }
}

static void PumpTunnel()
{
    if (!g_st.steamOk || g_st.role == kIdle) return;
    ISteamNetworking005* net = g_api.Networking();
    uint8_t buf[2048];
    uint32_t msgSz = 0;
    CSteamID sender;
    DWORD now = GetTickCount();

    // 1) Steam P2P -> local UDP
    for (int lim0 = 0; lim0 < 128 && net->IsP2PPacketAvailable(&msgSz, 0); ++lim0) {
        if (net->ReadP2PPacket(buf, sizeof(buf), &msgSz, &sender, 0) && msgSz > 0 && msgSz <= 1500) {
            uint64_t sid = sender.ConvertToUint64();
            if (g_st.role == kHost) {
                if (!IsLobbyMember(sid)) continue;
                auto it = g_st.hostPeers.find(sid);
                if (it == g_st.hostPeers.end()) {
                    if (g_st.hostPeers.size() >= 16) continue;
                    SOCKET ps = MakeNonBlockUdp(0);
                    if (ps == INVALID_SOCKET) continue;
                    it = g_st.hostPeers.emplace(sid, PeerSock{ ps, now }).first;
                    BridgeLog("P2P: mapped remote client %llu -> local UDP socket", (unsigned long long)sid);
                }
                g_st.rxPkts++;
                it->second.lastActive = now;
                it->second.established = true;
                sockaddr_in dst = {};
                dst.sin_family = AF_INET;
                dst.sin_port = htons((uint16_t)g_gamePort);
                inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
                sendto(it->second.sock, (const char*)buf, (int)msgSz, 0, (const sockaddr*)&dst, sizeof(dst));
            } else if (g_st.role == kClient && g_st.clientProxy != INVALID_SOCKET && g_st.clientGameAddrKnown) {
                if (sid != g_st.hostId) continue;
                g_st.rxPkts++;
                g_st.clientEstablished = true;
                sendto(g_st.clientProxy, (const char*)buf, (int)msgSz, 0,
                       (const sockaddr*)&g_st.clientGameAddr, sizeof(g_st.clientGameAddr));
            }
        }
    }

    // 2) Local UDP -> Steam P2P
    if (g_st.role == kHost) {
        for (auto it = g_st.hostPeers.begin(); it != g_st.hostPeers.end();) {
            for (int n = 0; n < 32; n++) {
                sockaddr_in from = {}; int flen = sizeof(from);
                int r = recvfrom(it->second.sock, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &flen);
                if (r <= 0) break;
                if (ntohl(from.sin_addr.s_addr) != INADDR_LOOPBACK || ntohs(from.sin_port) != (uint16_t)g_gamePort) continue;
                it->second.lastActive = now;
                const EP2PSend how = (r <= 1180)
                    ? (it->second.established ? k_EP2PSendUnreliableNoDelay : k_EP2PSendUnreliable)
                    : k_EP2PSendReliable;
                net->SendP2PPacket(CSteamID(it->first), buf, (uint32_t)r, how, 0);
                g_st.txPkts++;
            }
            if (now - it->second.lastActive > 60000) {
                net->CloseP2PSessionWithUser(CSteamID(it->first));
                closesocket(it->second.sock);
                BridgeLog("P2P: closed idle peer %llu", (unsigned long long)it->first);
                it = g_st.hostPeers.erase(it);
            } else {
                ++it;
            }
        }
    } else if (g_st.role == kClient && g_st.clientProxy != INVALID_SOCKET && g_st.hostId) {
        for (int n = 0; n < 64; n++) {
            sockaddr_in from = {}; int flen = sizeof(from);
            int r = recvfrom(g_st.clientProxy, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &flen);
            if (r <= 0) break;
            if (ntohl(from.sin_addr.s_addr) != INADDR_LOOPBACK) continue;
            g_st.clientGameAddr = from;
            g_st.clientGameAddrKnown = true;
            const EP2PSend how = (r <= 1180)
                ? (g_st.clientEstablished ? k_EP2PSendUnreliableNoDelay : k_EP2PSendUnreliable)
                : k_EP2PSendReliable;
            net->SendP2PPacket(CSteamID(g_st.hostId), buf, (uint32_t)r, how, 0);
            g_st.txPkts++;
        }
    }

    // 3) Steam P2P Channel 2 (VR IK Pose Sync 124 B 'TVRP', host migration 96 B 'TVRM', prop sync 68 B 'TVRO',
    //    boss state 132 B 'TVRB', boss shot VFX 64 B 'TVRS', boss QTE input 24 B 'TVRI') <-> local UDP poseSock
    for (int lim2 = 0; lim2 < 32 && net->IsP2PPacketAvailable(&msgSz, 2); ++lim2) {
        if (net->ReadP2PPacket(buf, sizeof(buf), &msgSz, &sender, 2)) {
            const uint32_t magic = (msgSz >= 4) ? *(uint32_t*)buf : 0u;
            const bool isPose   = (msgSz == 124 && magic == 0x50525654u);
            const bool isMigr   = (msgSz == 96  && magic == 0x4D525654u);
            const bool isProp   = (msgSz == 68  && magic == 0x4F525654u);
            const bool isBoss   = (msgSz == 132 && magic == 0x42525654u);
            const bool isShot   = (msgSz == 64  && magic == 0x53525654u);
            const bool isBossIn = (msgSz == 24  && magic == 0x49525654u);
            if (!isPose && !isMigr && !isProp && !isBoss && !isShot && !isBossIn) continue;
            if ((isBoss || isShot) && g_st.role != kClient) continue;   // host-authoritative only
            if (isBossIn && g_st.role != kHost) continue;               // client -> host only
            uint64_t sid = sender.ConvertToUint64();
            if (g_st.role == kHost && !IsLobbyMember(sid)) continue;
            if (g_st.role == kClient && sid != g_st.hostId) continue;
            if (g_st.role == kHost) memcpy(buf + 8, &sid, sizeof(sid));   // authoritative Steam senderId
            g_st.poseRx++;
            if (g_st.poseSock != INVALID_SOCKET && g_st.poseClientKnown) {
                sendto(g_st.poseSock, (const char*)buf, (int)msgSz, 0,
                       (const sockaddr*)&g_st.poseClientAddr, sizeof(g_st.poseClientAddr));
            }
            if ((isPose || isProp) && g_st.role == kHost) {   // heartbeats/boss packets belong to the host alone
                const EP2PSend how = (isProp && (buf[5] == 4 || buf[5] == 5)) ? k_EP2PSendReliable : k_EP2PSendUnreliableNoDelay;
                RelayCh2ToLobbyMembers(net, buf, msgSz, how, sid);
            }
        }
    }
    if (g_st.poseSock != INVALID_SOCKET) {
        for (int n = 0; n < 32; ++n) {
            sockaddr_in from = {}; int flen = sizeof(from);
            int r = recvfrom(g_st.poseSock, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &flen);
            if (r <= 0) break;
            if (ntohl(from.sin_addr.s_addr) != INADDR_LOOPBACK) continue;
            g_st.poseClientAddr = from;
            g_st.poseClientKnown = true;
            const uint32_t magic = (r >= 4) ? *(uint32_t*)buf : 0u;
            const bool isPose   = (r == 124 && magic == 0x50525654u);
            const bool isMigr   = (r == 96  && magic == 0x4D525654u);
            const bool isProp   = (r == 68  && magic == 0x4F525654u);
            const bool isBoss   = (r == 132 && magic == 0x42525654u);
            const bool isShot   = (r == 64  && magic == 0x53525654u);
            const bool isBossIn = (r == 24  && magic == 0x49525654u);
            if (isPose || isMigr || isProp || ((isBoss || isShot) && g_st.role == kHost) || (isBossIn && g_st.role == kClient)) {
                // hand-over plans, heartbeats, boss shockwave/endgame, QTE escape, and settled/reset prop states go reliable
                const bool bossReliable = isBoss && ((buf[5] >= 2) || ((buf[6] & 0x20u) != 0));
                const EP2PSend how = (isMigr || isBossIn || bossReliable || (isProp && (buf[5] == 4 || buf[5] == 5)))
                    ? k_EP2PSendReliable : k_EP2PSendUnreliableNoDelay;
                if (g_st.role == kHost) {
                    RelayCh2ToLobbyMembers(net, buf, (uint32_t)r, how, 0);
                } else if (g_st.role == kClient && g_st.hostId) {
                    net->SendP2PPacket(CSteamID(g_st.hostId), buf, (uint32_t)r, how, 2);
                    g_st.poseTx++;
                }
            }
        }
    }
}

static std::wstring ReadRegStr(HKEY root, const wchar_t* subkey, const wchar_t* valName)
{
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) return L"";
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD type = 0, sz = sizeof(buf) - sizeof(wchar_t);
    LSTATUS rc = RegQueryValueExW(hKey, valName, nullptr, &type, (LPBYTE)buf, &sz);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return L"";
    return buf;
}

static DWORD ReadRegDword(HKEY root, const wchar_t* subkey, const wchar_t* valName, DWORD defVal)
{
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) return defVal;
    DWORD val = defVal, type = 0, sz = sizeof(val);
    LSTATUS rc = RegQueryValueExW(hKey, valName, nullptr, &type, (LPBYTE)&val, &sz);
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS && type == REG_DWORD) ? val : defVal;
}

static bool TryInitDirectSteamClient()
{
    std::vector<std::wstring> candidates;
    auto pushCand = [&](std::wstring p) {
        if (p.empty()) return;
        for (wchar_t& c : p) if (c == L'/') c = L'\\';
        for (const auto& ex : candidates) {
            if (!_wcsicmp(ex.c_str(), p.c_str())) return;
        }
        candidates.push_back(p);
    };
    auto appendDll = [](std::wstring dir) -> std::wstring {
        if (dir.empty()) return L"";
        for (wchar_t& c : dir) if (c == L'/') c = L'\\';
        if (dir.back() != L'\\') dir += L'\\';
        return dir + L"steamclient.dll";
    };

    pushCand(ReadRegStr(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", L"SteamClientDll"));
    pushCand(appendDll(ReadRegStr(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath")));
    pushCand(appendDll(ReadRegStr(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath")));
    pushCand(appendDll(ReadRegStr(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath")));
    pushCand(L"C:\\Program Files (x86)\\Steam\\steamclient.dll");
    pushCand(L"C:\\Program Files\\Steam\\steamclient.dll");

    for (const auto& cand : candidates) {
        DWORD attr = GetFileAttributesW(cand.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (g_api.LoadDirect(cand.c_str())) {
            BridgeLog("Steam: connected directly via %ls", cand.c_str());
            return true;
        }
    }
    return false;
}

static bool InitSteam(const wchar_t* dir)
{
    wchar_t appTxt[MAX_PATH], dllPath[MAX_PATH];
    swprintf_s(appTxt, L"%lssteam_appid.txt", dir);
    FILE* f = _wfopen(appTxt, L"w");
    if (f) { fprintf(f, "%d\n", g_appId); fclose(f); }

    char appStr[32];
    _snprintf_s(appStr, _TRUNCATE, "%d", g_appId);
    SetEnvironmentVariableA("SteamAppId", appStr);
    SetEnvironmentVariableA("SteamGameId", appStr);
    SetEnvironmentVariableA("SteamOverlayGameId", appStr);

    bool apiOk = false;
    swprintf_s(dllPath, L"%lsSteam_api.dll", dir);
    if (g_api.Load(dllPath) && g_api.Init()) {
        apiOk = true;
    } else {
        g_api.UnloadSteamApi();
        swprintf_s(dllPath, L"%lssteam_api.dll", dir);
        if (g_api.Load(dllPath) && g_api.Init()) apiOk = true;
    }
    if (!apiOk) {
        g_api.UnloadSteamApi();
        const DWORD regPid = ReadRegDword(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", L"pid", 0);
        BridgeLog("Steam: SteamAPI_Init failed (ActiveProcess\\pid=%lu) - trying direct steamclient.dll fallback",
                  (unsigned long)regPid);
        if (!TryInitDirectSteamClient()) {
            BridgeLog("Steam: direct steamclient.dll fallback failed (is Steam client running?)");
            return false;
        }
    }
    g_st.steamOk = true;
    uint32_t actualApp = g_api.Utils()->GetAppID();
    if (actualApp) g_appId = (int)actualApp;
    CSteamID sid = g_api.User()->GetSteamID();
    g_st.myId = sid.ConvertToUint64();
    const char* pn = g_api.Friends()->GetPersonaName();
    g_st.myName = pn ? pn : "Player";
    g_api.Networking()->AllowP2PPacketRelay(true);
    g_api.RegisterCallback(&g_p2pReqCb, P2PSessionRequest_t::k_iCallback);
    BridgeLog("Steam: initialized AppID=%d user=\"%s\" steamid=%llu (%s)",
              g_appId, g_st.myName.c_str(), (unsigned long long)g_st.myId,
              g_api.directMode ? "direct_steamclient" : "steam_api");
    return true;
}

static std::string CmdHost(const char* mode, const char* map, int maxPlayers)
{
    if (!g_st.steamOk) return BuildStatusLine("ERR reason=no_steam");
    LeaveCurrentLobby();
    g_st.maxPlayers = std::max(2, std::min(maxPlayers, 16));
    ISteamMatchmaking009* mm = g_api.Matchmaking();
    SteamAPICall_t call = mm->CreateLobby(k_ELobbyTypePublic, g_st.maxPlayers);
    LobbyCreated_t res = {};
    if (!WaitApiCall(call, res, 7000) || res.m_eResult != 1 || !res.m_ulSteamIDLobby) {
        BridgeLog("Lobby: CreateLobby failed (result=%d)", res.m_eResult);
        return BuildStatusLine("ERR reason=create_failed");
    }
    g_st.lobbyId = res.m_ulSteamIDLobby;
    g_st.hostId = g_st.myId;
    g_st.role = kHost;
    g_st.hostMode = mode ? mode : "SV";
    g_st.hostMap = map ? map : "MP_ESC_BrokenHope_Base_m";
    mm->SetLobbyData(CSteamID(g_st.lobbyId), "game", "TWFC_VR");
    mm->SetLobbyData(CSteamID(g_st.lobbyId), "ver", "1");
    mm->SetLobbyData(CSteamID(g_st.lobbyId), "mode", g_st.hostMode.c_str());
    mm->SetLobbyData(CSteamID(g_st.lobbyId), "map", g_st.hostMap.c_str());
    mm->SetLobbyData(CSteamID(g_st.lobbyId), "host", g_st.myName.c_str());
    mm->SetLobbyJoinable(CSteamID(g_st.lobbyId), true);
    BridgeLog("Lobby: hosted %llu (mode=%s map=%s max=%d)",
              (unsigned long long)g_st.lobbyId, g_st.hostMode.c_str(), g_st.hostMap.c_str(), g_st.maxPlayers);
    return BuildStatusLine("OK");
}

static std::string CmdUpdate(const char* mode, const char* map, int maxPlayers)
{
    if (!g_st.steamOk) return BuildStatusLine("ERR reason=no_steam");
    if (g_st.role != kHost || !g_st.lobbyId) return BuildStatusLine("ERR reason=not_host");
    g_st.maxPlayers = std::max(2, std::min(maxPlayers, 16));
    g_st.hostMode = (mode && *mode) ? mode : g_st.hostMode;
    g_st.hostMap = (map && *map) ? map : g_st.hostMap;
    ISteamMatchmaking009* mm = g_api.Matchmaking();
    mm->SetLobbyData(CSteamID(g_st.lobbyId), "mode", g_st.hostMode.c_str());
    mm->SetLobbyData(CSteamID(g_st.lobbyId), "map", g_st.hostMap.c_str());
    mm->SetLobbyMemberLimit(CSteamID(g_st.lobbyId), g_st.maxPlayers);
    BridgeLog("Lobby: updated %llu in-place (mode=%s map=%s max=%d)",
              (unsigned long long)g_st.lobbyId, g_st.hostMode.c_str(), g_st.hostMap.c_str(), g_st.maxPlayers);
    return BuildStatusLine("OK");
}

static std::string CmdList()
{
    if (!g_st.steamOk) return BuildStatusLine("ERR reason=no_steam");
    ISteamMatchmaking009* mm = g_api.Matchmaking();
    mm->AddRequestLobbyListStringFilter("game", "TWFC_VR", k_ELobbyComparisonEqual);
    mm->AddRequestLobbyListDistanceFilter(k_ELobbyDistanceFilterWorldwide);
    mm->AddRequestLobbyListResultCountFilter(50);
    LobbyMatchList_t list = {};
    if (!WaitApiCall(mm->RequestLobbyList(), list, 7000)) {
        return BuildStatusLine("ERR reason=list_failed");
    }
    std::string out = BuildStatusLine("OK") + "\n";
    char hdr[64];
    _snprintf_s(hdr, _TRUNCATE, "LOBBIES count=%u\n", list.m_nLobbiesMatching);
    out += hdr;
    for (uint32_t i = 0; i < list.m_nLobbiesMatching && i < 50; i++) {
        CSteamID lid = mm->GetLobbyByIndex((int)i);
        uint64_t id = lid.ConvertToUint64();
        int mem = mm->GetNumLobbyMembers(lid);
        int maxM = mm->GetLobbyMemberLimit(lid);
        const char* mode = mm->GetLobbyData(lid, "mode");
        const char* map  = mm->GetLobbyData(lid, "map");
        const char* host = mm->GetLobbyData(lid, "host");
        const char* migr = mm->GetLobbyData(lid, "migr");   // the server's hand-over token (a successor's lobby)
        char ln[352];
        _snprintf_s(ln, _TRUNCATE, "L id=%llu members=%d/%d mode=%s map=%s migr=%lu host=\"%s\"\n",
                    (unsigned long long)id, mem, maxM,
                    SanitizeToken(mode && *mode ? mode : "?").c_str(),
                    SanitizeToken(map  && *map  ? map  : "?").c_str(),
                    migr && *migr ? strtoul(migr, nullptr, 10) : 0ul,
                    SanitizeToken(host && *host ? host : "?").c_str());
        out += ln;
    }
    return out;
}

static std::string JoinReply()
{
    return BuildStatusLine("OK") + " addr=127.0.0.1:" + std::to_string(g_tunnelPort);
}

static std::string CmdJoin(uint64_t lobbyId)
{
    if (!g_st.steamOk || !lobbyId) return BuildStatusLine("ERR reason=bad_arg");
    if (g_st.role == kClient && g_st.lobbyId == lobbyId && g_st.clientProxy != INVALID_SOCKET) {
        const uint64_t ownerId = g_api.Matchmaking()->GetLobbyOwner(CSteamID(g_st.lobbyId)).ConvertToUint64();
        if (ownerId) g_st.hostId = ownerId;
        g_st.clientGameAddrKnown = false;
        const char hello = 0;
        if (g_st.hostId) {
            g_api.Networking()->AcceptP2PSessionWithUser(CSteamID(g_st.hostId));
            g_api.Networking()->SendP2PPacket(CSteamID(g_st.hostId), &hello, 0, k_EP2PSendReliable, 1);
        }
        return JoinReply();
    }
    LeaveCurrentLobby();
    ISteamMatchmaking009* mm = g_api.Matchmaking();
    LobbyEnter_t enter = {};
    if (!WaitApiCall(mm->JoinLobby(CSteamID(lobbyId)), enter, 7000) || enter.m_EChatRoomEnterResponse != 1) {
        return BuildStatusLine("ERR reason=join_failed");
    }
    g_st.lobbyId = enter.m_ulSteamIDLobby;
    CSteamID owner = mm->GetLobbyOwner(CSteamID(g_st.lobbyId));
    g_st.hostId = owner.ConvertToUint64();
    if (!g_st.hostId) {
        LeaveCurrentLobby();
        return BuildStatusLine("ERR reason=no_owner");
    }
    g_st.clientProxy = MakeNonBlockUdp((uint16_t)g_tunnelPort);
    if (g_st.clientProxy == INVALID_SOCKET) {
        LeaveCurrentLobby();
        return BuildStatusLine("ERR reason=port_busy");
    }
    g_st.role = kClient;
    const char hello = 0;
    g_api.Networking()->AcceptP2PSessionWithUser(CSteamID(g_st.hostId));
    g_api.Networking()->SendP2PPacket(CSteamID(g_st.hostId), &hello, 0, k_EP2PSendReliable, 1);
    BridgeLog("Lobby: joined %llu (owner=%llu), UDP tunnel 127.0.0.1:%d",
              (unsigned long long)g_st.lobbyId, (unsigned long long)g_st.hostId, g_tunnelPort);
    return JoinReply();
}

static int RunSelfTest()
{
    printf("SelfTest: SteamAppID=%d SteamID=%llu Persona=\"%s\"\n",
           g_appId, (unsigned long long)g_st.myId, g_st.myName.c_str());
    if (!g_st.steamOk || g_appId != 480 || !g_st.myId) {
        printf("SelfTest: FAIL init\n");
        BridgeLog("SelfTest: FAIL init (exit 2)");
        return 2;
    }
    std::string h = CmdHost("SV", "MP_ESC_BrokenHope_Base_m", 4);
    printf("SelfTest HOST -> %s\n", h.c_str());
    if (h.rfind("OK ", 0) != 0 || !g_st.lobbyId) {
        BridgeLog("SelfTest: FAIL host (exit 3)");
        return 3;
    }
    // a new lobby's data reaches Steam's lobby search after a moment: look for it a few times
    char idNeedle[64];
    _snprintf_s(idNeedle, _TRUNCATE, "id=%llu", (unsigned long long)g_st.lobbyId);
    bool foundSelf = false;
    DWORD t0 = GetTickCount();
    for (int attempt = 1; attempt <= 6 && !foundSelf; attempt++) {
        DWORD wait = GetTickCount() + (attempt == 1 ? 1000 : 1500);
        while ((int)(wait - GetTickCount()) > 0) { g_api.RunCallbacks(); Sleep(15); }
        std::string l = CmdList();
        printf("SelfTest LIST %d ->\n%s\n", attempt, l.c_str());
        foundSelf = l.find(idNeedle) != std::string::npos;
        const size_t c = l.find("count=");
        BridgeLog("SelfTest: list %d after %lu ms: %s lobbies, own lobby %s", attempt, GetTickCount() - t0,
                  c == std::string::npos ? "?" : l.substr(c + 6, l.find('\n', c) - c - 6).c_str(),
                  foundSelf ? "found" : "not found");
    }
    printf("SelfTest foundOwnLobby=%d\n", foundSelf ? 1 : 0);
    BridgeLog("SelfTest: %s", foundSelf ? "PASS (exit 0)" : "FAIL own lobby not found (exit 4)");
    LeaveCurrentLobby();
    return foundSelf ? 0 : 4;
}

int wmain(int argc, wchar_t** argv)
{
    bool selfTest = false;
    DWORD parentPid = 0;
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--appid") && i + 1 < argc) g_appId = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--ctrl-port") && i + 1 < argc) g_ctrlPort = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--game-port") && i + 1 < argc) g_gamePort = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--tunnel-port") && i + 1 < argc) g_tunnelPort = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--pose-port") && i + 1 < argc) g_posePort = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--token") && i + 1 < argc) {
            const wchar_t* tw = argv[++i];
            for (; *tw && g_authToken.size() < 64; ++tw) g_authToken.push_back((char)*tw);
        }
        else if (!wcscmp(argv[i], L"--parent") && i + 1 < argc) parentPid = (DWORD)_wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--selftest")) selfTest = true;
    }
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    g_log = _wfopen((dir + L"steam_bridge.log").c_str(), L"w");

    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    TimerResGuard timerRes;

    InitSteam(dir.c_str());
    if (selfTest) {
        int rc = RunSelfTest();
        if (g_st.steamOk) { g_api.UnregisterCallback(&g_p2pReqCb); g_api.Shutdown(); }
        WSACleanup();
        if (g_log) fclose(g_log);
        return rc;
    }

    SOCKET ctrl = MakeNonBlockUdp((uint16_t)g_ctrlPort);
    if (ctrl == INVALID_SOCKET) {
        BridgeLog("Ctrl: failed to bind 127.0.0.1:%d", g_ctrlPort);
        if (g_st.steamOk) { g_api.UnregisterCallback(&g_p2pReqCb); g_api.Shutdown(); }
        WSACleanup();
        if (g_log) fclose(g_log);
        return 1;
    }
    g_st.poseSock = MakeNonBlockUdp((uint16_t)g_posePort);
    if (g_st.poseSock != INVALID_SOCKET) BridgeLog("Pose: VR IK ch2 relay bound on 127.0.0.1:%d", g_posePort);

    // the game that started us: we end with it (a killed / crashed game sends no QUIT, and an orphaned bridge would
    // hold the control port, so the next game's bridge could not start)
    HANDLE parent = parentPid ? OpenProcess(SYNCHRONIZE, FALSE, parentPid) : nullptr;
    BridgeLog("Ctrl: listening on 127.0.0.1:%d, game pid %lu%s", g_ctrlPort, parentPid,
              parentPid && !parent ? " (not found)" : "");
    bool running = true;
    DWORD lastCb = 0, lastParent = 0, lastSteamRetry = GetTickCount();
    char cmdBuf[1024];
    while (running) {
        DWORD now = GetTickCount();
        if (!g_st.steamOk && (now - lastSteamRetry >= 5000u)) {
            lastSteamRetry = now;
            InitSteam(dir.c_str());
        }
        if (parent && now - lastParent >= 500) {
            lastParent = now;
            if (WaitForSingleObject(parent, 0) == WAIT_OBJECT_0) {
                BridgeLog("Ctrl: the game (pid %lu) is gone: quitting", parentPid);
                break;
            }
        }
        const DWORD cbInt = (g_st.role != kIdle) ? 4u : 15u;
        if (g_st.steamOk && now - lastCb >= cbInt) {
            lastCb = now;
            g_api.RunCallbacks();
        }
        PumpTunnel();

        sockaddr_in from = {}; int flen = sizeof(from);
        int r = recvfrom(ctrl, cmdBuf, sizeof(cmdBuf) - 1, 0, (sockaddr*)&from, &flen);
        if (r > 0) {
            if (ntohl(from.sin_addr.s_addr) != INADDR_LOOPBACK) continue;
            cmdBuf[r] = 0;
            const char* cmdPtr = cmdBuf;
            if (!g_authToken.empty()) {
                std::string prefix = "AUTH " + g_authToken + " ";
                if (strncmp(cmdPtr, prefix.c_str(), prefix.size()) != 0) {
                    const char* err = "ERR reason=unauthorized";
                    sendto(ctrl, err, (int)strlen(err), 0, (const sockaddr*)&from, flen);
                    continue;
                }
                cmdPtr += prefix.size();
            }
            std::string resp;
            if (!strcmp(cmdPtr, "PING")) {
                resp = BuildStatusLine("OK");
            } else if (!strncmp(cmdPtr, "HOST ", 5)) {
                char md[32] = "SV", mp[64] = "MP_ESC_BrokenHope_Base_m"; int mx = 4;
                sscanf_s(cmdPtr + 5, "%31s %63s %d", md, (unsigned)sizeof(md), mp, (unsigned)sizeof(mp), &mx);
                resp = CmdHost(md, mp, mx);
            } else if (!strncmp(cmdPtr, "UPDATE ", 7)) {
                char md[32] = "SV", mp[64] = "MP_ESC_BrokenHope_Base_m"; int mx = 4;
                sscanf_s(cmdPtr + 7, "%31s %63s %d", md, (unsigned)sizeof(md), mp, (unsigned)sizeof(mp), &mx);
                resp = CmdUpdate(md, mp, mx);
            } else if (!strncmp(cmdPtr, "MIGR ", 5)) {
                // host migration: the hosted lobby carries the server's token, the old host's players find it by that
                if (g_st.steamOk && g_st.role == kHost && g_st.lobbyId) {
                    char tok[16];
                    _snprintf_s(tok, _TRUNCATE, "%lu", strtoul(cmdPtr + 5, nullptr, 10));
                    g_api.Matchmaking()->SetLobbyData(CSteamID(g_st.lobbyId), "migr", tok);
                    BridgeLog("Lobby: %llu hand-over token %s", (unsigned long long)g_st.lobbyId, tok);
                    resp = BuildStatusLine("OK");
                } else {
                    resp = BuildStatusLine("ERR reason=not_host");
                }
            } else if (!strcmp(cmdPtr, "LIST")) {
                resp = CmdList();
            } else if (!strncmp(cmdPtr, "JOIN ", 5)) {
                uint64_t lid = _strtoui64(cmdPtr + 5, nullptr, 10);
                resp = CmdJoin(lid);
            } else if (!strcmp(cmdPtr, "INVITE")) {
                if (g_st.steamOk && g_st.lobbyId) {
                    g_api.Friends()->ActivateGameOverlayInviteDialog(CSteamID(g_st.lobbyId));
                    resp = BuildStatusLine("OK");
                } else {
                    resp = BuildStatusLine("ERR reason=no_lobby");
                }
            } else if (!strcmp(cmdPtr, "LEAVE")) {
                LeaveCurrentLobby();
                resp = BuildStatusLine("OK");
            } else if (!strcmp(cmdPtr, "SELFTEST")) {
                int rc = RunSelfTest();
                resp = BuildStatusLine(rc == 0 ? "OK selftest=pass" : "ERR selftest=fail");
            } else if (!strcmp(cmdPtr, "QUIT")) {
                LeaveCurrentLobby();
                resp = "OK bye";
                running = false;
            } else {
                resp = "ERR reason=unknown_cmd";
            }
            sendto(ctrl, resp.c_str(), (int)resp.size(), 0, (const sockaddr*)&from, flen);
        } else {
            Sleep(g_st.role != kIdle ? 1 : 10);
        }
    }

    if (parent) CloseHandle(parent);
    closesocket(ctrl);
    if (g_st.poseSock != INVALID_SOCKET) {
        closesocket(g_st.poseSock);
        g_st.poseSock = INVALID_SOCKET;
    }
    LeaveCurrentLobby();
    if (g_st.steamOk) {
        g_api.UnregisterCallback(&g_p2pReqCb);
        g_api.Shutdown();
    }
    WSACleanup();
    if (g_log) fclose(g_log);
    return 0;
}
