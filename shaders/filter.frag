#version 300 es
precision highp float;

// ============================================================
//  整屏滤镜：色散 / 曝光 / 亮度 / 对比度 / 饱和度 / 色调 / 暗角 / 压暗 / 流光
//  输入：当前帧画面纹理 uScene
//  所有可调参数都在下面的 #define，直接改数字即可
// ============================================================

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uScene;   // 当前帧画面（绑定到纹理单元 0）
uniform vec2  uResolution;  // 画面像素尺寸
uniform float uTime;        // 秒，持续递增

// ---------------- 可调参数 ----------------
#define CA_STRENGTH     0.0035   // 色散强度（0 关闭，0.002~0.008 常用）
#define EXPOSURE        -0.35    // 曝光（EV，负数更暗）
#define BRIGHTNESS      0.0      // 亮度偏移（-0.2 ~ 0.2）
#define CONTRAST        1.12     // 对比度（1 = 原样）
#define SATURATION      0.85     // 饱和度（1 = 原样，0 = 黑白）
#define HUE_SHIFT       0.0      // 色相旋转，单位：度
#define TINT            vec3(0.92, 0.96, 1.06)  // 整体色调乘数（偏冷蓝）
#define VIGNETTE        0.45     // 暗角强度（0 关闭）
#define DARKEN          0.75     // 全局压暗乘数（1 = 不压暗）

#define GLOW_ON         1        // 流光开关（1 开 / 0 关）
#define GLOW_COLOR_A    vec3(0.35, 0.65, 1.00)  // 流光颜色 A
#define GLOW_COLOR_B    vec3(0.80, 0.45, 1.00)  // 流光颜色 B
#define GLOW_STRENGTH   0.22     // 流光强度
#define GLOW_SPEED      0.12     // 流动速度
#define GLOW_TOP_BIAS   1.0      // 1 = 主要出现在画面上半部（像天空），0 = 全屏均匀
// ------------------------------------------

float hash(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

float noise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash(i);
    float b = hash(i + vec2(1.0, 0.0));
    float c = hash(i + vec2(0.0, 1.0));
    float d = hash(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

float fbm(vec2 p) {
    float v = 0.0, a = 0.5;
    for (int i = 0; i < 4; i++) {
        v += a * noise(p);
        p = p * 2.03 + 17.0;
        a *= 0.5;
    }
    return v;
}

vec3 hueRotate(vec3 c, float deg) {
    float r = radians(deg);
    float cs = cos(r), sn = sin(r);
    mat3 m = mat3(
        0.299 + 0.701 * cs + 0.168 * sn, 0.299 - 0.299 * cs - 0.328 * sn, 0.299 - 0.300 * cs + 1.250 * sn,
        0.587 - 0.587 * cs + 0.330 * sn, 0.587 + 0.413 * cs + 0.035 * sn, 0.587 - 0.588 * cs - 1.050 * sn,
        0.114 - 0.114 * cs - 0.497 * sn, 0.114 - 0.114 * cs + 0.292 * sn, 0.114 + 0.886 * cs - 0.203 * sn
    );
    return clamp(m * c, 0.0, 1.0);
}

void main() {
    vec2 uv = vUV;
    vec2 center = uv - 0.5;
    float dist = length(center);

    // --- 色散：红蓝通道沿径向反向偏移，越靠边越强 ---
    vec2 off = center * dist * CA_STRENGTH * 6.0;
    vec3 col;
    col.r = texture(uScene, uv + off).r;
    col.g = texture(uScene, uv).g;
    col.b = texture(uScene, uv - off).b;

    // --- 曝光 / 亮度 ---
    col *= exp2(EXPOSURE);
    col += BRIGHTNESS;

    // --- 对比度（围绕中灰）---
    col = (col - 0.5) * CONTRAST + 0.5;

    // --- 饱和度 ---
    float luma = dot(col, vec3(0.2126, 0.7152, 0.0722));
    col = mix(vec3(luma), col, SATURATION);

    // --- 色相 / 色调 ---
    if (HUE_SHIFT != 0.0) col = hueRotate(clamp(col, 0.0, 1.0), HUE_SHIFT);
    col *= TINT;

    // --- 流光：两层 fbm 沿对角线缓慢流动，叠加渐变色 ---
#if GLOW_ON
    {
        float aspect = uResolution.x / uResolution.y;
        vec2 p = vec2(uv.x * aspect, uv.y);
        float t = uTime * GLOW_SPEED;
        float n1 = fbm(p * 2.2 + vec2(t, -t * 0.6));
        float n2 = fbm(p * 3.7 - vec2(t * 0.8, t * 0.4) + 7.3);
        // 斜向光带
        float band = sin((p.x * 1.6 + p.y * 1.1) * 3.0 - uTime * 0.5 + n1 * 4.0) * 0.5 + 0.5;
        band = smoothstep(0.55, 1.0, band) * n2;
        vec3 gc = mix(GLOW_COLOR_A, GLOW_COLOR_B, n1);
        float topMask = mix(1.0, smoothstep(0.25, 0.95, 1.0 - uv.y), GLOW_TOP_BIAS);
        col += gc * band * GLOW_STRENGTH * topMask;
    }
#endif

    // --- 暗角 ---
    col *= 1.0 - VIGNETTE * smoothstep(0.25, 0.85, dist * 1.4142);

    // --- 全局压暗 ---
    col *= DARKEN;

    fragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
}
