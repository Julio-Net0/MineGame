#version 330

// 8-byte packed chunk vertex:
//   x (Word0): X(5b) | Y(5b) | Z(5b) | U(5b) | V(5b) | AO(2b) | Normal(3b)
//   y (Word1): TexLayer(12b) | OverlaySlot(4b, 0 = none) | TintRGB565(16b)
layout(location = 0) in uvec2 aPackedVertex;

uniform mat4 mvp;
// World origin of the chunk owning each arena page. PAGE_SHIFT is defined by
// the render backend when it compiles this file (vertices per page = 1 << it).
uniform samplerBuffer uPageOrigin;
// Added to the page index. Zero whenever gl_VertexID already includes the
// draw's base vertex, which is the case on every driver the backend found to
// conform; otherwise the backend sets it to each draw's first page.
uniform int uDrawPageBase;
// Overlay slot -> texture array layer. Slot 0 is "no overlay".
uniform int uOverlayLayers[16];
// The 1:1-to-LOD hand-off is a sphere around the camera, not the far plane:
// a plane's cut moves over the terrain as the view turns and reaches past
// the LOD's hand-off towards the screen corners. Opaque passes clip at
// uClipRadius (enabled only while the LOD draws); the translucent pass
// discards per fragment instead, exactly where the LOD water starts.
uniform vec3 uCameraPos;
uniform float uClipRadius;

out vec2 fragTexCoord;
// Biome tint (white when the block declares none) and the face's light
// (directional face light times ambient occlusion) travel apart: on an
// overlaid face the tint colours only the overlay, while the light falls on
// the base and the overlay alike.
out vec3 fragTint;
out vec3 fragLight;
out float fragLayer;
out float fragOverlayLayer;
out vec3 fragRelative;

// Fixed sun and sky, kept identical to lod.vert so the 1:1-to-LOD hand-off
// shows no brightness step. Constants rather than uniforms for now; a day
// cycle would turn them into uniforms.
const vec3 SUN_DIR = normalize(vec3(0.55, 0.78, 0.30));
const vec3 SKY_AMBIENT = vec3(0.71, 0.73, 0.78);
const vec3 GND_AMBIENT = vec3(0.58, 0.61, 0.68);
const vec3 SUN_COLOR = vec3(0.37, 0.35, 0.28);
const vec3 CROSS_LIGHT = vec3(0.94);
const uint NORMAL_CROSS = 6u;

const vec3 FACE_NORMALS[6] = vec3[6](
    vec3(0.0, 1.0, 0.0), vec3(0.0, -1.0, 0.0), vec3(-1.0, 0.0, 0.0),
    vec3(1.0, 0.0, 0.0), vec3(0.0, 0.0, 1.0), vec3(0.0, 0.0, -1.0));

// Hemisphere ambient (sky above, ground below) plus a warm sun term; faces
// turned from the sun lose a little ambient so the shaded side reads cool.
// Cross billboards have no single facing: they take an even, sunlit level
// so flowers and tall grass sit naturally on the block beneath them.
vec3 FaceLight(uint normal) {
    if (normal >= NORMAL_CROSS) {
        return CROSS_LIGHT;
    }
    vec3 n = FACE_NORMALS[normal];
    float ndl = dot(n, SUN_DIR);
    vec3 hemi = mix(GND_AMBIENT, SKY_AMBIENT, n.y * 0.5 + 0.5);
    float shadowShade = 1.0 + 0.12 * min(ndl, 0.0);
    return hemi * shadowShade + max(ndl, 0.0) * SUN_COLOR;
}

void main() {
    uint w0 = aPackedVertex.x;
    uint w1 = aPackedVertex.y;

    vec3 localPos = vec3(
        float( w0         & 31u),
        float((w0 >>  5u) & 31u),
        float((w0 >> 10u) & 31u)
    );

    fragTexCoord = vec2(
        float((w0 >> 15u) & 31u),
        float((w0 >> 20u) & 31u)
    );

    uint aoLevel = (w0 >> 25u) & 3u;
    float ao = float(255u - (aoLevel * 45u)) * (1.0 / 255.0);

    fragTint = vec3(
        float((w1 >> 27u) & 31u) * (1.0 / 31.0),
        float((w1 >> 21u) & 63u) * (1.0 / 63.0),
        float((w1 >> 16u) & 31u) * (1.0 / 31.0)
    );
    fragLight = FaceLight((w0 >> 27u) & 7u) * ao;

    fragLayer = float(w1 & 4095u);
    uint overlaySlot = (w1 >> 12u) & 15u;
    fragOverlayLayer = (overlaySlot == 0u) ? -1.0
                                           : float(uOverlayLayers[overlaySlot]);

    int page = uDrawPageBase + (gl_VertexID >> PAGE_SHIFT);
    vec3 chunkOrigin = texelFetch(uPageOrigin, page).xyz;
    vec3 position = chunkOrigin + localPos;
    fragRelative = position - uCameraPos;
    gl_ClipDistance[0] = uClipRadius - length(fragRelative);
    gl_Position = mvp * vec4(position, 1.0);
}
