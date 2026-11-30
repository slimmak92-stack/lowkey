// post_sharpen.hlsl - contrast adaptive sharpening (after AMD FidelityFX CAS, cross-shaped 5-tap version).
// Sharpens less where the local contrast is already high, so edges do not ring or halo.
//   VSMain    : fullscreen quad
//   PSSharpen : scene copy -> backbuffer

sampler2D sScene : register(s0);        // copy of the finished frame (point)
float4 gP  : register(c0);              // PS: x = 1/w, y = 1/h, z = peak (negative sharpening weight)
float4 gRT : register(c8);              // VS only: 1/width, 1/height (D3D9 half-pixel offset)

struct VSOut { float4 pos : POSITION; float2 uv : TEXCOORD0; };

VSOut VSMain(float2 p : POSITION)
{
	VSOut o;
	o.pos = float4(p.x - gRT.x, p.y + gRT.y, 0, 1);
	o.uv  = p * float2(0.5, -0.5) + 0.5;
	return o;
}

float3 Tap(float2 uv, float2 o)
{
	return tex2Dlod(sScene, float4(uv + o * gP.xy, 0, 0)).rgb;
}

float4 PSSharpen(float2 uv : TEXCOORD0) : COLOR
{
	float3 e = Tap(uv, float2( 0,  0));
	float3 b = Tap(uv, float2( 0, -1));
	float3 d = Tap(uv, float2(-1,  0));
	float3 f = Tap(uv, float2( 1,  0));
	float3 h = Tap(uv, float2( 0,  1));

	float3 mn = min(min(min(d, e), min(f, b)), h);
	float3 mx = max(max(max(d, e), max(f, b)), h);

	// per channel amount: small where the neighbourhood is already near black or white
	float3 amp = saturate(min(mn, 1.0 - mx) / max(mx, 1e-4));
	amp = sqrt(amp);

	float3 w = amp * gP.z;                                  // gP.z < 0
	float3 c = ((b + d + f + h) * w + e) / (1.0 + 4.0 * w);
	return float4(saturate(c), 1);
}
