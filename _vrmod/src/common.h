#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xinput.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <mutex>
#include <algorithm>

// ---- logging / config (main.cpp) ----
void Log(const char* fmt, ...);
std::wstring ModDir();
void ConfigReloadIfChanged();   // re-reads twfcvr.ini when it was saved (tuning while playing)
void ConfigFlushIni();          // flushes Windows private-profile INI cache to disk
void ConfigSetLanguage(int mode);   // 0 = auto, 1 = en, 2 = ru (persists INI + refreshes icons & native UI)

struct Config {
    float fpsLimit = 120.0f;        // 0 = leave game default
    float vrFpsLimit = 300.0f;      // cap while the headset session runs (the headset paces the game)
    float texturePoolMB = 1024.0f;  // texture streaming budget written into the engine (game: 250 at most); 0 = leave it
    int   disablePhysXHardware = 1; // 1 = force CPU PhysX (NX_SDKF_NO_HARDWARE), avoids CUDA/PhysX GPU ~300 MB VA overhead
    int   vrEnabled = 1;
    int   vrMode = 1;               // 0 = theater (virtual screen) always, 1 = stereo 3D in gameplay
    float worldScale = 200.0f;      // Unreal units per real metre for head movement (fallback when FloorMatchScale=0)
    int   floorMatchScale = 1;      // 1 = automatically scale VR so real physical floor matches in-game floor at character's feet
    float playerHeight = 0.0f;      // standing eye height above real floor in metres (0 = auto from OpenXR STAGE floor, fallback 1.65 m)
    float fovScale = 1.0f;          // >1 renders a wider frustum than the headset needs
    int   levelView = 1;            // the game draws the eyes without the head's roll (names and markers stay level)
    int   renderWidth = 1800;       // game resolution override for VR (0 = game setting)
    int   renderHeight = 1800;
    float renderScale = 1.0f;       // >0: the render size follows the headset's recommended one, times this (startup)
    int   maxRenderSize = 2560;     // ... and is at most this (0 = no limit)
    int   aimMode = 1;              // 0 = aim where you look, 1 = aim with the right controller
    int   vrHud = 1;                // game HUD on a floating panel instead of painted into the eyes
    float hudDistance = 1.6f;       // metres
    float hudWidth = 1.5f;          // metres
    float hudFollowSpeed = 3.0f;    // how fast the panel catches up with the gaze (1/s)
    int   hudMinimal = 1;           // HUD panel shows only health, abilities, weapon, ammo and grenades
    int   hudPrompts = 1;           // ... and the button hints ("Hold X for ...") below the centre
    int   reticle = 1;              // VR crosshair along the controller ray
    float reticleDistance = 8.0f;   // metres
    float reticleSize = 0.2963f;       // the ring's size (x the default, ~3 degrees; the game's crosshair: x its own size)
    int   reticleStyle = 1;         // 1 = the game's own crosshair on the VR reticle, 0 = a plain ring
    float beltOffset[3] = { -0.1463f, -0.5878f, 0.0817f };   // grenade pouch from the eyes: right, up, forward (m)
    int   stereoPerFrame = 1;      // stereo: each game frame is drawn twice, once per eye (0 = one eye per frame, alternating)
    int   syncEyeTime = 1;          // alternating stereo: the right-eye frame shows the same moment as the left
    int   syncEyeTimeVehicle = 1;   // ... also in vehicle form
    double heldFrameTime = 0.001;   // the game time a held (right-eye) frame still advances, seconds
    int   autoScale = 0;            // WorldScale from the robot's arm span and the player's (T-pose in the setup)
    float userArmSpan = 1.4917f;      // the player's arm span, wrist to wrist (metres; 0 = not calibrated)
    float emptyGripR[7] = { 0, 0, 0, 1, 0, 0, 0 };   // the empty right hand on the controller (setup; qx qy qz qw tx ty tz)
    float userEyeHeight = 1.2425f;    // the player's eye height standing (metres; T-pose; 0 = not calibrated)
    int   singleThreadRender = 1; // the engine renders on the game thread: each image is matched to its eye exactly
    int   handIK = 1;               // first person: the robot's arms and weapon follow the controllers
    int   meleeGesture = 1;         // a fast swing of a hand is a melee attack
    float meleeSpeed = 3.0f;        // hand speed (m/s) that counts as a swing
    int   meleeContact = 0;       // ... and strikes only when the weapon reaches another robot (melee.cpp)
    float meleeReach = 0.55f;       // the melee weapon's length from the hand (metres)
    float meleeHitRadius = 90.0f;   // a robot's body for the weapon: radius (Unreal units; height twice that each way)
    int   throwGesture = 1;         // a throw with the free left hand throws a grenade
    float throwSpeed = 2.5f;        // hand speed (m/s) that counts as a throw
    int   gripUse = 1;              // a free hand's grip away from the body = the game's use button (X)
    int   grenadeGrab = 1;         // grenades taken from the body with the left hand, armed, thrown (replaces the gesture)
    float grenadeThrowScale = 2.4f; // thrown grenade speed = hand speed x this
    float grenadeGravity = 1.0f;    // a thrown grenade falls (x 9.8 m/s²; the game's own fly almost straight)
    int   hudMarkersInEyes = 1;     // the HUD's markers (waypoints, names, lock-on marks) drawn into the eyes
    int   cutscenes3D = 1;          // 1 = in-engine cutscenes in 3D around you (0 = on the virtual screen)
    int   grenadeBelt = 0;          // 0 = belt grenade disabled (use left-wrist dock instead)
    float grenadeScale = 0.5f;      // size of the grenade on the belt and in the hand (1 = the game's thrown one)
    int   fingerPoses = 1;          // robot fingers follow yours on the controller (trigger, grip, thumb on the buttons)
    int   fingerPalmSign = 1;       // -1 = fingers bend the other way (if a robot's hand bends them backwards)
    int   pull = 1;                 // point the free left hand at a pickup and jerk it back: it flies to you
    float pullRange = 12.0f;        // metres
    float pullConeDeg = 15.0f;      // degrees around the free hand's ray
    float pullSpeed = 0.0f;         // m/s of a jerk back that also pulls (0 = off: point and squeeze the grip)
    int   pullAutoTake = 1;         // a pulled weapon is taken (the interact button held for it) when it arrives
    int   pullTrace = 1;            // only pickups in sight (not through walls)
    int   pullMark = 1;             // a ring around the pickup a squeeze of the grip would pull
    int   twoHanded = 1;            // left grip near the weapon's front = hold it with both hands
    float twoHandReach = 0.25f;     // metres in front of the right controller where the left hand grabs
    float twoHandRadius = 0.15f;    // how close the left hand must be to that point
    int   gunstock = 2;             // held two-handed, a virtual stock: 0 none, 1 at the shoulder, 2 about the front hand
    float weaponSmoothing = 3.0f;   // the gun's turn filtered: 0 off .. 10 most (fast flicks less)
    float elbowInGun[3] = { 0.90f };       // TEMPORARY (calibration): where the gun arm's elbow goes into the gun, moved
                                    // forward, up, out along the gun - in drawn forearm lengths
    float stockShoulder[3] = { 0.145f, -0.21f, 0.04f };   // the gun hand's shoulder from the eyes: aside, up, back (m)
    float stockButt[3] = { 0.0f, 0.02f, 0.24f };          // the virtual butt from the gun hand's grip (m, aim axes)
    float stockSight[3] = { 0.0f, 0.075f, -0.08f };       // the sights from the grip (m, aim axes: x right, y up, -z forward)
    int   physicalAim = 0;          // weapon held two-handed and raised to the eyes = aiming (the game's FineAim)
    int   gripAbilities = 0;        // 1 = old layout: grips are the ability buttons (LB/RB), Y = next weapon
    float wheelSize = 0.30f;        // weapon wheel diameter (metres)
    float handOffset[3] = { 0, 0, 0 };   // robot hands moved by this (cm, body frame: forward, right, up)
    float gunGrip[7] = { 0, 0, 0, 1, 0, 0, 0 };   // the gun in the right hand: turn (quaternion) and shift (m), aim axes
    float foregrip[3] = { 0, 0, 0 };     // two-handed: the left hand's place, relative to the right grip (m, aim axes)
    int   foregripSet = 0;               // 0 = taken from the gun's model
    int   scope = 0;                // 1: sniper rifles raised to the eye / held two-handed show a magnifying lens (off: only the main crosshair)
    float scopeFov = 8.0f;          // degrees of view shown in the scope
    float scopeSize = 0.07f;        // lens diameter (metres)
    float scopeForward = 0.10f;     // lens position: metres in front of the right controller
    float scopeUp = 0.05f;          //   and above its aim ray
    wchar_t scopeWeapons[128] = L"Sniper,NullRay,Eliminator";   // weapon name parts that get a scope ("*" = all)
    float abilityYield = 0.0f;     // seconds the arms play the animation after an ability button (0 = never)
    float noNearFade = 600.0f;      // first person: robots closer than this (Unreal units) are not faded out (0 = game fades)
    float nearClip = 30.0f;         // near clipping plane (Unreal units; game uses 100 = 0.5 m at VR scale)
    int   showBody = 1;             // first person: 0 = arms only, 1 = arms + legs (torso hidden), 2 = whole body
    float limbThickness = 0.65f;     // first person: upper arms drawn thinner (1 = original), on top of armSize
    float armSize = 0.65f;           // first person: thickness of the whole arms - forearms, armour, arm shell (1 = original)
    float armLength = 1.0f;          // first person: arm length calibration multiplier (0.50 .. 1.50)
    float legThickness = 0.65f;      // first person: legs drawn thinner (1 = original)
    float handScale = 0.65f;         // first person: size of the robot's hands
    float weaponScale = 0.65f;       // first person: size of the held weapon
    float muzzleFlashScale = 0.35f; // first person: size of the weapon's muzzle flash effects
    int   english = 1;              // the mod's own text: 1 English, 0 Russian ([General] Language=auto|en|ru)
    int   languageMode = 0;         // [General] Language: 0 auto, 1 en, 2 ru (explicit ru overrides GLanguage=INT)
    int   bodyFollowHead = 1;       // first person: the body stays under the head when you walk around the room
    int   crouchLegs = 1;           // first person: full VRIK planted-foot legs, crouch bend & 3-bone spine
    int   tightWallApproach = 1;    // single-player robot: narrow collision capsule & telescopic crouch hitbox
    int   handCollision = 1;        // Alyx/Boneworks physical hand/weapon wall collision & self-body collision
    int   physPushback = 1;         // bare hand pushing solid wall gently nudges player back
    int   physLocomotion = 1;       // Boneworks/Bonelab physical locomotion (sprint, climb, crouch-jump, landing spring)
    int   bonelabSprint = 1;        // Bonelab double-flick / hold / arm-swing progressive sprint via GroundSpeed
    int   physClimb = 1;            // edge-triggered physical hand climbing & auto-mantling on ledges
    float physWeight = 1.0f;        // physical inertia / crouch-jump / landing knee-spring strength (0..1.5)
    int   stickCrouch = 1;          // right stick Y smoothly crouches/stands (0 = stick Y switches weapons)
    float shoulderWidth = 0.36f;    // player shoulder width (m) for self-body torso collision
    int   moveByHead = 1;           // left stick walk direction: 0 = right controller, 1 = head, 2 = left controller
    int   vehicleCamera = 1;        // vehicle form: 0 = driver's seat, 1 = chase camera behind and above
    float chaseDistance = 651.1461f;   // chase camera: distance behind (Unreal units)
    float chaseHeight = 358.5327f;     // chase camera: height above the vehicle origin
    int   vehicleHeadAim = 0;       // vehicle form (tanks / legacy): 0 = aim with right controller, 1 = gaze
    int   vehicleLeftSteer = 1;     // non-tank vehicles (cars & jets): left controller steers direction during boost, right hand aims/shoots
    float boostSteerLead = 0.45f;   // yaw-rate anticipation (s) for left-controller vehicle steering
    int   boostCamFollow = 1;       // GTA-style delayed camera alignment toward vehicle heading while boosting
    float boostCamFollowDelay = 0.85f;   // seconds of boost before camera starts smoothly aligning behind travel direction
    int   jetCameraLock = 0;        // flying jets: 0 = horizon-stabilized head-gaze flight (no feedback spin), 1 = cockpit heading lock (right-stick steer)
    int   immersiveVehicle = 1;     // 1 = camera smoothly tilts pitch & roll with vehicle slopes/dives/banks; 0 = level horizon
    int   immersiveHeadRot = 0;     // 1 = on-foot 3D head/transform tilt & flips; 0 = comfort level horizon
    float vehicleHeadLeash = 0.15f; // max flat head room drift from vehicle seat (m; <0 = off)
    int   vehicleRoofClamp = 1;     // pull vehicle eyes/chase camera below low tunnel roofs
    int   transformMode = 1;        // VR transformation style: 0 = Classic, 1 = 1P Limbs (arc + servo haptics), 2 = 3P Orbit pull-back
    int   menuCurved = 1;           // 1 = curved 16:9 cylinder theater/menu screen (0 = flat quad)
    float menuCurveDeg = 36.0f;     // horizontal arc degrees of the curved menu screen
    int   menuRoomTheme = 0;        // 360-degree VR menu room: 0 = WFC Cybertron cubemap, 1 = procedural Cybertron dome
    float vehicleEyeHeight = 154.6557f;  // vehicle form: eye height above the pawn origin
    float vehicleEyeForward = 20.9122f; // vehicle form: eye offset forward (negative = behind)
    int   cameraMode = 1;       // 0 = third person (game camera), 1 = first person (at the pawn's eyes)
    float eyeHeight = 190.0f;     // first person: eye height above the pawn origin (Unreal units)
    float eyeForward = 30.0f;       // first person: eye offset forward of the pawn origin
    float turretEyeUp = 0.35f;      // on a mounted turret: eyes (and body) raised by this much (metres, real) to see over it
    int   keepStickPitch = 0;       // 1 = keep the game camera pitch under the head pitch
    int   snapTurnDeg = 0;              // >0 = snap turn by this many degrees, 0 = smooth turn
    float smoothTurnDegPerSec = 225.0f;
    int   ownTurning = 1;               // main mode: the mod turns the body (game turning/aim assist cannot move the view)
    unsigned menuCameraVTable = 0x1293D590;   // view target class of the main menu backdrop
    float screenDistance = 3.0f;    // metres
    float screenWidth = 4.0f;       // metres
    float screenHeight = 1.6f;      // metres above floor/eye origin offset
    int   vrControllers = 1;        // feed VR controllers into XInput
    float stickDeadzone = 0.15f;
    float stickOuterDeadzone = 0.85f; // radial outer threshold where stick reaches 100% (helps circular gates / worn sticks)
    int   weaponHaptics = 1;        // weapon firing recoil haptics: 0 off, 1 gun hand (+ off-hand if two-handed/turret/vehicle), 2 both hands
    float weaponHapticsStrength = 1.0f;
    float recoilScale = 1.0f;       // Stage 4.1: physical VR weapon recoil strength (0 = off .. 2.0)
    int   throwAssist = 1;          // ballistic aim assist for thrown props/debris/pickups toward enemy near gaze
    int   zoneHaptics = 0;          // disabled alongside belt pouch (wrist dock handles item haptics)
    int   transformGesture = 1;     // Stage 4.5: squeeze both grips at chest & spread apart to transform (LS click always works)
    int   motionBlur = 0;           // Stage 4.7: 0 = disable UE3 MotionBlurEffect for crisp VR stereo, 1 = game default
    int   disableDof = 1;           // Stage 4.7: 1 = disable near-field & cutscene DOF blur in VR
    int   cutsceneExitGlide = 1;    // Stage 4.7: 1 = smooth C2 glide from cutscene camera into player eyes
    int   cutsceneMode = 0;         // Stage 4.7 / 5.7: 0 = auto, 1 = 1st-person cutscenes (at pawn eyes), 2 = 3rd-person game camera
    int   hitHaptics = 1;           // distinct haptic tick when damaging enemies
    float hitHapticsStrength = 0.75f;
    int   gameRumble = 1;           // forward the game's native XInput rumble (explosions, hits, boost) to VR controllers
    float gameRumbleStrength = 0.7f;
    int   alwaysFocused = 1;        // game keeps input/rendering when its window is not in front
    int   blockMouseKeyboard = 1;   // headset on: the game gets no mouse/keyboard
    int   buttonHints = 1;          // hints name the VR controller buttons instead of keyboard keys (hints.cpp)
    int   controlHints = 1;         // contextual VR control tips & ripped-turret banner during gameplay
    int   promptIcons = 1;          // Stage 5.3: Kenney controller icon badge on active prompts
    int   controllerIcons = 0;      // 0 = auto-detect from OpenXR, 1=Quest, 2=Index, 3=PSVR2, 4=Pico, 5=WMR/Vive
    int   wristMenu = 1;            // Stage 5.1: Cybertronian forearm smartwatch (abilities + HP + cutscene status)
    int   holoWeaponSelect = 1;     // Stage 5.2: holographic fan-arc weapon selector (0 = classic ring)
    int   subtitleLayer = 1;        // Stage 5.4: capture post-HUD subtitles on separate layer (HUD panel untouched)
    float subtitleScale = 1.35f;    // Stage 5.4: subtitle text scale on HUD panel (0.5..2.5)
    float skipHold = 0.6f;          // Stage 5.5: seconds holding A/B/X/Y to skip a Bink video (0 = tap)
    int   uiSound = 1;              // Stage 5.6: synthesized UI & interaction audio cues (sound.cpp)
    float uiSoundVolume = 0.7f;     // Stage 5.6: UI sound volume (0..1)
    int   damageVignette = 1;       // Stage 5.6: head-locked peripheral red vignette on damage hits / low HP
    int   debugAutomation = 0;      // twfcvr_cmd.txt drives a virtual pad
    int   debugDumps = 0;           // write twfcvr_names.txt / twfcvr_objects.txt on startup
    int   logFps = 0;
    int   probeCamera = 0;
    int   fakeHmd = 0;              // synthetic head pose for testing without a headset
    int   logCameraSeq = 0;         // debug: mark N camera updates in the log
    // Multiplayer & Escalation ([Network]) - +10 port block vs TFOC so both mods never collide
    int   netUseTcpDriver = 1;      // 1 = switch NetworkDevice to IpDrv.TcpNetDriver (UDP 7777) at runtime
    int   netSteamAppId = 480;      // Steam Spacewar AppID for twfcvr_steam_bridge.exe
    int   netControlPort = 27780;   // local UDP control port for steam bridge
    int   netGamePort = 7777;       // UE3 listen UDP game port
    int   netTunnelPort = 27788;    // local UDP tunnel port for Steam P2P client join
    int   netQueryPort = 27789;     // LAN server discovery UDP query/beacon port
    int   netPosePort = 27782;      // UDP port for direct/LAN remote VR pose sync
    int   netBridgePosePort = 27781;// local UDP port for Steam P2P channel 2 pose relay
    char  netDirectAddr[96] = "127.0.0.1:7777";
};
extern Config g_cfg;

// ---- game.cpp ----
bool GameIsSupportedBuild();
void GameStartPatchThread();
bool PullGrab(int hand);                     // pull.cpp: a new squeeze of that hand - pulls what it points at (true)
bool PullWantInteract();                     // a pulled weapon arrived: hold the interact button (X)
bool VRCameraAdjusting();                    // the menu's camera placement is on (the camera follows without a glide)
int VRGunHand();                            // the hand holding the gun: 1 right, 0 left (mirrored), -1 put away
bool VRRightEmpty();                       // the right hand was chosen empty (gun put away, free hand)
bool MeleeContact(int hand, bool swinging, DWORD now);   // melee.cpp: the swung weapon reached a robot this frame
bool MeleeTargetYaw(int& yaw);               // ... the world yaw to it, for a moment after the hit
void MeleeDebugTarget(void** target, float* health);
void MeleeDebug(int what, void* actor);      // debug: 1 = log the robots, 2 = bring that one in front of the hand
void MeleeDebugTest(float damage);           // debug "meleetest [dmg]": apply physical melee EngineTakeDamage to nearest enemy
bool PullHoldingProp(int hand);              // Stage 4.4: hand currently holds a physical pickup / PhysX prop / ragdoll
void PullDebugPhys(const char* arg);         // debug "pullphys <status|scan|grab|throw|drop>"
bool IKHandWorld(int hand, float pos[3], float fwd[3], float rel[3]);   // ik.cpp: a hand in the world (Unreal units)
float IKRobotEyeHeight();                    // ik.cpp: the robot's eye height above its feet, world units
float IKRobotArmSpan();                     // ik.cpp: the robot's arm span, world units (0 = not measured yet)
void* IKPawn();                          // ik.cpp: the player's pawn in first person (null otherwise)
void GameEarlyPatches();                   // DllMain: rendering on the game thread (SingleThreadRender)
bool GameCodeEncrypted();                    // the Steam version: the DRM wrapper has not decrypted the code yet
void GameStartWhenDecrypted(void (*start)());   // ... start() once it has (before WinMain)
bool GameSingleThreadRender();               // the engine has no render thread: presents happen inside the game tick
DWORD GameThreadId();                        // thread ID of the engine's main/game loop

struct Vec3f { float x, y, z; };

// UE3 camera point of view as laid out in this build (FTViewTarget+8 / CameraCache.POV).
#pragma pack(push, 4)
struct TPOV {
    float x, y, z;              // Location (Unreal units, +X forward, +Y right, +Z up)
    int pitch, yaw, roll;       // Rotation (65536 = 360 degrees)
    float fov;                  // horizontal FOV in degrees
};
#pragma pack(pop)

// ---- camera.cpp ----
void CameraOnUpdate(TPOV* pov, void* viewTarget, void* pc, float dt);   // game thread, after the engine computed the view
bool ReadActorLocation(void* actor, Vec3f& out);               // game.cpp, SEH-guarded
bool ReadActorRotation(void* actor, int out[3]);              // game.cpp, SEH-guarded: pitch, yaw, roll (rotator units)
void GameSetAim(bool valid, int pitch, int yaw, float x, float y, float z);   // game.cpp: weapon aim, applied after the view is drawn
long GameFrameCount();
bool CameraInGameplay();                    // camera updated recently (not in menus / movies)
bool CameraPlayerView();                    // ... and it looks through the player (not a cutscene)
bool CameraGameZoom(float& fovDeg);         // the game is zoomed in (scoped fine aim); fovDeg = the game's FOV
void CameraSnapTurn(int units);
bool CameraOwnsTurning();                   // main mode: right stick turns our body yaw, hidden from the game
void CameraSetTurnInput(float x);
void* CameraFirstPersonPawn();              // current first-person player pawn (null if menu/cutscene)
float CameraLegTuck01();                    // 0..1 mid-air / climbing telescopic leg-tuck
float CameraLandDipUU();                    // critically-damped landing knee-spring dip (uu)
float CameraCylCenterDeltaUU();             // telescopic capsule center vertical shift (uu)
float CameraHeadDropUU();                   // total crouch head drop (physical + stick, uu)
bool  CameraIsClimbing();                   // true while at least one hand grips a wall/ledge
bool  CameraTightWallActive();                // true when local pawn uses 28 uu TightWallApproach cylinder
void  CameraSyncRemotePawnState(uintptr_t remotePawn, bool wantTightCol, bool climbing, bool inVehicle, const float remoteLoc[3]);
void  CameraPruneRemotePawnStates();
bool  CameraClimbHandActive(int hand);
bool  CameraClimbHandWorld(int hand, float posOut[3]);
bool  CameraHandWallContact(int hand, float normalWorld[3], float& pressDepthM);
void  CameraDebugPhysLoc(const char* arg);  // debug "physloc ..."
void  CameraWallDebug(int on);              // debug "walldbg <0|1>"
bool  CameraCutsceneGlideOutside();         // Stage 4.7: true while gliding in from 3P cutscene outside visor (>65 uu)
float CameraCutsceneGlideBodyWeight();      // Stage 4.7: 0..1 body IK blend weight on cutscene visor entry
bool  CameraTransformOutside();             // true while 3P transformation fly-out camera is outside visor (>65 uu)
void  CameraDebugPostProcess();             // debug "ppstatus" / "pptest": dump MotionBlur & DOF state
float CameraHealthFraction();               // Stage 5.1/5.6: player health 0..1 (1.0 if unknown)
DWORD CameraLastDamageTick();               // Stage 5.6: GetTickCount of last player damage hit
float CameraLastDamageFrac();               // Stage 5.6: magnitude fraction (0..1) of last damage hit
void  CameraDebugDamageFlash(float frac);   // debug "vignettest <frac>": trigger synthetic damage flash
bool  CameraWorldDirToVR(const float dirWorld[3], float dirLocal[3]);   // Stage 5.1: world direction -> OpenXR LOCAL dir
bool  CameraTransformState(bool& active, float& progress, bool& toVehicle);
float CameraEffectiveWorldScale();
float CameraBaseVerticalShiftUU();
bool  CameraHeadGaze(float posOut[3], float fwdOut[3]);
void  CameraRecordRenderedPov(int slot, const float loc[3], const int rot[3], float fovDeg);
bool  CameraGetLastRenderedPov(int slot, float outLoc[3], int outRot[3], float& outFovDeg);
int   CameraLastRenderedSlot();
bool  CameraGetDestroyerTankTurret(float& yawRad, float& pitchRad);
bool  CameraGetDestroyerSlewAim(float& yawRad, float& pitchRad);

// ---- ik.cpp: arms follow the controllers ----
void IKInstall();
void IKSetPawn(void* pawn, const float viewPos[3]);   // first-person player pawn (null = off) and the eye position
// eye of this frame; latched head offset (body frame, horizontal), body yaw (world) and head yaw (vs body), radians
void IKSetFrame(int eye, const float headOffset[3], float bodyYaw, float headYaw);
void IKSetHeadPose(const float axes[3][3], float crouchFrac);
void IKPublishPose();
void PullApplyRemoteProps();
bool IKPawnIsVehicle();                     // the player's current skeleton has no arms (vehicle form)
std::wstring IKCharacter();                // the player character (its robot model's name), "" until seen
std::wstring IKVehicleName();              // current vehicle skeleton name, "" when in robot form
bool IKVehicleIsJet();                     // true when current vehicle skeleton is a flying jet/plane
bool IKVehicleIsTank();                    // true when current vehicle skeleton is a tank (right-hand turret steer)
bool IKIsDestroyer();                      // true when player skeleton / pawn is Destroyer (SoldierTank)
float IKRobotHeadAboveFeet();               // skeleton head bone Z minus lowest foot sole Z (uu)
float IKRobotLiveStandingHeadAboveFeet();   // live world post-IK standing head Z above floor (uu, 0 until measured)
void IKDebugBones();                       // debug "bones": dump resolved WFC bone map & leg frames
void IKDebugLegs(int frames = 12);         // debug "legdbg [frames]": log leg bone transforms & L2W yaw per pass
void IKOnDrawViewportPass(int pass);       // game.cpp: inspect rendered Mesh LocalToWorld before DrawViewport pass
bool IKWristWatchFrame(int hand, float axisWorld[3], float normalWorld[3]);   // Stage 5.1: solved forearm axis & dorsal normal
void IKSetBelt(void* comp, float size = 0); // a component attached to the hips, placed each frame on the belt (or null); its world size (0 = weapons')
bool IKWeaponHasScope();                    // first person, holding a weapon from ScopeWeapons
float CameraVehicleSteer();                 // vehicle form: right stick (-1..1) that turns it towards the aim
float CameraMoveYawDelta();                // radians to rotate the left stick so movement follows the head
void CameraBaseOffset(float& forward, float& up);   // eye base relative to the pawn (Unreal units)
void CameraApplyPawnCylSizeAll(uintptr_t pawn, float r, float h);
float CameraBaseVerticalShiftUU();                 // combined capsule shrink + stick crouch + landing dip vertical shift (uu)
Vec3f CameraEyeBase(const Vec3f& pawn, float bodyYaw);   // the eye base in the world (body yaw in radians; seated on a turret)
bool CameraVehicleAim();                    // vehicle form: the weapon aims where the head looks
float CameraAimHitMeters();                 // distance to where the game's aim trace hits (0 = unknown)
void IKSetHand(int hand, bool valid, const float pos[3], const float axes[3][3]);   // body frame pose relative to the eye base; axes[k] = X/Y/Z
void IKOnAttach(void* mesh, void* comp);    // weapons.cpp: the game attached comp to mesh (after it did)
bool IKOnDetach(void* mesh, void* comp);    // weapons.cpp: the game detaches comp from mesh (false = keep it attached)
bool IKArmModelHeld(void* mesh, void* comp);   // weapons.cpp: comp is the arm model the mod keeps on the empty right hand
void IKArmModelUpdate(void* pawn, bool allowed);   // weapons.cpp, game thread, each frame: the arm model on the empty right hand

// ---- weapons.cpp: the player's weapons (weapon wheel) and the melee weapon held in a hand ----
struct WeaponList {
    int count = 0;
    int current = -1;            // index of the weapon in hand (-1 = unknown)
    wchar_t name[8][40] = {};
    wchar_t cls[8][48] = {};     // raw UE3 weapon class name for localization-independent icon lookup
    wchar_t held[40] = {};       // the hand weapon in hand, listed or not ("" = none, a grenade, in vehicle form)
};
void WeaponsInstall();
void WeaponsUpdate(void* pawn);             // game thread, once per frame (null = not in first person)
void WeaponsGetList(WeaponList& out);       // any thread
void WeaponsSelect(int index);              // switch to that weapon of the list (presses "next weapon" until it is in hand)
void WeaponsSelectBossBarrage(bool enable);
void WeaponsSelectBossTankMG(bool enable);
void WeaponsSetMeleeHand(int hand);         // -1 = put away, 0 = left, 1 = right hand holds the melee weapon
int WeaponsMeleeHand();                     // the hand asked for (-1 = none)
int WeaponsMeleeHeld();                     // the hand the melee weapon is in right now (-1 = none)
void WeaponsStrike(int hand);               // VR input: a melee attack by that hand starts now (the robot is held in place)
bool WeaponsWantPress(bool melee);          // VR input: the game's next-weapon (false) / melee (true) button is wanted now
bool WeaponsIsMeleeComp(void* comp);        // ik.cpp: that component is the melee weapon kept in a hand
bool WeaponsIsFlipped(void* comp);          // ik.cpp: a punch with the empty left hand moved that component to the left side
bool WeaponsIsAttached(void* mesh, void* comp);
int WeaponsWorldLineCheck(void* hit, void* source, const float* end, const float* start, unsigned flags, const float* extent);
void WeaponsSetVehicleShot(bool valid, const float origin[3], const float dir[3], const float* optTarget = nullptr);   // vehicle weapon hitscan/projectile redirect to right-hand ray
void WeaponsRequestDetonate();              // detonate active sticky grenades (TnWeaponGrenadeLauncherBase)
// ik.cpp: attach/detach through the original engine functions (not seen by the hooks)
void WeaponsAttachOriginal(void* mesh, void* comp, unsigned bone, const float* loc, const int* rot, const float* scale);
void WeaponsDetachOriginal(void* mesh, void* comp);
bool WeaponsOnTurret();                     // the player is on a mounted turret (its gun in hand)
bool WeaponsCarryingTurret();               // carrying a ripped/detached turret away from its mount (disables double-jump/transform)
float WeaponsTurretClearance(const float o[3], const float dir[3]);   // the aim ray's run through the turret
void WeaponsTurretShotStart(const float start[3], const float dir[3]);   // the turret's shots start there (past it)
bool WeaponsTurretLimits(float lim[4], int& basePitch, int& baseYaw);   // how far the turret's gun turns (degrees)
float CameraTurretLift();                   // on a turret: how far the eyes are raised (Unreal units, gliding)
bool CameraTurretSeat(float& yaw, float& pitch, float& seated);   // the gun relative to the room (LOCAL, radians)
void CameraTurretClamp(float& yaw, float& pitch);   // ... an aim so kept within how far the gun turns

// ---- pull.cpp: pickups pulled from a distance with the left hand ----
void PullUpdate(void* pawn);                // game thread, once per frame (null = not in first person)
void PullDebug(int what, void* actor = nullptr);   // 1 = log the pickups, 2 = pull the nearest one (or actor)
bool PullMarkWorld(float centre[3], float& radius);   // the pickup a squeeze would pull: its drawn centre and radius (Unreal units)
void VRSetPullMark(bool on, const float local[3], float radiusM);   // vr.cpp: ring around it (room/local space, metres)
bool MoveActorTo(void* actor, const float pos[3], bool noCheck);   // UWorld::FarMoveActor (collision moves along)
// the world's line check (FastTrace flags 0x2286 = world geometry; | 1 = pawns too); source actor is ignored
bool WorldLineClear(void* source, const float from[3], const float to[3], unsigned flags);

// ---- grenades.cpp ----
void GrenadesUpdate(void* pawn);            // game thread, once per frame (null = not in first person)
void GrenadeGrab(int hand);                 // VR input: a free hand (0 left, 1 right) took one from the pouch
int GrenadeHand();                           // the hand holding one, -1 if none
void GrenadeArm();                          // ... armed it (left trigger)
void GrenadeRelease();                      // ... let go
bool GrenadeHeld();                         // one in the left hand (or on its way)
bool GrenadeWantPress();                    // press the game's grenade button now (once)
bool GrenadeWeaponClass(const wchar_t* cls); // the thrown kinds: TnWeaponFlakGrenades, ...KamikazeMines, ...EmpGrenades
bool GrenadesGetInfo(int& count, wchar_t nameOut[40], bool& isMine, wchar_t clsOut[48] = nullptr);   // live grenade/mine pickup info for wrist dock
unsigned IKMirrorBone(unsigned boneName);   // ik.cpp: the other side's bone name of the player's skeleton (0 = none)

// ---- vr.cpp: stereo frame pairing ----
struct VREyeView {
    int eye;                     // 0 = left, 1 = right
    float px, py, pz;            // eye position in LOCAL space (OpenXR, metres)
    float qx, qy, qz, qw;        // eye orientation (OpenXR)
    float renderFovDeg;          // horizontal FOV the game must render with
    struct Hand {
        bool valid;
        float px, py, pz;        // aim pose in LOCAL space (OpenXR)
        float qx, qy, qz, qw;
    } aim[2], grip[2];           // 0 = left, 1 = right controller (aim = pointing ray, grip = where the hand holds it)
};
void VRBeginTick();                          // game thread: begins the OpenXR frame + input before the tick measures time
bool VRBeginGameFrame(VREyeView& out);      // game thread: picks the eye for this frame
bool VRBeginStereoPair(VREyeView& left, VREyeView& right);   // game thread: both eyes, the frame is drawn twice
void GameSetRightEyeView(const TPOV& pov);  // game.cpp: the view of the second drawing of this frame
bool VRNextStereoEye(int& eye);             // eye of the next stereo frame; false when no stereo views lately
bool VRTwoHanded();                         // the weapon is held with both hands
bool VRForegripSetting(float out[3]);       // vr.cpp: the two-handed zone set in the headset (this weapon's or global); out may be null
void VRFingerCurls(int hand, float out[4]); // empty hand: index, middle, ring, thumb bend (0..1) from the controller
// a mounted turret's aim as its handrails set it (LOCAL: quaternion x,y,z,w, from between the grips); false until set
bool VRTurretAim(float q[4], float p[3]);
bool IKForegrip(float out[3]);              // ik.cpp: held weapon's front grip relative to the right aim pose (OpenXR axes, metres)
bool VRMeleeSwing(float& x, float& z);      // recent melee swing direction (OpenXR horizontal)
DWORD VRAbilityPressedAt();                 // GetTickCount of the last ability (bumper) press
void VRHaptic(int hand, float amplitude, float seconds);
void VRHapticEx(int hand, float amplitude, float seconds, float frequency);
void VRHapticShot(const wchar_t* weaponClass, bool vehicle, bool turret);
void VRHapticHit();
void VRHapticGameRumble(float leftAmp, float rightAmp);
bool GameTimeFrozenForRightEye();           // game.cpp: the right-eye frames do not advance game time
bool VRIsRunning();
bool VRIsRunningOrFake();
bool VRFlatOverlayOpen();
bool VRVehicleBoostSteering();              // non-tank vehicle boost steering active (LT held)
bool VRVehicleLeftSteerActive();            // non-tank vehicle left-controller direction steering active
bool VRRightTriggerHeld();                  // gun hand trigger held (vehicle independent shot aim)
bool VRWristWatchActive();                  // left-wrist dock currently visible (suppresses hand-to-forearm self-collision)
bool VRFloorCalibration(float& standingEyeM, float& stageBiasM);
void VRRequestCubemapFace(int faceIdx, const char* path);   // debug "cubecap": capture 90-deg face bmp
bool CameraCubemapOverride(int& faceIdx);   // true while cubecap forces 90-deg face orientation
void CameraSetCubemapFace(int faceIdx);     // -1 = off, 0..5 = +X,-X,+Y,-Y,+Z,-Z
float VRHudProjectScale();                  // the HUD's projected points spread about the centre by this (LevelView's roll)

// ---- registry.cpp / d3d9modes.cpp ----
void RegistryInstallHooks();
void RegistrySetHideXrImplicitLayers(bool on);   // scoped per-thread bypass for broken 32-bit OpenXR implicit API layers
void D3D9ModesInstall();
void D3D9Flush();                           // the game's D3D9 draws so far reach D3D11 now
bool GameTexturePixels(uintptr_t tex2d, std::vector<uint32_t>& rgba, int& w, int& h);   // read UTexture2D mip 0 on game thread
bool GameTextureWriteRGBA(uintptr_t tex2d, const uint32_t* rgba, int w, int h);        // write straight RGBA back to UTexture2D all mips

// ---- focus.cpp / inputblock.cpp ----
void FocusStart();
bool FocusIsRealForeground();               // true when the real (unhooked) foreground window belongs to this process
void InputBlockInstall();

// ---- hints.cpp ----
void HintsInstall();
// ---- Active VR controller family (OpenXR interaction profile + systemName) ----
enum VRControllerType {
    kCtrlAuto = 0,      // config only: auto-detect from OpenXR
    kCtrlQuest = 1,     // Meta Quest / Oculus Touch
    kCtrlIndex = 2,     // Valve Index (Knuckles)
    kCtrlPSVR2 = 3,     // PlayStation VR2 Sense
    kCtrlPico = 4,      // Pico 4 / Neo 3 / Steam Frame
    kCtrlWMR = 5,       // WMR / HTC Vive trackpad controllers
    kCtrlCount
};
inline const char* VRControllerTypeName(VRControllerType c) {
    switch (c) {
    case kCtrlQuest: return "quest";
    case kCtrlIndex: return "index";
    case kCtrlPSVR2: return "psvr2";
    case kCtrlPico:  return "pico";
    case kCtrlWMR:   return "wmr";
    default:         return "auto";
    }
}
VRControllerType VRDetectedController();    // vr.cpp: auto-detected from OpenXR
VRControllerType VRActiveController();      // vr.cpp: respects debug override & [HUD] ControllerIcons
void VRSetControllerOverride(int ctrl);     // vr.cpp: -1 = clear override, 0 = auto, 1..5 = force
void VRForceControlBanner(int kind);        // vr.cpp: debug force-show BuildControlHintBanner (-1 = normal)

// ---- hints.cpp: VR button prompts ----
int  HintsActiveGestureIcon(DWORD maxAgeMs = 4200);
int  HintsActiveHardwareInput(DWORD maxAgeMs = 4200);
void HintsDebugTest(const char* utf8Text = nullptr);

// ---- sound.cpp: synthesized UI & interaction sounds ----
enum VRSnd {
    kSndReveal = 0, kSndTake, kSndArm, kSndDisarm, kSndBeep,
    kSndThrow, kSndPop, kSndBack, kSndMeleeReady, kSndHover, kSndCount
};
void VRSound(int kind);
long VRSoundPlayedCount();

// ---- gfx.cpp: the game's Scaleform movies (HUD & menu laser mouse) ----
void GfxQueue(const char* line);            // "gfxget [movie:]path" / "gfxset [movie:]path value" / "gfxcall [movie:]method args" / "gfxmovies" / "gfxcursor"
void GfxTick();                             // game thread, each frame
void GfxInstall();                          // the HUD movie drawn in layers + menu view tracking
void GfxNextFrame();                        // called once per presented frame to sequence drawn Scaleform views
void GfxMenuPointer(float uFull, float vFull, bool pressed, float wheelDelta, bool active);
bool GfxMenuPointerHover();
bool GfxOverlayMenuActive();
void GfxLogCursorCheck();
void GfxLogMovies();
void GfxQueueClientTravel(const char* url);
void GfxQueueServerTravel(const char* url);
void GfxQueueDestroyerPreload();
void GfxRefreshIcons();                     // gfx.cpp: force re-patching UI button textures after settings/language change
void GfxIconsCommand(const char* arg);      // gfx.cpp: debug "gfxicons ..."
void NativeUiRefreshLanguage();             // netui.cpp: refresh native Scaleform localization when language changes
void NativeUiSettingsTick();                // netui.cpp: per-frame hook to inject Mod Language in native SettingsMenu
void VRUpdateGameIcons();                   // vr.cpp: game-thread UTexture2D icon sampler for wheel & wrist dock

// ---- d3dtrace.cpp: HUD split ----
// The HUD's draws go into layers of their own: kHudEyes (the game's Canvas and the HUD movie's markers: into each
// eye image), kHudPanel (the floating panel), kHudReticle (the game's crosshair: the VR reticle),
// kHudSubtitles (post-HUD subtitles & subtitle Scaleform movies, composited cleanly without altering kHudPanel).
enum { kHudEyes, kHudPanel, kHudReticle, kHudSubtitles, kHudLayers };
bool HudSplitActive();                      // this frame's HUD is being split off
void HudSetLayer(int layer, bool movie = false);   // where the coming draws go (kHudEyes outside the HUD movie;
                                            // movie: the HUD movie draws, wherever the game sends it)

// ---- game.cpp (movies) ----
void GameInstallMovieHook();
bool GameMoviePlaying();                    // a skippable Bink movie is playing (logos, story FMVs)
bool GameAnyMoviePlaying();                 // any Bink movie is playing (including looping loading screens)
void GameMovieSkip();                       // jump the playing skippable Bink movie to its end
void WindowEarlyInit();
void* GamePlayerController();               // last PlayerController seen in UpdateViewTarget

// ---- engine.cpp: UE3 GNames/GObjects reflection, ProcessEvent, TakeDamage, travel, collision & PhysX RB ----
void EngineScanStart();
bool EngineReady();
bool ReadMem(uintptr_t addr, void* dst, size_t n);
uint32_t ReadU32(uintptr_t addr, bool* ok = nullptr);
uint32_t ObjCount();
uintptr_t ObjAt(uint32_t index);
uint32_t ObjRun(uint32_t first, uint32_t count, uintptr_t* objs, uint16_t* classIds);
bool IsLiveObject(uintptr_t obj);
uintptr_t ClassById(uint16_t id);
uintptr_t ClassByIdFast(uint16_t id);
uintptr_t ObjClass(uintptr_t obj);
uintptr_t ObjArchetype(uintptr_t obj);
uintptr_t ObjOuter(uintptr_t obj);
bool FNameStr(uint32_t fname, char* out, int n);
bool ObjName(uintptr_t obj, char* out, int n);
bool ObjPath(uintptr_t obj, char* out, int n);
bool IsA(uintptr_t obj, uintptr_t cls);
uintptr_t FindObject(const char* pathOrName, uintptr_t cls = 0);
int PropOffset(const char* path, uint32_t* boolMask = nullptr);
int EngineFindPropOnClass(uintptr_t cls, const char* nameSubstr, const char* typeSubstr = nullptr,
                          char* outName = nullptr, int outCap = 0);
void EngineDumpClassProps(uintptr_t cls, const char* filter = nullptr);
uintptr_t EngineFindFunctionOnClass(uintptr_t cls, const char* funcName);
uint16_t EngineFuncParmsSize(uintptr_t func);
int EngineFuncParamOffset(uintptr_t func, const char* paramName, uint32_t* boolMask = nullptr);
bool EngineProcessEvent(uintptr_t obj, uintptr_t func, void* parms);
bool EngineHurtRadius(uintptr_t causer, uintptr_t controller, float baseDamage, float radius,
                      uintptr_t damageTypeClass, float momentum, const float origin[3],
                      uintptr_t ignoredActor, bool fullDamage = true);
bool EngineTakeDamage(uintptr_t targetActor, uintptr_t instigatorCtrl, uintptr_t damageCauser,
                      uintptr_t hitComp, const float hitPos[3], const float momentum[3],
                      float damage, uintptr_t damageTypeClass);
bool EngineSwitchLevel(uintptr_t pc, const char* url);
bool EngineClientTravel(uintptr_t pc, const char* url);
bool EngineServerTravel(uintptr_t pc, const char* url, bool bAbsolute = false, bool bSkipGameNotify = false);
bool EngineConsoleCommand(uintptr_t pc, const char* cmd);
bool EngineCauseEvent(uintptr_t pc, const char* evName);
bool EngineSetCurrentWeapon(uintptr_t invManager, uintptr_t desiredWeapon);
void* EngineRealloc(void* ptr, uint32_t newBytes);
uintptr_t EngineCreateInventory(uintptr_t invManager, uintptr_t itemClass);
bool EngineSetCylinderSize(uintptr_t cylComp, float newRadius, float newHeight);
bool EngineSetPawnCollisionSize(uintptr_t pawn, float newRadius, float newHeight);
bool EngineActorMoveTo(uintptr_t actor, const float pos[3], bool noCheck = false);
float EnginePlaySlotAnim(uintptr_t animNodeSlot, uint32_t animFName, float rate = 1.0f, float blendIn = 0.12f,
                         float blendOut = 0.20f, bool looping = false);
bool EngineStopSlotAnim(uintptr_t animNodeSlot, float blendOut = 0.15f);
uint32_t EngineFindAnimSeqFName(const char* seqObjPathOrSubstr);
uintptr_t EngineFindAnimSlotOnComp(uintptr_t skelComp);
bool EngineTickReverseSlotAnim(uintptr_t skelComp, uint32_t animFName, float normForward01);
uintptr_t EngineRBGetBody(uintptr_t primComp, uint32_t boneName = 0);
bool EngineRBIsDynamic(uintptr_t primComp, uint32_t boneName = 0);
bool EngineRBWake(uintptr_t primComp, uint32_t boneName = 0);
bool EngineRBSetPosition(uintptr_t primComp, const float posUU[3], uint32_t boneName = 0);
bool EngineRBSetRotation(uintptr_t primComp, const float quatXYZW[4], uint32_t boneName = 0);
bool EngineRBSetLinearVelocity(uintptr_t primComp, const float velUU[3], uint32_t boneName = 0);
bool EngineRBSetAngularVelocity(uintptr_t primComp, const float angVelRad[3], uint32_t boneName = 0);
bool EngineRBClampUpwardVel(uintptr_t primComp, const float curVelUU[3], float maxUpZ, float maxAngSpeed = 0.0f);
bool EngineRBApplyLinearImpulse(uintptr_t primComp, const float impMeters[3], uint32_t boneName = 0);
bool EngineRBAddVelDelta(uintptr_t primComp, const float dvUU[3], uint32_t boneName = 0);
bool EngineRBSetGravityFactor(uintptr_t primComp, float factor, uint32_t boneName = 0);
bool EngineCompLocalToWorld(uintptr_t primComp, float outL2W[16]);
bool EngineFindClosestRBBone(uintptr_t primComp, const float posUU[3], uint32_t& outBoneFN,
                             float outPosUU[3], float outQuat[4], char* outName = nullptr, int outNameCap = 0);
int EngineWorldNetMode(uintptr_t actor);
int EngineActorRole(uintptr_t actor);
int EngineActorRemoteRole(uintptr_t actor);
bool EngineIsMultiplayer(uintptr_t actor);
bool EngineIsNetworkClient(uintptr_t actor);
bool EngineIsPvpFreeForAll(uintptr_t actor);
bool EngineReadPawnHealth(uintptr_t pawn, float& outHp, float* outShield = nullptr);
int EnginePawnTeamId(uintptr_t pawn);
uint32_t EnginePawnPlayerNameHash(uintptr_t pawn);
bool EngineDisableNetDownloads();
bool EngineDestroyerLoaded(bool autobot);
bool EnginePreloadDestroyer(bool autobot, bool applyBossBalance);
uintptr_t EngineDestroyerChassis(bool autobot);
void EngineInvalidateObjIndex();
void EngineDumpMeshBones(uintptr_t skelMesh, const char* tag);
uintptr_t EngineFindArticulatedHandDonorMesh(bool autobot);
uintptr_t EngineFindRightArmHandDonorMesh(uintptr_t leftDonorMesh, bool autobot);
bool EngineGameRestartPlayer(uintptr_t gameInfo, uintptr_t pc);
bool EngineGameEndGame(uintptr_t gameInfo, uintptr_t winnerPri, const char* reason);
bool EngineFStringSet(void* fstrAddr, const wchar_t* text);
bool EngineFindBoneWorldPos(uintptr_t pawn, const char* boneSubstr, float outPos[3]);

struct SavedActorCollision {
    uintptr_t actor = 0;
    bool saved = false;
    uint32_t origActorBlock = 0;
    uint32_t origActorBlockRB = 0;
    int compCount = 0;
    struct CompState {
        uintptr_t comp = 0;
        uint32_t origCompBlock = 0;
        uint32_t origCompNonZero = 0;
        uint32_t origRBChans = 0;
    } comps[12];
};
bool EngineSuppressActorPawnCollision(uintptr_t actor, uintptr_t pawn, SavedActorCollision& outSaved);
void EngineRestoreActorPawnCollision(SavedActorCollision& saved);
uintptr_t EngineSpawnActor(uintptr_t cls, const float loc[3], const int rot[3], uintptr_t instigator = 0, bool noCollisionFail = true);
uintptr_t EngineSpawnArmorDebris(const float pos[3], const float vel[3], int plateIdx, bool autobot);
bool      EngineRBLevelOrientation(uintptr_t primComp, float yawRad, float maxTiltRad);
uintptr_t EngineFindShockwaveParticleSystem();
uintptr_t EngineFindExplosionParticleSystem();
uintptr_t EngineFindProjectileTrailParticleSystem();
uintptr_t EngineFindMuzzleFlashParticleSystem();
bool      EngineSpawnEmitterAtLocation(uintptr_t worldInfo, uintptr_t particleSys, const float loc[3], const int rot[3], float scale = 1.0f, uintptr_t* outActor = nullptr, float lifeSpan = 4.0f);
bool      EngineApplySkeletalMeshKit(uintptr_t skelComp, uintptr_t skelMesh, uintptr_t physAsset, uintptr_t animTree, uintptr_t animSet0);

struct DestroyerArmorMeshInfo {
    uintptr_t staticMesh = 0;
    uintptr_t skelMesh = 0;
    uintptr_t mat0 = 0;
    char socketName[64] = "";
    char boneName[64] = "";
    uint32_t boneFName = 0;
    float sockLoc[3] = {};
    int   sockRot[3] = {};
    float sockScale[3] = { 1.0f, 1.0f, 1.0f };
    float pieceLoc[3] = {};
    int   pieceRot[3] = {};
    float facLoc[3] = {};
    int   facRot[3] = {};
    float compLoc[3] = {};
    int   compRot[3] = {};
    float compScale = 1.0f;
    float compScale3D[3] = { 1.0f, 1.0f, 1.0f };
    int group = 0;      // 0=ChestArmor1, 1=ChestArmor2, 2=BackArmor, 3=TankFuelCell
    int pieceIdx = 0;
    char pieceName[64] = "";
    char meshName[96] = "";
};
int  EngineQueryDestroyerArmorAssets(bool autobot, DestroyerArmorMeshInfo* out, int maxOut);
int  EngineFindBoneIndexOnSkel(uintptr_t skelMesh, const char* boneNameOrSub);
bool EngineAttachCompToSkelBone(uintptr_t skelMeshComp, uintptr_t childComp, const char* boneNameOrSub,
                                uint32_t exactBoneFN, const float loc[3], const int rot[3], const float scale[3]);
void EngineDetachCompFromSkel(uintptr_t skelMeshComp, uintptr_t childComp);

bool WorldWallHit(uintptr_t source, const float a[3], const float b[3], float* t, uintptr_t* actor = nullptr);
bool WorldWallSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                    float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor = nullptr);
bool WorldHandSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                    float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor = nullptr);
bool WorldFloorSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                     float hitPos[3], float hitNormal[3], float* hitTime = nullptr, uintptr_t* actor = nullptr);

// ---- vr.cpp Stage 3 locomotion & crouch inputs ----
float VRCrouchStickAxis();
float VRBonelabSprint01();
bool  VRCombatSlow();
bool  VRClimbGripHeld(int hand);
void  VRGetLeftStick(float& x, float& y);
bool  VRIsSprinting();
bool  VRAnyGripHeld(int hand);
void  VRDebugRecoil(float mul);

// ---- debug.cpp ----
void DebugStart();
bool DebugGetPad(XINPUT_GAMEPAD& out);
void DebugTick();                       // game thread, once per frame (queued engine/script commands)
void CrashTraceStart();                 // always: exceptions and the process's exit logged (the engine quits silently)
void SteamCopyStart();                  // the Steam version started from BinariesVR: Steam's environment, a startup watch
void LogMemory(const char* when);       // the 32-bit address space: in use, largest free block

// Lightweight QPC per-phase frame-time profiler (zero cost when inactive; toggled via debug `perflog <sec> [csv]`)
enum PerfPhase {
    kPerfView = 0, kPerfWeapons, kPerfPullGren, kPerfUi, kPerfGfx,
    kPerfBody, kPerfEye0, kPerfEye1, kPerfXrWait, kPerfXrEnd, kPerfCount
};
extern volatile long g_perfActive;
void PerfBegin(float seconds, const char* csvPath = nullptr);
void PerfAddUs(PerfPhase phase, double us);
void PerfEndFrame();
inline LARGE_INTEGER PerfNow() { LARGE_INTEGER t = {}; if (g_perfActive) QueryPerformanceCounter(&t); return t; }
inline void PerfAddSince(PerfPhase p, LARGE_INTEGER t0) {
    if (!g_perfActive || !t0.QuadPart) return;
    LARGE_INTEGER t1, fq;
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&fq);
    if (fq.QuadPart) PerfAddUs(p, (t1.QuadPart - t0.QuadPart) * 1e6 / (double)fq.QuadPart);
}
struct PerfScope {
    PerfPhase phase;
    LARGE_INTEGER t0;
    bool on;
    explicit PerfScope(PerfPhase p) : phase(p), on(g_perfActive != 0) {
        if (on) QueryPerformanceCounter(&t0);
    }
    ~PerfScope() {
        if (!on) return;
        LARGE_INTEGER t1, fq;
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&fq);
        if (fq.QuadPart) PerfAddUs(phase, (t1.QuadPart - t0.QuadPart) * 1e6 / (double)fq.QuadPart);
    }
};

// ---- vr.cpp ----
constexpr int kVRMenuNetTab = -1;       // Third-party ONLINE tab removed; multiplayer lives only in native WFC UI
void VRStart();   // installs present hooks from a worker thread
void VRRenderSizeStart();   // (DllMain) the render size from the last headset's (twfcvr_headset.txt)
void VRDebugMenu(const char* cmd);   // debug "vrmenu open|close|tab <n>"
void VRDebugNetView(int subView);    // debug: open VR menu directly on ONLINE tab sub-view (0=servers, 1=host, 2=myserver)
void VRDebugWrist(const char* arg);  // debug "wristtest <on|off|tap0|tap1>"
void VRDebugCutsceneMode(int mode);  // debug "cutscenemode <0|1|2>"

// Latest VR controller state mapped to an Xbox pad (written by the VR thread, read by XInput proxy).
struct VRPadState {
    bool active = false;
    XINPUT_GAMEPAD pad = {};
};
void VRGetPad(VRPadState& out);

