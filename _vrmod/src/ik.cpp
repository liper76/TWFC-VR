// First-person VR body: the robot's arms follow the controllers.
//
// The engine poses the player's skeleton (component-space bone matrices, SpaceBases) and then uses that pose for
// attachments (the weapons) and skinning. Right after the pose (hook 0x116350E0) the pose is rebuilt, once per
// stereo pair (the left-eye frame); the right-eye frame replays it:
//
//   1. Frame    - where the mesh will be drawn this frame (its LocalToWorld is still last frame's here).
//   2. Body     - spine and clavicles in the bind pose (no idle/walk sway at the roots of the arms), the mesh
//                 turned to where the head looks and kept under the head when you walk around the room.
//   3. Arms     - rigid, from the bind pose (both arms alike): each wrist goes where the real hand holds the
//                 controller (out of reach: the arm points at it), the shoulder pads turn half as far as the
//                 upper arm. The right arm holding the forearm-mounted gun is posed from
//                 the gun: the gun takes the controller's aim, the wrist sits in the real hand. The left hand
//                 holding the gun's front grip (two-handed) sits on the grip. A hand holding the melee weapon is
//                 a free hand (the weapon hangs off its weapon bone). The gun is the one of Pawn.Weapon among the
//                 mesh's attachments, taken from the game's own attachment of it (records of the game's values:
//                 the mod's placement is never mistaken for the game's); guns held before stay hidden where the
//                 game has them. The empty right hand wears the robot's arm model (the arm shell the game shows
//                 on a grenade throw) on the forearm as posed.
//   4. Look     - head hidden (the eyes are inside), bulky torso hidden, slimmer limbs, hand and weapon sizes.
//
// Abilities (spins, special attacks) are arm animations: for a moment after an ability button the arms blend to
// the game's animation and back. Bones are found by name, so other playable robots work too.
#include "common.h"
#include "net.h"
#include "sdk.h"
#include "bossmode.h"
#include "vrmath.h"
#include "MinHook.h"
#include <unordered_map>

namespace {

// ---------------------------------------------------------------------------------------------
// Engine
namespace addr {
const uintptr_t kSkelUpdate = 0x116350E0;     // poses a SkeletalMeshComponent (local atoms -> SpaceBases, skel controls)
const uintptr_t kSetSemiTransparentOpacity = 0x11500FB0;   // AActor native: __stdcall(actor, opacity)
const uintptr_t kSetOpacityOverride = 0x11500F20;          // __stdcall(actor, opacity, flag): the camera's near fade
const uintptr_t kGNames = 0x12B2F0F4;         // TArray<FNameEntry*>, wide name at entry+8
}
const int kCompLocalToWorld = 0x50;  // FMatrix
const int kCompBounds = 0xBC;        // FBoxSphereBounds (world): origin, box extent, radius
const int kCompScale = 0x178;        // PrimitiveComponent.Scale
const int kCompSkelMesh = 0x1BC;     // SkeletalMeshComponent.SkeletalMesh
const int kCompSpaceBases = 0x1EC;   // TArray<FMatrix> component-space bone transforms
const int kCompAttachments = 0x260;  // TArray<FAttachment>, 0x30 each: component, bone FName, rel loc, rel rot, rel scale
const int kMeshRefSkeleton = 0x68;   // TArray<FMeshBone>, 0x40 each: +0 FName, +8 quat, +0x18 pos, +0x34 parent
const int kMeshBoneSize = 0x40;
const int kPawnMesh = 0x3F4;         // Pawn.Mesh
const int kPawnWeapon = 0x428;       // Pawn.Weapon
const int kWeaponMesh = 0x20C;       // the weapon's mesh components (first person / third person)
const int kWeaponMesh2 = 0x208;
const int kActorRotation = 0xE4;     // Actor.Rotation (pitch, yaw, roll)
const int kMaxBones = 400;

const wchar_t* NameOf(unsigned fname)
{
    unsigned idx = fname >> 14;
    uintptr_t arr = *(uintptr_t*)addr::kGNames;
    int num = *(int*)(addr::kGNames + 4);
    if (!arr || idx >= (unsigned)num) return nullptr;
    uintptr_t e = ((uintptr_t*)arr)[idx];
    return e ? (const wchar_t*)(e + 8) : nullptr;
}

// ---------------------------------------------------------------------------------------------
// Math. A Pose is an FMatrix: rows = axes (with scale), then the origin; row vectors, point_parent = point * M.
struct Pose { Vec3 ax[3]; Vec3 pos; };

Vec3 Add(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
Vec3 Sub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
Vec3 Scale(Vec3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Cross(Vec3 a, Vec3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
float Len(Vec3 a) { return sqrtf(Dot(a, a)); }
Vec3 Norm(Vec3 a) { float l = Len(a); return l > 1e-6f ? Scale(a, 1.0f / l) : Vec3{ 1, 0, 0 }; }
float Comp(const Vec3& v, int j) { return (&v.x)[j]; }
Vec3 InFrame(Vec3 v, const Vec3 f[3]) { return { Dot(v, f[0]), Dot(v, f[1]), Dot(v, f[2]) }; }
Vec3 FromFrame(Vec3 c, const Vec3 f[3]) { return Add(Add(Scale(f[0], c.x), Scale(f[1], c.y)), Scale(f[2], c.z)); }
Vec3 YawRotate(Vec3 v, float yaw) { float c = cosf(yaw), s = sinf(yaw); return { v.x * c - v.y * s, v.x * s + v.y * c, v.z }; }

float WrapPi(float a)
{
    const float kTwoPi = 6.283185307f;
    while (a >  3.14159265f) a -= kTwoPi;
    while (a < -3.14159265f) a += kTwoPi;
    return a;
}

void Orthonormalize(Vec3 a[3])
{
    a[0] = Norm(a[0]);
    a[2] = Norm(Cross(a[0], a[1]));
    a[1] = Cross(a[2], a[0]);
}

// Rotation (column-vector map) taking direction a onto direction b.
Mat3 RotFromTo(Vec3 a, Vec3 b)
{
    a = Norm(a); b = Norm(b);
    Vec3 v = Cross(a, b);
    float c = Dot(a, b);
    if (c < -0.9999f) {
        Vec3 p = Norm(fabsf(a.x) < 0.9f ? Cross(a, { 1, 0, 0 }) : Cross(a, { 0, 1, 0 }));
        Mat3 r;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) r.m[i][j] = 2.0f * Comp(p, i) * Comp(p, j) - (i == j ? 1.0f : 0.0f);
        return r;
    }
    float k = 1.0f / (1.0f + c);
    return { { { v.x * v.x * k + c, v.x * v.y * k - v.z, v.x * v.z * k + v.y },
               { v.y * v.x * k + v.z, v.y * v.y * k + c, v.y * v.z * k - v.x },
               { v.z * v.x * k - v.y, v.z * v.y * k + v.x, v.z * v.z * k + c } } };
}

// Rotation taking the orthonormal frame `from` (axes) onto the frame `to`.
Mat3 FrameToFrame(const Vec3 from[3], const Vec3 to[3])
{
    Mat3 r = {};
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) r.m[i][j] += Comp(to[k], i) * Comp(from[k], j);
    return r;
}

void RotatePose(Pose& p, const Mat3& r) { for (auto& a : p.ax) a = Mul(r, a); }

// Rotation by `angle` (radians) about the unit axis.
Mat3 AxisAngle(Vec3 a, float angle)
{
    float c = cosf(angle), s = sinf(angle), t = 1.0f - c;
    return { { { c + t * a.x * a.x, t * a.x * a.y - s * a.z, t * a.x * a.z + s * a.y },
               { t * a.y * a.x + s * a.z, c + t * a.y * a.y, t * a.y * a.z - s * a.x },
               { t * a.z * a.x - s * a.y, t * a.z * a.y + s * a.x, c + t * a.z * a.z } } };
}

// Scale a bone by `along` in direction dir and by `across` perpendicular to it.
void StretchThin(Pose& p, Vec3 dir, float along, float across)
{
    dir = Norm(dir);
    for (auto& a : p.ax) {
        Vec3 l = Scale(dir, Dot(a, dir));
        a = Add(Scale(l, along), Scale(Sub(a, l), across));
    }
}

void SetAxes(Pose& p, const Vec3 axes[3], float scale) { for (int k = 0; k < 3; k++) p.ax[k] = Scale(Norm(axes[k]), scale); }
void UnitAxes(const Pose& p, Vec3 out[3]) { for (int k = 0; k < 3; k++) out[k] = p.ax[k]; Orthonormalize(out); }

Pose Load(const float* m) { return { { { m[0], m[1], m[2] }, { m[4], m[5], m[6] }, { m[8], m[9], m[10] } }, { m[12], m[13], m[14] } }; }

void Store(const Pose& p, float* m)
{
    for (int k = 0; k < 3; k++) { m[k * 4] = p.ax[k].x; m[k * 4 + 1] = p.ax[k].y; m[k * 4 + 2] = p.ax[k].z; m[k * 4 + 3] = 0; }
    m[12] = p.pos.x; m[13] = p.pos.y; m[14] = p.pos.z; m[15] = 1;
}

Pose Compose(const Pose& a, const Pose& b)   // a, then b
{
    auto xf = [&](Vec3 v) { return Add(Add(Scale(b.ax[0], v.x), Scale(b.ax[1], v.y)), Scale(b.ax[2], v.z)); };
    return { { xf(a.ax[0]), xf(a.ax[1]), xf(a.ax[2]) }, Add(xf(a.pos), b.pos) };
}

Pose Inverse(const Pose& p)
{
    Vec3 c0 = Cross(p.ax[1], p.ax[2]), c1 = Cross(p.ax[2], p.ax[0]), c2 = Cross(p.ax[0], p.ax[1]);
    float det = Dot(p.ax[0], c0);
    if (fabsf(det) < 1e-12f) det = 1e-12f;
    float id = 1.0f / det;
    Pose r;
    r.ax[0] = { c0.x * id, c1.x * id, c2.x * id };
    r.ax[1] = { c0.y * id, c1.y * id, c2.y * id };
    r.ax[2] = { c0.z * id, c1.z * id, c2.z * id };
    r.pos = Scale(FromFrame(p.pos, r.ax), -1.0f);
    return r;
}

Vec3 PointTo(const Pose& m, Vec3 p) { return Add(FromFrame(p, m.ax), m.pos); }     // point through m
Vec3 DirTo(const Pose& m, Vec3 d) { return FromFrame(d, m.ax); }                   // direction through m

// FRotator (pitch, yaw, roll) as a Pose's axes.
Pose RotatorPose(const int* rot)
{
    Mat3 r = RotatorToMat(rot[0], rot[1], rot[2]);
    return { { r.col(0), r.col(1), r.col(2) }, { 0, 0, 0 } };
}

// ---------------------------------------------------------------------------------------------
// Input from the camera (game thread): hands in the body frame relative to the eye base, the body/head yaw, the
// head's room offset and the eye of the coming view.
struct Hand { bool valid; Vec3 localPos, localAx[3]; Vec3 pos, ax[3]; };   // pos/ax: world, placed per pose
Hand g_hand[2];
float g_bodyYaw, g_headYaw;
Vec3 g_headOffset;
int g_frameEye;
void* g_pawn;
DWORD g_inputTick;
Vec3 g_viewPos;
DWORD g_poseTick;    // last time the player's skeleton was posed
static float g_localPelvisWorldYaw = 0.0f;
static float g_localChestWorldYaw = 0.0f;

// ---------------------------------------------------------------------------------------------
// Skeleton (per SkeletalMesh)
struct Arm { int shoulder, elbow, hand, weapon, finger, thumb; };
struct LegBind {
    bool ok = false;
    float l1 = 0.0f, l2 = 0.0f, soleH = 14.0f;
    Mat3 tRefFrameT = {}, sRefFrameT = {}, footRefLocal = {};
};
struct Skeleton {
    void* mesh = nullptr;
    int n = 0;
    int parent[kMaxBones];
    Pose ref[kMaxBones];                 // bind pose relative to the parent
    bool bindPose[kMaxBones];            // spine/clavicles: kept in the bind pose
    bool armour[kMaxBones];              // armour plates on the upper arm and forearm (*Robo*): kept in the bind pose
    bool shoulderGear[kMaxBones];        // the shoulder pads and what hangs on the clavicles besides the arm: hidden on a turret
    uint8_t group[kMaxBones];            // 1 = torso (hidden unless ShowBody=2), 2 = waist/legs (hidden with ShowBody=0)
    Arm arm[2];
    int clav[2] = { -1, -1 };
    int fingers[2][4][2];                // per hand: index, middle, ring, thumb - base and tip bone (-1: none)
    bool armsOk = false;                 // false: no arms (vehicle form)
    int head = -1, hips = -1, chest = -1;   // chest: the lowest spine bone above the hips (the torso twists there)
    int spine[3] = { -1, -1, -1 };       // C_Spine01, C_Spine02, C_Spine03 (for 3-bone Boneworks procedural lean/twist)
    int thigh[2] = { -1, -1 }, knee[2] = { -1, -1 }, ankle[2] = { -1, -1 }, toes[2] = { -1, -1 };
    LegBind legBind[2];
    float hipFwdSign = 1.0f;
} g_sk;

bool Starts(const wchar_t* s, const wchar_t* p) { return !wcsncmp(s, p, wcslen(p)); }

// Orthonormal Mat3 from primary axis col0 (x) and secondary hint col1 (y), cols = x, y, z.
Mat3 FrameCols(Vec3 x, Vec3 yHint)
{
    Vec3 c0 = Norm(x);
    Vec3 c1 = Sub(yHint, Scale(c0, Dot(yHint, c0)));
    if (Len(c1) < 1e-4f) c1 = fabsf(c0.z) < 0.9f ? Cross(c0, { 0, 0, 1 }) : Cross(c0, { 1, 0, 0 });
    c1 = Norm(c1);
    Vec3 c2 = Cross(c0, c1);
    return { { { c0.x, c1.x, c2.x },
               { c0.y, c1.y, c2.y },
               { c0.z, c1.z, c2.z } } };
}
Mat3 Tr3(const Mat3& a)
{
    Mat3 r;
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) r.m[i][j] = a.m[j][i];
    return r;
}
Mat3 PoseRotMat(const Pose& p)
{
    Vec3 u[3]; UnitAxes(p, u);
    return { { { u[0].x, u[1].x, u[2].x },
               { u[0].y, u[1].y, u[2].y },
               { u[0].z, u[1].z, u[2].z } } };
}
void SetPoseRotMat(Pose& p, const Mat3& r, float scale = 1.0f)
{
    p.ax[0] = Scale(r.col(0), scale);
    p.ax[1] = Scale(r.col(1), scale);
    p.ax[2] = Scale(r.col(2), scale);
}

// Compute component-space bind pose for bone idx by composing ref[] from root.
Pose RefCompPose(const Skeleton& k, int idx)
{
    if (idx < 0 || idx >= k.n) return { { { 1,0,0 }, { 0,1,0 }, { 0,0,1 } }, {} };
    int chain[64], cn = 0;
    for (int b = idx; b >= 0 && cn < 64; b = k.parent[b]) chain[cn++] = b;
    Pose p = { { { 1,0,0 }, { 0,1,0 }, { 0,0,1 } }, {} };
    for (int i = cn - 1; i >= 0; --i) p = Compose(k.ref[chain[i]], p);
    return p;
}

// A RefSkeleton bone's bind pose relative to its parent.
Pose RefLocal(const uint8_t* b)
{
    const float* q = (const float*)(b + 8);
    const float* t = (const float*)(b + 0x18);
    float x = q[0], y = q[1], z = q[2], w = q[3];
    return { { { 1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y) },
               { 2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x) },
               { 2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y) } },
             { t[0], t[1], t[2] } };
}

// The player character & current vehicle skeleton name (e.g. per-character weapon/vehicle seat calibration).
static wchar_t g_character[64];
static wchar_t g_vehicleName[64];
static volatile bool g_vehicleIsJet = false;
static volatile bool g_vehicleIsTank = false;
static volatile bool g_isDestroyer = false;
static float g_robotHeadAboveFeet = 0.0f;
static float g_destLiveHeadH = 0.0f;
extern volatile long g_legDbgFrames;
static std::mutex g_characterMx;

inline float EffectiveWeaponScale() { return g_isDestroyer ? 1.0f : g_cfg.weaponScale; }

static bool IsJetName(const wchar_t* s)
{
    if (!s || !*s) return false;
    static const wchar_t* const kJets[] = {
        L"Jet", L"Plane", L"Starscream", L"Skywarp", L"Thundercracker", L"Slipstream",
        L"Silverbolt", L"Jetfire", L"AirRaid", L"Air_Raid", L"Seeker", L"Flyer", L"Aerialbot",
        L"Shockwave", L"Scientist", L"Sci_", L"Vortex", L"BlastOff", L"Ramjet", L"Dirge", L"Thrust", L"Sunstorm"
    };
    for (const wchar_t* kw : kJets) {
        size_t kl = wcslen(kw);
        for (const wchar_t* p = s; *p; ++p)
            if (!_wcsnicmp(p, kw, kl)) return true;
    }
    return false;
}

static bool IsTankName(const wchar_t* s)
{
    if (!s || !*s) return false;
    static const wchar_t* const kTanks[] = {
        L"Tank", L"Megatron", L"Brawl", L"Warpath", L"Demolishor", L"Tread", L"Onslaught", L"Scrapper"
    };
    for (const wchar_t* kw : kTanks) {
        size_t kl = wcslen(kw);
        for (const wchar_t* p = s; *p; ++p)
            if (!_wcsnicmp(p, kw, kl)) return true;
    }
    return false;
}

bool ResolveSkeleton(uint8_t* mesh)
{
    Skeleton& k = g_sk;
    k.mesh = mesh;
    k.armsOk = false;
    uint8_t* bones = *(uint8_t**)(mesh + kMeshRefSkeleton);
    int n = *(int*)(mesh + kMeshRefSkeleton + 4);
    if (!bones || n <= 0 || n > kMaxBones) return false;
    k.n = n;
    k.head = k.hips = k.chest = -1;
    k.spine[0] = k.spine[1] = k.spine[2] = -1;
    k.clav[0] = k.clav[1] = -1;
    k.hipFwdSign = 1.0f;
    for (int s = 0; s < 2; s++) {
        k.arm[s] = { -1, -1, -1, -1, -1, -1 };
        k.thigh[s] = k.knee[s] = k.ankle[s] = k.toes[s] = -1;
        k.legBind[s] = {};
    }
    memset(k.fingers, 0xFF, sizeof(k.fingers));
    static const wchar_t* fingerNames[4] = { L"Finger02_Index0", L"Finger03_Middle0", L"Finger04_Ring0", L"Finger01_Thumb0" };
    static const wchar_t* side[2] = { L"L_", L"R_" };
    // (the shoulders - clavicles, shoulder armour - stay: without them the arms grew out of nothing)
    static const wchar_t* torso[] = { L"C_Spine02", L"C_Spine03", L"C_Spine04", L"Lumbar02Robo" };
    static const wchar_t* waist[] = { L"C_Spine01", L"Leg01_Thigh", L"HipsRobo", L"Lumbar01Robo" };
    static const wchar_t* bind[] = { L"C_Spine01", L"C_Spine02", L"C_Spine03", L"C_Spine04" };
    for (int i = 0; i < n; i++) {
        const uint8_t* b = bones + i * kMeshBoneSize;
        k.parent[i] = *(const int*)(b + 0x34);
        if (k.parent[i] < 0 || k.parent[i] >= i) k.parent[i] = -1;
        k.ref[i] = RefLocal(b);
        k.group[i] = 0;
        k.bindPose[i] = false;
        const wchar_t* nm = NameOf(*(const unsigned*)b);
        if (!nm) continue;
        if (Starts(nm, L"C_Spine00_Hips")) k.hips = i;
        else if (k.hips < 0 && (wcsstr(nm, L"Hips") || wcsstr(nm, L"Pelvis") || wcsstr(nm, L"Spine00"))) k.hips = i;
        if (Starts(nm, L"C_Spine04_Head_XB")) k.head = i;
        if (Starts(nm, L"C_Spine01") && k.chest < 0) { k.chest = i; k.spine[0] = i; }
        if (Starts(nm, L"C_Spine02") && k.spine[1] < 0 && !wcsstr(nm, L"Robo")) k.spine[1] = i;
        if (Starts(nm, L"C_Spine03") && k.spine[2] < 0 && !wcsstr(nm, L"Robo")) k.spine[2] = i;
        for (auto s : bind) if (Starts(nm, s)) k.bindPose[i] = true;
        if (wcsstr(nm, L"_Arm01_Clav_XB")) k.bindPose[i] = true;
        for (auto s : torso) if (wcsstr(nm, s)) k.group[i] = 1;
        for (auto s : waist) if (wcsstr(nm, s)) k.group[i] = 2;
        for (int s = 0; s < 2; s++) {
            if (!Starts(nm, side[s])) continue;
            const wchar_t* r = nm + 2;
            Arm& a = k.arm[s];
            if (Starts(r, L"Arm01_Clav_XB")) k.clav[s] = i;
            if (Starts(r, L"Arm02_Shoulder_XB")) a.shoulder = i;
            if (Starts(r, L"Arm03_Elbow_XB")) a.elbow = i;
            if (Starts(r, L"Arm04_Hand_XB")) a.hand = i;
            if (Starts(r, L"Weapon01_Wpn")) a.weapon = i;
            if (Starts(r, L"Finger03_Middle01")) a.finger = i;
            if (Starts(r, L"Finger01_Thumb01")) a.thumb = i;
            for (int f = 0; f < 4; f++)
                if (Starts(r, fingerNames[f]) && (r[wcslen(fingerNames[f])] == L'1' || r[wcslen(fingerNames[f])] == L'2'))
                    k.fingers[s][f][r[wcslen(fingerNames[f])] - L'1'] = i;
            if (Starts(r, L"Leg01_Thigh_XB")) k.thigh[s] = i;
            if (Starts(r, L"Leg02_Knee_XB")) k.knee[s] = i;
            if (Starts(r, L"Leg03_Ankle_XB")) k.ankle[s] = i;
            if (Starts(r, L"Leg04_Toes") && k.toes[s] < 0) k.toes[s] = i;
        }
    }
    // Precompute canonical sagittal leg frames from bind pose for singularity-free Boneworks SolveVRLeg
    Vec3 bindFwd = { 1, 0, 0 };
    if (k.thigh[0] >= 0 && k.thigh[1] >= 0) {
        Vec3 pL = RefCompPose(k, k.thigh[0]).pos;
        Vec3 pR = RefCompPose(k, k.thigh[1]).pos;
        Vec3 hR = Sub(pR, pL); hR.z = 0.0f;
        if (Len(hR) > 1e-3f) {
            Vec3 f = Norm({ hR.y, -hR.x, 0.0f });
            k.hipFwdSign = (f.x >= 0.0f) ? 1.0f : -1.0f;
            bindFwd = Scale(f, k.hipFwdSign);
        }
    }
    for (int s = 0; s < 2; ++s) {
        if (k.thigh[s] >= 0 && k.knee[s] >= 0 && k.ankle[s] >= 0 &&
            k.parent[k.knee[s]] == k.thigh[s] && k.parent[k.ankle[s]] == k.knee[s]) {
            Pose tP = RefCompPose(k, k.thigh[s]);
            Pose kP = RefCompPose(k, k.knee[s]);
            Pose aP = RefCompPose(k, k.ankle[s]);
            Vec3 tBind = Sub(kP.pos, tP.pos), sBind = Sub(aP.pos, kP.pos);
            float l1 = Len(tBind), l2 = Len(sBind);
            Vec3 footFwdBind = bindFwd;
            float soleH = 14.0f;
            if (k.toes[s] >= 0) {
                Pose toP = RefCompPose(k, k.toes[s]);
                Vec3 fBind = Sub(toP.pos, aP.pos); fBind.z = 0.0f;
                if (Len(fBind) > 1.0f) footFwdBind = Norm(fBind);
                if (Dot(footFwdBind, bindFwd) < 0.0f) footFwdBind = Scale(footFwdBind, -1.0f);
                soleH = fminf(fmaxf(aP.pos.z - toP.pos.z + 6.0f, 8.0f), 60.0f);
            }
            if (l1 > 1.0f && l2 > 1.0f) {
                Vec3 tDir = Norm(tBind), sDir = Norm(sBind);
                Vec3 tFwd = Sub(bindFwd, Scale(tDir, Dot(bindFwd, tDir)));
                Vec3 sFwd = Sub(bindFwd, Scale(sDir, Dot(bindFwd, sDir)));
                if (Len(tFwd) > 0.1f && Len(sFwd) > 0.1f) {
                    Mat3 tR = PoseRotMat(tP), kR = PoseRotMat(kP), aR = PoseRotMat(aP);
                    LegBind& lb = k.legBind[s];
                    lb.l1 = l1; lb.l2 = l2; lb.soleH = soleH;
                    lb.tRefFrameT = Tr3(FrameCols(Mul(Tr3(tR), tDir), Mul(Tr3(tR), Norm(tFwd))));
                    lb.sRefFrameT = Tr3(FrameCols(Mul(Tr3(kR), sDir), Mul(Tr3(kR), Norm(sFwd))));
                    lb.footRefLocal = Mul(Tr3(FrameCols(footFwdBind, { 0, 0, 1 })), aR);
                    lb.ok = true;
                }
            }
        }
    }
    // the arm armour: the game's weapon animations fold it away (the forearm looked bare with an empty hand or
    // some guns, until an attack unfolded it)
    for (int i = 0; i < n; i++) {
        k.armour[i] = false;
        int p = k.parent[i];
        const wchar_t* nm = NameOf(*(const unsigned*)(bones + i * kMeshBoneSize));
        if (p < 0 || !nm || !wcsstr(nm, L"Robo")) continue;
        for (int s = 0; s < 2; s++) if (p == k.arm[s].shoulder || p == k.arm[s].elbow) k.armour[i] = true;
    }
    // Hide upper-arm shoulder pauldrons & clavicle armor parts in 1P so they never obstruct peripheral view
    for (int i = 0; i < n; i++) {
        int p = k.parent[i];
        k.shoulderGear[i] = false;
        if (p < 0) continue;
        if (k.shoulderGear[p]) { k.shoulderGear[i] = true; continue; }
        const wchar_t* pn = NameOf(*(const unsigned*)(bones + p * kMeshBoneSize));
        for (int s = 0; s < 2; s++) {
            if (i == k.arm[s].shoulder || i == k.arm[s].elbow) continue;
            if (p == k.arm[s].shoulder || p == k.clav[s] ||
                (pn && wcsstr(pn, L"_Arm01_Clav_XB") && Starts(pn, side[s])))
                k.shoulderGear[i] = true;
        }
        if (k.shoulderGear[i]) {
            const wchar_t* nm = NameOf(*(const unsigned*)(bones + i * kMeshBoneSize));
            Log("ik: shoulder part %d %ls (on %ls)", i, nm ? nm : L"?", pn ? pn : L"?");
        }
    }
    k.armsOk = true;
    for (int s = 0; s < 2; s++) {
        const Arm& a = k.arm[s];
        if (a.shoulder < 0 || a.elbow < 0 || a.hand < 0 || k.parent[a.elbow] != a.shoulder || k.parent[a.hand] != a.elbow)
            k.armsOk = false;
    }
    const wchar_t* who = NameOf(*(const unsigned*)(mesh + 4));
    if (k.armsOk && k.head >= 0 && k.ankle[0] >= 0 && k.ankle[1] >= 0) {
        Pose hP = RefCompPose(k, k.head);
        Pose aL = RefCompPose(k, k.ankle[0]);
        Pose aR = RefCompPose(k, k.ankle[1]);
        // On giant meshes like Destroyer (RB_SoldierTankDec_SKEL), Z=0 is the real floor while ankle.z - toe.z
        // misses ~128 uu of robot boot below the toe bone. Set soleH = ankle.z so boots sit ON TOP of the floor!
        if (k.legBind[0].ok && aL.pos.z > 20.0f && (aL.pos.z - k.legBind[0].soleH) > 20.0f) k.legBind[0].soleH = aL.pos.z;
        if (k.legBind[1].ok && aR.pos.z > 20.0f && (aR.pos.z - k.legBind[1].soleH) > 20.0f) k.legBind[1].soleH = aR.pos.z;
        float sL = k.legBind[0].ok ? k.legBind[0].soleH : 14.0f;
        float sR = k.legBind[1].ok ? k.legBind[1].soleH : 14.0f;
        float soleZ = fminf(aL.pos.z - sL, aR.pos.z - sR);
        float fullH = hP.pos.z - soleZ;
        if (fullH > 40.0f && fullH < 3000.0f) g_robotHeadAboveFeet = fullH;
        if (who && wcsstr(who, L"SoldierTank") != nullptr) {
            Log("ik: skeleton headAboveFeet=%.1f uu (headZ=%.1f soleZ=%.1f soleH=%.1f/%.1f)",
                g_robotHeadAboveFeet, hP.pos.z, soleZ, sL, sR);
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_characterMx);
        g_isDestroyer = (who && wcsstr(who, L"SoldierTank") != nullptr) ||
                        (wcsstr(g_character, L"SoldierTank") != nullptr) ||
                        BossModeIsDestroyerPawn((uintptr_t)g_pawn);
        if (k.armsOk && who) {
            wcsncpy_s(g_character, who, _TRUNCATE);
            g_vehicleName[0] = 0;
            g_vehicleIsJet = false;
            g_vehicleIsTank = false;
        } else if (!k.armsOk && who) {
            wcsncpy_s(g_vehicleName, who, _TRUNCATE);
            g_vehicleIsJet = IsJetName(who) || IsJetName(g_character);
            g_vehicleIsTank = !g_vehicleIsJet && (IsTankName(who) || IsTankName(g_character));
        }
    }
    Log("ik: skeleton %p %ls, %d bones, arms %s (L %d/%d/%d R %d/%d/%d weapon %d) head %d spine %d/%d/%d legs L(%d/%d/%d/%d %s) R(%d/%d/%d/%d %s)%s",
        mesh, who ? who : L"?", n, k.armsOk ? "found" : "NOT found",
        k.arm[0].shoulder, k.arm[0].elbow, k.arm[0].hand,
        k.arm[1].shoulder, k.arm[1].elbow, k.arm[1].hand, k.arm[1].weapon,
        k.head, k.spine[0], k.spine[1], k.spine[2],
        k.thigh[0], k.knee[0], k.ankle[0], k.toes[0], k.legBind[0].ok ? "ok" : "fb",
        k.thigh[1], k.knee[1], k.ankle[1], k.toes[1], k.legBind[1].ok ? "ok" : "fb",
        (!k.armsOk && g_vehicleIsJet) ? " [JET]" : "");
    return true;
}

// ---------------------------------------------------------------------------------------------
// Attachments. Every skeletal mesh attached to the player's mesh (guns, the arm model, melee parts) has a record of
// its attachment exactly as the game made it - taken when the game attaches it (the attach hook in weapons.cpp) or
// when it is first seen, never re-read from the entry (that may hold our placement). Whatever the mod writes into
// an entry or a component's Scale goes back from the record when the mod lets go of it: when the gun is put away,
// switched, picked up or the arm model is no longer needed, and when leaving first person.
const int kCompOwner = 0x34;         // ActorComponent.Owner
const int kCompFlags = 0xF0;         // PrimitiveComponent bit flags
const uint32_t kHiddenGame = 0x4;
struct Att {
    uint8_t* comp;
    unsigned bone;                   // as the game attached it: bone, location, rotation, scale
    float loc[3], scale[3];
    int rot[3];
    unsigned serial;                 // a new one for every attach (a new capture of the gun)
    bool moved;                      // the entry holds our placement
    bool sized;                      // the component's Scale is ours
};
const int kMaxAtt = 32;
Att g_att[kMaxAtt];
int g_attCount;
uint8_t* g_attMesh;                  // the mesh the records are of
unsigned g_attSerial;
uint8_t* g_knownGuns[8];             // guns held lately (most recent first): hidden while on an arm but not in hand

// ---------------------------------------------------------------------------------------------
// The held gun: a skeletal mesh attached to the right arm (Transformers carry their guns on the forearm) - the mesh
// of the weapon in hand (Pawn.Weapon). Every frame it is placed anew from its record: nothing is measured from the
// animation (a weapon taken mid-animation, with the hand shrunk away, once left the gun ten times its size) and
// nothing builds up.
struct Gun {
    uint8_t* comp = nullptr;
    uint8_t* entry = nullptr;        // its attachment entry (this frame)
    unsigned serial = 0;             // the attachment it was captured from
    DWORD lastSeen = 0;
    int origSide = 1;                // the arm the game put it on
    Pose inHand;                     // gun relative to the hand, the wrist straight (unit axes; component units)
    float size = 1.0f;               // gun units -> component units (before the component's own Scale)
    Pose pose;                       // the gun as posed this frame (unit axes; component space)
    bool posed = false;
    bool held = false;               // in use: the gun arm is posed from it (also for a moment while switching)
    uint8_t* skelMesh = nullptr;     // to notice weapon changes
    bool scoped = false;             // a sniper rifle (ini ScopeWeapons)
    bool hasGrip = false;
    Vec3 grip;                       // front grip in gun space (gun units, unscaled)
} g_gun;
int g_gunSide = 1;              // the arm holding the gun (1 right; 0 left - VRGunHand)
// Smooth Transformers weapon <-> empty-hand morph animation (0.0 = fully empty hand, 1.0 = fully deployed gun)
static float g_gunMorph = 1.0f;
static float g_swapMorph = 1.0f;
static bool  g_gunMorphTargetWas = true;
static uint8_t* g_morphLastSkel = nullptr;
static float g_morphGunPhase = 1.0f;   // 0..1 eased gun deploy factor
static float g_morphArmPhase = 0.0f;   // 0..1 eased forearm/hand unfold factor

// The arm model: the robot's whole forearm (CP_<robot>Arm_SKEL), which the game attaches to the right forearm while
// the gun is folded away (a grenade throw, a pickup, a melee attack). An empty right hand wears it, so it is a
// full arm and not the thin forearm the gun animations leave.
uint8_t* g_armComp;                  // found for this pawn (null: not yet)
uint8_t* g_armPawn;
uint8_t* g_armMesh;
bool g_armSearched;                  // looked for in the pawn once
bool g_armOurs;                      // the mod keeps it attached (the game's detach is refused)
bool g_armAttachedByUs;              // ... and detaches it itself when done
bool g_armWasHidden;
uint8_t* g_armEntry;                 // its attachment entry (this frame)
volatile bool g_armWanted;           // the right hand is empty (skeleton update, eye 0)
volatile DWORD g_armWantedTick;
// Destroyer articulated hands donor actor (positive-scale SkeletalMeshActorSpawnable driving L+R hands & fingers)
struct DonorHandSkel {
    void* mesh = nullptr;
    int n = 0;
    int parent[kMaxBones] = {};
    Pose ref[kMaxBones] = {};
    int elbow[2] = { -1, -1 }, hand[2] = { -1, -1 }, finger[2] = { -1, -1 }, thumb[2] = { -1, -1 };
    int fingers[2][4][2] = {};
    int pinky[2][2] = { { -1, -1 }, { -1, -1 } };
    bool inHand[2][kMaxBones] = {};
    float foreLen[2] = { 65.0f, 65.0f };
    bool ok = false;
};
struct DonorHandActor {
    uintptr_t actor = 0;
    uint8_t* comp = nullptr;
    uint8_t* pawn = nullptr;
    void* skel = nullptr;
    bool mirrorLtoR = false;
    bool hidden = false;
    uint32_t poseCalls = 0;
    DonorHandSkel ds = {};
};
static DonorHandActor g_destLActor = {};
static DonorHandActor g_destRActor = {};
static DonorHandActor g_destRArmMirror = {}; // literal mirrored copy of Destroyer's OWN left arm (shoulder -> wrist)
static bool          g_destHandShow[2] = { false, false };
static Vec3          g_destHandPosW[2] = {};
static Vec3          g_destElbowPosW[2] = {};
static Vec3          g_destHandCtrlW[2][3] = {};
static float         g_destHandScaleW[2] = { 1.0f, 1.0f };
static float         g_destFingerCurls[2][4] = {};
static bool          g_destHandsValid = false;
static bool          g_destRArmValid = false;
static bool          g_destRArmHideForearm = true;
static Pose          g_destRArmUpperW = {};
static Pose          g_destRArmElbowW = {};
static Pose          g_destRArmHandW  = {};
static Vec3          g_destRArmPoleW  = { 0, 0, -1 };
static Vec3          g_lastArmPoleC[2] = { { 0, 0, -1 }, { 0, 0, -1 } };
static Pose          g_destMainL2W    = {};
static bool          g_destMainL2WValid = false;
static volatile int  g_drawPass       = 0;
static void PoseDestroyerHandsComp(DonorHandActor& ha, int sideMask);
static void PoseDestroyerRightArmMirror(DonorHandActor& ha);

unsigned g_armGameBone;              // where the game attaches it (for attaching it ourselves)
float g_armGameLoc[3], g_armGameScale[3];
int g_armGameRot[3];
bool g_armGameSaved;
bool g_armBindOff;                   // debug: armbind 0 - the plates as the game poses them
int g_armTurn = 1;                   // debug armfix: the half turn of the shell (0 about z, 1 about y)
float g_armShift[3];                 // debug armfix: and its shift (elbow plates' frame)

bool MatchesScopeList(const std::wstring& names)
{
    std::wstring hay = names, list = g_cfg.scopeWeapons;
    for (auto& ch : hay) ch = towlower(ch);
    for (auto& ch : list) ch = towlower(ch);
    size_t p = 0;
    while (p <= list.size()) {
        size_t q = list.find(L',', p);
        if (q == std::wstring::npos) q = list.size();
        std::wstring item = list.substr(p, q - p);
        item.erase(0, item.find_first_not_of(L' '));
        item.erase(item.find_last_not_of(L' ') + 1);
        if (item == L"*" || (!item.empty() && hay.find(item) != std::wstring::npos)) return true;
        p = q + 1;
    }
    return false;
}

void RestoreScale(uint8_t* comp)
{
    __try { *(float*)(comp + kCompScale) = 1.0f; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int BoneIndex(unsigned fname)
{
    uint8_t* bones = *(uint8_t**)((uint8_t*)g_sk.mesh + kMeshRefSkeleton);
    for (int i = 0; i < g_sk.n; i++) if ((*(unsigned*)(bones + i * kMeshBoneSize) >> 14) == (fname >> 14)) return i;
    return -1;
}

unsigned BoneName(int i) { return *(unsigned*)(*(uint8_t**)((uint8_t*)g_sk.mesh + kMeshRefSkeleton) + i * kMeshBoneSize); }

// The arm (0 left, 1 right) whose forearm, hand or weapon bone `b` is; -1: none.
int ArmOfBone(int b)
{
    for (int s = 0; s < 2; s++) if (b >= 0 && (b == g_sk.arm[s].elbow || b == g_sk.arm[s].hand || b == g_sk.arm[s].weapon)) return s;
    return -1;
}

// A bone's bind pose in component space.
Pose RefComponent(int b)
{
    Pose p = g_sk.ref[b];
    for (int i = g_sk.parent[b]; i >= 0; i = g_sk.parent[i]) p = Compose(p, g_sk.ref[i]);
    return p;
}

// ---- attachment records ----
uint8_t* EntryOf(uint8_t* mesh, uint8_t* comp)
{
    uint8_t* att = *(uint8_t**)(mesh + kCompAttachments);
    int count = *(int*)(mesh + kCompAttachments + 4);
    for (int i = 0; att && i < count && i < 64; i++) if (*(uint8_t**)(att + i * 0x30) == comp) return att + i * 0x30;
    return nullptr;
}

Att* FindAtt(const uint8_t* comp)
{
    for (int i = 0; comp && i < g_attCount; i++) if (g_att[i].comp == comp) return &g_att[i];
    return nullptr;
}

// The entry's values as the game's (only for an entry the mod has not written to).
void ReadAtt(Att* r, const uint8_t* e)
{
    r->bone = *(const unsigned*)(e + 4);
    memcpy(r->loc, e + 8, 12);
    memcpy(r->rot, e + 0x14, 12);
    memcpy(r->scale, e + 0x20, 12);
    r->serial = ++g_attSerial;
    r->moved = false;
}

Att* RecordAtt(uint8_t* comp, const uint8_t* e)
{
    if (g_attCount >= kMaxAtt) return nullptr;
    Att* r = &g_att[g_attCount++];
    r->comp = comp;
    r->sized = false;
    ReadAtt(r, e);
    return r;
}

void DropAtt(Att* r)
{
    for (auto& g : g_knownGuns) if (g == r->comp) g = nullptr;
    *r = g_att[--g_attCount];
}

void RestoreEntry(Att* r, uint8_t* e)
{
    if (!r->moved) return;
    if (e) {
        *(unsigned*)(e + 4) = r->bone;
        memcpy(e + 8, r->loc, 12);
        memcpy(e + 0x14, r->rot, 12);
        memcpy(e + 0x20, r->scale, 12);
    }
    r->moved = false;
}

void SetScale(Att* r, float s)
{
    *(float*)(r->comp + kCompScale) = s;
    r->sized = s != 1.0f;
}

// Everything the mod changed back as the game had it; `forget`: the records too (leaving first person).
void LetGoAll(bool forget)
{
    __try {
        for (int i = 0; i < g_attCount; i++) {
            Att& r = g_att[i];
            if (r.moved) RestoreEntry(&r, g_attMesh ? EntryOf(g_attMesh, r.comp) : nullptr);
            if (r.sized) { RestoreScale(r.comp); r.sized = false; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (forget) {
        g_attCount = 0;
        g_attMesh = nullptr;
        memset(g_knownGuns, 0, sizeof(g_knownGuns));
    }
}

// `want` (component space) into the entry, on bone b as posed: uniform axes there (on the slimmed forearm the
// attachment was sheared).
void WriteEntry(Att* r, uint8_t* e, const Pose& want, int b, const Pose* pose)
{
    Pose rel = Compose(want, Inverse(pose[b]));
    Vec3 ax[3];
    UnitAxes(rel, ax);
    Mat3 m;
    for (int i = 0; i < 3; i++) { m.m[i][0] = Comp(ax[0], i); m.m[i][1] = Comp(ax[1], i); m.m[i][2] = Comp(ax[2], i); }
    int* rot = (int*)(e + 0x14);
    MatToRotator(m, rot[0], rot[1], rot[2]);
    float* loc = (float*)(e + 8);
    float* scale = (float*)(e + 0x20);
    loc[0] = rel.pos.x; loc[1] = rel.pos.y; loc[2] = rel.pos.z;
    for (int k = 0; k < 3; k++) scale[k] = Len(rel.ax[k]);
    *(unsigned*)(e + 4) = BoneName(b);
    r->moved = true;
}

bool IsKnownGun(const uint8_t* c) { return c && std::find(g_knownGuns, g_knownGuns + 8, c) != g_knownGuns + 8; }

void AddKnownGun(uint8_t* c)
{
    int i = 0;
    while (i < 7 && g_knownGuns[i] != c) i++;
    memmove(g_knownGuns + 1, g_knownGuns, i * sizeof(uint8_t*));
    g_knownGuns[0] = c;
}

// The gun relative to the hand with the wrist straight (the bind pose from its bone to the hand), from the game's
// attachment: a gun on the forearm is an extension of it, the hand inside.
void CaptureGun(const Att* r)
{
    int b = BoneIndex(r->bone);
    g_gun.serial = r->serial;
    g_gun.origSide = ArmOfBone(b);
    const Arm& a = g_sk.arm[g_gun.origSide];
    Pose rel = RotatorPose(r->rot);
    rel.pos = { r->loc[0], r->loc[1], r->loc[2] };
    Pose in = Compose(rel, Compose(RefComponent(b), Inverse(RefComponent(a.hand))));
    Vec3 ax[3];
    UnitAxes(in, ax);
    g_gun.inHand = { { ax[0], ax[1], ax[2] }, in.pos };
    g_gun.size = fabsf(r->scale[0]) > 1e-3f ? fabsf(r->scale[0]) : 1.0f;
    Log("ik: gun %p on bone %d (%s, %s arm): %.1f %.1f %.1f from the hand, size %.2f", r->comp, b,
        b == a.elbow ? "forearm" : b == a.hand ? "hand" : "weapon bone", g_gun.origSide ? "right" : "left",
        in.pos.x, in.pos.y, in.pos.z, g_gun.size);
}

// The posed gun into its attachment entry, on the gun hand's bone (with smooth Cybertronian morph retract/fold).
bool PlaceGunEntry(const Pose* pose)
{
    Att* r = FindAtt(g_gun.comp);
    int hb = g_sk.arm[g_gunSide].hand;
    if (!r || !g_gun.entry || hb < 0) return false;
    Pose g = g_gun.pose;
    const float gp = g_morphGunPhase;
    if (gp < 0.999f) {
        // Retract gun back into forearm and pitch-fold smoothly as it transforms into the robot arm
        float inv = 1.0f - gp;
        g.pos = Add(g.pos, Scale(g.ax[0], -16.0f * inv));
        Mat3 fold = AxisAngle(g.ax[1], 14.0f * 0.0174533f * inv);
        for (auto& a : g.ax) a = Mul(fold, a);
    }
    for (auto& a : g.ax) a = Scale(a, g_gun.size);
    WriteEntry(r, g_gun.entry, g, hb, pose);
    return true;
}

// Still a skeletal mesh component (as `mesh`): not freed or reused.
bool SameKind(const uint8_t* c, const uint8_t* mesh)
{
    __try { return c && *(const uintptr_t*)c == *(const uintptr_t*)mesh; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

const wchar_t* SkelName(const uint8_t* c)
{
    const uint8_t* skel = c ? *(uint8_t* const*)(c + kCompSkelMesh) : nullptr;
    const wchar_t* nm = skel ? NameOf(*(const unsigned*)(skel + 4)) : nullptr;
    return nm ? nm : L"?";
}

// ---- the arm model ----
// (memory of a pawn read while looking for it: only what is mapped and readable)
uintptr_t g_readLo, g_readHi;
bool Readable(const void* p, size_t n)
{
    uintptr_t a = (uintptr_t)p;
    if (a < 0x10000 || a + n < a) return false;
    if (a >= g_readLo && a + n <= g_readHi) return true;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    g_readLo = (uintptr_t)mbi.BaseAddress;
    g_readHi = g_readLo + mbi.RegionSize;
    return a + n <= g_readHi;
}

// A skeletal mesh component of this pawn whose model is an arm (CP_SoundwaveArm_SKEL; not a weapon: WEP_...).
bool IsArmModel(uint8_t* c, uint8_t* pawn, uint8_t* mesh)
{
    if (!c || c == mesh || *(uintptr_t*)c != *(uintptr_t*)mesh) return false;
    uint8_t* owner = *(uint8_t**)(c + kCompOwner);
    if (owner && owner != pawn) return false;
    uint8_t* skel = *(uint8_t**)(c + kCompSkelMesh);
    const wchar_t* nm = skel ? NameOf(*(unsigned*)(skel + 4)) : nullptr;
    return nm && wcsstr(nm, L"Arm") && !Starts(nm, L"WEP");
}

bool ArmModelAt(uint8_t* c, uint8_t* pawn, uint8_t* mesh)
{
    if (!Readable(c, kCompSkelMesh + 4)) return false;
    uint8_t* skel = *(uint8_t**)(c + kCompSkelMesh);
    if (*(uintptr_t*)c != *(uintptr_t*)mesh || !Readable(skel, 8)) return false;
    return IsArmModel(c, pawn, mesh);
}

// The arm model among an object's properties (a component, or in an array of them); `at`: the offset found.
uint8_t* FindArmModelIn(uint8_t* obj, int size, uint8_t* pawn, uint8_t* mesh, int& at)
{
    g_readLo = g_readHi = 0;
    __try {
        for (int o = 0x40; o < size; o += 4) {
            if (!Readable(obj + o, 12)) break;
            at = o;
            uint8_t* p = *(uint8_t**)(obj + o);
            if (ArmModelAt(p, pawn, mesh)) return p;
            int n = *(int*)(obj + o + 4), max = *(int*)(obj + o + 8);
            if (n < 1 || n > 64 || max < n || max > 1024 || !Readable(p, n * 4)) continue;
            for (int i = 0; i < n; i++) {
                uint8_t* c = ((uint8_t**)p)[i];
                if (ArmModelAt(c, pawn, mesh)) return c;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}

// The arm model before the game ever attached it: on the pawn, or on one of its inventory items (weapons).
uint8_t* FindArmModel(uint8_t* pawn, uint8_t* mesh)
{
    const int kPawnInvManager = 0x424, kInvChain = 0x1C8;
    int at = 0;
    if (uint8_t* c = FindArmModelIn(pawn, 0x1800, pawn, mesh, at)) {
        Log("ik: arm model %p (%ls) on the pawn +0x%X", c, SkelName(c), at);
        return c;
    }
    __try {
        uint8_t* inv = *(uint8_t**)(pawn + kPawnInvManager);
        uint8_t* item = inv ? *(uint8_t**)(inv + kInvChain) : nullptr;
        for (int k = 0; item && k < 32; k++, item = *(uint8_t**)(item + kInvChain)) {
            if (uint8_t* c = FindArmModelIn(item, 0x800, pawn, mesh, at)) {
                const wchar_t* in = NameOf(*(unsigned*)(item + 4));
                Log("ik: arm model %p (%ls) on %ls +0x%X", c, SkelName(c), in ? in : L"?", at);
                return c;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}

bool ArmWanted() { return g_armWanted && GetTickCount() - g_armWantedTick < 300 && !IKPawnIsVehicle(); }

void ReleaseArmModel()
{
    g_armOurs = false;
    uint8_t* comp = g_armComp, *mesh = g_armMesh;
    if (!comp || !mesh) { g_armAttachedByUs = false; return; }
    uint8_t* e = EntryOf(mesh, comp);
    Att* r = mesh == g_attMesh ? FindAtt(comp) : nullptr;
    if (r) {
        RestoreEntry(r, e);
        if (r->sized) { RestoreScale(comp); r->sized = false; }
    }
    if (g_armAttachedByUs) {
        if (r) DropAtt(r);
        if (e) WeaponsDetachOriginal(mesh, comp);
        Log("ik: arm model %p taken off", comp);
    }
    if (g_armWasHidden) *(uint32_t*)(comp + kCompFlags) |= kHiddenGame;
    g_armAttachedByUs = false;
}

// The gun in hand among the mesh's attachments (the mesh of Pawn.Weapon, on an arm), the arm model's entry, and the
// sizes: the gun at WeaponScale while in use, hidden while the hand is empty or holds the melee weapon; guns held
// before and still on an arm (the game lets go of a gun only after its put-away animation, and a pickup swaps
// guns) back where the game has them, hidden.
void UpdateGun(uint8_t* mesh)
{
    DWORD now = GetTickCount();
    if (mesh != g_attMesh) {   // another mesh: its attachments are new
        g_attCount = 0;
        g_attMesh = mesh;
        memset(g_knownGuns, 0, sizeof(g_knownGuns));
        g_gun.comp = nullptr;
        g_gun.serial = 0;
    }
    // the gun hand: the right one, or the left when the gun was taken there
    g_gunSide = VRGunHand() == 0 ? 0 : 1;
    g_gun.entry = nullptr;
    g_gun.posed = false;
    g_armEntry = nullptr;
    bool use = WeaponsMeleeHeld() != g_gunSide && VRGunHand() >= 0;
    uint8_t* att = *(uint8_t**)(mesh + kCompAttachments);
    int count = *(int*)(mesh + kCompAttachments + 4);
    // the weapon in hand (Pawn.Weapon) and its mesh components
    uint8_t* weapon = *(uint8_t**)((uint8_t*)g_pawn + kPawnWeapon);
    uint8_t* mine[2] = { weapon ? *(uint8_t**)(weapon + kWeaponMesh) : nullptr, weapon ? *(uint8_t**)(weapon + kWeaponMesh2) : nullptr };
    // (a weapon picked up may be drawn with a component of an earlier one of its kind - the weapon still names its
    // own, unattached: the gun is then the latest attached of its model)
    uint8_t* model = mine[0] ? *(uint8_t**)(mine[0] + kCompSkelMesh) : mine[1] ? *(uint8_t**)(mine[1] + kCompSkelMesh) : nullptr;
    uint8_t* found = nullptr, *same = nullptr, *sameEntry = nullptr;
    unsigned sameSerial = 0;
    bool live[kMaxAtt] = {};
    for (int i = 0; att && i < count && i < 64; i++) {
        uint8_t* e = att + i * 0x30;
        uint8_t* c = *(uint8_t**)e;
        if (!c || *(uintptr_t*)c != *(uintptr_t*)mesh) continue;   // skeletal meshes only
        Att* r = FindAtt(c);
        if (!r) r = RecordAtt(c, e);
        if (!r) continue;
        live[r - g_att] = true;
        if (WeaponsIsMeleeComp(c)) continue;   // (the melee weapon in a hand: weapons.cpp)
        if (!g_armComp && g_armPawn == g_pawn && IsArmModel(c, (uint8_t*)g_pawn, mesh)) {
            g_armComp = c;
            Log("ik: arm model %p (%ls), attached by the game", c, SkelName(c));
        }
        if (c == g_armComp) { g_armEntry = e; continue; }
        if (ArmOfBone(BoneIndex(r->bone)) < 0) continue;
        if ((c == mine[0] || c == mine[1]) && !found) { found = c; g_gun.entry = e; continue; }
        if (model && *(uint8_t**)(c + kCompSkelMesh) == model && r->serial > sameSerial) { same = c; sameEntry = e; sameSerial = r->serial; }
        if (IsKnownGun(c)) { RestoreEntry(r, e); SetScale(r, 0.001f); }
    }
    if (!found && same) { found = same; g_gun.entry = sameEntry; }
    // records of what is no longer attached (taken off without the detach hook: its Scale back if still a component)
    for (int i = g_attCount - 1; i >= 0; i--) {
        if (live[i]) continue;
        if (g_att[i].sized && SameKind(g_att[i].comp, mesh)) RestoreScale(g_att[i].comp);
        DropAtt(&g_att[i]);
    }
    static uint8_t* loggedWeapon;   // a weapon in hand whose gun is not on an arm: what the mesh has (once per weapon)
    if (!found && weapon && weapon != loggedWeapon) {
        loggedWeapon = weapon;
        const wchar_t* wn = NameOf(*(unsigned*)(weapon + 4));
        Log("ik: weapon %p (%ls) - its gun not found on an arm: meshes %p %p, %d attachments", weapon, wn ? wn : L"?", mine[0], mine[1], count);
        for (int i = 0; att && i < count && i < 64; i++) {
            uint8_t* e = att + i * 0x30;
            uint8_t* c = *(uint8_t**)e;
            int b = c ? BoneIndex(*(const unsigned*)(e + 4)) : -1;
            const wchar_t* cn = c ? NameOf(*(unsigned*)(c + 4)) : nullptr;
            const wchar_t* bn = b >= 0 ? NameOf(BoneName(b)) : nullptr;
            Log("ik:   %d: %p %ls on bone %d %ls (arm %d)%s", i, c, cn ? cn : L"?", b, bn ? bn : L"?", ArmOfBone(b),
                c == mine[0] || c == mine[1] ? " <- the weapon's" : "");
        }
    }
    Att* r = found ? FindAtt(found) : nullptr;
    if (!r) {
        g_gun.comp = nullptr;
        g_gun.entry = nullptr;
    } else {
        AddKnownGun(found);
        // new, or attached anew by the game (switched back, picked up): captured from the game's attachment
        if (found != g_gun.comp || r->serial != g_gun.serial) {
            g_gun.comp = found;
            CaptureGun(r);
        }
        g_gun.lastSeen = now;
        const float gunScaleLive = fmaxf(EffectiveWeaponScale() * g_morphGunPhase, 0.001f);
        SetScale(r, (use || g_morphGunPhase > 0.01f) ? gunScaleLive : 0.001f);
        // muzzle flashes: particle systems attached to the gun, right at the eyes; also gives the weapon's names
        uint8_t* fx = *(uint8_t**)(found + kCompAttachments);
        int fxCount = *(int*)(found + kCompAttachments + 4);
        uint8_t* skel = *(uint8_t**)(found + kCompSkelMesh);
        bool identify = skel != g_gun.skelMesh;
        std::wstring names;
        if (identify && skel) if (const wchar_t* nm = NameOf(*(unsigned*)(skel + 4))) names = nm;
        for (int i = 0; fx && i < fxCount && i < 16; i++) {
            uint8_t* e = fx + i * 0x30;
            uint8_t* c = *(uint8_t**)e;
            const wchar_t* nm = c ? NameOf(*(unsigned*)(c + 4)) : nullptr;
            if (!nm || !wcsstr(nm, L"ParticleSystemComponent")) continue;
            uint8_t* tmpl = *(uint8_t**)(c + 0x1B0);   // Template (MuzzleFlash_<weapon>_FX)
            const wchar_t* tn = tmpl ? NameOf(*(unsigned*)(tmpl + 4)) : nullptr;
            float* sc = (float*)(e + 0x20);
            sc[0] = sc[1] = sc[2] = use ? g_cfg.muzzleFlashScale : 0.001f;
            // a turret gun torn off and carried (MuzzleFlash_TurretIon_FX): its flash, made for a whole turret seen from
            // far behind, is a cloud over a quarter of the view, and the attachment's scale does not shrink it - its own does
            if (tn && wcsstr(tn, L"Turret")) *(float*)(c + kCompScale) = g_cfg.muzzleFlashScale;
            if (identify && tn) { names += L' '; names += tn; }
        }
        if (identify) {
            if (g_morphLastSkel && skel && g_morphLastSkel != skel && use) {
                g_swapMorph = 0.0f;   // mechanical deploy pop-in when switching between Weapon A and Weapon B
                VRHaptic(g_gunSide, 0.36f, 0.04f);
            }
            g_morphLastSkel = skel;
            g_gun.skelMesh = skel;
            g_gun.scoped = MatchesScopeList(names);
            g_gun.hasGrip = false;
            Log("ik: weapon '%ls'%s", names.c_str(), g_gun.scoped ? " - sniper scope" : "");
        }
        if (!g_gun.hasGrip && use) {
            // front grip from the gun's world bounds: on the barrel line through the middle of the gun, a third of
            // the way from the middle to the muzzle
            Pose w = Load((float*)(found + kCompLocalToWorld));
            const float* b = (const float*)(found + kCompBounds);
            float s = Len(w.ax[0]);
            if (s > 1e-3f && b[3] > 1.0f) {
                Pose inv = Inverse(w);
                Vec3 center = PointTo(inv, { b[0], b[1], b[2] });
                Vec3 x = Norm(w.ax[0]);
                float half = fabsf(b[3] * x.x) + fabsf(b[4] * x.y) + fabsf(b[5] * x.z);   // box support along the barrel
                g_gun.grip = { center.x + half / s * 0.35f, center.y, center.z };
                g_gun.hasGrip = true;
            }
        }
    }
    // the gun hidden by the game itself while still attached: a button used, a lever pulled - the hand does that empty
    // (before, the arm stayed posed on the hidden gun and the empty-hand model was kept away: an invisible hand)
    bool gameHid = r && (*(uint32_t*)(found + kCompFlags) & kHiddenGame);
    static bool loggedHid;
    if (gameHid != loggedHid) { loggedHid = gameHid; Log("ik: the game %s the gun - the hand %s", gameHid ? "hid" : "shows", gameHid ? "empty" : "holds it"); }
    // the gun arm is posed from the gun while it is in use - also for the moment between one gun and the next (no
    // free hand flashing up while switching)
    g_gun.held = use && !gameHid && (r || (g_gun.serial && now - g_gun.lastSeen < 150));
}

// ---------------------------------------------------------------------------------------------
// Arms

// Compose bind-pose transform in component space by walking parent chain from root.
static Pose BindPoseCompSpace(int bone)
{
    int chain[32], len = 0;
    for (int b = bone; b >= 0 && b < g_sk.n && len < 32; b = g_sk.parent[b]) chain[len++] = b;
    Pose acc = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } }, { 0, 0, 0 } };
    for (int i = len - 1; i >= 0; --i) acc = Compose(g_sk.ref[chain[i]], acc);
    return acc;
}

// Robot hand axes for a controller: fingers along the controller's forward axis, thumb up and a little inward
// (mirrored for the right hand), from the hand's own finger and thumb bones (or bind-pose forearm/up when fingerless).
void HandAxesFor(int side, const Pose* pose, const Vec3 ctrl[3], Vec3 out[3])
{
    const Arm& a = g_sk.arm[side];
    Vec3 cur[3];
    UnitAxes(pose[a.hand], cur);
    Vec3 inward = Scale(ctrl[1], side ? -0.3f : 0.3f);   // ctrl[1] = right
    Vec3 fW = ctrl[0], tW = Norm(Add(ctrl[2], inward));
    Vec3 fl, tl;
    if (a.finger < 0 || a.thumb < 0) {
        Pose bh = BindPoseCompSpace(a.hand);
        Pose be = (a.elbow >= 0) ? BindPoseCompSpace(a.elbow) : bh;
        Vec3 bhAx[3];
        UnitAxes(bh, bhAx);
        Vec3 bindFore = Sub(bh.pos, be.pos);
        bindFore = Len(bindFore) > 1e-3f ? Norm(bindFore) : Vec3{ 0, 0, -1 };
        Vec3 rDir = (g_sk.arm[0].shoulder >= 0 && g_sk.arm[1].shoulder >= 0)
            ? Norm(Sub(BindPoseCompSpace(g_sk.arm[1].shoulder).pos, BindPoseCompSpace(g_sk.arm[0].shoulder).pos))
            : Vec3{ 0, 1, 0 };
        Vec3 charFwd = Cross(rDir, Vec3{ 0, 0, 1 });
        charFwd = Len(charFwd) > 1e-3f ? Norm(charFwd) : Vec3{ 1, 0, 0 };
        Vec3 thumbRef = (fabsf(bindFore.z) > 0.45f) ? charFwd : Vec3{ 0, 0, 1 };
        Vec3 tBind = Norm(Sub(thumbRef, Scale(bindFore, Dot(thumbRef, bindFore))));
        fl = InFrame(bindFore, bhAx);
        tl = InFrame(tBind, bhAx);
        static void* s_loggedNoFing[2] = {};
        if (s_loggedNoFing[side] != g_sk.mesh) {
            s_loggedNoFing[side] = g_sk.mesh;
            Log("ik: fingerless HandAxesFor side=%d fore=(%.2f %.2f %.2f) fl=(%.2f %.2f %.2f) tl=(%.2f %.2f %.2f)",
                side, bindFore.x, bindFore.y, bindFore.z, fl.x, fl.y, fl.z, tl.x, tl.y, tl.z);
        }
    } else {
        fl = InFrame(Norm(Sub(pose[a.finger].pos, pose[a.hand].pos)), cur);
        tl = InFrame(Norm(Sub(pose[a.thumb].pos, pose[a.hand].pos)), cur);
    }
    Vec3 a1 = Norm(fl), a2 = Norm(Sub(tl, Scale(a1, Dot(tl, a1)))), a3 = Cross(a1, a2);
    Vec3 b1 = Norm(fW), b2 = Norm(Sub(tW, Scale(b1, Dot(b1, tW)))), b3 = Cross(b1, b2);
    for (int j = 0; j < 3; j++) out[j] = Add(Add(Scale(b1, Comp(a1, j)), Scale(b2, Comp(a2, j))), Scale(b3, Comp(a3, j)));
    Orthonormalize(out);
}

// The armour on the arm bones (ShoulderRobo*, ElbowRobo*) is placed from these frames, not from the slimmed bones:
// the shoulder pads turn half as far as the upper arm (they stay over the shoulder, as a deltoid does), the elbow
// plates go with the forearm, both at their full size.
Pose g_padFrame[2][2];      // per side: shoulder pads, elbow plates (component space)
bool g_padValid[2];
float g_foreExtra[2];       // per side: how much longer the forearm is than in the bind pose (component space)

// The bend of an arm: the direction of its bone and the elbow's hinge axis (the same for both bones of a
// two-bone limb) as a frame.
void BendFrame(Vec3 along, Vec3 hinge, Vec3 out[3])
{
    out[0] = Norm(along);
    out[1] = Norm(Sub(hinge, Scale(out[0], Dot(hinge, out[0]))));
    out[2] = Cross(out[0], out[1]);
}

// Twist (radians) about the unit axis d taking frame a onto frame b (their axis 1 compared, across d).
float TwistAbout(Vec3 d, const Vec3 a[3], const Vec3 b[3])
{
    int k = fabsf(Dot(a[1], d)) < 0.9f ? 1 : 2;
    Vec3 p = Norm(Sub(a[k], Scale(d, Dot(a[k], d)))), q = Norm(Sub(b[k], Scale(d, Dot(b[k], d))));
    return atan2f(Dot(Cross(p, q), d), Dot(p, q));
}

// An arm, rigid, from the bind pose (both arms are mirror images there, so they look the same): the clavicle
// shrugs a little when the hand is raised, the wrist goes to `wrist` - always, out of reach too (the hand and the
// gun stay on the controller: the arm points at it straight, stretches a little and then its forearm up to
// kMaxReach; past that the hand leaves the arm behind, not the controller), the elbow bends down, out and back from
// the hand, the forearm takes half of the wrist's roll and the hand gets `handAx` at `handSize`. Both bones and the
// armour on them are ArmSize thick (the upper arm also LimbThickness). With `holdAx` the forearm is part of the gun
// instead (see SolveGunArm).
const float kMaxReach = 1.12f;
const float kGunReach = 3.0f;   // the upper arm of the gun arm (the elbow stays in the gun's back end)
float g_gunArmDbg[5];       // debug (armdump aim): the gun arm's upper arm and forearm, the shoulder to the elbow wanted, got
void SolveArm(int side, Pose* pose, Vec3 wrist, const Vec3 ctrl[3], const Vec3 handAx[3], float handSize,
              const Vec3* holdAx = nullptr)
{
    const Arm& a = g_sk.arm[side];
    int clav = g_sk.parent[a.shoulder];
    Vec3 up = { 0, 0, 1 };
    Vec3 right = clav >= 0 && g_sk.arm[1 - side].shoulder >= 0 ? Norm(Sub(pose[g_sk.arm[1].shoulder].pos, pose[g_sk.arm[0].shoulder].pos)) : ctrl[1];
    Vec3 out = Scale(right, side ? 1.0f : -1.0f);

    // the bind pose of the arm on the clavicle as the body has it
    Pose rs = Compose(g_sk.ref[a.shoulder], clav >= 0 ? pose[clav] : pose[a.shoulder]);
    Pose re = Compose(g_sk.ref[a.elbow], rs), rh = Compose(g_sk.ref[a.hand], re);
    const float L1_bind = Len(Sub(re.pos, rs.pos)), L2_bind = Len(Sub(rh.pos, re.pos));
    const float destArmBoost = IKIsDestroyer() ? 1.08f : 1.12f;
    const float armLenScale = fminf(fmaxf(g_cfg.armLength * destArmBoost, 0.50f), 1.65f);
    float l1 = L1_bind * armLenScale, l2 = L2_bind * armLenScale;

    // shrug: smoothstep lift of the clavicle when raising hand overhead (up to 18 deg)
    if (clav >= 0) {
        auto smooth01 = [](float t) { t = fminf(fmaxf(t, 0.0f), 1.0f); return t * t * (3.0f - 2.0f * t); };
        Vec3 C = pose[clav].pos, c = Sub(rs.pos, C);
        float lift = smooth01(Dot(Sub(wrist, rs.pos), up) / fmaxf(l1 + l2, 1.0f));
        Vec3 axis = Cross(c, up);
        if (lift > 0.0f && Len(axis) > 1e-3f) {
            Mat3 r = AxisAngle(Norm(axis), lift * 18.0f * 0.0174533f);
            RotatePose(pose[clav], r);
            for (Pose* p : { &rs, &re, &rh }) { RotatePose(*p, r); p->pos = Add(C, Mul(r, Sub(p->pos, C))); }
        }
        // reach: smooth continuous clavicle pull as hand extends or crosses torso (0.45..1.05 reach, up to 24 deg)
        Vec3 toW = Sub(wrist, C);
        c = Sub(rs.pos, C);
        float reach = Len(Sub(wrist, rs.pos)) / fmaxf(l1 + l2, 1.0f);
        float reachW = smooth01((reach - 0.45f) / 0.60f);
        Vec3 axis2 = Cross(c, toW);
        if (reachW > 0.001f && Len(axis2) > 1e-3f && Len(toW) > 1e-3f) {
            float want = acosf(fminf(fmaxf(Dot(Norm(c), Norm(toW)), -1.0f), 1.0f));
            float ang = fminf(want * 0.65f, reachW * 24.0f * 0.0174533f);
            Mat3 r = AxisAngle(Norm(axis2), ang);
            RotatePose(pose[clav], r);
            for (Pose* p : { &rs, &re, &rh }) { RotatePose(*p, r); p->pos = Add(C, Mul(r, Sub(p->pos, C))); }
        }
    }
    Vec3 S = rs.pos;

    // the bind pose's bend: the elbow's side of the shoulder-wrist line, and the hinge
    Vec3 dir0 = Norm(Sub(rh.pos, S)), e0 = Sub(re.pos, S);
    Vec3 perp0 = Sub(e0, Scale(dir0, Dot(e0, dir0)));
    Vec3 hinge0 = Len(perp0) > 1e-3f ? Norm(Cross(perp0, dir0)) : Norm(Cross(out, dir0));
    Vec3 up0[3], fore0[3];
    BendFrame(e0, hinge0, up0);
    BendFrame(Sub(rh.pos, re.pos), hinge0, fore0);

    // the new bend
    Vec3 toT = Sub(wrist, S);
    Vec3 dir = Norm(toT);
    // still out of reach: the arm stretches a little (up to 10 %), so the hand gets there
    float stretch = fminf(fmaxf(Len(toT) / ((l1 + l2) * 0.999f), 1.0f), 1.1f);
    l1 *= stretch;
    l2 *= stretch;
    float dist = fminf(fmaxf(Len(toT), fabsf(l1 - l2) + 0.5f), (l1 + l2) * 0.999f);
    // hybrid anatomical elbow pole: back along forearm, down, out to side, plus natural forearm supination roll bias
    float rollOutBias = Dot(handAx[2], out) * 0.18f;
    Vec3 pole = Norm(Add(Add(Scale(ctrl[0], -0.58f), Scale(up, -0.82f)), Scale(out, 0.54f + rollOutBias)));
    Vec3 perp = Sub(pole, Scale(dir, Dot(pole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(out, Scale(dir, Dot(out, dir)));
    perp = Norm(perp);
    g_lastArmPoleC[side] = perp;
    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    float sinA = sqrtf(1.0f - cosA * cosA);
    Vec3 E = Add(S, Scale(Add(Scale(dir, cosA), Scale(perp, sinA)), l1));
    Vec3 H = wrist;   // (within reach S + dir * dist; out of reach the forearm takes the rest, below)
    Vec3 hinge = Norm(Cross(perp, dir));
    Vec3 up1[3], fore1[3];
    BendFrame(Sub(E, S), hinge, up1);
    BendFrame(Sub(H, E), hinge, fore1);

    Pose sh = rs, el = re;
    const float maxArmReach2 = holdAx ? (kMaxReach * armLenScale) : (IKIsDestroyer() ? 1.12f : 1.55f);
    float curForeLen = Len(Sub(H, E));
    float stretch1 = l1 / fmaxf(L1_bind, 1e-3f);
    float stretch2 = fminf(fmaxf(curForeLen / fmaxf(L2_bind, 1e-3f), 0.40f), maxArmReach2);
    if (IKIsDestroyer() && !holdAx) {
        stretch1 = fminf(fmaxf(stretch1, 0.78f), 1.12f);
        stretch2 = fminf(fmaxf(stretch2, 0.78f), 1.12f);
    }
    if (!holdAx && curForeLen > L2_bind * stretch2 + 1e-2f && curForeLen > 1e-3f) {
        H = Add(E, Scale(Sub(H, E), (L2_bind * stretch2) / curForeLen));
    }
    Vec3 foreDir = Sub(H, E);
    if (holdAx) {
        // the gun arm: the forearm turns into the gun from the elbow (the game hangs the gun on it, its back end
        // over the forearm) - fixed to it as the game has it, the wrist straight, the wrist at `wrist`, at the
        // gun's WeaponScale (the gun is drawn at it about the hand). The elbow goes where that puts it; the upper
        // arm gives (0.5..kGunReach of its length) and beyond that it falls short of the gun, which stays on the
        // controller.
        Vec3 rhAx[3];
        UnitAxes(rh, rhAx);
        Vec3 d = Norm(FromFrame(InFrame(Norm(Sub(rh.pos, re.pos)), rhAx), holdAx));   // the forearm, turned with the gun
        // (temporary, ElbowInGun*: the point the elbow goes for moved along the gun - forward, up, out - in drawn
        // forearm lengths, to calibrate where it goes into the gun)
        float fl = L2_bind * armLenScale * EffectiveWeaponScale();
        const float* eg = g_cfg.elbowInGun;
        Vec3 shift = Add(Add(Scale(ctrl[0], eg[0] * fl), Scale(ctrl[2], eg[1] * fl)), Scale(ctrl[1], (side ? 1.0f : -1.0f) * eg[2] * fl));
        Vec3 v = Sub(Add(Sub(wrist, Scale(d, fl)), shift), S);
        float len = Len(v);
        float k = fminf(fmaxf(len, 0.5f * L1_bind * armLenScale), kGunReach * L1_bind * armLenScale);
        g_gunArmDbg[0] = L1_bind * armLenScale; g_gunArmDbg[1] = L2_bind * armLenScale; g_gunArmDbg[2] = len; g_gunArmDbg[3] = k; g_gunArmDbg[4] = stretch;
        E = Add(S, Scale(len > 1e-3f ? Scale(v, 1.0f / len) : perp, k));
        foreDir = d;
        Vec3 dirN = Norm(Sub(H, S)), eN = Sub(E, S);
        Vec3 perpN = Sub(eN, Scale(dirN, Dot(eN, dirN)));
        BendFrame(eN, Len(perpN) > 1e-3f ? Norm(Cross(perpN, dirN)) : hinge, up1);
        RotatePose(sh, FrameToFrame(up0, up1));
        RotatePose(el, FrameToFrame(rhAx, holdAx));
        el.pos = E;
        stretch1 = k / fmaxf(L1_bind, 1e-3f);
        stretch2 = armLenScale;
    } else {
        RotatePose(sh, FrameToFrame(up0, up1));
        RotatePose(el, FrameToFrame(fore0, fore1));
        el.pos = E;
        // the forearm rolls half of the way the hand rolls past it
        Pose rigidHand = rh;
        RotatePose(rigidHand, FrameToFrame(fore0, fore1));
        Vec3 hr[3];
        UnitAxes(rigidHand, hr);
        float roll = TwistAbout(fore1[0], hr, handAx);
        RotatePose(el, AxisAngle(fore1[0], roll * 0.5f));
    }

    // the armour's frames: elbow plates on the forearm; shoulder pads halfway between the bind and the upper arm
    Vec3 mid[3] = { Add(up0[0], up1[0]), Add(up0[1], up1[1]), {} };
    Pose pad = rs;
    if (Len(mid[0]) > 0.2f && Len(mid[1]) > 0.2f) {
        BendFrame(mid[0], mid[1], mid);
        RotatePose(pad, FrameToFrame(up0, mid));
    } else {
        pad = sh;
    }
    // (the armour and the arm model on the empty hand at ArmSize across the bone, at their full length)
    float thick = fminf(fmaxf(g_cfg.armSize, 0.1f), 2.0f);
    g_padFrame[side][0] = pad;
    g_padFrame[side][1] = el;
    StretchThin(g_padFrame[side][0], Sub(E, S), 1.0f, thick);
    StretchThin(g_padFrame[side][1], foreDir, 1.0f, thick);
    if (holdAx)   // the elbow plates on the gun's back end, at its size
        for (auto& ax : g_padFrame[side][1].ax) ax = Scale(ax, EffectiveWeaponScale());
    g_padValid[side] = true;
    g_foreExtra[side] = holdAx ? 0.0f : Len(foreDir) - (L2_bind * armLenScale);

    const float kDestEmptyArmCross = 0.85f;
    const float shCross = IKIsDestroyer() ? (kDestEmptyArmCross * fminf(fmaxf(sqrtf(stretch1), 0.92f), 1.08f))
                                          : (g_cfg.limbThickness * thick);
    const float elCross = IKIsDestroyer() ? (kDestEmptyArmCross * fminf(fmaxf(sqrtf(stretch2), 0.92f), 1.08f))
                                          : thick;
    StretchThin(sh, Sub(E, S), stretch1, shCross);
    StretchThin(el, foreDir, stretch2, elCross);
    if (holdAx && !IKIsDestroyer()) {
        // During weapon <-> hand morph, smoothly blend forearm/hand scale between concealed (0.01) and full handSize
        const float kGone = 0.01f;
        const float armK = kGone + (1.0f - kGone) * g_morphArmPhase;
        for (auto& ax : el.ax) ax = Scale(ax, armK);
        handSize = kGone + (handSize - kGone) * g_morphArmPhase;
    }
    pose[a.shoulder] = sh;
    pose[a.elbow] = el;
    pose[a.hand].pos = H;
    SetAxes(pose[a.hand], handAx, handSize);
}

// A free hand (empty, holding the gun's front grip, or holding the melee weapon): the hand takes the
// controller's orientation and the wrist goes where the real hand is.
void SolveFreeArm(int side, Pose* pose, Vec3 target, const Vec3 ctrl[3])
{
    Vec3 want[3];
    HandAxesFor(side, pose, ctrl, want);
    SolveArm(side, pose, target, ctrl, want, g_cfg.handScale);
}

// Rotate a bone and all of its descendants rigidly about `pivot` by `dR` (component space).
void RotateSubtree(Pose* pose, int n, int rootBone, const Mat3& dR, Vec3 pivot)
{
    if (rootBone < 0 || rootBone >= n) return;
    bool under[kMaxBones] = {};
    under[rootBone] = true;
    for (int i = rootBone; i < n; ++i) {
        if (i != rootBone) {
            int p = g_sk.parent[i];
            if (p < 0 || !under[p]) continue;
            under[i] = true;
        }
        pose[i].pos = Add(pivot, Mul(dR, Sub(pose[i].pos, pivot)));
        RotatePose(pose[i], dR);
    }
}

// Move a bone (and carry its descendants rigidly) to a new rotation `newRot` and position `newPos`.
void MoveBoneSubtree(Pose* pose, int n, int rootBone, const Mat3& newRot, Vec3 newPos)
{
    if (rootBone < 0 || rootBone >= n) return;
    Vec3 oldPos = pose[rootBone].pos;
    Mat3 oldRot = PoseRotMat(pose[rootBone]);
    Mat3 dR = Mul(newRot, Tr3(oldRot));
    bool under[kMaxBones] = {};
    under[rootBone] = true;
    for (int i = rootBone; i < n; ++i) {
        if (i != rootBone) {
            int p = g_sk.parent[i];
            if (p < 0 || !under[p]) continue;
            under[i] = true;
        }
        pose[i].pos = Add(newPos, Mul(dR, Sub(pose[i].pos, oldPos)));
        RotatePose(pose[i], dR);
    }
}

// Singularity-free plane-locked 2-bone VR Leg IK solver (exact Bonelab sagittal knee hinge: zero outward twist,
// zero sideways frog splay across 0..165 deg bend, flat terrain-aligned foot orientation).
void SolveVRLeg(int side, Pose* pose, int n, Vec3 ankleWant, Vec3 kneePole, Vec3 footFwd, Vec3 footUp, bool useFootRot, bool* driven)
{
    int t = g_sk.thigh[side], k = g_sk.knee[side], a = g_sk.ankle[side];
    if (t < 0 || k < 0 || a < 0 || t >= n || k >= n || a >= n || g_sk.parent[k] != t || g_sk.parent[a] != k) return;
    Vec3 T = pose[t].pos, K = pose[k].pos, A = pose[a].pos;
    float l1 = Len(Sub(K, T)), l2 = Len(Sub(A, K));
    if (l1 < 1e-3f || l2 < 1e-3f) return;
    Mat3 oldFootRot = PoseRotMat(pose[a]);
    Vec3 toA = Sub(ankleWant, T);
    float rawDist = Len(toA);
    Vec3 dir = rawDist > 1e-3f ? Scale(toA, 1.0f / rawDist) : Scale(footUp, -1.0f);
    float maxL = (l1 + l2) * 0.992f;
    float minL = fabsf(l1 - l2) + 2.0f;
    float dist = fminf(fmaxf(rawDist, minL), maxL);
    Vec3 perp = Sub(kneePole, Scale(dir, Dot(kneePole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(footFwd, Scale(dir, Dot(footFwd, dir)));
    if (Len(perp) < 1e-3f) return;
    perp = Norm(perp);
    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    float sinA = sqrtf(fmaxf(1.0f - cosA * cosA, 0.0f));
    Vec3 K2 = Add(T, Scale(Add(Scale(dir, cosA), Scale(perp, sinA)), l1));
    Vec3 A2 = Add(T, Scale(dir, dist));

    const LegBind& lb = g_sk.legBind[side];
    if (lb.ok) {
        Vec3 planeN = Norm(Cross(dir, perp));
        Vec3 tDir = Norm(Sub(K2, T));
        Vec3 sDir = Norm(Sub(A2, K2));
        Vec3 tFwd = Norm(Cross(planeN, tDir));
        Vec3 sFwd = Norm(Cross(planeN, sDir));
        Mat3 thighRot = Mul(FrameCols(tDir, tFwd), lb.tRefFrameT);
        Mat3 kneeRot  = Mul(FrameCols(sDir, sFwd), lb.sRefFrameT);
        MoveBoneSubtree(pose, n, t, thighRot, T);
        MoveBoneSubtree(pose, n, k, kneeRot, K2);
        Mat3 footRot = oldFootRot;
        if (useFootRot) {
            Vec3 ff = Sub(footFwd, Scale(footUp, Dot(footFwd, footUp)));
            if (Len(ff) > 1e-3f) footRot = Mul(FrameCols(Norm(ff), Norm(footUp)), lb.footRefLocal);
        }
        MoveBoneSubtree(pose, n, a, footRot, A2);
    } else {
        Mat3 r1 = RotFromTo(Sub(K, T), Sub(K2, T));
        RotateSubtree(pose, n, t, r1, T);
        Mat3 r2 = RotFromTo(Sub(pose[a].pos, pose[k].pos), Sub(A2, K2));
        MoveBoneSubtree(pose, n, k, Mul(r2, PoseRotMat(pose[k])), K2);
        MoveBoneSubtree(pose, n, a, oldFootRot, A2);
    }
    driven[t] = driven[k] = driven[a] = true;
}

// Persistent Bonelab planted-foot & 3-bone spine VRIK state (world space)
struct PlantedFoot {
    bool  valid = false;
    Vec3  posW = {};
    Vec3  normalW = { 0, 0, 1 };
    float yawRad = 0.0f;
    bool  stepping = false;
    float stepT = 1.0f;
    Vec3  fromW = {}, toW = {};
    float fromYaw = 0.0f, toYaw = 0.0f;
};
static PlantedFoot g_vrikFoot[2];
static void* g_vrikFootPawn = nullptr;
static LARGE_INTEGER g_vrikLastT = {}, g_vrikFreq = {};
static float g_vrikStandW = 1.0f, g_vrikAirW = 0.0f;
static float g_vrikSpinePitch = 0.0f, g_vrikSpineRoll = 0.0f, g_vrikSpineYaw = 0.0f;

// Full Boneworks/Bonelab lower-body + 3-bone spine VRIK (runs on eye 0 before arm IK):
// - Telescopic capsule height compensation + athletic squat with 22% pelvis counterbalance
// - Planted-foot alternating stepper with WorldWallSweep terrain/slope grounding (zero foot slide!)
// - Airborne/climbing athletic leg tuck dangle
// - 3-vertebrae procedural spine lean (COM offset + crouch + sprint + landing spring + hand-reach twist)
void ApplyBoneworksVRIK(Pose* pose, int n, const Pose& compToWorld, const Pose& worldToComp,
                        float pelvisYawRel, float headYawRel, float dt, bool* driven)
{
    if (!g_cfg.crouchLegs || g_cfg.showBody <= 0 || WeaponsOnTurret()) {
        g_vrikFoot[0].valid = g_vrikFoot[1].valid = false;
        return;
    }
    for (int s = 0; s < 2; ++s) {
        if (g_sk.thigh[s] < 0 || g_sk.knee[s] < 0 || g_sk.ankle[s] < 0 ||
            g_sk.thigh[s] >= n || g_sk.knee[s] >= n || g_sk.ankle[s] >= n ||
            g_sk.parent[g_sk.knee[s]] != g_sk.thigh[s] || g_sk.parent[g_sk.ankle[s]] != g_sk.knee[s])
            return;
    }

    const float scale = fmaxf(Len(compToWorld.ax[0]), 1e-4f);
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);
    const uintptr_t pawnU = (uintptr_t)g_pawn;

    // Read pawn velocity & physics state (UE3 Actor.Velocity / Actor.physics)
    static int oVel = -2, oPhys = -2;
    if (oVel == -2) {
        oVel = PropOffset("Engine.Actor.Velocity");
        oPhys = PropOffset("Engine.Actor.physics");
    }
    float velF[3] = {};
    if (oVel > 0) ReadMem(pawnU + oVel, velF, 12);
    uint8_t phys = 1;
    if (oPhys > 0) ReadMem(pawnU + oPhys, &phys, 1);

    const bool inAir = (phys == 2);
    const bool climbing = CameraIsClimbing();
    const float hSpd = sqrtf(velF[0] * velF[0] + velF[1] * velF[1]);
    static bool s_destMoving = false;
    static void* s_destMovingPawn = nullptr;
    if (s_destMovingPawn != g_pawn) { s_destMovingPawn = g_pawn; s_destMoving = false; }
    bool stickMoving = false;
    if (IKIsDestroyer()) {
        if (inAir || climbing) s_destMoving = false;
        else if (!s_destMoving && hSpd > 95.0f) s_destMoving = true;
        else if (s_destMoving && hSpd < 45.0f) s_destMoving = false;
        stickMoving = s_destMoving;
    } else {
        stickMoving = (hSpd > 75.0f) && !inAir && !climbing;
    }

    const float cylDelta = CameraCylCenterDeltaUU();
    const float landDip = CameraLandDipUU();
    const float legTuck = CameraLegTuck01();
    const float drop = fmaxf(CameraHeadDropUU() - 0.04f * ws, 0.0f) + landDip;
    const float sprint01 = VRBonelabSprint01();

    const float bodyYawRad = g_bodyYaw + pelvisYawRel;
    const float headYawRad = g_bodyYaw + headYawRel;
    const Vec3 bodyFwdW   = { cosf(bodyYawRad), sinf(bodyYawRad), 0.0f };
    const Vec3 bodyRightW = { -sinf(bodyYawRad), cosf(bodyYawRad), 0.0f };
    const Vec3 upC        = Norm(DirTo(worldToComp, { 0, 0, 1 }));
    const Vec3 pelvisFwd  = Norm(DirTo(worldToComp, bodyFwdW));
    const Vec3 pelvisRight = Norm(DirTo(worldToComp, bodyRightW));

    const float leg = Len(Sub(pose[g_sk.knee[0]].pos, pose[g_sk.thigh[0]].pos)) +
                      Len(Sub(pose[g_sk.ankle[0]].pos, pose[g_sk.knee[0]].pos));
    if (leg < 10.0f) return;

    // 1) Telescopic capsule compensation + eye/shoulder torso elevation + squat drop + 22% Bonelab pelvis counterbalance
    const float compShift = -cylDelta / scale;
    const float crouchC = (legTuck > 0.05f || climbing) ? 0.0f : fminf(drop / scale, leg * 0.64f);
    const float squatBackC = crouchC * 0.22f;

    const float soleH0 = g_sk.legBind[0].ok ? g_sk.legBind[0].soleH : 14.0f;
    float baseFloorZ = compToWorld.pos.z;
    bool haveFloorZ = false;
    if (!inAir) {
        static float s_floorRel = 140.0f;
        static void* s_floorPawn = nullptr;
        static bool s_floorInit = false;
        const bool isDest = IKIsDestroyer();
        const float defRel = isDest ? 500.0f : 140.0f;
        if (s_floorPawn != g_pawn) {
            s_floorPawn = g_pawn;
            s_floorRel = defRel;
            s_floorInit = false;
        }
        Vec3f plLoc = {};
        if (ReadActorLocation(g_pawn, plLoc)) {
            const float maxProbe = isDest ? 800.0f : 320.0f;
            const float minRel = isDest ? 40.0f : 30.0f;
            const float maxRel = isDest ? 560.0f : 260.0f;
            float fpA[3] = { plLoc.x, plLoc.y, plLoc.z }, fpB[3] = { plLoc.x, plLoc.y, plLoc.z - maxProbe };
            float fhp[3] = {}, fhn[3] = {}, fht = 1.0f;
            float rawRel = defRel;
            if (WorldFloorSweep(pawnU, fpA, fpB, 14.0f, fhp, fhn, &fht) && fht > 0.03f && fhn[2] >= 0.70f) {
                rawRel = fminf(fmaxf(plLoc.z - fhp[2], minRel), maxRel);
                haveFloorZ = true;
            }
            if (haveFloorZ) {
                if (!s_floorInit || dt <= 0.0f) {
                    s_floorRel = rawRel;
                    s_floorInit = true;
                } else if (fabsf(rawRel - s_floorRel) > 2.0f) {
                    s_floorRel += (rawRel - s_floorRel) * fminf(dt / 0.08f, 1.0f);
                }
                baseFloorZ = plLoc.z - s_floorRel;
            }
        }
    }

    // Raise torso when animated idle/crouch posture sits below VR eye height, bounded so feet stay planted
    static float s_torsoLiftC = 0.0f;
    static void* s_torsoLiftPawn = nullptr;
    if (s_torsoLiftPawn != g_pawn) { s_torsoLiftPawn = g_pawn; s_torsoLiftC = 0.0f; }
    float wantLiftC = 0.0f, spineLiftC = 0.0f;
    if (g_sk.head >= 0 || g_sk.chest >= 0) {
        const int refBone = g_sk.head >= 0 ? g_sk.head : g_sk.chest;
        const float boneEyeOffW = (g_sk.head >= 0) ? (0.04f * ws) : (0.28f * ws);
        Vec3 refW = PointTo(compToWorld, Add(pose[refBone].pos, Scale(upC, compShift)));
        float gapW = (g_viewPos.z - boneEyeOffW) - (refW.z - crouchC * scale);
        float animThighW = PointTo(compToWorld, Add(pose[g_sk.thigh[0]].pos, Scale(upC, compShift))).z;
        float animAnkleW0 = PointTo(compToWorld, Add(pose[g_sk.ankle[0]].pos, Scale(upC, compShift))).z;
        float groundAnkleW0 = haveFloorZ ? (baseFloorZ + soleH0 * scale) : animAnkleW0;
        float thighAboveAnkle = (animThighW - fmaxf(animAnkleW0, groundAnkleW0)) / scale;
        const float targetFrac = IKIsDestroyer()
            ? (stickMoving ? 0.915f : 0.940f)
            : (stickMoving ? 0.945f : 0.975f);
        float maxStraightLiftC = fmaxf(leg * targetFrac - thighAboveAnkle, 0.0f);
        float wantRawC = fminf(fmaxf(gapW / scale, 0.0f), (0.45f * ws) / scale);
        // Smoothly straighten vanilla bent-knee combat stance whenever standing upright (crouchC near 0),
        // both while idle and walking, fading out smoothly as the player physically crouches
        if (!inAir && !climbing && maxStraightLiftC > 0.0f) {
            const float standW = 1.0f - fminf(fmaxf(crouchC / fmaxf(leg * 0.14f, 12.0f), 0.0f), 1.0f);
            wantRawC = fmaxf(wantRawC, maxStraightLiftC * standW);
        }
        wantLiftC = fminf(wantRawC, maxStraightLiftC);
        spineLiftC = IKIsDestroyer()
            ? 0.0f
            : fminf(fmaxf(wantRawC - wantLiftC, 0.0f), (0.14f * ws) / scale);
        if (g_legDbgFrames > 0 && IKIsDestroyer()) {
            Log("legdbg vrik animThighZ=%.1f animAnkZ=%.1f gndAnkZ=%.1f thAbv=%.1f want=%.1f lift=%.1f crouch=%.1f",
                animThighW, animAnkleW0, groundAnkleW0, thighAboveAnkle, wantRawC, s_torsoLiftC, crouchC);
        }
    }
    if (dt > 0.0f) {
        float kLift = fminf(dt / 0.10f, 1.0f);
        s_torsoLiftC += (wantLiftC - s_torsoLiftC) * kLift;
    } else {
        s_torsoLiftC = wantLiftC;
    }
    if (s_torsoLiftC > 0.25f || spineLiftC > 0.25f) {
        static DWORD s_liftLogAt = 0;
        static float s_lastLoggedLift = -1.0f;
        DWORD nwL = GetTickCount();
        if (fabsf(s_torsoLiftC + spineLiftC - s_lastLoggedLift) > 2.5f && nwL - s_liftLogAt > 1500) {
            s_liftLogAt = nwL;
            s_lastLoggedLift = s_torsoLiftC + spineLiftC;
            Log("ik: torso align lift=+%.1f uu spine=+%.1f uu (eyeZ=%.0f scale=%.0f crouchC=%.1f)",
                s_torsoLiftC, spineLiftC, g_viewPos.z, ws, crouchC);
        }
    }

    const float bodyDz = compShift + s_torsoLiftC - crouchC;

    // Snapshot raw animated ankle world positions (compensated to standing ground plane) BEFORE shifting body
    Vec3 animAnkleW[2];
    for (int s = 0; s < 2; ++s) {
        Vec3 aC = Add(pose[g_sk.ankle[s]].pos, Scale(upC, compShift));
        animAnkleW[s] = PointTo(compToWorld, aC);
    }

    if (fabsf(bodyDz) > 1e-3f || squatBackC > 1e-3f) {
        Vec3 shift = Sub(Scale(upC, bodyDz), Scale(pelvisFwd, squatBackC));
        for (int i = 0; i < n; ++i) pose[i].pos = Add(pose[i].pos, shift);
    }

    // 2) Smooth mode weights (Standing/Planted vs Walking vs Airborne/Climbing)
    const bool bonelabIK = g_cfg.physLocomotion != 0;
    const float wantAir = (inAir || climbing || legTuck > 0.04f) ? 1.0f : 0.0f;
    const float wantStand = (!stickMoving && wantAir < 0.5f) ? 1.0f : 0.0f;
    if (dt > 0.0f) {
        g_vrikAirW += (wantAir - g_vrikAirW) * fminf(dt / (climbing ? 0.045f : 0.09f), 1.0f);
        g_vrikStandW += (wantStand - g_vrikStandW) * fminf(dt / 0.13f, 1.0f);
        if (g_vrikAirW < 0.004f && wantAir == 0.0f) g_vrikAirW = 0.0f;
        if (g_vrikStandW < 0.004f && wantStand == 0.0f) g_vrikStandW = 0.0f;
    }

    Vec3 T0W = PointTo(compToWorld, pose[g_sk.thigh[0]].pos);
    Vec3 T1W = PointTo(compToWorld, pose[g_sk.thigh[1]].pos);
    Vec3 hipMidW = Scale(Add(T0W, T1W), 0.5f);
    float hipSpanW = Len(Sub(T1W, T0W));
    const float stanceHalfW = fmaxf(hipSpanW * (IKIsDestroyer() ? 0.48f : 0.58f), leg * scale * (IKIsDestroyer() ? 0.11f : 0.145f));
    if (!haveFloorZ) {
        baseFloorZ = fminf(animAnkleW[0].z, animAnkleW[1].z) - soleH0 * scale;
    }

    // Terrain raycast cache (35 ms / 6 uu XY)
    struct FloorSample { void* pawn; float x, y, z; Vec3 nrm; DWORD tick; };
    static FloorSample s_fc[4] = {};
    static int s_fcW = 0;
    const DWORD nowFc = GetTickCount();
    auto sampleFloor = [&](Vec3 refXY, float soleW, Vec3& outNormal) -> float {
        for (int ci = 0; ci < 4; ++ci) {
            if (s_fc[ci].pawn == g_pawn && (nowFc - s_fc[ci].tick) < 35u) {
                float dx = s_fc[ci].x - refXY.x, dy = s_fc[ci].y - refXY.y;
                if (dx * dx + dy * dy < 36.0f) { outNormal = s_fc[ci].nrm; return s_fc[ci].z + soleW; }
            }
        }
        outNormal = { 0, 0, 1 };
        float groundZ = baseFloorZ;
        float pa[3] = { refXY.x, refXY.y, hipMidW.z + 10.0f };
        float pb[3] = { refXY.x, refXY.y, baseFloorZ - 55.0f };
        float hp[3] = {}, hn[3] = {}, ht = 1.0f;
        uintptr_t ha = 0;
        if (WorldFloorSweep(pawnU, pa, pb, 6.0f, hp, hn, &ht, &ha) && ht > 0.05f && hn[2] >= 0.72f) {
            Vec3 nrm = Norm({ hn[0], hn[1], hn[2] });
            if (nrm.z < 0.90f) {
                float hL = sqrtf(nrm.x * nrm.x + nrm.y * nrm.y);
                float k = hL > 1e-4f ? (0.435f / hL) : 0.0f;
                nrm = Norm({ nrm.x * k, nrm.y * k, 0.90f });
            }
            outNormal = nrm;
            groundZ = hp[2];
        }
        s_fc[s_fcW] = { g_pawn, refXY.x, refXY.y, groundZ, outNormal, nowFc };
        s_fcW = (s_fcW + 1) & 3;
        return groundZ + soleW;
    };

    if (g_vrikFootPawn != g_pawn) {
        g_vrikFootPawn = g_pawn;
        g_vrikFoot[0].valid = g_vrikFoot[1].valid = false;
        g_destLiveHeadH = 0.0f;
    }

    Vec3 footTargetW[2];
    Vec3 footNormalW[2] = { { 0, 0, 1 }, { 0, 0, 1 } };
    float footYawW[2] = { bodyYawRad, bodyYawRad };
    float footPitchDeg[2] = { 0.0f, 0.0f };

    if (bonelabIK) {
        Vec3 homeW[2];
        for (int s = 0; s < 2; ++s) {
            float sideSign = (s == 0) ? -1.0f : 1.0f;
            float soleW = (g_sk.legBind[s].ok ? g_sk.legBind[s].soleH : 14.0f) * scale;
            homeW[s] = Add(Add(hipMidW, Scale(bodyFwdW, squatBackC * scale)), Scale(bodyRightW, sideSign * stanceHalfW));
            homeW[s].z = sampleFloor(homeW[s], soleW, footNormalW[s]);
            if (!g_vrikFoot[s].valid || Len(Sub(g_vrikFoot[s].posW, homeW[s])) > leg * scale * 1.45f) {
                g_vrikFoot[s].valid = true;
                g_vrikFoot[s].posW = homeW[s];
                g_vrikFoot[s].normalW = footNormalW[s];
                g_vrikFoot[s].yawRad = bodyYawRad;
                g_vrikFoot[s].stepping = false;
                g_vrikFoot[s].stepT = 1.0f;
            }
        }
        if (g_vrikStandW > 0.05f && g_vrikAirW < 0.5f) {
            const float stepDistThresh = leg * scale * 0.24f;
            const float stepYawThresh = 0.56f;
            if (!g_vrikFoot[0].stepping && !g_vrikFoot[1].stepping) {
                int bestS = -1;
                float bestScore = 0.0f;
                for (int s = 0; s < 2; ++s) {
                    Vec3 d = Sub(homeW[s], g_vrikFoot[s].posW);
                    float distXY = sqrtf(d.x * d.x + d.y * d.y);
                    float dYaw = fabsf(remainderf(bodyYawRad - g_vrikFoot[s].yawRad, 6.2831853f));
                    float score = fmaxf(distXY / fmaxf(stepDistThresh, 1.0f), dYaw / stepYawThresh);
                    if (score > 1.0f && score > bestScore) { bestScore = score; bestS = s; }
                }
                if (bestS >= 0) {
                    PlantedFoot& pf = g_vrikFoot[bestS];
                    pf.stepping = true; pf.stepT = 0.0f;
                    pf.fromW = pf.posW; pf.toW = homeW[bestS];
                    pf.fromYaw = pf.yawRad; pf.toYaw = bodyYawRad;
                }
            }
            for (int s = 0; s < 2; ++s) {
                PlantedFoot& pf = g_vrikFoot[s];
                float soleW = (g_sk.legBind[s].ok ? g_sk.legBind[s].soleH : 14.0f) * scale;
                if (pf.stepping) {
                    pf.stepT += dt / 0.21f;
                    pf.toW = homeW[s];
                    pf.toYaw = bodyYawRad;
                    if (pf.stepT >= 1.0f) {
                        pf.stepping = false; pf.stepT = 1.0f;
                        pf.posW = pf.toW; pf.yawRad = pf.toYaw;
                    } else {
                        float u = pf.stepT;
                        float sm = u * u * (3.0f - 2.0f * u);
                        pf.posW = Add(Scale(pf.fromW, 1.0f - sm), Scale(pf.toW, sm));
                        pf.posW.z += sinf(u * 3.14159265f) * (leg * scale * 0.14f);
                        pf.yawRad = pf.fromYaw + remainderf(pf.toYaw - pf.fromYaw, 6.2831853f) * sm;
                        footPitchDeg[s] = -sinf(u * 3.14159265f) * 14.0f;
                    }
                } else {
                    pf.posW.z = sampleFloor(pf.posW, soleW, pf.normalW);
                }
                footNormalW[s] = pf.normalW;
            }
        } else {
            for (int s = 0; s < 2; ++s) {
                float soleW = (g_sk.legBind[s].ok ? g_sk.legBind[s].soleH : 14.0f) * scale;
                g_vrikFoot[s].stepping = false; g_vrikFoot[s].stepT = 1.0f;
                Vec3 nrm;
                float gz = sampleFloor(animAnkleW[s], soleW, nrm);
                g_vrikFoot[s].posW = { animAnkleW[s].x, animAnkleW[s].y, inAir ? animAnkleW[s].z : gz };
                g_vrikFoot[s].normalW = nrm;
                g_vrikFoot[s].yawRad = bodyYawRad;
                footNormalW[s] = nrm;
            }
        }

        {
            static float s_destFiltFootZ[2] = {};
            static bool s_destFiltFootValid[2] = { false, false };
            static void* s_destFiltFootPawn = nullptr;
            if (s_destFiltFootPawn != g_pawn) {
                s_destFiltFootPawn = g_pawn;
                s_destFiltFootValid[0] = s_destFiltFootValid[1] = false;
            }
            for (int s = 0; s < 2; ++s) {
                Vec3 groundedAnim = animAnkleW[s];
                if (!inAir && !climbing) {
                    float soleW = (g_sk.legBind[s].ok ? g_sk.legBind[s].soleH : 14.0f) * scale;
                    Vec3 nrm;
                    float floorZ = sampleFloor(animAnkleW[s], soleW, nrm);
                    float animLift = fmaxf(animAnkleW[s].z - (baseFloorZ + soleW), 0.0f);
                    groundedAnim.z = fmaxf(floorZ + animLift, floorZ);
                    if (g_vrikStandW < 0.5f) footNormalW[s] = nrm;
                }
                footTargetW[s] = Add(Scale(groundedAnim, 1.0f - g_vrikStandW), Scale(g_vrikFoot[s].posW, g_vrikStandW));
                footYawW[s] = bodyYawRad + remainderf(g_vrikFoot[s].yawRad - bodyYawRad, 6.2831853f) * g_vrikStandW;
                if (IKIsDestroyer() && !inAir && !climbing && !g_vrikFoot[s].stepping) {
                    if (!s_destFiltFootValid[s] || dt <= 0.0f) {
                        s_destFiltFootZ[s] = footTargetW[s].z;
                        s_destFiltFootValid[s] = true;
                    } else {
                        float dead = stickMoving ? 1.5f : 3.0f;
                        if (fabsf(footTargetW[s].z - s_destFiltFootZ[s]) > dead) {
                            s_destFiltFootZ[s] += (footTargetW[s].z - s_destFiltFootZ[s]) * fminf(dt / 0.06f, 1.0f);
                        }
                        footTargetW[s].z = s_destFiltFootZ[s];
                    }
                } else {
                    s_destFiltFootValid[s] = false;
                }
            }
        }
        // Keep left & right feet evenly balanced when standing on uneven seams/steps (prevents crooked Destroyer stance)
        if (!inAir && !climbing && g_vrikStandW > 0.5f) {
            const float maxFootDelta = leg * scale * 0.22f;
            float dzLR = footTargetW[0].z - footTargetW[1].z;
            if (fabsf(dzLR) > maxFootDelta) {
                float midZ = 0.5f * (footTargetW[0].z + footTargetW[1].z);
                footTargetW[0].z = midZ + copysignf(maxFootDelta * 0.5f, dzLR);
                footTargetW[1].z = midZ - copysignf(maxFootDelta * 0.5f, dzLR);
            }
        }

        if (g_vrikAirW > 0.005f) {
            const float tk = fminf(fmaxf(legTuck, 0.0f), 1.0f);
            const float hangYawRad = climbing ? headYawRad : bodyYawRad;
            const Vec3 hangFwdW = { cosf(hangYawRad), sinf(hangYawRad), 0.0f };
            const Vec3 hangRightW = { -sinf(hangYawRad), cosf(hangYawRad), 0.0f };
            const float velFwd = climbing ? 0.0f : (velF[0] * hangFwdW.x + velF[1] * hangFwdW.y);
            const float strideBias = climbing ? 0.0f : (fminf(fmaxf(velFwd / 1400.0f, -1.0f), 1.0f) * (leg * scale * 0.14f));
            const float effAirW = climbing ? 1.0f : g_vrikAirW;
            for (int s = 0; s < 2; ++s) {
                float sideSign = (s == 0) ? -1.0f : 1.0f;
                float hangLen = climbing ? (leg * scale * 0.64f) : (leg * scale * (0.84f - 0.42f * tk));
                float fwdOff = climbing ? (-leg * scale * 0.12f)
                    : ((s == 0 ? strideBias : -strideBias) * (1.0f - 0.7f * tk) - leg * scale * (0.06f + 0.14f * tk));
                Vec3 airAnkle = Add(hipMidW, Add(Scale(hangRightW, sideSign * stanceHalfW), Scale(hangFwdW, fwdOff)));
                airAnkle.z = hipMidW.z - hangLen;
                footTargetW[s] = Add(Scale(footTargetW[s], 1.0f - effAirW), Scale(airAnkle, effAirW));
                footNormalW[s] = Norm(Add(Scale(footNormalW[s], 1.0f - effAirW), Scale(Vec3{ 0, 0, 1 }, effAirW)));
                footYawW[s] = hangYawRad;
                footPitchDeg[s] += effAirW * (climbing ? 12.0f : (15.0f * (1.0f - 0.35f * tk)));
            }
        }

        // Slope pelvis dip adaptation
        if (g_vrikStandW > 0.2f && g_vrikAirW < 0.2f && !climbing) {
            float maxReach = leg * scale * 0.96f;
            float needDipW = 0.0f;
            for (int s = 0; s < 2; ++s) {
                float d = Len(Sub(footTargetW[s], s == 0 ? T0W : T1W));
                if (d > maxReach) needDipW = fmaxf(needDipW, d - maxReach);
            }
            needDipW = fminf(needDipW, leg * scale * 0.22f) * g_vrikStandW;
            if (needDipW > 0.5f) {
                Vec3 dipV = Scale(upC, -needDipW / scale);
                for (int i = 0; i < n; ++i) pose[i].pos = Add(pose[i].pos, dipV);
            }
        }

        // Destroyer Shockwave Stomp (R3) heavy-mech right-leg slam animation
        float stompT = 0.0f;
        const bool stomping = IKIsDestroyer() && !inAir && !climbing && BossModeStompProgress(stompT);
        if (stomping) {
            auto sm = [](float u) { u = fminf(fmaxf(u, 0.0f), 1.0f); return u * u * (3.0f - 2.0f * u); };
            float liftAmt = 0.0f, fwdAmt = 0.0f, pitchAmt = 0.0f, pelvDip = 0.0f;
            if (stompT < 0.34f) {
                float u = sm(stompT / 0.34f);
                liftAmt = 330.0f * u;
                fwdAmt  = 135.0f * u;
                pitchAmt = -18.0f * u;
            } else if (stompT < 0.44f) {
                float u = (stompT - 0.34f) / 0.10f;
                float slam = 1.0f - u * u;
                liftAmt = 330.0f * slam;
                fwdAmt  = 135.0f - 60.0f * (u * u);
                pitchAmt = -18.0f * slam;
            } else {
                float u = sm((stompT - 0.44f) / 0.56f);
                fwdAmt = 75.0f * (1.0f - u);
                if (stompT < 0.75f) {
                    float du = (stompT - 0.44f) / 0.31f;
                    pelvDip = 45.0f * (1.0f - sm(du));
                }
            }
            if (pelvDip > 0.5f) {
                Vec3 dipC = Scale(upC, -pelvDip / scale);
                for (int i = 0; i < n; ++i) pose[i].pos = Add(pose[i].pos, dipC);
            }
            footTargetW[1] = Add(footTargetW[1], Scale(bodyFwdW, fwdAmt));
            footTargetW[1].z += liftAmt;
            footPitchDeg[1] += pitchAmt;
        }

        // (Closed-loop s_destLegStraightW feedback lift removed — upright leg height is driven open-loop via wantLiftC)

        // Solve BOTH legs via sagittal SolveVRLeg (always active on Destroyer so boots never sink underground while walking!)
        if (g_vrikStandW > 0.02f || g_vrikAirW > 0.02f || crouchC > 0.5f || landDip > 0.5f || IKIsDestroyer() || stomping) {
            for (int s = 0; s < 2; ++s) {
                float sideSign = (s == 0) ? -1.0f : 1.0f;
                Vec3 fFwdW = { cosf(footYawW[s]), sinf(footYawW[s]), 0.0f };
                Vec3 fRightW = { -sinf(footYawW[s]), cosf(footYawW[s]), 0.0f };
                Vec3 refFwdW = climbing ? fFwdW : bodyFwdW;
                Vec3 refRightW = climbing ? fRightW : bodyRightW;
                Vec3 kneePoleW = Norm(Add(Add(Scale(refFwdW, 0.70f), Scale(fFwdW, 0.30f)), Scale(refRightW, sideSign * 0.08f)));
                Vec3 fUpW = footNormalW[s];
                if (fabsf(footPitchDeg[s]) > 0.5f) {
                    float pr = footPitchDeg[s] * 0.0174533f;
                    fFwdW = Norm(Add(Scale(fFwdW, cosf(pr)), Scale(fUpW, -sinf(pr))));
                    fUpW = Norm(Cross(fRightW, fFwdW));
                    if (fUpW.z < 0.0f) fUpW = Scale(fUpW, -1.0f);
                }
                SolveVRLeg(s, pose, n, PointTo(worldToComp, footTargetW[s]),
                           Norm(DirTo(worldToComp, kneePoleW)),
                           Norm(DirTo(worldToComp, fFwdW)),
                           Norm(DirTo(worldToComp, fUpW)), true, driven);
            }
        }

        // 3) 3-Bone Procedural Spine Lean (COM offset + squat pitch + Bonelab sprint lean + landing spring)
        int spValid = 0;
        for (int k = 0; k < 3; ++k) if (g_sk.spine[k] >= 0 && g_sk.spine[k] < n) ++spValid;
        if (spValid > 0) {
            Vec3 footMidW = Scale(Add(footTargetW[0], footTargetW[1]), 0.5f);
            Vec3 overFeet = Sub(g_viewPos, footMidW);
            float fwdM = (overFeet.x * bodyFwdW.x + overFeet.y * bodyFwdW.y) / ws;
            float sideM = (overFeet.x * bodyRightW.x + overFeet.y * bodyRightW.y) / ws;
            float leanFwdDeg  = fminf(fmaxf(fwdM * 24.0f, -10.0f), 16.0f);
            float leanSideDeg = fminf(fmaxf(sideM * 22.0f, -14.0f), 14.0f);
            float crouchPitchDeg = (crouchC / leg) * 24.0f;
            float sprintPitchDeg = 0.0f;   // no walk/sprint forward swing leaking into shoulders/arms
            float landPitchDeg   = fminf(landDip / 45.0f, 1.0f) * 9.0f;
            float targetPitch = climbing ? 4.0f : fminf(fmaxf(leanFwdDeg + crouchPitchDeg + sprintPitchDeg + landPitchDeg, -10.0f), 26.0f);
            float targetRoll  = climbing ? 0.0f : leanSideDeg;
            float targetYaw   = climbing ? 0.0f : fminf(fmaxf(remainderf(headYawRad - bodyYawRad, 6.2831853f) * 57.29578f * 0.28f, -22.0f), 22.0f);
            float spAlpha = fminf(dt / 0.08f, 1.0f);
            g_vrikSpinePitch += (targetPitch - g_vrikSpinePitch) * spAlpha;
            g_vrikSpineRoll  += (targetRoll  - g_vrikSpineRoll)  * spAlpha;
            g_vrikSpineYaw   += (targetYaw   - g_vrikSpineYaw)   * spAlpha;
            if (fabsf(g_vrikSpinePitch) > 0.3f || fabsf(g_vrikSpineRoll) > 0.3f || fabsf(g_vrikSpineYaw) > 0.3f) {
                const float w3[3] = { 0.25f, 0.35f, 0.40f };
                float wSum = 0.0f;
                for (int k = 0; k < 3; ++k) if (g_sk.spine[k] >= 0 && g_sk.spine[k] < n) wSum += w3[k];
                const float kDeg2Rad = 0.0174533f;
                Vec3 pitchAxis = Norm(Cross(upC, pelvisFwd));
                for (int k = 0; k < 3; ++k) {
                    int sb = g_sk.spine[k];
                    if (sb < 0 || sb >= n) continue;
                    float frac = w3[k] / fmaxf(wSum, 0.01f);
                    Mat3 dR = Mul(AxisAngle(upC, g_vrikSpineYaw * frac * kDeg2Rad),
                              Mul(AxisAngle(pitchAxis, g_vrikSpinePitch * frac * kDeg2Rad),
                                  AxisAngle(pelvisFwd, g_vrikSpineRoll * frac * kDeg2Rad)));
                    RotateSubtree(pose, n, sb, dR, pose[sb].pos);
                }
            }
        }
        // Bounded upper-spine lift when eyes sit above max leg extension so shoulders never droop while feet stay planted
        if (spineLiftC > 0.1f && g_sk.chest >= 0 && g_sk.chest < n) {
            bool upTree[kMaxBones] = {};
            Vec3 upShift = Scale(upC, spineLiftC);
            for (int i = 0; i < n; ++i) {
                int p = g_sk.parent[i];
                upTree[i] = (i == g_sk.chest) || (p >= 0 && upTree[p] && i != g_sk.thigh[0] && i != g_sk.thigh[1]);
                if (upTree[i]) pose[i].pos = Add(pose[i].pos, upShift);
            }
        }
        if (IKIsDestroyer() && !inAir && !climbing && g_sk.head >= 0 && g_sk.head < n) {
            Vec3 liveHeadW = PointTo(compToWorld, pose[g_sk.head].pos);
            float groundZ = 0.5f * (footTargetW[0].z + footTargetW[1].z) - soleH0 * scale;
            float liveH = (liveHeadW.z - groundZ) + crouchC * scale + landDip;
            if (liveH > 400.0f && liveH < 2600.0f) {
                if (g_destLiveHeadH <= 10.0f || dt <= 0.0f) g_destLiveHeadH = liveH;
                else g_destLiveHeadH += (liveH - g_destLiveHeadH) * fminf(dt / 0.12f, 1.0f);
            }
            if (g_legDbgFrames > 0) {
                Vec3 liveShW = (g_sk.arm[0].shoulder >= 0) ? PointTo(compToWorld, pose[g_sk.arm[0].shoulder].pos) : Vec3{};
                Vec3 liveThW = PointTo(compToWorld, pose[g_sk.thigh[0]].pos);
                Log("legdbg liveZ head=%.1f sh=%.1f th=%.1f ankTgt=%.1f gnd=%.1f liveH=%.1f smoothH=%.1f",
                    liveHeadW.z, liveShW.z, liveThW.z, footTargetW[0].z, groundZ, liveH, g_destLiveHeadH);
            }
        }
    } else if (crouchC > 0.01f) {
        Vec3 kneeFwd[2] = {
            Norm(Add(pelvisFwd, Scale(pelvisRight, -0.08f))),
            Norm(Add(pelvisFwd, Scale(pelvisRight,  0.08f)))
        };
        for (int s = 0; s < 2; ++s)
            SolveVRLeg(s, pose, n, PointTo(worldToComp, animAnkleW[s]), kneeFwd[s], pelvisFwd, upC, true, driven);
    }
}

// A leg of a crouching body: legacy fallback kept for reference.
void CrouchLeg(int side, Pose* pose, Vec3 ankle, Vec3 fwd, bool* driven)
{
    int t = g_sk.thigh[side], k = g_sk.knee[side], a = g_sk.ankle[side];
    if (g_sk.parent[k] != t || g_sk.parent[a] != k) return;
    Vec3 T = pose[t].pos, K = pose[k].pos, A = pose[a].pos;
    float l1 = Len(Sub(K, T)), l2 = Len(Sub(A, K));
    Vec3 dir = Norm(Sub(ankle, T));
    float dist = fminf(fmaxf(Len(Sub(ankle, T)), fabsf(l1 - l2) + 0.5f), l1 + l2 - 0.05f);
    Vec3 perp = Sub(fwd, Scale(dir, Dot(fwd, dir)));
    if (Len(perp) < 1e-3f) return;
    perp = Norm(perp);
    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    Vec3 K2 = Add(T, Scale(Add(Scale(dir, cosA), Scale(perp, sqrtf(1.0f - cosA * cosA))), l1));
    Vec3 A2 = Add(T, Scale(dir, dist));
    Mat3 r1 = RotFromTo(Sub(K, T), Sub(K2, T));
    RotatePose(pose[t], r1);
    RotatePose(pose[k], Mul(RotFromTo(Mul(r1, Sub(A, K)), Sub(A2, K2)), r1));
    pose[k].pos = K2;
    pose[a].pos = A2;
    driven[t] = driven[k] = driven[a] = true;
}

// Fingers of a hand: from the bind pose (open hand) bent towards the palm by curl[] (0..1: index, middle, ring, thumb).
static void ApplyFingerCurl(const int fb[4][2], const Pose* ref, const int* parent, int n, int hand,
                            float palmSign, Pose* pose, const float curl[4], bool* driven,
                            const int* pinky = nullptr)
{
    if (hand < 0 || hand >= n || fb[0][0] < 0 || fb[1][0] < 0 || fb[3][0] < 0) return;
    // in the hand's own frame: along the fingers, across the knuckles, and the palm normal
    Vec3 along = Norm(ref[fb[1][0]].pos);
    Vec3 across = (fb[2][0] >= 0 && fb[2][0] < n)
        ? Norm(Sub(ref[fb[0][0]].pos, ref[fb[2][0]].pos))
        : Norm(Sub(ref[fb[0][0]].pos, ref[fb[1][0]].pos));
    Vec3 palm = Norm(Cross(along, across));
    if (Dot(palm, ref[fb[3][0]].pos) < 0.0f) palm = Scale(palm, -1.0f);
    palm = Scale(palm, palmSign < 0 ? -1.0f : 1.0f);
    const float kBase = 75.0f * 0.0174533f, kTip = 85.0f * 0.0174533f, kThumbBase = 35.0f * 0.0174533f, kThumbTip = 50.0f * 0.0174533f;
    // straight fingers: the bind pose has them spread and drooping (a pointing finger looked crooked), so each
    // finger is first laid flat along the hand (wrist -> middle knuckle), its tip in line with its base
    auto boneDir = [&](int a1, int a2) { return a2 >= 0 && a2 < n ? Norm(DirTo(ref[a1], ref[a2].pos)) : along; };
    Vec3 straight = Norm(Sub(along, Scale(palm, Dot(along, palm))));
    for (int f = 0; f < 5; f++) {
        int b1 = (f < 4) ? fb[f][0] : (pinky ? pinky[0] : -1);
        int b2 = (f < 4) ? fb[f][1] : (pinky ? pinky[1] : -1);
        if (b1 < 0 || b1 >= n) continue;
        int p1 = (parent[b1] >= 0 && parent[b1] < n) ? parent[b1] : hand;
        float c = fminf(fmaxf(curl[f < 4 ? f : 2], 0.0f), 1.0f);
        Vec3 bdir = boneDir(b1, b2);
        Vec3 dir = f == 3 ? bdir : straight;
        Vec3 axis = Norm(Cross(dir, palm));   // turning dir about it moves it towards the palm
        Pose l1 = ref[b1];
        if (f != 3) RotatePose(l1, RotFromTo(bdir, straight));
        RotatePose(l1, AxisAngle(axis, c * (f == 3 ? kThumbBase : kBase)));
        pose[b1] = Compose(l1, pose[p1]);
        if (driven) driven[b1] = true;
        if (b2 < 0 || b2 >= n || parent[b2] != b1) continue;
        Vec3 u[3];
        UnitAxes(l1, u);
        Pose l2 = ref[b2];
        if (f != 3) for (int k = 0; k < 3; k++) l2.ax[k] = Scale(Vec3{ k == 0 ? 1.0f : 0, k == 1 ? 1.0f : 0, k == 2 ? 1.0f : 0 }, Len(l2.ax[k]));
        RotatePose(l2, AxisAngle(Norm(InFrame(axis, u)), c * (f == 3 ? kThumbTip : kTip)));
        pose[b2] = Compose(l2, pose[b1]);
        if (driven) driven[b2] = true;
    }
}

void PoseFingers(int side, Pose* pose, const float curl[4], bool* driven)
{
    ApplyFingerCurl(g_sk.fingers[side], g_sk.ref, g_sk.parent, g_sk.n, g_sk.arm[side].hand,
                    (float)g_cfg.fingerPalmSign, pose, curl, driven);
}

// The arm carrying the gun, as the game has it: the forearm turns into the gun from the elbow (the gun hangs on the
// forearm, its back end over it) - the gun aimed as the controller is (barrel = forward, its up = up) and held where
// the real hand is, the forearm fixed to it (wrist straight), the upper arm reaching that elbow. The hand is a fist
// on the gun's grip, at its full size.
void SolveGunArm(Pose* pose, Vec3 target, const Vec3 ctrl[3])
{
    const Arm& a = g_sk.arm[g_gunSide];
    bool mirrored = g_gunSide != g_gun.origSide;   // (taken into the other hand)
    Pose handInGun = Inverse(g_gun.inHand);
    // the gun is drawn at EffectiveWeaponScale() about its origin: the hand stays on its grip
    Vec3 hp = Scale(handInGun.pos, EffectiveWeaponScale());
    if (mirrored) hp.y = -hp.y;
    Vec3 holdAx[3], handAx[3];
    HandAxesFor(g_gunSide, pose, ctrl, handAx);
    if (mirrored) {
        for (int j = 0; j < 3; j++) holdAx[j] = handAx[j];
    } else {
        for (int j = 0; j < 3; j++) holdAx[j] = FromFrame(handInGun.ax[j], ctrl);
        Orthonormalize(holdAx);
    }
    SolveArm(g_gunSide, pose, target, ctrl, handAx, g_cfg.handScale, holdAx);
    g_gun.pose = { { ctrl[0], ctrl[1], ctrl[2] }, Sub(pose[a.hand].pos, FromFrame(hp, ctrl)) };
    g_gun.posed = true;
}

// The gun in component space as posed, at the size it is drawn (component units per gun unit).
Pose GunInComponent()
{
    Pose g = g_gun.pose;
    for (auto& a : g.ax) a = Scale(a, g_gun.size * EffectiveWeaponScale());
    return g;
}

// The arm model on the empty right hand: where the game attaches it on the forearm, relative to the forearm as
// posed at its full thickness (the elbow plates' frame; the bone itself is slimmed), written onto the hand bone
// (not sheared). The plates in the bind pose (the mod's empty hand) run along the model's +x from its root, and the
// game attaches the root to the elbow bone, whose +x points back at the shoulder: the shell turned half about y lies
// on the forearm as the left forearm's armour, mirrored (its blade on the outside, the point at the hand; about z it
// lay turned over - the headset). It keeps to the wrist: shifted toward the hand as far as the forearm is stretched.
// In the bind pose it lies on the elbow's own frame, not as the game last attached it: the game attaches it turned
// half about y once a gun has been drawn (rot 32768 0 0), not turned at the level start - with that turn too the
// shell lay turned back, behind the hand (the headset, after a weapon switch).
bool PlaceArmModel(const Pose* pose)
{
    Att* r = FindAtt(g_armComp);
    int hb = g_sk.arm[1].hand;
    if (!r || !g_armEntry || hb < 0) return false;
    if (BoneIndex(r->bone) != g_sk.arm[1].elbow) { RestoreEntry(r, g_armEntry); return false; }
    bool bind = g_armOurs && !g_armBindOff;
    static const int kNoTurn[3] = {};
    Pose rel = RotatorPose(bind ? kNoTurn : r->rot);
    for (int k = 0; k < 3; k++) rel.ax[k] = Scale(rel.ax[k], r->scale[k]);
    rel.pos = bind ? Vec3{} : Vec3{ r->loc[0], r->loc[1], r->loc[2] };
    if (bind) {
        static const Pose kTurn[2] = { { { { -1, 0, 0 }, { 0, -1, 0 }, { 0, 0, 1 } }, {} },
                                       { { { -1, 0, 0 }, { 0, 1, 0 }, { 0, 0, -1 } }, {} } };
        Pose t = kTurn[g_armTurn & 1];
        t.pos = { -(g_foreExtra[1] + g_armShift[0]), g_armShift[1], g_armShift[2] };
        rel = Compose(t, rel);
    }
    WriteEntry(r, g_armEntry, Compose(rel, g_padFrame[1][1]), hb, pose);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Frame state shared with the right-eye replay and with vr.cpp
Pose g_frozen[kMaxBones];
int g_frozenCount;
float g_robotSpan;              // the robot's arm span (world units), 0 until measured
float g_robotEye;               // the robot's eye height above its feet (world units)
Pose g_frozenL2W;
Vec3 g_frozenPawn;
Pose g_gunWorld;               // the gun in the world as last posed (front grip for the two-handed hold)
bool g_gunWorldValid;
volatile long g_armDump;        // debug "armdump": the right arm's bones as animated, once
volatile long g_legDbgFrames;   // debug "legdbg [frames]": log leg bone transforms & L2W yaw
Vec3 g_gripWorld;               // the right hand target (world) when it was posed
Vec3 g_ctrlWorld[3];            // the right controller's axes then

// LocalToWorld the engine is about to give the component: the pawn's current location and rotation, with the mesh's
// offset from the pawn measured from the previous frame (LocalToWorld is still last frame's at this point).
// (The pitch too: on a mounted turret the game pitches the seated robot with the gun.)
Pose PredictComponentToWorld(uint8_t* comp)
{
    static Vec3 prevPawn;
    static bool prevValid;
    Pose m = Load((float*)(comp + kCompLocalToWorld));
    Vec3f pl;
    if (!ReadActorLocation(g_pawn, pl)) return m;
    Vec3 now = { pl.x, pl.y, pl.z };
    Vec3 offset = prevValid ? Sub(m.pos, prevPawn) : Vec3{ 0, 0, m.pos.z - now.z };
    if (Len(offset) > 400.0f) offset = { 0, 0, m.pos.z - now.z };   // teleport / respawn
    float yaw = *(int*)((uint8_t*)g_pawn + kActorRotation + 4) * kUURotToRad;
    float pitch = (short)(uint16_t)*(int*)((uint8_t*)g_pawn + kActorRotation) * kUURotToRad;
    float s = Len(m.ax[0]), cp = cosf(pitch) * s, sp = sinf(pitch) * s;
    m.ax[0] = { cosf(yaw) * cp, sinf(yaw) * cp, sp };
    m.ax[1] = { -sinf(yaw) * s, cosf(yaw) * s, 0 };
    m.ax[2] = { -cosf(yaw) * sp, -sinf(yaw) * sp, cp };
    m.pos = Add(now, offset);
    prevPawn = now;
    prevValid = true;
    return m;
}

void* volatile g_beltComp;
volatile float g_beltSize;   // its size in the world (0 = like the weapons in hand)

// The belt model (grenades.cpp) hangs on the hips bone: its attachment offset is set so it sits at the left front
// of the belt where the hand takes grenades - under the eyes, turned with the body - whatever the hips do.
// The middle of what is drawn goes there, not the model's origin (the pickup model's is ~90 units off to a side).
void PlaceBelt(uint8_t* comp, const Pose* pose, const Pose& compToWorld)
{
    uint8_t* belt = (uint8_t*)g_beltComp;
    if (!belt || g_sk.hips < 0) return;
    static uint8_t* measured;
    static int frames;
    static Vec3 centre;   // the middle of its bounds in its own frame (model units)
    if (measured != belt) { measured = belt; frames = 0; centre = {}; }
    if (frames >= 0 && ++frames > 3) {   // (once it has been drawn where it is placed)
        Pose m = Load((const float*)(belt + kCompLocalToWorld));
        const float* b = (const float*)(belt + kCompBounds);
        float ms = Len(m.ax[0]);
        Vec3 d = Sub({ b[0], b[1], b[2] }, m.pos);
        if (b[6] > 1.0f && ms > 1e-3f && Len(d) < b[6] * 2.0f + 50.0f) {
            Vec3 u[3];
            UnitAxes(m, u);
            centre = Scale(InFrame(d, u), 1.0f / ms);
            frames = -1;
            Log("ik: belt model %p drawn %.1f %.1f %.1f from its origin (radius %.0f), centred", belt, centre.x, centre.y, centre.z, b[6] / ms);
        } else if (frames > 200) frames = -1;   // no bounds: its origin then
    }
    float size = g_beltSize > 0.0f ? g_beltSize : EffectiveWeaponScale();
    uint8_t* att = *(uint8_t**)(comp + kCompAttachments);
    int count = *(int*)(comp + kCompAttachments + 4);
    for (int i = 0; att && i < count && i < 64; i++) {
        uint8_t* e = att + i * 0x30;
        if (*(uint8_t**)e != belt) continue;
        float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);
        const float* b = g_cfg.beltOffset;   // right, up, forward (m) -> Unreal x forward, y right, z up
        Vec3 at = Add(g_viewPos, YawRotate({ b[2] * ws, b[0] * ws, b[1] * ws }, g_bodyYaw + g_headYaw));
        Pose hips = Compose(pose[g_sk.hips], compToWorld);
        Vec3 u[3];
        UnitAxes(hips, u);
        float s = fmaxf(Len(hips.ax[0]), 1e-3f);
        // (attached unturned: its axes are the hips')
        Vec3 rel = Sub(Scale(InFrame(Sub(at, hips.pos), u), 1.0f / s), Scale(centre, size / s));
        float* loc = (float*)(e + 8);
        loc[0] = rel.x; loc[1] = rel.y; loc[2] = rel.z;
        int* rot = (int*)(e + 0x14);
        rot[0] = rot[1] = rot[2] = 0;
        float* asc = (float*)(e + 0x20);
        asc[0] = asc[1] = asc[2] = 1.0f;
        // its size the same whatever the hips' scale
        *(float*)(belt + kCompScale) = size / s;
        static DWORD logAt;
        if (g_cfg.logFps && GetTickCount() - logAt > 5000) {
            logAt = GetTickCount();
            const float* l2w = (const float*)(belt + kCompLocalToWorld);
            Log("ik: belt want %.0f %.0f %.0f (eye %.0f %.0f %.0f), hips %.0f %.0f %.0f scale %.2f, rel %.1f %.1f %.1f, drawn at %.0f %.0f %.0f size %.2f",
                at.x, at.y, at.z, g_viewPos.x, g_viewPos.y, g_viewPos.z, hips.pos.x, hips.pos.y, hips.pos.z, s, rel.x, rel.y, rel.z,
                l2w[12], l2w[13], l2w[14], sqrtf(l2w[0] * l2w[0] + l2w[1] * l2w[1] + l2w[2] * l2w[2]));
        }
        return;
    }
}

static std::mutex g_wristFrameMx;
static float g_wristAxisW[2][3];
static float g_wristNormW[2][3];
static DWORD g_wristFrameAt[2];

static void StoreWristFrame(int side, const Vec3& ax, const Vec3& nrm)
{
    std::lock_guard<std::mutex> lk(g_wristFrameMx);
    g_wristAxisW[side][0] = ax.x; g_wristAxisW[side][1] = ax.y; g_wristAxisW[side][2] = ax.z;
    g_wristNormW[side][0] = nrm.x; g_wristNormW[side][1] = nrm.y; g_wristNormW[side][2] = nrm.z;
    g_wristFrameAt[side] = GetTickCount() | 1;
}

void OnSkelPose(uint8_t* comp)
{
    static long calls, posed;
    static DWORD t0;
    calls++;
    if (g_cfg.logFps && GetTickCount() - t0 > 5000) {
        Log("ik: %ld skeleton updates, %ld arm poses in 5 s (pawn %p)", calls, posed, g_pawn);
        calls = posed = 0;
        t0 = GetTickCount();
    }
    if (!g_pawn || GetTickCount() - g_inputTick > 250) return;
    __try {
        if (*(uint8_t**)((uint8_t*)g_pawn + kPawnMesh) != comp) return;
        uint8_t* skel = *(uint8_t**)(comp + kCompSkelMesh);
        if (!skel) return;
        if (skel != g_sk.mesh && !ResolveSkeleton(skel)) return;
        float* bases = *(float**)(comp + kCompSpaceBases);
        int n = *(int*)(comp + kCompSpaceBases + 4);
        if (!bases || n != g_sk.n) return;
        g_poseTick = GetTickCount();
        if (!g_sk.armsOk) {
            g_destHandsValid = false;
            g_destHandShow[0] = g_destHandShow[1] = false;
            LetGoAll(false);
            return;
        }   // vehicle form: drawn as the game poses it

        // ---- 1. frame ----
        Pose compToWorld = PredictComponentToWorld(comp);
        Pose worldToComp = Inverse(compToWorld);
        Vec3f pl;
        if (!ReadActorLocation(g_pawn, pl)) return;
        Vec3 pawnNow = { pl.x, pl.y, pl.z };
        // In AFR (StereoPerFrame=0), the right-eye frame replays the left-eye pose (same moment of the game), moved
        // with the pawn in case something carries it between the two frames (lifts). In StereoPerFrame=1, both eyes
        // draw from this single tick, so every tick computes a fresh pose and updates belt/gun world transforms.
        int eye = (g_cfg.stereoPerFrame && GameSingleThreadRender()) ? 0 : (g_frameEye ^ 1);
        if (eye == 1 && g_frozenCount == n) {
            Pose l2w = g_frozenL2W;
            l2w.pos = Add(l2w.pos, Sub(pawnNow, g_frozenPawn));
            Pose toComp = Compose(l2w, worldToComp);
            for (int i = 0; i < n; i++) Store(Compose(g_frozen[i], toComp), bases + i * 16);
            g_frozenCount = 0;
            posed++;
            return;
        }

        static Pose anim[kMaxBones], pose[kMaxBones];
        static bool moved[kMaxBones], driven[kMaxBones];
        for (int i = 0; i < n; i++) { anim[i] = pose[i] = Load(bases + i * 16); moved[i] = driven[i] = false; }

        static long s_dbgFrame = -1;
        static int s_dbgCallInFrame = 0;
        const long gfNow = GameFrameCount();
        if (gfNow != s_dbgFrame) { s_dbgFrame = gfNow; s_dbgCallInFrame = 0; }
        ++s_dbgCallInFrame;
        const float animHipsYaw = (g_sk.hips >= 0 && g_sk.hips < n)
            ? atan2f(anim[g_sk.hips].ax[0].y, anim[g_sk.hips].ax[0].x) : 0.0f;
        float hipsFix = 0.0f;   // the yaw the game's aim offset gave the hips, turned back (step 2)

        float _cd = 0, _cz = 0, _cy = 0, _cl = 0;
        const bool cam3p = BossModeDebugCam3P(_cd, _cz, _cy, _cl);
        const bool xformOut = CameraTransformOutside();
        const bool showFullBody = CameraCutsceneGlideOutside() || xformOut || cam3p;
        if (BossModeDebugTPose() && g_isDestroyer) {
            for (int i = 0; i < n; ++i) pose[i] = RefCompPose(g_sk, i);
            for (int i = 0; i < n; ++i) Store(pose[i], bases + i * 16);
            g_destHandsValid = false;
            g_destHandShow[0] = g_destHandShow[1] = false;
            g_destRArmValid = false;
            if (eye == 0) {
                memcpy(g_frozen, pose, n * sizeof(Pose));
                g_frozenCount = n;
                g_frozenL2W = compToWorld;
                g_frozenPawn = pawnNow;
            }
            posed++;
            return;
        }
        if (xformOut) {
            if (g_gun.entry) if (Att* r = FindAtt(g_gun.comp)) RestoreEntry(r, g_gun.entry);
            if (Att* ar = g_armComp ? FindAtt(g_armComp) : nullptr) {
                if (g_armEntry) RestoreEntry(ar, g_armEntry);
                if (ar->sized) { RestoreScale(g_armComp); ar->sized = false; }
            }
            if (eye == 0) {
                memcpy(g_frozen, anim, n * sizeof(Pose));
                g_frozenCount = n;
                g_frozenL2W = compToWorld;
                g_frozenPawn = pawnNow;
                g_gunWorldValid = false;
            }
            posed++;
            return;
        }

        // hand targets in the world, from the pawn's position now and the latched yaw (as the camera does)
        // the eye base as the camera has it (including stick/room crouch vertical shift, glides when transforming, seated on a turret)
        Vec3f eb = CameraEyeBase({ pawnNow.x, pawnNow.y, pawnNow.z }, g_bodyYaw);
        Vec3 base = { eb.x, eb.y, eb.z + CameraBaseVerticalShiftUU() };
        for (int s = 0; s < 2; s++) {
            Hand& h = g_hand[s];
            h.pos = Add(base, YawRotate(h.localPos, g_bodyYaw));
            for (int k = 0; k < 3; k++) h.ax[k] = YawRotate(h.localAx[k], g_bodyYaw);
            // While gripping a ledge/wall during physical climbing, anchor the hand solidly at the world grab point!
            float climbPos[3] = {};
            if (CameraClimbHandActive(s) && CameraClimbHandWorld(s, climbPos))
                h.pos = { climbPos[0], climbPos[1], climbPos[2] };
        }

        // ---- 2. body ----
        // spine and clavicles in the static bind pose on bind hips (no idle/walking bob/sway in arms/shoulders)
        if (g_sk.hips >= 0) {
            Pose hips = Compose(g_sk.ref[g_sk.hips], g_sk.ref[0]);
            for (int i = 0; i < n; i++) {
                int p = g_sk.parent[i];
                if (p < 0) continue;
                if (g_sk.bindPose[i]) pose[i] = Compose(g_sk.ref[i], p == g_sk.hips ? hips : pose[p]);
                else if (moved[p]) pose[i] = Compose(Compose(anim[i], Inverse(anim[p])), pose[p]);
                else continue;
                moved[i] = true;
            }
            // the game's own aim offset turns the hips (and the legs with them) toward where the gun points - in VR
            // that is the gun hand, so the legs swung round with it while VRIK set the feet by the body: two leg
            // directions at once. The hips and everything below them (not the spine, already on bind hips) are
            // turned back by that yaw, round the hips: the legs face where the body does.
            // While standing still (not climbing/stomping), blend hips & lower body toward static bind pose by g_vrikStandW
            // so UE3's aim-offset / turn-in-place leg shuffle (triggered when right-hand aim turns Pawn->Rotation)
            // never shifts hips or triggers fake footsteps!
            float stompTmp = 0.0f;
            const bool standLock = (g_vrikStandW > 0.02f) && !CameraIsClimbing() &&
                                   !(IKIsDestroyer() && BossModeStompProgress(stompTmp));
            const int hb = g_sk.hips;
            if (standLock) {
                const float w = fminf(fmaxf(g_vrikStandW, 0.0f), 1.0f);
                bool lowB[kMaxBones] = {};
                for (int i = 0; i < n; ++i) {
                    int p = g_sk.parent[i];
                    lowB[i] = (i == hb) || (p >= 0 && lowB[p] && !g_sk.bindPose[i]);
                    if (!lowB[i]) continue;
                    Pose bp = RefCompPose(g_sk, i);
                    pose[i].pos = Add(Scale(pose[i].pos, 1.0f - w), Scale(bp.pos, w));
                    for (int k = 0; k < 3; ++k)
                        pose[i].ax[k] = Add(Scale(pose[i].ax[k], 1.0f - w), Scale(bp.ax[k], w));
                    Orthonormalize(pose[i].ax);
                    moved[i] = true;
                }
            }
            const Pose& rh = hips;
            int k = 0;
            float best = -1.0f;
            for (int a = 0; a < 3; a++) {
                float h = rh.ax[a].x * rh.ax[a].x + rh.ax[a].y * rh.ax[a].y;
                if (h > best) { best = h; k = a; }
            }
            const Vec3 ra = rh.ax[k], aa = (standLock && g_vrikStandW > 0.95f) ? ra : anim[hb].ax[k];
            if (best > 0.25f && aa.x * aa.x + aa.y * aa.y > 0.25f) {
                hipsFix = remainderf(atan2f(ra.y, ra.x) - atan2f(aa.y, aa.x), 6.2831853f);
                bool low[kMaxBones] = {};
                const Vec3 c = pose[hb].pos;
                for (int i = 0; i < n; i++) {
                    int p = g_sk.parent[i];
                    low[i] = i == hb || (p >= 0 && low[p] && !g_sk.bindPose[i]);
                    if (!low[i]) continue;
                    pose[i].pos = Add(c, YawRotate(Sub(pose[i].pos, c), hipsFix));
                    for (auto& ax : pose[i].ax) ax = YawRotate(ax, hipsFix);
                    moved[i] = true;
                }
            }
        }
        // the body turns in two parts, as VR body IK usually does (VRIK, VRChat), and stays under the head when you
        // walk around the room:
        //  - the pelvis and the feet stay where they stand while the head looks around; once the head is more than
        //    50 degrees away (75 with both hands held out in front - aiming) the pelvis steps round to the head, and
        //    the head never gets more than 90 degrees away from it; walking (stick or room) lines it up at once
        //  - the chest twists over the pelvis toward where the hands are (between them, in front); without hands, a
        //    little with the head (12% of its angle up to 30 degrees, 45% beyond); at most 60 degrees
        static float pelvisYaw, chestYaw;   // relative to g_bodyYaw, as g_headYaw
        float vrikDt = 0.016f;
        if (eye == 0) {
            if (!g_vrikFreq.QuadPart) QueryPerformanceFrequency(&g_vrikFreq);
            LARGE_INTEGER nowT; QueryPerformanceCounter(&nowT);
            vrikDt = g_vrikLastT.QuadPart ? (float)((nowT.QuadPart - g_vrikLastT.QuadPart) / (double)g_vrikFreq.QuadPart) : 0.016f;
            if (vrikDt < 0.001f || vrikDt > 0.1f) vrikDt = 0.016f;
            g_vrikLastT = nowT;
            const float deg = 0.0174533f, pi2 = 6.2831853f;
            static DWORD torsoAt;
            static bool stepping;
            static float walkSpeed;
            static Vec3 lastHead;
            DWORD nowMs = GetTickCount();
            float dt = torsoAt ? fminf((nowMs - torsoAt) / 1000.0f, 0.1f) : 1.0f;
            torsoAt = nowMs;
            // walking: the head moving over the ground (the pawn and the player in the room both count)
            Vec3 headW = Add(pawnNow, YawRotate({ g_headOffset.x, g_headOffset.y, 0.0f }, g_bodyYaw));
            float speed = dt > 1e-3f ? hypotf(headW.x - lastHead.x, headW.y - lastHead.y) / dt : 0.0f;
            lastHead = headW;
            walkSpeed += (speed - walkSpeed) * (1.0f - expf(-dt * 10.0f));
            const float curWs = fmaxf(CameraEffectiveWorldScale(), 50.0f);
            bool walking = walkSpeed > 0.6f * curWs;
            const bool lockHeadOnly = true;
            Vec3 sum = {};
            int count = 0, ahead = 0;
            if (!lockHeadOnly) {
                for (int s = 0; s < 2; s++) {
                    if (!g_hand[s].valid) continue;
                    Vec3 d = Sub(g_hand[s].localPos, { g_headOffset.x, g_headOffset.y, g_hand[s].localPos.z });
                    sum = Add(sum, d);
                    count++;
                    if (d.x * cosf(g_headYaw) + d.y * sinf(g_headYaw) > 0.3f * curWs) ahead++;
                }
            }
            float off = remainderf(g_headYaw - pelvisYaw, pi2);
            const bool inspectFrontStationary = (!g_cfg.bodyFollowHead && fabsf(off) > 110.0f * deg && !CameraIsClimbing());
            if (CameraIsClimbing()) {
                pelvisYaw = g_headYaw;
                off = 0.0f;
                stepping = false;
            } else if (!inspectFrontStationary) {
                if (walking || fabsf(off) > (ahead == 2 ? 75.0f : 50.0f) * deg) stepping = true;
                if (stepping) {
                    pelvisYaw += off * (1.0f - expf(-dt * (walking ? 10.0f : 6.0f)));
                    off = remainderf(g_headYaw - pelvisYaw, pi2);
                    if (!walking && fabsf(off) < 3.0f * deg) stepping = false;
                }
                off = fminf(fmaxf(off, -90.0f * deg), 90.0f * deg);
                pelvisYaw = g_headYaw - off;
            }
            float a = inspectFrontStationary ? 0.0f : fabsf(off);
            float target = pelvisYaw + (inspectFrontStationary ? 0.0f : copysignf(a < 30.0f * deg ? 0.12f * a : 0.12f * 30.0f * deg + 0.45f * (a - 30.0f * deg), off));
            if (!lockHeadOnly && count && sum.x * sum.x + sum.y * sum.y > 1e-6f) {
                float handYaw = atan2f(sum.y, sum.x);
                // hands far behind (reloading over the shoulder...) do not twist the body round
                if (fabsf(remainderf(handYaw - g_headYaw, pi2)) < 1.6f) target = handYaw;
            }
            const float maxTwist = 60.0f * deg;
            float t = remainderf(target - pelvisYaw, pi2);
            target = pelvisYaw + fminf(fmaxf(t, -maxTwist), maxTwist);
            chestYaw += remainderf(target - chestYaw, pi2) * (1.0f - expf(-dt * 8.0f));
            // (always within the twist limit, also when the pelvis steps fast)
            t = remainderf(chestYaw - pelvisYaw, pi2);
            chestYaw = pelvisYaw + fminf(fmaxf(t, -maxTwist), maxTwist);
            g_localPelvisWorldYaw = remainderf(g_bodyYaw + pelvisYaw, pi2);
            g_localChestWorldYaw  = remainderf(g_bodyYaw + chestYaw, pi2);
        }
        {
            float meshYaw = atan2f(compToWorld.ax[0].y, compToWorld.ax[0].x);
            float turn = remainderf(g_bodyYaw + pelvisYaw - meshYaw, 6.2831853f);
            Vec3 shift = {};
            const float worldS = fmaxf(CameraEffectiveWorldScale(), 50.0f);
            float neckYaw = g_cfg.bodyFollowHead ? (g_bodyYaw + g_headYaw) : (g_bodyYaw + pelvisYaw);
            Vec3 neckBackW = YawRotate({ (IKIsDestroyer() ? -0.16f : -0.07f) * worldS, 0.0f, 0.0f }, neckYaw);
            if (g_cfg.bodyFollowHead) {
                Vec3 w = Add(YawRotate({ g_headOffset.x, g_headOffset.y, 0.0f }, g_bodyYaw), neckBackW);
                shift = DirTo(worldToComp, w);
            } else {
                shift = DirTo(worldToComp, neckBackW);
            }
            // on a mounted turret the eyes are raised (camera.cpp): the body goes up with them (along the seat's up:
            // the mesh is pitched with the gun)
            if (float lift = CameraTurretLift())
                shift = Add(shift, Scale(Vec3{ 0, 0, 1 }, lift / fmaxf(Len(compToWorld.ax[0]), 1e-3f)));
            for (int i = 0; i < n; i++) {
                pose[i].pos = Add(YawRotate(pose[i].pos, turn), shift);
                for (auto& a : pose[i].ax) a = YawRotate(a, turn);
                moved[i] = true;
            }
            // the chest's twist over the pelvis: the spine from the waist up, round its root (the legs stay)
            float twist = remainderf(chestYaw - pelvisYaw, 6.2831853f);
            if (g_sk.chest >= 0 && fabsf(twist) > 1e-4f) {
                bool upper[kMaxBones] = {};
                Vec3 c = pose[g_sk.chest].pos;
                for (int i = 0; i < n; i++) {
                    int p = g_sk.parent[i];
                    upper[i] = i == g_sk.chest || (p >= 0 && upper[p] && i != g_sk.thigh[0] && i != g_sk.thigh[1]);
                    if (!upper[i]) continue;
                    pose[i].pos = Add(c, YawRotate(Sub(pose[i].pos, c), twist));
                    for (auto& a : pose[i].ax) a = YawRotate(a, twist);
                }
            }
        }
        // Full Boneworks/Bonelab VRIK: planted-foot alternating stepping, crouch + pelvis counterbalance, 3-bone spine
        ApplyBoneworksVRIK(pose, n, compToWorld, worldToComp, pelvisYaw, g_headYaw, vrikDt, driven);
        for (int i = 0; i < n; i++) anim[i] = pose[i];   // from here on: the body as the arms start from

        // the robot's arm span (wrist to wrist, arms out: shoulders apart + both arms' bone lengths - rigid, so any
        // pose gives it), in world units; with the player's own span (T-pose in the setup) it sets the world's scale:
        // a bigger robot makes the world around smaller, and the arms reach as far as the real ones
        if (eye == 0 && g_sk.armsOk) {
            const Arm& L = g_sk.arm[0];
            const Arm& R = g_sk.arm[1];
            float span = Len(Sub(anim[L.shoulder].pos, anim[R.shoulder].pos));
            for (const Arm* a : { &L, &R })
                span += Len(Sub(anim[a->elbow].pos, anim[a->shoulder].pos)) + Len(Sub(anim[a->hand].pos, anim[a->elbow].pos));
            g_robotSpan = span * Len(compToWorld.ax[0]);
            // the robot's eye height: the head above its lowest bone (the feet), in the world - while standing (a
            // crouch or a jump gives less: the highest seen recently counts)
            if (g_sk.head >= 0) {
                float lo = 1e30f, headZ = Comp(PointTo(compToWorld, anim[g_sk.head].pos), 2);
                for (int i = 0; i < n; i++) lo = fminf(lo, Comp(PointTo(compToWorld, anim[i].pos), 2));
                float h = headZ - lo;
                static void* measuredFor;
                if (measuredFor != g_sk.mesh) { measuredFor = g_sk.mesh; g_robotEye = h; }
                else if (h > g_robotEye * 0.9f) g_robotEye += (h - g_robotEye) * (h > g_robotEye ? 0.2f : 0.01f);
            }
            // you fit into the robot (VRChat-like): the world is scaled so your eye height is the robot's - a big
            // robot sees a world that is small around you, and its arms reach as yours do
            float userEye = fmaxf(g_cfg.userEyeHeight, 1.38f);
            if (g_cfg.autoScale && g_robotEye > 10.0f) {
                float wsEye = g_robotEye / userEye;
                float wsSpan = (g_robotSpan > 40.0f && g_cfg.userArmSpan > 0.9f) ? (g_robotSpan / g_cfg.userArmSpan) : wsEye;
                float ws = fminf(fmaxf(fminf(wsEye, wsSpan * 0.95f), 110.0f), IKIsDestroyer() ? 1400.0f : 290.0f);
                static float logged;
                if (fabsf(ws - logged) > logged * 0.03f) {
                    Log("ik: robot eye height %.0f units, player %.2f m (span %.2f m) -> world scale %.0f (arm span %.0f)",
                        g_robotEye, userEye, g_cfg.userArmSpan, ws, g_robotSpan);
                    logged = ws;
                }
                g_cfg.worldScale = ws;
            }
        }

        // ---- 3. arms + smooth weapon <-> hand Cybertronian morph animation ----
        static float ikWeight = 1.0f;
        static DWORD lastTick;
        DWORD nowTick = GetTickCount();
        float step = fminf((nowTick - lastTick) / 150.0f, 1.0f);
        lastTick = nowTick;
        bool yield = g_cfg.abilityYield > 0.0f && nowTick - VRAbilityPressedAt() < (DWORD)(g_cfg.abilityYield * 1000.0f);
        ikWeight = yield ? fmaxf(ikWeight - step, 0.0f) : fminf(ikWeight + step, 1.0f);

        int melee = WeaponsMeleeHeld();
        const bool wantGunNow = (melee != (VRGunHand() == 0 ? 0 : 1)) && (VRGunHand() >= 0);
        if (eye == 0) {
            if (wantGunNow != g_gunMorphTargetWas) {
                g_gunMorphTargetWas = wantGunNow;
                VRHaptic(g_gunSide, 0.42f, 0.045f);
                VRSound(wantGunNow ? kSndTake : kSndBack);
                Log("ik: weapon morph -> %s (from %.2f)", wantGunNow ? "DEPLOY GUN" : "EMPTY HAND", g_gunMorph);
            }
            const float targetM = wantGunNow ? 1.0f : 0.0f;
            const float mStep = vrikDt / 0.26f;
            if (g_gunMorph < targetM) g_gunMorph = fminf(targetM, g_gunMorph + mStep);
            else if (g_gunMorph > targetM) g_gunMorph = fmaxf(targetM, g_gunMorph - mStep);
            if (g_swapMorph < 1.0f) g_swapMorph = fminf(1.0f, g_swapMorph + vrikDt / 0.18f);
            auto sm = [](float u) { u = fminf(fmaxf(u, 0.0f), 1.0f); return u * u * (3.0f - 2.0f * u); };
            g_morphGunPhase = sm((g_gunMorph - 0.28f) / 0.72f) * sm(g_swapMorph);
            g_morphArmPhase = sm((0.72f - g_gunMorph) / 0.72f);
        }
        UpdateGun(comp);
        bool gunArm = g_gun.held || (g_gun.comp && g_morphGunPhase > 0.01f && melee != g_gunSide);   // kept posed during morph-out!
        for (int s = 0; s < 2; s++) for (int b : { g_sk.arm[s].shoulder, g_sk.arm[s].elbow, g_sk.arm[s].hand }) driven[b] = true;
        g_padValid[0] = g_padValid[1] = false;
        bool solved[2] = {}, gunPlaced = false, armPlaced = false;
        if (g_cfg.handIK && ikWeight > 0.0f) {
            Vec3 gunTarget = {}, gunCtrl[3] = {};
            bool gunValid = false;
            int support = 1 - g_gunSide;   // the hand that may hold the gun's front grip (two-handed)
            for (int i = 0; i < 2; i++) {   // the gun arm first: the other hand may hold the gun's front grip
                int s = i == 0 ? g_gunSide : support;
                const Hand& h = g_hand[s];
                if (!h.valid) continue;
                Vec3 target = DirTo(worldToComp, Sub(h.pos, compToWorld.pos));
                Vec3 ctrl[3];
                for (int k = 0; k < 3; k++) ctrl[k] = Norm(DirTo(worldToComp, h.ax[k]));
                if (s == g_gunSide) {
                    gunTarget = target;
                    for (int k = 0; k < 3; k++) gunCtrl[k] = ctrl[k];
                    gunValid = true;
                }
                solved[s] = true;
                if (s == g_gunSide && gunArm) {
                    SolveGunArm(pose, target, ctrl);
                    if (eye == 0) {
                        g_gripWorld = h.pos;
                        for (int k = 0; k < 3; k++) g_ctrlWorld[k] = Norm(h.ax[k]);
                    }
                    if (g_cfg.fingerPoses) {   // a fist around the gun, the index finger as on the trigger
                        float curl[4];
                        VRFingerCurls(s, curl);
                        curl[0] = 0.6f + 0.3f * fminf(fmaxf(curl[0], 0.0f), 1.0f);
                        curl[1] = curl[2] = 0.95f;
                        curl[3] = 0.85f;
                        PoseFingers(s, pose, curl, driven);
                    }
                    if (eye == 0 && g_armDump) {   // the fist and the gun in the aim frame (forward, right, up from the wrist)
                        Vec3 W = pose[g_sk.arm[s].hand].pos;
                        auto inAim = [&](Vec3 p) { return InFrame(Sub(p, W), ctrl); };
                        Vec3 go = inAim(g_gun.pose.pos), el = inAim(pose[g_sk.arm[s].elbow].pos);
                        Log("armdump aim: fwd %.2f %.2f %.2f right %.2f %.2f %.2f up %.2f %.2f %.2f | gun origin %.1f %.1f %.1f (k %.2f), elbow %.1f %.1f %.1f",
                            ctrl[0].x, ctrl[0].y, ctrl[0].z, ctrl[1].x, ctrl[1].y, ctrl[1].z, ctrl[2].x, ctrl[2].y, ctrl[2].z,
                            go.x, go.y, go.z, g_gun.size * EffectiveWeaponScale(), el.x, el.y, el.z);
                        Log("armdump aim: upper arm %.1f forearm %.1f, shoulder to the elbow wanted %.1f got %.1f (stretch %.2f)",
                            g_gunArmDbg[0], g_gunArmDbg[1], g_gunArmDbg[2], g_gunArmDbg[3], g_gunArmDbg[4]);
                        for (int f = 0; f < 4; f++)
                            for (int j = 0; j < 2; j++) {
                                int b = g_sk.fingers[s][f][j];
                                if (b < 0) continue;
                                Vec3 q = inAim(pose[b].pos);
                                Log("armdump aim: finger %d.%d at %.1f %.1f %.1f", f, j, q.x, q.y, q.z);
                            }
                        if (Att* gr = FindAtt(g_gun.comp)) {   // the gun as the game's animation holds it (component axes)
                            int gb = BoneIndex(gr->bone);
                            if (gb >= 0) {
                                Pose rel = RotatorPose(gr->rot);
                                rel.pos = { gr->loc[0], gr->loc[1], gr->loc[2] };
                                Pose nat = Compose(rel, anim[gb]);
                                Vec3 nx[3];
                                UnitAxes(nat, nx);
                                Vec3 fa = Norm(Sub(anim[g_sk.arm[s].hand].pos, anim[g_sk.arm[s].elbow].pos));
                                Log("armdump aim: the game's gun x %.2f %.2f %.2f y %.2f %.2f %.2f z %.2f %.2f %.2f | its forearm %.2f %.2f %.2f, rot %d %d %d",
                                    nx[0].x, nx[0].y, nx[0].z, nx[1].x, nx[1].y, nx[1].z, nx[2].x, nx[2].y, nx[2].z, fa.x, fa.y, fa.z,
                                    gr->rot[0], gr->rot[1], gr->rot[2]);
                            }
                        }
                    }
                } else {
                    if (s == support && VRTwoHanded() && gunArm && VRForegripSetting(nullptr) && gunValid) {
                        // other hand where it was set in the headset: relative to the gun grip, in the aim axes
                        // (set for the right hand: mirrored across for a gun in the left)
                        float f[3];
                        IKForegrip(f);
                        float k = fmaxf(CameraEffectiveWorldScale(), 50.0f) / fmaxf(Len(compToWorld.ax[0]), 1e-3f);
                        target = Add(gunTarget, Scale(Add(Add(Scale(gunCtrl[1], f[0]), Scale(gunCtrl[2], f[1])), Scale(gunCtrl[0], -f[2])), k));
                    } else if (s == support && VRTwoHanded() && gunArm && g_gun.hasGrip) {   // other hand on the gun's front grip
                        target = PointTo(GunInComponent(), g_gun.grip);   // (posed with the gun arm)
                    }
                    SolveFreeArm(s, pose, target, ctrl);
                    if (g_cfg.fingerPoses) {
                        // what the hand holds shapes it; empty, it follows the fingers on the controller
                        float curl[4];
                        VRFingerCurls(s, curl);
                        if (s == support && VRTwoHanded() && gunArm) { curl[0] = 0.55f; curl[1] = curl[2] = 0.75f; curl[3] = 0.8f; }
                        else if (GrenadeHand() == s || melee == s) { curl[0] = 0.85f; curl[1] = curl[2] = 0.95f; curl[3] = 0.9f; }
                        PoseFingers(s, pose, curl, driven);
                    }
                }
            }
            // the gun into its attachment, relative to the hand as posed (a blend below carries it along)
            if (g_gun.entry && gunArm && g_gun.posed) gunPlaced = PlaceGunEntry(pose);
            // the arm model on the empty (or morphing!) right forearm (disabled on Destroyer — mirrored native arm is used)
            const bool showArmMorph = !g_isDestroyer && (!(g_gunSide == 1 && gunArm) || (g_gunSide == 1 && g_morphArmPhase > 0.01f));
            if (g_armEntry && solved[1] && showArmMorph && melee != 1 && g_padValid[1] && !WeaponsIsMeleeComp(g_armComp) && !WeaponsIsFlipped(g_armComp))
                armPlaced = PlaceArmModel(pose);
            if (ikWeight < 1.0f)
                for (int s = 0; s < 2; s++)
                    for (int b : { g_sk.arm[s].shoulder, g_sk.arm[s].elbow, g_sk.arm[s].hand }) {
                        for (int k = 0; k < 3; k++) pose[b].ax[k] = Add(Scale(anim[b].ax[k], 1 - ikWeight), Scale(pose[b].ax[k], ikWeight));
                        pose[b].pos = Add(Scale(anim[b].pos, 1 - ikWeight), Scale(pose[b].pos, ikWeight));
                    }
        }
        // not placed this frame: where the game has it
        if (g_gun.entry && !gunPlaced)
            if (Att* r = FindAtt(g_gun.comp)) RestoreEntry(r, g_gun.entry);
        if (Att* ar = g_armComp ? FindAtt(g_armComp) : nullptr) {
            if (g_armEntry && !armPlaced) RestoreEntry(ar, g_armEntry);
            // Smooth Cybertronian unfold/retract of the forearm shell during weapon <-> empty-hand morph
            if (g_gunSide == 1 && melee != 1 && !WeaponsIsMeleeComp(g_armComp)) {
                if (g_morphArmPhase < 0.01f && gunArm) SetScale(ar, 0.001f);
                else if (g_morphArmPhase < 0.99f) SetScale(ar, fmaxf(g_morphArmPhase, 0.001f));
                else if (ar->sized) { RestoreScale(g_armComp); ar->sized = false; }
            } else if (ar->sized) { RestoreScale(g_armComp); ar->sized = false; }
        }
        // Keep the arm shell attached whenever right hand is empty OR actively morphing (zero pop-in delay!)
        if (eye == 0) {
            bool rightFreeOrMorph = g_cfg.handIK && g_hand[1].valid && melee != 1 &&
                                    (!(g_gunSide == 1 && wantGunNow) || g_morphArmPhase > 0.01f);
            g_armWanted = rightFreeOrMorph;
            g_armWantedTick = nowTick;
        }
        // a hand the player moves is the whole hand, as in the bind pose (the game's weapon animations shrink the
        // gun hand away and fold its parts: an empty right hand was a bare bone); with the gun it is a fist
        bool freeHand[2];
        for (int s = 0; s < 2; s++)
            freeHand[s] = g_cfg.handIK && ikWeight >= 1.0f && g_hand[s].valid && melee != s;

        // ---- 4. look ----
        for (int s = 0; s < 2; s++)   // slimmer legs (the rest of the leg inherits it)
            if (g_sk.thigh[s] >= 0 && g_sk.knee[s] >= 0 && g_cfg.legThickness < 0.999f && g_cfg.showBody > 0) {
                StretchThin(pose[g_sk.thigh[s]], Sub(pose[g_sk.knee[s]].pos, pose[g_sk.thigh[s]].pos), 1.0f, g_cfg.legThickness);
                driven[g_sk.thigh[s]] = true;
            }
        // children keep their local transforms relative to the moved bones; hidden parts collapse to a point: the
        // head always (the eyes are inside it), the torso unless ShowBody=2, the legs too with ShowBody=0
        static bool changed[kMaxBones];   // pose differs from `anim`: the children follow it
        static int8_t inHand[kMaxBones];  // the hand (side + 1) the bone is part of; -1: the weapon bone's own
        static int8_t inArm[kMaxBones];   // the arm (side + 1) whose upper arm or forearm the bone hangs on
        bool padsOn = ikWeight >= 1.0f;   // (blending to an ability's animation: the armour on the blended bones)
        for (int i = 0; i < n; i++) {
            int p = g_sk.parent[i];
            inHand[i] = inArm[i] = 0;
            if (p >= 0) {
                if (i == g_sk.arm[0].weapon || i == g_sk.arm[1].weapon) inHand[i] = -1;
                else if (p == g_sk.arm[0].hand) inHand[i] = 1;
                else if (p == g_sk.arm[1].hand) inHand[i] = 2;
                else inHand[i] = inHand[p];
                for (int s = 0; s < 2; s++) if (p == g_sk.arm[s].shoulder || p == g_sk.arm[s].elbow) inArm[i] = (int8_t)(s + 1);
                if (!inArm[i]) inArm[i] = inArm[p];
            }
            if (g_armDump && eye == 0 && (inArm[i] == 1 || inArm[i] == 2 || inHand[i] >= 1 || inHand[i] == -1 ||
                i == g_sk.clav[0] || i == g_sk.clav[1] || i == g_sk.arm[0].shoulder || i == g_sk.arm[0].elbow ||
                i == g_sk.arm[1].shoulder || i == g_sk.arm[1].elbow) && p >= 0) {
                Pose l = Compose(anim[i], Inverse(anim[p]));
                Vec3 wp = PointTo(compToWorld, pose[i].pos);
                const wchar_t* nm = NameOf(BoneName(i));
                Log("armdump %d %ls p%d arm%d hand%d armour%d: anim %.1f %.1f %.1f | world %.0f %.0f %.0f | ref %.1f %.1f %.1f",
                    i, nm ? nm : L"?", p, inArm[i], inHand[i], g_sk.armour[i] ? 1 : 0, l.pos.x, l.pos.y, l.pos.z,
                    wp.x, wp.y, wp.z, g_sk.ref[i].pos.x, g_sk.ref[i].pos.y, g_sk.ref[i].pos.z);
            }
            // the clavicles keep their bind pose even though the torso they hang on is hidden (collapsed with it,
            // the shoulders and the top of the upper arms were gone)
            changed[i] = driven[i] || (g_sk.bindPose[i] && g_sk.group[i] == 0);
            if (!changed[i]) {
                if (g_sk.armour[i] && p >= 0) {
                    const Pose* frame = &pose[p];
                    for (int s = 0; s < 2; s++)
                        if (padsOn && g_padValid[s]) {
                            if (p == g_sk.arm[s].shoulder) frame = &g_padFrame[s][0];
                            if (p == g_sk.arm[s].elbow) frame = &g_padFrame[s][1];
                        }
                    pose[i] = Compose(g_sk.ref[i], *frame);
                    changed[i] = true;
                } else if (inHand[i] > 0 && freeHand[inHand[i] - 1]) {
                    pose[i] = Compose(g_sk.ref[i], pose[p]); changed[i] = true;
                } else if (inHand[i] == 0 && inArm[i] > 0 && freeHand[inArm[i] - 1]) {
                    // the parts on a free arm too: the gun animation folds the forearm into the gun
                    pose[i] = Compose(g_sk.ref[i], pose[p]); changed[i] = true;
                } else if (p >= 0 && changed[p]) {
                    pose[i] = Compose(Compose(anim[i], Inverse(anim[p])), pose[p]); changed[i] = true;
                }
            }
            int cubeFace = -1;
            bool cubeHide = CameraCubemapOverride(cubeFace);
            // Destroyer uses a single welded 26-bone mesh: collapsing torso spine bones (group == 1)
            // while Clavicle stays at 1.0 tears triangles across the shoulders. Hide Head (and Neck if
            // neither clavicle hangs directly off it) even when head-look drove pose[head], and log once.
            const bool destNeck = g_isDestroyer && (i == g_sk.spine[2]) &&
                (g_sk.clav[0] < 0 || g_sk.parent[g_sk.clav[0]] != i) &&
                (g_sk.clav[1] < 0 || g_sk.parent[g_sk.clav[1]] != i);
            const bool destHide = g_isDestroyer && (i == g_sk.head || destNeck);
            bool hide = cubeHide || (!showFullBody && (destHide || i == g_sk.head ||
                (!g_isDestroyer && ((g_sk.group[i] == 1 && g_cfg.showBody < 2) || (g_sk.group[i] == 2 && g_cfg.showBody == 0)))));
            if (hide) {
                if (g_isDestroyer && eye == 0 && i == g_sk.head) {
                    static void* s_hidLoggedPawn = nullptr;
                    if (s_hidLoggedPawn != g_pawn) {
                        s_hidLoggedPawn = g_pawn;
                        Log("ik: dest 1P hide head=%d neck=%d(destNeck=%d) clavP=(%d,%d)",
                            g_sk.head, g_sk.spine[2], destNeck ? 1 : 0,
                            g_sk.clav[0] >= 0 ? g_sk.parent[g_sk.clav[0]] : -1,
                            g_sk.clav[1] >= 0 ? g_sk.parent[g_sk.clav[1]] : -1);
                    }
                }
                for (auto& a : pose[i].ax) a = Scale(a, 1e-4f);
                changed[i] = true;
            }
        }
        {
            int cubeFace = -1;
            if (CameraCubemapOverride(cubeFace)) {
                for (int i = 0; i < n; i++) for (auto& a : pose[i].ax) a = Scale(a, 1e-4f);
            }
        }
        // Stage 5.1: record solved forearm axis (elbow -> wrist) & true flat dorsal normal in world space for smartwatch
        for (int s = 0; s < 2; ++s) {
            int eb = g_sk.arm[s].elbow, hb = g_sk.arm[s].hand;
            if (eb >= 0 && hb >= 0 && eb < n && hb < n) {
                Vec3 ew = PointTo(compToWorld, pose[eb].pos);
                Vec3 hw = PointTo(compToWorld, pose[hb].pos);
                Vec3 ax = Norm(Sub(hw, ew));
                Vec3 ref = { 0, 0, 1 };
                bool gotBoneDorsal = false;

                // Old thumb-cross reference (kept only for one-time calibration delta log)
                Vec3 thumbDorsalW = {};
                bool haveThumbCross = false;
                int fb = g_sk.arm[s].finger, tb = g_sk.arm[s].thumb;
                if (fb >= 0 && tb >= 0 && fb < n && tb < n) {
                    Vec3 fp = PointTo(compToWorld, pose[fb].pos);
                    Vec3 tp = PointTo(compToWorld, pose[tb].pos);
                    Vec3 fW = Sub(fp, hw), tW = Sub(tp, hw);
                    if (Len(fW) > 1e-2f && Len(tW) > 1e-2f) {
                        Vec3 td = (s == 0) ? Cross(Norm(fW), Norm(tW)) : Cross(Norm(tW), Norm(fW));
                        if (Len(td) > 0.1f) { thumbDorsalW = Norm(td); haveThumbCross = true; }
                    }
                }

                // True knuckle-plane dorsal normal (index-middle-ring plane, 0.00 deg flush with back of hand)
                const auto& fbs = g_sk.fingers[s];
                if (fbs[0][0] >= 0 && fbs[1][0] >= 0 && fbs[2][0] >= 0 && fbs[3][0] >= 0 &&
                    g_sk.parent[fbs[0][0]] == hb && g_sk.parent[fbs[1][0]] == hb &&
                    g_sk.parent[fbs[2][0]] == hb && g_sk.parent[fbs[3][0]] == hb) {
                    Vec3 along  = Norm(g_sk.ref[fbs[1][0]].pos);
                    Vec3 across = Norm(Sub(g_sk.ref[fbs[0][0]].pos, g_sk.ref[fbs[2][0]].pos));
                    Vec3 palm   = Norm(Cross(along, across));
                    if (Len(palm) > 0.1f) {
                        if (Dot(palm, g_sk.ref[fbs[3][0]].pos) < 0.0f) palm = Scale(palm, -1.0f);
                        palm = Scale(palm, g_cfg.fingerPalmSign < 0 ? -1.0f : 1.0f);
                        Vec3 dL = Scale(palm, -1.0f);
                        Vec3 hAx[3]; UnitAxes(pose[hb], hAx);
                        Vec3 dC = Add(Add(Scale(hAx[0], dL.x), Scale(hAx[1], dL.y)), Scale(hAx[2], dL.z));
                        Vec3 cAx[3]; UnitAxes(compToWorld, cAx);
                        Vec3 dW = Add(Add(Scale(cAx[0], dC.x), Scale(cAx[1], dC.y)), Scale(cAx[2], dC.z));
                        if (Len(dW) > 0.1f) {
                            ref = Norm(dW);
                            gotBoneDorsal = true;
                            static void* s_calSkel = nullptr;
                            if (eye == 0 && s == 0 && s_calSkel != g_sk.mesh) {
                                s_calSkel = g_sk.mesh;
                                float deltaDeg = haveThumbCross
                                    ? acosf(fminf(fmaxf(Dot(ref, thumbDorsalW), -1.0f), 1.0f)) * 57.29578f
                                    : 0.0f;
                                Log("ik: wrist dorsal frame calibrated (knuckle-vs-old delta %.1f deg)", deltaDeg);
                            }
                        }
                    }
                }
                if (!gotBoneDorsal && haveThumbCross) { ref = thumbDorsalW; gotBoneDorsal = true; }
                if (!gotBoneDorsal && g_hand[s].valid) {
                    float sign = (s == 0) ? -0.9578f : 0.9578f;
                    ref = Add(Scale(g_hand[s].ax[1], sign), Scale(g_hand[s].ax[2], 0.2873f));
                }
                Vec3 nrm = Sub(ref, Scale(ax, Dot(ref, ax)));
                if (Len(nrm) > 0.1f) {
                    nrm = Norm(nrm);
                    StoreWristFrame(s, ax, nrm);
                }
            }
        }
        if (!showFullBody && !g_isDestroyer) {
            // In 1P keep only elbows -> forearms -> hands visible: collapse clavicles, upper-arm biceps, and shoulder armor
            for (int s = 0; s < 2; ++s) {
                const int cb = g_sk.clav[s], sb = g_sk.arm[s].shoulder, eb = g_sk.arm[s].elbow;
                Vec3 collapsePt = (eb >= 0 && eb < n) ? pose[eb].pos : ((sb >= 0 && sb < n) ? pose[sb].pos : Vec3{});
                if (cb >= 0 && cb < n) {
                    for (auto& a : pose[cb].ax) a = Scale(a, 1e-4f);
                    pose[cb].pos = collapsePt;
                    changed[cb] = true;
                }
                if (sb >= 0 && sb < n) {
                    for (auto& a : pose[sb].ax) a = Scale(a, 1e-4f);
                    pose[sb].pos = collapsePt;
                    changed[sb] = true;
                }
            }
            for (int i = 0; i < n; i++)
                if (g_sk.shoulderGear[i]) { for (auto& a : pose[i].ax) a = Scale(a, 1e-4f); changed[i] = true; }
        }
        if (eye == 0 && g_armDump && g_gun.comp) {   // ... and the gun's own bones
            uint8_t* gc = g_gun.comp;
            float* gb = *(float**)(gc + kCompSpaceBases);
            int gn = *(int*)(gc + kCompSpaceBases + 4);
            uint8_t* gs = *(uint8_t**)(gc + kCompSkelMesh);
            uint8_t* gbones = gs ? *(uint8_t**)(gs + kMeshRefSkeleton) : nullptr;
            int gref = gs ? *(int*)(gs + kMeshRefSkeleton + 4) : 0;
            Log("armdump gun %p: %d bones, scale %.3f", gc, gn, *(float*)(gc + kCompScale));
            Vec3 refPos[40] = {};
            for (int i = 0; gb && i < gn && i < 40; i++) {
                const float* m = gb + i * 16;
                const wchar_t* bn = gbones && i < gref ? NameOf(*(unsigned*)(gbones + i * kMeshBoneSize)) : nullptr;
                if (gbones && i < gref) {   // the bind pose's position (component space; rotations ignored past the parent's)
                    const uint8_t* b = gbones + i * kMeshBoneSize;
                    int par = *(const int*)(b + 0x34);
                    const float* q = (const float*)(b + 8);
                    const float* t = (const float*)(b + 0x18);
                    (void)q;
                    refPos[i] = { t[0], t[1], t[2] };
                    if (par >= 0 && par < i) refPos[i] = Add(refPos[i], refPos[par]);
                }
                Log("armdump gun %d %ls: scale %.2f pos %.1f %.1f %.1f | ref ~%.1f %.1f %.1f", i, bn ? bn : L"?",
                    sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]), m[12], m[13], m[14], refPos[i].x, refPos[i].y, refPos[i].z);
            }
        }
        if (eye == 0 && g_armDump) {   // ... and what the mod keeps of the mesh's attachments
            Log("armdump gun %p held %d side %d, arm model %p entry %p ours %d wanted %d", g_gun.comp, g_gun.held, g_gunSide,
                g_armComp, g_armEntry, g_armOurs, g_armWanted);
            if (g_armComp) {   // where it is drawn, and the right arm (world)
                const float* m = (const float*)(g_armComp + kCompLocalToWorld);
                const float* b = (const float*)(g_armComp + kCompBounds);
                Vec3 el = PointTo(compToWorld, pose[g_sk.arm[1].elbow].pos), ha = PointTo(compToWorld, pose[g_sk.arm[1].hand].pos);
                int nb = *(int*)(g_armComp + kCompSpaceBases + 4);
                Log("armdump arm model at %.0f %.0f %.0f size %.2f, bounds %.0f %.0f %.0f ext %.0f %.0f %.0f, flags %X, %d bones | elbow %.0f %.0f %.0f hand %.0f %.0f %.0f",
                    m[12], m[13], m[14], sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]), b[0], b[1], b[2], b[3], b[4], b[5],
                    *(uint32_t*)(g_armComp + kCompFlags), nb, el.x, el.y, el.z, ha.x, ha.y, ha.z);
                // its bones (world) and the body's bones of the same names
                const float* ab = *(const float**)(g_armComp + kCompSpaceBases);
                uint8_t* as = *(uint8_t**)(g_armComp + kCompSkelMesh);
                uint8_t* abones = as ? *(uint8_t**)(as + kMeshRefSkeleton) : nullptr;
                int aref = as ? *(int*)(as + kMeshRefSkeleton + 4) : 0;
                Pose aw = Load(m);
                Vec3 aRefPos[40] = {};
                for (int i = 0; ab && i < nb && i < 40; i++) {
                    const float* q = ab + i * 16;
                    Vec3 w = PointTo(aw, { q[12], q[13], q[14] });
                    unsigned fn = abones && i < aref ? *(unsigned*)(abones + i * kMeshBoneSize) : 0;
                    int par = abones && i < aref ? *(const int*)(abones + i * kMeshBoneSize + 0x34) : -1;
                    const float* rq = abones && i < aref ? (const float*)(abones + i * kMeshBoneSize + 8) : nullptr;
                    if (abones && i < aref) {   // the bind pose's position (component space; rotations ignored past the parent's)
                        const float* t = (const float*)(abones + i * kMeshBoneSize + 0x18);
                        aRefPos[i] = { t[0], t[1], t[2] };
                        if (par >= 0 && par < i) aRefPos[i] = Add(aRefPos[i], aRefPos[par]);
                    }
                    const wchar_t* bn = fn ? NameOf(fn) : nullptr;
                    int pb = fn ? BoneIndex(fn) : -1;
                    Vec3 pw = pb >= 0 ? PointTo(compToWorld, pose[pb].pos) : Vec3{};
                    Log("armdump arm model %d %ls p%d: %.0f %.0f %.0f (in it %.1f %.1f %.1f, scale %.2f, x %.2f %.2f %.2f) | ref ~%.1f %.1f %.1f q %.2f %.2f %.2f %.2f | body bone %d: %.0f %.0f %.0f",
                        i, bn ? bn : L"?", par, w.x, w.y, w.z, q[12], q[13], q[14], sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]),
                        q[0], q[1], q[2], aRefPos[i].x, aRefPos[i].y, aRefPos[i].z, rq ? rq[0] : 0.f, rq ? rq[1] : 0.f,
                        rq ? rq[2] : 0.f, rq ? rq[3] : 0.f, pb, pw.x, pw.y, pw.z);
                }
                Log("armdump arm model axes %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f",
                    m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]);
            }
            for (int i = 0; i < g_attCount; i++) {
                const Att& r = g_att[i];
                Log("armdump att %p (%ls) bone %d loc %.1f %.1f %.1f scale %.2f moved %d sized %d comp scale %.3f", r.comp,
                    SkelName(r.comp), BoneIndex(r.bone), r.loc[0], r.loc[1], r.loc[2], r.scale[0], r.moved, r.sized,
                    *(float*)(r.comp + kCompScale));
            }
        }
        bool showDonor[2] = { false, false };
        if (g_isDestroyer && g_pawn && !IKPawnIsVehicle() && g_cfg.handIK && ikWeight >= 0.95f &&
            g_destLActor.comp && g_destLActor.ds.ok && g_sk.arm[0].hand >= 0 && g_sk.arm[1].hand >= 0) {
            const uint8_t* lsk = (const uint8_t*)g_destLActor.skel;
            const wchar_t* lnm = lsk ? NameOf(*(const unsigned*)(lsk + 4)) : nullptr;
            const bool leftIsWeaponArm = (lnm && wcsstr(lnm, L"WeaponArm") != nullptr);
            showDonor[0] = g_hand[0].valid && melee != 0 && !(g_gunSide == 0 && gunArm);
            showDonor[1] = g_hand[1].valid && melee != 1 && VRRightEmpty() && !gunArm &&
                           ((g_destRActor.comp && g_destRActor.ds.ok) || (!leftIsWeaponArm && g_destLActor.ds.hand[1] >= 0));
        }
        Vec3 rawHandPosC[2] = {};
        if (g_sk.arm[0].hand >= 0 && g_sk.arm[0].hand < n) rawHandPosC[0] = pose[g_sk.arm[0].hand].pos;
        if (g_sk.arm[1].hand >= 0 && g_sk.arm[1].hand < n) rawHandPosC[1] = pose[g_sk.arm[1].hand].pos;
        g_destHandsValid = (showDonor[0] || showDonor[1]);
        for (int s = 0; s < 2; ++s) {
            g_destHandShow[s] = showDonor[s];
            if (!showDonor[s]) continue;
            const Arm& a = g_sk.arm[s];
            Vec3 rawHandW  = PointTo(compToWorld, pose[a.hand].pos);
            Vec3 rawElbowW = (a.elbow >= 0) ? PointTo(compToWorld, pose[a.elbow].pos) : rawHandW;
            // Seat articulated wrist cuff 10 uu back over Destroyer's forearm cuff so bent wrists stay cleanly visible
            Vec3 toElbW = Sub(rawElbowW, rawHandW);
            float toElbL = Len(toElbW);
            g_destHandPosW[s] = (toElbL > 5.0f) ? Add(rawHandW, Scale(toElbW, 10.0f / toElbL)) : rawHandW;
            g_destElbowPosW[s] = rawElbowW;
            for (int k = 0; k < 3; ++k) g_destHandCtrlW[s][k] = Norm(g_hand[s].ax[k]);
            float destForeW = (a.elbow >= 0)
                ? Len(Sub(RefCompPose(g_sk, a.hand).pos, RefCompPose(g_sk, a.elbow).pos)) * Len(compToWorld.ax[0])
                : (144.0f * Len(compToWorld.ax[0]));
            float donorFore = (s == 1 && g_destRActor.comp && g_destRActor.ds.ok)
                ? g_destRActor.ds.foreLen[g_destRActor.mirrorLtoR ? 0 : 1]
                : g_destLActor.ds.foreLen[s];
            if (donorFore < 20.0f && g_destLActor.ds.foreLen[0] >= 20.0f) donorFore = g_destLActor.ds.foreLen[0];
            donorFore = fmaxf(donorFore, 20.0f);
            float baseRatio = fminf(fmaxf(destForeW / donorFore, 0.8f), 8.0f);
            g_destHandScaleW[s] = baseRatio * 0.92f;

            float curl[4] = {};
            if (g_cfg.fingerPoses) {
                VRFingerCurls(s, curl);
                if (s == (1 - g_gunSide) && VRTwoHanded() && gunArm) { curl[0] = 0.55f; curl[1] = curl[2] = 0.75f; curl[3] = 0.8f; }
                else if (GrenadeHand() == s || melee == s) { curl[0] = 0.85f; curl[1] = curl[2] = 0.95f; curl[3] = 0.9f; }
            }
            memcpy(g_destFingerCurls[s], curl, sizeof(curl));

            // Taper Destroyer's native wrist cuff cleanly (align with elbow at 0.28x, tucked 32 uu back) instead of 1e-4 point-pinch
            if (a.elbow >= 0) {
                Vec3 toElbC = Sub(pose[a.elbow].pos, pose[a.hand].pos);
                float elCL = Len(toElbC);
                if (elCL > 4.0f) pose[a.hand].pos = Add(pose[a.hand].pos, Scale(toElbC, fminf(32.0f, elCL * 0.22f) / elCL));
                Vec3 elU[3]; UnitAxes(pose[a.elbow], elU);
                for (int k = 0; k < 3; ++k) pose[a.hand].ax[k] = Scale(elU[k], 0.28f);
            } else {
                for (auto& ax : pose[a.hand].ax) ax = Scale(ax, 1e-4f);
            }
            changed[a.hand] = true;
            for (int i = 0; i < n; ++i) {
                if (i != a.weapon && inHand[i] == (s + 1)) {
                    pose[i].pos = pose[a.hand].pos;
                    for (auto& ax : pose[i].ax) ax = Scale(ax, 1e-4f);
                    changed[i] = true;
                }
            }
        }
        g_destRArmValid = false;
        g_destMainL2W = compToWorld;
        g_destMainL2WValid = true;
        g_destRArmHideForearm = !(gunArm && g_gunSide == 1);
        if (g_isDestroyer && g_pawn && !IKPawnIsVehicle() && g_cfg.handIK && ikWeight >= 0.95f &&
            g_destRArmMirror.comp && g_sk.arm[1].shoulder >= 0 && g_sk.arm[1].elbow >= 0 && g_sk.arm[1].hand >= 0) {
            const Arm& ra = g_sk.arm[1];
            Pose rawRHand = pose[ra.hand];
            rawRHand.pos = rawHandPosC[1];
            g_destRArmUpperW = Compose(pose[ra.shoulder], compToWorld);
            g_destRArmElbowW = Compose(pose[ra.elbow], compToWorld);
            g_destRArmHandW  = Compose(rawRHand,  compToWorld);
            g_destRArmPoleW  = Norm(DirTo(compToWorld, g_lastArmPoleC[1]));
            g_destRArmValid  = true;
            // When empty-handed, collapse native right shoulder+elbow+hand so mirrored left arm replaces them cleanly.
            // When holding a weapon on right forearm (bone 13), keep ra.elbow alive so g_gun.comp stays 100% visible!
            Vec3 shPos = pose[ra.shoulder].pos;
            for (int i = 0; i < n; ++i) {
                if (i == ra.weapon) continue;
                bool isRArmBone = (i == ra.shoulder);
                if (g_destRArmHideForearm && (i == ra.elbow || i == ra.hand)) isRArmBone = true;
                if (!isRArmBone) {
                    int p = g_sk.parent[i];
                    for (int hop = 0; hop < 12 && p >= 0 && p < n; ++hop) {
                        if (p == ra.shoulder && (g_destRArmHideForearm || (i != ra.elbow && p != ra.elbow))) { isRArmBone = true; break; }
                        if (g_destRArmHideForearm && (p == ra.elbow || p == ra.hand)) { isRArmBone = true; break; }
                        if (!g_destRArmHideForearm && (p == ra.elbow || p == ra.hand)) { isRArmBone = false; break; }
                        p = g_sk.parent[p];
                    }
                }
                if (isRArmBone) {
                    pose[i].pos = shPos;
                    for (auto& ax : pose[i].ax) ax = Scale(ax, 1e-4f);
                    changed[i] = true;
                }
            }
        }
        if (eye == 0) g_armDump = 0;
        for (int i = 0; i < n; i++) Store(pose[i], bases + i * 16);
        if (g_legDbgFrames > 0 && g_isDestroyer && n >= 6) {
            auto bscS = [&](int b) { return Len(Load(bases + b * 16).ax[0]); };
            Log("legdbg poststore f=%ld eye=%d bases=%p sp3=%.4f nk4=%.4f hd5=%.4f full=%d",
                gfNow, eye, bases, bscS(3), bscS(4), bscS(5), showFullBody ? 1 : 0);
        }
        // Synchronously re-pose mirrored right arm & articulated hands on the EXACT same frame (eliminates 1-frame jitter & ensures instant collapse when hidden!)
        if (g_isDestroyer && !IKPawnIsVehicle()) {
            if (g_destRArmMirror.comp) PoseDestroyerRightArmMirror(g_destRArmMirror);
            if (g_destLActor.comp) PoseDestroyerHandsComp(g_destLActor, g_destRActor.comp ? 1 : 3);
            if (g_destRActor.comp) PoseDestroyerHandsComp(g_destRActor, 2);
        }
        if (g_legDbgFrames > 0) {
            int pYawU = *(int*)((uint8_t*)g_pawn + kActorRotation + 4);
            Pose rawL2W = Load((float*)(comp + kCompLocalToWorld));
            float predYaw = atan2f(compToWorld.ax[0].y, compToWorld.ax[0].x) * 57.29578f;
            float rawYaw = atan2f(rawL2W.ax[0].y, rawL2W.ax[0].x) * 57.29578f;
            float k2d = 57.29578f;
            auto wp = [&](int b) -> Vec3 { return (b >= 0 && b < n) ? PointTo(compToWorld, pose[b].pos) : Vec3{}; };
            Vec3 hpW = wp(g_sk.hips);
            Vec3 lThW = wp(g_sk.thigh[0]), lKnW = wp(g_sk.knee[0]), lAnW = wp(g_sk.ankle[0]);
            Vec3 rThW = wp(g_sk.thigh[1]), rKnW = wp(g_sk.knee[1]), rAnW = wp(g_sk.ankle[1]);
            Log("legdbg pose f=%ld call=%d eye=%d pawnY=%.1f rawL2WY=%.1f predL2WY=%.1f bodyY=%.1f pelvY=%.1f chestY=%.1f headY=%.1f standW=%.2f step=%d/%d animHipsY=%.1f fix=%.1f | H(%.1f,%.1f,%.1f) LTh(%.1f,%.1f) LKn(%.1f,%.1f) LAn(%.1f,%.1f) RTh(%.1f,%.1f) RKn(%.1f,%.1f) RAn(%.1f,%.1f)",
                gfNow, s_dbgCallInFrame, eye, pYawU * (360.0f / 65536.0f), rawYaw, predYaw,
                g_bodyYaw * k2d, pelvisYaw * k2d, chestYaw * k2d, g_headYaw * k2d,
                g_vrikStandW, g_vrikFoot[0].stepping ? 1 : 0, g_vrikFoot[1].stepping ? 1 : 0, animHipsYaw * k2d, hipsFix * k2d,
                hpW.x, hpW.y, hpW.z, lThW.x, lThW.y, lKnW.x, lKnW.y, lAnW.x, lAnW.y,
                rThW.x, rThW.y, rKnW.x, rKnW.y, rAnW.x, rAnW.y);
        }

        // ---- remember for the right eye and for the two-handed hold ----
        if (eye == 0) {
            PlaceBelt(comp, pose, compToWorld);
            memcpy(g_frozen, pose, n * sizeof(Pose));
            g_frozenCount = n;
            g_frozenL2W = compToWorld;
            g_frozenPawn = pawnNow;
            if (g_gun.comp && g_gun.posed) {
                g_gunWorld = Compose(GunInComponent(), compToWorld);
                g_gunWorldValid = gunArm;
            } else {
                g_gunWorldValid = false;
            }
        }
        posed++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_sk.mesh = nullptr;
        g_gun.entry = nullptr;   // (the game's attachment is kept: the gun is still let go of properly)
        g_gun.posed = false;
        g_armEntry = nullptr;
    }
}

// __thiscall (this = comp+0x204, args: comp, ?); the caller then updates the transform and attachments
typedef int(__fastcall* SkelUpdateFn)(void* self, void* edx, uint8_t* comp, void* arg);
SkelUpdateFn g_origSkelUpdate;

// The arm model the mod holds on the empty right hand: its plates in the bind pose - the assembled shell, as the game
// shows it on its own empty-handed level (TnWeaponEmpty, Kaon Prison Break); elsewhere its animation folds them into
// a thin sleeve (the throw's animation assembles them only for a moment).
void ArmModelBindPose(uint8_t* comp)
{
    __try {
        float* bases = *(float**)(comp + kCompSpaceBases);
        int n = *(int*)(comp + kCompSpaceBases + 4);
        uint8_t* skel = *(uint8_t**)(comp + kCompSkelMesh);
        uint8_t* bones = skel ? *(uint8_t**)(skel + kMeshRefSkeleton) : nullptr;
        if (!bases || !bones || n <= 0 || n > kMaxBones || n != *(int*)(skel + kMeshRefSkeleton + 4)) return;
        static Pose bind[kMaxBones];
        for (int i = 0; i < n; i++) {
            const uint8_t* b = bones + i * kMeshBoneSize;
            int p = *(const int*)(b + 0x34);
            bind[i] = p >= 0 && p < i ? Compose(RefLocal(b), bind[p]) : RefLocal(b);
            Store(bind[i], bases + i * 16);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// ---------------------------------------------------------------------------------------------
// Stage 2.7 & 2.8: Multiplayer remote VR pose publishing & native-proportion remote VR IK.
// Non-VR (flat) players never publish VrNetPosePkt, so they keep 100% vanilla UE3 animations with zero desync.
struct RemoteSkel {
    void* mesh = nullptr;
    int n = 0;
    bool valid = false;
    int parent[kMaxBones];
    Pose ref[kMaxBones];
    bool bindPose[kMaxBones] = {};
    bool armour[kMaxBones] = {};
    int hips = -1, chest = -1, head = -1, spine = -1;
    int clav[2] = { -1, -1 };
    Arm arm[2];
    int fingers[2][4][2];
    int thigh[2] = { -1, -1 }, knee[2] = { -1, -1 }, ankle[2] = { -1, -1 };
    float upperLen[2] = {}, foreLen[2] = {};
    float bindEyeH = 160.0f;
    Vec3 bindFwd = { 1, 0, 0 }, bindRight = { 0, 1, 0 }, bindUp = { 0, 0, 1 };
    Pose headInSpine = {};
    Mat3 bindSpineMat = { { { 1,0,0 }, { 0,1,0 }, { 0,0,1 } } };
};
static std::unordered_map<void*, RemoteSkel> g_remoteSkels;

static Vec3 g_headWorldAx[3] = { { 1,0,0 }, { 0,1,0 }, { 0,0,1 } };
static bool g_headWorldAxValid = false;
static float g_localCrouchFrac = 0.0f;

static void Mat3ToQuatXYZW(const Mat3& m, float q[4])
{
    float tr = m.m[0][0] + m.m[1][1] + m.m[2][2];
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (m.m[2][1] - m.m[1][2]) / s;
        q[1] = (m.m[0][2] - m.m[2][0]) / s;
        q[2] = (m.m[1][0] - m.m[0][1]) / s;
    } else if (m.m[0][0] > m.m[1][1] && m.m[0][0] > m.m[2][2]) {
        float s = sqrtf(1.0f + m.m[0][0] - m.m[1][1] - m.m[2][2]) * 2.0f;
        q[3] = (m.m[2][1] - m.m[1][2]) / s;
        q[0] = 0.25f * s;
        q[1] = (m.m[0][1] + m.m[1][0]) / s;
        q[2] = (m.m[0][2] + m.m[2][0]) / s;
    } else if (m.m[1][1] > m.m[2][2]) {
        float s = sqrtf(1.0f + m.m[1][1] - m.m[0][0] - m.m[2][2]) * 2.0f;
        q[3] = (m.m[0][2] - m.m[2][0]) / s;
        q[0] = (m.m[0][1] + m.m[1][0]) / s;
        q[1] = 0.25f * s;
        q[2] = (m.m[1][2] + m.m[2][1]) / s;
    } else {
        float s = sqrtf(1.0f + m.m[2][2] - m.m[0][0] - m.m[1][1]) * 2.0f;
        q[3] = (m.m[1][0] - m.m[0][1]) / s;
        q[0] = (m.m[0][2] + m.m[2][0]) / s;
        q[1] = (m.m[1][2] + m.m[2][1]) / s;
        q[2] = 0.25f * s;
    }
    float l = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (l > 1e-6f) { for (int i = 0; i < 4; ++i) q[i] /= l; }
    else { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; }
}

static Mat3 QuatXYZWToMat3(const float q[4])
{
    float x = q[0], y = q[1], z = q[2], w = q[3];
    return { {
        { 1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y) },
        { 2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x) },
        { 2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y) }
    } };
}

static void NlerpQuatXYZW(const float a[4], const float b[4], float t, float out[4])
{
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    float sgn = dot < 0.0f ? -1.0f : 1.0f;
    float l2 = 0.0f;
    for (int i = 0; i < 4; ++i) {
        out[i] = a[i] + (b[i] * sgn - a[i]) * t;
        l2 += out[i] * out[i];
    }
    if (l2 > 1e-6f) {
        float inv = 1.0f / sqrtf(l2);
        for (int i = 0; i < 4; ++i) out[i] *= inv;
    } else {
        out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
    }
}

static void PublishLocalVRPoseIfMP()
{
    if (!g_pawn) return;
    const int sim = NetRemoteIkSimMode();
    if (!sim && !EngineIsMultiplayer((uintptr_t)g_pawn)) return;
    static DWORD lastPub = 0;
    DWORD now = GetTickCount();
    const bool inVeh = IKPawnIsVehicle();
    if (now - lastPub < (inVeh ? 30u : 12u)) return;
    lastPub = now;

    Vec3f loc = {};
    if (!ReadActorLocation(g_pawn, loc)) return;

    VrNetPosePkt pkt = {};
    pkt.magic = kVrPoseMagic;
    pkt.version = 2;
    pkt.nameHash = EnginePawnPlayerNameHash((uintptr_t)g_pawn);
    pkt.pawnLoc[0] = loc.x; pkt.pawnLoc[1] = loc.y; pkt.pawnLoc[2] = loc.z;
    pkt.bodyYawRad = g_bodyYaw;
    pkt.pelvisYawRad = g_localPelvisWorldYaw;
    pkt.chestYawRad = g_localChestWorldYaw;
    pkt.standEyeM = std::min(std::max(g_cfg.userEyeHeight > 0.8f ? g_cfg.userEyeHeight : 1.65f, 1.35f), 2.00f);
    pkt.crouchFrac = std::min(std::max(g_localCrouchFrac, 0.0f), 0.58f);
    pkt.headQ[3] = pkt.handQ[0][3] = pkt.handQ[1][3] = 1.0f;

    if (inVeh) {
        pkt.flags |= kVrPoseInVehicle;
        NetPublishLocalVRPose(pkt);
        return;
    }
    if (CameraTightWallActive()) pkt.flags |= kVrPoseTightCol;
    if (CameraIsClimbing()) pkt.flags |= kVrPoseClimbing;

    if (g_headWorldAxValid) {
        Mat3 hMat = { {
            { g_headWorldAx[0].x, g_headWorldAx[1].x, g_headWorldAx[2].x },
            { g_headWorldAx[0].y, g_headWorldAx[1].y, g_headWorldAx[2].y },
            { g_headWorldAx[0].z, g_headWorldAx[1].z, g_headWorldAx[2].z }
        } };
        Mat3ToQuatXYZW(hMat, pkt.headQ);
    } else {
        float hy = g_bodyYaw + g_headYaw;
        Mat3 hMat = { { { cosf(hy), -sinf(hy), 0 }, { sinf(hy), cosf(hy), 0 }, { 0, 0, 1 } } };
        Mat3ToQuatXYZW(hMat, pkt.headQ);
    }
    pkt.flags |= kVrPoseHeadOk;

    const float ws = std::max(CameraEffectiveWorldScale(), 50.0f);
    Vec3f eb = CameraEyeBase(loc, g_bodyYaw);
    Vec3 eyeBaseW = { eb.x, eb.y, eb.z + CameraBaseVerticalShiftUU() };
    for (int s = 0; s < 2; ++s) {
        if (!g_hand[s].valid) continue;
        pkt.flags |= (s == 0) ? kVrPoseLeftOk : kVrPoseRightOk;
        Vec3 handW = Add(eyeBaseW, YawRotate(g_hand[s].localPos, g_bodyYaw));
        Vec3 offW = Sub(handW, g_viewPos);
        pkt.handFromHeadM[s][0] = offW.x / ws;
        pkt.handFromHeadM[s][1] = offW.y / ws;
        pkt.handFromHeadM[s][2] = offW.z / ws;
        Vec3 ax0 = Norm(YawRotate(g_hand[s].localAx[0], g_bodyYaw));
        Vec3 ax1 = Norm(YawRotate(g_hand[s].localAx[1], g_bodyYaw));
        Vec3 ax2 = Norm(YawRotate(g_hand[s].localAx[2], g_bodyYaw));
        Mat3 hm = { { { ax0.x, ax1.x, ax2.x }, { ax0.y, ax1.y, ax2.y }, { ax0.z, ax1.z, ax2.z } } };
        Mat3ToQuatXYZW(hm, pkt.handQ[s]);
        float curls[4] = {};
        VRFingerCurls(s, curls);
        for (int f = 0; f < 4; ++f) {
            float c = std::min(std::max(curls[f], 0.0f), 1.0f);
            pkt.fingerCurl[s][f] = (uint8_t)lroundf(c * 255.0f);
        }
    }
    int gh = VRGunHand();
    if (gh >= 0) {
        pkt.flags |= kVrPoseHasWeapon;
        if (gh == 0) pkt.flags |= kVrPoseWeaponLeft;
    }
    NetPublishLocalVRPose(pkt);
}

static const RemoteSkel* GetRemoteSkel(uint8_t* mesh)
{
    if (!mesh) return nullptr;
    auto it = g_remoteSkels.find(mesh);
    if (it != g_remoteSkels.end()) return it->second.valid ? &it->second : nullptr;
    if (g_remoteSkels.size() > 64) g_remoteSkels.clear();

    RemoteSkel rsk;
    rsk.mesh = mesh;
    uint8_t* bones = *(uint8_t**)(mesh + kMeshRefSkeleton);
    int n = *(int*)(mesh + kMeshRefSkeleton + 4);
    if (!bones || n <= 0 || n > kMaxBones) { g_remoteSkels[mesh] = rsk; return nullptr; }
    rsk.n = n;
    for (int s = 0; s < 2; ++s) {
        rsk.arm[s] = { -1, -1, -1, -1, -1, -1 };
        rsk.thigh[s] = rsk.knee[s] = rsk.ankle[s] = -1;
        rsk.clav[s] = -1;
    }
    memset(rsk.fingers, 0xFF, sizeof(rsk.fingers));
    static const wchar_t* fingerNames[4] = { L"Finger02_Index0", L"Finger03_Middle0", L"Finger04_Ring0", L"Finger01_Thumb0" };
    static const wchar_t* side[2] = { L"L_", L"R_" };
    static const wchar_t* bindBones[] = { L"C_Spine01", L"C_Spine02", L"C_Spine03", L"C_Spine04" };

    static Pose bind[kMaxBones];
    for (int i = 0; i < n; ++i) {
        const uint8_t* b = bones + i * kMeshBoneSize;
        int par = *(const int*)(b + 0x34);
        if (par < 0 || par >= i) par = -1;
        rsk.parent[i] = par;
        rsk.ref[i] = RefLocal(b);
        bind[i] = par >= 0 ? Compose(rsk.ref[i], bind[par]) : rsk.ref[i];
        const wchar_t* nm = NameOf(*(const unsigned*)b);
        if (!nm) continue;
        if (Starts(nm, L"C_Spine00_Hips")) rsk.hips = i;
        else if (rsk.hips < 0 && (wcsstr(nm, L"Hips") || wcsstr(nm, L"Pelvis") || wcsstr(nm, L"Spine00"))) rsk.hips = i;
        if (Starts(nm, L"C_Spine04_Head_XB")) rsk.head = i;
        if (Starts(nm, L"C_Spine01") && rsk.chest < 0) rsk.chest = i;
        if (Starts(nm, L"C_Spine02") && rsk.spine < 0 && !wcsstr(nm, L"Robo")) rsk.spine = i;
        for (auto bn : bindBones) if (Starts(nm, bn)) rsk.bindPose[i] = true;
        if (wcsstr(nm, L"_Arm01_Clav_XB")) rsk.bindPose[i] = true;
        for (int s = 0; s < 2; ++s) {
            if (!Starts(nm, side[s])) continue;
            const wchar_t* r = nm + 2;
            if (Starts(r, L"Arm01_Clav_XB")) rsk.clav[s] = i;
            if (Starts(r, L"Arm02_Shoulder_XB")) rsk.arm[s].shoulder = i;
            if (Starts(r, L"Arm03_Elbow_XB")) rsk.arm[s].elbow = i;
            if (Starts(r, L"Arm04_Hand_XB")) rsk.arm[s].hand = i;
            if (Starts(r, L"Weapon01_Wpn")) rsk.arm[s].weapon = i;
            if (Starts(r, L"Finger03_Middle01")) rsk.arm[s].finger = i;
            if (Starts(r, L"Finger01_Thumb01")) rsk.arm[s].thumb = i;
            if (Starts(r, L"Leg01_Thigh_XB")) rsk.thigh[s] = i;
            if (Starts(r, L"Leg02_Knee_XB")) rsk.knee[s] = i;
            if (Starts(r, L"Leg03_Ankle_XB")) rsk.ankle[s] = i;
            for (int f = 0; f < 4; ++f)
                if (Starts(r, fingerNames[f]) && (r[wcslen(fingerNames[f])] == L'1' || r[wcslen(fingerNames[f])] == L'2'))
                    rsk.fingers[s][f][r[wcslen(fingerNames[f])] - L'1'] = i;
        }
    }
    if (rsk.spine < 0 && rsk.hips >= 0) rsk.spine = rsk.hips;
    if (rsk.chest < 0) rsk.chest = rsk.spine;
    for (int i = 0; i < n; ++i) {
        rsk.armour[i] = false;
        int p = rsk.parent[i];
        const wchar_t* nm = NameOf(*(const unsigned*)(bones + i * kMeshBoneSize));
        if (p < 0 || !nm || !wcsstr(nm, L"Robo")) continue;
        for (int s = 0; s < 2; ++s)
            if (p == rsk.arm[s].shoulder || p == rsk.arm[s].elbow) rsk.armour[i] = true;
    }
    rsk.valid = true;
    for (int s = 0; s < 2; ++s) {
        const Arm& a = rsk.arm[s];
        if (a.shoulder < 0 || a.elbow < 0 || a.hand < 0 || rsk.parent[a.elbow] != a.shoulder || rsk.parent[a.hand] != a.elbow) {
            rsk.valid = false;
            break;
        }
        rsk.upperLen[s] = std::max(Len(Sub(bind[a.elbow].pos, bind[a.shoulder].pos)), 1.0f);
        rsk.foreLen[s]  = std::max(Len(Sub(bind[a.hand].pos, bind[a.elbow].pos)), 1.0f);
    }
    if (rsk.valid) {
        Vec3 shR = Sub(bind[rsk.arm[1].shoulder].pos, bind[rsk.arm[0].shoulder].pos);
        shR.z = 0.0f;
        if (Len(shR) > 1e-3f) {
            shR = Norm(shR);
            Vec3 shF = Cross(shR, { 0, 0, 1 });
            if (shF.x < 0.0f) { shF = Scale(shF, -1.0f); shR = Scale(shR, -1.0f); }
            rsk.bindFwd = shF;
            rsk.bindRight = shR;
        }
        if (rsk.head >= 0 && rsk.spine >= 0) {
            rsk.headInSpine = Compose(bind[rsk.head], Inverse(bind[rsk.spine]));
            rsk.bindSpineMat = PoseRotMat(bind[rsk.spine]);
        }
    }
    if (rsk.head >= 0 && bind[rsk.head].pos.z > 60.0f) rsk.bindEyeH = bind[rsk.head].pos.z;
    auto& ref = g_remoteSkels[mesh];
    ref = rsk;
    return ref.valid ? &ref : nullptr;
}

static void MoveSubtreeRemote(Pose* pose, int n, const int* parent, int root, const Pose& want)
{
    Pose old = pose[root];
    Pose invOld = Inverse(old);
    pose[root] = want;
    bool inSub[kMaxBones] = {};
    inSub[root] = true;
    for (int i = root + 1; i < n; ++i) {
        int p = parent[i];
        if (p >= 0 && p < n && inSub[p]) {
            inSub[i] = true;
            pose[i] = Compose(Compose(pose[i], invOld), want);
        }
    }
}

static void LowerHipsSubtree(Pose* pose, int n, const int* parent, int root, float dropZ)
{
    if (root < 0 || root >= n) return;
    bool inSub[kMaxBones] = {};
    inSub[root] = true;
    pose[root].pos.z -= dropZ;
    for (int i = root + 1; i < n; ++i) {
        int p = parent[i];
        if (p >= 0 && p < n && inSub[p]) {
            inSub[i] = true;
            pose[i].pos.z -= dropZ;
        }
    }
}

static void SolveRemoteCrouchLeg(Pose* pose, int n, const RemoteSkel& rsk, int side, Vec3 ankleWant, Vec3 fwd)
{
    int t = rsk.thigh[side], k = rsk.knee[side], a = rsk.ankle[side];
    if (t < 0 || k < 0 || a < 0 || t >= n || k >= n || a >= n) return;
    if (rsk.parent[k] != t || rsk.parent[a] != k) return;
    Vec3 T = pose[t].pos, K = pose[k].pos, A = pose[a].pos;
    float l1 = Len(Sub(K, T)), l2 = Len(Sub(A, K));
    if (l1 < 2.0f || l2 < 2.0f) return;
    Vec3 d = Sub(ankleWant, T);
    float dist = fminf(fmaxf(Len(d), fabsf(l1 - l2) + 0.5f), (l1 + l2) * 0.995f);
    Vec3 dir = Norm(d);
    Vec3 perp = Sub(fwd, Scale(dir, Dot(fwd, dir)));
    if (Len(perp) < 1e-3f) return;
    perp = Norm(perp);
    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    Vec3 K2 = Add(T, Scale(Add(Scale(dir, cosA), Scale(perp, sqrtf(1.0f - cosA * cosA))), l1));
    Vec3 A2 = Add(T, Scale(dir, dist));

    Pose tWant = pose[t];
    RotatePose(tWant, RotFromTo(Sub(K, T), Sub(K2, T)));
    MoveSubtreeRemote(pose, n, rsk.parent, t, tWant);

    Pose kWant = pose[k];
    RotatePose(kWant, RotFromTo(Sub(pose[a].pos, pose[k].pos), Sub(A2, K2)));
    MoveSubtreeRemote(pose, n, rsk.parent, k, kWant);
}

struct RemoteIkDelta {
    float dHandL = 0.0f;
    float dHandR = 0.0f;
    float headDeg = 0.0f;
};

static void RemoteHandAxesFor(const RemoteSkel& rsk, int side, const Pose& handRef,
                              const Vec3 fingerPos, const Vec3 thumbPos, const Vec3 ctrl[3], Vec3 out[3])
{
    const Arm& a = rsk.arm[side];
    if (a.finger < 0 || a.thumb < 0) { for (int k = 0; k < 3; ++k) out[k] = ctrl[k]; return; }
    Vec3 cur[3];
    UnitAxes(handRef, cur);
    Vec3 inward = Scale(ctrl[1], side ? -0.3f : 0.3f);
    Vec3 fW = ctrl[0], tW = Norm(Add(ctrl[2], inward));
    Vec3 fl = InFrame(Norm(Sub(fingerPos, handRef.pos)), cur);
    Vec3 tl = InFrame(Norm(Sub(thumbPos, handRef.pos)), cur);
    if (Len(fl) < 1e-3f || Len(tl) < 1e-3f) { for (int k = 0; k < 3; ++k) out[k] = ctrl[k]; return; }
    Vec3 a1 = Norm(fl), a2 = Norm(Sub(tl, Scale(a1, Dot(tl, a1)))), a3 = Cross(a1, a2);
    if (Len(a2) < 1e-3f) { for (int k = 0; k < 3; ++k) out[k] = ctrl[k]; return; }
    a2 = Norm(a2); a3 = Norm(a3);
    Vec3 b1 = Norm(fW), b2 = Norm(Sub(tW, Scale(b1, Dot(tW, b1)))), b3 = Cross(b1, b2);
    for (int j = 0; j < 3; ++j) out[j] = Add(Add(Scale(b1, Comp(a1, j)), Scale(b2, Comp(a2, j))), Scale(b3, Comp(a3, j)));
    Orthonormalize(out);
}

static void ApplyRemoteVRIK(uint8_t* comp, const RemoteSkel& rsk, const VrNetPosePkt& posePkt, RemoteIkDelta& outDbg)
{
    outDbg = {};
    if (!rsk.valid || (posePkt.flags & kVrPoseInVehicle)) return;
    float* bases = *(float**)(comp + kCompSpaceBases);
    int n = *(int*)(comp + kCompSpaceBases + 4);
    if (!bases || n != rsk.n || n > kMaxBones) return;

    Pose l2w = Load((const float*)(comp + kCompLocalToWorld));
    Vec3 l2wU[3];
    UnitAxes(l2w, l2wU);

    static Pose anim[kMaxBones], pose[kMaxBones];
    static bool moved[kMaxBones], driven[kMaxBones];
    for (int i = 0; i < n; ++i) {
        anim[i] = pose[i] = Load(bases + i * 16);
        moved[i] = driven[i] = false;
    }
    const Vec3 origHeadFwd = (rsk.head >= 0) ? Norm(pose[rsk.head].ax[0]) : Vec3{ 1, 0, 0 };
    const Vec3 origHandL = pose[rsk.arm[0].hand].pos;
    const Vec3 origHandR = pose[rsk.arm[1].hand].pos;

    // 1) Reset spine & clavicles to clean bind pose and undo UE3 AimOffset hips yaw (matches local OnSkelPose)
    if (rsk.hips >= 0 && rsk.hips < n) {
        Pose hips = Compose(rsk.ref[rsk.hips], rsk.ref[0]);
        for (int i = 0; i < n; ++i) {
            int p = rsk.parent[i];
            if (p < 0) continue;
            if (rsk.bindPose[i]) pose[i] = Compose(rsk.ref[i], p == rsk.hips ? hips : pose[p]);
            else if (moved[p]) pose[i] = Compose(Compose(anim[i], Inverse(anim[p])), pose[p]);
            else continue;
            moved[i] = true;
        }
        const int hb = rsk.hips;
        int k = 0; float best = -1.0f;
        for (int a = 0; a < 3; ++a) {
            float h = hips.ax[a].x * hips.ax[a].x + hips.ax[a].y * hips.ax[a].y;
            if (h > best) { best = h; k = a; }
        }
        const Vec3 ra = hips.ax[k], aa = anim[hb].ax[k];
        if (best > 0.25f && aa.x * aa.x + aa.y * aa.y > 0.25f) {
            float hipsFix = remainderf(atan2f(ra.y, ra.x) - atan2f(aa.y, aa.x), 6.2831853f);
            bool low[kMaxBones] = {};
            const Vec3 c = pose[hb].pos;
            for (int i = 0; i < n; ++i) {
                int p = rsk.parent[i];
                low[i] = (i == hb) || (p >= 0 && low[p] && !rsk.bindPose[i]);
                if (!low[i]) continue;
                pose[i].pos = Add(c, YawRotate(Sub(pose[i].pos, c), hipsFix));
                for (auto& ax : pose[i].ax) ax = YawRotate(ax, hipsFix);
                moved[i] = true;
            }
        }
    }

    // 2) Orient pelvis & chest to match sender's local VRIK pelvisYaw/chestYaw (clamped +/-60 deg twist)
    const float meshYaw = atan2f(l2wU[0].y, l2wU[0].x);
    const float pelvisYaw = (posePkt.version >= 2) ? posePkt.pelvisYawRad : posePkt.bodyYawRad;
    const float chestYaw  = (posePkt.version >= 2) ? posePkt.chestYawRad  : posePkt.bodyYawRad;
    const float turn = remainderf(pelvisYaw - meshYaw, 6.2831853f);
    for (int i = 0; i < n; ++i) {
        pose[i].pos = YawRotate(pose[i].pos, turn);
        for (auto& a : pose[i].ax) a = YawRotate(a, turn);
    }
    const float maxTwist = 60.0f * 0.0174533f;
    float twist = fminf(fmaxf(remainderf(chestYaw - pelvisYaw, 6.2831853f), -maxTwist), maxTwist);
    if (rsk.chest >= 0 && rsk.chest < n && fabsf(twist) > 1e-4f) {
        bool upper[kMaxBones] = {};
        const Vec3 c = pose[rsk.chest].pos;
        for (int i = 0; i < n; ++i) {
            int p = rsk.parent[i];
            upper[i] = (i == rsk.chest) || (p >= 0 && upper[p] && i != rsk.thigh[0] && i != rsk.thigh[1]);
            if (!upper[i]) continue;
            pose[i].pos = Add(c, YawRotate(Sub(pose[i].pos, c), twist));
            for (auto& a : pose[i].ax) a = YawRotate(a, twist);
        }
    }

    const Vec3 torsoU = { 0, 0, 1 };
    Vec3 torsoR = Sub(pose[rsk.arm[1].shoulder].pos, pose[rsk.arm[0].shoulder].pos);
    torsoR.z = 0.0f;
    torsoR = (Len(torsoR) > 1e-3f) ? Norm(torsoR) : YawRotate(rsk.bindRight, turn + twist);
    Vec3 torsoF = Norm(Cross(torsoR, torsoU));
    Vec3 expectedFwd = YawRotate(rsk.bindFwd, turn + twist);
    if (Dot(torsoF, expectedFwd) < 0.0f) {
        torsoF = Scale(torsoF, -1.0f);
        torsoR = Scale(torsoR, -1.0f);
    }

    // 3) Climbing leg-tuck or Crouch legs
    const bool remoteClimbing = (posePkt.flags & kVrPoseClimbing) != 0;
    if (remoteClimbing && rsk.hips >= 0 && rsk.hips < n) {
        bool legsOk = rsk.thigh[0] >= 0 && rsk.thigh[1] >= 0 && rsk.ankle[0] >= 0 && rsk.ankle[1] >= 0 &&
                      rsk.ankle[0] < n && rsk.ankle[1] < n;
        if (legsOk) {
            Vec3 hipsMid = Scale(Add(pose[rsk.thigh[0]].pos, pose[rsk.thigh[1]].pos), 0.5f);
            Vec3 legF = YawRotate(rsk.bindFwd, turn);
            Vec3 legR = YawRotate(rsk.bindRight, turn);
            float legLen = Len(Sub(pose[rsk.thigh[0]].pos, pose[rsk.ankle[0]].pos));
            if (legLen < 20.0f) legLen = 85.0f;
            for (int s = 0; s < 2; ++s) {
                float sideSign = (s == 0) ? -1.0f : 1.0f;
                Vec3 ankWant = Add(hipsMid, Add(Scale(legR, sideSign * legLen * 0.18f), Scale(legF, -legLen * 0.12f)));
                ankWant.z = hipsMid.z - legLen * 0.64f;
                Vec3 kneeFwd = Norm(Add(legF, Scale(legR, sideSign * 0.08f)));
                SolveRemoteCrouchLeg(pose, n, rsk, s, ankWant, kneeFwd);
            }
        }
    } else if (posePkt.crouchFrac > 0.02f && rsk.hips >= 0 && rsk.hips < n) {
        float drop = std::min(std::max(posePkt.crouchFrac, 0.0f), 0.58f) * 0.42f * rsk.bindEyeH;
        if (drop > 1.0f) {
            bool legsOk = rsk.ankle[0] >= 0 && rsk.ankle[1] >= 0 && rsk.ankle[0] < n && rsk.ankle[1] < n;
            Vec3 origAnkle[2] = {};
            if (legsOk) for (int s = 0; s < 2; ++s) origAnkle[s] = pose[rsk.ankle[s]].pos;
            LowerHipsSubtree(pose, n, rsk.parent, rsk.hips, drop);
            if (legsOk) {
                Vec3 legF = YawRotate(rsk.bindFwd, turn);
                Vec3 legR = YawRotate(rsk.bindRight, turn);
                for (int s = 0; s < 2; ++s) {
                    Vec3 kneeFwd = Norm(Add(legF, Scale(legR, s == 0 ? -0.10f : 0.10f)));
                    SolveRemoteCrouchLeg(pose, n, rsk, s, origAnkle[s], kneeFwd);
                }
            }
        }
    }

    // 4) Upper spine lean & full 3D head look
    if ((posePkt.flags & kVrPoseHeadOk) && rsk.head >= 0 && rsk.head < n) {
        Mat3 hMatW = QuatXYZWToMat3(posePkt.headQ);
        Vec3 hAxC[3] = {
            Norm(InFrame(hMatW.col(0), l2wU)),
            Norm(InFrame(hMatW.col(1), l2wU)),
            Norm(InFrame(hMatW.col(2), l2wU))
        };
        Orthonormalize(hAxC);

        const float lf = Dot(hAxC[0], torsoF), lr = Dot(hAxC[0], torsoR), lu = Dot(hAxC[0], torsoU);
        const float yawRel = std::min(std::max(atan2f(lr, lf), -1.35f), 1.35f);
        const float pitchRel = std::min(std::max(atan2f(lu, hypotf(lf, lr)), -1.05f), 1.05f);

        if (rsk.spine >= 0 && rsk.spine < n) {
            Pose spWant = pose[rsk.spine];
            Mat3 spTurn = Mul(AxisAngle(torsoU, yawRel * 0.15f), AxisAngle(torsoR, -pitchRel * 0.20f));
            RotatePose(spWant, spTurn);
            MoveSubtreeRemote(pose, n, rsk.parent, rsk.spine, spWant);
        }

        Vec3 tgtF = Norm(Add(Scale(Add(Scale(torsoF, cosf(yawRel)), Scale(torsoR, sinf(yawRel))), cosf(pitchRel)),
                             Scale(torsoU, sinf(pitchRel))));
        Vec3 projR = Sub(hAxC[1], Scale(tgtF, Dot(hAxC[1], tgtF)));
        Vec3 tgtR = (Len(projR) > 0.1f) ? Norm(projR) : Norm(Cross(torsoU, tgtF));
        Vec3 tgtU = Cross(tgtF, tgtR);
        Vec3 baseR = Norm(Cross(torsoU, tgtF));
        if (Len(baseR) < 0.1f) baseR = torsoR;
        Vec3 baseU = Cross(tgtF, baseR);
        float roll = atan2f(Dot(tgtU, baseR), Dot(tgtU, baseU));
        const float clampedRoll = std::min(std::max(roll, -0.60f), 0.60f);
        Mat3 rRoll = AxisAngle(tgtF, clampedRoll - roll);
        tgtR = Mul(rRoll, tgtR);
        tgtU = Cross(tgtF, tgtR);
        const Vec3 headWantAx[3] = { tgtF, tgtR, tgtU };

        Pose hBase = pose[rsk.head];
        Vec3 curHeadRef[3] = { torsoF, torsoR, torsoU };
        if (rsk.spine >= 0 && rsk.spine < n) {
            hBase = Compose(rsk.headInSpine, pose[rsk.spine]);
            Mat3 dSp = Mul(PoseRotMat(pose[rsk.spine]), Tr3(rsk.bindSpineMat));
            curHeadRef[0] = Norm(Mul(dSp, rsk.bindFwd));
            curHeadRef[1] = Norm(Mul(dSp, rsk.bindRight));
            curHeadRef[2] = Norm(Mul(dSp, rsk.bindUp));
            Orthonormalize(curHeadRef);
        }
        RotatePose(hBase, FrameToFrame(curHeadRef, headWantAx));
        MoveSubtreeRemote(pose, n, rsk.parent, rsk.head, hBase);
        const Vec3 newHeadFwd = Norm(pose[rsk.head].ax[0]);
        outDbg.headDeg = acosf(std::min(std::max(Dot(origHeadFwd, newHeadFwd), -1.0f), 1.0f)) * 57.29578f;
    }

    const float standM = std::min(std::max(posePkt.standEyeM, 1.35f), 2.00f);
    const float m2c = rsk.bindEyeH / standM;
    Vec3 eyePosC = (rsk.head >= 0 && rsk.head < n) ? pose[rsk.head].pos : Vec3{ 0, 0, rsk.bindEyeH };

    torsoR = Sub(pose[rsk.arm[1].shoulder].pos, pose[rsk.arm[0].shoulder].pos);
    torsoR.z = 0.0f;
    torsoR = (Len(torsoR) > 1e-3f) ? Norm(torsoR) : YawRotate(rsk.bindRight, turn + twist);
    torsoF = Norm(Cross(torsoR, torsoU));
    if (Dot(torsoF, expectedFwd) < 0.0f) { torsoF = Scale(torsoF, -1.0f); torsoR = Scale(torsoR, -1.0f); }

    for (int i = 0; i < n; ++i) anim[i] = pose[i];   // clean posed upper body baseline before arms

    const bool hasWpn = (posePkt.flags & kVrPoseHasWeapon) != 0;
    const int gunSide = (posePkt.flags & kVrPoseWeaponLeft) ? 0 : 1;

    Pose padFrame[2][2] = {};
    bool padValid[2] = {};
    bool armSolved[2] = {};

    // 5) Unified bind-pose 2-bone arm IK (clavicle shrug/reach + BendFrame + backward-aim-safe elbow pole + clamped forearm roll)
    for (int s = 0; s < 2; ++s) {
        const uint8_t okBit = (s == 0) ? kVrPoseLeftOk : kVrPoseRightOk;
        if (!(posePkt.flags & okBit)) continue;
        const Arm& a = rsk.arm[s];
        const int clav = (rsk.clav[s] >= 0) ? rsk.clav[s] : rsk.parent[a.shoulder];
        Pose rs = Compose(rsk.ref[a.shoulder], clav >= 0 ? pose[clav] : pose[a.shoulder]);
        Pose re = Compose(rsk.ref[a.elbow], rs);
        Pose rh = Compose(rsk.ref[a.hand], re);
        float l1 = std::max(Len(Sub(re.pos, rs.pos)), 1.0f);
        float l2 = std::max(Len(Sub(rh.pos, re.pos)), 1.0f);

        Vec3 offW = { posePkt.handFromHeadM[s][0] * m2c, posePkt.handFromHeadM[s][1] * m2c, posePkt.handFromHeadM[s][2] * m2c };
        Vec3 target = Add(eyePosC, InFrame(offW, l2wU));

        if (rsk.clav[s] >= 0) {
            auto smooth01 = [](float t) { t = fminf(fmaxf(t, 0.0f), 1.0f); return t * t * (3.0f - 2.0f * t); };
            Vec3 C = pose[rsk.clav[s]].pos, c = Sub(rs.pos, C);
            float lift = smooth01(Dot(Sub(target, rs.pos), torsoU) / fmaxf(l1 + l2, 1.0f));
            Vec3 axis = Cross(c, torsoU);
            if (lift > 0.0f && Len(axis) > 1e-3f) {
                Mat3 r = AxisAngle(Norm(axis), lift * 16.0f * 0.0174533f);
                RotatePose(pose[rsk.clav[s]], r);
                for (Pose* p : { &rs, &re, &rh }) { RotatePose(*p, r); p->pos = Add(C, Mul(r, Sub(p->pos, C))); }
            }
            Vec3 toW = Sub(target, C);
            c = Sub(rs.pos, C);
            float reach = Len(Sub(target, rs.pos)) / fmaxf(l1 + l2, 1.0f);
            float reachW = smooth01((reach - 0.45f) / 0.60f);
            float behindClamp = 1.0f - 0.55f * fminf(fmaxf(-Dot(Norm(toW), torsoF), 0.0f), 1.0f);
            Vec3 axis2 = Cross(c, toW);
            if (reachW > 0.001f && Len(axis2) > 1e-3f && Len(toW) > 1e-3f) {
                float want = acosf(fminf(fmaxf(Dot(Norm(c), Norm(toW)), -1.0f), 1.0f));
                float ang = fminf(want * 0.60f, reachW * 20.0f * 0.0174533f * behindClamp);
                Mat3 r = AxisAngle(Norm(axis2), ang);
                RotatePose(pose[rsk.clav[s]], r);
                for (Pose* p : { &rs, &re, &rh }) { RotatePose(*p, r); p->pos = Add(C, Mul(r, Sub(p->pos, C))); }
            }
            driven[rsk.clav[s]] = true;
        }

        Vec3 S = rs.pos;
        Vec3 out = Scale(torsoR, s ? 1.0f : -1.0f);
        Vec3 dir0 = Norm(Sub(rh.pos, S)), e0 = Sub(re.pos, S);
        Vec3 perp0 = Sub(e0, Scale(dir0, Dot(e0, dir0)));
        Vec3 hinge0 = Len(perp0) > 1e-3f ? Norm(Cross(perp0, dir0)) : Norm(Cross(out, dir0));
        Vec3 up0[3], fore0[3];
        BendFrame(e0, hinge0, up0);
        BendFrame(Sub(rh.pos, re.pos), hinge0, fore0);

        Mat3 ctrlW = QuatXYZWToMat3(posePkt.handQ[s]);
        Vec3 cAx[3] = {
            Norm(InFrame(ctrlW.col(0), l2wU)),
            Norm(InFrame(ctrlW.col(1), l2wU)),
            Norm(InFrame(ctrlW.col(2), l2wU))
        };
        Orthonormalize(cAx);

        Vec3 fRefPos = rh.pos, tRefPos = rh.pos;
        if (a.finger >= 0 && a.thumb >= 0 && a.finger < n && a.thumb < n) {
            int fp = rsk.parent[a.finger], tp = rsk.parent[a.thumb];
            fRefPos = (fp == a.hand) ? Compose(rsk.ref[a.finger], rh).pos : rh.pos;
            tRefPos = (tp == a.hand) ? Compose(rsk.ref[a.thumb], rh).pos : rh.pos;
        }
        Vec3 handAx[3];
        RemoteHandAxesFor(rsk, s, rh, fRefPos, tRefPos, cAx, handAx);

        Vec3 toT = Sub(target, S);
        if (Len(toT) < 1e-3f) toT = Scale(torsoF, fabsf(l1 - l2) + 1.0f);
        Vec3 dir = Norm(toT);
        float stretch = fminf(fmaxf(Len(toT) / ((l1 + l2) * 0.999f), 1.0f), 1.08f);
        float l1s = l1 * stretch, l2s = l2 * stretch;
        float dist = fminf(fmaxf(Len(toT), fabsf(l1s - l2s) + 0.5f), (l1s + l2s) * 0.999f);
        Vec3 H = Add(S, Scale(dir, dist));

        float behindFrac = fminf(fmaxf(-Dot(dir, torsoF), 0.0f), 1.0f);
        float rollOutBias = Dot(handAx[2], out) * 0.18f;
        Vec3 pole = Norm(Add(Add(Scale(cAx[0], -0.58f * (1.0f - 0.65f * behindFrac)), Scale(torsoU, -0.82f)),
                             Scale(out, 0.54f + 0.45f * behindFrac + rollOutBias)));
        Vec3 perp = Sub(pole, Scale(dir, Dot(pole, dir)));
        if (Len(perp) < 1e-3f) perp = Sub(out, Scale(dir, Dot(out, dir)));
        if (Len(perp) < 1e-3f) perp = Cross(dir, Vec3{ 0, 0, s ? 1.0f : -1.0f });
        perp = Norm(perp);

        float cosA = std::min(std::max((l1s * l1s + dist * dist - l2s * l2s) / (2.0f * l1s * dist), -1.0f), 1.0f);
        float sinA = sqrtf(std::max(0.0f, 1.0f - cosA * cosA));
        Vec3 E = Add(S, Scale(Add(Scale(dir, cosA), Scale(perp, sinA)), l1s));
        Vec3 hinge = Norm(Cross(perp, dir));
        Vec3 up1[3], fore1[3];
        BendFrame(Sub(E, S), hinge, up1);
        BendFrame(Sub(H, E), hinge, fore1);

        Pose sh = rs, el = re;
        RotatePose(sh, FrameToFrame(up0, up1));
        RotatePose(el, FrameToFrame(fore0, fore1));
        el.pos = E;

        Pose rigidHand = rh;
        RotatePose(rigidHand, FrameToFrame(fore0, fore1));
        Vec3 hr[3];
        UnitAxes(rigidHand, hr);
        float rawRoll = TwistAbout(fore1[0], hr, handAx);
        const float rollWeight = (hasWpn && s == gunSide) ? 0.80f : 0.50f;
        float clampedRoll = fminf(fmaxf(rawRoll * rollWeight, -1.65f), 1.65f);
        RotatePose(el, AxisAngle(fore1[0], clampedRoll));

        StretchThin(sh, Sub(E, S), stretch, 1.0f);
        StretchThin(el, Sub(H, E), stretch, 1.0f);

        Vec3 mid[3] = { Add(up0[0], up1[0]), Add(up0[1], up1[1]), {} };
        Pose pad = rs;
        if (Len(mid[0]) > 0.2f && Len(mid[1]) > 0.2f) {
            BendFrame(mid[0], mid[1], mid);
            RotatePose(pad, FrameToFrame(up0, mid));
        } else {
            pad = sh;
        }
        padFrame[s][0] = pad;
        padFrame[s][1] = el;
        padValid[s] = true;

        pose[a.shoulder] = sh;
        pose[a.elbow] = el;
        pose[a.hand].pos = H;
        SetAxes(pose[a.hand], handAx, 1.0f);
        driven[a.shoulder] = driven[a.elbow] = driven[a.hand] = true;
        armSolved[s] = true;
    }

    // Propagate arm/hand children & armor from clean bind transforms (mirrors local OnSkelPose step 4)
    static bool chg[kMaxBones];
    static int8_t inHand[kMaxBones], inArm[kMaxBones];
    for (int i = 0; i < n; ++i) {
        int p = rsk.parent[i];
        inHand[i] = inArm[i] = 0;
        if (p >= 0) {
            if (i == rsk.arm[0].weapon || i == rsk.arm[1].weapon) inHand[i] = -1;
            else if (p == rsk.arm[0].hand) inHand[i] = 1;
            else if (p == rsk.arm[1].hand) inHand[i] = 2;
            else inHand[i] = inHand[p];
            for (int s = 0; s < 2; ++s)
                if (p == rsk.arm[s].shoulder || p == rsk.arm[s].elbow) inArm[i] = (int8_t)(s + 1);
            if (!inArm[i]) inArm[i] = inArm[p];
        }
        chg[i] = driven[i];
        if (chg[i]) continue;
        if (rsk.armour[i] && p >= 0) {
            const Pose* frame = &pose[p];
            for (int s = 0; s < 2; ++s) {
                if (padValid[s]) {
                    if (p == rsk.arm[s].shoulder) frame = &padFrame[s][0];
                    else if (p == rsk.arm[s].elbow) frame = &padFrame[s][1];
                }
            }
            pose[i] = Compose(rsk.ref[i], *frame);
            chg[i] = true;
            continue;
        }
        if (inHand[i] > 0 && armSolved[inHand[i] - 1]) {
            pose[i] = Compose(rsk.ref[i], pose[p]);
            chg[i] = true;
            continue;
        }
        if (inHand[i] == 0 && inArm[i] > 0 && armSolved[inArm[i] - 1]) {
            pose[i] = Compose(rsk.ref[i], pose[p]);
            chg[i] = true;
            continue;
        }
        if (p >= 0 && chg[p]) {
            pose[i] = Compose(Compose(anim[i], Inverse(anim[p])), pose[p]);
            chg[i] = true;
        }
    }

    // Apply finger curl after clean child propagation
    for (int s = 0; s < 2; ++s) {
        if (!armSolved[s]) continue;
        float curls[4] = {};
        for (int f = 0; f < 4; ++f) curls[f] = (float)posePkt.fingerCurl[s][f] / 255.0f;
        if (hasWpn && s == gunSide) {
            curls[0] = 0.6f + 0.3f * curls[0];
            curls[1] = curls[2] = 0.95f;
            curls[3] = 0.85f;
        }
        ApplyFingerCurl(rsk.fingers[s], rsk.ref, rsk.parent, n, rsk.arm[s].hand, (float)g_cfg.fingerPalmSign, pose, curls, nullptr);
    }

    outDbg.dHandL = Len(Sub(pose[rsk.arm[0].hand].pos, origHandL));
    outDbg.dHandR = Len(Sub(pose[rsk.arm[1].hand].pos, origHandR));

    for (int i = 0; i < n; ++i) Store(pose[i], bases + i * 16);
}

struct VrSenderInterpState {
    DWORD lastSeenCurr = 0;
    float emaSpanMs = 20.0f;
};
static std::unordered_map<uint64_t, VrSenderInterpState> g_vrInterp;

static void ComputeSmoothedVrPose(const NetRemotePose& rp, VrNetPosePkt& out)
{
    out = rp.curr;
    auto& st = g_vrInterp[rp.curr.senderId];
    if (rp.currTick != st.lastSeenCurr) {
        if (st.lastSeenCurr != 0 && rp.currTick > rp.prevTick) {
            const DWORD rawSpan = rp.currTick - rp.prevTick;
            if (rawSpan >= 5 && rawSpan <= 250) {
                const float clamped = std::min(std::max((float)rawSpan, 14.0f), 120.0f);
                st.emaSpanMs = st.emaSpanMs * 0.8f + clamped * 0.2f;
            }
        }
        st.lastSeenCurr = rp.currTick;
    }
    const float span = std::min(std::max(st.emaSpanMs, 14.0f), 120.0f);
    const float alpha = std::min(std::max((float)(GetTickCount() - rp.currTick) / span, 0.0f), 1.0f);
    for (int s = 0; s < 2; ++s) {
        for (int k = 0; k < 3; ++k)
            out.handFromHeadM[s][k] = rp.prev.handFromHeadM[s][k] + (rp.curr.handFromHeadM[s][k] - rp.prev.handFromHeadM[s][k]) * alpha;
        NlerpQuatXYZW(rp.prev.handQ[s], rp.curr.handQ[s], alpha, out.handQ[s]);
    }
    NlerpQuatXYZW(rp.prev.headQ, rp.curr.headQ, alpha, out.headQ);
    out.crouchFrac   = rp.prev.crouchFrac + (rp.curr.crouchFrac - rp.prev.crouchFrac) * alpha;
    out.bodyYawRad   = WrapPi(rp.prev.bodyYawRad   + WrapPi(rp.curr.bodyYawRad   - rp.prev.bodyYawRad)   * alpha);
    out.pelvisYawRad = WrapPi(rp.prev.pelvisYawRad + WrapPi(rp.curr.pelvisYawRad - rp.prev.pelvisYawRad) * alpha);
    out.chestYawRad  = WrapPi(rp.prev.chestYawRad  + WrapPi(rp.curr.chestYawRad  - rp.prev.chestYawRad)  * alpha);
}

static bool ReadRemoteVrMeshOwner(uint8_t* comp, uint8_t*& outOwner, uint8_t*& outMesh)
{
    outOwner = outMesh = nullptr;
    __try {
        uint8_t* owner = *(uint8_t**)(comp + kCompOwner);
        if (!owner || owner == g_pawn) return false;
        if (!g_pawn) {
            static int oPcPawn = -2;
            if (oPcPawn == -2 && EngineReady()) oPcPawn = PropOffset("Engine.Controller.Pawn");
            if (oPcPawn >= 0) {
                uintptr_t pc = (uintptr_t)GamePlayerController();
                if (pc && ReadU32(pc + oPcPawn) == (uintptr_t)owner) return false;
            }
        }
        if (*(uint8_t**)(owner + kPawnMesh) != comp) return false;
        outOwner = owner;
        outMesh = *(uint8_t**)(comp + kCompSkelMesh);
        return outMesh != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void ApplyRemoteVrPoseProtected(uint8_t* comp, const RemoteSkel& rsk, const VrNetPosePkt& interp, RemoteIkDelta& outDbg)
{
    __try {
        ApplyRemoteVRIK(comp, rsk, interp, outDbg);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void OnRemoteSkelPose(uint8_t* comp)
{
    if (!comp || (!NetHasRemotePoses() && NetRemoteIkSimMode() == 0)) return;
    uint8_t* owner = nullptr;
    uint8_t* mesh = nullptr;
    if (!ReadRemoteVrMeshOwner(comp, owner, mesh)) return;
    const RemoteSkel* rsk = GetRemoteSkel(mesh);
    if (!rsk) return;

    Vec3f loc = {};
    if (!ReadActorLocation(owner, loc)) return;
    uint32_t nameH = EnginePawnPlayerNameHash((uintptr_t)owner);

    NetRemotePose remotes[16];
    int nr = NetGetRemotePoses(remotes, 16);
    int bestName = -1, bestDist = -1;
    float bestNameD2 = 900.0f * 900.0f;
    float bestD2 = 650.0f * 650.0f;
    for (int i = 0; i < nr; ++i) {
        const auto& p = remotes[i].curr;
        float dx = p.pawnLoc[0] - loc.x, dy = p.pawnLoc[1] - loc.y, dz = p.pawnLoc[2] - loc.z;
        float d2 = dx * dx + dy * dy + dz * dz;
        if (nameH && p.nameHash && nameH == p.nameHash && d2 < bestNameD2) { bestNameD2 = d2; bestName = i; }
        if (d2 < bestD2) { bestD2 = d2; bestDist = i; }
    }
    int best = bestName >= 0 ? bestName : bestDist;
    if (best >= 0) {
        VrNetPosePkt interp;
        ComputeSmoothedVrPose(remotes[best], interp);
        CameraSyncRemotePawnState((uintptr_t)owner,
            (interp.flags & kVrPoseTightCol) != 0,
            (interp.flags & kVrPoseClimbing) != 0,
            (interp.flags & kVrPoseInVehicle) != 0,
            interp.pawnLoc);
        RemoteIkDelta dbg = {};
        ApplyRemoteVrPoseProtected(comp, *rsk, interp, dbg);
        static DWORD s_remLogAt = 0;
        static bool s_remOnce = false;
        DWORD now = GetTickCount();
        if (!s_remOnce || (g_cfg.logFps && now - s_remLogAt >= 3000)) {
            s_remOnce = true;
            s_remLogAt = now;
            Log("ik: remote VR IK applied on %p (sender=%llu crouch=%.2f dL=%.1f dR=%.1f headDeg=%.1f)",
                owner, (unsigned long long)interp.senderId, interp.crouchFrac,
                dbg.dHandL, dbg.dHandR, dbg.headDeg);
        }
    }
}

struct SmoothSample {
    double t = 0.0;
    Vec3   pos = {};
    float  yaw = 0.0f;
};

struct RemoteSmoothState {
    static constexpr int kCap = 16;
    SmoothSample ring[kCap] = {};
    int head = 0;
    int count = 0;
    Vec3 lastPos = {};
    float lastYaw = 0.0f;
    double lastChangeSec = 0.0;
    double lastEvalSec = 0.0;
    double lastRenderTime = 0.0;
    float emaSpan = 0.032f;
    float smoothDelay = 0.035f;
    long lastFrame = -1;
    Vec3 lastWorldDelta = {};
    float lastDeltaYaw = 0.0f;
    int role = 0;
    int remRole = 0;
    bool valid = false;

    void Clear(double nowSec, Vec3 p, float y) {
        head = 1;
        count = 1;
        ring[0] = { nowSec, p, y };
        lastPos = p;
        lastYaw = y;
        lastChangeSec = nowSec;
        lastEvalSec = nowSec;
        lastRenderTime = nowSec;
        lastWorldDelta = {};
        lastDeltaYaw = 0.0f;
        valid = true;
    }

    void Push(double t, Vec3 p, float y) {
        ring[head] = { t, p, y };
        head = (head + 1) % kCap;
        if (count < kCap) ++count;
    }

    const SmoothSample& At(int idxFromOldest) const {
        const int start = (head - count + kCap) % kCap;
        return ring[(start + idxFromOldest) % kCap];
    }
};

static double SmoothNowSec()
{
    static LARGE_INTEGER s_freq = {};
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    return (s_freq.QuadPart > 0) ? ((double)now.QuadPart / (double)s_freq.QuadPart) : 0.0;
}

static bool ReadRemoteSmoothInputs(uint8_t* comp, uintptr_t& outOwner, int& outRole, int& outRemRole,
                                   Vec3& outActualPos, float& outActualYaw, Vec3 outU[3], float& outScale)
{
    outOwner = 0;
    outRole = outRemRole = 0;
    outActualYaw = 0.0f;
    outScale = 1.0f;
    __try {
        uint8_t* owner = *(uint8_t**)(comp + kCompOwner);
        if (!owner || owner == g_pawn) return false;
        if (!g_pawn) {
            static int oPcPawn = -2;
            if (oPcPawn == -2 && EngineReady()) oPcPawn = PropOffset("Engine.Controller.Pawn");
            if (oPcPawn >= 0) {
                uintptr_t pc = (uintptr_t)GamePlayerController();
                if (pc && ReadU32(pc + oPcPawn) == (uintptr_t)owner) return false;
            }
        }
        if (*(uint8_t**)(owner + kPawnMesh) != comp) return false;
        if (EngineWorldNetMode((uintptr_t)owner) < 2) return false;
        const int role = EngineActorRole((uintptr_t)owner);
        const int remRole = EngineActorRemoteRole((uintptr_t)owner);
        if (!(role == 1 || (role == 3 && remRole == 2))) return false;

        float* bases = *(float**)(comp + kCompSpaceBases);
        int count = *(int*)(comp + kCompSpaceBases + 4);
        if (!bases || count <= 0 || count > kMaxBones) return false;

        Pose l2w = Load((const float*)(comp + kCompLocalToWorld));
        float sc = Len(l2w.ax[0]);
        if (sc < 1e-3f) return false;
        UnitAxes(l2w, outU);

        outOwner = (uintptr_t)owner;
        outRole = role;
        outRemRole = remRole;
        outScale = sc;
        outActualPos = l2w.pos;
        outActualYaw = atan2f(outU[0].y, outU[0].x);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void ApplyRemoteSmoothToBases(uint8_t* comp, const Vec3 u[3], float sc, Vec3 worldDelta, float deltaYaw)
{
    __try {
        float* bases = *(float**)(comp + kCompSpaceBases);
        int count = *(int*)(comp + kCompSpaceBases + 4);
        if (!bases || count <= 0 || count > kMaxBones) return;
        const bool doYaw = (fabsf(deltaYaw) >= 0.0005f) && (u[2].z > 0.9f) && (Dot(Cross(u[0], u[1]), u[2]) > 0.5f);
        const Vec3 localDelta = Scale(InFrame(worldDelta, u), 1.0f / sc);
        for (int i = 0; i < count; ++i) {
            Pose p = Load(bases + i * 16);
            if (doYaw) {
                for (int k = 0; k < 3; ++k) p.ax[k] = YawRotate(p.ax[k], deltaYaw);
                p.pos = YawRotate(p.pos, deltaYaw);
            }
            p.pos = Add(p.pos, localDelta);
            Store(p, bases + i * 16);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void OnRemotePawnSmooth(uint8_t* comp)
{
    if (!comp || !EngineReady()) return;

    uintptr_t owner = 0;
    int role = 0, remRole = 0;
    Vec3 actualPos = {}, u[3] = {};
    float actualYaw = 0.0f, sc = 1.0f;
    if (!ReadRemoteSmoothInputs(comp, owner, role, remRole, actualPos, actualYaw, u, sc)) return;

    const double nowSec = SmoothNowSec();
    if (nowSec <= 0.0) return;

    static std::unordered_map<uintptr_t, RemoteSmoothState> s_smooth;
    static double s_lastPruneSec = 0.0;
    if (nowSec - s_lastPruneSec >= 1.0) {
        s_lastPruneSec = nowSec;
        for (auto it = s_smooth.begin(); it != s_smooth.end(); ) {
            if (nowSec - it->second.lastEvalSec > 2.5) it = s_smooth.erase(it);
            else ++it;
        }
    }
    if (s_smooth.find(owner) == s_smooth.end() && s_smooth.size() >= 32) return;

    RemoteSmoothState& st = s_smooth[owner];
    st.role = role;
    st.remRole = remRole;
    const long gf = GameFrameCount();
    st.lastFrame = gf;

    const float moveFromLast = st.valid ? Len(Sub(actualPos, st.lastPos)) : 0.0f;
    if (!st.valid || (nowSec - st.lastEvalSec > 0.35) || moveFromLast > 250.0f) {
        st.Clear(nowSec, actualPos, actualYaw);
        return;
    }

    const float dt = (float)std::min(std::max(nowSec - st.lastEvalSec, 0.0), 0.25);
    st.lastEvalSec = nowSec;

    const float yawFromLast = fabsf(WrapPi(actualYaw - st.lastYaw));
    if (moveFromLast > 0.15f || yawFromLast > 0.002f) {
        const float rawSpan = (float)(nowSec - st.lastChangeSec);
        if (rawSpan >= 0.006f && rawSpan <= 0.22f) {
            st.emaSpan = st.emaSpan * 0.80f + rawSpan * 0.20f;
        } else if (st.count > 0) {
            const SmoothSample& newest = st.At(st.count - 1);
            if (nowSec - newest.t > 0.05) {
                const double anchorT = std::max(newest.t, nowSec - (double)std::min(std::max(st.emaSpan, 0.016f), 0.090f));
                st.Push(anchorT, st.lastPos, st.lastYaw);
            }
        }
        st.Push(nowSec, actualPos, actualYaw);
        st.lastPos = actualPos;
        st.lastYaw = actualYaw;
        st.lastChangeSec = nowSec;
    }

    const float wantDelay = (st.emaSpan < 0.018f) ? 0.0f : std::min(std::max(st.emaSpan * 1.15f, 0.016f), 0.085f);
    st.smoothDelay += (wantDelay - st.smoothDelay) * std::min(std::max(dt * 3.5f, 0.0f), 0.25f);

    const double targetRT = nowSec - (double)st.smoothDelay;
    const double rt = (st.lastRenderTime > 0.0 && (nowSec - st.lastRenderTime) <= 0.12)
        ? std::max(st.lastRenderTime, targetRT) : targetRT;
    st.lastRenderTime = rt;

    Vec3 visPos = actualPos;
    float visYaw = actualYaw;
    if (st.count > 0) {
        const SmoothSample& oldest = st.At(0);
        const SmoothSample& newest = st.At(st.count - 1);
        if (rt <= oldest.t) {
            visPos = oldest.pos;
            visYaw = oldest.yaw;
        } else if (rt >= newest.t) {
            visPos = newest.pos;
            visYaw = newest.yaw;
        } else {
            for (int i = 0; i < st.count - 1; ++i) {
                const SmoothSample& a = st.At(i);
                const SmoothSample& b = st.At(i + 1);
                if (rt >= a.t && rt <= b.t) {
                    const double den = b.t - a.t;
                    const float f = (den > 1e-6) ? (float)((rt - a.t) / den) : 1.0f;
                    visPos = Add(a.pos, Scale(Sub(b.pos, a.pos), f));
                    visYaw = WrapPi(a.yaw + WrapPi(b.yaw - a.yaw) * f);
                    break;
                }
            }
        }
    }

    Vec3 worldDelta = Sub(visPos, actualPos);
    const float wLen = Len(worldDelta);
    if (wLen > 220.0f) worldDelta = Scale(worldDelta, 220.0f / wLen);
    float deltaYaw = WrapPi(visYaw - actualYaw);
    deltaYaw = std::min(std::max(deltaYaw, -0.8f), 0.8f);

    st.lastWorldDelta = worldDelta;
    st.lastDeltaYaw = deltaYaw;

    if (Len(worldDelta) < 0.05f && fabsf(deltaYaw) < 0.0005f) return;

    ApplyRemoteSmoothToBases(comp, u, sc, worldDelta, deltaYaw);

    static bool s_smoothOnce = false;
    static DWORD s_smoothLogAt = 0;
    const DWORD nowMs = GetTickCount();
    if (!s_smoothOnce || (g_cfg.logFps && nowMs - s_smoothLogAt >= 3000)) {
        s_smoothOnce = true;
        s_smoothLogAt = nowMs;
        Log("ik: remote pawn smooth active on %p (role=%d/%d span=%.1fms delay=%.1fms off=%.1fuu yaw=%.1fdeg)",
            (void*)owner, role, remRole, st.emaSpan * 1000.0f, st.smoothDelay * 1000.0f,
            Len(worldDelta), deltaYaw * 57.29578f);
    }
}

struct RemoteFrameCacheEntry {
    long lastFrame = -1;
    int n = 0;
    uint8_t* mesh = nullptr;
    DWORD lastTick = 0;
    Pose frozen[kMaxBones];
};

static bool IsRemotePawnMeshProtected(uint8_t* comp, int& outCount, uint8_t*& outMesh)
{
    outCount = 0;
    outMesh = nullptr;
    __try {
        if (!comp) return false;
        uint8_t* owner = *(uint8_t**)(comp + kCompOwner);
        if (!owner || owner == g_pawn) return false;
        if (*(uint8_t**)(owner + kPawnMesh) != comp) return false;
        float* bases = *(float**)(comp + kCompSpaceBases);
        int n = *(int*)(comp + kCompSpaceBases + 4);
        uint8_t* mesh = *(uint8_t**)(comp + kCompSkelMesh);
        if (!bases || !mesh || n <= 0 || n > kMaxBones) return false;
        outCount = n;
        outMesh = mesh;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool ReadCompBasesProtected(uint8_t* comp, int n, Pose* out)
{
    __try {
        const float* bases = *(const float**)(comp + kCompSpaceBases);
        if (!bases) return false;
        for (int i = 0; i < n; ++i) out[i] = Load(bases + i * 16);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool WriteCompBasesProtected(uint8_t* comp, int n, const Pose* src)
{
    __try {
        float* bases = *(float**)(comp + kCompSpaceBases);
        if (!bases) return false;
        for (int i = 0; i < n; ++i) Store(src[i], bases + i * 16);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void LogExtraSkelProtected(uint8_t* comp)
{
    if (g_legDbgFrames <= 0 || !comp || !g_pawn) return;
    __try {
        uint8_t* pawnMesh = *(uint8_t**)((uint8_t*)g_pawn + kPawnMesh);
        uint8_t* owner = *(uint8_t**)(comp + kCompOwner);
        if (comp != pawnMesh && owner == (uint8_t*)g_pawn) {
            Log("legdbg extra-skel comp=%p (%ls) flags=%X", comp, SkelName(comp), *(uint32_t*)(comp + kCompFlags));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void HookSkelRemoteStep(uint8_t* comp)
{
    static DWORD s_lastPrune = 0;
    const DWORD nowMs = GetTickCount();
    if (nowMs - s_lastPrune >= 250u) {
        s_lastPrune = nowMs;
        CameraPruneRemotePawnStates();
    }

    int remN = 0;
    uint8_t* remMesh = nullptr;
    if (IsRemotePawnMeshProtected(comp, remN, remMesh)) {
        static std::unordered_map<uint8_t*, RemoteFrameCacheEntry> s_frameCache;
        if (s_frameCache.size() > 32) {
            for (auto it = s_frameCache.begin(); it != s_frameCache.end(); ) {
                if (nowMs - it->second.lastTick > 2000u) it = s_frameCache.erase(it);
                else ++it;
            }
        }
        const long gf = GameFrameCount();
        static long s_cacheHits = 0;
        static DWORD s_cacheLogAt = 0;
        auto it = s_frameCache.find(comp);
        if (it != s_frameCache.end() && it->second.lastFrame == gf && it->second.n == remN && it->second.mesh == remMesh) {
            WriteCompBasesProtected(comp, remN, it->second.frozen);
            ++s_cacheHits;
            if (g_cfg.logFps && nowMs - s_cacheLogAt >= 3000u) {
                Log("ik: remote frame cache replayed %ld pass-2 calls (0.000 uu stereo delta)", s_cacheHits);
                s_cacheHits = 0;
                s_cacheLogAt = nowMs;
            }
            return;
        }
        OnRemoteSkelPose(comp);
        OnRemotePawnSmooth(comp);
        if (s_frameCache.find(comp) != s_frameCache.end() || s_frameCache.size() < 32) {
            auto& ent = s_frameCache[comp];
            if (ReadCompBasesProtected(comp, remN, ent.frozen)) {
                ent.lastFrame = gf;
                ent.n = remN;
                ent.mesh = remMesh;
                ent.lastTick = nowMs;
            }
        }
        return;
    }

    OnRemoteSkelPose(comp);
    OnRemotePawnSmooth(comp);
}

static bool WcsContainsI(const wchar_t* hay, const wchar_t* needle)
{
    if (!hay || !needle || !*needle) return false;
    for (const wchar_t* p = hay; *p; ++p) {
        const wchar_t* a = p;
        const wchar_t* b = needle;
        while (*a && *b && towlower(*a) == towlower(*b)) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

static void RotatePoseAroundPoint(Pose& p, const Vec3& pivot, const Mat3& rot)
{
    auto mulV = [&](const Vec3& v) -> Vec3 {
        return { rot.m[0][0] * v.x + rot.m[0][1] * v.y + rot.m[0][2] * v.z,
                 rot.m[1][0] * v.x + rot.m[1][1] * v.y + rot.m[1][2] * v.z,
                 rot.m[2][0] * v.x + rot.m[2][1] * v.y + rot.m[2][2] * v.z };
    };
    for (int k = 0; k < 3; ++k) p.ax[k] = mulV(p.ax[k]);
    Vec3 d = Sub(p.pos, pivot);
    p.pos = Add(pivot, mulV(d));
}

static void ApplyDestroyerSkeletonOverrides(uint8_t* comp)
{
    if (!comp) return;
    __try {
        uint8_t* owner = *(uint8_t**)(comp + kCompOwner);
        uint8_t* mesh = *(uint8_t**)(comp + kCompSkelMesh);
        if (!owner || !mesh || !BossModeIsDestroyerPawn((uintptr_t)owner)) return;

        float* bases = *(float**)(comp + kCompSpaceBases);
        int n = *(int*)(comp + kCompSpaceBases + 4);
        uint8_t* refBones = *(uint8_t**)(mesh + kMeshRefSkeleton);
        int refN = *(int*)(mesh + kMeshRefSkeleton + 4);
        if (!bases || !refBones || n <= 0 || n > kMaxBones || refN < n) return;

        // In Destroyer Tank form, decouple turret (bone[2] C_Cannon_XB + its descendants) from hull (C_Body_XB)
        // Skip while Robot->Tank reverse transform is actively folding!
        float turYawW = 0.0f, turPitchW = 0.0f;
        if (IKPawnIsVehicle() && !BossModeReverseTfActive() && CameraGetDestroyerTankTurret(turYawW, turPitchW)) {
            int cannonIdx = -1;
            for (int i = 0; i < n; ++i) {
                const wchar_t* bn = NameOf(*(unsigned*)(refBones + i * kMeshBoneSize));
                if (bn && WcsContainsI(bn, L"C_Cannon")) { cannonIdx = i; break; }
            }
            int pRot[3] = {};
            if (cannonIdx >= 0 && ReadActorRotation(owner, pRot)) {
                bool isTur[kMaxBones] = {};
                isTur[cannonIdx] = true;
                for (int i = 0; i < n; ++i) {
                    int p = i;
                    for (int hop = 0; hop < 16 && p >= 0 && p < n; ++hop) {
                        if (p == cannonIdx) { isTur[i] = true; break; }
                        int par = *(const int*)(refBones + p * kMeshBoneSize + 0x34);
                        if (par == p || par < 0) break;
                        p = par;
                    }
                }
                const float pawnYawW = (float)pRot[1] * 0.000095873799f;   // 2*pi / 65536
                Vec3 hullRightW = { -sinf(pawnYawW), cosf(pawnYawW), 0.0f };
                Vec3 hullUpW    = { 0.0f, 0.0f, 1.0f };
                Pose compL2W = Load((const float*)(comp + kCompLocalToWorld));
                Vec3 l2wN[3] = { Norm(compL2W.ax[0]), Norm(compL2W.ax[1]), Norm(compL2W.ax[2]) };
                Vec3 cUp    = Norm(InFrame(hullUpW, l2wN));
                Vec3 cRight = Norm(InFrame(hullRightW, l2wN));

                static uint8_t* s_logTurComp = nullptr;
                if (s_logTurComp != comp) {
                    s_logTurComp = comp;
                    uint32_t fl = *(const uint32_t*)(comp + 0x2B8);
                    uint32_t paInst = *(const uint32_t*)(comp + 0x1DC);
                    float paW = *(const float*)(comp + 0x1E0);
                    float z1 = (n > 1) ? bases[1 * 16 + 14] : 0.0f;
                    float z2 = (n > 2) ? bases[2 * 16 + 14] : 0.0f;
                    float z3 = (n > 3) ? bases[3 * 16 + 14] : 0.0f;
                    float z16 = (n > 16) ? bases[16 * 16 + 14] : 0.0f;
                    Log("ik: dest tank turret basis cUp=(%.2f %.2f %.2f) cRight=(%.2f %.2f %.2f) pawnYaw=%.1f compAx0=(%.2f %.2f %.2f) flags=%08X fullW=%d paInst=%08X paW=%.2f bz=(%.1f,%.1f,%.1f,%.1f)",
                        cUp.x, cUp.y, cUp.z, cRight.x, cRight.y, cRight.z,
                        pawnYawW * 57.29578f, l2wN[0].x, l2wN[0].y, l2wN[0].z,
                        fl, (fl & 0x8000u) ? 1 : 0, paInst, paW, z1, z2, z3, z16);
                }

                float dYaw = WrapPi(turYawW - pawnYawW);
                float dPitch = fminf(fmaxf(turPitchW, -15.0f * 0.0174533f), 35.0f * 0.0174533f);
                Pose pivotP = Load(bases + cannonIdx * 16);
                Vec3 pivot = pivotP.pos;
                Mat3 rotYaw = AxisAngle(cUp, dYaw);
                Vec3 turRightC = Norm(Mul(rotYaw, cRight));
                Mat3 rotPit = AxisAngle(turRightC, -dPitch);
                Mat3 rotBoth = Mul(rotPit, rotYaw);
                for (int i = 0; i < n; ++i) {
                    if (!isTur[i]) continue;
                    Pose bi = Load(bases + i * 16);
                    Vec3 dp = Sub(bi.pos, pivot);
                    bi.pos = Add(pivot, Mul(rotBoth, dp));
                    for (int k = 0; k < 3; ++k) bi.ax[k] = Mul(rotBoth, bi.ax[k]);
                    Store(bi, bases + i * 16);
                }
            }
        }

        // Destructible Robot frontal armor plates (bits 0..4) — Tank turret is rotated cleanly above
        const uint8_t mask = BossModeArmorIntactMask();
        if (mask != 0x1Fu) {
            static uint8_t s_loggedBroken = 0;
            for (int i = 0; i < n; ++i) {
                const wchar_t* bn = NameOf(*(unsigned*)(refBones + i * kMeshBoneSize));
                if (!bn) continue;
                if (WcsContainsI(bn, L"Spine") || WcsContainsI(bn, L"Head") || WcsContainsI(bn, L"Pelvis") ||
                    WcsContainsI(bn, L"Clavicle") || WcsContainsI(bn, L"UpperArm") || WcsContainsI(bn, L"Forearm") ||
                    WcsContainsI(bn, L"Hand") || WcsContainsI(bn, L"Thigh") || WcsContainsI(bn, L"Calf") ||
                    WcsContainsI(bn, L"Foot") || WcsContainsI(bn, L"Neck") || WcsContainsI(bn, L"Lumbar"))
                    continue;
                int bit = -1;
                if (WcsContainsI(bn, L"Armor_C") || (WcsContainsI(bn, L"Chest") && !WcsContainsI(bn, L"L_") && !WcsContainsI(bn, L"R_")))
                    bit = 0;
                else if (WcsContainsI(bn, L"L_Shoulder") || WcsContainsI(bn, L"L_Pauldron") || WcsContainsI(bn, L"Armor_L"))
                    bit = 1;
                else if (WcsContainsI(bn, L"R_Shoulder") || WcsContainsI(bn, L"R_Pauldron") || WcsContainsI(bn, L"Armor_R"))
                    bit = 2;
                else if (WcsContainsI(bn, L"L_Chest") || WcsContainsI(bn, L"L_ArmArmor") || WcsContainsI(bn, L"L_Shield"))
                    bit = 3;
                else if (WcsContainsI(bn, L"R_Chest") || WcsContainsI(bn, L"R_ArmArmor") || WcsContainsI(bn, L"R_Shield"))
                    bit = 4;

                if (bit >= 0 && !(mask & (1u << bit))) {
                    Pose bi = Load(bases + i * 16);
                    for (int k = 0; k < 3; ++k) bi.ax[k] = Scale(bi.ax[k], 1e-4f);
                    Store(bi, bases + i * 16);
                    if (!(s_loggedBroken & (1u << bit))) {
                        s_loggedBroken |= (1u << bit);
                        Log("boss: armor plate bit %d collapsed on bone %ls", bit, bn);
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static uint8_t* s_retiredDonorComps[16] = {};
static int      s_retiredDonorHead = 0;

static void CollapseDonorComp(uint8_t* comp)
{
    if (!comp || !IsLiveObject((uintptr_t)comp)) return;
    float* bases = *(float**)(comp + kCompSpaceBases);
    int n = *(int*)(comp + kCompSpaceBases + 4);
    if (bases && n > 0 && n <= kMaxBones) {
        Pose p = {};
        p.pos = { 0.0f, 0.0f, -50000.0f };
        p.ax[0] = { 1e-4f, 0, 0 }; p.ax[1] = { 0, 1e-4f, 0 }; p.ax[2] = { 0, 0, 1e-4f };
        for (int i = 0; i < n; ++i) Store(p, bases + i * 16);
    }
    float bnd[7] = { 0.0f, 0.0f, -50000.0f, 1.0f, 1.0f, 1.0f, 1.0f };
    memcpy(comp + kCompBounds, bnd, sizeof(bnd));
}

static void SetDonorActorHidden(uintptr_t actor, bool hidden)
{
    if (!actor || !IsLiveObject(actor)) return;
    static uintptr_t s_fnSetHidden = 0;
    static bool s_searched = false;
    if (!s_searched || (s_fnSetHidden && !IsLiveObject(s_fnSetHidden))) {
        s_searched = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        s_fnSetHidden = fnCls ? FindObject("Engine.Actor.SetHidden", fnCls) : 0;
    }
    if (s_fnSetHidden && EngineFuncParmsSize(s_fnSetHidden) <= 8) {
        alignas(16) uint8_t buf[8] = {};
        uint32_t v = hidden ? 1u : 0u;
        memcpy(buf, &v, 4);
        EngineProcessEvent(actor, s_fnSetHidden, buf);
    }
}

static void DestroyDonorActor(DonorHandActor& ha)
{
    static int oHidden = -2, oCompHid = -2;
    static uint32_t mHidden = 0, mCompHid = 0;
    if (oHidden == -2) {
        oHidden  = PropOffset("Engine.Actor.bHidden", &mHidden);
        oCompHid = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
    }
    if (ha.comp && IsLiveObject((uintptr_t)ha.comp)) {
        s_retiredDonorComps[s_retiredDonorHead] = ha.comp;
        s_retiredDonorHead = (s_retiredDonorHead + 1) & 15;
        *(uint32_t*)(ha.comp + kCompFlags) |= kHiddenGame;
        if (oCompHid >= 0 && mCompHid) *(volatile uint32_t*)(ha.comp + oCompHid) |= mCompHid;
        CollapseDonorComp(ha.comp);
    }
    if (ha.actor && IsLiveObject(ha.actor)) {
        SetDonorActorHidden(ha.actor, true);
        *(volatile uint32_t*)(ha.actor + 0x78u) |= 4u;
        if (oHidden >= 0 && mHidden) *(volatile uint32_t*)(ha.actor + oHidden) |= mHidden;
        float banish[3] = { 0.0f, 0.0f, -50000.0f };
        MoveActorTo((void*)ha.actor, banish, true);

        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        uintptr_t fnDestroy = fnCls ? FindObject("Engine.Actor.Destroy", fnCls) : 0;
        if (!fnDestroy && fnCls) fnDestroy = FindObject("Engine.Actor.DestroyActor", fnCls);
        if (fnDestroy && EngineFuncParmsSize(fnDestroy) <= 16) {
            alignas(16) uint8_t buf[16] = {};
            EngineProcessEvent(ha.actor, fnDestroy, buf);
        }
    }
    ha = {};
}

static void DestroyDestHandsActor()
{
    DestroyDonorActor(g_destLActor);
    DestroyDonorActor(g_destRActor);
    DestroyDonorActor(g_destRArmMirror);
    g_destHandsValid = false;
    g_destRArmValid = false;
    g_destHandShow[0] = g_destHandShow[1] = false;
}

static bool ParseDonorHandSkel(uint8_t* donorMesh, DonorHandSkel& ds, int sideMask)
{
    if (!donorMesh) return false;
    if (ds.mesh == donorMesh) return ds.ok;
    ds = {};
    ds.mesh = donorMesh;
    uint8_t* bones = *(uint8_t**)(donorMesh + kMeshRefSkeleton);
    int n = *(int*)(donorMesh + kMeshRefSkeleton + 4);
    if (!bones || n <= 8 || n > kMaxBones) return false;
    ds.n = n;
    memset(ds.fingers, 0xFF, sizeof(ds.fingers));
    memset(ds.pinky, 0xFF, sizeof(ds.pinky));
    static const wchar_t* sidePfx[2] = { L"L_", L"R_" };
    for (int i = 0; i < n; ++i) {
        const uint8_t* b = bones + i * kMeshBoneSize;
        ds.parent[i] = *(const int*)(b + 0x34);
        if (ds.parent[i] < 0 || ds.parent[i] >= i) ds.parent[i] = -1;
        ds.ref[i] = RefLocal(b);
        const wchar_t* nm = NameOf(*(const unsigned*)b);
        if (!nm) continue;
        for (int s = 0; s < 2; ++s) {
            if (!Starts(nm, sidePfx[s])) continue;
            const wchar_t* r = nm + 2;
            if (Starts(r, L"Arm03_Elbow_XB")) ds.elbow[s] = i;
            if (Starts(r, L"Arm04_Hand_XB"))  ds.hand[s] = i;
            if (Starts(r, L"Finger03_Middle01")) ds.finger[s] = i;
            if (Starts(r, L"Finger01_Thumb01"))  ds.thumb[s] = i;
            if (Starts(r, L"Finger05_Pinky0") && (r[15] == L'1' || r[15] == L'2')) {
                ds.pinky[s][r[15] - L'1'] = i;
                continue;
            }
            if (Starts(r, L"Finger04_Pinky0") && (r[15] == L'1' || r[15] == L'2')) {
                int j = r[15] - L'1';
                if (ds.fingers[s][2][j] < 0) ds.fingers[s][2][j] = i;
                else ds.pinky[s][j] = i;
                continue;
            }
            struct FMap { const wchar_t* pfx; int f; };
            static const FMap kFMaps[] = {
                { L"Finger02_Index0",  0 },
                { L"Finger03_Middle0", 1 },
                { L"Finger04_Ring0",   2 },
                { L"Finger01_Thumb0",  3 },
            };
            for (const auto& fm : kFMaps) {
                size_t fl = wcslen(fm.pfx);
                if (Starts(r, fm.pfx) && (r[fl] == L'1' || r[fl] == L'2')) {
                    ds.fingers[s][fm.f][r[fl] - L'1'] = i;
                    break;
                }
            }
        }
    }
    for (int s = 0; s < 2; ++s) {
        if (!(sideMask & (1 << s))) continue;
        if (ds.hand[s] < 0 || ds.finger[s] < 0 || ds.thumb[s] < 0) return false;
    }

    auto donorRefComp = [&](int idx) -> Pose {
        int chain[64], cn = 0;
        for (int b = idx; b >= 0 && b < n && cn < 64; b = ds.parent[b]) chain[cn++] = b;
        Pose p = { { { 1,0,0 }, { 0,1,0 }, { 0,0,1 } }, {} };
        for (int k = cn - 1; k >= 0; --k) p = Compose(ds.ref[chain[k]], p);
        return p;
    };
    for (int s = 0; s < 2; ++s) {
        if (ds.hand[s] < 0) continue;
        ds.inHand[s][ds.hand[s]] = true;
        for (int i = ds.hand[s] + 1; i < n; ++i) {
            int p = ds.parent[i];
            if (p >= 0 && ds.inHand[s][p]) ds.inHand[s][i] = true;
        }
        if (ds.elbow[s] >= 0) {
            Pose he = donorRefComp(ds.elbow[s]);
            Pose hh = donorRefComp(ds.hand[s]);
            float fl = Len(Sub(hh.pos, he.pos));
            if (fl > 5.0f && fl < 400.0f) ds.foreLen[s] = fl;
        }
    }
    ds.ok = true;
    const wchar_t* dnm = NameOf(*(const unsigned*)(donorMesh + 4));
    Log("ik: parsed donor '%ls' mask=%d (L fore=%.1f h=%d i=%d/%d m=%d r=%d p=%d/%d t=%d | R fore=%.1f h=%d i=%d/%d m=%d r=%d p=%d/%d t=%d)",
        dnm ? dnm : L"?", sideMask,
        ds.foreLen[0], ds.hand[0], ds.fingers[0][0][0], ds.fingers[0][0][1], ds.fingers[0][1][0], ds.fingers[0][2][0], ds.pinky[0][0], ds.pinky[0][1], ds.fingers[0][3][0],
        ds.foreLen[1], ds.hand[1], ds.fingers[1][0][0], ds.fingers[1][0][1], ds.fingers[1][1][0], ds.fingers[1][2][0], ds.pinky[1][0], ds.pinky[1][1], ds.fingers[1][3][0]);
    if (ds.hand[0] >= 0) {
        std::string list;
        for (int i = ds.hand[0]; i < n; ++i) {
            if (!ds.inHand[0][i]) continue;
            const wchar_t* bnm = NameOf(*(const unsigned*)(bones + i * kMeshBoneSize));
            char tmp[96];
            snprintf(tmp, sizeof tmp, "%d:%ls(p%d) ", i, bnm ? bnm : L"?", ds.parent[i]);
            if (list.size() + strlen(tmp) < 420) list += tmp;
        }
        Log("ik: donor L inHand bones: %s", list.c_str());
    }
    return true;
}

static void PoseDestroyerHandsComp(DonorHandActor& ha, int sideMask);
static void PoseDestroyerRightArmMirror(DonorHandActor& ha);

static void EnsureOneDonorActor(DonorHandActor& ha, uint8_t* pawn, uint8_t* mainMesh, uint8_t* donorSkel,
                                int sideMask, bool mirrorY, const char* tag)
{
    if (!pawn || !mainMesh || !donorSkel) {
        DestroyDonorActor(ha);
        return;
    }

    static uintptr_t s_cls = 0, s_defActor = 0, s_defSmc = 0;
    static int oSmc = -2, oDrawScale = -2, oDrawScale3D = -2, oCollide = -2, oBlock = -2, oLife = -2;
    static int oHidden = -2, oStatic = -2;
    static int oCompTrans = -2, oCompRot = -2, oCompScale = -2, oCompScale3D = -2;
    static int oCompHid = -2, oOwnerNoSee = -2, oOnlyOwner = -2, oBoundsScale = -2;
    static int oAllowCullVol = -2, oCachedMaxDraw = -2, oLdMaxDraw = -2, oUseAsOcc = -2, oIgnOwnerHid = -2;
    static int oAllowApproxOcc = -2, oIgnNearPlane = -2, oPrecompShad = -2, oIgnCtrlNotRend = -2, oForcedLod = -2, oMinDistKin = -2;
    static int oUpdNotRend = -2, oNoSkelUpd = -2, oForceRef = -2, oFixedBnd = -2, oNeedsReatt = -2;
    static int oPrimCol = -2, oPrimBlk = -2, oPrimZ = -2, oPrimNZ = -2, oPrimRB = -2, oActWorldCol = -2, oActProj = -2;
    static uint32_t mCollide = 0, mBlock = 0, mHidden = 0, mStatic = 0;
    static uint32_t mCompHid = 0, mOwnerNoSee = 0, mOnlyOwner = 0;
    static uint32_t mAllowCullVol = 0, mUseAsOcc = 0, mIgnOwnerHid = 0;
    static uint32_t mAllowApproxOcc = 0, mIgnNearPlane = 0, mPrecompShad = 0, mIgnCtrlNotRend = 0;
    static uint32_t mUpdNotRend = 0, mNoSkelUpd = 0, mForceRef = 0, mFixedBnd = 0, mNeedsReatt = 0;
    static uint32_t mPrimCol = 0, mPrimBlk = 0, mPrimZ = 0, mPrimNZ = 0, mPrimRB = 0, mActWorldCol = 0, mActProj = 0;
    if (oSmc == -2) {
        oSmc         = PropOffset("Engine.SkeletalMeshActor.SkeletalMeshComponent");
        oDrawScale   = PropOffset("Engine.Actor.DrawScale");
        oDrawScale3D = PropOffset("Engine.Actor.DrawScale3D");
        oCollide     = PropOffset("Engine.Actor.bCollideActors", &mCollide);
        oBlock       = PropOffset("Engine.Actor.bBlockActors", &mBlock);
        oActWorldCol = PropOffset("Engine.Actor.bCollideWorld", &mActWorldCol);
        oActProj     = PropOffset("Engine.Actor.bProjTarget", &mActProj);
        oHidden      = PropOffset("Engine.Actor.bHidden", &mHidden);
        oStatic      = PropOffset("Engine.Actor.bStatic", &mStatic);
        oLife        = PropOffset("Engine.Actor.LifeSpan");
        oCompTrans   = PropOffset("Engine.ActorComponent.Translation");
        if (oCompTrans < 0) oCompTrans = PropOffset("Engine.PrimitiveComponent.Translation");
        oCompRot     = PropOffset("Engine.ActorComponent.Rotation");
        if (oCompRot < 0) oCompRot = PropOffset("Engine.PrimitiveComponent.Rotation");
        oCompScale   = PropOffset("Engine.ActorComponent.Scale");
        oCompScale3D = PropOffset("Engine.PrimitiveComponent.Scale3D");
        if (oCompScale3D < 0) oCompScale3D = PropOffset("Engine.ActorComponent.Scale3D");
        oCompHid     = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
        oOwnerNoSee  = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &mOwnerNoSee);
        oOnlyOwner   = PropOffset("Engine.PrimitiveComponent.bOnlyOwnerSee", &mOnlyOwner);
        oBoundsScale = PropOffset("Engine.PrimitiveComponent.BoundsScale");
        oAllowCullVol   = PropOffset("Engine.PrimitiveComponent.bAllowCullDistanceVolume", &mAllowCullVol);
        oAllowApproxOcc = PropOffset("Engine.PrimitiveComponent.bAllowApproximateOcclusion", &mAllowApproxOcc);
        oIgnNearPlane   = PropOffset("Engine.PrimitiveComponent.bIgnoreNearPlaneIntersection", &mIgnNearPlane);
        oPrecompShad    = PropOffset("Engine.PrimitiveComponent.bUsePrecomputedShadows", &mPrecompShad);
        oCachedMaxDraw  = PropOffset("Engine.PrimitiveComponent.CachedMaxDrawDistance");
        oLdMaxDraw      = PropOffset("Engine.PrimitiveComponent.LDMaxDrawDistance");
        oUseAsOcc       = PropOffset("Engine.PrimitiveComponent.bUseAsOccluder", &mUseAsOcc);
        oIgnOwnerHid    = PropOffset("Engine.PrimitiveComponent.bIgnoreOwnerHidden", &mIgnOwnerHid);
        oPrimCol        = PropOffset("Engine.PrimitiveComponent.CollideActors", &mPrimCol);
        oPrimBlk        = PropOffset("Engine.PrimitiveComponent.BlockActors", &mPrimBlk);
        oPrimZ          = PropOffset("Engine.PrimitiveComponent.BlockZeroExtent", &mPrimZ);
        oPrimNZ         = PropOffset("Engine.PrimitiveComponent.BlockNonZeroExtent", &mPrimNZ);
        oPrimRB         = PropOffset("Engine.PrimitiveComponent.BlockRigidBody", &mPrimRB);
        oUpdNotRend     = PropOffset("Engine.SkeletalMeshComponent.bUpdateSkelWhenNotRendered", &mUpdNotRend);
        oIgnCtrlNotRend = PropOffset("Engine.SkeletalMeshComponent.bIgnoreControllersWhenNotRendered", &mIgnCtrlNotRend);
        oForcedLod      = PropOffset("Engine.SkeletalMeshComponent.ForcedLodModel");
        oMinDistKin     = PropOffset("Engine.SkeletalMeshComponent.MinDistFactorForKinematicUpdate");
        oNoSkelUpd      = PropOffset("Engine.SkeletalMeshComponent.bNoSkeletonUpdate", &mNoSkelUpd);
        oForceRef       = PropOffset("Engine.SkeletalMeshComponent.bForceRefpose", &mForceRef);
        oFixedBnd       = PropOffset("Engine.SkeletalMeshComponent.bComponentUseFixedSkelBounds", &mFixedBnd);
        oNeedsReatt     = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
    }

    if (ha.actor && (!IsLiveObject(ha.actor) || ha.pawn != pawn || ha.skel != donorSkel || ha.mirrorLtoR != mirrorY))
        DestroyDonorActor(ha);

    const bool isMirrorOwnArm = (tag && !strcmp(tag, "R_arm_mirror"));
    Vec3f targetLoc = {};
    ReadActorLocation(pawn, targetLoc);
    targetLoc.z += 1100.0f;
    if (isMirrorOwnArm && g_destRArmValid) {
        targetLoc = { g_destRArmElbowW.pos.x, g_destRArmElbowW.pos.y, g_destRArmElbowW.pos.z };
    } else if (!isMirrorOwnArm && g_destHandsValid) {
        const int sIdx = (mirrorY || sideMask == 2) ? 1 : 0;
        if (g_destHandShow[sIdx]) {
            targetLoc = { g_destHandPosW[sIdx].x, g_destHandPosW[sIdx].y, g_destHandPosW[sIdx].z };
        }
    }

    if (!ha.actor) {
        static uintptr_t s_clsSkelMesh = 0;
        if (!s_clsSkelMesh || !IsLiveObject(s_clsSkelMesh))
            s_clsSkelMesh = FindObject("SkeletalMesh", FindObject("Class"));
        if (!donorSkel || !IsLiveObject((uintptr_t)donorSkel) || (s_clsSkelMesh && !IsA((uintptr_t)donorSkel, s_clsSkelMesh)))
            return;
        if (!s_cls || !IsLiveObject(s_cls)) {
            s_cls = FindObject("Engine.SkeletalMeshActorSpawnable");
            s_defActor = s_cls ? FindObject("Engine.Default__SkeletalMeshActorSpawnable") : 0;
            s_defSmc = s_defActor ? FindObject("Engine.Default__SkeletalMeshActorSpawnable.SkeletalMeshComponent0") : 0;
            if (!s_cls) {
                s_cls = FindObject("Engine.SkeletalMeshActor");
                s_defActor = s_cls ? FindObject("Engine.Default__SkeletalMeshActor") : 0;
                s_defSmc = s_defActor ? FindObject("Engine.Default__SkeletalMeshActor.SkeletalMeshComponent0") : 0;
            }
        }
        if (!s_cls || oSmc < 0) return;

        int rot[3] = { 0, 0, 0 };
        uint32_t origDefMesh = (s_defSmc) ? *(uint32_t*)(s_defSmc + kCompSkelMesh) : 0;
        float origDefDs3[3] = { 1.0f, 1.0f, 1.0f };
        float origDefBndScale = 1.0f;
        const bool tweakDefDs3 = (mirrorY && s_defActor && oDrawScale3D >= 0);
        const bool tweakDefBnd = (s_defSmc && oBoundsScale >= 0);
        if (tweakDefDs3) {
            memcpy(origDefDs3, (const void*)(s_defActor + oDrawScale3D), 12);
            float mirDs3[3] = { 1.0f, -1.0f, 1.0f };
            memcpy((void*)(s_defActor + oDrawScale3D), mirDs3, 12);
        }
        if (tweakDefBnd) {
            origDefBndScale = *(const float*)(s_defSmc + oBoundsScale);
            *(volatile float*)(s_defSmc + oBoundsScale) = 12.0f;
        }
        uint32_t origDefFixed = 0, origDefApprox = 0, origDefNear = 0, origDefPrecomp = 0;
        const bool tweakDefFixed = (s_defSmc && oFixedBnd >= 0 && mFixedBnd);
        const bool tweakDefApprox = (s_defSmc && oAllowApproxOcc >= 0 && mAllowApproxOcc);
        const bool tweakDefNear = (s_defSmc && oIgnNearPlane >= 0 && mIgnNearPlane);
        const bool tweakDefPrecomp = (s_defSmc && oPrecompShad >= 0 && mPrecompShad);
        if (tweakDefFixed) {
            origDefFixed = *(const uint32_t*)(s_defSmc + oFixedBnd);
            *(volatile uint32_t*)(s_defSmc + oFixedBnd) = origDefFixed | mFixedBnd;
        }
        if (tweakDefApprox) {
            origDefApprox = *(const uint32_t*)(s_defSmc + oAllowApproxOcc);
            *(volatile uint32_t*)(s_defSmc + oAllowApproxOcc) = origDefApprox & ~mAllowApproxOcc;
        }
        if (tweakDefNear) {
            origDefNear = *(const uint32_t*)(s_defSmc + oIgnNearPlane);
            *(volatile uint32_t*)(s_defSmc + oIgnNearPlane) = origDefNear | mIgnNearPlane;
        }
        if (tweakDefPrecomp) {
            origDefPrecomp = *(const uint32_t*)(s_defSmc + oPrecompShad);
            *(volatile uint32_t*)(s_defSmc + oPrecompShad) = origDefPrecomp & ~mPrecompShad;
        }
        if (s_defSmc) *(volatile uint32_t*)(s_defSmc + kCompSkelMesh) = (uint32_t)(uintptr_t)donorSkel;
        uintptr_t act = EngineSpawnActor(s_cls, &targetLoc.x, rot, 0, true);
        if (s_defSmc) *(volatile uint32_t*)(s_defSmc + kCompSkelMesh) = origDefMesh;
        if (tweakDefPrecomp) *(volatile uint32_t*)(s_defSmc + oPrecompShad) = origDefPrecomp;
        if (tweakDefNear) *(volatile uint32_t*)(s_defSmc + oIgnNearPlane) = origDefNear;
        if (tweakDefApprox) *(volatile uint32_t*)(s_defSmc + oAllowApproxOcc) = origDefApprox;
        if (tweakDefFixed) *(volatile uint32_t*)(s_defSmc + oFixedBnd) = origDefFixed;
        if (tweakDefBnd) *(volatile float*)(s_defSmc + oBoundsScale) = origDefBndScale;
        if (tweakDefDs3) memcpy((void*)(s_defActor + oDrawScale3D), origDefDs3, 12);
        if (!act || !IsLiveObject(act)) {
            static bool s_spawnFail = false;
            if (!s_spawnFail) {
                s_spawnFail = true;
                Log("ik: WARNING failed to spawn SkeletalMeshActor (%s, cls=%08X)", tag, (unsigned)s_cls);
            }
            return;
        }
        *(volatile uint32_t*)(act + 0x78u) &= ~1u;   // clear bStatic
        if (oStatic >= 0 && mStatic)   *(volatile uint32_t*)(act + oStatic) &= ~mStatic;
        if (oHidden >= 0 && mHidden)   *(volatile uint32_t*)(act + oHidden) &= ~mHidden;
        if (oLife >= 0) *(volatile float*)(act + oLife) = 0.0f;
        if (oCollide >= 0 && mCollide)     *(volatile uint32_t*)(act + oCollide) &= ~mCollide;
        if (oBlock >= 0 && mBlock)         *(volatile uint32_t*)(act + oBlock) &= ~mBlock;
        if (oActWorldCol >= 0 && mActWorldCol) *(volatile uint32_t*)(act + oActWorldCol) &= ~mActWorldCol;
        if (oActProj >= 0 && mActProj)     *(volatile uint32_t*)(act + oActProj) &= ~mActProj;
        const float initArmScale = isMirrorOwnArm && g_destMainL2WValid ? fminf(fmaxf(Len(g_destMainL2W.ax[0]), 0.5f), 2.5f) : 1.0f;
        if (oDrawScale >= 0) *(volatile float*)(act + oDrawScale) = initArmScale;
        if (oDrawScale3D >= 0) {
            float ds3[3] = { 1.0f, mirrorY ? -1.0f : 1.0f, 1.0f };
            memcpy((void*)(act + oDrawScale3D), ds3, 12);
        }
        uint8_t* mcomp = *(uint8_t**)(act + oSmc);
        if (!mcomp || !IsLiveObject((uintptr_t)mcomp)) return;
        if (*(uint8_t**)(mcomp + kCompSkelMesh) != donorSkel)
            *(uint8_t**)(mcomp + kCompSkelMesh) = donorSkel;
        if (oBoundsScale >= 0) *(volatile float*)(mcomp + oBoundsScale) = 12.0f;
        if (oAllowCullVol >= 0 && mAllowCullVol) *(volatile uint32_t*)(mcomp + oAllowCullVol) &= ~mAllowCullVol;
        if (oAllowApproxOcc >= 0 && mAllowApproxOcc) *(volatile uint32_t*)(mcomp + oAllowApproxOcc) &= ~mAllowApproxOcc;
        if (oIgnNearPlane >= 0 && mIgnNearPlane) *(volatile uint32_t*)(mcomp + oIgnNearPlane) |= mIgnNearPlane;
        if (oPrecompShad >= 0 && mPrecompShad) *(volatile uint32_t*)(mcomp + oPrecompShad) &= ~mPrecompShad;
        if (oCachedMaxDraw >= 0) *(volatile float*)(mcomp + oCachedMaxDraw) = 0.0f;
        if (oLdMaxDraw >= 0)     *(volatile float*)(mcomp + oLdMaxDraw) = 0.0f;
        if (oUseAsOcc >= 0 && mUseAsOcc)         *(volatile uint32_t*)(mcomp + oUseAsOcc) &= ~mUseAsOcc;
        if (oIgnOwnerHid >= 0 && mIgnOwnerHid)   *(volatile uint32_t*)(mcomp + oIgnOwnerHid) |= mIgnOwnerHid;
        if (oPrimCol >= 0 && mPrimCol)           *(volatile uint32_t*)(mcomp + oPrimCol) &= ~mPrimCol;
        if (oPrimBlk >= 0 && mPrimBlk)           *(volatile uint32_t*)(mcomp + oPrimBlk) &= ~mPrimBlk;
        if (oPrimZ >= 0 && mPrimZ)               *(volatile uint32_t*)(mcomp + oPrimZ) &= ~mPrimZ;
        if (oPrimNZ >= 0 && mPrimNZ)             *(volatile uint32_t*)(mcomp + oPrimNZ) &= ~mPrimNZ;
        if (oPrimRB >= 0 && mPrimRB)             *(volatile uint32_t*)(mcomp + oPrimRB) &= ~mPrimRB;
        if (oCompHid >= 0 && mCompHid)       *(volatile uint32_t*)(mcomp + oCompHid) &= ~mCompHid;
        if (oOwnerNoSee >= 0 && mOwnerNoSee) *(volatile uint32_t*)(mcomp + oOwnerNoSee) &= ~mOwnerNoSee;
        if (oOnlyOwner >= 0 && mOnlyOwner)   *(volatile uint32_t*)(mcomp + oOnlyOwner) &= ~mOnlyOwner;
        if (oUpdNotRend >= 0 && mUpdNotRend) *(volatile uint32_t*)(mcomp + oUpdNotRend) |= mUpdNotRend;
        if (oIgnCtrlNotRend >= 0 && mIgnCtrlNotRend) *(volatile uint32_t*)(mcomp + oIgnCtrlNotRend) &= ~mIgnCtrlNotRend;
        if (oForcedLod >= 0) *(volatile int32_t*)(mcomp + oForcedLod) = 1;
        if (oMinDistKin >= 0) *(volatile float*)(mcomp + oMinDistKin) = 0.0f;
        if (oNoSkelUpd >= 0 && mNoSkelUpd)   *(volatile uint32_t*)(mcomp + oNoSkelUpd) &= ~mNoSkelUpd;
        if (oForceRef >= 0 && mForceRef)     *(volatile uint32_t*)(mcomp + oForceRef) &= ~mForceRef;
        if (oFixedBnd >= 0 && mFixedBnd)     *(volatile uint32_t*)(mcomp + oFixedBnd) |= mFixedBnd;
        ha.actor = act;
        ha.comp = mcomp;
        ha.pawn = pawn;
        ha.skel = donorSkel;
        ha.mirrorLtoR = mirrorY;
        ha.hidden = false;
        ha.poseCalls = 0;
        ParseDonorHandSkel(donorSkel, ha.ds, sideMask);
        Log("ik: spawned Destroyer articulated hands[%s] mirrorY=%d actor=%08X comp=%p mesh=%p at (%.0f,%.0f,%.0f)",
            tag, mirrorY ? 1 : 0, (unsigned)act, mcomp, donorSkel, targetLoc.x, targetLoc.y, targetLoc.z);
    }

    if (!ha.actor || !ha.comp || !IsLiveObject(ha.actor) || !IsLiveObject((uintptr_t)ha.comp))
        return;

    bool justUnhid = false;
    if (ha.hidden) {
        SetDonorActorHidden(ha.actor, false);
        ha.hidden = false;
        justUnhid = true;
    }
    *(uint32_t*)(ha.comp + kCompFlags) &= ~kHiddenGame;
    *(volatile uint32_t*)(ha.actor + 0x78u) &= ~5u;   // clear bStatic + bHidden fallback
    if (oStatic >= 0 && mStatic)   *(volatile uint32_t*)(ha.actor + oStatic) &= ~mStatic;
    if (oHidden >= 0 && mHidden)   *(volatile uint32_t*)(ha.actor + oHidden) &= ~mHidden;
    if (oCompHid >= 0 && mCompHid) *(volatile uint32_t*)(ha.comp + oCompHid) &= ~mCompHid;
    if (oOwnerNoSee >= 0 && mOwnerNoSee) *(volatile uint32_t*)(ha.comp + oOwnerNoSee) &= ~mOwnerNoSee;
    if (oOnlyOwner >= 0 && mOnlyOwner)   *(volatile uint32_t*)(ha.comp + oOnlyOwner) &= ~mOnlyOwner;
    const float wantActorScale = isMirrorOwnArm && g_destMainL2WValid ? fminf(fmaxf(Len(g_destMainL2W.ax[0]), 0.5f), 2.5f) : 1.0f;
    if (oDrawScale >= 0) {
        float prevDs = *(const float*)(ha.actor + oDrawScale);
        if (fabsf(prevDs - wantActorScale) > 0.01f) {
            *(float*)(ha.actor + oDrawScale) = wantActorScale;
            if (oNeedsReatt >= 0 && mNeedsReatt) *(volatile uint32_t*)(ha.comp + oNeedsReatt) |= mNeedsReatt;
        }
    }
    if (oDrawScale3D >= 0) {
        float ds3[3] = { 1.0f, mirrorY ? -1.0f : 1.0f, 1.0f };
        memcpy((void*)(ha.actor + oDrawScale3D), ds3, 12);
    }
    if (oCompScale >= 0) *(float*)(ha.comp + oCompScale) = 1.0f;
    *(float*)(ha.comp + kCompScale) = 1.0f;
    if (oBoundsScale >= 0) *(float*)(ha.comp + oBoundsScale) = 12.0f;
    if (oAllowCullVol >= 0 && mAllowCullVol) *(volatile uint32_t*)(ha.comp + oAllowCullVol) &= ~mAllowCullVol;
    if (oAllowApproxOcc >= 0 && mAllowApproxOcc) *(volatile uint32_t*)(ha.comp + oAllowApproxOcc) &= ~mAllowApproxOcc;
    if (oIgnNearPlane >= 0 && mIgnNearPlane) *(volatile uint32_t*)(ha.comp + oIgnNearPlane) |= mIgnNearPlane;
    if (oPrecompShad >= 0 && mPrecompShad) *(volatile uint32_t*)(ha.comp + oPrecompShad) &= ~mPrecompShad;
    if (oCachedMaxDraw >= 0) *(volatile float*)(ha.comp + oCachedMaxDraw) = 0.0f;
    if (oLdMaxDraw >= 0)     *(volatile float*)(ha.comp + oLdMaxDraw) = 0.0f;
    if (oUseAsOcc >= 0 && mUseAsOcc)         *(volatile uint32_t*)(ha.comp + oUseAsOcc) &= ~mUseAsOcc;
    if (oIgnOwnerHid >= 0 && mIgnOwnerHid)   *(volatile uint32_t*)(ha.comp + oIgnOwnerHid) |= mIgnOwnerHid;
    if (oCompScale3D >= 0) {
        float cs3[3] = { 1.0f, 1.0f, 1.0f };
        memcpy(ha.comp + oCompScale3D, cs3, 12);
    }
    if (oUpdNotRend >= 0 && mUpdNotRend) *(volatile uint32_t*)(ha.comp + oUpdNotRend) |= mUpdNotRend;
    if (oIgnCtrlNotRend >= 0 && mIgnCtrlNotRend) *(volatile uint32_t*)(ha.comp + oIgnCtrlNotRend) &= ~mIgnCtrlNotRend;
    if (oForcedLod >= 0) *(volatile int32_t*)(ha.comp + oForcedLod) = 1;
    if (oMinDistKin >= 0) *(volatile float*)(ha.comp + oMinDistKin) = 0.0f;
    if (oNoSkelUpd >= 0 && mNoSkelUpd)   *(volatile uint32_t*)(ha.comp + oNoSkelUpd) &= ~mNoSkelUpd;
    if (oForceRef >= 0 && mForceRef)     *(volatile uint32_t*)(ha.comp + oForceRef) &= ~mForceRef;
    if (oFixedBnd >= 0 && mFixedBnd)     *(volatile uint32_t*)(ha.comp + oFixedBnd) |= mFixedBnd;
    if (oCompTrans >= 0) { float z3[3] = {}; memcpy(ha.comp + oCompTrans, z3, 12); }
    if (oCompRot >= 0)   { int r3[3] = {};   memcpy(ha.comp + oCompRot, r3, 12); }
    if (justUnhid && oNeedsReatt >= 0 && mNeedsReatt) *(volatile uint32_t*)(ha.comp + oNeedsReatt) |= mNeedsReatt;

    Vec3f curActLoc = {};
    const bool haveLoc = ReadActorLocation((void*)ha.actor, curActLoc);
    const float mdx = curActLoc.x - targetLoc.x, mdy = curActLoc.y - targetLoc.y, mdz = curActLoc.z - targetLoc.z;
    const bool needMove = !haveLoc || (mdx * mdx + mdy * mdy + mdz * mdz) > (200.0f * 200.0f);
    if (needMove) {
        MoveActorTo((void*)ha.actor, &targetLoc.x, true);
        if (isMirrorOwnArm) PoseDestroyerRightArmMirror(ha);
        else PoseDestroyerHandsComp(ha, sideMask);
    }
    float bnd[7] = { targetLoc.x, targetLoc.y, targetLoc.z, 1500.0f, 1500.0f, 1500.0f, 2500.0f };
    memcpy(ha.comp + kCompBounds, bnd, sizeof(bnd));
}

static void EnsureDestroyerHandsComp(uint8_t* pawn, uint8_t* mainMesh, bool show)
{
    const bool aut = BossModeBossIsAutobot();
    uint8_t* leftSkel = show ? (uint8_t*)EngineFindArticulatedHandDonorMesh(aut) : (uint8_t*)g_destLActor.skel;
    if (!pawn || !mainMesh || !leftSkel || !show) {
        g_destHandsValid = false;
        g_destHandShow[0] = g_destHandShow[1] = false;
        if (!pawn || !mainMesh) {
            if (g_destLActor.actor || g_destRActor.actor) DestroyDestHandsActor();
            return;
        }
        auto hideKeepHooked = [](DonorHandActor& ha) {
            if (ha.comp && IsLiveObject((uintptr_t)ha.comp)) {
                *(uint32_t*)(ha.comp + kCompFlags) |= kHiddenGame;
                CollapseDonorComp(ha.comp);
            }
            if (ha.actor && IsLiveObject(ha.actor) && !ha.hidden) {
                SetDonorActorHidden(ha.actor, true);
                ha.hidden = true;
            }
        };
        hideKeepHooked(g_destLActor);
        hideKeepHooked(g_destRActor);
        hideKeepHooked(g_destRArmMirror);
        g_destRArmValid = false;
        return;
    }
    // Spawn literal mirrored copy of Destroyer's OWN left arm (shoulder->wrist) using its USkeletalMesh* (NOT USkeletalMeshComponent*!)
    uint8_t* ownSkel = *(uint8_t**)(mainMesh + kCompSkelMesh);
    if (ownSkel && IsLiveObject((uintptr_t)ownSkel))
        EnsureOneDonorActor(g_destRArmMirror, pawn, mainMesh, ownSkel, 1, true, "R_arm_mirror");
    uint8_t* rightSkel = (uint8_t*)EngineFindRightArmHandDonorMesh((uintptr_t)leftSkel, aut);
    const wchar_t* lnm = NameOf(*(const unsigned*)(leftSkel + 4));
    const bool leftIsWeaponArm = (lnm && wcsstr(lnm, L"WeaponArm") != nullptr);
    if (!rightSkel && leftIsWeaponArm) {
        EnsureOneDonorActor(g_destLActor, pawn, mainMesh, leftSkel, 1, false, "L");
        EnsureOneDonorActor(g_destRActor, pawn, mainMesh, leftSkel, 1, true, "R_mirror");
    } else if (rightSkel) {
        EnsureOneDonorActor(g_destLActor, pawn, mainMesh, leftSkel, 1, false, "L");
        EnsureOneDonorActor(g_destRActor, pawn, mainMesh, rightSkel, 2, false, "R");
    } else {
        EnsureOneDonorActor(g_destLActor, pawn, mainMesh, leftSkel, 3, false, "LR");
        DestroyDonorActor(g_destRActor);
    }
}

static void PoseDestroyerHandsComp(DonorHandActor& ha, int sideMask)
{
    uint8_t* comp = ha.comp;
    const DonorHandSkel& ds = ha.ds;
    if (!comp) return;
    __try {
        float* bases = *(float**)(comp + kCompSpaceBases);
        int n = *(int*)(comp + kCompSpaceBases + 4);
        if (!bases || n <= 0 || n > kMaxBones) return;
        bool anySide = false;
        if (ha.mirrorLtoR) {
            anySide = g_destHandShow[1];
        } else {
            for (int s = 0; s < 2; ++s) {
                if ((sideMask & (1 << s)) && g_destHandShow[s]) anySide = true;
            }
        }
        if (!g_destHandsValid || !ds.ok || n != ds.n || !anySide || ha.hidden) {
            CollapseDonorComp(comp);
            return;
        }

        Pose handsL2W = Load((const float*)(comp + kCompLocalToWorld));
        Pose handsInv = Inverse(handsL2W);
        float hScale = fmaxf(Len(handsL2W.ax[0]), 1e-3f);
        float detSign = Dot(handsL2W.ax[0], Cross(handsL2W.ax[1], handsL2W.ax[2])) / (hScale * hScale * hScale);

        int fallbackSide = ha.mirrorLtoR ? 1 : (((sideMask & 1) && g_destHandShow[0]) ? 0 : 1);
        Vec3 collapsePos = PointTo(handsInv, g_destHandPosW[fallbackSide]);
        static Pose dpose[kMaxBones];
        for (int i = 0; i < n; ++i) {
            dpose[i].pos = collapsePos;
            dpose[i].ax[0] = { 1e-4f, 0, 0 };
            dpose[i].ax[1] = { 0, 1e-4f, 0 };
            dpose[i].ax[2] = { 0, 0, 1e-4f };
        }

        auto donorRefComp = [&](int idx) -> Pose {
            int chain[64], cn = 0;
            for (int b = idx; b >= 0 && b < n && cn < 64; b = ds.parent[b]) chain[cn++] = b;
            Pose p = { { { 1,0,0 }, { 0,1,0 }, { 0,0,1 } }, {} };
            for (int k = cn - 1; k >= 0; --k) p = Compose(ds.ref[chain[k]], p);
            return p;
        };

        ++ha.poseCalls;
        static float s_lastLoggedCurl[2] = { -10.0f, -10.0f };

        for (int loopIdx = 0; loopIdx < 2; ++loopIdx) {
            if (ha.mirrorLtoR && loopIdx > 0) break;
            const int srcSide  = ha.mirrorLtoR ? 1 : loopIdx;
            const int boneSide = ha.mirrorLtoR ? 0 : loopIdx;
            if (!ha.mirrorLtoR && !(sideMask & (1 << loopIdx))) continue;
            if (!g_destHandShow[srcSide]) continue;
            const int hb = ds.hand[boneSide];
            const int fb = ds.finger[boneSide];
            const int tb = ds.thumb[boneSide];
            if (hb < 0 || fb < 0 || tb < 0 || hb >= n) continue;

            Pose rH = donorRefComp(hb);
            Pose rF = donorRefComp(fb);
            Pose rT = donorRefComp(tb);
            Vec3 cur[3]; UnitAxes(rH, cur);

            // Compute inward thumb tilt in world space BEFORE mapping into possibly-mirrored component space
            Vec3 fWorld = g_destHandCtrlW[srcSide][0];
            Vec3 inwardW = Scale(g_destHandCtrlW[srcSide][1], srcSide ? -0.3f : 0.3f);
            Vec3 tWorld = Norm(Add(g_destHandCtrlW[srcSide][2], inwardW));
            Vec3 fC = Norm(DirTo(handsInv, fWorld));
            Vec3 tC = Norm(DirTo(handsInv, tWorld));
            Vec3 fl = InFrame(Norm(Sub(rF.pos, rH.pos)), cur);
            Vec3 tl = InFrame(Norm(Sub(rT.pos, rH.pos)), cur);
            Vec3 a1 = Norm(fl), a2 = Norm(Sub(tl, Scale(a1, Dot(tl, a1)))), a3 = Norm(Cross(a1, a2));
            Vec3 b1 = Norm(fC), b2 = Norm(Sub(tC, Scale(b1, Dot(tC, b1)))), b3 = Norm(Cross(b1, b2));
            Vec3 wantAx[3];
            for (int j = 0; j < 3; ++j)
                wantAx[j] = Add(Add(Scale(b1, Comp(a1, j)), Scale(b2, Comp(a2, j))), Scale(b3, Comp(a3, j)));
            Orthonormalize(wantAx);

            dpose[hb].pos = PointTo(handsInv, g_destHandPosW[srcSide]);
            SetAxes(dpose[hb], wantAx, g_destHandScaleW[srcSide] / hScale);

            // NOTE: Megatron forearm posing removed — g_destRArmMirror renders Destroyer's own mirrored left arm!
            for (int i = hb + 1; i < n; ++i) {
                if (!ds.inHand[boneSide][i]) continue;
                int p = ds.parent[i];
                if (p >= 0 && p < n) dpose[i] = Compose(ds.ref[i], dpose[p]);
            }
            bool fDriven[kMaxBones] = {};
            ApplyFingerCurl(ds.fingers[boneSide], ds.ref, ds.parent, n,
                            hb, (float)g_cfg.fingerPalmSign, dpose, g_destFingerCurls[srcSide], fDriven,
                            ds.pinky[boneSide]);
            for (int i = hb + 1; i < n; ++i) {
                if (!ds.inHand[boneSide][i] || fDriven[i]) continue;
                int p = ds.parent[i];
                if (p >= hb && p < n && fDriven[p]) {
                    dpose[i] = Compose(ds.ref[i], dpose[p]);
                    fDriven[i] = true;
                }
            }
        }

        for (int i = 0; i < n; ++i) Store(dpose[i], bases + i * 16);

        const Vec3& bw = g_destHandPosW[fallbackSide];
        float bnd[7] = { bw.x, bw.y, bw.z, 1500.0f, 1500.0f, 1500.0f, 2500.0f };
        memcpy(comp + kCompBounds, bnd, sizeof(bnd));

        for (int loopIdx = 0; loopIdx < 2; ++loopIdx) {
            if (ha.mirrorLtoR && loopIdx > 0) break;
            const int srcSide  = ha.mirrorLtoR ? 1 : loopIdx;
            const int boneSide = ha.mirrorLtoR ? 0 : loopIdx;
            if (!ha.mirrorLtoR && !(sideMask & (1 << loopIdx))) continue;
            if (!g_destHandShow[srcSide]) continue;
            if (s_lastLoggedCurl[srcSide] < -5.0f ||
                fabsf(g_destFingerCurls[srcSide][1] - s_lastLoggedCurl[srcSide]) > 0.35f ||
                g_armDump) {
                s_lastLoggedCurl[srcSide] = g_destFingerCurls[srcSide][1];
                int i0 = ds.fingers[boneSide][0][0], i1 = ds.fingers[boneSide][0][1];
                Vec3 p0Ax = (i0 >= 0 && i0 < n) ? Norm(dpose[i0].ax[0]) : Vec3{};
                Vec3 p1Ax = (i1 >= 0 && i1 < n) ? Norm(dpose[i1].ax[0]) : Vec3{};
                Log("ik: destHand[%d] mirror=%d calls=%u det=%.2f curl=(%.2f,%.2f,%.2f,%.2f) l2w=(%.0f,%.0f,%.0f) bndR=%.0f flg=%X ax1=(%.2f,%.2f,%.2f) ax2=(%.2f,%.2f,%.2f)",
                    srcSide, ha.mirrorLtoR ? 1 : 0, ha.poseCalls, detSign,
                    g_destFingerCurls[srcSide][0], g_destFingerCurls[srcSide][1], g_destFingerCurls[srcSide][2], g_destFingerCurls[srcSide][3],
                    handsL2W.pos.x, handsL2W.pos.y, handsL2W.pos.z, ((const float*)(comp + kCompBounds))[6], *(const uint32_t*)(comp + kCompFlags),
                    p0Ax.x, p0Ax.y, p0Ax.z, p1Ax.x, p1Ax.y, p1Ax.z);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void PoseDestroyerRightArmMirror(DonorHandActor& ha)
{
    uint8_t* comp = ha.comp;
    if (!comp) return;
    __try {
        float* bases = *(float**)(comp + kCompSpaceBases);
        int n = *(int*)(comp + kCompSpaceBases + 4);
        if (!bases || n <= 0 || n > kMaxBones || !g_destRArmValid || ha.hidden || !g_sk.armsOk || n != g_sk.n) {
            CollapseDonorComp(comp);
            return;
        }
        // Read the ACTUAL LocalToWorld that UE3's GPU scene proxy renders with (never overwrite CPU kCompLocalToWorld!)
        Pose mL2W = Load((const float*)(comp + kCompLocalToWorld));
        Pose mInv = Inverse(mL2W);
        const Arm& la = g_sk.arm[0];
        if (la.shoulder < 0 || la.elbow < 0 || la.hand < 0 || la.shoulder >= n || la.elbow >= n || la.hand >= n) {
            CollapseDonorComp(comp);
            return;
        }
        Vec3 shC = PointTo(mInv, g_destRArmUpperW.pos);
        Vec3 elC = PointTo(mInv, g_destRArmElbowW.pos);
        Vec3 haC = PointTo(mInv, g_destRArmHandW.pos);
        static Pose mpose[kMaxBones];
        for (int i = 0; i < n; ++i) {
            mpose[i].pos = shC;
            mpose[i].ax[0] = { 1e-4f, 0, 0 };
            mpose[i].ax[1] = { 0, 1e-4f, 0 };
            mpose[i].ax[2] = { 0, 0, 1e-4f };
        }
        // Twist-locked anatomical BendFrame alignment using SolveArm's smooth elbow pole (zero straight-arm roll flips or degeneracy!)
        auto safeBendFrame = [](Vec3 along, Vec3 hinge, Vec3 out[3]) {
            out[0] = Norm(along);
            Vec3 p = Sub(hinge, Scale(out[0], Dot(hinge, out[0])));
            if (Len(p) < 1e-2f) {
                const Vec3 fallbacks[3] = { { 0, 0, 1 }, { 1, 0, 0 }, { 0, 1, 0 } };
                for (const Vec3& fb : fallbacks) {
                    p = Sub(fb, Scale(out[0], Dot(fb, out[0])));
                    if (Len(p) >= 1e-2f) break;
                }
            }
            out[1] = Norm(p);
            out[2] = Norm(Cross(out[0], out[1]));
        };
        Pose refSh = RefCompPose(g_sk, la.shoulder);
        Pose refEl = RefCompPose(g_sk, la.elbow);
        Pose refHa = RefCompPose(g_sk, la.hand);
        Vec3 bindU = Sub(refEl.pos, refSh.pos);
        Vec3 bindF = Sub(refHa.pos, refEl.pos);
        Vec3 wantU = Sub(elC, shC);
        Vec3 wantF = Sub(haC, elC);
        Vec3 bindSpan = Norm(Sub(refHa.pos, refSh.pos));
        Vec3 bindPerp = Sub(bindU, Scale(bindSpan, Dot(bindU, bindSpan)));
        Vec3 bindHinge = (Len(bindPerp) > 1e-3f) ? Norm(Cross(bindPerp, bindSpan)) : Vec3{ 0, 0, 1 };
        Vec3 wantPoleC = Norm(DirTo(mInv, g_destRArmPoleW));
        Vec3 wantSpan  = Norm(Sub(haC, shC));
        Vec3 wantPerp  = Sub(wantPoleC, Scale(wantSpan, Dot(wantPoleC, wantSpan)));
        Vec3 wantHinge = bindHinge;
        if (Len(wantPerp) > 1e-2f) {
            wantHinge = Norm(Cross(wantPerp, wantSpan));
        } else {
            Vec3 bendCross = Cross(wantU, wantF);
            if (Len(bendCross) > 1e-2f) wantHinge = Norm(bendCross);
        }
        const float kDestEmptyArmCross = 0.85f;
        if (Len(bindU) > 1.0f && Len(wantU) > 1.0f) {
            Vec3 up0[3], up1[3];
            safeBendFrame(bindU, bindHinge, up0);
            safeBendFrame(wantU, wantHinge, up1);
            Pose pSh = refSh;
            RotatePose(pSh, FrameToFrame(up0, up1));
            float stSh = fminf(fmaxf(Len(wantU) / Len(bindU), 0.78f), 1.12f);
            StretchThin(pSh, Norm(wantU), stSh, kDestEmptyArmCross * fminf(fmaxf(sqrtf(stSh), 0.92f), 1.08f));
            pSh.pos = shC;
            mpose[la.shoulder] = pSh;
        } else {
            Pose pSh = Compose(g_destRArmUpperW, mInv);
            pSh.pos = shC;
            mpose[la.shoulder] = pSh;
        }
        if (g_destRArmHideForearm) {
            if (Len(bindF) > 1.0f && Len(wantF) > 1.0f) {
                Vec3 fo0[3], fo1[3];
                safeBendFrame(bindF, bindHinge, fo0);
                safeBendFrame(wantF, wantHinge, fo1);
                Pose pEl = refEl;
                RotatePose(pEl, FrameToFrame(fo0, fo1));
                float stEl = fminf(fmaxf(Len(wantF) / Len(bindF), 0.78f), 1.12f);
                StretchThin(pEl, Norm(wantF), stEl, kDestEmptyArmCross * fminf(fmaxf(sqrtf(stEl), 0.92f), 1.08f));
                pEl.pos = elC;
                mpose[la.elbow] = pEl;
            } else {
                Pose pEl = Compose(g_destRArmElbowW, mInv);
                pEl.pos = elC;
                mpose[la.elbow] = pEl;
            }
        }
        // Propagate ALL non-hand descendants of L_shoulder (and L_elbow when empty-handed) in topological order
        bool inMirArm[kMaxBones] = {};
        inMirArm[la.shoulder] = true;
        if (g_destRArmHideForearm) inMirArm[la.elbow] = true;
        for (int i = 0; i < n; ++i) {
            if (i == la.shoulder || i == la.elbow || i == la.hand) continue;
            int p = g_sk.parent[i];
            if (p >= 0 && p < n && p != la.hand && inMirArm[p]) {
                mpose[i] = Compose(g_sk.ref[i], mpose[p]);
                inMirArm[i] = true;
            }
        }
        if (g_destRArmHideForearm) {
            // Taper mirrored native wrist cuff identically to left arm (align with elbow at 0.28x, tucked 32 uu back)
            Vec3 haTuck = haC;
            float wantFLen = Len(wantF);
            if (wantFLen > 4.0f) haTuck = Add(haC, Scale(Sub(elC, haC), fminf(32.0f, wantFLen * 0.22f) / wantFLen));
            mpose[la.hand].pos = haTuck;
            Vec3 elU[3]; UnitAxes(mpose[la.elbow], elU);
            for (int k = 0; k < 3; ++k) mpose[la.hand].ax[k] = Scale(elU[k], 0.28f);
        }
        for (int i = 0; i < n; ++i) Store(mpose[i], bases + i * 16);
        const Vec3& bw = g_destRArmElbowW.pos;
        float bnd[7] = { bw.x, bw.y, bw.z, 1500.0f, 1500.0f, 1500.0f, 2500.0f };
        memcpy(comp + kCompBounds, bnd, sizeof(bnd));
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int __fastcall HookSkelUpdate(void* self, void* edx, uint8_t* comp, void* arg)
{
    int r = g_origSkelUpdate(self, edx, comp, arg);
    LogExtraSkelProtected(comp);
    if (comp && comp == g_destLActor.comp) {
        PoseDestroyerHandsComp(g_destLActor, g_destRActor.comp ? 1 : 3);
        return r;
    }
    if (comp && comp == g_destRActor.comp) {
        PoseDestroyerHandsComp(g_destRActor, 2);
        return r;
    }
    if (comp && comp == g_destRArmMirror.comp) {
        PoseDestroyerRightArmMirror(g_destRArmMirror);
        return r;
    }
    if (comp) {
        for (uint8_t* rc : s_retiredDonorComps) {
            if (rc == comp) { CollapseDonorComp(comp); return r; }
        }
    }
    OnSkelPose(comp);
    if (comp && comp == g_armComp && g_armOurs && !g_armBindOff) ArmModelBindPose(comp);
    HookSkelRemoteStep(comp);
    ApplyDestroyerSkeletonOverrides(comp);
    return r;
}

// The game fades robots out when the camera comes close (meant for the third-person camera). In first-person VR
// the camera is always close: keep the own body and robots near the head solid. Far actors keep their fades
// (cloaking and other effects).
bool KeepSolid(void* actor)
{
    if (SdkShouldForceSolidActor(actor)) return true;
    uintptr_t ua = (uintptr_t)actor;
    if (ua && (ua == g_destLActor.actor || ua == g_destRActor.actor || ua == g_destRArmMirror.actor)) return true;
    if (!g_pawn || GetTickCount() - g_inputTick > 250 || !g_cfg.noNearFade) return false;
    if (actor == g_pawn) return true;
    Vec3f loc;
    if (!ReadActorLocation(actor, loc)) return false;
    float dx = loc.x - g_viewPos.x, dy = loc.y - g_viewPos.y, dz = loc.z - g_viewPos.z;
    return dx * dx + dy * dy + dz * dz < g_cfg.noNearFade * g_cfg.noNearFade;
}

typedef void(__stdcall* SetOpacityFn)(void* actor, float opacity);
SetOpacityFn g_origSetOpacity;
void __stdcall HookSetOpacity(void* actor, float opacity)
{
    if (opacity < 1.0f && KeepSolid(actor)) opacity = 1.0f;
    g_origSetOpacity(actor, opacity);
}

typedef void(__stdcall* SetOpacityOverrideFn)(void* actor, float opacity, int flag);
SetOpacityOverrideFn g_origSetOpacityOverride;
void __stdcall HookSetOpacityOverride(void* actor, float opacity, int flag)
{
    if (opacity < 1.0f && KeepSolid(actor)) opacity = 1.0f;
    g_origSetOpacityOverride(actor, opacity, flag);
}

}   // namespace

// ---------------------------------------------------------------------------------------------
void IKSetPawn(void* pawn, const float viewPos[3])
{
    if (!pawn) {   // leaving first person (cutscene, menu): the weapons and the arm model as the game has them
        if (g_attCount) LetGoAll(true);
        g_gun.comp = nullptr;
        g_gun.serial = 0;
    }
    g_pawn = pawn;
    g_inputTick = GetTickCount();
    if (viewPos) g_viewPos = { viewPos[0], viewPos[1], viewPos[2] };
}

void IKSetFrame(int eye, const float headOffset[3], float bodyYaw, float headYaw)
{
    g_frameEye = eye;
    g_headOffset = { headOffset[0], headOffset[1], headOffset[2] };
    g_bodyYaw = bodyYaw;
    g_headYaw = headYaw;
}

void IKSetHeadPose(const float axes[3][3], float crouchFrac)
{
    if (axes) {
        for (int k = 0; k < 3; ++k) g_headWorldAx[k] = Norm(Vec3{ axes[k][0], axes[k][1], axes[k][2] });
        g_headWorldAxValid = true;
    }
    g_localCrouchFrac = crouchFrac;
}

void IKPublishPose()
{
    PublishLocalVRPoseIfMP();
}

void IKSetHand(int hand, bool valid, const float pos[3], const float axes[3][3])
{
    Hand& h = g_hand[hand];
    h.valid = valid;
    if (!valid) return;
    h.localPos = { pos[0], pos[1], pos[2] };
    for (int k = 0; k < 3; k++) h.localAx[k] = { axes[k][0], axes[k][1], axes[k][2] };
}

bool IKHandWorld(int hand, float pos[3], float fwd[3], float rel[3])
{
    const Hand& h = g_hand[hand];
    Vec3f pl;
    if (!g_pawn || !h.valid || GetTickCount() - g_inputTick > 250 || !ReadActorLocation(g_pawn, pl)) return false;
    Vec3f eb = CameraEyeBase(pl, g_bodyYaw);
    eb.z += CameraBaseVerticalShiftUU();
    Vec3 base = { eb.x, eb.y, eb.z };
    Vec3 r = YawRotate(h.localPos, g_bodyYaw), p = Add(base, r), f = Norm(YawRotate(h.localAx[0], g_bodyYaw));
    for (int k = 0; k < 3; k++) { pos[k] = Comp(p, k); fwd[k] = Comp(f, k); rel[k] = Comp(r, k); }
    return true;
}

bool IKHandLocal(int hand, float localPos[3], float& bodyYawOut)
{
    if (hand < 0 || hand > 1) return false;
    const Hand& h = g_hand[hand];
    if (!g_pawn || !h.valid || GetTickCount() - g_inputTick > 250) return false;
    localPos[0] = h.localPos.x;
    localPos[1] = h.localPos.y;
    localPos[2] = h.localPos.z;
    bodyYawOut = g_bodyYaw;
    return true;
}

void IKSetBelt(void* comp, float size) { g_beltSize = size; g_beltComp = comp; }

float IKRobotArmSpan() { return g_robotSpan; }
float IKRobotEyeHeight() { return g_robotEye; }
float IKRobotHeadAboveFeet() { return g_robotHeadAboveFeet; }
float IKRobotLiveStandingHeadAboveFeet() { return g_destLiveHeadH; }

void* IKPawn() { return g_pawn && GetTickCount() - g_inputTick < 250 ? g_pawn : nullptr; }

bool IKWeaponHasScope()
{
    return g_pawn && GetTickCount() - g_poseTick < 500 && g_gun.comp && g_gun.scoped;
}

std::wstring IKCharacter()
{
    std::lock_guard<std::mutex> lk(g_characterMx);
    return g_character;
}

bool IKPawnIsVehicle()
{
    return g_pawn && GetTickCount() - g_poseTick < 500 && g_sk.mesh && !g_sk.armsOk;
}

// Held gun's front grip relative to where the right hand holds the controller, in the controller's aim axes
// (OpenXR: x right, y up, -z forward; metres). Measured while not held two-handed (then the aim is turned).
bool IKForegrip(float out[3])
{
    static float last[3];
    static bool have;
    if (g_pawn && g_gun.comp && VRForegripSetting(out)) {   // set in the headset (for the right hand; mirrored for the left)
        if (g_gunSide == 0) out[0] = -out[0];
        return true;
    }
    if (!g_pawn || GetTickCount() - g_poseTick > 500 || !g_gun.comp || !g_gun.hasGrip) { have = false; return false; }
    if (g_gunWorldValid && !VRTwoHanded()) {
        Vec3 p = PointTo(g_gunWorld, g_gun.grip);
        Vec3 d = Scale(Sub(p, g_gripWorld), 1.0f / fmaxf(CameraEffectiveWorldScale(), 50.0f));
        float fwd = Dot(d, g_ctrlWorld[0]), right = Dot(d, g_ctrlWorld[1]), up = Dot(d, g_ctrlWorld[2]);
        last[0] = right; last[1] = up; last[2] = -fwd;
        have = true;
    }
    if (!have) return false;
    for (int k = 0; k < 3; k++) out[k] = last[k];
    return true;
}

void IKArmDump() { g_armDump = 1; }

// The game attached a component to a mesh (weapons.cpp, right after): the values of the game's attachment - also
// for a component attached anew (a gun switched back to or picked up: captured again).
void IKOnAttach(void* mesh, void* comp)
{
    uint8_t* m = (uint8_t*)mesh, *c = (uint8_t*)comp;
    if (!g_pawn || !m || m != g_attMesh || !c || *(uintptr_t*)c != *(uintptr_t*)m) return;
    uint8_t* e = EntryOf(m, c);
    if (!e) return;
    if (Att* r = FindAtt(c)) ReadAtt(r, e);   // (its size stays: the component's Scale is the mod's)
    else RecordAtt(c, e);
    if (!g_armComp && g_armPawn == g_pawn && IsArmModel(c, (uint8_t*)g_pawn, m)) {
        g_armComp = c;
        Log("ik: arm model %p (%ls), attached by the game", c, SkelName(c));
    }
    if (c == g_armComp) {   // where the game wants it: the mod attaches it there too
        if (!g_armGameSaved || g_armGameBone != *(const unsigned*)(e + 4) || memcmp(g_armGameLoc, e + 8, 12) ||
            memcmp(g_armGameRot, e + 0x14, 12))
            Log("ik: the game attaches the arm model on bone %d at %.1f %.1f %.1f, rot %d %d %d, scale %.2f",
                BoneIndex(*(const unsigned*)(e + 4)), ((float*)(e + 8))[0], ((float*)(e + 8))[1], ((float*)(e + 8))[2],
                ((int*)(e + 0x14))[0], ((int*)(e + 0x14))[1], ((int*)(e + 0x14))[2], ((float*)(e + 0x20))[0]);
        g_armGameBone = *(const unsigned*)(e + 4);
        memcpy(g_armGameLoc, e + 8, 12);
        memcpy(g_armGameRot, e + 0x14, 12);
        memcpy(g_armGameScale, e + 0x20, 12);
        g_armGameSaved = true;
    }
}

// The game is about to take a component off a mesh (weapons.cpp): false keeps it on - the arm model while the
// mod shows it on the empty right hand (the game takes it off after a grenade throw).
bool IKOnDetach(void* mesh, void* comp)
{
    uint8_t* m = (uint8_t*)mesh, *c = (uint8_t*)comp;
    if (!c || !m || (m != g_attMesh && m != g_armMesh)) return true;
    if (c == g_armComp && m == g_armMesh && g_armOurs) {
        if (ArmWanted()) {
            g_armAttachedByUs = true;   // (the mod takes it off when the hand is no longer empty)
            return false;
        }
        g_armOurs = false;
        g_armAttachedByUs = false;
        if (g_armWasHidden) *(uint32_t*)(c + kCompFlags) |= kHiddenGame;
    }
    if (Att* r = m == g_attMesh ? FindAtt(c) : nullptr) {
        if (r->sized) RestoreScale(c);
        DropAtt(r);
    }
    return true;
}

// The game attaching the arm model the mod already holds attached (a grenade throw): skipped (weapons.cpp).
bool IKArmModelHeld(void* mesh, void* comp) { return comp && comp == g_armComp && mesh == g_armMesh && g_armOurs; }

// debug: the empty hand's arm model in the bind pose (default) or as the game poses it
void IKArmBindPose(bool on) { g_armBindOff = !on; Log("debug: arm model bind pose %s", on ? "on" : "off"); }

// debug: the empty hand's shell turned half about z (0) or y (1) and shifted (forward along the forearm, y, z)
void IKArmFix(int turn, float fwd, float y, float z)
{
    g_armTurn = turn;
    g_armShift[0] = fwd; g_armShift[1] = y; g_armShift[2] = z;
    Log("debug: arm model turn %s, shift %.1f %.1f %.1f (forearm +%.1f)", turn & 1 ? "y" : "z", fwd, y, z, g_foreExtra[1]);
}

// The arm model on the empty right hand (weapons.cpp, each frame, game thread): the robot's own arm shell (the
// model the game shows on a grenade throw), attached where the game attaches it while the hand is empty and
// shown; let go of (taken off if the mod attached it) once the hand holds something again. `allowed`: not while the
// right hand is about to take the melee weapon (its attack attaches meshes of its own).
void IKArmModelUpdate(void* pawnArg, bool allowed)
{
    uint8_t* pawn = (uint8_t*)pawnArg;
    __try {
        uint8_t* mesh = pawn ? *(uint8_t**)(pawn + kPawnMesh) : nullptr;
        if (g_isDestroyer) {
            bool showDonorAny = pawn && mesh && !IKPawnIsVehicle() && !BossModeIsInTank() && !BossModeDebugTPose();
            EnsureDestroyerHandsComp(pawn, mesh, showDonorAny);
        } else if (g_destLActor.actor || g_destRActor.actor || !pawn) {
            DestroyDestHandsActor();
        }
        static uint8_t* compPawn;   // the pawn g_armComp belongs to (kept while out of first person for a moment)
        if (pawn != g_armPawn || mesh != g_armMesh) {
            if (g_armOurs && (!pawn || pawn == g_armPawn)) ReleaseArmModel();
            g_armOurs = false;
            g_armAttachedByUs = false;
            if (pawn && pawn != compPawn) { g_armComp = nullptr; g_armSearched = false; g_armGameSaved = false; compPawn = pawn; }
            else if (pawn && g_armComp && !ArmModelAt(g_armComp, pawn, mesh)) { g_armComp = nullptr; g_armSearched = false; }
            g_armPawn = pawn;
            g_armMesh = mesh;
        }
        if (!pawn || !mesh) return;
        bool want = allowed && !g_isDestroyer && ArmWanted() && !WeaponsIsMeleeComp(g_armComp) && !WeaponsIsFlipped(g_armComp);
        if (want && !g_armComp && !g_armSearched && pawn == g_pawn && g_sk.mesh) {
            g_armSearched = true;
            g_armComp = FindArmModel(pawn, mesh);
            if (!g_armComp) Log("ik: no arm model on pawn %p or its inventory", pawn);
        }
        if (want && g_armComp) {
            if (!WeaponsIsAttached(mesh, g_armComp)) {
                unsigned bone = g_armGameBone;
                float loc[3] = {}, scale[3] = { 1.0f, 1.0f, 1.0f };
                int rot[3] = {};
                if (g_armGameSaved) {
                    memcpy(loc, g_armGameLoc, 12);
                    memcpy(rot, g_armGameRot, 12);
                    memcpy(scale, g_armGameScale, 12);
                } else {
                    bone = g_sk.mesh && g_sk.arm[1].elbow >= 0 ? BoneName(g_sk.arm[1].elbow) : 0;
                }
                if (bone) WeaponsAttachOriginal(mesh, g_armComp, bone, loc, rot, scale);
                if (!bone || !WeaponsIsAttached(mesh, g_armComp)) {
                    Log("ik: arm model %p could not be attached", g_armComp);
                    g_armComp = nullptr;
                    return;
                }
                g_armAttachedByUs = true;
                Log("ik: arm model %p on the empty right hand (bone %d)", g_armComp, BoneIndex(bone));
            }
            if (!g_armOurs) {
                g_armOurs = true;
                g_armWasHidden = (*(uint32_t*)(g_armComp + kCompFlags) & kHiddenGame) != 0;
            }
            *(uint32_t*)(g_armComp + kCompFlags) &= ~kHiddenGame;   // (the game shows it only for its animations)
            if (!*(uint8_t**)(g_armComp + kCompOwner)) *(uint8_t**)(g_armComp + kCompOwner) = pawn;
        } else if (g_armOurs) {
            ReleaseArmModel();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_armOurs = false;
        g_armAttachedByUs = false;
        g_armComp = nullptr;
    }
}

// The other side's bone of the player's skeleton ("R_Weapon01_Wpn_XW" <-> "L_Weapon01_Wpn_XW"), 0 if none.
unsigned IKMirrorBone(unsigned boneName)
{
    __try {
        uint8_t* mesh = (uint8_t*)g_sk.mesh;
        const wchar_t* nm = mesh ? NameOf(boneName) : nullptr;
        if (!nm || wcslen(nm) < 3 || nm[1] != L'_' || (nm[0] != L'R' && nm[0] != L'L')) return 0;
        wchar_t want[80];
        wcsncpy_s(want, nm, _TRUNCATE);
        want[0] = nm[0] == L'R' ? L'L' : L'R';
        uint8_t* bones = *(uint8_t**)(mesh + kMeshRefSkeleton);
        for (int i = 0; bones && i < g_sk.n; i++) {
            unsigned f = *(unsigned*)(bones + i * kMeshBoneSize);
            const wchar_t* b = NameOf(f);
            if (b && !wcscmp(b, want)) return f;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return 0;
}

bool IKWristWatchFrame(int hand, float axisWorld[3], float normalWorld[3])
{
    if (hand < 0 || hand > 1 || !axisWorld || !normalWorld) return false;
    std::lock_guard<std::mutex> lk(g_wristFrameMx);
    if (!g_wristFrameAt[hand] || GetTickCount() - g_wristFrameAt[hand] > 300) return false;
    memcpy(axisWorld, g_wristAxisW[hand], 12);
    memcpy(normalWorld, g_wristNormW[hand], 12);
    return true;
}

std::wstring IKVehicleName()
{
    std::lock_guard<std::mutex> lk(g_characterMx);
    return g_vehicleName;
}

bool IKVehicleIsJet()
{
    if (g_vehicleIsJet) return true;
    // Fallback: detect any flying vehicle/jet (including Escalation/MP custom Scientist classes) via UE3 AActor.Physics == PHYS_Flying (4)
    if (IKPawnIsVehicle() && g_pawn && GetTickCount() - g_poseTick < 1000) {
        static int s_physOff = -2;
        if (s_physOff == -2) s_physOff = PropOffset("Engine.Actor.Physics");
        if (s_physOff > 0) {
            uint8_t phys = 0;
            if (ReadMem((uintptr_t)g_pawn + s_physOff, &phys, 1) && phys == 4) return true;
        }
    }
    return false;
}
bool IKVehicleIsTank() { return g_vehicleIsTank; }
bool IKIsDestroyer()
{
    if (g_isDestroyer) return true;
    return g_pawn && GetTickCount() - g_poseTick < 1000 && BossModeIsDestroyerPawn((uintptr_t)g_pawn);
}

void IKDebugBones()
{
    const Skeleton& k = g_sk;
    std::wstring ch = IKCharacter(), veh = IKVehicleName();
    Log("bones: mesh=%p n=%d armsOk=%d char='%ls' veh='%ls' jet=%d tank=%d",
        k.mesh, k.n, k.armsOk ? 1 : 0, ch.c_str(), veh.c_str(), g_vehicleIsJet ? 1 : 0, g_vehicleIsTank ? 1 : 0);
    Log("bones: hips=%d spine=(%d,%d,%d) head=%d clav=(%d,%d)",
        k.hips, k.spine[0], k.spine[1], k.spine[2], k.head, k.clav[0], k.clav[1]);
    Log("bones: L_arm=(%d/%d/%d wpn=%d) R_arm=(%d/%d/%d wpn=%d)",
        k.arm[0].shoulder, k.arm[0].elbow, k.arm[0].hand, k.arm[0].weapon,
        k.arm[1].shoulder, k.arm[1].elbow, k.arm[1].hand, k.arm[1].weapon);
    Log("bones: L_leg=(%d/%d/%d toes=%d bind=%s l1=%.1f l2=%.1f sole=%.1f) R_leg=(%d/%d/%d toes=%d bind=%s l1=%.1f l2=%.1f sole=%.1f)",
        k.thigh[0], k.knee[0], k.ankle[0], k.toes[0], k.legBind[0].ok ? "ok" : "no", k.legBind[0].l1, k.legBind[0].l2, k.legBind[0].soleH,
        k.thigh[1], k.knee[1], k.ankle[1], k.toes[1], k.legBind[1].ok ? "ok" : "no", k.legBind[1].l1, k.legBind[1].l2, k.legBind[1].soleH);
    Log("bones: vrik standW=%.2f airW=%.2f spine=(p=%.1f r=%.1f y=%.1f) foot0=(valid=%d step=%d) foot1=(valid=%d step=%d)",
        g_vrikStandW, g_vrikAirW, g_vrikSpinePitch, g_vrikSpineRoll, g_vrikSpineYaw,
        g_vrikFoot[0].valid ? 1 : 0, g_vrikFoot[0].stepping ? 1 : 0,
        g_vrikFoot[1].valid ? 1 : 0, g_vrikFoot[1].stepping ? 1 : 0);
}

void IKDebugLegs(int frames)
{
    int nf = frames > 0 ? frames : 12;
    if (nf > 60) nf = 60;
    const Skeleton& k = g_sk;
    Log("legdbg: arming %d frames (pawn=%p mesh=%p hips=%d chest=%d spine=%d/%d/%d L=%d/%d/%d R=%d/%d/%d)",
        nf, g_pawn, k.mesh, k.hips, k.chest, k.spine[0], k.spine[1], k.spine[2],
        k.thigh[0], k.knee[0], k.ankle[0], k.thigh[1], k.knee[1], k.ankle[1]);
    if (k.mesh) {
        for (int i = 0; i < k.n; ++i) {
            const wchar_t* nm = NameOf(BoneName(i));
            if (!nm) continue;
            if (wcsstr(nm, L"Leg") || wcsstr(nm, L"Hip") || wcsstr(nm, L"Pelvis") ||
                wcsstr(nm, L"Spine") || wcsstr(nm, L"Lumbar") || wcsstr(nm, L"Toes") ||
                i == k.hips || i == k.chest) {
                Log("legdbg bone %d '%ls': parent=%d group=%u bind=%d armour=%d gear=%d",
                    i, nm, k.parent[i], (unsigned)k.group[i], k.bindPose[i] ? 1 : 0,
                    k.armour[i] ? 1 : 0, k.shoulderGear[i] ? 1 : 0);
            }
        }
    }
    InterlockedExchange(&g_legDbgFrames, nf);
}

void IKOnDrawViewportPass(int pass)
{
    g_drawPass = pass;
    if (g_legDbgFrames <= 0 || !g_pawn) return;
    __try {
        uint8_t* comp = *(uint8_t**)((uint8_t*)g_pawn + kPawnMesh);
        if (!comp) return;
        float* bases = *(float**)(comp + kCompSpaceBases);
        int n = *(int*)(comp + kCompSpaceBases + 4);
        if (!bases || n <= 0 || n > kMaxBones) return;
        Pose l2w = Load((float*)(comp + kCompLocalToWorld));
        int pYawU = *(int*)((uint8_t*)g_pawn + kActorRotation + 4);
        float l2wYaw = atan2f(l2w.ax[0].y, l2w.ax[0].x) * 57.29578f;
        auto wb = [&](int b) -> Vec3 {
            if (b < 0 || b >= n) return {};
            return PointTo(l2w, Load(bases + b * 16).pos);
        };
        Vec3 hp = wb(g_sk.hips);
        Vec3 lTh = wb(g_sk.thigh[0]), lKn = wb(g_sk.knee[0]), lAn = wb(g_sk.ankle[0]);
        Vec3 rTh = wb(g_sk.thigh[1]), rKn = wb(g_sk.knee[1]), rAn = wb(g_sk.ankle[1]);
        Log("legdbg draw pass=%d f=%ld pawnY=%.1f l2wY=%.1f l2wPos=(%.1f,%.1f,%.1f) | H(%.1f,%.1f,%.1f) LTh(%.1f,%.1f) LKn(%.1f,%.1f) LAn(%.1f,%.1f) RTh(%.1f,%.1f) RKn(%.1f,%.1f) RAn(%.1f,%.1f)",
            pass, GameFrameCount(), pYawU * (360.0f / 65536.0f), l2wYaw, l2w.pos.x, l2w.pos.y, l2w.pos.z,
            hp.x, hp.y, hp.z, lTh.x, lTh.y, lKn.x, lKn.y, lAn.x, lAn.y,
            rTh.x, rTh.y, rKn.x, rKn.y, rAn.x, rAn.y);
        if (g_isDestroyer && n >= 6) {
            auto bsc = [&](int b) { return Len(Load(bases + b * 16).ax[0]); };
            float d0 = 0, d1 = 0, d2 = 0, d3 = 0;
            Log("legdbg dest pass=%d bases=%p sp2=%.4f sp3=%.4f nk4=%.4f hd5=%.4f cam3p=%d glide=%d xform=%d",
                pass, bases, bsc(2), bsc(3), bsc(4), bsc(5),
                BossModeDebugCam3P(d0, d1, d2, d3) ? 1 : 0, CameraCutsceneGlideOutside() ? 1 : 0,
                CameraTransformOutside() ? 1 : 0);
        }
        if (pass == 0 || pass == 2) InterlockedDecrement(&g_legDbgFrames);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void IKInstall()
{
    MH_Initialize();
    if (MH_CreateHook((void*)addr::kSkelUpdate, (void*)HookSkelUpdate, (void**)&g_origSkelUpdate) == MH_OK &&
        MH_EnableHook((void*)addr::kSkelUpdate) == MH_OK)
        Log("ik: skeleton hook installed");
    else
        Log("ik: skeleton hook FAILED");
    if (MH_CreateHook((void*)addr::kSetSemiTransparentOpacity, (void*)HookSetOpacity, (void**)&g_origSetOpacity) == MH_OK &&
        MH_EnableHook((void*)addr::kSetSemiTransparentOpacity) == MH_OK &&
        MH_CreateHook((void*)addr::kSetOpacityOverride, (void*)HookSetOpacityOverride, (void**)&g_origSetOpacityOverride) == MH_OK &&
        MH_EnableHook((void*)addr::kSetOpacityOverride) == MH_OK)
        Log("ik: near-camera fade hooks installed");
}
