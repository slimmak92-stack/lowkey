// main.cpp - DualPass + HBAO+ AO + SMAA, GTA SA 1.0 US. Hot-path optimised build.
// Based on SkyGfx 4.2b by aap. ASI, raw game addresses (no plugin-sdk globals needed for the hot path).
//
// OPTIMISATION NOTES (what changed vs. the straightforward version, and why)
//  [MEM]  Zero heap use at runtime: config is one static POD, no new/malloc/std::string anywhere in
//         the render hooks. All per-frame state is static or on the stack.
//  [CALL] RwRenderStateSet/Get used to re-read RwGlobals (0xC97B24) and the device vtable on EVERY call
//         (~10 calls per dual-pass atomic, hundreds of atomics per frame). The two function pointers are
//         now resolved ONCE on the first rendered frame and called directly -> removes 2 dependent loads
//         per state change.
//  [BRANCH] Per-category flags are folded into one bitmask (cfg.mask) after load, and the pipeline
//         pointers are compared in the order of frequency. Disabled categories cost one AND + branch.
//  [STATE] The zwrite Get() is only issued for pipelines that need it (default / car / building);
//         skin pipe (peds) and grass skip it. The alpha-test state is saved/restored around the two
//         passes only (2 Get + 4 Set), nothing else is touched.
//  [INLINE] Every helper in the render path is __forceinline; the two callbacks are the only call
//         boundaries the game sees.
//  [ONCE]  The colour-filter hook is installed once on the first frame (after all other ASIs loaded),
//         with a single predictable-not-taken branch afterwards. Config is read once in DllMain.
//  [THROTTLE] Hotkey polling (GetAsyncKeyState is a syscall-ish call) runs every 8th frame instead of
//         every frame; no per-frame work happens when AO/SMAA are disabled in the ini.
//  [NOTE] CPed/CVehicle loops, distance checks and squared-distance math are not applicable here:
//         this plugin only hooks render callbacks and never iterates entities, so there is nothing
//         to cull or throttle spatially. The 'skip when paused' rule is deliberately NOT applied to
//         AO/SMAA: skipping them in the pause menu would make the frame flicker between processed and
//         unprocessed images.

#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <rwcore.h>
#include <rwplcore.h>
#include <rpworld.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "MemoryMgr.h"
#include "ssao.h"
#include "post.h"
#include "menu.h"

#define DP_INLINE __forceinline
#define DP_LIKELY(x)   (x)
#define DP_UNLIKELY(x) (x)

// alpha test render states / functions (RW 3.6 numbering)
#define rwRENDERSTATEALPHATESTFUNCTION     ((RwRenderState)29)
#define rwRENDERSTATEALPHATESTFUNCTIONREF  ((RwRenderState)30)
#define rwALPHATESTFUNCTIONLESS            2
#define rwALPHATESTFUNCTIONGREATEREQUAL    7

// [CALL] device state functions, resolved once (RwGlobals* at 0xC97B24; fpRenderStateSet = +0x20, Get = +0x24)
typedef RwBool (*DPStateFn)(int state, void *value);
static DPStateFn gSetState, gGetState;
#define SETRS(s, v) gSetState((int)(s), (void*)(uintptr_t)(v))
#define GETRS(s, p) gGetState((int)(s), (void*)(p))

// ---------- game addresses (SA 1.0 US) ----------
static int &defaultPipeIdx = *(int*)0xC9BC60;
static RxPipeline *&skinPipe   = *(RxPipeline**)0xC978C4;
static RxPipeline *&carPipe    = *(RxPipeline**)0xC02D24;   // CCustomCarEnvMapPipeline::ObjPipeline
static RxPipeline *&bldgPipe   = *(RxPipeline**)0xC02C68;   // CCustomBuildingPipeline::ObjPipeline
static RxPipeline *&bldgDNPipe = *(RxPipeline**)0xC02C1C;   // CCustomBuildingDNPipeline::ObjPipeline
static RpAtomic *(*plantTab0)[4] = (RpAtomic *(*)[4])0xC039F0;
static RpAtomic *(*plantTab1)[4] = (RpAtomic *(*)[4])0xC03A00;

WRAPPER RxPipeline *RxPipelineExecute(RxPipeline *pipeline, void *data, RwBool heapReset) { EAXJMP(0x805710); }

// ---------- config: one static POD, read once ----------
enum { M_DEF = 1, M_VEH = 2, M_PED = 4, M_GRASS = 8, M_BLDG = 16 };
static struct {
	int global, def, vehicle, ped, grass, building;
	int zwriteThreshold;
	int hooks;                                   // [DualPass] hooks: -1 auto, 1 force our dual-pass hooks, 0 never
	unsigned mask;                               // [BRANCH] folded category flags
	int ssao; SSAOConfig ssaoCfg;
	PostConfig postCfg;
	int menu;                                    // [Menu] enabled
	MenuConfig menuCfg;
} cfg;

static char gIniPath[MAX_PATH];

static int
readInt(const char *section, const char *key, int def, const char *path)
{
	char buf[32];
	GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), path);
	if(buf[0] == '\0') return def;
	return atoi(buf);
}

static void
readConfig(HINSTANCE hInst)
{
	char path[MAX_PATH];
	GetModuleFileNameA(hInst, path, MAX_PATH);
	char *dot = strrchr(path, '.');
	if(dot) strcpy(dot, ".ini"); else strcat(path, ".ini");
	strcpy(gIniPath, path);

	// -1 = "not set, use global"
	cfg.global  = readInt("DualPass", "dualPass", 1, path);
	cfg.def     = readInt("DualPass", "dualPassDefault", -1, path);
	cfg.vehicle = readInt("DualPass", "dualPassVehicle", -1, path);
	cfg.ped     = readInt("DualPass", "dualPassPed", -1, path);
	cfg.grass   = readInt("DualPass", "dualPassGrass", -1, path);
	cfg.building = readInt("DualPass", "dualPassBuilding", -1, path);
	cfg.zwriteThreshold = readInt("DualPass", "zwriteThreshold", 128, path);
	cfg.hooks = readInt("DualPass", "hooks", -1, path);
	cfg.ssao          = readInt("AO", "ssao", 0, path);
	cfg.ssaoCfg.quality     = readInt("AO", "quality", 1, path);
	if(cfg.ssaoCfg.quality < 0) cfg.ssaoCfg.quality = 0;
	if(cfg.ssaoCfg.quality > 2) cfg.ssaoCfg.quality = 2;
	cfg.ssaoCfg.radius      = readInt("AO", "radius", 15, path) / 10.0f;
	cfg.ssaoCfg.intensity   = readInt("AO", "intensity", 100, path) / 100.0f;
	cfg.ssaoCfg.power       = readInt("AO", "power", 200, path) / 100.0f;
	cfg.ssaoCfg.bias        = readInt("AO", "bias", 20, path) / 100.0f;
	cfg.ssaoCfg.smallScale  = readInt("AO", "smallScale", 100, path) / 100.0f;
	cfg.ssaoCfg.largeScale  = readInt("AO", "largeScale", 100, path) / 100.0f;
	cfg.ssaoCfg.blurSharpness = readInt("AO", "blurSharpness", 16, path) * 1.0f;
	cfg.ssaoCfg.normalPower   = readInt("AO", "normalPower", 8, path) * 1.0f;
	if(cfg.ssaoCfg.normalPower < 1.0f)  cfg.ssaoCfg.normalPower = 1.0f;
	if(cfg.ssaoCfg.normalPower > 32.0f) cfg.ssaoCfg.normalPower = 32.0f;
	if(cfg.ssaoCfg.power < 1.0f) cfg.ssaoCfg.power = 1.0f;
	if(cfg.ssaoCfg.power > 4.0f) cfg.ssaoCfg.power = 4.0f;
	if(cfg.ssaoCfg.bias  < 0.0f) cfg.ssaoCfg.bias  = 0.0f;
	if(cfg.ssaoCfg.bias  > 0.5f) cfg.ssaoCfg.bias  = 0.5f;
	if(cfg.ssaoCfg.smallScale < 0.0f) cfg.ssaoCfg.smallScale = 0.0f;
	if(cfg.ssaoCfg.smallScale > 2.0f) cfg.ssaoCfg.smallScale = 2.0f;
	if(cfg.ssaoCfg.largeScale < 0.0f) cfg.ssaoCfg.largeScale = 0.0f;
	if(cfg.ssaoCfg.largeScale > 2.0f) cfg.ssaoCfg.largeScale = 2.0f;
	if(cfg.ssaoCfg.blurSharpness < 0.0f)  cfg.ssaoCfg.blurSharpness = 0.0f;
	if(cfg.ssaoCfg.blurSharpness > 16.0f) cfg.ssaoCfg.blurSharpness = 16.0f;
	cfg.ssaoCfg.fadeDist    = (float)readInt("AO", "fadeDistance", 60, path);
	cfg.ssaoCfg.maxRadiusPx = readInt("AO", "maxRadiusPx", 48, path);
	cfg.ssaoCfg.minFps      = (float)readInt("AO", "minFps", 45, path);
	cfg.ssaoCfg.toggleKey   = readInt("AO", "toggleKey", 120, path);   // 120 = F9
	cfg.ssaoCfg.debugView   = readInt("AO", "debugView", 0, path);
	cfg.postCfg.smaa        = readInt("Post", "smaa", 0, path);
	cfg.postCfg.sharpen     = readInt("Post", "sharpen", 0, path);
	cfg.postCfg.sharpness   = readInt("Post", "sharpness", 50, path) / 100.0f;
	if(cfg.postCfg.sharpness < 0.0f) cfg.postCfg.sharpness = 0.0f;
	if(cfg.postCfg.sharpness > 1.0f) cfg.postCfg.sharpness = 1.0f;
	cfg.postCfg.toggleKey   = readInt("Post", "toggleKey", 121, path);                 // 121 = F10
	cfg.ssaoCfg.aoFloor     = readInt("AO", "aoFloor", 15, path) / 100.0f;              // percent
	cfg.ssaoCfg.fadeBand    = readInt("AO", "fadeBand", 55, path) / 100.0f;             // percent of fadeDistance
	cfg.ssaoCfg.compDepthRel = readInt("AO", "compDepth", 9, path) / 10000.0f;          // 1/10000 units (9 = 0.0009)
	if(cfg.ssaoCfg.aoFloor < 0.0f) cfg.ssaoCfg.aoFloor = 0.0f;
	if(cfg.ssaoCfg.aoFloor > 1.0f) cfg.ssaoCfg.aoFloor = 1.0f;
	if(cfg.ssaoCfg.fadeBand < 0.05f) cfg.ssaoCfg.fadeBand = 0.05f;
	if(cfg.ssaoCfg.fadeBand > 1.0f)  cfg.ssaoCfg.fadeBand = 1.0f;
	if(cfg.ssaoCfg.compDepthRel < 0.0001f) cfg.ssaoCfg.compDepthRel = 0.0001f;
	if(cfg.ssaoCfg.compDepthRel > 0.01f)   cfg.ssaoCfg.compDepthRel = 0.01f;
	cfg.ssaoCfg.interval    = readInt("AO", "updateInterval", 1, path);
	if(cfg.ssaoCfg.interval < 0) cfg.ssaoCfg.interval = 0;
	if(cfg.ssaoCfg.interval > 4) cfg.ssaoCfg.interval = 4;
	if(cfg.def < 0)     cfg.def = cfg.global;
	if(cfg.vehicle < 0) cfg.vehicle = cfg.global;
	if(cfg.ped < 0)     cfg.ped = cfg.global;
	if(cfg.grass < 0)   cfg.grass = cfg.global;
	if(cfg.building < 0) cfg.building = cfg.global;
	cfg.menu                = readInt("Menu", "menu", 1, path);
	cfg.menuCfg.toggleKey   = readInt("Menu", "toggleKey", 45, path);                  // 45 = Insert
	cfg.menuCfg.pauseGame   = readInt("Menu", "pauseGame", 1, path);
	cfg.menuCfg.scale       = readInt("Menu", "uiScale", 0, path) / 100.0f;            // 0 = auto from the resolution
	if(cfg.zwriteThreshold < 0) cfg.zwriteThreshold = 0;
	if(cfg.zwriteThreshold > 255) cfg.zwriteThreshold = 255;
}


// ---------- dual pass core ----------
// Pass 1: alpha >= threshold, z-write ON.  Pass 2: alpha < threshold, z-write OFF (no depth holes).
static DP_INLINE RxPipeline*
executeDual(RxPipeline *pipe, RpAtomic *atomic)
{
	int alphatest, alpharef;
	GETRS(rwRENDERSTATEALPHATESTFUNCTION, &alphatest);
	GETRS(rwRENDERSTATEALPHATESTFUNCTIONREF, &alpharef);
	SETRS(rwRENDERSTATEALPHATESTFUNCTIONREF, cfg.zwriteThreshold);
	SETRS(rwRENDERSTATEALPHATESTFUNCTION, rwALPHATESTFUNCTIONGREATEREQUAL);
	RxPipelineExecute(pipe, atomic, 1);
	SETRS(rwRENDERSTATEZWRITEENABLE, FALSE);
	SETRS(rwRENDERSTATEALPHATESTFUNCTION, rwALPHATESTFUNCTIONLESS);
	pipe = RxPipelineExecute(pipe, atomic, 1);
	SETRS(rwRENDERSTATEZWRITEENABLE, TRUE);
	SETRS(rwRENDERSTATEALPHATESTFUNCTION, alphatest);
	SETRS(rwRENDERSTATEALPHATESTFUNCTIONREF, alpharef);
	return pipe;
}

static DP_INLINE int
zwriteOn(void)
{
	int z = 0;
	GETRS(rwRENDERSTATEZWRITEENABLE, &z);
	return z;
}

static void
applyMask(void)                                  // called by the menu after it changed the dual-pass flags
{
	cfg.mask = (cfg.def ? M_DEF : 0) | (cfg.vehicle ? M_VEH : 0) | (cfg.ped ? M_PED : 0) |
	           (cfg.grass ? M_GRASS : 0) | (cfg.building ? M_BLDG : 0);
}

typedef void (__cdecl *DPColourFilterFn)(unsigned c1, unsigned c2);
static DPColourFilterFn oColourFilter = (DPColourFilterFn)0x703650;
static void __cdecl myColourFilter(unsigned c1, unsigned c2);

// first rendered frame = every other ASI is loaded; hook the filter now so we chain behind them
static void
firstFrameInit(void)
{
	DWORD g = *(DWORD*)0xC97B24;
	gSetState = (DPStateFn)*(DWORD*)(g + 0x20);
	gGetState = (DPStateFn)*(DWORD*)(g + 0x24);
	if(cfg.menu){
		MenuContext mc;
		mc.ssaoEnabled = &cfg.ssao;
		mc.ao = &cfg.ssaoCfg;
		mc.post = &cfg.postCfg;
		mc.dpDefault = &cfg.def; mc.dpVehicle = &cfg.vehicle; mc.dpPed = &cfg.ped;
		mc.dpGrass = &cfg.grass; mc.dpBuilding = &cfg.building;
		mc.zwriteThreshold = &cfg.zwriteThreshold;
		mc.dpChanged = applyMask;
		mc.iniPath = gIniPath;
		mc.cfg = &cfg.menuCfg;
		Menu_Init(&mc);
	}
}

// Replaces the game's AtomicDefaultRenderCallBack (default objects, peds, vehicles, map objects)
static RpAtomic*
myDefaultCallback(RpAtomic *atomic)
{
	if(DP_UNLIKELY(gSetState == NULL)) firstFrameInit();
	if(DP_UNLIKELY(atomic == NULL)) return NULL;      // invalid pointer: bail before touching it

	RxPipeline *pipe = atomic->pipeline;
	const unsigned mask = cfg.mask;
	int dodual = 0;

	if(pipe == NULL){
		pipe = *(RxPipeline**)(*(DWORD*)0xC97B24 + 0x3C + defaultPipeIdx);
		dodual = (mask & M_DEF) && zwriteOn();
	}else if(pipe == skinPipe){
		dodual = (mask & M_PED) != 0;                 // [STATE] peds: no zwrite query
	}else if(pipe == carPipe){
		dodual = (mask & M_VEH) && zwriteOn();
	}else if(pipe == bldgPipe || pipe == bldgDNPipe){
		dodual = (mask & M_BLDG) && zwriteOn();
	}

	pipe = dodual ? executeDual(pipe, atomic) : RxPipelineExecute(pipe, atomic, 1);
	return pipe ? atomic : NULL;
}

// grass (plant atomics): always rendered dual-pass when enabled, z-write forced on
static RpAtomic*
grassRenderCallback(RpAtomic *atomic)
{
	if(DP_UNLIKELY(atomic == NULL)) return NULL;
	RxPipeline *pipe = atomic->pipeline;
	if(pipe == NULL)
		pipe = *(RxPipeline**)(*(DWORD*)0xC97B24 + 0x3C + defaultPipeIdx);

	if(cfg.mask & M_GRASS){
		SETRS(rwRENDERSTATEZWRITEENABLE, TRUE);
		pipe = executeDual(pipe, atomic);
	}else
		pipe = RxPipelineExecute(pipe, atomic, 1);
	return pipe ? atomic : NULL;
}

static char
CPlantMgr_Initialise_hook(void)
{
	char (*oldfunc)(void) = (char (*)(void))0x5DD910;
	char ret = oldfunc();
	for(int i = 0; i < 4; i++){
		(*plantTab0)[i]->renderCallBack = grassRenderCallback;
		(*plantTab1)[i]->renderCallBack = grassRenderCallback;
	}
	return ret;
}

// once per frame, after the game's colour filter: AO, then SMAA, both before the HUD
static void __cdecl
myColourFilter(unsigned c1, unsigned c2)
{
	oColourFilter(c1, c2);                          // previous filter (game's own + any colour mod)

	RwCamera *cam = *(RwCamera**)0xC1703C;
	if(DP_UNLIKELY(cam == NULL)) return;

	if(DP_UNLIKELY(gSetState == NULL)) firstFrameInit();   // does not depend on the dual-pass callback (SkyGfx may own it)
	if(cfg.menu) Menu_Frame();                      // installs the EndScene hook once the device exists

	// AFTER the colour filter so the AO is not tinted by it
	if(cfg.ssao)
		SSAO_Apply(cam->nearPlane, cam->farPlane, cam->viewWindow.x, cam->viewWindow.y, &cfg.ssaoCfg);
	if(cfg.postCfg.smaa || cfg.postCfg.sharpen)
		Post_Apply(&cfg.postCfg);
}

static HINSTANCE gSelf;

static void
ilog(const char *fmt, ...)                          // dualpass_init.log in the GTA folder
{
	static bool first = true;
	FILE *f = fopen("dualpass_init.log", first ? "w" : "a");
	first = false;
	if(!f) return;
	va_list a; va_start(a, fmt); vfprintf(f, fmt, a); va_end(a);
	fputc('\n', f); fclose(f);
}

static RpAtomic *myDefaultCallback(RpAtomic *atomic);

// true when SkyGfx (or anything else) already owns the dual-pass hook
static bool
otherDualPassPresent(void)
{
	bool byName = false;
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
	if(snap != INVALID_HANDLE_VALUE){
		MODULEENTRY32 me; me.dwSize = sizeof(me);
		if(Module32First(snap, &me)) do{
			if(me.hModule == gSelf) continue;
			char low[MAX_MODULE_NAME32 + 1];
			int i = 0;
			for(; me.szModule[i] && i < MAX_MODULE_NAME32; i++){
				char c = me.szModule[i];
				low[i] = (c >= 'A' && c <= 'Z') ? c + 32 : c;
			}
			low[i] = 0;
			if(strstr(low, "skygfx")){ byName = true; ilog("found module %s", me.szModule); }
		}while(Module32Next(snap, &me));
		CloseHandle(snap);
	}
	bool patched = *(BYTE*)0x7491C0 == 0xE9 && PTRFROMCALL(0x7491C0) != (uint32_t)myDefaultCallback;
	if(patched) ilog("0x7491C0 already patched by another plugin");
	return byName || patched;
}

// Runs once at the start of WinMain, after EVERY .asi has loaded and done its DllMain patches.
static void
delayedInit(void)
{
	static bool done;
	if(done) return;
	done = true;

	bool other = otherDualPassPresent();
	bool ours = cfg.hooks > 0 || (cfg.hooks < 0 && !other);
	ilog("other dual-pass plugin: %d, hooks setting: %d -> our dual-pass hooks %s", (int)other, cfg.hooks, ours ? "ON" : "OFF (SkyGfx handles dual pass)");
	if(ours){
		InjectHook(0x7491C0, myDefaultCallback, PATCH_JUMP);   // default atomics, peds, vehicles, map objects
		InjectHook(0x5BF8EA, CPlantMgr_Initialise_hook);       // grass
	}

	// AO / SMAA / menu ride on the colour filter call. Installed HERE, not from the dual-pass callback,
	// so it works whether or not SkyGfx replaced that callback. Chains to whatever is there now (SkyGfx's).
	if(cfg.menu || cfg.ssao || cfg.postCfg.smaa || cfg.postCfg.sharpen){
		uint32_t prev = PTRFROMCALL(0x704D1E);
		if(prev != (uint32_t)myColourFilter){
			oColourFilter = (DPColourFilterFn)prev;
			InjectHook(0x704D1E, myColourFilter);
		}
		ilog("colour filter hooked, chained to %08X", (unsigned)prev);
	}
}

// WinMain calls this once; SkyGfx wraps the same call, so we chain exactly like it does
static BOOL (*oIsAlreadyRunning)(void);
static BOOL
myIsAlreadyRunning(void)
{
	BOOL r = oIsAlreadyRunning();
	if(!r) delayedInit();
	return r;
}

BOOL WINAPI
DllMain(HINSTANCE hInst, DWORD reason, LPVOID)
{
	if(reason == DLL_PROCESS_ATTACH){
		// same exe-version check SkyGfx uses (SA 1.0 US only)
		if(*(DWORD*)DynBaseAddress(0x82457C) != 0x94BF &&
		   *(DWORD*)DynBaseAddress(0x8245BC) == 0x94BF)
			return FALSE;

		DisableThreadLibraryCalls(hInst);           // no per-thread DllMain callbacks
		readConfig(hInst);
		applyMask();

		gSelf = hInst;
		oIsAlreadyRunning = (BOOL(*)(void))PTRFROMCALL(0x74872D);
		InjectHook(0x74872D, myIsAlreadyRunning);              // everything else is installed in delayedInit()
	}
	return TRUE;
}
