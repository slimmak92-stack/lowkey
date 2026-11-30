#pragma once
// SMAA 1x anti-aliasing + contrast adaptive sharpening: full-screen passes over the finished frame (before the HUD).
// Call Post_Apply once per frame, after the colour filter and the AO.

struct PostConfig {
	int smaa;        // 1 = SMAA on (needs SMAA.hlsl + AreaTex.h + SearchTex.h in src\ at build time)
	int sharpen;     // 1 = contrast adaptive sharpening (no extra files needed), runs after SMAA
	float sharpness; // 0..1 sharpening strength, default 0.5
	int toggleKey;   // virtual-key code, toggles the whole post pass (SMAA + sharpen) on/off. 0 = none
};

void Post_Apply(const PostConfig *cfg);
