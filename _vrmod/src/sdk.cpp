#include "common.h"
#include "sdk.h"
#include "net.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>

// Helper implemented in net.cpp (Step 3) to rebuild custom map/mode lists on SDK reload.
void NetInvalidateMapLists();
bool EngineFindBoneWorldMatrix(uintptr_t pawn, const char* boneSubstr, float outMat16[16]);
bool CameraGetLastRenderedPov(int slot, float outLoc[3], int outRot[3], float& outFovDeg);

namespace {

constexpr uint32_t kActorLocOff      = 0xD8;
constexpr uint32_t kActorRotOff      = 0xE4;
constexpr uint32_t kPawnSkelBasesOff = 0x1EC;
constexpr uint32_t kPawnSkelNumOff   = 0x1F0;
constexpr uint32_t kSkelRefDataOff   = 0x68;
constexpr uint32_t kSkelRefNumOff    = 0x6C;

bool SafeReadBytes(uintptr_t addr, void* dst, size_t n)
{
    if (!addr || !dst || !n) return false;
    __try { memcpy(dst, (const void*)addr, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool SafeWriteBytes(uintptr_t addr, const void* src, size_t n)
{
    if (!addr || !src || !n) return false;
    __try { memcpy((void*)addr, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

uintptr_t SafeReadPtr(uintptr_t addr) { uintptr_t v = 0; SafeReadBytes(addr, &v, sizeof(v)); return v; }
int SafeReadI32(uintptr_t addr) { int v = 0; SafeReadBytes(addr, &v, sizeof(v)); return v; }
float SafeReadF32(uintptr_t addr) { float v = 0.0f; SafeReadBytes(addr, &v, sizeof(v)); return v; }
void SafeWriteI32(uintptr_t addr, int v) { SafeWriteBytes(addr, &v, sizeof(v)); }
void SafeWriteF32(uintptr_t addr, float v) { SafeWriteBytes(addr, &v, sizeof(v)); }
void SafeWriteU8(uintptr_t addr, uint8_t v) { SafeWriteBytes(addr, &v, 1); }

uintptr_t SafeOutermostPkg(uintptr_t obj)
{
    uintptr_t cur = obj;
    for (int i = 0; i < 16 && cur; ++i) {
        uintptr_t outer = ObjOuter(cur);
        if (!outer) break;
        cur = outer;
    }
    return cur;
}

// ---- Small string & path helpers ----

std::wstring U8ToW(const std::string& s)
{
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

std::string WToU8(const std::wstring& w)
{
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::string ToLowerA(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string TrimA(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

bool EqCI(const std::string& a, const std::string& b)
{
    return a.size() == b.size() && _stricmp(a.c_str(), b.c_str()) == 0;
}

std::string ReadWholeFile(const std::wstring& path)
{
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::wstring ResolvePathRel(const std::wstring& baseDir, const std::string& rel)
{
    if (rel.empty()) return L"";
    std::wstring wr = U8ToW(rel);
    for (wchar_t& c : wr) if (c == L'/') c = L'\\';
    if (wr.size() >= 2 && wr[1] == L':') return wr;
    return baseDir + L"\\" + wr;
}

std::wstring ModsRootDir()
{
    return ModDir() + L"..\\Mods\\";
}

bool FileExistsW(const std::wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExistsW(const std::wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// ---- Minimal zero-dependency UTF-8 JSON parser ----

struct JsonVal {
    enum Type { kNull, kBool, kNum, kStr, kArr, kObj };
    Type type = kNull;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonVal> arr;
    std::map<std::string, JsonVal> obj;

    const JsonVal* Get(const char* k) const
    {
        if (type != kObj) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    std::string Str(const char* k, const char* def = "") const
    {
        const JsonVal* v = Get(k);
        return (v && v->type == kStr) ? v->str : std::string(def);
    }
    double Num(const char* k, double def = 0.0) const
    {
        const JsonVal* v = Get(k);
        if (!v) return def;
        if (v->type == kNum) return v->num;
        if (v->type == kStr) return strtod(v->str.c_str(), nullptr);
        return def;
    }
    bool Bool(const char* k, bool def = false) const
    {
        const JsonVal* v = Get(k);
        if (!v) return def;
        if (v->type == kBool) return v->b;
        if (v->type == kNum) return v->num != 0.0;
        return def;
    }
};

struct JsonCursor {
    const char* p = nullptr;
    const char* e = nullptr;
    void SkipWs()
    {
        while (p < e) {
            unsigned char c = (unsigned char)*p;
            if (c <= ' ') { ++p; continue; }
            if (p + 1 < e && p[0] == '/' && p[1] == '/') {
                p += 2;
                while (p < e && *p != '\n') ++p;
                continue;
            }
            break;
        }
    }
    bool Consume(char ch) { SkipWs(); if (p < e && *p == ch) { ++p; return true; } return false; }
};

void AppendUtf8(std::string& out, uint32_t cp)
{
    if (cp < 0x80) out.push_back((char)cp);
    else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

bool ParseJsonStr(JsonCursor& c, std::string& out)
{
    c.SkipWs();
    if (c.p >= c.e || *c.p != '"') return false;
    ++c.p;
    out.clear();
    while (c.p < c.e) {
        char ch = *c.p++;
        if (ch == '"') return true;
        if (ch == '\\') {
            if (c.p >= c.e) return false;
            char esc = *c.p++;
            switch (esc) {
            case '"': case '\\': case '/': out.push_back(esc); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u':
                if (c.p + 4 <= c.e) {
                    char hex[5] = { c.p[0], c.p[1], c.p[2], c.p[3], 0 };
                    c.p += 4;
                    uint32_t cp = (uint32_t)strtoul(hex, nullptr, 16);
                    AppendUtf8(out, cp);
                }
                break;
            default: out.push_back(esc); break;
            }
        } else {
            out.push_back(ch);
        }
    }
    return false;
}

bool ParseJsonValue(JsonCursor& c, JsonVal& out, int depth = 0)
{
    if (depth > 32) return false;
    c.SkipWs();
    if (c.p >= c.e) return false;
    char ch = *c.p;
    if (ch == '"') {
        out = JsonVal{};
        out.type = JsonVal::kStr;
        return ParseJsonStr(c, out.str);
    }
    if (ch == '{') {
        ++c.p;
        out = JsonVal{};
        out.type = JsonVal::kObj;
        if (c.Consume('}')) return true;
        while (c.p < c.e) {
            std::string k;
            if (!ParseJsonStr(c, k)) return false;
            if (!c.Consume(':')) return false;
            JsonVal v;
            if (!ParseJsonValue(c, v, depth + 1)) return false;
            out.obj[k] = std::move(v);
            if (c.Consume(',')) {
                c.SkipWs();
                if (c.p < c.e && *c.p == '}') { ++c.p; return true; }
                continue;
            }
            if (c.Consume('}')) return true;
            return false;
        }
        return false;
    }
    if (ch == '[') {
        ++c.p;
        out = JsonVal{};
        out.type = JsonVal::kArr;
        if (c.Consume(']')) return true;
        while (c.p < c.e) {
            JsonVal v;
            if (!ParseJsonValue(c, v, depth + 1)) return false;
            out.arr.push_back(std::move(v));
            if (c.Consume(',')) {
                c.SkipWs();
                if (c.p < c.e && *c.p == ']') { ++c.p; return true; }
                continue;
            }
            if (c.Consume(']')) return true;
            return false;
        }
        return false;
    }
    if (c.p + 4 <= c.e && strncmp(c.p, "true", 4) == 0) {
        c.p += 4; out = JsonVal{}; out.type = JsonVal::kBool; out.b = true; return true;
    }
    if (c.p + 5 <= c.e && strncmp(c.p, "false", 5) == 0) {
        c.p += 5; out = JsonVal{}; out.type = JsonVal::kBool; out.b = false; return true;
    }
    if (c.p + 4 <= c.e && strncmp(c.p, "null", 4) == 0) {
        c.p += 4; out = JsonVal{}; out.type = JsonVal::kNull; return true;
    }
    char* endp = nullptr;
    double n = strtod(c.p, &endp);
    if (endp == c.p) return false;
    c.p = endp;
    out = JsonVal{};
    out.type = JsonVal::kNum;
    out.num = n;
    return true;
}

bool ParseJsonText(const std::string& text, JsonVal& out)
{
    if (text.empty()) return false;
    const char* p = text.data();
    size_t len = text.size();
    if (len >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
        len -= 3;
    }
    JsonCursor c{ p, p + len };
    return ParseJsonValue(c, out);
}

uint32_t ParseRgbHex(const JsonVal& obj, const char* key, uint32_t defRgb)
{
    const JsonVal* v = obj.Get(key);
    if (!v) return defRgb;
    if (v->type == JsonVal::kNum) return (uint32_t)v->num;
    if (v->type == JsonVal::kStr) {
        const char* s = v->str.c_str();
        if (*s == '#') ++s;
        else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
        return (uint32_t)strtoul(s, nullptr, 16) & 0xFFFFFFu;
    }
    if (v->type == JsonVal::kArr && v->arr.size() >= 3) {
        auto cl = [](double d) -> uint32_t {
            if (d <= 1.0 && d >= 0.0) d *= 255.0;
            return (uint32_t)std::max(0, std::min(255, (int)(d + 0.5)));
        };
        return (cl(v->arr[0].num) << 16) | (cl(v->arr[1].num) << 8) | cl(v->arr[2].num);
    }
    return defRgb;
}

// ---- WFCB Header Peek & Full Asset Loader ----

bool PeekWfcbHeader(const std::wstring& path, WfcbHeader& outHdr)
{
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return false;
    if (!f.read((char*)&outHdr, sizeof(outHdr))) return false;
    return outHdr.magic == kWfcbMagic && outHdr.version == kWfcbVersion;
}

bool LoadWfcbAssetFile(const std::wstring& path, WfcbAsset& out, uint64_t nextUid)
{
    out = WfcbAsset{};
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return false;

    WfcbHeader hdr = {};
    if (!f.read((char*)&hdr, sizeof(hdr))) return false;
    if (hdr.magic != kWfcbMagic || hdr.version != kWfcbVersion) return false;
    if (hdr.texCount > 256 || hdr.submeshCount > 2048 || hdr.boxColCount > 8192 ||
        hdr.triColCount > 250000 || hdr.markerCount > 2048) {
        Log("sdk: rejected WFCB bounds in %ls", path.c_str());
        return false;
    }

    out.assetUid = nextUid;
    out.sourcePath = WToU8(path);
    memcpy(out.boundsMin, hdr.boundsMin, sizeof(out.boundsMin));
    memcpy(out.boundsMax, hdr.boundsMax, sizeof(out.boundsMax));

    out.textures.resize(hdr.texCount);
    for (uint32_t i = 0; i < hdr.texCount; ++i) {
        uint32_t wh[2] = {};
        char nameBuf[32] = {};
        if (!f.read((char*)wh, 8) || !f.read(nameBuf, 32)) return false;
        if (wh[0] == 0 || wh[1] == 0 || wh[0] > 4096 || wh[1] > 4096) return false;
        size_t sz = (size_t)wh[0] * wh[1] * 4u;
        out.textures[i].width = wh[0];
        out.textures[i].height = wh[1];
        out.textures[i].name = std::string(nameBuf, strnlen(nameBuf, 32));
        out.textures[i].rgba.resize(sz);
        if (!f.read((char*)out.textures[i].rgba.data(), sz)) return false;
    }

    out.submeshes.resize(hdr.submeshCount);
    for (uint32_t i = 0; i < hdr.submeshCount; ++i) {
        #pragma pack(push, 1)
        struct SubDiskHdr {
            char     name[32];
            char     boneName[32];
            int32_t  texIndex;
            uint32_t flags;
            float    colorRgba[4];
            float    emissiveBoost;
            uint32_t vertexCount;
            uint32_t indexCount;
        } sh;
        #pragma pack(pop)
        static_assert(sizeof(SubDiskHdr) == 100, "SubDiskHdr size");
        if (!f.read((char*)&sh, sizeof(sh))) return false;
        if (sh.vertexCount > 500000 || sh.indexCount > 1500000) return false;
        WfcbSubmesh& sm = out.submeshes[i];
        sm.name = std::string(sh.name, strnlen(sh.name, 32));
        sm.boneName = std::string(sh.boneName, strnlen(sh.boneName, 32));
        sm.texIndex = sh.texIndex;
        sm.flags = sh.flags;
        memcpy(sm.colorRgba, sh.colorRgba, sizeof(sm.colorRgba));
        sm.emissiveBoost = sh.emissiveBoost;
        sm.vertices.resize(sh.vertexCount);
        sm.indices.resize(sh.indexCount);
        if (sh.vertexCount && !f.read((char*)sm.vertices.data(), sh.vertexCount * sizeof(WfcbVertex))) return false;
        if (sh.indexCount && !f.read((char*)sm.indices.data(), sh.indexCount * sizeof(uint32_t))) return false;
    }

    if (hdr.boxColCount) {
        out.boxes.resize(hdr.boxColCount);
        if (!f.read((char*)out.boxes.data(), hdr.boxColCount * sizeof(WfcbBoxCollider))) return false;
    }
    if (hdr.triColCount) {
        out.tris.resize(hdr.triColCount);
        if (!f.read((char*)out.tris.data(), hdr.triColCount * sizeof(WfcbTriCollider))) return false;
    }
    if (hdr.markerCount) {
        out.markers.resize(hdr.markerCount);
        if (!f.read((char*)out.markers.data(), hdr.markerCount * sizeof(WfcbMarker))) return false;
    }

    out.loaded = true;
    Log("sdk: loaded WFCB '%ls' (tex=%u sub=%u boxes=%u tris=%u markers=%u)",
        path.c_str(), hdr.texCount, hdr.submeshCount, hdr.boxColCount, hdr.triColCount, hdr.markerCount);
    return true;
}

// ---- SDK State & Active Match Data ----

struct LoadedWfcbEntry {
    std::wstring path;
    WfcbAsset asset;
};

struct PeerCharState {
    uint64_t senderId = 0;
    std::string charId;
    uint32_t primaryRgb = 0x3898FFu;
    uint32_t secondaryRgb = 0xD82820u;
    uint32_t energonRgb = 0x48E4FFu;
    float scale = 1.0f;
    float pawnLoc[3] = {};
    DWORD lastTick = 0;
};

struct SavedPawnBaseStats {
    uintptr_t pawn = 0;
    float groundSpeed = 480.0f;
    float jumpZ = 600.0f;
    int healthMax = 1000;
    float drawScale = 1.0f;
    bool captured = false;
};

std::mutex g_sdkMu;
SdkSnapshot g_sdk;
bool g_sdkInited = false;
uint64_t g_nextAssetUid = 1;
std::unordered_map<std::string, LoadedWfcbEntry> g_wfcbCache;
std::unordered_map<std::string, bool> g_disabledMods;
std::unordered_map<uint64_t, PeerCharState> g_peerChars;

// Active runtime state (game thread + protected snapshots under g_sdkMu for render/net threads)
bool g_runtimeMapActive = false;
SdkCustomMap g_runtimeMap;
bool g_runtimeModeActive = false;
SdkCustomMode g_runtimeMode;
std::string g_lastDetectedWorld;
std::string g_remoteNetMapId;
std::string g_remoteNetModeId;
float g_remoteGravScale = 1.0f;
float g_remoteSpeedScale = 1.0f;
float g_remoteDmgScale = 1.0f;
float g_remoteHpScale = 1.0f;
DWORD g_remoteSyncTick = 0;

SavedPawnBaseStats g_basePawnStats;
uintptr_t g_lastSpawnHandledPawn = 0;
DWORD g_jumpPadCooldownUntil = 0;
std::vector<DWORD> g_pickupCooldowns;
float g_localPawnLoc[3] = {};
DWORD g_pendingMatchSetAt = 0;
std::vector<SdkRenderAttachItem> g_preparedCharDraws;
uintptr_t g_prevSdkPawn = 0;
float g_prevSdkWorldLoc[3] = {};
LARGE_INTEGER g_lastSdkTickQpc = {};
bool g_loggedFloorContact = false;
bool g_loggedCharAttach = false;
std::vector<uintptr_t> g_loggedRemoteCharPawns;

std::wstring ConfigFilePath() { return ModDir() + L"twfcvr_sdk.cfg"; }

void LoadUserSdkPrefs()
{
    g_disabledMods.clear();
    std::string raw = ReadWholeFile(ConfigFilePath());
    std::istringstream ss(raw);
    std::string line;
    while (std::getline(ss, line)) {
        line = TrimA(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = TrimA(line.substr(0, eq));
        std::string v = TrimA(line.substr(eq + 1));
        if (k == "char") g_sdk.activeCharacterId = v;
        else if (k == "disable_mod" && !v.empty()) g_disabledMods[ToLowerA(v)] = true;
    }
}

void SaveUserSdkPrefsLocked()
{
    std::ofstream f(ConfigFilePath().c_str(), std::ios::binary | std::ios::trunc);
    if (!f) return;
    f << "char=" << g_sdk.activeCharacterId << "\n";
    for (const auto& kv : g_disabledMods) {
        if (kv.second) f << "disable_mod=" << kv.first << "\n";
    }
}

bool IsModDisabledLocked(const std::string& modId)
{
    auto it = g_disabledMods.find(ToLowerA(modId));
    return it != g_disabledMods.end() && it->second;
}

const WfcbAsset* GetOrLoadWfcbLocked(const std::string& pathU8)
{
    if (pathU8.empty()) return nullptr;
    auto it = g_wfcbCache.find(pathU8);
    if (it != g_wfcbCache.end()) return it->second.asset.loaded ? &it->second.asset : nullptr;

    LoadedWfcbEntry ent;
    ent.path = U8ToW(pathU8);
    if (!FileExistsW(ent.path)) return nullptr;
    LoadWfcbAssetFile(ent.path, ent.asset, g_nextAssetUid++);
    auto ins = g_wfcbCache.emplace(pathU8, std::move(ent));
    return ins.first->second.asset.loaded ? &ins.first->second.asset : nullptr;
}

std::vector<std::wstring> ListSubfilesW(const std::wstring& dir, const std::wstring& ext)
{
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd = {};
    std::wstring pat = dir + L"\\*" + ext;
    HANDLE hf = FindFirstFileW(pat.c_str(), &fd);
    if (hf == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        out.push_back(dir + L"\\" + fd.cFileName);
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);
    return out;
}

void ParseMapJson(const std::wstring& filePath, const std::wstring& modDir, const std::string& modId, SdkCustomMap& m)
{
    JsonVal root;
    if (!ParseJsonText(ReadWholeFile(filePath), root) || root.type != JsonVal::kObj) return;
    m.modId = modId;
    m.id = root.Str("id");
    if (m.id.empty()) {
        std::string fn = WToU8(filePath);
        size_t sl = fn.find_last_of("\\/");
        std::string base = (sl == std::string::npos) ? fn : fn.substr(sl + 1);
        size_t dot = base.find_last_of('.');
        m.id = (dot == std::string::npos) ? base : base.substr(0, dot);
    }
    m.name = root.Str("name", m.id.c_str());
    m.nameRu = root.Str("name_ru", m.name.c_str());
    m.desc = root.Str("description", "");
    m.descRu = root.Str("description_ru", m.desc.c_str());
    m.donorPkg = root.Str("donor_pkg", "MP_ORB_Debris_BASE_m");
    m.author = root.Str("author", "");
    m.version = root.Str("version", "1.0");
    std::string wfcbRel = root.Str("wfcb");
    if (!wfcbRel.empty()) m.wfcbPath = WToU8(ResolvePathRel(modDir, wfcbRel));

    const JsonVal* so = root.Get("spawn_offset");
    if (so && so->type == JsonVal::kArr && so->arr.size() >= 3) {
        m.spawnOffset[0] = (float)so->arr[0].num;
        m.spawnOffset[1] = (float)so->arr[1].num;
        m.spawnOffset[2] = (float)so->arr[2].num;
    } else {
        m.spawnOffset[2] = (float)root.Num("spawn_offset_z", 22000.0);
    }
    m.spawnOffsetZ = m.spawnOffset[2];
    m.compatibleTdm = root.Bool("tdm", true);
    m.compatibleDm = root.Bool("dm", true);
    m.compatibleBoss = root.Bool("boss", false);

    WfcbHeader hdr = {};
    std::wstring wp = U8ToW(m.wfcbPath);
    if (!m.wfcbPath.empty() && PeekWfcbHeader(wp, hdr)) {
        m.submeshCount = (int)hdr.submeshCount;
        m.colliderCount = (int)(hdr.boxColCount + hdr.triColCount);
        for (uint32_t i = 0; i < hdr.markerCount; ++i) { /* quick peek ok */ }
        // Count spawn markers accurately on header load once if small
        WfcbAsset tmp;
        if (LoadWfcbAssetFile(wp, tmp, g_nextAssetUid++)) {
            int sp = 0;
            for (const auto& mk : tmp.markers)
                if (mk.kind >= kWfcbSpawnFfa && mk.kind <= kWfcbSpawnBoss) ++sp;
            m.spawnCount = sp;
            g_wfcbCache[m.wfcbPath] = LoadedWfcbEntry{ wp, std::move(tmp) };
        }
        m.valid = (m.submeshCount > 0);
    } else {
        // Allows pure UE3 donor-map overrides without custom .wfcb mesh
        m.valid = !m.donorPkg.empty();
    }
}

void ParseModeJson(const std::wstring& filePath, const std::string& modId, SdkCustomMode& md)
{
    JsonVal root;
    if (!ParseJsonText(ReadWholeFile(filePath), root) || root.type != JsonVal::kObj) return;
    md.modId = modId;
    md.id = root.Str("id");
    md.tag = root.Str("tag");
    if (md.id.empty()) md.id = md.tag;
    if (md.tag.empty()) md.tag = md.id;
    md.baseRule = root.Str("base_rule", "TDM");
    md.name = root.Str("name", md.id.c_str());
    md.nameRu = root.Str("name_ru", md.name.c_str());
    md.desc = root.Str("description", "");
    md.descRu = root.Str("description_ru", md.desc.c_str());
    md.forcedMapId = root.Str("forced_map", "");
    md.gravityScale = std::max(0.15f, std::min(3.0f, (float)root.Num("gravity_scale", 1.0)));
    md.speedScale = std::max(0.4f, std::min(2.5f, (float)root.Num("speed_scale", 1.0)));
    md.damageScale = std::max(0.1f, std::min(20.0f, (float)root.Num("damage_scale", 1.0)));
    md.healthScale = std::max(0.1f, std::min(10.0f, (float)root.Num("health_scale", 1.0)));
    md.instagib = root.Bool("instagib", false);
    if (md.instagib && md.damageScale < 15.0f) md.damageScale = 20.0f;
    md.maxPlayers = std::max(1, std::min(10, (int)root.Num("max_players", 10.0)));
    md.defaultTimeLimit = std::max(1, std::min(60, (int)root.Num("time_limit", 15.0)));
    md.defaultPointsToWin = std::max(5, std::min(500, (int)root.Num("points_to_win", 40.0)));
    md.valid = !md.tag.empty() && !md.baseRule.empty();
}

void ParseCharJson(const std::wstring& filePath, const std::wstring& modDir, const std::string& modId, SdkCustomCharacter& ch)
{
    JsonVal root;
    if (!ParseJsonText(ReadWholeFile(filePath), root) || root.type != JsonVal::kObj) return;
    ch.modId = modId;
    ch.id = root.Str("id");
    if (ch.id.empty()) {
        std::string fn = WToU8(filePath);
        size_t sl = fn.find_last_of("\\/");
        std::string base = (sl == std::string::npos) ? fn : fn.substr(sl + 1);
        size_t dot = base.find_last_of('.');
        ch.id = (dot == std::string::npos) ? base : base.substr(0, dot);
    }
    ch.name = root.Str("name", ch.id.c_str());
    ch.nameRu = root.Str("name_ru", ch.name.c_str());
    ch.author = root.Str("author", "");
    ch.baseChassis = root.Str("base_chassis", "Leader");
    ch.primaryWeapon = root.Str("primary_weapon", "");
    ch.secondaryWeapon = root.Str("secondary_weapon", "");
    ch.ability = root.Str("ability", "");
    std::string attRel = root.Str("attachment_wfcb");
    if (!attRel.empty()) ch.attachmentWfcb = WToU8(ResolvePathRel(modDir, attRel));
    ch.attachBone = root.Str("attach_bone", "b_Head");
    ch.primaryRgb = ParseRgbHex(root, "primary_rgb", 0x3898FFu);
    ch.secondaryRgb = ParseRgbHex(root, "secondary_rgb", 0xD82820u);
    ch.energonRgb = ParseRgbHex(root, "energon_rgb", 0x48E4FFu);
    ch.scale = std::max(0.55f, std::min(2.2f, (float)root.Num("scale", 1.0)));
    ch.healthScale = std::max(0.25f, std::min(5.0f, (float)root.Num("health_scale", 1.0)));
    ch.speedScale = std::max(0.5f, std::min(2.0f, (float)root.Num("speed_scale", 1.0)));
    ch.damageScale = std::max(0.25f, std::min(5.0f, (float)root.Num("damage_scale", 1.0)));
    ch.valid = !ch.id.empty();
    if (!ch.attachmentWfcb.empty()) GetOrLoadWfcbLocked(ch.attachmentWfcb);
}

void ScanAllModsLocked()
{
    std::string keepChar = g_sdk.activeCharacterId;
    std::string keepMap = g_sdk.activeMapId;
    std::string keepMode = g_sdk.activeModeId;
    g_sdk.mods.clear();
    g_sdk.maps.clear();
    g_sdk.modes.clear();
    g_sdk.chars.clear();
    g_sdk.xxxMaps.clear();
    g_wfcbCache.clear();

    const std::wstring root = ModsRootDir();
    if (DirExistsW(root)) {
        WIN32_FIND_DATAW fd = {};
        HANDLE hf = FindFirstFileW((root + L"*").c_str(), &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                std::wstring mdir = root + fd.cFileName;
                std::string folderId = WToU8(fd.cFileName);

                SdkModInfo mi;
                mi.id = folderId;
                mi.name = folderId;
                mi.nameRu = folderId;
                mi.rootDir = WToU8(mdir);
                mi.version = "1.0";

                JsonVal man;
                if (ParseJsonText(ReadWholeFile(mdir + L"\\manifest.json"), man) && man.type == JsonVal::kObj) {
                    if (!man.Str("id").empty()) mi.id = man.Str("id");
                    if (!man.Str("name").empty()) mi.name = man.Str("name");
                    mi.nameRu = man.Str("name_ru", mi.name.c_str());
                    mi.author = man.Str("author", "");
                    mi.version = man.Str("version", "1.0");
                    mi.description = man.Str("description", "");
                }
                mi.enabled = !IsModDisabledLocked(mi.id);

                auto mapFiles = ListSubfilesW(mdir + L"\\maps", L".wfcmap");
                auto modeFiles = ListSubfilesW(mdir + L"\\modes", L".wfcmod");
                auto charFiles = ListSubfilesW(mdir + L"\\chars", L".wfcchar");

                for (const auto& fp : mapFiles) {
                    SdkCustomMap cm;
                    ParseMapJson(fp, mdir, mi.id, cm);
                    if (cm.valid) {
                        mi.mapCount++;
                        if (mi.enabled) g_sdk.maps.push_back(std::move(cm));
                    } else {
                        mi.valid = false;
                        mi.statusNote = "Bad map: " + WToU8(fp);
                    }
                }
                for (const auto& fp : modeFiles) {
                    SdkCustomMode cmd;
                    ParseModeJson(fp, mi.id, cmd);
                    if (cmd.valid) {
                        mi.modeCount++;
                        if (mi.enabled) g_sdk.modes.push_back(std::move(cmd));
                    } else {
                        mi.valid = false;
                        mi.statusNote = "Bad mode: " + WToU8(fp);
                    }
                }
                for (const auto& fp : charFiles) {
                    SdkCustomCharacter cc;
                    ParseCharJson(fp, mdir, mi.id, cc);
                    if (cc.valid) {
                        mi.charCount++;
                        if (mi.enabled) g_sdk.chars.push_back(std::move(cc));
                    } else {
                        mi.valid = false;
                        mi.statusNote = "Bad char: " + WToU8(fp);
                    }
                }
                g_sdk.mods.push_back(std::move(mi));
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }
    }

    std::wstring customXxxDir = ModDir() + L"..\\TransGame\\CookedPC\\CustomMaps\\";
    if (DirExistsW(customXxxDir)) {
        for (const auto& fp : ListSubfilesW(customXxxDir, L".xxx")) {
            std::string u8 = WToU8(fp);
            size_t sl = u8.find_last_of("\\/");
            std::string fn = (sl == std::string::npos) ? u8 : u8.substr(sl + 1);
            if (fn.size() > 4) fn.resize(fn.size() - 4);
            g_sdk.xxxMaps.push_back(fn);
        }
    }

    g_sdk.activeCharacterId = keepChar;
    if (!g_sdk.activeCharacterId.empty()) {
        bool ok = false;
        for (const auto& c : g_sdk.chars) if (EqCI(c.id, g_sdk.activeCharacterId)) { ok = true; break; }
        if (!ok) g_sdk.activeCharacterId.clear();
    }
    g_sdk.activeMapId = keepMap;
    g_sdk.activeModeId = keepMode;
    g_sdk.version++;
    Log("sdk: discovered %zu mods (%zu maps, %zu modes, %zu chars, %zu .xxx)",
        g_sdk.mods.size(), g_sdk.maps.size(), g_sdk.modes.size(), g_sdk.chars.size(), g_sdk.xxxMaps.size());
}

// ---- Math & Custom Collision Helpers ----

void Cross3(const float a[3], const float b[3], float o[3])
{
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

float Dot3(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

bool RayIntersectOBB(const WfcbBoxCollider& box, const float orig[3], const float dir[3], const float pad[3],
                     float maxT, float& outT, float outNorm[3])
{
    float p[3] = { orig[0] - box.center[0], orig[1] - box.center[1], orig[2] - box.center[2] };
    float tMin = 0.0f;
    float tMax = maxT;
    int hitAxis = -1;
    int hitSign = 0;

    for (int i = 0; i < 3; ++i) {
        const float* ax = box.axis[i];
        float e = Dot3(ax, p);
        float f = Dot3(ax, dir);
        float extraPad = fabsf(ax[0]) * pad[0] + fabsf(ax[1]) * pad[1] + fabsf(ax[2]) * pad[2];
        float h = box.halfExtents[i] + extraPad;
        if (fabsf(f) > 1e-6f) {
            float t1 = (-e - h) / f;
            float t2 = (-e + h) / f;
            int s1 = -1;
            if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; s1 = 1; }
            if (t1 > tMin) { tMin = t1; hitAxis = i; hitSign = s1; }
            if (t2 < tMax) tMax = t2;
            if (tMin > tMax) return false;
        } else {
            if (e < -h || e > h) return false;
        }
    }
    if (hitAxis < 0 || tMin < 0.0f || tMin > maxT) return false;
    outT = tMin;
    for (int k = 0; k < 3; ++k) outNorm[k] = box.axis[hitAxis][k] * (float)hitSign;
    return true;
}

bool RayIntersectTri(const WfcbTriCollider& tri, const float orig[3], const float dir[3], float maxT, float& outT)
{
    float e1[3] = { tri.b[0] - tri.a[0], tri.b[1] - tri.a[1], tri.b[2] - tri.a[2] };
    float e2[3] = { tri.c[0] - tri.a[0], tri.c[1] - tri.a[1], tri.c[2] - tri.a[2] };
    float h[3];
    Cross3(dir, e2, h);
    float a = Dot3(e1, h);
    if (fabsf(a) < 1e-6f) return false;
    float f = 1.0f / a;
    float s[3] = { orig[0] - tri.a[0], orig[1] - tri.a[1], orig[2] - tri.a[2] };
    float u = f * Dot3(s, h);
    if (u < -0.002f || u > 1.002f) return false;
    float q[3];
    Cross3(s, e1, q);
    float v = f * Dot3(dir, q);
    if (v < -0.002f || u + v > 1.002f) return false;
    float t = f * Dot3(e2, q);
    if (t >= 0.0f && t <= maxT) {
        outT = t;
        return true;
    }
    return false;
}

bool RaycastAssetLocal(const WfcbAsset& ast, const float sLoc[3], const float eLoc[3], const float extent[3],
                       bool traceMode, float outLoc[3], float outNorm[3], float& outFrac)
{
    float dir[3] = { eLoc[0] - sLoc[0], eLoc[1] - sLoc[1], eLoc[2] - sLoc[2] };
    float bestT = 1.0f;
    float bestN[3] = { 0, 0, 1 };
    bool any = false;
    float zeroExt[3] = { 0, 0, 0 };
    const float* pad = extent ? extent : zeroExt;

    for (const auto& box : ast.boxes) {
        if (!(box.flags & kWfcbColSolid)) continue;
        if (traceMode && (box.flags & kWfcbColNoTrace)) continue;
        float t = 1.0f, n[3] = {};
        if (RayIntersectOBB(box, sLoc, dir, pad, bestT, t, n) && t < bestT) {
            bestT = t;
            bestN[0] = n[0]; bestN[1] = n[1]; bestN[2] = n[2];
            any = true;
        }
    }

    for (const auto& tri : ast.tris) {
        float t = 1.0f;
        if (RayIntersectTri(tri, sLoc, dir, bestT, t) && t < bestT) {
            bestT = t;
            if (Dot3(tri.norm, dir) <= 0.0f) {
                bestN[0] = tri.norm[0]; bestN[1] = tri.norm[1]; bestN[2] = tri.norm[2];
            } else {
                bestN[0] = -tri.norm[0]; bestN[1] = -tri.norm[1]; bestN[2] = -tri.norm[2];
            }
            any = true;
        }
    }

    if (!any) return false;
    outFrac = bestT;
    outLoc[0] = sLoc[0] + dir[0] * bestT;
    outLoc[1] = sLoc[1] + dir[1] * bestT;
    outLoc[2] = sLoc[2] + dir[2] * bestT;
    outNorm[0] = bestN[0]; outNorm[1] = bestN[1]; outNorm[2] = bestN[2];
    return true;
}

bool ObbHorizontalResolve(const WfcbBoxCollider& box, float pos[3], float vel[3], float radius, float feetZ, float headZ)
{
    if (!(box.flags & kWfcbColSolid)) return false;
    float bMinZ = box.center[2] - (fabsf(box.axis[0][2]) * box.halfExtents[0] +
                                   fabsf(box.axis[1][2]) * box.halfExtents[1] +
                                   fabsf(box.axis[2][2]) * box.halfExtents[2]);
    float bMaxZ = box.center[2] + (fabsf(box.axis[0][2]) * box.halfExtents[0] +
                                   fabsf(box.axis[1][2]) * box.halfExtents[1] +
                                   fabsf(box.axis[2][2]) * box.halfExtents[2]);
    // Ignore pure walkable floors/low steps (< 34 UU above feet) or high ceilings above head
    if (bMaxZ <= feetZ + 34.0f || bMinZ >= headZ - 4.0f) return false;
    // Also skip wide horizontal floor slabs when pawn center is near/above slab top (clamp upward instead of side-ejecting!)
    if (box.halfExtents[0] > 180.0f && box.halfExtents[1] > 180.0f && box.halfExtents[2] <= 60.0f &&
        (pos[2] >= box.center[2] - 10.0f)) {
        return false;
    }

    float d[3] = { pos[0] - box.center[0], pos[1] - box.center[1], pos[2] - box.center[2] };
    float lx = Dot3(d, box.axis[0]);
    float ly = Dot3(d, box.axis[1]);
    float lz = Dot3(d, box.axis[2]);
    if (fabsf(lz) > box.halfExtents[2] + (headZ - feetZ) * 0.45f) return false;

    float cx = std::max(-box.halfExtents[0], std::min(box.halfExtents[0], lx));
    float cy = std::max(-box.halfExtents[1], std::min(box.halfExtents[1], ly));
    float dx = lx - cx;
    float dy = ly - cy;
    float distSq = dx * dx + dy * dy;
    if (distSq >= radius * radius) return false;

    float pen = 0.0f;
    float lPush[2] = { 0.0f, 0.0f };
    if (distSq > 1e-4f) {
        float dist = sqrtf(distSq);
        pen = radius - dist;
        lPush[0] = dx / dist;
        lPush[1] = dy / dist;
    } else {
        float ox = box.halfExtents[0] - fabsf(lx);
        float oy = box.halfExtents[1] - fabsf(ly);
        if (ox < oy) { lPush[0] = (lx >= 0) ? 1.0f : -1.0f; pen = ox + radius; }
        else { lPush[1] = (ly >= 0) ? 1.0f : -1.0f; pen = oy + radius; }
    }

    float wx = box.axis[0][0] * lPush[0] + box.axis[1][0] * lPush[1];
    float wy = box.axis[0][1] * lPush[0] + box.axis[1][1] * lPush[1];
    float xyLen = sqrtf(wx * wx + wy * wy);
    if (xyLen < 1e-4f) return false;
    wx /= xyLen; wy /= xyLen;
    // Cap per-step wall pushout so a deep overlap never teleports across wide geometry
    if (pen > radius * 3.0f) return false;

    pos[0] += wx * pen;
    pos[1] += wy * pen;
    float vn = vel[0] * wx + vel[1] * wy;
    if (vn < 0.0f) {
        vel[0] -= vn * wx;
        vel[1] -= vn * wy;
    }
    return true;
}

bool SampleFloorZAt(const WfcbAsset& ast, float lx, float ly, float feetZ, float& outBestZ)
{
    bool hit = false;
    float bestZ = -1e9f;
    float orig[3] = { lx, ly, feetZ + 96.0f };
    float dir[3]  = { 0.0f, 0.0f, -144.0f };
    float zero[3] = { 0, 0, 0 };

    for (const auto& box : ast.boxes) {
        if (!(box.flags & kWfcbColSolid)) continue;
        float t = 1.0f, n[3] = {};
        if (RayIntersectOBB(box, orig, dir, zero, 1.0f, t, n) && n[2] > 0.35f) {
            float hz = orig[2] + dir[2] * t;
            if (hz <= feetZ + 44.0f && (!hit || hz > bestZ)) { bestZ = hz; hit = true; }
        }
    }
    for (const auto& tri : ast.tris) {
        if (fabsf(tri.norm[2]) < 0.35f) continue;
        float t = 1.0f;
        if (RayIntersectTri(tri, orig, dir, 1.0f, t)) {
            float hz = orig[2] + dir[2] * t;
            if (hz <= feetZ + 44.0f && (!hit || hz > bestZ)) { bestZ = hz; hit = true; }
        }
    }
    if (hit) outBestZ = bestZ;
    return hit;
}

static void ReadPawnCylinder(uintptr_t pawn, int oCyl, int oRad, int oHt, float& outRad, float& outHh)
{
    outRad = 28.0f;
    outHh = 78.0f;
    if (oCyl >= 0 && oRad >= 0 && oHt >= 0) {
        uintptr_t cyl = SafeReadPtr(pawn + oCyl);
        if (cyl && IsLiveObject(cyl)) {
            float r = SafeReadF32(cyl + oRad), h = SafeReadF32(cyl + oHt);
            if (r > 10.0f && r < 200.0f) outRad = r;
            if (h > 68.0f && h < 300.0f) outHh = h;
        }
    }
}

static bool SampleArenaCapsuleFloor(const WfcbAsset& ast, const float locPos[3], float rad, float feetZ, float& outFloorZ)
{
    float best = -1e9f;
    bool ok = false;
    const float offsets[5][2] = { {0, 0}, {rad * 0.55f, 0}, {-rad * 0.55f, 0}, {0, rad * 0.55f}, {0, -rad * 0.55f} };
    for (int k = 0; k < 5; ++k) {
        float fz = 0.0f;
        if (SampleFloorZAt(ast, locPos[0] + offsets[k][0], locPos[1] + offsets[k][1], feetZ, fz)) {
            if (!ok || fz > best) { best = fz; ok = true; }
        }
    }
    if (ok) outFloorZ = best;
    return ok;
}

static void ResolveArenaCapsuleWalls(const WfcbAsset& ast, float locPos[3], float vel[3], float rad, float hh)
{
    float feetZ = locPos[2] - hh;
    float headZ = locPos[2] + hh;
    for (int iter = 0; iter < 2; ++iter) {
        for (const auto& box : ast.boxes)
            ObbHorizontalResolve(box, locPos, vel, rad, feetZ, headZ);
    }
}

static void ClearActorWorldCollide(uintptr_t actor, int oColW, uint32_t mColW)
{
    if (oColW >= 0 && mColW) {
        uint32_t fl = 0;
        if (SafeReadBytes(actor + oColW, &fl, 4) && (fl & mColW)) {
            fl &= ~mColW;
            SafeWriteBytes(actor + oColW, &fl, 4);
        }
    }
}

std::string ExtractUrlParam(const std::string& url, const char* key)
{
    if (url.empty() || !key || !*key) return "";
    size_t klen = strlen(key);
    for (size_t pos = 0; pos < url.size(); ) {
        size_t q = url.find('?', pos);
        if (q == std::string::npos) break;
        size_t s = q + 1;
        size_t nxt = url.find('?', s);
        std::string tok = (nxt == std::string::npos) ? url.substr(s) : url.substr(s, nxt - s);
        if (tok.size() > klen + 1 && _strnicmp(tok.c_str(), key, klen) == 0 && tok[klen] == '=')
            return tok.substr(klen + 1);
        pos = (nxt == std::string::npos) ? url.size() : nxt;
    }
    return "";
}

void ReadWorldUrlString(uintptr_t wi, std::string& outUrl)
{
    outUrl.clear();
    if (!wi || !IsLiveObject(wi)) return;
    static int oUrl = -2;
    if (oUrl == -2) oUrl = PropOffset("Engine.WorldInfo.URL");
    if (oUrl < 0) return;
    struct { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!SafeReadBytes(wi + oUrl, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 1 || fs.num > 1024) return;
    int take = std::min((int)fs.num, 511);
    std::vector<wchar_t> wb((size_t)take, 0);
    if (!SafeReadBytes(fs.ptr, wb.data(), (size_t)take * 2)) return;
    for (int i = 0; i < take && wb[i]; ++i)
        outUrl.push_back((wb[i] >= 0x20 && wb[i] < 0x7F) ? (char)wb[i] : '?');
}

void PlacePawnOnArenaSpawn(uintptr_t pawn, const WfcbAsset& ast, const float anchor[3], int slotSeed)
{
    std::vector<const WfcbMarker*> cands;
    int team = EnginePawnTeamId(pawn);
    uint32_t wantKind = (team == 0) ? kWfcbSpawnAutobot : (team == 1 ? kWfcbSpawnDecepticon : kWfcbSpawnFfa);
    for (const auto& mk : ast.markers)
        if (mk.kind == wantKind) cands.push_back(&mk);
    if (cands.empty()) {
        for (const auto& mk : ast.markers)
            if (mk.kind >= kWfcbSpawnFfa && mk.kind <= kWfcbSpawnBoss) cands.push_back(&mk);
    }

    float target[3] = { anchor[0], anchor[1], anchor[2] + 120.0f };
    int yaw = 0;
    if (!cands.empty()) {
        const WfcbMarker* sp = cands[slotSeed % (int)cands.size()];
        float lx = sp->pos[0], ly = sp->pos[1], fz = sp->pos[2] - 25.0f;
        SampleFloorZAt(ast, lx, ly, sp->pos[2] + 40.0f, fz);
        target[0] = anchor[0] + lx;
        target[1] = anchor[1] + ly;
        target[2] = anchor[2] + fz + 80.0f;
        if (fabsf(sp->dir[0]) > 1e-3f || fabsf(sp->dir[1]) > 1e-3f)
            yaw = (int)(atan2f(sp->dir[1], sp->dir[0]) * (65536.0f / 6.2831853f)) & 0xFFFF;
    }

    static int oVel = -2, oPhys = -2, oColW = -2;
    static uint32_t mColW = 0;
    if (oVel == -2) {
        oVel = PropOffset("Engine.Actor.Velocity");
        oPhys = PropOffset("Engine.Actor.Physics");
        if (oPhys < 0) oPhys = PropOffset("Engine.Actor.physics");
        oColW = PropOffset("Engine.Actor.bCollideWorld", &mColW);
    }
    SafeWriteBytes(pawn + kActorLocOff, target, 12);
    int r3[3] = { 0, yaw, 0 };
    SafeWriteBytes(pawn + kActorRotOff, r3, 12);
    if (oVel >= 0) {
        float z[3] = { 0, 0, 0 };
        SafeWriteBytes(pawn + oVel, z, 12);
    }
    if (oPhys >= 0) SafeWriteU8(pawn + oPhys, 1);
    if (oColW >= 0 && mColW) {
        uint32_t fl = 0;
        if (SafeReadBytes(pawn + oColW, &fl, 4)) {
            fl &= ~mColW;
            SafeWriteBytes(pawn + oColW, &fl, 4);
        }
    }
    g_prevSdkPawn = pawn;
    memcpy(g_prevSdkWorldLoc, target, 12);
    Log("sdk: placed pawn %08X onto arena spawn (%.0f %.0f %.0f) yaw=%d",
        (unsigned)pawn, target[0], target[1], target[2], yaw);
}

void RestoreOrApplyPawnModifiers(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oSpd = -2, oJump = -2, oHp = -2, oHpMax = -2, oScale = -2;
    if (oSpd == -2) {
        oSpd = PropOffset("Engine.Pawn.GroundSpeed");
        oJump = PropOffset("Engine.Pawn.JumpZ");
        oHp = PropOffset("Engine.Pawn.Health");
        oHpMax = PropOffset("Engine.Pawn.HealthMax");
        oScale = PropOffset("Engine.Actor.DrawScale");
    }

    float spdMul = 1.0f, hpMul = 1.0f, scaleMul = 1.0f;
    {
        std::lock_guard<std::mutex> lk(g_sdkMu);
        if (g_runtimeModeActive) {
            spdMul *= g_runtimeMode.speedScale;
            hpMul *= g_runtimeMode.healthScale;
        }
        if (!g_sdk.activeCharacterId.empty()) {
            for (const auto& c : g_sdk.chars) {
                if (EqCI(c.id, g_sdk.activeCharacterId)) {
                    spdMul *= c.speedScale;
                    hpMul *= c.healthScale;
                    scaleMul *= c.scale;
                    break;
                }
            }
        }
    }

    if (g_basePawnStats.pawn != pawn) {
        g_basePawnStats = {};
        g_basePawnStats.pawn = pawn;
        g_basePawnStats.captured = true;
        if (oSpd >= 0) g_basePawnStats.groundSpeed = SafeReadF32(pawn + oSpd);
        if (oJump >= 0) g_basePawnStats.jumpZ = SafeReadF32(pawn + oJump);
        if (oHpMax >= 0) g_basePawnStats.healthMax = SafeReadI32(pawn + oHpMax);
        if (oScale >= 0) g_basePawnStats.drawScale = SafeReadF32(pawn + oScale);
        if (g_basePawnStats.groundSpeed < 100.0f || g_basePawnStats.groundSpeed > 2500.0f)
            g_basePawnStats.groundSpeed = 480.0f;
        if (g_basePawnStats.healthMax <= 0 || g_basePawnStats.healthMax > 50000)
            g_basePawnStats.healthMax = 1000;
        if (g_basePawnStats.drawScale < 0.2f || g_basePawnStats.drawScale > 5.0f)
            g_basePawnStats.drawScale = 1.0f;
        if (oHp >= 0 && oHpMax >= 0 && fabsf(hpMul - 1.0f) > 0.02f) {
            int newMax = std::max(50, (int)(g_basePawnStats.healthMax * hpMul));
            SafeWriteI32(pawn + oHpMax, newMax);
            SafeWriteI32(pawn + oHp, newMax);
        }
    }
    if (oSpd >= 0) SafeWriteF32(pawn + oSpd, g_basePawnStats.groundSpeed * spdMul);
    if (oHpMax >= 0) {
        int newMax = std::max(50, (int)(g_basePawnStats.healthMax * hpMul));
        if (SafeReadI32(pawn + oHpMax) != newMax) SafeWriteI32(pawn + oHpMax, newMax);
    }
    if (oScale >= 0) {
        float wantS = g_basePawnStats.drawScale * scaleMul;
        if (fabsf(SafeReadF32(pawn + oScale) - wantS) > 0.01f) SafeWriteF32(pawn + oScale, wantS);
    }
}

} // namespace

void SdkInit()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    if (g_sdkInited) return;
    g_sdkInited = true;
    LoadUserSdkPrefs();
    ScanAllModsLocked();
}

void SdkShutdown()
{
    SdkInvalidateRenderAssets();
    std::lock_guard<std::mutex> lk(g_sdkMu);
    g_wfcbCache.clear();
    g_peerChars.clear();
}

void SdkReload()
{
    SdkInvalidateRenderAssets();
    {
        std::lock_guard<std::mutex> lk(g_sdkMu);
        ScanAllModsLocked();
    }
    NetInvalidateMapLists();
}

SdkSnapshot SdkGetSnapshot()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    if (!g_sdkInited) { g_sdkInited = true; LoadUserSdkPrefs(); ScanAllModsLocked(); }
    return g_sdk;
}

uint32_t SdkVersion()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_sdk.version;
}

bool SdkFindMap(const std::string& idOrPkg, SdkCustomMap& out)
{
    if (idOrPkg.empty()) return false;
    std::lock_guard<std::mutex> lk(g_sdkMu);
    for (const auto& m : g_sdk.maps) {
        if (EqCI(m.id, idOrPkg)) { out = m; return true; }
    }
    return false;
}

bool SdkFindMode(const std::string& idOrTag, SdkCustomMode& out)
{
    if (idOrTag.empty()) return false;
    std::lock_guard<std::mutex> lk(g_sdkMu);
    for (const auto& m : g_sdk.modes) {
        if (EqCI(m.tag, idOrTag) || EqCI(m.id, idOrTag)) { out = m; return true; }
    }
    return false;
}

bool SdkFindCharacter(const std::string& id, SdkCustomCharacter& out)
{
    if (id.empty()) return false;
    std::lock_guard<std::mutex> lk(g_sdkMu);
    for (const auto& c : g_sdk.chars) {
        if (EqCI(c.id, id)) { out = c; return true; }
    }
    return false;
}

bool SdkHasMap(const std::string& idOrPkg)
{
    SdkCustomMap m;
    return SdkFindMap(idOrPkg, m);
}

std::wstring SdkMapDisplayName(const std::string& idOrPkg, bool en)
{
    SdkCustomMap m;
    if (!SdkFindMap(idOrPkg, m)) return L"";
    return U8ToW(en ? m.name : (m.nameRu.empty() ? m.name : m.nameRu));
}

std::wstring SdkModeDisplayName(const std::string& idOrTag, bool en)
{
    SdkCustomMode m;
    if (!SdkFindMode(idOrTag, m)) return L"";
    return U8ToW(en ? m.name : (m.nameRu.empty() ? m.name : m.nameRu));
}

void SdkToggleModEnabled(const std::string& modId)
{
    if (modId.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_sdkMu);
        std::string lo = ToLowerA(modId);
        g_disabledMods[lo] = !g_disabledMods[lo];
        SaveUserSdkPrefsLocked();
        ScanAllModsLocked();
    }
    NetInvalidateMapLists();
}

void SdkSelectCharacter(const std::string& charId)
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    g_sdk.activeCharacterId = charId;
    g_sdk.version++;
    SaveUserSdkPrefsLocked();
    g_basePawnStats = {};
    Log("sdk: selected custom character '%s'", charId.empty() ? "(default)" : charId.c_str());
}

std::string SdkSelectedCharacterId()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_sdk.activeCharacterId;
}

void SdkSetActiveMapAndMode(const std::string& mapId, const std::string& modeId)
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    g_sdk.activeMapId = mapId;
    g_sdk.activeModeId = modeId;
    if (!mapId.empty() || !modeId.empty()) g_pendingMatchSetAt = GetTickCount();

    g_runtimeMapActive = false;
    g_runtimeModeActive = false;
    if (!mapId.empty()) {
        for (const auto& m : g_sdk.maps) {
            if (EqCI(m.id, mapId)) {
                g_runtimeMap = m;
                g_runtimeMapActive = true;
                if (!m.wfcbPath.empty()) GetOrLoadWfcbLocked(m.wfcbPath);
                break;
            }
        }
    }
    if (!modeId.empty()) {
        for (const auto& md : g_sdk.modes) {
            if (EqCI(md.tag, modeId) || EqCI(md.id, modeId)) {
                g_runtimeMode = md;
                g_runtimeModeActive = true;
                break;
            }
        }
    }
    g_lastSpawnHandledPawn = 0;
    g_pickupCooldowns.clear();
    g_sdk.version++;
    Log("sdk: active match set map='%s' (active=%d) mode='%s' (active=%d)",
        mapId.c_str(), g_runtimeMapActive ? 1 : 0, modeId.c_str(), g_runtimeModeActive ? 1 : 0);
}

std::string SdkActiveMapId()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_sdk.activeMapId;
}

std::string SdkActiveModeId()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_sdk.activeModeId;
}

void SdkOnLevelLoaded(const char* mapName, bool isMenu)
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    if (mapName) g_lastDetectedWorld = mapName;
    if (isMenu) {
        g_runtimeMapActive = false;
        g_runtimeModeActive = false;
        g_remoteNetMapId.clear();
        g_remoteNetModeId.clear();
        g_lastSpawnHandledPawn = 0;
        g_basePawnStats = {};
        g_peerChars.clear();
        g_preparedCharDraws.clear();
        g_loggedRemoteCharPawns.clear();
    }
}

static void RefreshPreparedCharDrawsGameThread(uintptr_t wi, int oPawnList, int oNextPawn, uintptr_t localPawn)
{
    struct Candidate {
        const WfcbAsset* asset = nullptr;
        uintptr_t pawn = 0;
        bool isLocal = false;
        bool hideHead = false;
        std::string charId;
        uint32_t primary = 0, secondary = 0, energon = 0;
        float scale = 1.0f;
    };
    std::vector<Candidate> cands;
    {
        std::lock_guard<std::mutex> lk(g_sdkMu);
        if (localPawn && IsLiveObject(localPawn) && !g_sdk.activeCharacterId.empty()) {
            for (const auto& ch : g_sdk.chars) {
                if (EqCI(ch.id, g_sdk.activeCharacterId) && !ch.attachmentWfcb.empty()) {
                    const WfcbAsset* ast = GetOrLoadWfcbLocked(ch.attachmentWfcb);
                    if (ast) {
                        Candidate c;
                        c.asset = ast; c.pawn = localPawn; c.isLocal = true;
                        c.hideHead = VRIsRunningOrFake() && !VRFlatOverlayOpen();
                        c.primary = ch.primaryRgb; c.secondary = ch.secondaryRgb; c.energon = ch.energonRgb; c.scale = ch.scale;
                        cands.push_back(c);
                    }
                    break;
                }
            }
        }
        const DWORD now = GetTickCount();
        uintptr_t p = (oPawnList >= 0) ? SafeReadPtr(wi + oPawnList) : 0;
        for (int guard = 0; p && guard < 32; ++guard) {
            if (p != localPawn && IsLiveObject(p)) {
                float pl[3] = {};
                SafeReadBytes(p + kActorLocOff, pl, 12);
                const PeerCharState* bestPeer = nullptr;
                float bestD2 = 550.0f * 550.0f;
                for (const auto& kv : g_peerChars) {
                    if (now - kv.second.lastTick > 4000u || kv.second.charId.empty()) continue;
                    float dx = pl[0] - kv.second.pawnLoc[0];
                    float dy = pl[1] - kv.second.pawnLoc[1];
                    float dz = pl[2] - kv.second.pawnLoc[2];
                    float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < bestD2) { bestD2 = d2; bestPeer = &kv.second; }
                }
                if (bestPeer) {
                    for (const auto& ch : g_sdk.chars) {
                        if (EqCI(ch.id, bestPeer->charId) && !ch.attachmentWfcb.empty()) {
                            const WfcbAsset* ast = GetOrLoadWfcbLocked(ch.attachmentWfcb);
                            if (ast) {
                                Candidate c;
                                c.asset = ast; c.pawn = p; c.isLocal = false; c.hideHead = false;
                                c.charId = bestPeer->charId;
                                c.primary = bestPeer->primaryRgb; c.secondary = bestPeer->secondaryRgb;
                                c.energon = bestPeer->energonRgb; c.scale = bestPeer->scale;
                                cands.push_back(c);
                            }
                            break;
                        }
                    }
                }
            }
            p = (oNextPawn >= 0) ? SafeReadPtr(p + oNextPawn) : 0;
        }
    }

    // Solve all bone world matrices safely ON GAME THREAD (never on async RenderThread!)
    std::vector<SdkRenderAttachItem> built;
    built.reserve(cands.size());
    for (const auto& c : cands) {
        SdkRenderAttachItem it;
        it.asset = c.asset;
        it.pawn = c.pawn;
        it.isLocalPawn = c.isLocal;
        it.hideHeadForFirstPerson = c.hideHead;
        it.primaryRgb = c.primary;
        it.secondaryRgb = c.secondary;
        it.energonRgb = c.energon;
        it.scale = c.scale;
        it.subMats.resize(c.asset->submeshes.size());
        int validBones = 0;
        for (size_t i = 0; i < c.asset->submeshes.size(); ++i) {
            const std::string& bn = c.asset->submeshes[i].boneName;
            if (bn.empty()) continue;
            if (c.hideHead && (_strnicmp(bn.c_str(), "b_Head", 6) == 0 || strstr(bn.c_str(), "Head") != nullptr))
                continue;
            it.subMats[i].valid = EngineFindBoneWorldMatrix(c.pawn, bn.c_str(), it.subMats[i].m);
            if (it.subMats[i].valid) ++validBones;
        }
        if (c.isLocal && !g_loggedCharAttach && validBones > 0) {
            g_loggedCharAttach = true;
            Log("sdk: attached custom character '%s' onto pawn %08X (bones %d/%zu)",
                g_sdk.activeCharacterId.c_str(), (unsigned)c.pawn, validBones, it.subMats.size());
        } else if (!c.isLocal && validBones > 0 &&
                   std::find(g_loggedRemoteCharPawns.begin(), g_loggedRemoteCharPawns.end(), c.pawn) == g_loggedRemoteCharPawns.end()) {
            g_loggedRemoteCharPawns.push_back(c.pawn);
            Log("sdk: attached remote character '%s' onto pawn %08X (bones %d/%zu)",
                c.charId.c_str(), (unsigned)c.pawn, validBones, it.subMats.size());
        }
        built.push_back(std::move(it));
    }
    std::lock_guard<std::mutex> lk(g_sdkMu);
    g_preparedCharDraws.swap(built);
}

void SdkOnFrameTick()
{
    if (!EngineReady()) return;
    uintptr_t pc = (uintptr_t)GamePlayerController();
    if (!pc || !IsLiveObject(pc)) return;

    static int oWorldInfo = -2, oStallZ = -2, oKillZ = -2, oGravZ = -2, oPawnList = -2, oNextPawn = -2;
    static int oPcPawn = -2, oVel = -2, oPhys = -2, oCyl = -2, oCylRad = -2, oCylHt = -2, oHp = -2, oHpMax = -2;
    static int oAccel = -2, oSpd = -2, oColW = -2;
    static uint32_t mColW = 0;
    if (oWorldInfo == -2) {
        oWorldInfo = PropOffset("Engine.Actor.WorldInfo");
        oStallZ = PropOffset("Engine.WorldInfo.StallZ");
        oKillZ = PropOffset("Engine.WorldInfo.KillZ");
        oGravZ = PropOffset("Engine.WorldInfo.WorldGravityZ");
        oPawnList = PropOffset("Engine.WorldInfo.PawnList");
        oNextPawn = PropOffset("Engine.Pawn.NextPawn");
        oPcPawn = PropOffset("Engine.Controller.Pawn");
        oVel = PropOffset("Engine.Actor.Velocity");
        oPhys = PropOffset("Engine.Actor.Physics");
        if (oPhys < 0) oPhys = PropOffset("Engine.Actor.physics");
        oCyl = PropOffset("Engine.Actor.CylinderComponent");
        oCylRad = PropOffset("Engine.CylinderComponent.CollisionRadius");
        oCylHt = PropOffset("Engine.CylinderComponent.CollisionHeight");
        oHp = PropOffset("Engine.Pawn.Health");
        oHpMax = PropOffset("Engine.Pawn.HealthMax");
        oAccel = PropOffset("Engine.Actor.Acceleration");
        oSpd = PropOffset("Engine.Pawn.GroundSpeed");
        oColW = PropOffset("Engine.Actor.bCollideWorld", &mColW);
    }
    if (oWorldInfo < 0) return;

    uintptr_t wi = SafeReadPtr(pc + oWorldInfo);
    if (!wi || !IsLiveObject(wi)) return;

    uintptr_t outer = SafeOutermostPkg(wi);
    char lvlName[96] = "";
    if (outer) ObjName(outer, lvlName, sizeof(lvlName));
    const bool isMenu = (_strnicmp(lvlName, "UI_", 3) == 0);
    if (isMenu) {
        g_loggedFloorContact = false;
        g_loggedCharAttach = false;
        g_loggedRemoteCharPawns.clear();
        g_prevSdkPawn = 0;
        if ((g_runtimeMapActive || g_runtimeModeActive || !g_remoteNetMapId.empty()) &&
            (!g_pendingMatchSetAt || (GetTickCount() - g_pendingMatchSetAt) > 20000u)) {
            SdkOnLevelLoaded(lvlName, true);
        }
        return;
    }

    // Reconcile URL + host-synced custom map/mode once level opens
    if (!EqCI(g_lastDetectedWorld, lvlName)) {
        g_lastDetectedWorld = lvlName;
        std::string url;
        ReadWorldUrlString(wi, url);
        std::string uMap = ExtractUrlParam(url, "SdkMap");
        std::string uMode = ExtractUrlParam(url, "SdkMode");
        if (!uMap.empty() || !uMode.empty()) {
            SdkSetActiveMapAndMode(uMap, uMode);
        } else {
            // Keep pending browser selection only if current loaded .xxx matches the custom map's donor package
            std::lock_guard<std::mutex> lk(g_sdkMu);
            if (g_runtimeMapActive && !EqCI(g_runtimeMap.donorPkg, lvlName)) {
                g_runtimeMapActive = false;
                g_sdk.activeMapId.clear();
            }
        }
    }

    // Apply remote host SDK map/mode cleanly without clearing whichever field is already synced
    {
        std::string curMap, curMode, wantMap, wantMode;
        bool mapRuntime = false;
        bool checkApply = false;
        {
            std::lock_guard<std::mutex> lk(g_sdkMu);
            if (g_remoteSyncTick && (GetTickCount() - g_remoteSyncTick) < 5000u && EngineIsNetworkClient(pc)) {
                curMap = g_sdk.activeMapId;
                curMode = g_sdk.activeModeId;
                mapRuntime = g_runtimeMapActive;
                wantMap = !g_remoteNetMapId.empty() ? g_remoteNetMapId : curMap;
                wantMode = !g_remoteNetModeId.empty() ? g_remoteNetModeId : curMode;
                checkApply = true;
            }
        }
        if (checkApply) {
            SdkCustomMap cm;
            bool mapValidLocal = !wantMap.empty() && SdkFindMap(wantMap, cm) && EqCI(cm.donorPkg, lvlName);
            if (!mapValidLocal) wantMap.clear();
            if (!EqCI(curMap, wantMap) || !EqCI(curMode, wantMode) || (mapValidLocal && !mapRuntime))
                SdkSetActiveMapAndMode(wantMap, wantMode);
        }
    }

    uintptr_t localPawn = (oPcPawn >= 0) ? SafeReadPtr(pc + oPcPawn) : 0;
    if (!IsLiveObject(localPawn)) localPawn = 0;

    if (localPawn) {
        SafeReadBytes(localPawn + kActorLocOff, g_localPawnLoc, 12);
        RestoreOrApplyPawnModifiers(localPawn);
    }
    RefreshPreparedCharDrawsGameThread(wi, oPawnList, oNextPawn, localPawn);

    // Mode gravity adjustment
    {
        float gScale = 1.0f;
        {
            std::lock_guard<std::mutex> lk(g_sdkMu);
            if (g_runtimeModeActive) gScale = g_runtimeMode.gravityScale;
        }
        if (oGravZ >= 0 && EngineWorldNetMode(pc) != 3) {
            static uintptr_t s_gravWi = 0;
            static float s_origGravZ = -520.0f;
            if (s_gravWi != wi) {
                s_gravWi = wi;
                s_origGravZ = SafeReadF32(wi + oGravZ);
                if (s_origGravZ > -50.0f || s_origGravZ < -5000.0f) s_origGravZ = -520.0f;
            }
            SafeWriteF32(wi + oGravZ, s_origGravZ * gScale);
        }
    }

    // Custom Blender Arena Runtime (spawn placement, Z ceiling, capsule collision, jump pads, pickups)
    const WfcbAsset* mapAsset = nullptr;
    float anchor[3] = {};
    {
        std::lock_guard<std::mutex> lk(g_sdkMu);
        if (g_runtimeMapActive && !g_runtimeMap.wfcbPath.empty()) {
            mapAsset = GetOrLoadWfcbLocked(g_runtimeMap.wfcbPath);
            memcpy(anchor, g_runtimeMap.spawnOffset, sizeof(anchor));
        }
    }
    if (!mapAsset || !mapAsset->loaded) return;

    // Expand StallZ and lower KillZ so native spawn at PlayerStart (Z~0) is NEVER killed by KillZ!
    if (oStallZ >= 0) {
        float wantStall = anchor[2] + mapAsset->boundsMax[2] + 50000.0f;
        if (SafeReadF32(wi + oStallZ) < wantStall) SafeWriteF32(wi + oStallZ, wantStall);
    }
    if (oKillZ >= 0) {
        float curKill = SafeReadF32(wi + oKillZ);
        if (curKill > -100000.0f) SafeWriteF32(wi + oKillZ, -100000.0f);
    }

    // Authoritative spawn placement + floor/wall collision for all server pawns onto custom arena
    const bool isServerOrSolo = !EngineIsNetworkClient(pc);
    if (oPawnList >= 0 && oNextPawn >= 0 && isServerOrSolo) {
        uintptr_t p = SafeReadPtr(wi + oPawnList);
        int idx = 0;
        for (int guard = 0; p && guard < 32; ++guard) {
            if (IsLiveObject(p)) {
                float pl[3] = {};
                SafeReadBytes(p + kActorLocOff, pl, 12);
                float dx = pl[0] - anchor[0], dy = pl[1] - anchor[1], dz = pl[2] - anchor[2];
                float hDistSq = dx * dx + dy * dy;
                if (hDistSq > 16000.0f * 16000.0f || dz < mapAsset->boundsMin[2] - 2500.0f || dz > mapAsset->boundsMax[2] + 8000.0f) {
                    PlacePawnOnArenaSpawn(p, *mapAsset, anchor, idx);
                } else if (p != localPawn) {
                    ClearActorWorldCollide(p, oColW, mColW);
                    float rVel[3] = {};
                    if (oVel >= 0) SafeReadBytes(p + oVel, rVel, 12);
                    float rRad = 28.0f, rHh = 78.0f;
                    ReadPawnCylinder(p, oCyl, oCylRad, oCylHt, rRad, rHh);
                    float rLoc[3] = { dx, dy, dz };
                    float rFloorZ = -1e9f;
                    if (SampleArenaCapsuleFloor(*mapAsset, rLoc, rRad, rLoc[2] - rHh, rFloorZ) &&
                        rVel[2] <= 45.0f && (rLoc[2] - rHh) <= rFloorZ + 32.0f) {
                        rLoc[2] = rFloorZ + rHh + 0.35f;
                        if (rVel[2] < 0.0f) rVel[2] = 0.0f;
                        if (oPhys >= 0) SafeWriteU8(p + oPhys, 1);
                    }
                    ResolveArenaCapsuleWalls(*mapAsset, rLoc, rVel, rRad, rHh);
                    if (SampleArenaCapsuleFloor(*mapAsset, rLoc, rRad, rLoc[2] - rHh, rFloorZ) &&
                        rVel[2] <= 45.0f && (rLoc[2] - rHh) <= rFloorZ + 32.0f) {
                        rLoc[2] = rFloorZ + rHh + 0.35f;
                        if (rVel[2] < 0.0f) rVel[2] = 0.0f;
                        if (oPhys >= 0) SafeWriteU8(p + oPhys, 1);
                    }
                    float rWorld[3] = { rLoc[0] + anchor[0], rLoc[1] + anchor[1], rLoc[2] + anchor[2] };
                    SafeWriteBytes(p + kActorLocOff, rWorld, 12);
                    if (oVel >= 0) SafeWriteBytes(p + oVel, rVel, 12);
                }
            }
            ++idx;
            p = SafeReadPtr(p + oNextPawn);
        }
    } else if (localPawn && g_lastSpawnHandledPawn != localPawn) {
        float pl[3] = {};
        SafeReadBytes(localPawn + kActorLocOff, pl, 12);
        float dz = pl[2] - anchor[2];
        if (fabsf(dz) > 6000.0f) {
            PlacePawnOnArenaSpawn(localPawn, *mapAsset, anchor, 0);
        }
    }

    // Local pawn custom floor / wall / jump-pad / pickup simulation
    if (!localPawn) return;
    if (g_lastSpawnHandledPawn != localPawn) {
        g_lastSpawnHandledPawn = localPawn;
        float pl[3] = {};
        SafeReadBytes(localPawn + kActorLocOff, pl, 12);
        float lx = pl[0] - anchor[0], ly = pl[1] - anchor[1];
        int aimYaw = (int)(atan2f(-ly, -lx) * (65536.0f / 6.2831853f)) & 0xFFFF;
        int pRot[3] = { 0, aimYaw, 0 };
        int pcRot[3] = { -600, aimYaw, 0 };
        SafeWriteBytes(localPawn + kActorRotOff, pRot, 12);
        SafeWriteBytes(pc + kActorRotOff, pcRot, 12);
    }
    ClearActorWorldCollide(localPawn, oColW, mColW);

    LARGE_INTEGER nowQpc = {}, freqQpc = {};
    QueryPerformanceCounter(&nowQpc);
    QueryPerformanceFrequency(&freqQpc);
    float dt = 0.016f;
    if (g_lastSdkTickQpc.QuadPart != 0 && freqQpc.QuadPart > 0) {
        dt = (float)(nowQpc.QuadPart - g_lastSdkTickQpc.QuadPart) / (float)freqQpc.QuadPart;
        if (dt < 0.001f) dt = 0.001f;
        if (dt > 0.05f) dt = 0.05f;
    }
    g_lastSdkTickQpc = nowQpc;

    float pos[3] = {}, vel[3] = {}, acc[3] = {};
    float rad = 28.0f, hh = 78.0f;
    if (!SafeReadBytes(localPawn + kActorLocOff, pos, 12)) return;
    if (oVel >= 0) SafeReadBytes(localPawn + oVel, vel, 12);
    if (oAccel >= 0) SafeReadBytes(localPawn + oAccel, acc, 12);
    ReadPawnCylinder(localPawn, oCyl, oCylRad, oCylHt, rad, hh);

    const bool samePrevPawn = (g_prevSdkPawn == localPawn);
    const float ueMovedXY = samePrevPawn ? hypotf(pos[0] - g_prevSdkWorldLoc[0], pos[1] - g_prevSdkWorldLoc[1]) : 99.0f;
    const float ueMovedZ  = samePrevPawn ? fabsf(pos[2] - g_prevSdkWorldLoc[2]) : 99.0f;

    float locPos[3] = { pos[0] - anchor[0], pos[1] - anchor[1], pos[2] - anchor[2] };
    float feetZ = locPos[2] - hh;

    // 1) Initial floor sample & custom ground drive (keeps walking responsive off native UE3 BSP)
    float floorZ = -1e9f;
    bool onFloor = SampleArenaCapsuleFloor(*mapAsset, locPos, rad, feetZ, floorZ);
    const bool grounded = onFloor && vel[2] <= 45.0f && feetZ <= floorZ + 28.0f;
    if (grounded) {
        if (!g_loggedFloorContact) {
            g_loggedFloorContact = true;
            Log("sdk: floor contact pawn=%08X loc=(%.1f %.1f %.1f) floorZ=%.1f hh=%.1f",
                (unsigned)localPawn, locPos[0], locPos[1], locPos[2], floorZ, hh);
        }
        locPos[2] = floorZ + hh + 0.35f;
        if (vel[2] < 0.0f) vel[2] = 0.0f;
        if (oPhys >= 0) SafeWriteU8(localPawn + oPhys, 1);

        float accMag = hypotf(acc[0], acc[1]);
        float wishX = 0.0f, wishY = 0.0f;
        if (accMag > 5.0f) {
            wishX = acc[0] / accMag;
            wishY = acc[1] / accMag;
        } else {
            XINPUT_GAMEPAD pad = {};
            VRPadState vrp = {};
            VRGetPad(vrp);
            bool hasPad = DebugGetPad(pad);
            if (!hasPad && vrp.active) { pad = vrp.pad; hasPad = true; }
            if (hasPad) {
                float lx = (abs(pad.sThumbLX) > 4500) ? (pad.sThumbLX / 32767.0f) : 0.0f;
                float ly = (abs(pad.sThumbLY) > 4500) ? (pad.sThumbLY / 32767.0f) : 0.0f;
                float mag = hypotf(lx, ly);
                if (mag > 0.1f) {
                    int pRot[3] = {};
                    SafeReadBytes(pc + kActorRotOff, pRot, 12);
                    float yawRad = pRot[1] * (6.28318530718f / 65536.0f);
                    float cy = cosf(yawRad), sy = sinf(yawRad);
                    // UE3 forward = (cy, sy), right = (-sy, cy)
                    wishX = (cy * ly - sy * lx) / std::max(1.0f, mag);
                    wishY = (sy * ly + cy * lx) / std::max(1.0f, mag);
                }
            }
        }
        float wishMag = hypotf(wishX, wishY);
        if (ueMovedXY < 0.35f && wishMag > 0.05f) {
            float gSpd = (oSpd >= 0) ? SafeReadF32(localPawn + oSpd) : 520.0f;
            if (gSpd < 200.0f || gSpd > 2200.0f) gSpd = 520.0f;
            vel[0] = wishX * gSpd;
            vel[1] = wishY * gSpd;
            locPos[0] += vel[0] * dt;
            locPos[1] += vel[1] * dt;
            static DWORD s_lastMoveLog = 0;
            if (GetTickCount() - s_lastMoveLog >= 600u) {
                s_lastMoveLog = GetTickCount();
                Log("sdk: moveDrive pos=(%.1f %.1f %.1f) vel=(%.0f %.0f) accMag=%.1f ueDxy=%.2f",
                    locPos[0], locPos[1], locPos[2], vel[0], vel[1], accMag, ueMovedXY);
            }
        } else if (ueMovedXY < 0.35f && wishMag <= 0.05f) {
            vel[0] *= 0.6f;
            vel[1] *= 0.6f;
        }
    } else if (ueMovedZ < 0.05f && samePrevPawn) {
        float gz = (oGravZ >= 0) ? SafeReadF32(wi + oGravZ) : -520.0f;
        if (gz > -20.0f || gz < -5000.0f) gz = -520.0f;
        vel[2] += gz * dt;
        locPos[0] += vel[0] * dt;
        locPos[1] += vel[1] * dt;
        locPos[2] += vel[2] * dt;
        if (oPhys >= 0) SafeWriteU8(localPawn + oPhys, 2);
    }

    // 2) Resolve horizontal walls / pillars and re-snap floor/ramps after XY step
    ResolveArenaCapsuleWalls(*mapAsset, locPos, vel, rad, hh);
    if (SampleArenaCapsuleFloor(*mapAsset, locPos, rad, locPos[2] - hh, floorZ) && vel[2] <= 45.0f && (locPos[2] - hh) <= floorZ + 28.0f) {
        locPos[2] = floorZ + hh + 0.35f;
        if (vel[2] < 0.0f) vel[2] = 0.0f;
        if (oPhys >= 0) SafeWriteU8(localPawn + oPhys, 1);
    }

    // 3) Jump pads & Pickups
    const DWORD now = GetTickCount();
    if (g_pickupCooldowns.size() < mapAsset->markers.size())
        g_pickupCooldowns.resize(mapAsset->markers.size(), 0);

    for (size_t i = 0; i < mapAsset->markers.size(); ++i) {
        const auto& mk = mapAsset->markers[i];
        float dx = locPos[0] - mk.pos[0], dy = locPos[1] - mk.pos[1], dz = (locPos[2] - hh) - mk.pos[2];
        float distSq = dx * dx + dy * dy + dz * dz;
        float rTouch = std::max(60.0f, mk.radius + rad);
        if (distSq > rTouch * rTouch) continue;

        if (mk.kind == kWfcbJumpPad && (int)(now - g_jumpPadCooldownUntil) >= 0) {
            g_jumpPadCooldownUntil = now + 550;
            float spd = mk.param > 100.0f ? mk.param : 1050.0f;
            float dl = sqrtf(mk.dir[0] * mk.dir[0] + mk.dir[1] * mk.dir[1] + mk.dir[2] * mk.dir[2]);
            float jx = (dl > 0.01f) ? mk.dir[0] / dl : 0.0f;
            float jy = (dl > 0.01f) ? mk.dir[1] / dl : 0.0f;
            float jz = (dl > 0.01f) ? std::max(0.65f, mk.dir[2] / dl) : 1.0f;
            vel[0] += jx * spd * 0.65f;
            vel[1] += jy * spd * 0.65f;
            vel[2] = std::max(vel[2], jz * spd);
            locPos[2] += 12.0f;
            if (oPhys >= 0) SafeWriteU8(localPawn + oPhys, 2);
            VRHaptic(0, 0.7f, 0.14f);
            VRHaptic(1, 0.7f, 0.14f);
        } else if (mk.kind == kWfcbPickupHealth && (int)(now - g_pickupCooldowns[i]) >= 0 && oHp >= 0 && oHpMax >= 0) {
            int hp = SafeReadI32(localPawn + oHp);
            int hm = SafeReadI32(localPawn + oHpMax);
            if (hp > 0 && hp < hm) {
                int heal = mk.param > 10.0f ? (int)mk.param : std::max(150, hm / 3);
                SafeWriteI32(localPawn + oHp, std::min(hm, hp + heal));
                g_pickupCooldowns[i] = now + 10000;
                VRHaptic(1, 0.45f, 0.10f);
            }
        }
    }

    float finalWorld[3] = { locPos[0] + anchor[0], locPos[1] + anchor[1], locPos[2] + anchor[2] };
    SafeWriteBytes(localPawn + kActorLocOff, finalWorld, 12);
    if (oVel >= 0) SafeWriteBytes(localPawn + oVel, vel, 12);
    memcpy(g_localPawnLoc, finalWorld, 12);
    g_prevSdkPawn = localPawn;
    memcpy(g_prevSdkWorldLoc, finalWorld, 12);
}

bool SdkHasActiveMap()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_runtimeMapActive;
}

bool SdkShouldForceSolidActor(const void* actor)
{
    if (!actor || !g_prevSdkPawn) return false;
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_runtimeMapActive && (uintptr_t)actor == g_prevSdkPawn;
}

bool SdkShouldIgnoreDonorWorld(const float start[3])
{
    if (!start || !g_prevSdkPawn || !IsLiveObject(g_prevSdkPawn)) return false;
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_runtimeMapActive && start[2] > (g_runtimeMap.spawnOffset[2] - 400.0f);
}

bool SdkHasAnyRenderWork()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    if (g_runtimeMapActive && !g_runtimeMap.wfcbPath.empty()) return true;
    return !g_preparedCharDraws.empty();
}

float SdkActiveDamageScale()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    float s = g_runtimeModeActive ? g_runtimeMode.damageScale : 1.0f;
    if (!g_sdk.activeCharacterId.empty()) {
        for (const auto& c : g_sdk.chars) {
            if (EqCI(c.id, g_sdk.activeCharacterId)) { s *= c.damageScale; break; }
        }
    }
    return s;
}

bool SdkIsInstagib()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_runtimeModeActive && g_runtimeMode.instagib;
}

bool SdkRaycastCustomWorld(const float start[3], const float end[3], const float extent[3],
                           float outHitLoc[3], float outHitNormal[3], float& outFrac)
{
    const WfcbAsset* ast = nullptr;
    float anchor[3] = {};
    {
        std::lock_guard<std::mutex> lk(g_sdkMu);
        if (!g_runtimeMapActive || g_runtimeMap.wfcbPath.empty()) return false;
        ast = GetOrLoadWfcbLocked(g_runtimeMap.wfcbPath);
        memcpy(anchor, g_runtimeMap.spawnOffset, sizeof(anchor));
    }
    if (!ast || !ast->loaded) return false;

    float sLoc[3] = { start[0] - anchor[0], start[1] - anchor[1], start[2] - anchor[2] };
    float eLoc[3] = { end[0] - anchor[0], end[1] - anchor[1], end[2] - anchor[2] };
    float hLoc[3] = {}, hNorm[3] = {}, frac = 1.0f;
    if (!RaycastAssetLocal(*ast, sLoc, eLoc, extent, true, hLoc, hNorm, frac)) return false;

    outFrac = frac;
    outHitLoc[0] = hLoc[0] + anchor[0];
    outHitLoc[1] = hLoc[1] + anchor[1];
    outHitLoc[2] = hLoc[2] + anchor[2];
    outHitNormal[0] = hNorm[0];
    outHitNormal[1] = hNorm[1];
    outHitNormal[2] = hNorm[2];
    return true;
}

const WfcbAsset* SdkGetActiveMapRenderAsset(float outAnchor[3])
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    if (!g_runtimeMapActive || g_runtimeMap.wfcbPath.empty()) return nullptr;
    const WfcbAsset* ast = GetOrLoadWfcbLocked(g_runtimeMap.wfcbPath);
    if (!ast || !ast->loaded) return nullptr;
    memcpy(outAnchor, g_runtimeMap.spawnOffset, 12);
    return ast;
}

std::vector<SdkRenderAttachItem> SdkGetActiveCharAttachments()
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    return g_preparedCharDraws;
}

void SdkFillLocalNetSync(char outMapId[48], char outModeId[48], char outCharId[48],
                         float& outGravScale, float& outSpeedScale, float& outDmgScale, float& outHpScale,
                         uint32_t& outPrimaryRgb, uint32_t& outSecondaryRgb, uint32_t& outEnergonRgb,
                         float& outCharScale, float outPawnLoc[3])
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    strncpy_s(outMapId, 48, g_runtimeMapActive ? g_runtimeMap.id.c_str() : g_sdk.activeMapId.c_str(), _TRUNCATE);
    strncpy_s(outModeId, 48, g_runtimeModeActive ? g_runtimeMode.tag.c_str() : g_sdk.activeModeId.c_str(), _TRUNCATE);
    strncpy_s(outCharId, 48, g_sdk.activeCharacterId.c_str(), _TRUNCATE);

    outGravScale = g_runtimeModeActive ? g_runtimeMode.gravityScale : 1.0f;
    outSpeedScale = g_runtimeModeActive ? g_runtimeMode.speedScale : 1.0f;
    outDmgScale = g_runtimeModeActive ? g_runtimeMode.damageScale : 1.0f;
    outHpScale = g_runtimeModeActive ? g_runtimeMode.healthScale : 1.0f;

    outPrimaryRgb = 0x3898FFu;
    outSecondaryRgb = 0xD82820u;
    outEnergonRgb = 0x48E4FFu;
    outCharScale = 1.0f;
    for (const auto& c : g_sdk.chars) {
        if (EqCI(c.id, g_sdk.activeCharacterId)) {
            outPrimaryRgb = c.primaryRgb;
            outSecondaryRgb = c.secondaryRgb;
            outEnergonRgb = c.energonRgb;
            outCharScale = c.scale;
            break;
        }
    }
    memcpy(outPawnLoc, g_localPawnLoc, 12);
}

void SdkOnRemoteNetSync(uint64_t senderId, bool fromServer,
                        const char mapId[48], const char modeId[48], const char charId[48],
                        float gravScale, float speedScale, float dmgScale, float hpScale,
                        uint32_t primaryRgb, uint32_t secondaryRgb, uint32_t energonRgb,
                        float charScale, const float pawnLoc[3])
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    if (fromServer) {
        std::string sm = TrimA(std::string(mapId, strnlen(mapId, 48)));
        std::string sd = TrimA(std::string(modeId, strnlen(modeId, 48)));
        g_remoteNetMapId = sm;
        g_remoteNetModeId = sd;
        g_remoteGravScale = std::max(0.15f, std::min(3.0f, gravScale));
        g_remoteSpeedScale = std::max(0.4f, std::min(2.5f, speedScale));
        g_remoteDmgScale = std::max(0.1f, std::min(20.0f, dmgScale));
        g_remoteHpScale = std::max(0.1f, std::min(10.0f, hpScale));
        g_remoteSyncTick = GetTickCount();
    }
    if (senderId != 0) {
        PeerCharState& pc = g_peerChars[senderId];
        pc.senderId = senderId;
        pc.charId = TrimA(std::string(charId, strnlen(charId, 48)));
        pc.primaryRgb = primaryRgb;
        pc.secondaryRgb = secondaryRgb;
        pc.energonRgb = energonRgb;
        pc.scale = std::max(0.5f, std::min(2.2f, charScale));
        memcpy(pc.pawnLoc, pawnLoc, 12);
        pc.lastTick = GetTickCount();
    }
}

bool SdkCommand(const char* args)
{
    std::string a = args ? TrimA(args) : "";
    if (a.empty() || a == "status") {
        SdkSnapshot snap = SdkGetSnapshot();
        uintptr_t pc = EngineReady() ? (uintptr_t)GamePlayerController() : 0;
        static int oPcPawn = -2, oVel = -2, oPhys = -2, oAccel = -2, oColW = -2;
        static uint32_t mColW = 0;
        if (oPcPawn == -2 && EngineReady()) {
            oPcPawn = PropOffset("Engine.Controller.Pawn");
            oVel = PropOffset("Engine.Actor.Velocity");
            oPhys = PropOffset("Engine.Actor.Physics");
            if (oPhys < 0) oPhys = PropOffset("Engine.Actor.physics");
            oAccel = PropOffset("Engine.Actor.Acceleration");
            oColW = PropOffset("Engine.Actor.bCollideWorld", &mColW);
        }
        uintptr_t pawn = (pc && oPcPawn >= 0 && IsLiveObject(pc)) ? SafeReadPtr(pc + oPcPawn) : 0;
        float vel[3] = {}, acc[3] = {};
        uint8_t phys = 255;
        int colW = -1;
        if (pawn && IsLiveObject(pawn)) {
            if (oVel >= 0) SafeReadBytes(pawn + oVel, vel, 12);
            if (oAccel >= 0) SafeReadBytes(pawn + oAccel, acc, 12);
            if (oPhys >= 0) SafeReadBytes(pawn + oPhys, &phys, 1);
            if (oColW >= 0 && mColW) {
                uint32_t fl = 0;
                if (SafeReadBytes(pawn + oColW, &fl, 4)) colW = (fl & mColW) ? 1 : 0;
            }
        }
        float cLoc[3] = {}, cFov = 0.0f;
        int cRot[3] = {};
        bool gotPov = CameraGetLastRenderedPov(2, cLoc, cRot, cFov) || CameraGetLastRenderedPov(0, cLoc, cRot, cFov);
        Log("sdk: status mods=%zu maps=%zu modes=%zu chars=%zu xxx=%zu activeMap='%s' activeMode='%s' char='%s' runtime=%d pawn=%08X phys=%u colW=%d vel=(%.1f %.1f %.1f) acc=(%.1f %.1f %.1f) cam=(%.0f %.0f %.0f yaw=%.1f)",
            snap.mods.size(), snap.maps.size(), snap.modes.size(), snap.chars.size(), snap.xxxMaps.size(),
            snap.activeMapId.c_str(), snap.activeModeId.c_str(), snap.activeCharacterId.c_str(),
            SdkHasActiveMap() ? 1 : 0, (unsigned)pawn, (unsigned)phys, colW, vel[0], vel[1], vel[2], acc[0], acc[1], acc[2],
            gotPov ? cLoc[0] : 0.0f, gotPov ? cLoc[1] : 0.0f, gotPov ? cLoc[2] : 0.0f, gotPov ? (cRot[1] * 360.0f / 65536.0f) : 0.0f);
        return true;
    }
    if (a == "reload") {
        SdkReload();
        return true;
    }
    if (a.rfind("map ", 0) == 0) {
        std::string mid = TrimA(a.substr(4));
        SdkSetActiveMapAndMode(mid, SdkActiveModeId());
        return true;
    }
    if (a.rfind("mode ", 0) == 0) {
        std::string md = TrimA(a.substr(5));
        SdkSetActiveMapAndMode(SdkActiveMapId(), md);
        return true;
    }
    if (a.rfind("char ", 0) == 0) {
        std::string ch = TrimA(a.substr(5));
        SdkSelectCharacter(ch == "none" ? "" : ch);
        return true;
    }
    if (a.rfind("d3dtrace ", 0) == 0) {
        SdkD3D9RenderTrace(atoi(a.substr(9).c_str()));
        return true;
    }
    if (a == "tp") {
        float anchor[3] = {};
        const WfcbAsset* ast = SdkGetActiveMapRenderAsset(anchor);
        uintptr_t pc = (uintptr_t)GamePlayerController();
        static int oPcPawn = PropOffset("Engine.Controller.Pawn");
        uintptr_t pawn = (pc && oPcPawn >= 0 && IsLiveObject(pc)) ? *(uintptr_t*)(pc + oPcPawn) : 0;
        if (ast && pawn && IsLiveObject(pawn)) {
            PlacePawnOnArenaSpawn(pawn, *ast, anchor, 0);
            Log("sdk: teleported local pawn to arena anchor %.0f %.0f %.0f", anchor[0], anchor[1], anchor[2]);
        } else {
            Log("sdk: tp skipped (ast=%p pawn=%p)", ast, (void*)pawn);
        }
        return true;
    }
    return false;
}
