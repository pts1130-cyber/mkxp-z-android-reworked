
uniform sampler2D texture;

uniform lowp vec4 tone;

uniform lowp float opacity;
uniform lowp vec4 color;

uniform float bushDepth;
uniform lowp float bushOpacity;

uniform sampler2D pattern;
uniform int patternBlendType;
uniform lowp float patternOpacity;
uniform bool renderPattern;

uniform bool invert;

varying vec2 v_texCoord;
varying vec2 v_patCoord;

const vec3 lumaF = vec3(.299, .587, .114);
const vec2 repeat = vec2(1, 1);


// = = = = = = = = = = =
// mixing functions, from https://github.com/jamieowen/glsl-blend
// = = = = = = = = = = =

// Normal
vec3 blendNormal(vec3 base, vec3 blend) {
    return blend;
}

vec3 blendNormal(vec3 base, vec3 blend, float opacity) {
    return (blendNormal(base, blend) * opacity + base * (1.0 - opacity));
}

// Add
float blendAdd(float base, float blend) {
    return min(base+blend,1.0);
}

vec3 blendAdd(vec3 base, vec3 blend) {
    return min(base+blend,vec3(1.0));
}

vec3 blendAdd(vec3 base, vec3 blend, float opacity) {
    return (blendAdd(base, blend) * opacity + base * (1.0 - opacity));
}

// Subtract
float blendSubtract(float base, float blend) {
    return max(base-blend,0.0);
}

vec3 blendSubtract(vec3 base, vec3 blend) {
    return max(base-blend,vec3(0.0));
}

vec3 blendSubtract(vec3 base, vec3 blend, float opacity) {
    return (blendSubtract(base, blend) * opacity + base * (1.0 - opacity));
}

// = = = = = = = = = = =

#ifdef ARC_UPSCALE
/* Pixel-art magnification of the source dots (only existing colours, no blending).
 * 1: EPX applied twice (4x decision), nearest beyond  2: xBR-lv2 corner rules, no blending */
#ifndef ARC_UPSCALE_RULE
#define ARC_UPSCALE_RULE 1
#endif

uniform vec4 upRect;
uniform vec2 upTexInv;
uniform float upDot;

/* source dot at integer dot index, edge dots repeat outside src_rect */
vec4 upFetch(vec2 d, vec2 n)
{
	d = clamp(d, vec2(0.0), n - 1.0);
	return texture2D(texture, (upRect.xy + (d + 0.5) * upDot) * upTexInv);
}

vec4 upKey(vec4 c)
{
	return c.a < 0.5 ? vec4(0.0) : c;
}

#if ARC_UPSCALE_RULE == 1
bool upEq(vec4 a, vec4 b)
{
	vec4 d = abs(upKey(a) - upKey(b));
	return max(max(d.r, d.g), max(d.b, d.a)) < 0.5 / 255.0;
}

/* EPX sub-pixel q (0 or 1 per axis) of centre E with neighbours A up, B left, C right, D down */
vec4 upEpx(vec4 E, vec4 A, vec4 B, vec4 C, vec4 D, vec2 q)
{
	vec4 h = q.x < 0.5 ? B : C;
	vec4 v = q.y < 0.5 ? A : D;
	if (!upEq(A, D) && !upEq(B, C) && upEq(h, v))
		return (q.x == q.y) ? v : h;
	return E;
}

vec4 upEpxAt(vec2 p, vec2 n, vec2 q)
{
	return upEpx(upFetch(p, n), upFetch(p + vec2(0.0, -1.0), n), upFetch(p + vec2(-1.0, 0.0), n),
	             upFetch(p + vec2(1.0, 0.0), n), upFetch(p + vec2(0.0, 1.0), n), q);
}

vec4 upRule(vec2 d)
{
	vec2 n = floor(upRect.zw / upDot);
	vec2 s = clamp(floor(d * 4.0), vec2(0.0), n * 4.0 - 1.0);
	vec2 g = floor(s * 0.5);
	vec2 p = floor(g * 0.5);
	vec2 q = g - 2.0 * p;
	vec2 r = s - 2.0 * g;

	vec4 E = upFetch(p, n);
	vec4 A = upFetch(p + vec2(0.0, -1.0), n);
	vec4 B = upFetch(p + vec2(-1.0, 0.0), n);
	vec4 C = upFetch(p + vec2(1.0, 0.0), n);
	vec4 D = upFetch(p + vec2(0.0, 1.0), n);
	vec4 X  = upEpx(E, A, B, C, D, q);
	vec4 Xh = upEpx(E, A, B, C, D, vec2(1.0 - q.x, q.y));
	vec4 Xv = upEpx(E, A, B, C, D, vec2(q.x, 1.0 - q.y));

	/* neighbours of X in the 2x image that lie in the next dot; past the edge the 2x image repeats X */
	vec2 ph = p + vec2(q.x < 0.5 ? -1.0 : 1.0, 0.0);
	vec2 pv = p + vec2(0.0, q.y < 0.5 ? -1.0 : 1.0);
	vec4 Oh = (ph.x >= 0.0 && ph.x < n.x) ? upEpxAt(ph, n, vec2(1.0 - q.x, q.y)) : X;
	vec4 Ov = (pv.y >= 0.0 && pv.y < n.y) ? upEpxAt(pv, n, vec2(q.x, 1.0 - q.y)) : X;

	vec4 A2 = q.y < 0.5 ? Ov : Xv;
	vec4 D2 = q.y < 0.5 ? Xv : Ov;
	vec4 B2 = q.x < 0.5 ? Oh : Xh;
	vec4 C2 = q.x < 0.5 ? Xh : Oh;
	return upEpx(X, A2, B2, C2, D2, r);
}
#else
const vec4 upAo = vec4( 1.0, -1.0, -1.0,  1.0);
const vec4 upBo = vec4( 1.0,  1.0, -1.0, -1.0);
const vec4 upCo = vec4( 1.5,  0.5, -0.5,  0.5);
const vec4 upAx = vec4( 1.0, -1.0, -1.0,  1.0);
const vec4 upBx = vec4( 0.5,  2.0, -0.5, -2.0);
const vec4 upCx = vec4( 1.0,  1.0, -0.5,  0.0);
const vec4 upAy = vec4( 1.0, -1.0, -1.0,  1.0);
const vec4 upBy = vec4( 2.0,  0.5, -2.0, -0.5);
const vec4 upCy = vec4( 2.0,  0.0, -1.0,  0.5);
const vec3 upW = vec3(14.352, 28.176, 5.472);

/* transparent dots sit far below every opaque luma */
float upLum(vec4 c)
{
	return c.a < 0.5 ? -64.0 : dot(c.rgb, upW);
}

vec4 upDf(vec4 a, vec4 b) { return abs(a - b); }
vec4 upSame(vec4 a, vec4 b) { return step(upDf(a, b), vec4(15.0)); }
vec4 upNeq(vec4 a, vec4 b) { return vec4(1.0) - upSame(a, b); }
vec4 upDiff(vec4 a, vec4 b) { return vec4(notEqual(a, b)); }

vec4 upWd(vec4 a, vec4 b, vec4 c, vec4 d, vec4 e, vec4 f, vec4 g, vec4 h)
{
	return upDf(a, b) + upDf(a, c) + upDf(d, e) + upDf(d, f) + 4.0 * upDf(g, h);
}

float upCdf(vec4 a, vec4 b)
{
	vec4 d = abs(upKey(a) - upKey(b));
	return d.r + d.g + d.b + d.a;
}

vec4 upRule(vec2 dc)
{
	vec2 n = floor(upRect.zw / upDot);
	vec2 p = clamp(floor(dc), vec2(0.0), n - 1.0);
	vec2 fp = clamp(dc - p, 0.0, 1.0);

	vec4 A1 = upFetch(p + vec2(-1.0, -2.0), n);
	vec4 B1 = upFetch(p + vec2( 0.0, -2.0), n);
	vec4 C1 = upFetch(p + vec2( 1.0, -2.0), n);
	vec4 A0 = upFetch(p + vec2(-2.0, -1.0), n);
	vec4 A  = upFetch(p + vec2(-1.0, -1.0), n);
	vec4 B  = upFetch(p + vec2( 0.0, -1.0), n);
	vec4 C  = upFetch(p + vec2( 1.0, -1.0), n);
	vec4 C4 = upFetch(p + vec2( 2.0, -1.0), n);
	vec4 D0 = upFetch(p + vec2(-2.0,  0.0), n);
	vec4 D  = upFetch(p + vec2(-1.0,  0.0), n);
	vec4 E  = upFetch(p, n);
	vec4 F  = upFetch(p + vec2( 1.0,  0.0), n);
	vec4 F4 = upFetch(p + vec2( 2.0,  0.0), n);
	vec4 G0 = upFetch(p + vec2(-2.0,  1.0), n);
	vec4 G  = upFetch(p + vec2(-1.0,  1.0), n);
	vec4 H  = upFetch(p + vec2( 0.0,  1.0), n);
	vec4 I  = upFetch(p + vec2( 1.0,  1.0), n);
	vec4 I4 = upFetch(p + vec2( 2.0,  1.0), n);
	vec4 G5 = upFetch(p + vec2(-1.0,  2.0), n);
	vec4 H5 = upFetch(p + vec2( 0.0,  2.0), n);
	vec4 I5 = upFetch(p + vec2( 1.0,  2.0), n);

	vec4 b = vec4(upLum(B), upLum(D), upLum(H), upLum(F));
	vec4 c = vec4(upLum(C), upLum(A), upLum(G), upLum(I));
	vec4 d = b.yzwx;
	vec4 e = vec4(upLum(E));
	vec4 f = b.wxyz;
	vec4 g = c.zwxy;
	vec4 h = b.zwxy;
	vec4 i = c.wxyz;
	vec4 i4 = vec4(upLum(I4), upLum(C1), upLum(A0), upLum(G5));
	vec4 i5 = vec4(upLum(I5), upLum(C4), upLum(A1), upLum(G0));
	vec4 h5 = vec4(upLum(H5), upLum(F4), upLum(B1), upLum(D0));
	vec4 f4 = h5.yzwx;

	vec4 fx  = upAo * fp.y + upBo * fp.x;
	vec4 fxl = upAx * fp.y + upBx * fp.x;
	vec4 fxu = upAy * fp.y + upBy * fp.x;

	vec4 irlv0 = upDiff(e, f) * upDiff(e, h);
	vec4 irlv1 = irlv0 * (upNeq(f, b) * upNeq(h, d) + upSame(e, i) * upNeq(f, i4) * upNeq(h, i5) + upSame(e, g) + upSame(e, c));
	vec4 irlv2l = upDiff(e, g) * upDiff(d, g);
	vec4 irlv2u = upDiff(e, c) * upDiff(b, c);

	vec4 edr  = vec4(lessThan(upWd(e, c, g, i, h5, f4, h, f), upWd(h, d, i5, f, i4, b, e, i))) * irlv1;
	vec4 edrl = step(2.0 * upDf(f, g), upDf(h, c)) * irlv2l * edr;
	vec4 edru = step(2.0 * upDf(h, c), upDf(f, g)) * irlv2u * edr;

	vec4 hit = max(max(step(upCx, fxl) * edrl, step(upCy, fxu) * edru), step(upCo, fx) * edr);
	vec4 px = step(upDf(e, f), upDf(e, h));

	vec4 res1 = E;
	if (hit.x > 0.5) res1 = px.x > 0.5 ? F : H;
	if (hit.z > 0.5) res1 = px.z > 0.5 ? D : B;
	vec4 res2 = E;
	if (hit.y > 0.5) res2 = px.y > 0.5 ? B : F;
	if (hit.w > 0.5) res2 = px.w > 0.5 ? H : D;
	return upCdf(E, res2) >= upCdf(E, res1) ? res2 : res1;
}
#endif
#endif

#ifdef ARC_USER
uniform vec2 arcTexel;
uniform vec2 arcSize;
uniform vec4 arcRect;

bool arcInside(vec2 uv)
{
	return uv.x >= arcRect.x && uv.y >= arcRect.y && uv.x < arcRect.z && uv.y < arcRect.w;
}

vec4 arcTex(vec2 uv)
{
	return arcInside(uv) ? texture2D(texture, uv) : vec4(0.0);
}

/* shader_pad area takes the bush of the nearest src_rect pixel */
vec2 arcBushCoord(vec2 uv)
{
	return clamp(uv, arcRect.xy, arcRect.zw - arcTexel * 0.5);
}
#else
#define arcBushCoord(uv) (uv)
#endif
/*ARC_USER*/

void main()
{
	/* Sample source color */
#ifdef ARC_UPSCALE
	vec4 frag = upRule((v_texCoord / upTexInv - upRect.xy) / upDot);
#else
	vec4 frag = texture2D(texture, v_texCoord);
#endif
    
    /* Apply pattern */
    if (renderPattern) {
        vec4 pattfrag = texture2D(pattern, mod(v_patCoord, repeat));
        if (patternBlendType == 1) {
            frag.rgb =  blendAdd(frag.rgb, pattfrag.rgb, pattfrag.a * patternOpacity);
        }
        else if (patternBlendType == 2) {
            frag.rgb = blendSubtract(frag.rgb, pattfrag.rgb, pattfrag.a * patternOpacity);
        }
        else {
            frag.rgb = blendNormal(frag.rgb, pattfrag.rgb, pattfrag.a * patternOpacity);
        }
    }

#ifdef ARC_USER
	frag = arcUser(arcInside(v_texCoord) ? frag : vec4(0.0), v_texCoord);
#endif
	
	/* Apply gray */
	float luma = dot(frag.rgb, lumaF);
	frag.rgb = mix(frag.rgb, vec3(luma), tone.w);
	
	/* Apply tone */
	frag.rgb += tone.rgb;

	/* Apply opacity */
	frag.a *= opacity;
	
	/* Apply color */
	frag.rgb = mix(frag.rgb, color.rgb, color.a);
    
    /* Apply color inversion */
    if (invert) {
        frag.rgb = vec3(1.0 - frag.r, 1.0 - frag.g, 1.0 - frag.b);
    }

	/* Apply bush alpha by mathematical if */
	lowp float underBush = float(arcBushCoord(v_texCoord).y < bushDepth);
	frag.a *= clamp(bushOpacity + underBush, 0.0, 1.0);
	
	gl_FragColor = frag;
}
