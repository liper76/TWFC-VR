// Multiplayer, Co-op Campaign & Escalation session manager (IpDrv.TcpNetDriver + Steam Spacewar sidecar + LAN/IP)
#pragma once
#include <string>
#include <vector>
#include <stdint.h>

struct NetLobbyInfo {
    uint64_t lobbyId = 0;
    int members = 0;
    int maxMembers = 4;
    std::string mode;
    std::string map;
    std::string host;
    uint32_t migr = 0;      // the server's hand-over token (a successor's lobby), 0 none
};

enum NetServerSource { kSrvSteam = 0, kSrvLan = 1, kSrvSaved = 2 };

struct NetServerEntry {
    NetServerSource source = kSrvSteam;
    std::string id;         // "steam:<lobbyId>", "lan:<ip>:<port>", "saved:<ip>:<port>"
    std::string name;       // host persona or custom saved name
    std::string mode;       // "SV", "CP", "CCP", "TDM", "DM", "DOM", "CTF", "EXT", "KOTH", or ""
    std::string map;        // UE3 package name e.g. "MP_ESC_BrokenHope_Base_m", or ""
    std::string address;    // "ip:port" for LAN/Saved, empty for Steam
    uint64_t lobbyId = 0;   // Steam Spacewar lobby ID
    int players = 0;
    int maxPlayers = 0;
    int pingMs = -1;        // >= 0 measured UDP RTT ms, -1 = P2P / unprobed
    bool online = true;     // false for unprobed saved IP (still 1-click joinable)
    bool isLocalSelf = false;
    uint32_t migr = 0;      // the server's hand-over token once a successor's map is up (host migration), 0 none
};

struct NetUiState {
    bool bridgeOnline = false;
    bool busy = false;
    uint32_t appId = 480;
    bool tcpDriver = false;
    int gameNetMode = 0;      // 0=Standalone, 1=DedicatedServer, 2=ListenServer, 3=Client
    std::string steamName;
    uint64_t steamId = 0;
    std::string role;         // "IDLE", "HOST", "CLIENT"
    uint64_t lobbyId = 0;
    int members = 0;
    int maxMembers = 4;
    int peers = 0;
    uint64_t txPkts = 0, rxPkts = 0;
    int selMode = 0;          // index into WFC kModes[]
    int selMap = 0;           // index into Escalation / Co-op Campaign / PvP map table
    int selLobby = 0;
    std::vector<NetLobbyInfo> lobbies;
    int serverFilter = 0;     // 0=All, 1=Steam, 2=LAN, 3=Saved
    std::vector<NetServerEntry> servers;
    int countSteam = 0, countLan = 0, countSaved = 0;
    std::wstring noteRu;
    std::wstring noteEn;
    uint32_t version = 0;
};

void NetEarlyPatches();
void NetStart();
void NetShutdown();
bool NetTcpDriverEnabled();
bool NetSetTcpDriver(bool enable);
void NetHandleCommand(const char* args);

NetUiState NetGetUiState();
uint32_t NetUiVersion();
void NetUiStepMode(int dir);
void NetUiStepMap(int dir);
void NetUiStepLobby(int dir);
int NetUiModeByTag(const char* tag);
int NetUiMapCount(int modeIdx);
void NetUiSelect(int modeIdx, int mapIdx);
void NetUiHost();
void NetUiUpdateServer();
bool NetIsHostingServer();
std::string NetGetCurrentHostUrl();
void NetUiRefreshLobbies();
void NetUiRefreshServers();
void NetUiSetServerFilter(int filter);
bool NetUiConnectServer(const std::string& serverId);
bool NetUiConnectServerFiltered(int filteredIdx);
bool NetUiAddSavedServer(const std::string& addr, const std::string& name);
void NetUiJoinLobby();
void NetUiInvite();
void NetUiDirectJoin();
void NetUiLeave();
void NetMarkVoluntaryLeave(uint32_t durationMs = 5000);
// While set, Demonware DisconnectFront is suppressed even right after a menu A press (party lobby entry)
void NetProtectLobbyEntry(uint32_t durationMs);
std::wstring NetModeLabel(int modeIdx, bool en);
std::wstring NetMapLabel(int modeIdx, int mapIdx, bool en);
std::string NetMapPackage(int modeIdx, int mapIdx);   // "MP_ESC_BrokenHope_Base_m"
bool NetHasMapPackage(const char* pkg);
std::string NetModeTag(int modeIdx);                  // "SV", "TDM", ...
bool NetModeHasTeams(const std::string& modeTag);     // the TnVersusGame modes: the team choice (?Team=N) counts there
void NetJoinFailed();                                // netui: the server didn't answer a join, the connection was cancelled
void NetSetTeamPref(int team);                        // the lobby's "Switch team": 0 Autobots, 1 Decepticons, -1 the game's
int NetTeamPref();

// The host's own settings (netui: rows of the game's host settings screen, the pause menu's server control). The next
// NetUiHost / NetUiUpdateServer applies them; 0 = the mode's / the game's own.
struct NetHostOptions {
    int maxPlayers = 0;    // capped to the mode's own (kModes)
    int access = 0;        // 0 open: Steam lobby + LAN beacon + IP; 1 LAN + IP (no Steam lobby); 2 IP only (no beacon answer)
    int timeLimit = 0;     // minutes (?TimeLimit=), versus modes
    int pointsToWin = 0;   // ?PointsToWin=, versus modes
    int bossFaction = 0;   // DEST mode: 0 = Decepticon Destroyer vs Autobot Hunters, 1 = Autobot Destroyer vs Decepticon Hunters
    int bossSelection = 0; // DEST mode: 0 = Always Host, 1 = Boss Rotation
};
void NetSetHostOptions(const NetHostOptions& o);
NetHostOptions NetGetHostOptions();
int NetModeMaxPlayers(int modeIdx);           // the mode's own limit
bool NetModeIsEsc(int modeIdx);
bool NetModeIsPvp(int modeIdx);
bool NetModeIsBoss(int modeIdx);
bool NetModeIsListen(int modeIdx);
struct NetHostInfo {                          // the server this game runs (NetIsHostingServer)
    bool active = false;
    std::string modeTag, mapPkg;
    int maxPlayers = 0, access = 0, gamePort = 0, queryPort = 0;
    bool steamLobby = false;                  // a Steam lobby of ours lists it
    uint64_t lobbyId = 0;
};
NetHostInfo NetGetHostInfo();
void NetSetHostPlayerCount(int n);            // netui: the match's players, for the LAN beacon
int NetModeCount();
std::string NetConnectedServerIp();           // a client's server ("" through Steam)
void NetUiStopServer();                       // the host: the server ended for everyone (no hand-over)
// Host migration: the host names a random player (one whose game sends the heartbeat below) as its successor and
// sends the plan (mode, map, options, the server's token) to its clients each second. When the host leaves (or goes
// silent 6 s) the successor hosts the same server with the same token and the others find it by that token (the LAN
// beacon's migr=, the Steam lobby's "migr" tag) and join it: the server and its admin rights go on with the new host.
void NetMigrTick();                           // netui (game thread), once a second
uint64_t NetMigrSuccessor();                  // the host's current successor (0 none: leaving ends the server)
std::wstring NetMigrNote(bool en = false);    // the migration's status line ("" none)
void NetApplyLiveHostOptions();               // netui: max players / access applied to the running server at once
std::wstring NetFormatServerModeMap(const std::string& modeTag, const std::string& mapPkg, const std::string& fallbackAddr, bool en);

constexpr uint32_t kVrPoseMagic = 0x50525654u; // 'TVRP'
enum VrPoseFlags : uint8_t {
    kVrPoseHeadOk     = 1 << 0,
    kVrPoseLeftOk     = 1 << 1,
    kVrPoseRightOk    = 1 << 2,
    kVrPoseInVehicle  = 1 << 3,
    kVrPoseHasWeapon  = 1 << 4,
    kVrPoseWeaponLeft = 1 << 5,
    kVrPoseTightCol   = 1 << 6,
    kVrPoseClimbing   = 1 << 7,
};

constexpr size_t kVrPosePktV1Size = 124;

#pragma pack(push, 1)
struct VrNetPosePkt {
    uint32_t magic;
    uint8_t  version;
    uint8_t  flags;
    uint16_t seq;
    uint64_t senderId;
    uint32_t nameHash;
    float    pawnLoc[3];
    float    bodyYawRad;
    float    standEyeM;
    float    crouchFrac;
    float    headQ[4];
    float    handFromHeadM[2][3];
    float    handQ[2][4];
    uint8_t  fingerCurl[2][4];
    float    pelvisYawRad;
    float    chestYawRad;
};
#pragma pack(pop)
static_assert(sizeof(VrNetPosePkt) == 132, "VrNetPosePkt must be 132 bytes");

constexpr uint32_t kVrMigrMagic = 0x4D525654u; // 'TVRM'
enum VrMigrKind : uint8_t { kMigrPlan = 1, kMigrBeat = 2 };
enum VrMigrFlags : uint8_t { kMigrNow = 1 << 0, kMigrClosed = 1 << 1, kMigrSteam = 1 << 2 };

#pragma pack(push, 1)
struct VrNetMigrPkt {          // on the pose channel (UDP netPosePort / the bridge's Steam P2P channel 2)
    uint32_t magic;
    uint8_t  version;
    uint8_t  kind;             // kMigrPlan host -> clients, kMigrBeat client -> host
    uint8_t  flags;            // kMigrNow the host leaves now, kMigrClosed it ends the server, kMigrSteam a Steam lobby
    uint8_t  access;
    uint64_t senderId;         // offset 8 as in the pose packet: the host's bridge stamps a member's Steam id there
    uint32_t token;            // the server's lineage, kept by each successor
    uint32_t succIp;           // the successor's IPv4 as the host sees it (network order), 0 a Steam peer / none
    uint64_t succId;           // the successor's sender id, 0 none
    int16_t  maxPlayers;
    int16_t  timeLimit;
    int16_t  pointsToWin;
    uint16_t seq;
    char     mode[8];
    char     map[48];
};
#pragma pack(pop)
static_assert(sizeof(VrNetMigrPkt) == 96, "VrNetMigrPkt must be 96 bytes");

struct NetRemotePose {
    VrNetPosePkt prev;
    VrNetPosePkt curr;
    unsigned long prevTick = 0;
    unsigned long currTick = 0;
};

void NetPublishLocalVRPose(const VrNetPosePkt& pkt);
bool NetHasRemotePoses();
int  NetGetRemotePoses(NetRemotePose* out, int maxCount);
int  NetRemoteIkSimMode();   // 0=off, 1=wave, 2=crouch, 3=tall

constexpr uint32_t kVrPropMagic = 0x4F525654u; // 'TVRO'
enum VrPropState : uint8_t {
    kVrPropFly     = 1,
    kVrPropHeld    = 2,
    kVrPropThrown  = 3,
    kVrPropSettled = 4,
    kVrPropReset   = 5,
};
enum VrPropFlags : uint8_t {
    kVrPropFactory     = 1 << 0,
    kVrPropPhysX       = 1 << 1,
    kVrPropZeroRotRate = 1 << 2,
};

#pragma pack(push, 1)
struct VrNetPropPkt {
    uint32_t magic;        // 'TVRO'
    uint8_t  version;      // 1
    uint8_t  state;        // VrPropState
    uint16_t seq;
    uint64_t senderId;     // offset 8 (same as VrNetPosePkt & VrNetMigrPkt: host bridge stamps SteamID here)
    uint32_t propId;       // FNV-1a hash of actor name + class name
    uint32_t classHash;    // FNV-1a hash of actor class name (fallback for dynamic DroppedPickup/KActor)
    float    home[3];      // original spawn/home position before pull
    float    pos[3];       // current world Location
    float    vel[3];       // current world velocity (uu/s)
    int16_t  rot[3];       // UE3 FRotator (pitch, yaw, roll) truncated to 16-bit
    uint8_t  flags;        // VrPropFlags
    uint8_t  pad;
};
#pragma pack(pop)
static_assert(sizeof(VrNetPropPkt) == 68, "VrNetPropPkt must be 68 bytes");

struct NetRemoteProp {
    VrNetPropPkt prev;
    VrNetPropPkt curr;
    unsigned long prevTick = 0;
    unsigned long currTick = 0;
};

void NetPublishLocalProp(const VrNetPropPkt& pkt, bool important = false);
bool NetHasRemoteProps();
int  NetGetRemoteProps(NetRemoteProp* out, int maxCount);
void NetClearRemoteProps();
void NetTuneEngineRates(bool includeCdos = false);

constexpr uint32_t kVrBossMagic = 0x42525654u; // 'TVRB'
enum VrBossFlags : uint8_t {
    kVrBossAutobot      = 1 << 0,
    kVrBossInTank       = 1 << 1,
    kVrBossLaserCharge  = 1 << 2,
    kVrBossLaserFire    = 1 << 3,
    kVrBossEmPulse      = 1 << 4,
    kVrBossShockwave    = 1 << 5,
    kVrBossGrabbing     = 1 << 6,
    kVrBossRotation     = 1 << 7,
};

#pragma pack(push, 1)
struct VrNetBossPkt {
    uint32_t magic;            // 'TVRB'
    uint8_t  version;          // 1
    uint8_t  phase;            // BossPhase (0..4)
    uint8_t  flags;            // VrBossFlags
    uint8_t  armorIntactMask;  // bits 0..4 intact frontal armor plates
    uint64_t senderId;         // offset 8 (Steam P2P bridge stamps sender ID)
    uint32_t bossNameHash;     // FNV-1a lowercase PlayerName hash of Boss player
    uint32_t grabVictimHash;   // FNV-1a lowercase PlayerName hash of grabbed Hunter (0 if none)
    float    bossHp;
    float    bossMaxHp;
    float    bossShield;
    float    bossMaxShield;
    float    fuelCellHp;
    float    fuelCellMaxHp;
    float    timeRemSec;
    float    tankLockRemSec;
    float    turretYawRad;
    float    turretPitchRad;
    float    aimYawRad;
    float    aimPitchRad;
    float    cdLaser;
    float    cdEmPulse;
    float    cdShockwave;
    float    cdTransform;
    float    cdGrab;
    float    grabPos[3];
    uint8_t  huntersAlive;
    uint8_t  huntersTotal;
    uint8_t  armorPlateCount;
    uint8_t  roundCount;
    uint16_t seq;
    char     bossName[22];
};
#pragma pack(pop)
static_assert(sizeof(VrNetBossPkt) == 132, "VrNetBossPkt must be 132 bytes");

void NetPublishBossPacket(const VrNetBossPkt& pkt);
bool NetGetRemoteBossPacket(VrNetBossPkt& out, unsigned long* outTick = nullptr);
void NetClearRemoteBossPacket();
void NetMarkClientInMatch();
bool NetClientJoinedBossMode();

constexpr uint32_t kVrBossShotMagic = 0x53525654u; // 'TVRS'
#pragma pack(push, 1)
struct VrNetBossShotPkt {
    uint32_t magic;       // 'TVRS'
    uint8_t  version;     // 1
    uint8_t  kind;        // 0=RobotHeavyCannon, 1=BarrageGatling, 2=TankCannon
    uint16_t seq;
    uint64_t senderId;    // offset 8 (consistent with all ch2 packets)
    float    origin[3];   // world muzzle position (uu)
    float    target[3];   // world hit/aim point (uu)
    float    speed;       // projectile flight speed uu/s
    float    reserved[5]; // pad to 64 bytes
};
#pragma pack(pop)
static_assert(sizeof(VrNetBossShotPkt) == 64, "VrNetBossShotPkt must be 64 bytes");

void NetPublishBossShot(const VrNetBossShotPkt& pkt);
int  NetPopRemoteBossShots(VrNetBossShotPkt* out, int maxCount);

// Reserved Boss packet magics
constexpr uint32_t kVrBossFxMagic    = 0x46525654u; // 'TVRF'
constexpr uint32_t kVrBossInputMagic = 0x49525654u; // 'TVRI'

#pragma pack(push, 1)
struct VrNetBossQtePkt {
    uint32_t magic;      // 'TVRI'
    uint8_t  version;    // 1
    uint8_t  kind;       // 1 = grabbed Hunter completed escape QTE
    uint16_t seq;
    uint64_t senderId;   // offset 8
    uint32_t victimHash;
    uint32_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(VrNetBossQtePkt) == 24, "VrNetBossQtePkt must be 24 bytes");

void NetSendBossQteEscape(uint32_t victimHash);
bool NetConsumeBossQteEscape(uint32_t& outVictimHash);

constexpr uint32_t kVrSdkSyncMagic = 0x53445754u; // 'TWDS'
enum VrSdkSyncFlags : uint8_t {
    kVrSdkFromHost = 1 << 0,
};

#pragma pack(push, 1)
struct VrNetSdkSyncPkt {
    uint32_t magic;       // 'TWDS'
    uint8_t  version;     // 1
    uint8_t  flags;       // VrSdkSyncFlags
    uint16_t seq;
    uint64_t senderId;    // offset 8 (consistent with all ch2 packets)
    char     mapId[48];
    char     modeId[48];
    char     charId[48];
    float    gravityScale;
    float    speedScale;
    float    damageScale;
    float    healthScale;
    uint32_t primaryRgb;
    uint32_t secondaryRgb;
    uint32_t energonRgb;
    float    charScale;
    float    pawnLoc[3];
    uint32_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(VrNetSdkSyncPkt) == 208, "VrNetSdkSyncPkt must be 208 bytes");
