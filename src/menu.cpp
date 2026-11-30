// menu.cpp - in-game settings menu for DualPass / HBAO+ / SMAA / sharpen (Dear ImGui, D3D9 + Win32 backends).
//
//  * Open / close with [Menu] toggleKey (default Insert). While open the game is paused (pauseGame = 1), so
//    the mouse does not turn the camera and you can tune against a frozen frame.
//  * Everything edits the live config, so changes show immediately. "Save to ini" writes them back.
//  * Drawn from a Present hook (one call per frame, outside the game's BeginScene/EndScene), straight onto
//    the backbuffer, so it is never part of the AO / SMAA input.
//  * Needs the Dear ImGui sources in src\imgui\ (see readme.md). Without them this file compiles to stubs.

#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <d3d9.h>
#include "MemoryMgr.h"
#include "menu.h"

#if defined(__has_include)
#  if __has_include("imgui.h") && __has_include("imgui_impl_dx9.h") && __has_include("imgui_impl_win32.h")
#    define DP_MENU 1
#    include "imgui.h"
#    include "imgui_impl_dx9.h"
#    include "imgui_impl_win32.h"
#  endif
#endif

static void LOG(const char *fmt, ...)
{
	FILE *f = fopen("dualpass_menu.log", "a");
	if(!f) return;
	va_list ap; va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

#ifndef DP_MENU
// ---------------------------------------------------------------------------------------------------
// No Dear ImGui in src\imgui\: the mod builds and runs, there is just no menu.
void Menu_Init(const MenuContext *) { LOG("menu not compiled in: copy Dear ImGui into src\\imgui\\ (see readme.md)"); }
void Menu_Frame(void) {}

#else
// ---------------------------------------------------------------------------------------------------
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// _RwD3DDevice in SA 1.0 US
static IDirect3DDevice9 *&gDev = *(IDirect3DDevice9**)0xC97C28;

// CTimer pause flag byte (SA 1.0 US). Setting it freezes the game logic, which also stops the mouse from
// turning the camera. The previous value is put back when the menu closes. Turn off with [Menu] pauseGame = 0.
static volatile uint8_t &gPauseFlag = *(volatile uint8_t*)0xB7CB49;

static MenuContext gC;
static bool gHaveCtx, gHooked, gFailed, gImInit, gOpen, gKeyWasDown, gPausedByUs;
static uint8_t gPrevPause;
static HWND gWnd;
static WNDPROC gOldProc;
static float gScale = 1.0f;

// The game re-centres the OS cursor every frame, so GetCursorPos is useless while the menu is open.
// Instead the menu reads RAW mouse input (WM_INPUT) and keeps its own cursor position.
static float gMX, gMY, gWheel;
static bool  gBtn[3];

// what the config looked like at start / at the last save, for "Revert"
static SSAOConfig gSnapAO;
static PostConfig gSnapPost;
static int gSnapSsao, gSnapDP[6];

static char  gStatus[96];
static double gStatusUntil;

typedef HRESULT (WINAPI *Present_t)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
typedef HRESULT (WINAPI *Reset_t)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
static Present_t oPresent;
static Reset_t   oReset;

// ---------- snapshot / revert ----------
static void takeSnapshot(void)
{
	gSnapAO = *gC.ao; gSnapPost = *gC.post; gSnapSsao = *gC.ssaoEnabled;
	gSnapDP[0] = *gC.dpDefault; gSnapDP[1] = *gC.dpVehicle; gSnapDP[2] = *gC.dpPed;
	gSnapDP[3] = *gC.dpGrass;   gSnapDP[4] = *gC.dpBuilding; gSnapDP[5] = *gC.zwriteThreshold;
}

static void revert(void)
{
	*gC.ao = gSnapAO; *gC.post = gSnapPost; *gC.ssaoEnabled = gSnapSsao;
	*gC.dpDefault = gSnapDP[0]; *gC.dpVehicle = gSnapDP[1]; *gC.dpPed = gSnapDP[2];
	*gC.dpGrass = gSnapDP[3];   *gC.dpBuilding = gSnapDP[4]; *gC.zwriteThreshold = gSnapDP[5];
	gC.dpChanged();
}

static void nvidiaDefaults(void)                // NVIDIA's own HBAO+ defaults (quality / range / fps settings untouched)
{
	SSAOConfig &a = *gC.ao;
	a.radius = 1.0f; a.intensity = 1.0f; a.power = 2.0f; a.bias = 0.1f;
	a.smallScale = 1.0f; a.largeScale = 1.0f; a.blurSharpness = 16.0f; a.normalPower = 8.0f;
	a.aoFloor = 0.0f; a.fadeBand = 0.35f; a.compDepthRel = 0.0004f;
}

// ---------- save to ini ----------
static bool gSaveOk;
static void wI(const char *sec, const char *key, int v)
{
	char b[32]; sprintf(b, "%d", v);
	if(!WritePrivateProfileStringA(sec, key, b, gC.iniPath)) gSaveOk = false;
}
static int rnd(float v) { return (int)floorf(v + 0.5f); }

static void saveIni(void)
{
	char bak[MAX_PATH + 8];                     // keep the original once (fails silently if a .bak already exists)
	_snprintf(bak, sizeof(bak), "%s.bak", gC.iniPath); bak[sizeof(bak) - 1] = 0;
	CopyFileA(gC.iniPath, bak, TRUE);

	gSaveOk = true;
	const SSAOConfig &a = *gC.ao;
	wI("AO", "ssao", *gC.ssaoEnabled);
	wI("AO", "quality", a.quality);
	wI("AO", "radius", rnd(a.radius * 10.0f));
	wI("AO", "intensity", rnd(a.intensity * 100.0f));
	wI("AO", "power", rnd(a.power * 100.0f));
	wI("AO", "bias", rnd(a.bias * 100.0f));
	wI("AO", "smallScale", rnd(a.smallScale * 100.0f));
	wI("AO", "largeScale", rnd(a.largeScale * 100.0f));
	wI("AO", "blurSharpness", rnd(a.blurSharpness));
	wI("AO", "normalPower", rnd(a.normalPower));
	wI("AO", "fadeDistance", rnd(a.fadeDist));
	wI("AO", "maxRadiusPx", a.maxRadiusPx);
	wI("AO", "updateInterval", a.interval);
	wI("AO", "minFps", rnd(a.minFps));
	wI("AO", "aoFloor", rnd(a.aoFloor * 100.0f));
	wI("AO", "fadeBand", rnd(a.fadeBand * 100.0f));
	wI("AO", "compDepth", rnd(a.compDepthRel * 10000.0f));

	wI("Post", "smaa", gC.post->smaa);
	wI("Post", "sharpen", gC.post->sharpen);
	wI("Post", "sharpness", rnd(gC.post->sharpness * 100.0f));

	wI("DualPass", "dualPassDefault", *gC.dpDefault);
	wI("DualPass", "dualPassVehicle", *gC.dpVehicle);
	wI("DualPass", "dualPassPed", *gC.dpPed);
	wI("DualPass", "dualPassGrass", *gC.dpGrass);
	wI("DualPass", "dualPassBuilding", *gC.dpBuilding);
	wI("DualPass", "zwriteThreshold", *gC.zwriteThreshold);

	wI("Menu", "uiScale", rnd(gScale * 100.0f));

	snprintf(gStatus, sizeof(gStatus), gSaveOk ? "Saved to %s" : "Could not write %s (read-only?)", strrchr(gC.iniPath, '\\') ? strrchr(gC.iniPath, '\\') + 1 : gC.iniPath);
	gStatusUntil = ImGui::GetTime() + 4.0;
	if(gSaveOk) takeSnapshot();
}

// ---------- small widget helpers ----------
static void Tip(const char *t) { if(ImGui::IsItemHovered()) ImGui::SetTooltip("%s", t); }
static void Header(const char *t) { ImGui::Spacing(); ImGui::Separator(); ImGui::TextDisabled("%s", t); }

static bool Check(const char *label, int *v, const char *tip)
{
	bool b = *v != 0;
	bool ch = ImGui::Checkbox(label, &b);
	if(ch) *v = b ? 1 : 0;
	Tip(tip);
	return ch;
}
static bool SliderF(const char *label, float *v, float lo, float hi, const char *fmt, const char *tip, ImGuiSliderFlags fl = 0)
{
	bool ch = ImGui::SliderFloat(label, v, lo, hi, fmt, fl);
	Tip(tip);
	return ch;
}
static bool SliderFI(const char *label, float *v, int lo, int hi, const char *tip)   // float stored, whole numbers shown
{
	int i = rnd(*v);
	bool ch = ImGui::SliderInt(label, &i, lo, hi);
	if(ch) *v = (float)i;
	Tip(tip);
	return ch;
}
static bool SliderI(const char *label, int *v, int lo, int hi, const char *tip)
{
	bool ch = ImGui::SliderInt(label, v, lo, hi);
	Tip(tip);
	return ch;
}

static void applyScale(float s)
{
#if defined(IMGUI_VERSION_NUM) && IMGUI_VERSION_NUM >= 19200
	ImGui::GetStyle().FontScaleMain = s;
#else
	ImGui::GetIO().FontGlobalScale = s;
#endif
}

// ---------- the window ----------
static void tabAO(void)
{
	SSAOConfig &a = *gC.ao;
	Check("Enable AO", gC.ssaoEnabled, "Master switch for the ambient occlusion pass.");

	int mode = SSAO_GetMode();
	ImGui::TextUnformatted("View:"); ImGui::SameLine();
	if(ImGui::RadioButton("AO on", mode == 0)) SSAO_SetMode(0);
	ImGui::SameLine();
	if(ImGui::RadioButton("AO only", mode == 1)) SSAO_SetMode(1);
	Tip("Grayscale AO alone, to check for artifacts (same as the F9 hotkey).");
	ImGui::SameLine();
	if(ImGui::RadioButton("Off", mode == 2)) SSAO_SetMode(2);

	static const char *q[] = { "0  Fast (4 directions, half res)", "1  HBAO+ (8 directions, half res)", "2  HBAO+ FULL (full res, 4x cost)" };
	ImGui::SetNextItemWidth(-1);
	ImGui::Combo("##quality", &a.quality, q, 3);
	Tip("Quality preset. Changes the shader and the AO resolution on the fly.");

	Header("Look");
	SliderF("Radius (m)", &a.radius, 0.2f, 15.0f, "%.1f", "World-space AO radius. Bigger = broader, softer shading (and more samples spread out).");
	SliderF("Intensity", &a.intensity, 0.0f, 3.0f, "%.2f", "Overall strength, multiplies both scales below. 1.00 = NVIDIA default.");
	SliderF("Power", &a.power, 1.0f, 4.0f, "%.2f", "Final AO = pow(AO, power). Higher = darker with more contrast.");
	SliderF("Bias", &a.bias, 0.0f, 0.5f, "%.2f", "Hides low-poly / curved-surface artifacts. Raise it if flat surfaces look dirty.");
	SliderF("Small scale", &a.smallScale, 0.0f, 2.0f, "%.2f", "Crisp contact darkening where things touch (first step of each ray).");
	SliderF("Large scale", &a.largeScale, 0.0f, 2.0f, "%.2f", "Soft, broad shading (steps 2..4 of each ray).");
	SliderF("AO floor", &a.aoFloor, 0.0f, 0.9f, "%.2f", "Darkest the AO may get, applied after Power. 0 = can go black, higher = softer grey crevices.");

	Header("Blur / edges");
	SliderFI("Blur sharpness", &a.blurSharpness, 0, 16, "Higher = the blur keeps depth edges sharper. Lower = smoother, softer AO.");
	SliderFI("Normal match", &a.normalPower, 1, 32, "How strictly blur / upsample match surface normals. High = clean silhouettes, low-poly may look faceted.");
	SliderF("Upsample depth tol.", &a.compDepthRel, 0.0001f, 0.01f, "%.4f", "Depth tolerance of the half-res upsample. Bigger = softer, but can bleed over silhouettes.", ImGuiSliderFlags_Logarithmic);

	Header("Range / speed");
	SliderFI("Fade distance", &a.fadeDist, 10, 500, "AO fades out and is skipped beyond this distance (game units). Lower = faster.");
	SliderF("Fade band", &a.fadeBand, 0.05f, 1.0f, "%.2f", "Width of the distance fade as a fraction of Fade distance. Wide = far terrain fades slowly.");
	SliderI("Max radius (px)", &a.maxRadiusPx, 8, 128, "Cap on the screen-space radius. Lower = faster.");
	SliderI("Update interval", &a.interval, 0, 4, "Recompute AO every N frames. 1 = every frame (smoothest), 0 = auto (every 2nd frame above ~200 FPS).");
	SliderFI("Min FPS", &a.minFps, 0, 144, "FPS stabilizer: below this AO steps down to quality 0, then off. 0 = disabled.");
}

static void tabPost(void)
{
	PostConfig &p = *gC.post;
	Check("SMAA 1x", &p.smaa, "Needs SMAA.hlsl, AreaTex.h, SearchTex.h in src\\ at build time, otherwise nothing is drawn. Game AA must be off.");
	Check("Sharpen (CAS)", &p.sharpen, "Contrast adaptive sharpening, runs after SMAA. Needs no extra files.");
	SliderF("Sharpness", &p.sharpness, 0.0f, 1.0f, "%.2f", "0.5 = default. Above ~0.8 can look crunchy.");
	ImGui::Spacing();
	ImGui::TextDisabled("F10 (hotkey) switches the whole post pass off/on to compare.");
}

static void tabDual(void)
{
	bool ch = false;
	ch |= Check("Default objects", gC.dpDefault, "SkyGfx PS2-style dual-pass transparency for default atomics.");
	ch |= Check("Vehicles", gC.dpVehicle, "Dual pass for vehicles.");
	ch |= Check("Peds", gC.dpPed, "Dual pass for peds.");
	ch |= Check("Grass", gC.dpGrass, "Dual pass for grass.");
	ch |= Check("Buildings / map objects", gC.dpBuilding, "Palms, fences... Turn off if FPS drops.");
	if(ch) gC.dpChanged();
	SliderI("Z-write threshold", gC.zwriteThreshold, 0, 255, "Alpha value that splits the two passes. PS2 look = 128.");
}

static void tabInfo(void)
{
	SSAOStatus st; SSAO_GetStatus(&st);
	ImGui::Text("FPS (smoothed): %.1f", st.fps);
	static const char *gl[] = { "configured quality", "stepped down to quality 0", "AO switched off by the governor" };
	ImGui::Text("Governor: %s", gl[st.governorLevel < 0 ? 0 : (st.governorLevel > 2 ? 2 : st.governorLevel)]);
	ImGui::Text("Rendering quality: %d", st.quality);
	ImGui::Text("AO target: %d x %d", st.aoWidth, st.aoHeight);
	if(st.governorLevel > 0)
		ImGui::TextWrapped("The FPS stabilizer has lowered the AO. Set Min FPS to 0 on the AO tab while tuning.");

	Header("Menu");
	if(ImGui::SliderFloat("UI scale", &gScale, 0.6f, 3.0f, "%.2f")) applyScale(gScale);
	ImGui::TextDisabled("Open / close: key %d (set in [Menu] toggleKey).", gC.cfg->toggleKey);
	ImGui::TextDisabled("F9: AO on / AO only / off     F10: post pass on / off");
}

static void buildUI(void)
{
	const float fs = ImGui::GetFontSize();
	ImGui::SetNextWindowPos(ImVec2(fs, fs), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(fs * 30.0f, fs * 36.0f), ImGuiCond_FirstUseEver);
	if(!ImGui::Begin("DualPass / HBAO+  settings", NULL, ImGuiWindowFlags_NoCollapse)){ ImGui::End(); return; }

	if(ImGui::BeginTabBar("tabs")){
		if(ImGui::BeginTabItem("AO"))        { tabAO();   ImGui::EndTabItem(); }
		if(ImGui::BeginTabItem("Post"))      { tabPost(); ImGui::EndTabItem(); }
		if(ImGui::BeginTabItem("Dual pass")) { tabDual(); ImGui::EndTabItem(); }
		if(ImGui::BeginTabItem("Info"))      { tabInfo(); ImGui::EndTabItem(); }
		ImGui::EndTabBar();
	}

	ImGui::Separator();
	if(ImGui::Button("Save to ini")) saveIni();
	Tip("Writes the current values to the ini (a .bak copy of the original is made once). Inline ; comments on those lines may be lost.");
	ImGui::SameLine();
	if(ImGui::Button("Revert")) revert();
	Tip("Back to the values at start / the last save.");
	ImGui::SameLine();
	if(ImGui::Button("NVIDIA defaults")) nvidiaDefaults();
	Tip("NVIDIA's HBAO+ defaults for the look / blur values (quality, range and FPS settings are kept).");
	if(ImGui::GetTime() < gStatusUntil) { ImGui::SameLine(); ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), "%s", gStatus); }

	ImGui::End();
}

// ---------- open / close ----------
static void rawMouse(bool on);   // defined below
static void setOpen(bool open)
{
	if(open == gOpen) return;
	gOpen = open;
	ImGui::GetIO().MouseDrawCursor = open;
	if(open){
		RECT rc; GetClientRect(gWnd, &rc);
		gMX = (float)(rc.right / 2); gMY = (float)(rc.bottom / 2); gWheel = 0;
		gBtn[0] = gBtn[1] = gBtn[2] = false;
		rawMouse(true);
		if(gC.cfg->pauseGame){ gPrevPause = gPauseFlag; gPauseFlag = 1; gPausedByUs = true; }
	}else{
		rawMouse(false);
		if(gPausedByUs){ gPauseFlag = gPrevPause; gPausedByUs = false; }
	}
}

static bool gameIsForeground(void)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(GetForegroundWindow(), &pid);
	return pid == GetCurrentProcessId();
}

static void rawMouse(bool on)
{
	RAWINPUTDEVICE rid;
	rid.usUsagePage = 0x01;                      // generic desktop
	rid.usUsage     = 0x02;                      // mouse
	rid.dwFlags     = on ? 0 : RIDEV_REMOVE;
	rid.hwndTarget  = on ? gWnd : NULL;
	RegisterRawInputDevices(&rid, 1, sizeof(rid));
}

static void onRawInput(LPARAM l)
{
	RAWINPUT ri; UINT sz = sizeof(ri);
	if(GetRawInputData((HRAWINPUT)l, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) == (UINT)-1) return;
	if(ri.header.dwType != RIM_TYPEMOUSE) return;
	const RAWMOUSE &m = ri.data.mouse;
	if(!(m.usFlags & MOUSE_MOVE_ABSOLUTE)){ gMX += (float)m.lLastX; gMY += (float)m.lLastY; }
	RECT rc; GetClientRect(gWnd, &rc);
	if(gMX < 0) gMX = 0;
	if(gMY < 0) gMY = 0;
	if(gMX > (float)(rc.right - 1))  gMX = (float)(rc.right - 1);
	if(gMY > (float)(rc.bottom - 1)) gMY = (float)(rc.bottom - 1);
	USHORT b = m.usButtonFlags;
	if(b & RI_MOUSE_LEFT_BUTTON_DOWN)   gBtn[0] = true;
	if(b & RI_MOUSE_LEFT_BUTTON_UP)     gBtn[0] = false;
	if(b & RI_MOUSE_RIGHT_BUTTON_DOWN)  gBtn[1] = true;
	if(b & RI_MOUSE_RIGHT_BUTTON_UP)    gBtn[1] = false;
	if(b & RI_MOUSE_MIDDLE_BUTTON_DOWN) gBtn[2] = true;
	if(b & RI_MOUSE_MIDDLE_BUTTON_UP)   gBtn[2] = false;
	if(b & RI_MOUSE_WHEEL) gWheel += (float)(short)m.usButtonData / (float)WHEEL_DELTA;
}

// ---------- window procedure: feed ImGui and keep the game from seeing mouse / keyboard while open ----------
static LRESULT CALLBACK hkWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	if(gOpen){
		if(m == WM_INPUT){ onRawInput(l); return DefWindowProcA(h, m, w, l); }
		ImGui_ImplWin32_WndProcHandler(h, m, w, l);
		switch(m){
		case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
		case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
		case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
		case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
		case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR:
			return 0;
		}
	}
	return CallWindowProcA(gOldProc, h, m, w, l);
}

static bool initImGui(IDirect3DDevice9 *dev)
{
	D3DDEVICE_CREATION_PARAMETERS cp;
	if(FAILED(dev->GetCreationParameters(&cp)) || !cp.hFocusWindow){ LOG("no focus window"); return false; }
	gWnd = cp.hFocusWindow;

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO &io = ImGui::GetIO();
	io.IniFilename = NULL;                       // no imgui.ini in the GTA folder
	io.LogFilename = NULL;
	ImGui::StyleColorsDark();
	if(!ImGui_ImplWin32_Init(gWnd) || !ImGui_ImplDX9_Init(dev)){ LOG("ImGui backend init failed"); return false; }

	RECT rc; GetClientRect(gWnd, &rc);
	float h = (float)(rc.bottom - rc.top);
	gScale = gC.cfg->scale > 0.0f ? gC.cfg->scale : h / 1080.0f;   // 0 = automatic from the resolution
	if(gScale < 0.75f) gScale = 0.75f;
	if(gScale > 2.5f)  gScale = 2.5f;
	applyScale(gScale);

	gOldProc = (WNDPROC)SetWindowLongPtrA(gWnd, GWLP_WNDPROC, (LONG_PTR)hkWndProc);
	gImInit = true;
	LOG("ImGui menu ready (window %p, scale %.2f)", (void*)gWnd, gScale);
	return true;
}

static void drawMenu(IDirect3DDevice9 *dev)
{
	if(!gImInit && !initImGui(dev)){ gFailed = true; gOpen = false; return; }

	IDirect3DSurface9 *oldRT = NULL, *bb = NULL;
	dev->GetRenderTarget(0, &oldRT);
	dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
	if(bb && bb != oldRT) dev->SetRenderTarget(0, bb);

	if(SUCCEEDED(dev->BeginScene())){
		ImGui_ImplDX9_NewFrame();
		ImGui_ImplWin32_NewFrame();
		{   // the backend just read the (stuck) OS cursor: replace it with the raw-input cursor
			ImGuiIO &io = ImGui::GetIO();
			io.AddMousePosEvent(gMX, gMY);
			io.AddMouseButtonEvent(0, gBtn[0]);
			io.AddMouseButtonEvent(1, gBtn[1]);
			io.AddMouseButtonEvent(2, gBtn[2]);
			if(gWheel != 0.0f){ io.AddMouseWheelEvent(0.0f, gWheel); gWheel = 0.0f; }
		}
		ImGui::NewFrame();
		buildUI();
		ImGui::Render();
		ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());     // saves / restores the device state itself
		dev->EndScene();
	}

	if(bb && bb != oldRT) dev->SetRenderTarget(0, oldRT);
	if(bb) bb->Release();
	if(oldRT) oldRT->Release();
}

static HRESULT WINAPI hkPresent(IDirect3DDevice9 *dev, const RECT *a, const RECT *b, HWND w, const RGNDATA *d)
{
	if(!gFailed){
		const int key = gC.cfg->toggleKey;
		bool down = key && (GetAsyncKeyState(key) & 0x8000) != 0;
		if(down && !gKeyWasDown && gameIsForeground()){
			if(gImInit || initImGui(dev)) setOpen(!gOpen);
			else gFailed = true;
		}
		gKeyWasDown = down;

		if(gOpen){
			if(gPausedByUs) gPauseFlag = 1;         // keep the game paused while the menu is up
			drawMenu(dev);
		}
	}
	return oPresent(dev, a, b, w, d);
}

static HRESULT WINAPI hkReset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp)
{
	if(gImInit) ImGui_ImplDX9_InvalidateDeviceObjects();    // NewFrame recreates them after the reset
	return oReset(dev, pp);
}

void Menu_Init(const MenuContext *ctx)
{
	if(gHaveCtx) return;
	gC = *ctx;
	gHaveCtx = true;
	takeSnapshot();
}

void Menu_Frame(void)
{
	if(gHooked || gFailed || !gHaveCtx) return;
	if(!gC.cfg->toggleKey){ gFailed = true; return; }       // toggleKey = 0: menu disabled
	IDirect3DDevice9 *dev = gDev;
	if(!dev) return;
	void **vt = *(void***)dev;
	oReset   = (Reset_t)vt[16];                             // IDirect3DDevice9::Reset
	oPresent = (Present_t)vt[17];                           // IDirect3DDevice9::Present
	Patch(&vt[16], (void*)hkReset);
	Patch(&vt[17], (void*)hkPresent);
	gHooked = true;
	LOG("menu hooks installed (toggle key %d)", gC.cfg->toggleKey);
}
#endif // DP_MENU
