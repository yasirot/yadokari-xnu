// SPDX-License-Identifier: MIT
// YdkSpin の絵。頂点は全部、番号から計算する (バッファーは使わない)。アプリが起きた時に、端末の上でコンパイルする
#include <metal_stdlib>
using namespace metal;

struct U {
	float4x4 vp;
	float4 eye;  // xyz
	float4 p;    // 時間、縦横比、床の高さ、1 なら床の映り込み
};
struct V {
	float4 pos [[position]];
	float3 at, n, color;
	float glow;
};

static float hash(float n) { return fract(sin(n * 12.9898) * 43758.5453); }
static float3 hue(float h) { return saturate(abs(fract(h + float3(0, 2.0 / 3, 1.0 / 3)) * 6 - 3) - 1); }
static float3 turn(float3 v, float3 axis, float a) {
	float c = cos(a), s = sin(a);
	return v * c + cross(axis, v) * s + axis * dot(axis, v) * (1 - c);
}
static V finish(constant U &u, float3 at, float3 n, float3 color, float glow) {
	if (u.p.w > 0.5) {
		at.y = 2 * u.p.z - at.y;
		n.y = -n.y;
	}
	V o;
	o.pos = u.vp * float4(at, 1);
	o.at = at;
	o.n = n;
	o.color = color;
	o.glow = glow;
	return o;
}

// 結び目 (2, 3 のトーラス結び目)
constant int KNOT_LONG = 480, KNOT_ROUND = 28;
static float3 knot(float t) {
	float r = 1.55 + 0.62 * cos(3 * t);
	return float3(r * cos(2 * t), 0.95 * sin(3 * t), r * sin(2 * t));
}
vertex V knot_v(uint id [[vertex_id]], constant U &u [[buffer(0)]]) {
	const uint2 corner[6] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 0, 1 }, { 1, 0 }, { 1, 1 } };
	uint cell = id / 6;
	uint2 c = uint2(cell / KNOT_ROUND, cell % KNOT_ROUND) + corner[id % 6];
	float t = float(c.x) / KNOT_LONG * 2 * M_PI_F, a = float(c.y) / KNOT_ROUND * 2 * M_PI_F;
	float3 mid = knot(t), dir = normalize(knot(t + 0.01) - mid);
	float3 side = normalize(cross(dir, float3(0, 1, 0.001))), up = cross(side, dir);
	float3 n = side * cos(a) + up * sin(a);
	float wave = 0.5 + 0.5 * sin(12 * t - 5 * u.p.x);
	float3 at = mid + n * (0.30 + 0.035 * wave);
	float3 axis = normalize(float3(0.3, 1, 0.1));
	return finish(u, turn(at, axis, u.p.x * 0.8), turn(n, axis, u.p.x * 0.8), hue(t / (2 * M_PI_F) + u.p.x * 0.05), 0.55 * pow(wave, 6));
}

// 周りを回る立方体
vertex V cube_v(uint id [[vertex_id]], uint i [[instance_id]], constant U &u [[buffer(0)]]) {
	const float2 quad[6] = { { -1, -1 }, { 1, -1 }, { -1, 1 }, { -1, 1 }, { 1, -1 }, { 1, 1 } };
	uint face = id / 6;
	float2 q = quad[id % 6];
	float s = face & 1 ? 1 : -1;
	float3 n = face < 2 ? float3(s, 0, 0) : face < 4 ? float3(0, s, 0) : float3(0, 0, s);
	float3 v = face < 2 ? float3(s, q) : face < 4 ? float3(q.x, s, q.y) : float3(q, s);
	float k = float(i), h1 = hash(k + 1), h2 = hash(k + 57.3), h3 = hash(k + 113.7), h4 = hash(k + 211.1);
	float3 axis = normalize(float3(h1, h2, h3) - 0.5 + 0.001);
	float spin = u.p.x * (0.5 + 2.5 * h4) + 6.28 * h1;
	float size = 0.035 + 0.075 * h3 * h3;
	float r = 2.9 + 3.6 * h1 * h1, a = 6.2832 * h2 + u.p.x * 1.1 / r;
	float3 mid = float3(r * cos(a), (h4 - 0.5) * 3.4 * (0.4 + h3) + 0.25 * sin(u.p.x + 6.28 * h3), r * sin(a));
	mid.y = max(mid.y, u.p.z + 0.2);
	return finish(u, mid + turn(v, axis, spin) * size, turn(n, axis, spin), mix(float3(0.75), hue(0.5 + 0.35 * h2), 0.75), h3 > 0.93 ? 0.8 : 0);
}

fragment float4 solid_f(V in [[stage_in]], constant U &u [[buffer(0)]]) {
	bool mirror = u.p.w > 0.5;
	if (mirror && in.at.y > u.p.z) {
		discard_fragment();
	}
	float3 n = normalize(in.n), e = normalize(u.eye.xyz - in.at);
	float3 c = in.color * 0.10;
	const float3 where[3] = { { 5, 7, 4 }, { -6, 3, -2 }, { 1, -1, -7 } };
	const float3 tint[3] = { { 1, 0.95, 0.85 }, { 0.35, 0.5, 1 }, { 1, 0.3, 0.6 } };
	for (int k = 0; k < 3; k++) {
		float3 w = where[k];
		w.y = mirror ? 2 * u.p.z - w.y : w.y;
		float3 l = normalize(w - in.at), h = normalize(l + e);
		c += tint[k] * (in.color * saturate(dot(n, l)) * 0.8 + pow(saturate(dot(n, h)), 60) * 0.9);
	}
	c += in.color * in.glow + 0.35 * float3(0.4, 0.6, 1) * pow(1 - saturate(dot(n, e)), 4);
	float fog = exp(-0.0035 * dot(u.eye.xyz - in.at, u.eye.xyz - in.at));
	return float4(mix(float3(0.02, 0.03, 0.07), c, saturate(fog)), 1);
}

struct F {
	float4 pos [[position]];
	float2 q;
	float3 at;
};
vertex F sky_v(uint id [[vertex_id]]) {
	F o;
	o.q = float2(id == 1 ? 3 : -1, id == 2 ? 3 : -1);
	o.pos = float4(o.q, 1, 1);
	o.at = 0;
	return o;
}
fragment float4 sky_f(F in [[stage_in]], constant U &u [[buffer(0)]]) {
	float2 q = in.q * float2(u.p.y, 1);
	float t = u.p.x * 0.15, w = 0;
	float2 z = q * 2.2;
	for (int k = 1; k < 5; k++) {
		z += float2(sin(z.y * 1.3 + t * k), cos(z.x * 1.1 - t)) * 0.6;
		w += sin(z.x + z.y) / k;
	}
	float3 c = float3(0.015, 0.02, 0.05) + float3(0.10, 0.03, 0.16) * smoothstep(0.2, 2.0, w) + float3(0.0, 0.07, 0.13) * smoothstep(0.2, 2.0, -w);
	float2 g = floor(q * 60), f = fract(q * 60) - 0.5;
	float star = hash(g.x * 31.7 + g.y * 91.3);
	c += step(0.985, star) * smoothstep(0.25, 0.0, length(f)) * (0.5 + 0.5 * sin(u.p.x * 3 + star * 900));
	return float4(c, 1);
}

vertex F floor_v(uint id [[vertex_id]], constant U &u [[buffer(0)]]) {
	const float2 quad[6] = { { -1, -1 }, { 1, -1 }, { -1, 1 }, { -1, 1 }, { 1, -1 }, { 1, 1 } };
	F o;
	o.q = quad[id];
	o.at = float3(o.q.x * 14, u.p.z, o.q.y * 14);
	o.pos = u.vp * float4(o.at, 1);
	return o;
}
fragment float4 floor_f(F in [[stage_in]], constant U &u [[buffer(0)]]) {
	float2 g = abs(fract(in.at.xz - 0.5) - 0.5) / fwidth(in.at.xz);
	float line = 1 - min(min(g.x, g.y), 1.0), r = length(in.at.xz);
	float ring = exp(-6 * abs(r - fmod(u.p.x * 2.5, 14.0)));
	float3 c = float3(0.01, 0.015, 0.03) + float3(0.1, 0.45, 0.8) * line * 0.5 + float3(0.2, 0.7, 1) * ring * (0.15 + line);
	float edge = smoothstep(13.0, 6.0, r);
	return float4(c, mix(0.0, 0.72 + 0.28 * line, edge));
}
