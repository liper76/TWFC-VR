#pragma once
// TWFC-VR Multiplayer Modding SDK Core Interface.
// Discovers Mods/<modId>/manifest.json, custom maps (.wfcmap + .wfcb / .xxx),
// custom modes (.wfcmod), and custom characters (.wfcchar), synchronizes active
// mods across hosts/clients, drives custom collision sweeps, and renders .wfcb 3D assets.
#include <stdint.h>
#include <string>
#include <vector>

struct IDirect3DDevice9;
struct IDirect3DSurface9;

constexpr uint32_t kWfcbMagic   = 0x42434657u; // 'WFCB'
constexpr uint32_t kWfcbVersion = 1u;

enum WfcbSubmeshFlags : uint32_t {
    kWfcbSubEmissive    = 1u << 0,
    kWfcbSubDoubleSided = 1u << 1,
    kWfcbSubAdditive    = 1u << 2,
};

enum WfcbColliderFlags : uint32_t {
    kWfcbColSolid   = 1u << 0,
    kWfcbColNoTrace = 1u << 1,
    kWfcbColFloor   = 1u << 2,
};

enum WfcbMarkerKind : uint32_t {
    kWfcbSpawnFfa        = 1,
    kWfcbSpawnAutobot    = 2,
    kWfcbSpawnDecepticon = 3,
    kWfcbSpawnBoss       = 4,
    kWfcbJumpPad         = 5,
    kWfcbPickupHealth    = 6,
    kWfcbPickupAmmo      = 7,
};

#pragma pack(push, 1)
struct WfcbHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t texCount;
    uint32_t submeshCount;
    uint32_t boxColCount;
    uint32_t triColCount;
    uint32_t markerCount;
    uint32_t flags;
    float    boundsMin[3];
    float    boundsMax[3];
    float    reserved[2];
};
static_assert(sizeof(WfcbHeader) == 64, "WfcbHeader must be 64 bytes");

struct WfcbVertex {
    float    pos[3];
    float    norm[3];
    float    uv[2];
    uint32_t colorBGRA;
};
static_assert(sizeof(WfcbVertex) == 36, "WfcbVertex must be 36 bytes");

struct WfcbBoxCollider {
    float    center[3];
    float    halfExtents[3];
    float    axis[3][3];   // orthonormal local axes rows: X, Y, Z in local asset space
    uint32_t flags;
};
static_assert(sizeof(WfcbBoxCollider) == 64, "WfcbBoxCollider must be 64 bytes");

struct WfcbTriCollider {
    float a[3];
    float b[3];
    float c[3];
    float norm[3];
};
static_assert(sizeof(WfcbTriCollider) == 48, "WfcbTriCollider must be 48 bytes");

struct WfcbMarker {
    uint32_t kind;
    float    pos[3];
    float    dir[3];
    float    radius;
    float    param;
    char     name[32];
};
static_assert(sizeof(WfcbMarker) == 68, "WfcbMarker must be 68 bytes");
#pragma pack(pop)

struct WfcbTexture {
    std::string name;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba; // tightly packed R,G,B,A
};

struct WfcbSubmesh {
    std::string name;
    std::string boneName;      // empty for world geometry; bone substr e.g. "b_Head", "b_RightHand"
    int32_t texIndex = -1;
    uint32_t flags = 0;
    float colorRgba[4] = { 1, 1, 1, 1 };
    float emissiveBoost = 0.0f;
    std::vector<WfcbVertex> vertices;
    std::vector<uint32_t> indices;
};

struct WfcbAsset {
    uint64_t assetUid = 0;
    std::string sourcePath;
    float boundsMin[3] = {};
    float boundsMax[3] = {};
    std::vector<WfcbTexture> textures;
    std::vector<WfcbSubmesh> submeshes;
    std::vector<WfcbBoxCollider> boxes;
    std::vector<WfcbTriCollider> tris;
    std::vector<WfcbMarker> markers;
    bool loaded = false;
};

struct SdkCustomMap {
    std::string id;
    std::string modId;
    std::string name;
    std::string nameRu;
    std::string desc;
    std::string descRu;
    std::string donorPkg;     // Base cooked UE3 package to load (e.g. MP_ORB_Debris_BASE_m)
    std::string wfcbPath;     // Path to compiled .wfcb binary mesh/collider/spawn file
    std::string author;
    std::string version;
    float spawnOffset[3] = { 0.0f, 0.0f, 22000.0f };
    float spawnOffsetZ = 0.0f; // legacy mirror of spawnOffset[2]
    bool compatibleTdm = true;
    bool compatibleDm = true;
    bool compatibleBoss = false;
    int submeshCount = 0;
    int colliderCount = 0;
    int spawnCount = 0;
    bool valid = false;
};

struct SdkCustomMode {
    std::string id;
    std::string modId;
    std::string tag;          // Short mode code sent in beacons & lobby tags (e.g. "ARENA")
    std::string baseRule;     // Base engine mode ("TDM", "DM", "DOM", "CTF", "KOTH", "SV", "DEST")
    std::string name;
    std::string nameRu;
    std::string desc;
    std::string descRu;
    std::string forcedMapId;  // Optional: force a specific custom or donor map ID
    float gravityScale = 1.0f;
    float speedScale = 1.0f;
    float damageScale = 1.0f;
    float healthScale = 1.0f;
    bool instagib = false;
    int maxPlayers = 10;
    int defaultTimeLimit = 15;
    int defaultPointsToWin = 40;
    bool valid = false;
};

struct SdkCustomCharacter {
    std::string id;
    std::string modId;
    std::string name;
    std::string nameRu;
    std::string author;
    std::string baseChassis;  // Reference soldier code / class hint
    std::string primaryWeapon;
    std::string secondaryWeapon;
    std::string ability;
    std::string attachmentWfcb; // Optional Blender .wfcb bone-attached geometry
    std::string attachBone;     // Default fallback bone name (e.g. "b_Head")
    uint32_t primaryRgb = 0x3898FFu;
    uint32_t secondaryRgb = 0xD82820u;
    uint32_t energonRgb = 0x48E4FFu;
    float scale = 1.0f;
    float healthScale = 1.0f;
    float speedScale = 1.0f;
    float damageScale = 1.0f;
    bool valid = false;
};

struct SdkModInfo {
    std::string id;
    std::string name;
    std::string nameRu;
    std::string author;
    std::string version;
    std::string description;
    std::string rootDir;
    int mapCount = 0;
    int modeCount = 0;
    int charCount = 0;
    bool enabled = true;
    bool valid = true;
    std::string statusNote;
};

struct SdkSnapshot {
    std::vector<SdkModInfo> mods;
    std::vector<SdkCustomMap> maps;
    std::vector<SdkCustomMode> modes;
    std::vector<SdkCustomCharacter> chars;
    std::vector<std::string> xxxMaps;
    std::string activeCharacterId;
    std::string activeMapId;
    std::string activeModeId;
    uint32_t version = 0;
};

struct SdkRenderAttachItem {
    struct SubBoneMat {
        bool valid = false;
        float m[16] = {};
    };
    const WfcbAsset* asset = nullptr;
    uintptr_t pawn = 0;
    bool isLocalPawn = false;
    bool hideHeadForFirstPerson = false;
    uint32_t primaryRgb = 0;
    uint32_t secondaryRgb = 0;
    uint32_t energonRgb = 0;
    float scale = 1.0f;
    std::vector<SubBoneMat> subMats;
};

void SdkInit();
void SdkShutdown();
void SdkReload();
SdkSnapshot SdkGetSnapshot();
uint32_t SdkVersion();

bool SdkFindMap(const std::string& idOrPkg, SdkCustomMap& out);
bool SdkFindMode(const std::string& idOrTag, SdkCustomMode& out);
bool SdkFindCharacter(const std::string& id, SdkCustomCharacter& out);
bool SdkHasMap(const std::string& idOrPkg);
std::wstring SdkMapDisplayName(const std::string& idOrPkg, bool en);
std::wstring SdkModeDisplayName(const std::string& idOrTag, bool en);

void SdkToggleModEnabled(const std::string& modId);
void SdkSelectCharacter(const std::string& charId);
std::string SdkSelectedCharacterId();
void SdkSetActiveMapAndMode(const std::string& mapId, const std::string& modeId);
std::string SdkActiveMapId();
std::string SdkActiveModeId();

// World lifecycle & runtime hooks (called by game/engine/weapons/d3d9 modules)
void SdkOnLevelLoaded(const char* mapName, bool isMenu);
void SdkOnFrameTick();
bool SdkHasActiveMap();
bool SdkShouldForceSolidActor(const void* actor);
bool SdkShouldIgnoreDonorWorld(const float start[3]);
bool SdkHasAnyRenderWork();
float SdkActiveDamageScale();
bool SdkIsInstagib();
bool SdkRaycastCustomWorld(const float start[3], const float end[3], const float extent[3],
                           float outHitLoc[3], float outHitNormal[3], float& outFrac);
bool SdkCommand(const char* args);

// Render query used by sdk_render.cpp (returns nullptr map if none active)
const WfcbAsset* SdkGetActiveMapRenderAsset(float outAnchor[3]);
std::vector<SdkRenderAttachItem> SdkGetActiveCharAttachments();
void SdkInvalidateRenderAssets();

// Multiplayer sync helpers (net.cpp)
void SdkFillLocalNetSync(char outMapId[48], char outModeId[48], char outCharId[48],
                         float& outGravScale, float& outSpeedScale, float& outDmgScale, float& outHpScale,
                         uint32_t& outPrimaryRgb, uint32_t& outSecondaryRgb, uint32_t& outEnergonRgb,
                         float& outCharScale, float outPawnLoc[3]);
void SdkOnRemoteNetSync(uint64_t senderId, bool fromServer,
                        const char mapId[48], const char modeId[48], const char charId[48],
                        float gravScale, float speedScale, float dmgScale, float hpScale,
                        uint32_t primaryRgb, uint32_t secondaryRgb, uint32_t energonRgb,
                        float charScale, const float pawnLoc[3]);

// D3D9 pipeline integration (sdk_render.cpp <-> d3d9modes.cpp & game.cpp)
void SdkD3D9BeginViewportPass(int eyeSlot);
void SdkD3D9EndViewportPass();
void SdkD3D9OnDeviceLost();
void SdkD3D9NotifyDraw(IDirect3DDevice9* dev, bool colorEnabled);
void SdkD3D9NotifyTargetChange(IDirect3DDevice9* dev, IDirect3DSurface9* nextRT0, bool rtChange,
                               IDirect3DSurface9* nextDS, bool dsChange);
void SdkD3D9NotifyEndScene(IDirect3DDevice9* dev);
void SdkD3D9RenderTrace(int frames);
void SdkRenderD3D9World(IDirect3DDevice9* dev, int eyeSlot);
