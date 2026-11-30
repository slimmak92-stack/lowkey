#pragma once
// In-game settings menu (Dear ImGui, D3D9 + Win32 backends). Open / close with [Menu] toggleKey (default Insert).
// Needs the Dear ImGui files in src\imgui\ (see readme.md). Without them the mod still builds and the menu is simply absent.
#include "ssao.h"
#include "post.h"

struct MenuConfig {
	int   toggleKey;   // virtual-key code, 0 = menu disabled. Default 45 = Insert
	int   pauseGame;   // 1 = pause the game while the menu is open (blocks mouse look / player input, freezes the frame for tuning)
	float scale;       // UI scale, 0 = automatic from the screen height
};

// everything the menu edits lives in main.cpp's config; these are pointers to it
struct MenuContext {
	int *ssaoEnabled;
	SSAOConfig *ao;
	PostConfig *post;
	int *dpDefault, *dpVehicle, *dpPed, *dpGrass, *dpBuilding;
	int *zwriteThreshold;
	void (*dpChanged)(void);     // call after the dual-pass flags changed (rebuilds the category mask)
	const char *iniPath;         // [AO] / [Post] / [DualPass] / [Menu] keys are written back here by "Save to ini"
	MenuConfig *cfg;
};

void Menu_Init(const MenuContext *ctx);   // store pointers (cheap, no device needed)
void Menu_Frame(void);                    // call every frame; installs the EndScene / Reset / WndProc hooks on first use
